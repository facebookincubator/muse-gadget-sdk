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
expires, and immediately if the API rejects it. A VM the edge can't reach
(suspended) is asked to wake, since nothing else wakes it while the device is
its only client.
"""

from __future__ import annotations

import asyncio
import base64
import json
import logging
import os
import random
import re
import signal
import socket
import time
from dataclasses import dataclass, field
from typing import Callable

from musegadget import (
    __version__, config, device_guide, error_report, muse_api, reaper, server_hosts, tls,
)
from musegadget import call_register
from musegadget.call_register import HAND_BACK_RETRY_S, HAND_BACK_TRIES, peer_uid
from musegadget.executor import Executor
from musegadget.identity import Identity
from musegadget.link_client import (
    DEFAULT_MODEL_ID, DEFAULT_MODEL_NAME, MAX_CONCURRENT_INVOKES, DeviceDescription, HttpStreamError,
    LinkSession, Outcome, acknowledgement, answer_invoke, check_image, check_model,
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
CALL_GONE_ERROR = "the voice call ended before the command started"
MAX_HELD_EVENTS = 64
MAX_HELD_TEXT_BYTES = 64 * 1024
_SESSION_ID_RE = re.compile(r"[A-Za-z0-9-]{1,64}")
# How often a session checks that its pairing is still the one saved (a local unpair or pairing changes it).
OWNER_POLL_S = 1.0
# Device access tokens live about 4 hours; rotate at 3.
TOKEN_REFRESH_AGE_S = 3 * 3600
TOKEN_RETRY_S = 300
# At most one VM wake this often: a VM takes a while to resume, and the
# reconnects meanwhile find it unreachable too. Once the API has refused a
# wake, or has no wake for it (404), asking every 30 s would change nothing.
# A wake the API limits (429) waits its Retry-After, else twice the last such
# wait, from that floor up to WAKE_LIMITED_MAX_S: wakes every 30 s while the
# edge can't route would use up the owner's whole wake budget.
WAKE_INTERVAL_S = 30.0
WAKE_REFUSED_INTERVAL_S = 600.0
WAKE_LIMITED_MAX_S = 3600.0
# Every wake wait runs up to a quarter longer, at random, as on the ESP32: devices that lost their VMs together don't
# all wake them in step.
_wake_jitter = random.random
WAKE_HOLD_VMS = 64   # past this many VMs' wake holds, those that have ended make room (a pairing has few VMs)


def _jittered(seconds: float) -> float:
    return seconds + seconds / 4 * _wake_jitter()


@dataclass
class _WakeHold:
    """One VM's wake hold (``Service._start_wake``)."""
    until: float = float("-inf")   # no wake of this VM before (time.monotonic())
    backoff: float = 0.0           # its last limited wait without a Retry-After (0: none since an answer)
    refusal_logged: bool = False
    missing_logged: bool = False


def select_vm(vms: list[dict], preferred_vm_id: object = None) -> dict | None:
    """The VM to connect to: the one setup named, else the default, else the first.

    ``preferred_vm_id`` is the VM the Muse app was connected to during setup
    (pairing.json), matched against the id a session would connect with
    (``muse_api.vm_session_id()``, as on the ESP32; a VM's name is never an id).
    One that fetch_vms no longer lists (a reset replaced it, say) is passed over
    for the account's default, as on the ESP32
    (``protocols/test-vectors/vm-select-v1.json``).
    """
    if isinstance(preferred_vm_id, str) and preferred_vm_id:
        for vm in vms:
            if muse_api.vm_session_id(vm) == preferred_vm_id:
                return vm
    return next((v for v in vms if v.get("is_default")), vms[0] if vms else None)


def forget_owner_of(pairing: dict) -> None:
    """The owner of `pairing` is gone: their state goes (config.forget_owner), unless the device was paired again
    while the session that heard it ran, whose new owner's state stays."""
    if not config.forget_owner(pairing=pairing):
        log.warning("paired again meanwhile: the new pairing and its state stay")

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
    _next_wake: float = float("-inf")   # no wake of any VM before (the 30 s floor)
    _wake_task: asyncio.Task | None = None
    _wake_holds: dict = field(default_factory=dict)   # VM id -> _WakeHold
    _wake_owner: object = None   # whose wakes the floor and holds are: another owner's start afresh
    _sdk_token_change_warned: bool = False
    _current: LinkSession | None = None
    _owner: object = None   # config.pairing_owner() of the pairing _current runs with
    _owner_gone: bool = False   # the last session ended because its pairing was removed or replaced
    _vm_id: str | None = None   # the VM _current is connected to (muse_api.vm_session_id())
    # Voice call channels whose own connection may hold the device, oldest first: the last registered last.
    _call_holders: list = field(default_factory=list, init=False, repr=False)
    _holding: int = field(default=0, init=False, repr=False)   # how many times a call said it registered
    _call_seq: dict = field(default_factory=dict, init=False, repr=False)   # each holder's _holding when it said so
    # Every open voice call channel: its pairing owner and how to tell it the Muse removed the device.
    _call_channels: dict = field(default_factory=dict, init=False, repr=False)
    _session_stop: asyncio.Event | None = field(default=None, init=False, repr=False)   # the current session's stop
    # Pairing owners the Muse removed (on this service's session or a voice call's connection): nothing more acts for
    # them, even while the pairing can't be removed from disk, until the service restarts.
    _removed_owners: list = field(default_factory=list, init=False, repr=False)
    _invoke_slots: asyncio.Semaphore = field(
        default_factory=lambda: asyncio.Semaphore(MAX_CONCURRENT_INVOKES), init=False, repr=False,
    )
    # One waiting request at a time per chat: Muse's replies don't name the
    # message they answer, so two waits on one chat would take each other's.
    _reply_waits: dict[str, tuple[asyncio.Lock, int]] = field(default_factory=dict, init=False, repr=False)

    def __post_init__(self) -> None:
        check_model(self.model_id, self.model_name, self.guide)

    def stop(self) -> None:
        self._stop.set()

    async def run(self) -> None:
        try:
            self.describe()
        except ValueError as exc:
            log.error("invalid device description: %s", exc)
            raise
        tls.client_context()    # raises tls.TrustStoreError before any connection
        try:
            await self._keep_connected()
        finally:
            if self._wake_task is not None:
                self._wake_task.cancel()
                await asyncio.gather(self._wake_task, return_exceptions=True)

    async def _keep_connected(self) -> None:
        backoff = Backoff()
        token_rejected = False
        told_removed: list = []
        while not self._stop.is_set():
            pairing = config.load_json(config.PAIRING_FILE)
            if not pairing:
                log.info("not paired; run `musegadget pair` to set up")
                await self._sleep(UNPAIRED_POLL_S)
                continue
            if self._removed(config.pairing_owner(pairing)):
                # The Muse removed the device and its pairing couldn't be removed from disk: nothing more goes for
                # it (no token refresh, no VM lookup, no session) until it's paired again or the service restarts.
                if config.pairing_owner(pairing) not in told_removed:
                    told_removed.append(config.pairing_owner(pairing))
                    log.warning("the Muse removed this device; run `musegadget pair` to set up again")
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
                if config.load_json(config.PAIRING_FILE) == pairing:   # unchanged: try again later
                    await self._sleep(TOKEN_RETRY_S)
                continue
            pairing = refreshed

            api = muse_api.api_root(pairing.get("api_url_v2", ""))
            vms, status = await asyncio.to_thread(
                muse_api.fetch_vms_with_status, pairing["access_token"], api,
            )
            if self._removed(config.pairing_owner(pairing)) or not config.pairing_is(config.pairing_owner(pairing)):
                continue   # removed or replaced during the lookup: read the one there is now, whatever it answered
            if status == 401:
                log.warning("device token rejected by the API; refreshing")
                if await self._maybe_refresh(pairing, force=True) is None:
                    if config.load_json(config.PAIRING_FILE) == pairing:   # else changed meanwhile: read it now
                        await self._sleep(TOKEN_RETRY_S)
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
            if outcome is Outcome.UNPAIRED:
                # First, whatever else ended the session meanwhile: the Muse removed the device, so its pairing goes.
                self._revoke(config.pairing_owner(pairing))   # every voice call for it stops too
                try:
                    forget_owner_of(pairing)
                except OSError as exc:
                    log.warning("could not remove the pairing (%s); nothing more goes for it", type(exc).__name__)
                log.warning("pairing removed; run `musegadget pair` to set up again")
                continue
            if (self._owner_gone or not config.pairing_is(config.pairing_owner(pairing))) and not self._stop.is_set():
                continue   # the pairing was removed or replaced: read the one there is now
            if outcome is Outcome.STOPPED:
                return
            healthy = lasted >= HEALTHY_SESSION_S
            if healthy:
                backoff.reset()
            if outcome in (Outcome.AUTH_REJECTED, Outcome.FORBIDDEN):
                backoff.floor = AUTH_BACKOFF_MIN_S
            if outcome is Outcome.UNREACHABLE:
                self._start_wake(vm, pairing, api)
            delay = (HEALTHY_RECONNECT_S if healthy and outcome is Outcome.CLOSED
                     else backoff.next_delay())
            log.info("reconnecting in %.0fs", delay)
            await self._sleep(delay)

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

    async def serve(self, session: LinkSession, vm: dict, stop: asyncio.Event) -> Outcome:
        """Run one session until it ends or ``stop`` is set, and return how it ended.

        ``stop`` is set when the service stops, or when the pairing is removed or
        replaced (``musegadget unpair``, ``musegadget pair --force``), so the
        session never runs on for an owner who is gone.
        Override to run the gadget's own work beside ``session.run(stop)``.
        Clean up that work before returning the session's outcome. An active
        local message socket forwards to this session while it is registered.
        """
        return await session.run(stop)

    async def _session(self, vm: dict, pairing: dict) -> tuple[Outcome, float]:
        self._owner_gone = False   # this attempt's own: a VM it can't name backs off as any failure does
        if not muse_api.vm_session_id(vm):
            log.warning("the VM chosen has no id a session can name; trying again later")
            return Outcome.CLOSED, 0.0
        owner = config.pairing_owner(pairing)
        session = LinkSession(
            noise_host=server_hosts.noise_host(pairing.get("noise_host")),
            vm_id=muse_api.vm_session_id(vm),
            vm_auth_token=vm["vm_auth_token"],
            device=self.describe(),
            run_command=self.run_command,
            invoke_slots=self._invoke_slots,
            # Nothing goes on it, and none of its commands starts, once its pairing is removed or replaced.
            owner_guard=lambda: self._acts_for(owner),
            # The removal holds here, and every voice call for the pairing hears of it, before the session's teardown.
            on_unpaired=lambda: self._revoke(owner, own_session=True),
        )
        log.info("connecting to %s", vm["vm_name"] or vm["vm_id"])
        started = time.monotonic()
        self._owner = owner
        self._owner_gone = False
        self._vm_id = muse_api.vm_session_id(vm)
        self._current = session
        stop = asyncio.Event()
        self._session_stop = stop
        watcher = asyncio.ensure_future(self._watch_owner(session, stop))
        crash = error_report.pending_message()
        reporter = asyncio.ensure_future(self._report_crash(session, crash)) if crash else None
        try:
            outcome = await self.serve(session, vm, stop)
        except Exception as exc:
            log.warning("session failed: %s: %s", type(exc).__name__, exc)
            outcome = Outcome.CLOSED
        finally:
            self._current = None
            self._session_stop = None
            for task in (watcher, reporter):
                if task is not None:
                    task.cancel()
                    await asyncio.gather(task, return_exceptions=True)
        lasted = time.monotonic() - (session.registered_at or time.monotonic())
        log.info("session ended: %s after %.0fs", outcome.value, time.monotonic() - started)
        return outcome, lasted

    def _acts_for(self, owner: object) -> bool:
        """Whether anything may still act for that pairing owner: its pairing is the saved one, and the Muse hasn't
        removed the device on a voice call's connection."""
        # The removal is checked again after the pairing's read, which can wait (the disk): one meanwhile counts.
        return not self._removed(owner) and config.pairing_is(owner) and not self._removed(owner)

    def _removed(self, owner: object) -> bool:
        # By equality, as pairing_is() compares: a pairing id is whatever pairing.json holds.
        return any(owner == removed for removed in self._removed_owners)

    def _owner_unchanged(self) -> bool:
        """Whether the pairing saved is still the one the session runs with (a token rotation keeps its owner), and
        the Muse hasn't removed the device."""
        return not self._removed(self._owner) and config.pairing_is(self._owner)

    def _revoke(self, owner: object, heard_on: object = None, *, own_session: bool = False) -> None:
        """The Muse removed the device for that pairing owner: nothing more acts for it in this service, even while
        its pairing can't be removed from disk; every voice call for it is told at once, and this service's own
        session for it ends (``own_session``: that session heard it, and ends as ``Outcome.UNPAIRED`` itself, which
        removes the pairing)."""
        if owner is None:
            return
        if not self._removed(owner):
            self._removed_owners.append(owner)
            log.warning("the Muse removed this device; nothing more goes for its pairing")
        for channel, (channel_owner, tell) in list(self._call_channels.items()):
            if channel_owner == owner and channel is not heard_on:   # (the call that heard it knows)
                tell()
        if self._owner == owner:
            self._current = None   # local messages and chat subscriptions stop going to it at once
            if not own_session:
                self._owner_gone = True
                if self._session_stop is not None:
                    self._session_stop.set()

    async def _watch_owner(self, session: LinkSession, stop: asyncio.Event) -> None:
        """Ends the session the moment the service stops or its pairing is removed or replaced: routing to it stops
        at once, and the loop reads the pairing there is now."""
        while True:
            if self._stop.is_set():
                stop.set()
                return
            if not self._owner_unchanged():
                self._owner_gone = True
                if self._current is session:
                    self._current = None
                log.warning("pairing removed or replaced; ending the session")
                stop.set()
                return
            try:
                await asyncio.wait_for(self._stop.wait(), OWNER_POLL_S)
            except asyncio.TimeoutError:
                pass

    def _routable(self) -> LinkSession | None:
        """The registered session local messages go to, if its pairing is still the saved one."""
        session = self._current
        if session is None or session.registered_at is None or not self._owner_unchanged():
            return None
        return session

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

    def _start_wake(self, vm: dict, pairing: dict, api: str) -> None:
        """Ask the Muse API to wake the VM the edge couldn't reach, without waiting for the answer: the reconnect's
        backoff runs meanwhile. At most once per WAKE_INTERVAL_S, whichever VM; for one VM, WAKE_REFUSED_INTERVAL_S
        after a refusal or a 404, and after a limit (429) its Retry-After or the growing backoff (``_limited_wait``).
        The floor and the holds are one owner's: another owner's start afresh."""
        owner = config.pairing_owner(pairing)
        if owner != self._wake_owner:   # another owner's limits and holds were never this one's
            self._wake_owner = owner
            self._next_wake = float("-inf")
            self._wake_holds = {}
        now = time.monotonic()
        if now < self._wake_due(muse_api.vm_session_id(vm)) or (
                self._wake_task is not None and not self._wake_task.done()):
            return
        self._next_wake = now + _jittered(WAKE_INTERVAL_S)
        self._wake_task = asyncio.ensure_future(self._wake(vm, pairing, api, owner))

    def _wake_hold(self, vm_id: str) -> _WakeHold:
        """The VM's hold, kept from now on. A hold that hasn't ended is never dropped for room."""
        hold = self._wake_holds.get(vm_id)
        if hold is None:
            if len(self._wake_holds) >= WAKE_HOLD_VMS:
                now = time.monotonic()
                self._wake_holds = {k: h for k, h in self._wake_holds.items() if h.until > now}
            hold = self._wake_holds[vm_id] = _WakeHold()
        return hold

    def _wake_due(self, vm_id: str) -> float:
        """When the next wake of this VM may go (time.monotonic())."""
        hold = self._wake_holds.get(vm_id)
        return max(self._next_wake, hold.until if hold is not None else float("-inf"))

    async def _wake(self, vm: dict, pairing: dict, api: str, owner: object = None) -> None:
        if owner is None:
            owner = config.pairing_owner(pairing)
        vm_id = muse_api.vm_session_id(vm)

        def send() -> muse_api.WakeAnswer | None:
            # Never for a pairing removed or replaced since the session ended, nor once the service is stopping (a
            # cancelled wake's worker thread runs on): the last checks before sending.
            if not config.pairing_is(owner) or self._stop.is_set():
                return None
            return muse_api.wake_vm(pairing["access_token"], vm_id, api)

        answer = await asyncio.to_thread(send)
        # Another owner's wakes by now: this answer holds nothing off for them. One that lands before the service
        # has seen the new owner is still the old owner's, and goes with the rest of it at the new owner's first wake.
        if answer is None or owner != self._wake_owner:
            return
        status = answer.status
        hold = self._wake_hold(vm_id)
        hold.until = float("-inf")   # this answer decides the VM's next hold
        # None of these leaves anything to the device token: only fetch_vms decides that.
        if status == 429 or (status == 503 and answer.retry_after is not None):
            wait = self._limited_wait(hold, answer.retry_after)
            hold.until = time.monotonic() + _jittered(wait)
            log.warning("the Muse API limited VM wakes (HTTP %d); the next in %d s or later", status, round(wait))
            return
        if status is not None and (200 <= status < 300 or status in (401, 403, 404)):
            hold.backoff = 0.0   # the API's word on the wake: the limit is over (other answers say nothing)
        if status in (401, 403, 404):
            hold.until = time.monotonic() + _jittered(WAKE_REFUSED_INTERVAL_S)
            if status == 404 and not hold.missing_logged:
                hold.missing_logged = True
                log.warning("the Muse API has no wake for this device's Muse (HTTP 404); opening the Muse app wakes it")
            elif status != 404 and not hold.refusal_logged:
                hold.refusal_logged = True
                log.warning("the Muse API didn't let this device wake its Muse (HTTP %d); "
                            "opening the Muse app wakes it", status)
        elif status is not None:
            log.info("asked the Muse API to wake the VM: HTTP %d", status)

    @staticmethod
    def _limited_wait(hold: _WakeHold, retry_after: float | None) -> float:
        """How long a limited wake (429, or 503 with a Retry-After) holds the next off, before its jitter: its
        Retry-After, at least WAKE_INTERVAL_S and at most WAKE_LIMITED_MAX_S; without one, twice the last such wait
        (the first: twice the floor)."""
        if retry_after is not None:
            return min(max(retry_after, WAKE_INTERVAL_S), WAKE_LIMITED_MAX_S)
        hold.backoff = min((hold.backoff or WAKE_INTERVAL_S) * 2, WAKE_LIMITED_MAX_S)
        return hold.backoff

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
        if self._removed(config.pairing_owner(pairing)):
            return None   # the Muse removed the device: its token is never refreshed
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
                # The same owner: one saved before pairings had ids keeps the one its old token named, so what acts
                # for it meanwhile (a voice call) carries on.
                "pairing_id": config.pairing_owner(pairing),
            }
            with config.owner_lock():
                if config.load_json(config.PAIRING_FILE) != pairing:
                    log.warning("pairing changed while its token rotated; not saving the rotated one")
                    return None   # the loop reads the pairing there is now
                config.save_json(config.PAIRING_FILE, rotated)
            log.info("device token rotated")
            return rotated
        if status == 401:
            self._revoke(config.pairing_owner(pairing))   # nothing more acts for it here, whatever the disk keeps
            try:
                forget_owner_of(pairing)
            except OSError as exc:
                log.warning("could not remove the pairing (%s)", type(exc).__name__)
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

        ``{"op": "call"}`` opens a voice call's channel (``call_register``),
        only for a client running as the service's own account: the call
        registers this session's device on its own connection and passes the
        commands that come there to this service. ``Service._local_call``
        has its records. ``{"op": "revoke", "owner": ...}``, from the same account,
        says the Muse removed the device on a call's connection
        (``Service._local_revoke``).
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
                if isinstance(request, dict) and request.get("op") == "call":
                    await self._local_call(request, reader, writer)
                    return
                if isinstance(request, dict) and request.get("op") == "revoke":
                    reply = self._local_revoke(request, writer)
                elif isinstance(request, dict) and request.get("op") == "muse_name":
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
            session = self._routable()
            if session is None:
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

    async def _local_call(self, request: dict, reader, writer) -> None:
        """Serve one voice call's channel: NDJSON records both ways until the call closes it.

        The call opens it with ``{"op": "call", "vm_id", "node_id", "owner"}``: the VM its own session is connected to,
        and the node and pairing owner it calls for, which must be this session's. To the call:
        ``{"type": "register", "params": ...}`` (this session's registration) or ``{"type": "error"}`` (no commands
        for it, but for its own account the channel stays open to say ``{"type": "revoked"}``), then
        ``{"type": "result", "id", "result"}`` for each command (``{"type": "elsewhere", "id"}`` for one too long for
        the channel, answered on this session instead), ``{"type": "revoked"}`` (the Muse removed the device: the
        call stops at once), ``{"type": "send", "id", "ok"}`` (a result handed over,
        or not) and ``{"type": "handed_back", "ask", "ok"}``. From the call:
        ``{"type": "holding"}`` (its link.register went), ``{"type": "released"}`` (it doesn't hold the device after
        all), ``{"type": "unpaired"}`` (Muse removed the device on its stream), ``{"type": "invoke", "message"}`` (a
        link.invoke Muse sent on the call's connection), ``{"type": "sending", "id"}`` and
        ``{"type": "answered", "id", "sent"}``, ``{"type": "ended"}`` (the call hung up: none of its commands
        starts from then on), ``{"type": "hand_back", "ask"}``, and ``{"type": "reclaim", "ask"}``
        (Muse may have given the call's connection the device after it was handed back), answered with
        ``{"type": "reclaimed", "ask", "ok"}``.

        The commands run as this session's do, while the pairing is the one it runs with. A result goes on the call's
        stream only once handed over (``sending`` → ``send``); one the call says it didn't send, or that was never
        handed over before the channel closed, goes on this session; one handed over goes nowhere else. Only the call
        that registered last hands the device back, on request or by closing the channel without having handed it
        back (its process was killed): this session registers again then. A reclaim registers again too, unless a
        call that registered after this one still holds the device. Commands of the call still waiting for a slot when
        it ends or its channel closes never start, as a session's don't once it has gone (this service answers them
        with an error).
        """
        def record(value) -> bool:
            # Never a line the call can't read (call_register.MAX_LOCAL_LINE): it would lose the channel.
            data = json.dumps(value).encode() + b"\n"
            if len(data) > call_register.MAX_LOCAL_LINE - 1024:
                return False
            writer.write(data)
            return True

        session = self._routable()
        own_account = _peer_uid(writer) == os.geteuid()
        if not own_account:
            refusal = "only the service's own account can place calls for the device"
        elif self._removed(request.get("owner")) or self._removed(self._owner):
            refusal = "the Muse removed this device"
        elif session is None:
            refusal = "not connected to the Muse"
        elif request.get("vm_id") != self._vm_id:
            refusal = "connected to another of the device's Muse VMs"
        elif request.get("owner") != self._owner or request.get("node_id") != session.device.node_id:
            refusal = "connected for another pairing"
        else:
            refusal = None
        if refusal is not None:
            record({"type": "error", "error": refusal})
            if own_account and self._removed(request.get("owner")):
                record({"type": "revoked"})   # the call stops too
            elif own_account and request.get("owner") is not None:
                # No commands for it, but it still hears of a removal for its pairing.
                await self._listen_for_removal(request.get("owner"), reader, writer, record)
                return
            try:
                await asyncio.wait_for(writer.drain(), LOCAL_WRITE_TIMEOUT_S)
            finally:
                writer.close()
            return
        owner, vm_id = self._owner, self._vm_id
        call = object()   # this channel, in _call_holders
        unanswered: dict[object, dict] = {}   # results given to the call that it hasn't said it sent
        sending: set = set()   # of those, the ones the call started sending: never sent again unless it says not
        commands: set[asyncio.Task] = set()
        hand_backs: set[asyncio.Task] = set()
        closed = False
        held_at: list[int] = []   # the _holding count this call's link.register made, once it said so
        ended: list[bool] = []    # the call said it ended (it may still hand back and linger)

        def gone() -> bool:
            return closed or bool(ended)

        async def run(message: dict) -> None:
            # A command still waiting for a slot when the call goes never starts (one already running finishes).
            reply = await answer_invoke(message, run_command=self.run_command, guide=session.device.guide,
                                        slots=self._invoke_slots, guard=lambda: not gone() and self._acts_for(owner) and not gone())
            if reply is None and gone() and message.get("id") and self._acts_for(owner):
                # Not started because the call went: it's still this service's to answer (the call never does).
                reply = {"method": "link.result", "id": message["id"], "ok": False, "error": CALL_GONE_ERROR}
            if reply is None or self._removed(owner):
                return   # not run, or finished after the Muse removed the device: answered nowhere
            if closed or writer.is_closing():
                await self._send_late(reply, owner, vm_id)
                return
            if not record({"type": "result", "id": reply["id"], "result": reply}):
                # Too long for the call's channel: it goes on this session, and the call doesn't answer it.
                record({"type": "elsewhere", "id": reply["id"]})
                await self._send_late(reply, owner, vm_id)
                return
            unanswered[reply["id"]] = reply

        def holds() -> bool:
            return bool(self._call_holders) and self._call_holders[-1] is call

        def release() -> None:
            if call in self._call_holders:
                self._call_holders.remove(call)

        async def hand_back(ask: object) -> None:
            if holds():
                ok = await self._register_again(unless_newer=self._holding)
                if ok:
                    release()
            if not holds():
                ok = True   # a newer call holds the device (it hands it back itself), or this one doesn't
                release()
            if not closed:
                record({"type": "handed_back", "ask": ask, "ok": ok})

        def newer_holder() -> bool:
            # A call that registered after this one and still may hold the device (not one Muse refused).
            return any(self._call_seq.get(holder, 0) > held_at[-1] for holder in self._call_holders)

        async def reclaim(ask: object) -> None:
            # Muse may have given the device to the call's connection after it was handed back (its link.register
            # answered late, or never): register again, unless a call registered after this one still holds it.
            ok = True
            if held_at and not self._removed(owner) and not newer_holder():
                ok = False
                for _ in range(HAND_BACK_TRIES):
                    if await self._register_again(check=lambda: not newer_holder()):
                        ok = True
                        break
                    if newer_holder():
                        ok = True
                        break
            if not closed:
                record({"type": "reclaimed", "ask": ask, "ok": ok})

        record({"type": "register", "params": session.device.register_params()})
        log.info("a voice call takes this device's commands on its own connection")
        self._call_channels[call] = (owner, lambda: (writer.is_closing() or record({"type": "revoked"})))
        try:
            while True:
                line = await reader.readline()
                if not line:
                    break
                message = json.loads(line)
                kind = message.get("type") if isinstance(message, dict) else None
                if kind == "invoke" and isinstance(message.get("message"), dict):
                    task = asyncio.ensure_future(run(message["message"]))
                    commands.add(task)
                    task.add_done_callback(commands.discard)
                elif kind == "sending":
                    # Handed over: from now on the call sends it, unless it says none of it went.
                    granted = message.get("id") in unanswered and not self._removed(owner)
                    if granted:
                        sending.add(message.get("id"))
                    record({"type": "send", "id": message.get("id"), "ok": granted})
                elif kind == "answered":
                    sending.discard(message.get("id"))
                    reply = unanswered.pop(message.get("id"), None)
                    if reply is not None and message.get("sent") is not True:
                        task = asyncio.ensure_future(self._send_late(reply, owner, vm_id))
                        commands.add(task)
                        task.add_done_callback(commands.discard)
                elif kind == "holding":
                    release()
                    self._call_holders.append(call)
                    self._holding += 1
                    held_at.append(self._holding)
                    self._call_seq[call] = self._holding
                elif kind == "released":
                    # Muse refused it, so the device stays where it was; if an older call ceded to this one meanwhile
                    # and has gone, nothing holds it now.
                    was_last = holds()
                    release()
                    if was_last and not self._call_holders:
                        task = asyncio.ensure_future(self._register_again(unless_newer=self._holding))
                        hand_backs.add(task)
                        task.add_done_callback(hand_backs.discard)
                elif kind == "unpaired":
                    # Muse removed the device on the call's connection: nothing more acts for this owner (no command
                    # of any call or of this session starts, nothing is answered, every other call for it stops),
                    # even while the pairing can't be removed from disk.
                    release()
                    self._revoke(owner, heard_on=call)
                elif kind == "hand_back":
                    task = asyncio.ensure_future(hand_back(message.get("ask")))
                    hand_backs.add(task)
                    task.add_done_callback(hand_backs.discard)
                elif kind == "ended":
                    ended.append(True)   # nothing more of this call's starts
                elif kind == "reclaim":
                    task = asyncio.ensure_future(reclaim(message.get("ask")))
                    hand_backs.add(task)
                    task.add_done_callback(hand_backs.discard)
        except Exception as exc:
            log.warning("a voice call's channel failed: %s", type(exc).__name__)
        finally:
            closed = True
            self._call_channels.pop(call, None)
            writer.close()
            for invoke_id, reply in unanswered.items():
                if invoke_id not in sending:
                    await self._send_late(reply, owner, vm_id)
            unanswered.clear()
            if hand_backs:
                await asyncio.gather(*hand_backs, return_exceptions=True)
            vanished_holding = holds()
            release()
            self._call_seq.pop(call, None)
            if vanished_holding:
                log.info("a voice call ended without handing the device back; registering again")
                since = self._holding
                for _ in range(HAND_BACK_TRIES):
                    if await self._register_again(unless_newer=since):
                        break
            # Commands still running answer on this session when they finish.
            if commands:
                await asyncio.gather(*commands, return_exceptions=True)

    async def _register_again(self, unless_newer: int | None = None, *,
                              check: Callable[[], bool] | None = None) -> bool:
        """Take the device back from a voice call's connection: register again on this session. With
        ``unless_newer`` (a ``_holding`` count), nothing goes once a call registered after it; with ``check``, only
        while it holds (each checked right before the registration is sent)."""
        session = self._routable()
        if session is None:
            return False
        if check is None and unless_newer is not None:
            def check() -> bool:
                return self._holding == unless_newer
        return await session.reregister(HAND_BACK_RETRY_S, check=check)

    async def _send_late(self, reply: dict, owner: object, vm_id: object) -> None:
        """Answer a command that came on a voice call's connection on this service's session, while it is still
        connected to the call's VM for the call's pairing."""
        session = self._routable()
        if session is None or self._owner != owner or self._vm_id != vm_id or self._removed(owner):
            log.warning("could not answer a command from a voice call: not connected to the Muse")
            return
        try:
            await session.send(reply)
        except Exception as exc:
            log.warning("could not answer a command from a voice call: %s", type(exc).__name__)

    async def _listen_for_removal(self, owner: object, reader, writer, record) -> None:
        """A call this service lends no commands to keeps its channel only to hear of a removal for its pairing
        (``{"type": "revoked"}``); nothing it sends counts."""
        listener = object()
        self._call_channels[listener] = (owner, lambda: writer.is_closing() or record({"type": "revoked"}))
        try:
            await asyncio.wait_for(writer.drain(), LOCAL_WRITE_TIMEOUT_S)
            while await reader.readline():
                pass
        except (OSError, ValueError, asyncio.TimeoutError):
            pass
        finally:
            self._call_channels.pop(listener, None)
            writer.close()

    def _local_revoke(self, request: dict, writer) -> dict:
        """``{"op": "revoke", "owner"}``: a voice call heard the Muse remove the device (``call_register``). Only for
        the service's own account, as a call's channel is; answered ``{"ok": true}`` once nothing more acts for that
        pairing owner here and every call for it has been told."""
        if _peer_uid(writer) != os.geteuid():
            return {"ok": False, "error": "only the service's own account can say the Muse removed this device"}
        owner = request.get("owner")
        if owner is None:
            return {"ok": False, "error": "expected the pairing owner"}
        self._revoke(owner)
        return {"ok": True}

    def _local_muse_name(self) -> dict:
        session = self._routable()
        if session is None:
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
        session = self._routable()
        if session is None:
            return {"ok": False, "error": "not connected to the Muse"}
        if image is not None:
            def deliver():
                log.info("forwarding a %d-character message and an image to the Muse", len(message))
                return session.send_image(
                    image_bytes, image["mime_type"], session_id,
                    message=message, filename=image.get("filename") or None)
        else:
            def deliver():
                log.info("forwarding a %d-character message to the Muse", len(message))
                return session.send_chat(message, session_id)

        async def send():
            # A wait for the chat or its subscription may outlast the pairing: the message goes only to the session
            # of the pairing there is when it does.
            if self._routable() is not session:
                raise ConnectionError("the pairing changed before the message went; it was not sent")
            return await deliver()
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
        # A reply taken is one message whichever form names it (the canonical rows' "assistant-msg-" prefix or not).
        if (self.after_note or parent in self.user_ids or self.turn._reply_key(message_id) is not None
                or self.turn._reply_key(parent) is not None):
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


def _peer_uid(writer) -> int | None:
    return peer_uid(writer)


def run_service(identity: Identity, executor: Executor, sdk_token: str | None = None,
                make_service=Service) -> None:
    """Serve until a signal stops it, with the local socket, orphans reaped as PID 1 and a crash noted for the next
    run to report. ``make_service`` builds the service from these arguments (a Service subclass, say)."""
    async def main() -> None:
        service = make_service(identity=identity, executor=executor, sdk_token=sdk_token)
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
