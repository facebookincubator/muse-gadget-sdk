# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Keep a paired device connected to its Muse.

Each round fetches the leased VMs with the device token (which also yields a
fresh per-VM bearer), connects to the default VM and serves commands until
the connection ends. Failures back off exponentially. A session that stayed
up for a while resets the backoff. The device token is rotated before it
expires, and immediately if the API rejects it.
"""

from __future__ import annotations

import asyncio
import base64
import json
import logging
import os
import queue
import re
import signal
import socket
import threading
import time
from dataclasses import dataclass, field

from musegadget import (
    __version__, config, device_guide, error_report, muse_api, reaper, server_hosts, tls,
)
from musegadget.executor import ADMITTED, Executor
from musegadget.identity import Identity
from musegadget.link_client import (
    DEFAULT_MODEL_ID, DEFAULT_MODEL_NAME, MAX_CONCURRENT_INVOKES, DeviceDescription, HttpStreamError,
    LinkSession, Outcome, acknowledgement, check_image, check_model,
)
from musegadget.muse_turn import MuseTurn, _acknowledged_message_ids

log = logging.getLogger(__name__)

DEFAULT_NOISE_HOST = server_hosts.NOISE_HOST
BACKOFF_BASE_S = 2.0
BACKOFF_MAX_S = 60.0
AUTH_BACKOFF_MIN_S = 15.0
HEALTHY_SESSION_S = 30.0
HEALTHY_RECONNECT_S = 1.0
UNPAIRED_POLL_S = 30.0
LOCAL_WRITE_TIMEOUT_S = 10
MAX_LOCAL_REQUEST = 4 * 1024 * 1024  # room for a 2 MiB image in base64
MAX_WAIT_S = 600
REPLY_POLL_S = 0.5
CLEANUP_S = 2.0
OWNER_CHECK_S = 5.0   # at most, for a write's owner check to read the pairing (a stalled mount refuses it)
REMOVAL_WAIT_S = 5.0   # at most, at shutdown, for a pending removal's mark and cleanup
MAX_HELD_EVENTS = 64
MAX_HELD_TEXT_BYTES = 64 * 1024
_SESSION_ID_RE = re.compile(r"[A-Za-z0-9-]{1,64}")
_UNSEEN = object()   # no pairing read yet: the first one read is nobody's change
# Device access tokens live about 4 hours; rotate at 3.
TOKEN_REFRESH_AGE_S = 3 * 3600
TOKEN_RETRY_S = 300


def select_vm(vms: list[dict], preferred_vm_id: object = None) -> dict | None:
    """The VM to connect to: the one setup named, else the default, else the first.

    ``preferred_vm_id`` is the VM the Muse app was connected to during setup
    (pairing.json), matched against the id a session would connect with
    (``vm_id``, else ``vm_name``). One that fetch_vms no longer lists (a reset
    replaced it, say) is passed over for the account's default, as on the ESP32.
    """
    if isinstance(preferred_vm_id, str) and preferred_vm_id:
        for vm in vms:
            if (vm.get("vm_id") or vm.get("vm_name")) == preferred_vm_id:
                return vm
    return next((v for v in vms if v.get("is_default")), vms[0] if vms else None)


GONE, VALID, INVALID, UNCLEAR, REJECTED = (config.GONE, config.VALID, config.INVALID, config.UNCLEAR,
                                           config.REJECTED)


def _pairing_state() -> tuple[str, dict | None]:
    """config.pairing_state(), with content that isn't a record (a partial
    write) taken as can't tell: read again, nothing changed."""
    state, pairing = config.pairing_state()
    return (UNCLEAR, None) if state == INVALID and pairing is None else (state, pairing)


def _still(pairing: dict) -> bool:
    """Whether the saved pairing is still this one; an unclear read counts as
    unchanged, and it is read again after the wait."""
    state, current = _pairing_state()
    return state == UNCLEAR or current == pairing


@dataclass
class Backoff:
    failures: int = 0
    floor: float = 0.0

    def next_delay(self) -> float:
        # The delay saturates at BACKOFF_MAX_S after a handful of failures, so
        # cap the exponent: 2 ** failures stops converting to a float at 1024,
        # about 17 hours into an outage at the 60 s ceiling.
        delay = min(BACKOFF_BASE_S * 2.0 ** min(self.failures, 16), BACKOFF_MAX_S)
        self.failures += 1
        return max(delay, self.floor)

    def reset(self) -> None:
        self.failures = 0
        self.floor = 0.0


@dataclass
class Service:
    identity: Identity
    executor: Executor
    sdk_token: str | None = None
    display_name: str = field(default_factory=socket.gethostname)
    # What the device is (protocols/DEVICE.md). describe() registers these and
    # sizes the commands with them; guide None leaves out device.guide.
    model_id: str = DEFAULT_MODEL_ID
    model_name: str = DEFAULT_MODEL_NAME
    guide: str | None = field(default_factory=device_guide.default_guide)
    _stop: asyncio.Event = field(default_factory=asyncio.Event)
    _last_refresh_attempt: float = float("-inf")
    _sdk_token_change_warned: bool = False
    _current: LinkSession | None = None
    _invoke_slots: asyncio.Semaphore = field(
        default_factory=lambda: asyncio.Semaphore(MAX_CONCURRENT_INVOKES), init=False, repr=False,
    )
    # One waiting request at a time per chat: Muse's replies don't name the
    # message they answer, so two waits on one chat would take each other's.
    _reply_waits: dict[str, tuple[asyncio.Lock, int]] = field(default_factory=dict, init=False, repr=False)
    # The pairing the loop last ran with, or rotated to: any other one is
    # another owner (unpaired, paired again, paired after being unpaired).
    _pairing_seen: object = field(default=_UNSEEN, init=False, repr=False)
    # A pairing the Muse removed or revoked whose cleanup on disk didn't go
    # through: never connected with again while it is the one saved.
    _rejected: dict | None = field(default=None, init=False, repr=False)
    _owner_reader: threading.Thread | None = field(default=None, init=False, repr=False)   # one at a time
    # Removals for the cleanup worker (_clean_up), and the worker.
    _cleanups: queue.Queue = field(default_factory=queue.Queue, init=False, repr=False)
    _cleaner: threading.Thread | None = field(default=None, init=False, repr=False)
    _unqueued: dict | None = field(default=None, init=False, repr=False)   # its worker couldn't start

    def __post_init__(self) -> None:
        check_model(self.model_id, self.model_name, self.guide)

    def stop(self) -> None:
        self._stop.set()

    async def run(self) -> None:
        try:
            await self._run()
        finally:
            try:
                cleaner = self._cleaner
                if cleaner is not None and cleaner.is_alive():   # a removal still pending is written first
                    self._cleanups.put(None)
                    await asyncio.to_thread(cleaner.join, REMOVAL_WAIT_S)
                elif self._unqueued is not None:   # no worker: here, without waiting on the owner lock
                    await self._remove_before_stopping(self._unqueued)
            finally:   # writes in progress can't go on in another process: their files go, whatever happened
                close = getattr(self.executor, "close", None)
                if callable(close):
                    try:
                        await asyncio.to_thread(close)
                    except Exception as exc:  # noqa: BLE001 - stopping anyway
                        log.warning("couldn't remove unfinished writes (%s)", type(exc).__name__)

    async def _run(self) -> None:
        try:
            self.describe()
        except ValueError as exc:
            log.error("invalid device description: %s", exc)
            raise
        tls.client_context()    # raises tls.TrustStoreError before any connection
        backoff = Backoff()
        token_rejected = False
        while not self._stop.is_set():
            state, pairing = _pairing_state()
            # Another owner only when the pairing is gone or a valid one names
            # another: an unclear read changes nothing.
            if state in (GONE, VALID) and pairing != self._pairing_seen:
                if self._pairing_seen is not _UNSEEN:
                    # Paired after being unpaired too: a write an old command
                    # started meanwhile goes to nobody.
                    await self._owner_changed()
                self._pairing_seen = pairing
            if state == REJECTED:   # marked removed (before a restart, too), its cleanup not done
                self._rejected = pairing
            if self._rejected is not None:
                if state == GONE or (state == VALID and pairing != self._rejected):
                    self._rejected = None
                else:   # still the removed one, or can't tell: cleaned up again, never connected with
                    if pairing == self._rejected and not self._cleanups.unfinished_tasks:
                        self._clean_up(pairing)
                    await self._sleep(UNPAIRED_POLL_S)
                    continue
            if state == UNCLEAR:
                log.warning("couldn't read the pairing or its removal mark; trying again")
                await self._sleep(UNPAIRED_POLL_S)
                continue
            if not pairing:
                log.info("not paired; run `musegadget pair` to set up")
                await self._sleep(UNPAIRED_POLL_S)
                continue
            problem = config.pairing_problem(pairing)
            if problem is not None:
                log.warning("%s Run `musegadget pair --force` to pair again.", problem)
                await self._sleep(UNPAIRED_POLL_S)
                continue
            # The node id this pairing was made for (identity.py): what
            # describe() registers and a token refresh names.
            self.identity = self.identity.for_pairing(pairing)
            self._warn_if_sdk_token_changed(pairing)
            refreshed = await self._maybe_refresh(pairing)
            if refreshed is None:
                if _still(pairing) and self._rejected is None:   # unchanged: try again later
                    await self._sleep(TOKEN_RETRY_S)
                continue
            pairing = refreshed

            api = muse_api.api_root(pairing.get("api_url_v2", ""))
            vms, status = await asyncio.to_thread(
                muse_api.fetch_vms_with_status, pairing["access_token"], api,
            )
            if status == 401:
                log.warning("device token rejected by the API; refreshing")
                if await self._maybe_refresh(pairing, force=True) is None:
                    if _still(pairing) and self._rejected is None:   # unchanged: try again later
                        await self._sleep(TOKEN_RETRY_S)
                    # Revoked (the pairing is gone): straight back to the top,
                    # where the last owner's writes are let go of at once,
                    # not after the wait.
                elif token_rejected:
                    # Allow one immediate retry with the first refreshed token.
                    # Repeated rejection must not spin through successful refreshes.
                    backoff.floor = AUTH_BACKOFF_MIN_S
                    await self._sleep(backoff.next_delay())
                token_rejected = True
                continue
            token_rejected = False
            vm = select_vm(vms, pairing.get("preferred_vm_id"))
            if vm is None:
                await self._sleep(backoff.next_delay())
                continue

            outcome, lasted = await self._session(vm, pairing)
            if outcome is Outcome.STOPPED:
                return
            if outcome is Outcome.UNPAIRED:
                if self._rejected is not pairing:   # not queued already, as the session ended; first, so a
                    self._reject(pairing)           # cancel during the executor's hook can't skip it
                await self._owner_changed()   # at once, whatever the cleanup on disk manages
                log.warning("pairing removed; run `musegadget pair` to set up again")
                continue
            healthy = lasted >= HEALTHY_SESSION_S
            if healthy:
                backoff.reset()
            if outcome in (Outcome.AUTH_REJECTED, Outcome.FORBIDDEN):
                backoff.floor = AUTH_BACKOFF_MIN_S
            delay = (HEALTHY_RECONNECT_S if healthy and outcome is Outcome.CLOSED
                     else backoff.next_delay())
            log.info("reconnecting in %.0fs", delay)
            await self._sleep(delay)

    async def _owner_changed(self) -> None:
        """Another owner, or none: nothing of the last one's stays with the
        executor. Its unfinished uploads go at once; their files are removed
        in the background, so the next session never waits on disk."""
        release = getattr(self.executor, "release", None)
        close = getattr(self.executor, "close", None)
        try:
            if callable(release):
                release()
            elif callable(close):   # an executor of the gadget's own
                await asyncio.to_thread(close)
        except Exception as exc:  # noqa: BLE001 - the service keeps running; the next cleanup tries again
            log.warning("couldn't let go of the last owner's unfinished writes (%s)", type(exc).__name__)

    def describe(self) -> DeviceDescription:
        """Describe the device to register with Muse for each session."""
        model = {"model_id": self.model_id, "model_name": self.model_name, "guide": self.guide}
        return DeviceDescription(
            node_id=self.identity.node_id,
            display_name=self.display_name,
            version=__version__,
            commands=self.executor.specs(node_id=self.identity.node_id,
                                         display_name=self.display_name, version=__version__, **model),
            **model,
        )

    def run_command(self, name: str, params: dict, timeout_ms: int | None = None) -> dict:
        """Handle one command from Muse. LinkSession calls this in a worker thread."""
        return self.executor.run(name, params, timeout_ms)

    def _bound_run_command(self, generation):
        """run_command for one session's commands, carrying the executor's
        generation as the session began (executor.ADMITTED): a command still
        running after the owner changed, however long an override keeps it
        before it reaches the executor, writes nothing of the next owner's."""
        if hasattr(self.executor, "owner_check"):
            self.executor.owner_check = self._owner_current

        def run(name: str, params: dict, timeout_ms: int | None = None) -> dict:
            token = ADMITTED.set(generation)
            try:
                return self.run_command(name, params, timeout_ms)
            finally:
                ADMITTED.reset(token)
        return run

    def _owner_current(self, admitted: int) -> bool:
        """Asked right before a write's child starts (the executor's gate),
        after every wait: False if the pairing is gone (a local unpair) or
        another replaced it since the loop last looked, and then the last
        owner's writes go at once, if they are still the current ones. Read
        under the owner lock, without waiting for it: while it is held (a
        pairing being saved or rotated) the write is refused, to be sent
        again, so a token rotation is never taken for a change."""
        if self._pairing_seen is _UNSEEN:   # no pairing read yet: nothing to compare
            return True
        reader = self._owner_reader
        if reader is not None and reader.is_alive():   # the last one is still out (a stalled mount): no other
            return False
        snapshot = []

        def read():   # in a thread of its own: a stalled mount holds up only that thread
            try:
                with config.owner_lock(blocking=False, shared=True):   # one snapshot, classified as it is
                    snapshot.append((*_pairing_state(), self._pairing_seen))
            except OSError:   # held elsewhere: can't tell now
                pass
        reader = threading.Thread(target=read, name="musegadget-owner-check", daemon=True)
        try:
            reader.start()
        except RuntimeError:
            return False
        self._owner_reader = reader
        reader.join(OWNER_CHECK_S)
        if not snapshot:   # stalled, or the lock held: refused, to be sent again
            return False
        state, pairing, seen = snapshot[0]
        if state in (UNCLEAR, INVALID):   # refused for now, the write kept
            return False
        if state == VALID and pairing == seen:
            return True
        self.executor.release(admitted)   # gone, removed, or another owner's
        return False

    def _save_rotated(self, pairing: dict, rotated: dict) -> bool:
        with config.owner_lock():
            state, current = _pairing_state()
            if state != VALID or current != pairing:
                return False
            config.save_json(config.PAIRING_FILE, rotated)
            self._pairing_seen = rotated   # the same owner
        return True

    def _reject(self, pairing: dict) -> None:
        """A pairing the Muse removed or revoked: never connected with again,
        here at once, and (once the worker marks it, config.reject) after a
        restart, until its cleanup goes through or another one is saved."""
        self._rejected = pairing
        self._clean_up(pairing)

    def _clean_up(self, pairing: dict) -> None:
        """The mark and the owner's state on disk, in the cleanup worker: the
        event loop never waits on the owner lock or the disk."""
        if self._cleaner is None or not self._cleaner.is_alive():
            cleaner = threading.Thread(target=self._cleaning, name="musegadget-cleanup", daemon=True)
            try:
                cleaner.start()
            except RuntimeError as exc:   # no thread for now: still rejected here, tried again from the loop
                log.warning("couldn't start the cleanup (%s)", type(exc).__name__)
                self._unqueued = pairing   # and at the end
                return
            self._cleaner = cleaner
        self._unqueued = None
        self._cleanups.put(pairing)

    def _cleaning(self) -> None:
        pending = None   # a removal whose pairing couldn't be read: tried again, and until the deadline at the end
        while True:
            pairing = self._cleanups.get()
            try:
                if pairing is None:
                    deadline = time.monotonic() + REMOVAL_WAIT_S
                    while pending is not None and self._remove(pending) is None and time.monotonic() < deadline:
                        time.sleep(0.1)
                    return
                pending = pairing if self._remove(pairing) is None else None
            finally:
                self._cleanups.task_done()

    @staticmethod
    async def _remove_before_stopping(pairing: dict) -> None:
        deadline, failed = time.monotonic() + REMOVAL_WAIT_S, None
        while True:
            try:   # the lock held elsewhere, or any other error: tried again until the deadline
                if config.reject(pairing, blocking=False) is not None:
                    return
            except OSError as exc:
                failed = exc
            if time.monotonic() >= deadline:
                log.warning("the last removal didn't finish before the service stopped (%s)",
                            type(failed).__name__ if failed is not None else "not read")
                return
            await asyncio.sleep(0.1)

    @staticmethod
    def _remove(pairing: dict) -> bool | None:
        try:
            done = config.reject(pairing)
        except OSError as exc:   # tried again the next time the owner is found gone
            log.warning("couldn't remove the last owner's state (%s)", type(exc).__name__)
            return None
        if done is False:
            log.warning("paired again meanwhile: the new pairing and its state stay")
        elif done is None:
            log.warning("couldn't read the pairing to remove it; trying again")
        return done

    async def serve(self, session: LinkSession, vm: dict, stop: asyncio.Event) -> Outcome:
        """Run one session until it ends or ``stop`` is set, and return how it ended.

        Override to run the gadget's own work beside ``session.run(stop)``.
        Clean up that work before returning the session's outcome. An active
        local message socket forwards to this session while it is registered.
        """
        return await session.run(stop)

    async def _session(self, vm: dict, pairing: dict) -> tuple[Outcome, float]:
        generation = getattr(self.executor, "generation", None)
        if not isinstance(generation, int) or isinstance(generation, bool):
            generation = None
        release, heard = getattr(self.executor, "release", None), []

        def on_unpaired():   # its writes go at once, unless a newer owner's are already current
            heard.append(True)
            self._reject(pairing)   # marked as soon as it is heard, first: nothing after it can skip it
            if generation is not None and callable(release):
                release(generation)
        session = LinkSession(
            noise_host=server_hosts.noise_host(pairing.get("noise_host")),
            vm_id=vm["vm_id"] or vm["vm_name"],
            vm_auth_token=vm["vm_auth_token"],
            device=self.describe(),
            run_command=self._bound_run_command(generation),
            invoke_slots=self._invoke_slots,
            on_unpaired=on_unpaired,
        )
        log.info("connecting to %s", vm["vm_name"] or vm["vm_id"])
        started = time.monotonic()
        self._current = session
        crash = error_report.pending_message()
        reporter = asyncio.ensure_future(self._report_crash(session, crash)) if crash else None
        try:
            outcome = await self.serve(session, vm, self._stop)
            if outcome is Outcome.UNPAIRED and self._rejected is not pairing:   # queued before any teardown
                self._reject(pairing)
        except Exception as exc:
            log.warning("session failed: %s: %s", type(exc).__name__, exc)
            outcome = Outcome.CLOSED
        finally:
            self._current = None
            if reporter is not None:
                reporter.cancel()
                await asyncio.gather(reporter, return_exceptions=True)
        if heard:   # even if a shutdown ended the session first: the removal is cleaned up
            outcome = Outcome.UNPAIRED
        lasted = time.monotonic() - (session.registered_at or time.monotonic())
        log.info("session ended: %s after %.0fs", outcome.value, time.monotonic() - started)
        return outcome, lasted

    async def _report_crash(self, session: LinkSession, message: dict) -> None:
        """Send the previous run's crash report once this session registers.

        It stays saved until a send succeeds, so a session that ends first
        leaves it for the next one.
        """
        await session.registered.wait()
        try:
            await session.send(message)
        except Exception as exc:
            log.info("could not report the previous crash: %s", type(exc).__name__)
            return
        error_report.mark_sent()
        log.info("reported the previous crash to the Muse")

    def _warn_if_sdk_token_changed(self, pairing: dict) -> None:
        """Muse records a device's SDK token only when it pairs, so a token set
        afterwards takes effect only once the device pairs again."""
        paired = pairing.get("sdk_token_hint")
        if self._sdk_token_change_warned or paired is None:
            return
        if paired != config.sdk_token_hint(self.sdk_token):
            self._sdk_token_change_warned = True
            log.warning("paired with another SDK token, not this one; run `musegadget pair --force` "
                        "to use it")

    async def _maybe_refresh(self, pairing: dict, force: bool = False) -> dict | None:
        """Return current pairing, rotating tokens first if they are due.

        Returns None only when a due refresh failed and the old token should
        not be used yet; the pairing file is removed when the pairing itself
        has been revoked.
        """
        if not force and pairing.get("access_token_saved_at", 0) > time.time() - TOKEN_REFRESH_AGE_S:
            return pairing
        if not force and time.monotonic() - self._last_refresh_attempt < TOKEN_RETRY_S:
            return pairing
        self._last_refresh_attempt = time.monotonic()
        tokens, status = await asyncio.to_thread(
            muse_api.refresh_device_token,
            pairing["refresh_token"], self.identity.node_id,
            muse_api.api_root(pairing.get("api_url_v2", "")),
            self.sdk_token,
        )
        if tokens:
            rotated = {
                **pairing,
                "access_token": tokens["access_token"],
                "refresh_token": tokens["refresh_token"],
                "access_token_saved_at": int(time.time()),
            }
            # Off the event loop: the owner lock may be held a while (a write's
            # owner check stalled on a read).
            if not await asyncio.to_thread(self._save_rotated, pairing, rotated):
                log.warning("pairing changed (or couldn't be read) while its token rotated; not saving the "
                            "rotated one")
                return None   # the loop reads the pairing there is now
            log.info("device token rotated")
            return rotated
        if status == 401:
            self._reject(pairing)   # queued first: a cancel during the executor's hook can't skip it
            await self._owner_changed()   # revoked: at once, whatever the cleanup on disk manages
            log.error("pairing revoked; run `musegadget pair` to set up again")
            return None
        # Transient failure: keep using the current token while it still works.
        return None if force else pairing

    # -- Local socket -----------------------------------------------------------

    async def serve_local(self, path) -> asyncio.AbstractServer:
        """Accept messages for the Muse from programs on this device.

        Each connection sends one JSON line, ``{"message": "..."}`` plus an
        optional ``"session_id"`` naming a side chat, ``"image"``
        (``{"mime_type", "data_base64", "filename"}``, see
        ``LinkSession.send_image``) and ``"wait"`` (seconds) to hold the
        connection open for the Muse's answer, and gets one JSON line back
        (with ``"reply"`` when it waited). Only root and the command
        account's group can connect.

        ``{"op": "subscribe_chat", "session_id": "..."}`` instead opens an
        NDJSON stream of ``type: ready``, ``type: chat_event`` (with ``event``)
        and terminal ``type: error`` (with ``error``) records. The session ID
        is optional. A subscription ends on client or transport disconnect.

        ``{"op": "muse_name"}`` gets ``{"ok": true, "muse_name": "..."}``: the
        name the user gave their Muse, read once per connection, or null
        until it is known.
        """
        path.parent.mkdir(mode=0o755, parents=True, exist_ok=True)
        if path.exists():
            path.unlink()
        server = await asyncio.start_unix_server(self._handle_local, str(path),
                                                 limit=MAX_LOCAL_REQUEST)
        if os.geteuid() == 0:
            os.chown(path, 0, self.executor.account.gid)
        os.chmod(path, 0o660)
        log.info("accepting messages on %s", path)
        return server

    async def _handle_local(self, reader, writer) -> None:
        too_long = False
        try:
            try:
                line = await asyncio.wait_for(reader.readline(), 10)
            except ValueError:  # the line is over the stream limit
                too_long = True
                reply = {"ok": False,
                         "error": f"the request is over {MAX_LOCAL_REQUEST // (1024 * 1024)} MiB"}
            else:
                request = json.loads(line)
                if isinstance(request, dict) and request.get("op") == "subscribe_chat":
                    await self._local_subscribe(request, reader, writer)
                    return
                if isinstance(request, dict) and request.get("op") == "muse_name":
                    reply = self._local_muse_name()
                else:
                    reply = await self._local_request(line)
        except Exception as exc:
            reply = {"ok": False, "error": f"{type(exc).__name__}: {exc}"}
        writer.write(json.dumps(reply).encode() + b"\n")
        try:
            await writer.drain()
            if too_long:
                # Closing with unread input resets the connection, which can
                # lose the reply before the sender reads it.
                await _discard_line(reader)
        finally:
            writer.close()

    async def _local_subscribe(self, request, reader, writer) -> None:
        """Stream one chat on the current transport, never across reconnects."""
        tasks = []
        closing = []

        def record(value):
            writer.write(json.dumps(value).encode() + b"\n")

        async def write(value):
            record(value)
            await asyncio.wait_for(writer.drain(), LOCAL_WRITE_TIMEOUT_S)

        try:
            session_id = request.get("session_id")
            if session_id is not None and not (
                isinstance(session_id, str) and _SESSION_ID_RE.fullmatch(session_id)
            ):
                raise ValueError("session_id must be letters, digits and dashes")
            session = self._current
            if session is None or session.registered_at is None:
                raise ConnectionError("not connected to the Muse")

            opened = asyncio.Event()
            ready_sent = asyncio.Event()

            async def forward():
                subscription = session.subscribe_chat(session_id, opened=opened)
                try:
                    async for event in subscription:
                        # Headers and the first event can arrive together. Keep
                        # the local ready record ahead of every chat event.
                        await ready_sent.wait()
                        await write({"type": "chat_event", "event": event})
                finally:
                    # Close upstream outside this task, under the bounded
                    # cleanup below: a stalled reset must not hold a failed
                    # local subscription open.
                    closing.append(asyncio.ensure_future(subscription.aclose()))
                raise ConnectionError("Muse chat subscription ended")

            async def disconnected():
                while self._current is session and not self._stop.is_set():
                    await asyncio.sleep(0.25)
                raise ConnectionError("Muse connection ended")

            ready = asyncio.create_task(opened.wait())
            tasks = [asyncio.create_task(forward()), asyncio.create_task(reader.read(1)),
                     asyncio.create_task(disconnected()), ready]
            done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
            if ready in done:
                await write({"type": "ready"})
                ready_sent.set()
                done, _ = await asyncio.wait(tasks[:-1], return_when=asyncio.FIRST_COMPLETED)
            for task in done:
                task.result()
        except Exception as exc:
            error = str(exc) if isinstance(exc, (ValueError, ConnectionError)) else "Muse chat subscription failed"
            try:
                await write({"type": "error", "error": error})
            except (OSError, asyncio.TimeoutError):
                pass
        finally:
            # Bounded, as in send_and_wait: a stalled transport can delay
            # closing the upstream stream, but not the local client.
            writer.close()
            for task in tasks:
                task.cancel()
                task.add_done_callback(_retrieve)
            if tasks:
                await asyncio.sleep(0)  # let cancelled forwarding start its close
            for task in closing:
                task.add_done_callback(_retrieve)
            pending = [task for task in tasks + closing if not task.done()]
            if pending:
                await asyncio.wait(pending, timeout=CLEANUP_S)

    def _local_muse_name(self) -> dict:
        session = self._current
        if session is None or session.registered_at is None:
            return {"ok": False, "error": "not connected to the Muse"}
        return {"ok": True, "muse_name": session.muse_name}

    async def _local_request(self, line: bytes) -> dict:
        request = json.loads(line)
        message = request.get("message") if isinstance(request, dict) else None
        if not isinstance(message, str) or not message.strip():
            return {"ok": False, "error": "expected {\"message\": \"...\"}"}
        session_id = request.get("session_id")
        if session_id is not None and not (
            isinstance(session_id, str) and _SESSION_ID_RE.fullmatch(session_id)
        ):
            return {"ok": False, "error": "session_id must be letters, digits and dashes"}
        image = request.get("image")
        if image is not None:
            if not (isinstance(image, dict) and isinstance(image.get("mime_type"), str)
                    and isinstance(image.get("data_base64"), str)
                    and isinstance(image.get("filename", ""), str)):
                return {"ok": False, "error": "image must be {mime_type, data_base64, filename}"}
            try:
                image_bytes = base64.b64decode(image["data_base64"], validate=True)
            except ValueError:
                return {"ok": False, "error": "image data_base64 is not valid base64"}
            try:
                check_image(image_bytes, image["mime_type"])
            except ValueError as exc:
                return {"ok": False, "error": str(exc)}
        wait = request.get("wait")
        if wait is not None and not (
            isinstance(wait, (int, float)) and not isinstance(wait, bool) and 1 <= wait <= MAX_WAIT_S
        ):
            return {"ok": False, "error": f"wait must be 1 to {MAX_WAIT_S} seconds"}
        session = self._current
        if session is None or session.registered_at is None:
            return {"ok": False, "error": "not connected to the Muse"}
        if image is not None:
            def send():
                log.info("forwarding a %d-character message and an image to the Muse", len(message))
                return session.send_image(
                    image_bytes, image["mime_type"], session_id,
                    message=message, filename=image.get("filename") or None)
        else:
            def send():
                log.info("forwarding a %d-character message to the Muse", len(message))
                return session.send_chat(message, session_id)
        if wait is None:
            return await send()
        return await self._send_and_wait(session, send, session_id, float(wait))

    async def _send_and_wait(self, session, send, session_id, wait_s: float) -> dict:
        """send_and_wait, after any earlier waiting request on the same chat, within ``wait_s``."""
        loop = asyncio.get_running_loop()
        started = loop.time()
        key = session_id or ""
        lock, users = self._reply_waits.get(key, (None, 0))
        lock = lock or asyncio.Lock()
        self._reply_waits[key] = (lock, users + 1)
        try:
            if not await _acquire_within(lock, wait_s):
                return {"ok": False, "error": "another request on this chat was still waiting "
                                              "for its answer; this message was not sent"}
            try:
                return await send_and_wait(session, send, session_id,
                                           wait_s - (loop.time() - started))
            finally:
                lock.release()
        finally:
            lock, users = self._reply_waits[key]
            if users == 1:
                del self._reply_waits[key]
            else:
                self._reply_waits[key] = (lock, users - 1)

    async def _sleep(self, seconds: float) -> None:
        try:
            await asyncio.wait_for(self._stop.wait(), seconds)
        except asyncio.TimeoutError:
            pass


async def send_and_wait(session: LinkSession, send, session_id: str | None,
                        wait_s: float) -> dict:
    """Send a message with ``send()`` and wait up to ``wait_s`` seconds in all for Muse's answer.

    The chat subscription opens before the message goes. As on the ESP32
    firmware, the answer is what follows the message's own ``message.user``
    event, or what names the message as its parent; a :class:`MuseTurn` picks
    the replies out of that. A side chat Muse doesn't know yet is created by
    the message, so the message goes first and the chat's replies are the answer.

    Returns ``send()``'s result, plus ``"reply"`` once Muse acknowledged the
    message: the text of its answer (blank-line separated when it sent several
    messages, "" when it finished without text), or None when no answer came,
    with ``"detail"`` saying why. ``"partial"`` is true when the wait ran out
    while Muse was still answering. A send Muse didn't acknowledge in time
    returns ``"sent": "unknown"``.
    """
    loop = asyncio.get_running_loop()
    deadline = loop.time() + wait_s
    reader = _ReplyReader(MuseTurn(session_id))
    opened = asyncio.Event()

    def follow() -> asyncio.Future:
        return asyncio.ensure_future(_follow(session, session_id, opened, reader))

    follower, sending = follow(), None
    try:
        await _wait_for_event(opened, follower, deadline - loop.time())
        fresh = False
        if not opened.is_set():
            failure = None if not follower.done() or follower.cancelled() else follower.exception()
            if session_id and isinstance(failure, HttpStreamError) and failure.status == 404:
                fresh = True  # Muse doesn't know this side chat; the message creates it
            else:
                why = _stream_problem(follower) if follower.done() else "it did not open in time"
                return {"ok": False,
                        "error": f"could not follow Muse's replies ({why}); the message was not sent"}
        sending = asyncio.ensure_future(send())
        await asyncio.wait({sending}, timeout=max(deadline - loop.time(), 0.0))
        if not sending.done():
            return {"ok": False, "sent": "unknown",
                    "error": f"Muse did not acknowledge the message within {wait_s:g} seconds"}
        result = sending.result()
        if not result.get("ok"):
            return result
        try:
            reader.acknowledge(acknowledgement(result), fresh=fresh)
        except ValueError as exc:
            return {**result, "reply": None, "detail": str(exc)}
        if fresh:
            follower = follow()
        turn = reader.turn
        while True:
            now = time.monotonic()
            # A blank answer waits for settled(), which leaves time for late text.
            if turn.settled(now) or (_reply_text(turn) and turn.complete(now)):
                return {**result, "reply": _reply_text(turn)}
            remaining = deadline - loop.time()
            if follower.done() or remaining <= 0:
                detail = (_stream_problem(follower) if follower.done()
                          else f"no answer within {wait_s:g} seconds")
                text = _reply_text(turn)
                if text:
                    return {**result, "reply": text, "partial": True, "detail": detail}
                return {**result, "reply": None, "detail": detail}
            reader.changed.clear()
            await _wait_for_event(reader.changed, follower, min(remaining, REPLY_POLL_S))
    finally:
        # Bounded, so a stalled transport can't hold the caller or the chat's queue.
        tasks = {task for task in (follower, sending) if task is not None and not task.done()}
        for task in tasks:
            task.cancel()
            task.add_done_callback(_retrieve)
        if tasks:
            await asyncio.wait(tasks, timeout=CLEANUP_S)


async def _follow(session: LinkSession, session_id: str | None, opened: asyncio.Event,
                  reader: _ReplyReader) -> None:
    async for event in session.subscribe_chat(session_id, opened=opened):
        reader.take(event)


class _ReplyReader:
    """Passes MuseTurn the events that follow one request's own message.

    Events repeating an earlier ``seq`` are dropped. Message rows
    (``message.user``, ``message.assistant``) are numbered apart from the
    live status and delta events, so each kind keeps its own order. Until
    Muse acknowledges the message, events wait here (bounded). Then a
    ``message.user`` event for the acknowledged message opens the answer,
    and one for any other message on the chat closes it again; events of a
    reply already taken, and events naming the message or a taken reply as
    their parent, always count.
    """

    def __init__(self, turn: MuseTurn) -> None:
        self.turn = turn
        self.changed = asyncio.Event()
        self.user_ids: set[str] | None = None
        self.after_note = False
        self.last_seq = 0
        self.last_row_seq = 0
        self.held: list[dict] = []
        self.held_text = 0

    def take(self, event: dict) -> None:
        seq = event.get("seq")
        if isinstance(seq, int) and not isinstance(seq, bool):
            # Message rows carry the chat's own sequence, which can be lower
            # than that of live status/delta events already received here.
            # Comparing the two drops our own message and never opens the answer.
            if event.get("event") in ("message.user", "message.assistant"):
                if seq <= self.last_row_seq:
                    return
                self.last_row_seq = seq
            else:
                if seq <= self.last_seq:
                    return
                self.last_seq = seq
        if self.user_ids is None:
            if len(self.held) >= MAX_HELD_EVENTS:
                raise ValueError("too many chat events before Muse acknowledged the message")
            self.held_text += _text_bytes(event)
            if self.held_text > MAX_HELD_TEXT_BYTES:
                raise ValueError("more than 64 KiB of chat text before Muse acknowledged the message")
            self.held.append(event)
            return
        self._route(event)
        self.changed.set()

    def acknowledge(self, response: dict, *, fresh: bool) -> None:
        self.turn.acknowledge(response)
        self.user_ids = _acknowledged_message_ids(response)
        self.after_note = fresh
        held, self.held = self.held, []
        for event in held:
            self._route(event)
        self.changed.set()

    def _route(self, event: dict) -> None:
        payload = event.get("payload")
        if event.get("type") != "event" or not isinstance(payload, dict):
            return
        chat = payload.get("session_id") or event.get("session_id")
        if chat and self.turn.session_id and chat != self.turn.session_id:
            return  # another chat's events neither open nor close this answer
        message_id = payload.get("message_id") or event.get("message_id") or payload.get("id")
        message_id = message_id if isinstance(message_id, str) else None
        if event.get("event") == "message.user":
            self.after_note = message_id in self.user_ids
            return
        parent = payload.get("reply_to_message_id") or payload.get("parent_message_id")
        parent = parent if isinstance(parent, str) else None
        if (self.after_note or parent in self.user_ids or message_id in self.turn.replies
                or parent in self.turn.replies):
            self.turn.feed(event)


def _text_bytes(event: dict) -> int:
    payload = event.get("payload")
    if not isinstance(payload, dict):
        return 0
    return sum(len(payload[key].encode("utf-8", errors="surrogatepass")) for key in
               ("text", "display_text", "content", "transcript")
               if isinstance(payload.get(key), str))


def _retrieve(task: asyncio.Future) -> None:
    if not task.cancelled():
        task.exception()


def _reply_text(turn: MuseTurn) -> str:
    return "\n\n".join(reply.text.strip() for reply in turn.replies.values() if reply.text.strip())


def _stream_problem(follower: asyncio.Future) -> str:
    """Why the reply stream ended, without text a server could have put there."""
    exc = None if follower.cancelled() else follower.exception()
    if exc is None:
        return "Muse closed the reply stream"
    if isinstance(exc, HttpStreamError):
        return f"HTTP {exc.status}"
    if isinstance(exc, ValueError):  # the size bounds in MuseTurn and subscribe_chat
        return str(exc)
    return f"the reply stream failed ({type(exc).__name__})"


async def _wait_for_event(event: asyncio.Event, task: asyncio.Future, timeout: float) -> None:
    """Wait until ``event`` is set, ``task`` ends or ``timeout`` passes."""
    if event.is_set() or task.done() or timeout <= 0:
        return
    waiter = asyncio.ensure_future(event.wait())
    try:
        await asyncio.wait({waiter, task}, timeout=timeout, return_when=asyncio.FIRST_COMPLETED)
    finally:
        waiter.cancel()


async def _acquire_within(lock: asyncio.Lock, timeout: float) -> bool:
    """Acquire ``lock`` within ``timeout`` seconds; a lock acquired just as time ran out is kept."""
    acquire = asyncio.ensure_future(lock.acquire())
    try:
        await asyncio.wait({acquire}, timeout=max(timeout, 0.0))
    except BaseException:
        if acquire.done() and not acquire.cancelled():
            lock.release()
        else:
            acquire.cancel()
        raise
    if not acquire.done():
        acquire.cancel()  # a cancelled acquire never holds the lock
        return False
    return True


async def _discard_line(reader, timeout_s: float = 10) -> None:
    async def discard():
        while True:
            data = await reader.read(64 * 1024)
            if not data or b"\n" in data:
                return

    try:
        await asyncio.wait_for(discard(), timeout_s)
    except asyncio.TimeoutError:
        pass


def run_service(identity: Identity, executor: Executor, sdk_token: str | None = None) -> None:
    async def main() -> None:
        service = Service(identity=identity, executor=executor, sdk_token=sdk_token)
        loop = asyncio.get_running_loop()
        for signum in (signal.SIGTERM, signal.SIGINT):
            loop.add_signal_handler(signum, service.stop)
        server = await service.serve_local(config.socket_path())
        try:
            await service.run()
        finally:
            server.close()

    reaper.start_child_reaper()
    with error_report.watch_run(__version__):
        asyncio.run(main())
