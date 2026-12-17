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

"""Register a voice call's own connection as the device, so Muse can use its commands during the call.

Muse takes the device registered on a call's own connection as the calling device: it reads that registration once,
when it admits the call, to list the device's commands for the call, and sends those commands there. It keeps one
connection per device, the newest to register, tells the connection it took the device from nothing, and drops the
device with the stream or connection that holds it.

The commands are the ``musegadget run`` service's: it runs them, as its own account, with its own description. So
while the service is connected for this pairing, a call (:func:`register`):

* asks the service, over its local socket (``{"op": "call", ...}``), for the ``link.register`` it sends: the same
  node, commands and metadata. Only a service connected to the call's own VM, for its pairing and node, lends them;
* opens ``POST /api/gadget/control`` on the call's connection, sends that registration, and waits for Muse's answer
  for at most ``REGISTER_WAIT_S`` from the start (the service's answer included), then places the call whatever the
  answer was;
* passes each ``link.invoke`` that comes on that stream to the service, which runs it as it runs its own, and
  answers on the stream once the service has handed the answer over. An answer none of which went on the stream
  (the stream or connection was gone) goes back to the service, which sends it on its own session; one whose send
  started goes nowhere else (Muse may have it, or part of it), even when the call ends before saying how it went. An
  invoke the service took is the service's to answer: when the call loses its connection to the service, the call
  doesn't answer it too. Nothing on the channel can be over its line limit: an invoke id over
  ``MAX_INVOKE_ID_BYTES`` isn't passed on (the call answers it with an error), and an answer too long for the
  channel goes on the service's own session;
* when the call ends (:meth:`CallRegistration.close`), asks the service to register again (``HAND_BACK_TRIES``
  times, ``HAND_BACK_RETRY_S`` apart, while unanswered), and once it has, ``LINGER_S`` later, closes the stream. A
  stream or connection that ends first has the service register again at once. A call that ends without either
  (its process was killed) leaves the service's local connection closed, and the service registers again then. Only
  the call that registered last hands the device back: an older call ending meanwhile leaves it with the newer one.
  When Muse accepts the call's link.register only after it was handed back, the call's connection may hold the device
  again: the call asks the service at once to register yet again (and closes its stream only once it has); when
  Muse never answered it, the call asks the same once its stream has closed. The service does unless a call
  registered after this one.
* stops at once when Muse removes the device on that stream: nothing more of the call goes, nothing is handed back,
  and the pairing is forgotten once the service has heard. It tells the service on the channel and over a
  connection of its own (``{"op": "revoke"}``), so not through the channel alone: the service runs and answers
  nothing more for that pairing, ends its own session for it and tells every other call for it
  (``{"type": "revoked"}``), even one it lends no commands to (whose channel stays open for this), which stops as
  this one does, all even while the pairing can't be removed from disk. A call that can't reach the service stops
  anyway.

Without a service connected for this pairing nothing could run the commands, so the call registers nothing, as
before, and there is nothing to hand back when it ends.
"""

from __future__ import annotations

import asyncio
import json
import logging
import os
import socket
import struct
import uuid
from pathlib import Path
from typing import Callable

from musegadget.link_client import (
    CONTROL_PATH, CONTROL_SERVICE, MAX_CONTROL_MESSAGE_BYTES, MAX_INBOUND_MESSAGE, LinkSession, MessageDecoder,
    encode_message, printable,
)
from musegadget.streaming import HTTPStatusError

log = logging.getLogger(__name__)

REGISTER_WAIT_S = 1.5
HAND_BACK_TRIES = 3
HAND_BACK_RETRY_S = 1.0
LINGER_S = 0.5
MAX_LOCAL_LINE = 4 * 1024 * 1024 + 64 * 1024   # the service's records: a link.result is far smaller
MAX_FORWARD_BYTES = 4 * 1024 * 1024    # the service's local line limit (service.MAX_LOCAL_REQUEST)
CLOSE_S = 2.0
CLAIM_WAIT_S = 1.0
NO_SERVICE_ERROR = "the device's service stopped before the command finished"
INVALID_ID_ERROR = "the command's id is too long"
MAX_INVOKE_ID_BYTES = 256   # an invoke id the call passes to the service: its answer always fits the channel
REVOKE_WAIT_S = 1.0         # how long a call waits for the service to say it took a removal
_ELSEWHERE = object()       # the service answers this command on its own session


async def register(session: LinkSession, socket_path: Path, *, vm_id: str, owner: object,
                   on_unpaired: Callable[[], None] | None = None, wait: float = REGISTER_WAIT_S) -> CallRegistration:
    """Register the call's connection before the call is placed, for at most ``wait`` s; never raises but on
    cancellation. Close the result when the call ends, before the session closes.

    ``vm_id`` is the VM the call's session is connected to (``muse_api.vm_session_id()``) and ``owner`` its pairing's
    owner (``config.pairing_owner()``): only a service connected to the same VM, for the same pairing and node, lends
    its commands. ``on_unpaired`` runs when Muse removes the device on the call's stream (which, while the call holds
    the device, is where Muse says so) or the service says it did on another connection: it should stop the call at
    once, and forget the pairing, as the service does, once ``removal_reported()`` has returned."""
    registration = CallRegistration(session, vm_id=vm_id, owner=owner, on_unpaired=on_unpaired)
    registration._socket_path = socket_path
    task = asyncio.ensure_future(registration._register(socket_path, wait))
    task.add_done_callback(_log_late_failure)
    registration._register_task = task
    try:
        # Never cancelled at the deadline: a send cut short would end the call's connection. Past it, nothing more
        # starts (_register checks _placed), and a late answer only counts as Muse holding the device.
        await asyncio.wait({task}, timeout=wait)
    except asyncio.CancelledError:
        await registration.close()
        raise
    registration._placed = True
    if task.done():
        if not task.cancelled() and task.exception() is not None:
            log.warning("could not register the call's connection; placing the call without it")
    elif registration._register_sent:
        log.warning("Muse didn't answer the call's link.register within %.1f s; placing the call", wait)
    else:
        log.warning("the device's service didn't answer within %.1f s; placing the call without registering", wait)
    return registration


def peer_uid(writer: asyncio.StreamWriter) -> int | None:
    """The uid of the process on the other end of a local connection, or None when it can't be told."""
    sock = writer.get_extra_info("socket")
    try:
        if hasattr(socket, "SO_PEERCRED"):   # Linux: struct ucred {pid, uid, gid}
            return struct.unpack("iII", sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))[1]
        # macOS and the BSDs: struct xucred {version, uid, ...} at level SOL_LOCAL (0)
        return struct.unpack_from("II", sock.getsockopt(0, socket.LOCAL_PEERCRED, 76))[1]
    except (AttributeError, OSError, struct.error):
        return None


def _log_late_failure(task: asyncio.Task) -> None:
    if not task.cancelled() and task.exception() is not None:
        log.info("the call's registration ended with %s", type(task.exception()).__name__)


class CallRegistration:
    """One call's registration on its own connection (see the module docstring)."""

    def __init__(self, session: LinkSession, *, vm_id: str, owner: object,
                 on_unpaired: Callable[[], None] | None = None) -> None:
        self._session = session
        self._vm_id = vm_id
        self._owner = owner
        self._on_unpaired = on_unpaired
        self._socket_path: Path | None = None
        self._decoder = MessageDecoder()   # the control stream's messages
        self._revoke_task: asyncio.Task | None = None   # telling the service the Muse removed the device
        self._ended = False           # the call said it ended: none of its commands waiting for a slot starts
        self._register_task: asyncio.Task | None = None
        self._placed = False          # the call went ahead: nothing more of the registration starts
        self._closed = False
        self._reader: asyncio.StreamReader | None = None
        self._writer: asyncio.StreamWriter | None = None
        self._channel_open = False
        self._stream = None           # the call's POST /api/gadget/control
        self._stream_open = False
        self._register_id = ""
        self._register_sent = False
        self._answer: asyncio.Future | None = None
        self._accepted: bool | None = None   # Muse's answer: True accepted, False refused, None not (yet) answered
        self._holds = False           # a link.register went that Muse hasn't refused: this connection may hold it
        self._unpaired = False        # Muse removed the device on the stream
        self._results: dict[object, asyncio.Future] = {}   # invokes waiting for the service's link.result, by id
        self._answering: set[asyncio.Task] = set()        # answers being handed over or sent on the stream
        self._claims: dict[object, asyncio.Future] = {}   # results asked of the service to send, by id
        self._tasks: set[asyncio.Task] = set()
        self._hand_back_task: asyncio.Task | None = None
        self._hand_back_reply: asyncio.Future | None = None
        self._hand_back_ask = 0           # which ask _hand_back_reply waits for
        self._handed_back_holding = False  # close() handed the device back while the stream was open
        self._reclaim_task: asyncio.Task | None = None   # registering again after a late acceptance or none
        self._reclaim_reply: asyncio.Future | None = None
        self._reclaim_ask = 0             # which ask _reclaim_reply waits for

    # -- Registering ----------------------------------------------------------

    async def _register(self, socket_path: Path, wait: float) -> None:
        loop = asyncio.get_running_loop()
        self._answer = loop.create_future()
        try:
            self._reader, self._writer = await asyncio.wait_for(
                asyncio.open_unix_connection(str(socket_path), limit=MAX_LOCAL_LINE), wait)
        except (OSError, asyncio.TimeoutError) as exc:
            log.info("no musegadget service to run commands (%s); the call registers no device", type(exc).__name__)
            return
        if peer_uid(self._writer) != os.geteuid():
            # Whatever listens there must be the service, running as this account: it gets the commands' parameters.
            log.warning("the local socket isn't the service's own account; the call registers no device")
            self._writer.close()
            return
        self._channel_open = True
        self._write({"op": "call", "vm_id": self._vm_id, "node_id": self._session.device.node_id,
                     "owner": self._owner})
        # Not bounded by the call's wait: past it the call goes ahead without registering (_placed), but a late
        # answer still opens the channel's reader, so a removal reaches the call.
        line = await self._reader.readline()
        reply = json.loads(line) if line else None
        params = reply.get("params") if isinstance(reply, dict) and reply.get("type") == "register" else None
        if not isinstance(params, dict):
            error = reply.get("error") if isinstance(reply, dict) else None
            log.info("the device's service can't take the call's commands (%s); the call registers no device",
                     printable(error) if isinstance(error, str) else "no answer")
            if isinstance(error, str):
                self._spawn(self._read_channel())   # the channel stays only to hear of a removal
            else:
                self._close_channel()
            return
        self._spawn(self._read_channel())
        if self._placed:
            return
        self._stream = await self._session.stream_request(
            "POST", CONTROL_PATH, service=CONTROL_SERVICE,
            max_buffer_bytes=MAX_INBOUND_MESSAGE + 4, max_send_bytes=MAX_CONTROL_MESSAGE_BYTES,
            read_through_reset=True,   # a message Muse sent just before resetting the stream still counts
            # Each piece is decoded as it arrives, as the service's own control stream is: no size of piece can
            # make the stream drop a complete message (a link.unpaired) it carries before failing.
            on_data=self._on_control_data,
        )
        self._stream_open = True
        self._spawn(self._read_control())
        self._register_id = str(uuid.uuid4())
        message = {"type": "req", "id": self._register_id, "method": "link.register", "params": params}
        if self._placed or len(encode_message(message)) > MAX_CONTROL_MESSAGE_BYTES:
            return
        self._holds = self._register_sent = True
        self._write({"type": "holding"})   # from now on the service registers again if this call goes silently
        if not await self._send(encode_message(message)):
            self._release()
            return
        log.info("sent link.register on the call's connection")
        await self._answer

    def _on_control(self, message: dict) -> None:
        if message.get("method") is None and message.get("id") == self._register_id and self._register_id:
            if self._accepted is not None:
                return   # repeated answers count once
            if message.get("error") or message.get("ok") is False:
                self._accepted = False
                self._release()
                log.warning("Muse refused the call's link.register; the call goes ahead without it")
            else:
                self._accepted = True
                if self._hand_back_task is not None:
                    # Muse took it after the device was handed back: the call's connection may hold it again, so
                    # the service registers once more now, before the stream closes.
                    log.info("Muse accepted the call's link.register after the hand-back; the service registers again")
                    self._start_reclaim()
                else:
                    log.info("registered the call's connection with the Muse")
            self._resolve(self._answer, self._accepted)
        elif message.get("method") == "link.invoke":
            if not self._unpaired:
                self._spawn(self._invoke(message))
        elif message.get("event") in ("link.unpaired", "node.unpaired") and not self._unpaired:
            log.warning("the Muse removed this device")
            # The service hears first, before anything here can wait (on_unpaired's forgetting the pairing waits for
            # removal_reported()): on the channel, and over a connection of its own, so not on the channel alone. It
            # stops acting for the pairing and tells every other call for it.
            self._write({"type": "unpaired"})
            self._revoke_task = asyncio.ensure_future(self._tell_service_removed())
            self._removed()

    def _removed(self) -> None:
        # Terminal: no command after it runs or is answered, and nothing is handed back (the device is gone). The
        # call itself stops (on_unpaired), whether or not the service hears of it, whatever the disk keeps.
        self._unpaired = True
        self._holds = False
        if self._on_unpaired is not None:
            try:
                self._on_unpaired()
            except Exception as exc:
                log.warning("could not forget the pairing: %s", type(exc).__name__)

    async def removal_reported(self) -> None:
        """Once the service has heard of the Muse removing the device from this call (or couldn't be told)."""
        if self._revoke_task is not None:
            await asyncio.wait({self._revoke_task}, timeout=2 * REVOKE_WAIT_S)

    async def _tell_service_removed(self) -> None:
        """``{"op": "revoke"}`` to the service, acknowledged once nothing more acts for the pairing there."""
        if self._socket_path is None:
            return
        writer = None
        try:
            reader, writer = await asyncio.wait_for(asyncio.open_unix_connection(str(self._socket_path)),
                                                    REVOKE_WAIT_S)
            if peer_uid(writer) != os.geteuid():
                return
            writer.write(json.dumps({"op": "revoke", "owner": self._owner}).encode() + b"\n")
            reply = json.loads(await asyncio.wait_for(reader.readline(), REVOKE_WAIT_S) or b"null")
            if not (isinstance(reply, dict) and reply.get("ok") is True):
                log.warning("the device's service didn't take the removal; the call stops anyway")
        except (OSError, ValueError, asyncio.TimeoutError) as exc:
            log.info("couldn't tell the device's service the Muse removed it (%s); the call stops anyway",
                     type(exc).__name__)
        finally:
            if writer is not None:
                writer.close()

    def _on_control_data(self, data: bytes) -> None:
        for message in self._decoder.feed(data):
            self._on_control(message)
        self._decoder.check()   # a bad frame after them still fails the stream, once they have counted

    async def _read_control(self) -> None:
        try:
            await self._stream.wait_response()
            async for _ in self._stream:   # the body goes to _on_control_data as it arrives; this waits for the end
                pass
            log.info("the call's control stream ended")
        except HTTPStatusError as exc:
            log.warning("%s refused on the call's connection: HTTP %d", CONTROL_PATH, exc.status)
            self._release()
        except Exception as exc:
            if not self._closed:
                log.info("the call's control stream closed: %s", type(exc).__name__)
        self._stream_open = False
        self._resolve(self._answer, None)
        if self._holds and not self._closed:
            self._start_hand_back(linger=False)   # it may have held the device: give it back at once

    def _release(self) -> None:
        """This connection doesn't hold the device after all: the service forgets it holds it."""
        if self._holds:
            self._holds = False
            self._write({"type": "released"})

    # -- Commands -------------------------------------------------------------

    async def _invoke(self, message: dict) -> None:
        invoke_id = message.get("id")
        if not isinstance(invoke_id, (str, int)) or isinstance(invoke_id, bool) or not invoke_id:
            return
        if invoke_id in self._results:
            return   # already running: answered once
        if isinstance(invoke_id, str) and len(invoke_id.encode()) > MAX_INVOKE_ID_BYTES:
            # Not passed on: the service's answer must always fit the call's channel.
            data = encode_message({"method": "link.result", "id": invoke_id, "ok": False, "error": INVALID_ID_ERROR})
            if len(data) > MAX_CONTROL_MESSAGE_BYTES or not await self._send(data):
                log.warning("could not answer a command whose id is too long")
            return
        future = asyncio.get_running_loop().create_future()
        self._results[invoke_id] = future
        try:
            forward = {"type": "invoke", "message": message}
            fits = len(json.dumps(forward).encode()) < MAX_FORWARD_BYTES
            from_service = self._channel_open and fits and self._write(forward)
            reply = await future if from_service else None
        finally:
            self._results.pop(invoke_id, None)
        if reply is _ELSEWHERE or (reply is None and from_service):
            # Too long for the channel, or the local connection was lost: the service answers it on its own session.
            return
        if reply is None:
            reply = {"method": "link.result", "id": invoke_id, "ok": False, "error": NO_SERVICE_ERROR}
        answering = asyncio.current_task()
        self._answering.add(answering)
        try:
            data = encode_message(reply)
            sendable = self._stream_open and len(data) <= MAX_CONTROL_MESSAGE_BYTES
            # A result of the service's goes on the stream only once the service has handed it over (it then never
            # sends it itself unless told none of it went); otherwise it stays the service's to send.
            sent = sendable and (not from_service or await self._claim(invoke_id)) and await self._send(data)
        finally:
            self._answering.discard(answering)
        if from_service:
            self._write({"type": "answered", "id": invoke_id, "sent": sent})
        elif not sent:
            log.warning("could not answer a command: no stream and no service")

    async def _claim(self, invoke_id: object) -> bool:
        """Ask the service for a result to send on the stream; True once it has handed it over."""
        claim = asyncio.get_running_loop().create_future()
        self._claims[invoke_id] = claim
        try:
            if not self._write({"type": "sending", "id": invoke_id}):
                return False
            await asyncio.wait({claim}, timeout=CLAIM_WAIT_S)
            return claim.done() and claim.result() is True
        finally:
            self._claims.pop(invoke_id, None)

    async def _send(self, data: bytes) -> bool:
        """Send one encoded message on the stream; True once any of it may have gone (never sent again)."""
        if not self._stream_open or self._stream is None:
            return False
        return await self._stream.send_whole(data, check=self._check_stream_open)

    def _check_stream_open(self) -> None:
        # Under the send lock: Muse may have ended the stream while this waited, even before the reader saw it
        # (nothing more goes on it).
        if not self._stream_open or self._stream.ended:
            raise ConnectionError("the call's control stream ended")

    # -- The service's channel ------------------------------------------------

    def _write(self, value: dict) -> bool:
        if not self._channel_open or self._writer is None or self._writer.is_closing():
            return False
        self._writer.write(json.dumps(value).encode() + b"\n")
        return True

    async def _read_channel(self) -> None:
        try:
            while True:
                line = await self._reader.readline()
                if not line:
                    break
                record = json.loads(line)
                if not isinstance(record, dict):
                    continue
                if record.get("type") == "result":
                    result = record.get("result")
                    future = self._results.get(record.get("id"))
                    if (future is not None and isinstance(result, dict) and result.get("method") == "link.result"
                            and result.get("id") == record.get("id")):
                        self._resolve(future, result)
                elif record.get("type") == "elsewhere":
                    self._resolve(self._results.get(record.get("id")), _ELSEWHERE)
                elif record.get("type") == "revoked" and not self._unpaired:
                    log.warning("the Muse removed this device (on another call's connection)")
                    self._removed()
                elif record.get("type") == "send":
                    self._resolve(self._claims.get(record.get("id")), record.get("ok") is True)
                elif record.get("type") == "handed_back" and record.get("ask") == self._hand_back_ask:
                    self._resolve(self._hand_back_reply, record.get("ok") is True)
                elif record.get("type") == "reclaimed" and record.get("ask") == self._reclaim_ask:
                    self._resolve(self._reclaim_reply, record.get("ok") is True)
        except Exception as exc:
            if not self._closed:
                log.warning("lost the device's service during the call (%s)", type(exc).__name__)
        finally:
            # Closed both ways, so the service sees it at once: it answers what it took on, and takes the device back.
            self._close_channel()
            for future in list(self._results.values()):
                self._resolve(future, None)
            for claim in list(self._claims.values()):
                self._resolve(claim, False)
            self._resolve(self._hand_back_reply, False)
            self._resolve(self._reclaim_reply, False)

    def _close_channel(self) -> None:
        self._channel_open = False
        if self._writer is not None:
            self._writer.close()

    # -- Handing the device back ----------------------------------------------

    def _start_hand_back(self, *, linger: bool) -> asyncio.Task:
        if self._hand_back_task is None:
            self._hand_back_task = asyncio.ensure_future(self._hand_back(linger))
        return self._hand_back_task

    async def _hand_back(self, linger: bool) -> None:
        loop = asyncio.get_running_loop()
        handed_back = False
        for _ in range(HAND_BACK_TRIES):
            if not self._channel_open:
                break
            self._hand_back_reply = loop.create_future()
            self._hand_back_ask += 1
            asked = loop.time()
            self._write({"type": "hand_back", "ask": self._hand_back_ask})
            await asyncio.wait({self._hand_back_reply}, timeout=HAND_BACK_RETRY_S)
            if self._hand_back_reply.done() and self._hand_back_reply.result():
                handed_back = True
                break
            await asyncio.sleep(max(HAND_BACK_RETRY_S - (loop.time() - asked), 0))
        if handed_back:
            log.info("the device's service registered again")
            if linger and self._stream_open:
                await asyncio.sleep(LINGER_S)   # commands answered within it still go on the stream
        else:
            log.warning("the device's service didn't register again after the call")

    def _start_reclaim(self) -> asyncio.Task:
        if self._reclaim_task is None:
            self._reclaim_task = asyncio.ensure_future(self._reclaim())
        return self._reclaim_task

    async def _reclaim(self) -> None:
        """Have the service register again: Muse may have given the call's connection the device after it was handed
        back (the service doesn't if a call registered after this one)."""
        if not self._channel_open:
            return
        self._reclaim_reply = asyncio.get_running_loop().create_future()
        self._reclaim_ask += 1
        self._write({"type": "reclaim", "ask": self._reclaim_ask})
        await asyncio.wait({self._reclaim_reply}, timeout=HAND_BACK_TRIES * HAND_BACK_RETRY_S + CLOSE_S)
        if not (self._reclaim_reply.done() and self._reclaim_reply.result()):
            log.warning("the device's service didn't register again after the call's late registration")

    # -- Closing --------------------------------------------------------------

    def ending(self) -> None:
        """The call is hanging up: none of its commands still waiting for a slot starts from now on (the service
        answers them with an error). ``close()`` does this too."""
        if not self._ended:
            self._ended = True
            self._write({"type": "ended"})

    async def close(self) -> None:
        """Hand the device back if the call's connection may hold it, then close the stream and the channel."""
        if self._closed:
            return
        self.ending()
        try:
            if self._register_task is not None and not self._register_task.done():
                self._placed = True
                self._resolve(self._answer, None)
                await asyncio.wait({self._register_task}, timeout=CLOSE_S)
            if self._holds and self._stream_open:
                self._handed_back_holding = True
                await self._start_hand_back(linger=True)
            elif self._hand_back_task is not None:
                await self._hand_back_task
        finally:
            self._closed = True
            if self._reclaim_task is not None:   # a late acceptance: the service registers again before the close
                await asyncio.wait({self._reclaim_task}, timeout=HAND_BACK_TRIES * HAND_BACK_RETRY_S + CLOSE_S)
            await self._close_stream()
            # Muse never answered the call's link.register: it may still take it before the stream's close, so the
            # service registers again after it.
            if (self._register_sent and not self._unpaired and self._accepted is None and self._handed_back_holding
                    and self._reclaim_task is None):
                await self._start_reclaim()
            # Answers already on their way finish and report it, so the service sends none twice; the rest are the
            # service's once the channel closes.
            if self._answering:
                await asyncio.wait(set(self._answering), timeout=CLOSE_S)
            if self._revoke_task is not None:
                await asyncio.wait({self._revoke_task}, timeout=2 * REVOKE_WAIT_S)
            self._close_channel()
            tasks = [t for t in (self._register_task, self._hand_back_task, *self._tasks) if t is not None]
            for task in tasks:
                task.cancel()
            # Bounded: an answer stuck in a send ends when the caller closes the connection after this.
            if tasks:
                await asyncio.wait(tasks, timeout=CLOSE_S)

    async def _close_stream(self) -> None:
        stream, self._stream_open = self._stream, False
        if stream is None:
            return
        try:
            await asyncio.wait_for(stream.aclose(), CLOSE_S)
        except Exception as exc:
            log.info("could not close the call's control stream (%s)", type(exc).__name__)

    # -- Helpers --------------------------------------------------------------

    def _spawn(self, coroutine) -> None:
        task = asyncio.ensure_future(coroutine)
        self._tasks.add(task)
        task.add_done_callback(self._tasks.discard)

    @staticmethod
    def _resolve(future: asyncio.Future | None, value) -> None:
        if future is not None and not future.done():
            future.set_result(value)
