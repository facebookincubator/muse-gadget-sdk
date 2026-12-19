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

"""One control session with a Muse VM.

Opens a WebSocket to ``/v1/noise`` with the per-VM bearer in an Authorization
header, runs the Noise XX handshake, then opens a long-lived ``POST
/api/gadget/control`` stream on the VM's Gadget API service. Both directions
of that stream carry JSON messages, each prefixed with its length as a
little-endian u32:

* device → VM: ``link.register`` (capabilities), then ``link.result`` for
  each invoke;
* VM → device: the register reply, ``link.invoke`` requests, and events such
  as ``link.unpaired``.

Everything else the device asks of the Muse goes as separate requests on the
same session, to the Gadget API too: messages to the main chat
(:meth:`LinkSession.send_chat`, ``POST /api/gadget/chat/messages``), its live
events (``GET /api/gadget/chat/events``) and speech (``POST
/api/gadget/voice/speak``). The Gadget API serves only the owner's main chat,
so a side chat (a ``session_id``) still goes to the VM's daemon, at
``/chat/stream`` and ``/chat/subscribe``.
"""

from __future__ import annotations

import asyncio
import base64
import enum
import functools
import json
import logging
import re
import struct
import time
import uuid
from collections import deque
from dataclasses import dataclass
from contextlib import asynccontextmanager
from typing import AsyncIterator, Callable, Sequence
from urllib.parse import quote

from musegadget import device_guide, tls
from musegadget.muse_api import MAX_REDIRECTS, same_origin, user_agent
from musegadget.noise import Header, NoiseTransport, NoiseXXInitiator
from musegadget.streaming import MAX_BUFFER_BYTES, MAX_BUFFER_CHUNKS, StreamingRequest

log = logging.getLogger(__name__)

NOISE_PATH = "/v1/noise"
# The Gadget API's Noise service (SERVICE_GADGET), which serves every /api/gadget/ path.
GADGET_SERVICE = "gadget"
CONTROL_PATH = "/api/gadget/control"
CONTROL_SERVICE = GADGET_SERVICE
# The Gadget API's discovery call, which carries the Muse's name.
GADGET_ME_PATH = "/api/gadget/me"
CHAT_MESSAGES_PATH = "/api/gadget/chat/messages"
CHAT_EVENTS_PATH = "/api/gadget/chat/events"
SPEAK_PATH = "/api/gadget/voice/speak"
# A side chat's turns and events, on the daemon (SERVICE_DAEMON): the Gadget API has no side chats.
SIDE_CHAT_PATH = "/chat/stream"
SIDE_CHAT_EVENTS_PATH = "/chat/subscribe"
# What speak() can ask for, and the content type each comes as.
SPEECH_FORMATS = {"mp3": "audio/mpeg", "pcm16": "audio/L16;rate=24000;channels=1"}
APP_ID = "musegadget"
REQUEST_TIMEOUT_S = 60
MAX_RESPONSE_BYTES = 1024 * 1024
HANDSHAKE_TIMEOUT_S = 20
PING_INTERVAL_S = 20
MAX_CONCURRENT_INVOKES = 4
MAX_INBOUND_MESSAGE = 4 * 1024 * 1024
RECEIVE_FRAMES_PER_TURN = 32
RECEIVE_BYTES_PER_TURN = 64 * 1024
# Documented VM limit: 256 KiB per device control message. Include the u32
# length prefix in our budget, conservatively, not just the JSON payload.
MAX_CONTROL_MESSAGE_BYTES = 256 * 1024
REGISTER_ID_BYTES = 36  # str(uuid.uuid4())
MAX_CHAT_EVENT_BYTES = 256 * 1024
MAX_STREAM_BUFFER_BYTES = 1024 * 1024
MAX_TTS_BUFFER_BYTES = 8 * 1024 * 1024
STREAM_CHUNK_BYTES = 16 * 1024
MAX_VOICE_BYTES = 2 * 1024 * 1024
MAX_IMAGE_BYTES = 2 * 1024 * 1024
IMAGE_MIME_TYPES = ("image/jpeg", "image/png", "image/gif", "image/webp")
REQUEST_CHUNK_BYTES = 16 * 1024
MAX_INLINE_REQUEST_BYTES = 64 * 1024
# Matches JavaScript's encodeURIComponent, as the firmware does.
_URI_COMPONENT_SAFE = "-_.!~*'()"
DEFAULT_MODEL_ID = "muse-gadget-linux"
DEFAULT_MODEL_NAME = "Linux gadget"
MAX_MODEL_NAME_BYTES = 128
_MODEL_ID = re.compile(r"[a-z0-9-]{1,64}")
# Printable ASCII without " or \, so link.register never escapes it.
_MODEL_NAME = re.compile(r"[ !#-\[\]-~]{1,%d}" % MAX_MODEL_NAME_BYTES)


def check_model(model_id: str, model_name: str, guide: str | None) -> None:
    """Raise ValueError for a model id, name or guide outside protocols/DEVICE.md's rules."""
    if not isinstance(model_id, str) or not _MODEL_ID.fullmatch(model_id):
        raise ValueError("model_id must be 1 to 64 lowercase letters, digits and hyphens")
    if not isinstance(model_name, str) or not _MODEL_NAME.fullmatch(model_name):
        raise ValueError(f"model_name must be 1 to {MAX_MODEL_NAME_BYTES} printable ASCII characters, "
                         'without " or \\')
    if guide is not None:
        device_guide.check(guide)


class Outcome(enum.Enum):
    CLOSED = "closed"               # connection ended; reconnect normally
    AUTH_REJECTED = "auth_rejected"  # edge refused the VM bearer; re-fetch VMs
    FORBIDDEN = "forbidden"         # authenticated but not allowed right now
    UNREACHABLE = "unreachable"     # the edge couldn't reach the VM (asleep, say); wake it
    UNPAIRED = "unpaired"           # the Muse removed this device
    STOPPED = "stopped"


@dataclass(frozen=True)
class DeviceDescription:
    node_id: str
    display_name: str
    version: str
    commands: dict
    model_id: str = DEFAULT_MODEL_ID
    model_name: str = DEFAULT_MODEL_NAME
    guide: str | None = None

    def __post_init__(self) -> None:
        check_model(self.model_id, self.model_name, self.guide)

    def register_params(self) -> dict:
        commands = self.commands
        if self.guide is not None:
            commands = {**commands, device_guide.COMMAND: device_guide.SPEC}
        return {
            "node_id": self.node_id,
            "display_name": self.display_name,
            "platform": "linux",
            "version": self.version,
            "device_family": "gadget",
            "model_id": self.model_id,
            "metadata": {"model_name": self.model_name},
            "is_wakeup_supported": False,
            "commands_v2": commands,
        }

    def register_message(self, request_id: str) -> dict:
        return {"type": "req", "id": request_id, "method": "link.register",
                "params": self.register_params()}


def encode_message(obj: dict) -> bytes:
    data = json.dumps(obj, separators=(",", ":")).encode()
    return struct.pack("<I", len(data)) + data


class MessageDecoder:
    """Splits the control stream into length-prefixed JSON messages.

    A message may span body chunks, so bytes are buffered until complete. A
    framing error (a length over ``MAX_INBOUND_MESSAGE``) never loses the
    complete messages before it: ``feed()`` returns them, and the error raises
    from the next ``feed()`` or ``check()`` (at once when there were none).
    """

    def __init__(self) -> None:
        self._buf = bytearray()
        self._error: ValueError | None = None

    def check(self) -> None:
        """Raise the framing error the messages ``feed()`` last returned came before, if any."""
        if self._error is not None:
            raise self._error

    def feed(self, data: bytes) -> list[dict]:
        self.check()
        self._buf += data
        messages = []
        while len(self._buf) >= 4:
            (length,) = struct.unpack_from("<I", self._buf)
            if length > MAX_INBOUND_MESSAGE:
                self._error = ValueError(f"inbound message too large: {length}")
                self._buf.clear()
                if not messages:
                    self.check()
                break
            if len(self._buf) < 4 + length:
                break
            raw = bytes(self._buf[4:4 + length])
            del self._buf[:4 + length]
            if not raw:
                continue  # keepalive
            try:
                message = json.loads(raw)
            except (ValueError, RecursionError):  # malformed, overdeep, or non-UTF-8 JSON
                log.warning("dropping malformed control message (%d bytes)", length)
                continue
            if isinstance(message, dict):
                messages.append(message)
        return messages


def validate_app_id(app_id: str) -> str:
    """Voice app identity is fixed for the entire Noise connection."""
    if app_id == "hatch-web":
        return app_id
    if (isinstance(app_id, str) and app_id.isascii() and app_id.isdecimal()
            and len(app_id) <= 19 and 0 < int(app_id) <= (1 << 63) - 1):
        return str(int(app_id))
    raise ValueError("app ID must be a positive int64 or hatch-web")


def noise_url(noise_host: str, vm_id: str, app_id: str | None = None) -> str:
    url = f"wss://{noise_host}{NOISE_PATH}?vm_id={quote(vm_id, safe=_URI_COMPONENT_SAFE)}"
    if app_id is not None:
        url += "&app_id=" + quote(validate_app_id(app_id), safe="")
    return url


@dataclass(frozen=True)
class SideChat:
    session_id: str
    exists: bool    # False: Muse has no chat with this ID yet; the first send_chat to it creates it


# The event types of the Gadget API's main chat stream, besides its opening "subscribed".
GADGET_CHAT_EVENTS = ("delta.message_start", "delta.text_append", "delta.message_done",
                      "message.assistant", "agent.status", "task.status")


def gadget_chat_event(record: dict) -> dict | None:
    """One record of ``GET /api/gadget/chat/events`` as the chat event ``subscribe_chat`` yields, or None.

    The Gadget API writes each event as one flat record, ``{"event": ..., "seq": ..., <its fields>}``. A side
    chat's events (and ``MuseTurn``) carry the fields in a ``payload``, so they go there. ``message.assistant``'s
    ``text`` is the message as the owner's apps show it: the ``display_text`` a side chat's row carries.
    """
    name = record.get("event")
    if name not in GADGET_CHAT_EVENTS:
        return None
    payload = {key: value for key, value in record.items() if key not in ("event", "seq")}
    if name == "message.assistant":
        payload["display_text"] = payload.pop("text", None)
    event = {"type": "event", "event": name, "payload": payload}
    if "seq" in record:
        event["seq"] = record["seq"]
    return event


class _ChatLines:
    """Splits a chat event stream into its lines, each at most ``MAX_CHAT_EVENT_BYTES``."""

    def __init__(self) -> None:
        self._buffered = bytearray()

    def feed(self, chunk: bytes) -> list[bytes]:
        lines = []
        for part in chunk.splitlines(keepends=True):
            self._buffered += part
            if len(self._buffered) > MAX_CHAT_EVENT_BYTES:
                raise ValueError("Muse chat event exceeds 256 KiB")
            if self._buffered.endswith(b"\n"):
                lines.append(bytes(self._buffered))
                self._buffered.clear()
        return lines

    def rest(self) -> list[bytes]:
        """A last line the stream ended without its newline, if any."""
        rest, self._buffered = bytes(self._buffered), bytearray()
        return [rest] if rest else []


def _json_object(raw: bytes) -> dict | None:
    if not raw.strip():
        return None
    try:
        value = json.loads(raw)
    except (ValueError, RecursionError):  # malformed, overdeep, or non-UTF-8 JSON
        log.warning("dropping malformed chat event (%d bytes)", len(raw))
        return None
    return value if isinstance(value, dict) else None


def check_image(image_bytes: bytes, mime_type: str) -> None:
    """Raise ``ValueError`` unless ``LinkSession.send_image`` takes this picture."""
    if mime_type not in IMAGE_MIME_TYPES:
        raise ValueError("images must be JPEG, PNG, GIF or WebP")
    if not image_bytes:
        raise ValueError("the image is empty")
    if len(image_bytes) > MAX_IMAGE_BYTES:
        raise ValueError(f"the image is {len(image_bytes):,} bytes; images must be 2 MiB or less")


_NOT_RUN = object()   # a command whose session's pairing was gone when it would have started (_invoke)


class LinkSession:
    def __init__(
        self,
        *,
        noise_host: str,
        vm_id: str,
        vm_auth_token: str,
        device: DeviceDescription,
        run_command: Callable[[str, dict, int | None], dict],
        connect=None,
        invoke_slots: asyncio.Semaphore | None = None,
        app_id: str | None = None,
        register_device: bool = True,
        owner_guard: Callable[[], bool] | None = None,
    ) -> None:
        self._url = noise_url(noise_host, vm_id, app_id)
        self._register_device = register_device
        # Whether the pairing this session runs with is still the saved one (Service, voice-call): asked under the send
        # lock right before anything is encrypted, and in the worker thread right before a command Muse sent starts.
        # False: nothing more goes on this session and no command of its runs, even one that waited for the lock, a
        # slot or a worker while the pairing changed. What sends outside the session (a video call's media) asks
        # owned() before each send.
        self._owner_guard = owner_guard
        self._transport_ready = asyncio.Event()
        self._token = vm_auth_token
        self._device = device
        self._run_command = run_command
        self._connect = connect
        self._send_lock = asyncio.Lock()
        self._invokes = invoke_slots if invoke_slots is not None else asyncio.Semaphore(MAX_CONCURRENT_INVOKES)
        self._tasks: set[asyncio.Task] = set()
        self._stream_id = 0
        self._register_id = ""
        self._requests: dict[int, _Request | StreamingRequest] = {}
        self._streams: dict[int, HttpStream] = {}
        self._running = False
        self.registered = asyncio.Event()
        self.chat_subscribed = asyncio.Event()
        self._registration_changed = asyncio.Event()
        self._registration_error: Exception | None = None
        self._closed = False
        self._used = False
        self.registered_at: float | None = None
        # The Muse's name, read once after the session registers. None until
        # then, or when the VM doesn't answer with one.
        self.muse_name: str | None = None

    async def run(self, stop: asyncio.Event) -> Outcome:
        if self._used:
            raise ValueError("a LinkSession can only run once")
        self._used = True
        self.registered.clear()
        self.chat_subscribed.clear()
        ws = None
        reader = stopper = None
        try:
            try:
                ws = await self._open()
            except _UpgradeRejected as rejected:
                log.warning("VM refused connection: HTTP %d", rejected.status)
                return Outcome.AUTH_REJECTED if rejected.status == 401 else Outcome.FORBIDDEN
            except _VmUnreachable as unreachable:
                log.warning("could not reach the VM: HTTP %d", unreachable.status)
                return Outcome.UNREACHABLE
            self._ws = ws
            self._transport = await asyncio.wait_for(self._handshake(ws), HANDSHAKE_TIMEOUT_S)
            self._running = True
            if self._register_device:
                await self._open_control_stream()
            reader = asyncio.ensure_future(self._read_loop())
            self._transport_ready.set()
            stopper = asyncio.ensure_future(stop.wait())
            done, _ = await asyncio.wait({reader, stopper}, return_when=asyncio.FIRST_COMPLETED)
            if stopper in done:
                return Outcome.STOPPED
            return reader.result()
        finally:
            self._running = False
            self._closed = True
            self.registered.clear()
            self.chat_subscribed.clear()
            self._transport_ready.set()
            self._registration_changed.set()
            tasks = [t for t in (reader, stopper, *self._tasks) if t is not None]
            for task in tasks:
                task.cancel()
            for request in self._requests.values():
                request.fail(ConnectionError("session ended"))
            self._requests.clear()
            for stream in self._streams.values():
                stream.fail(ConnectionError("session ended"))
            self._streams.clear()
            # Close before joining writers stalled by network backpressure.
            if ws is not None:
                try:
                    await asyncio.wait_for(ws.close(), 2)
                except Exception:
                    log.warning("could not close Noise connection")
            if tasks:
                await asyncio.gather(*tasks, return_exceptions=True)

    async def wait_transport_ready(self, timeout: float = HANDSHAKE_TIMEOUT_S) -> None:
        """Wait for the authenticated upgrade, Noise handshake and receive loop.

        With register_device=False no control stream or link.register is sent;
        this preserves another connection's registration for the same device.
        """
        await asyncio.wait_for(self._transport_ready.wait(), timeout)
        if self._closed or not hasattr(self, "_transport"):
            raise ConnectionError("Noise transport did not become ready")

    async def wait_registered(self, timeout: float = HANDSHAKE_TIMEOUT_S) -> None:
        """Wait for the registration ACK, not merely an open WebSocket."""
        if not self._register_device:
            raise ValueError("device registration is disabled on this session")
        await asyncio.wait_for(self._registration_changed.wait(), timeout)
        if self._registration_error is not None:
            raise self._registration_error
        if self._closed or self.registered_at is None:
            raise ConnectionError("session ended before registration")

    # -- Connection setup -----------------------------------------------------

    async def _open(self):
        if not self.owned():
            raise ConnectionError("this session's pairing is gone; its bearer isn't sent")
        connect = self._connect
        headers = {"Authorization": f"Bearer {self._token}"}
        if connect is not None:
            return await connect(self._url, headers)
        from websockets.exceptions import InvalidStatus

        try:
            return await _connect_within_origin()(
                self._url,
                additional_headers=headers,
                user_agent_header=user_agent(),
                compression=None,
                open_timeout=HANDSHAKE_TIMEOUT_S,
                ping_interval=PING_INTERVAL_S,
                ping_timeout=PING_INTERVAL_S,
                max_size=128 * 1024,
                ssl=tls.client_context(),
                create_connection=_owned_connection(self.owned),
            )
        except InvalidStatus as exc:
            status = exc.response.status_code
            if status in (401, 403):
                raise _UpgradeRejected(status) from None
            # A 502, 503 or 504 from the edge: it couldn't reach the VM. A
            # suspended VM has no route until something wakes it. Any other
            # 5xx (a 500, say) is the edge's own trouble, which no wake fixes.
            if status in (502, 503, 504):
                raise _VmUnreachable(status) from None
            raise

    async def _handshake(self, ws) -> NoiseTransport:
        if not self.owned():
            raise ConnectionError("this session's pairing is gone; no handshake for it")
        initiator = NoiseXXInitiator()
        initiator.initialize()
        await ws.send(initiator.write_message1())
        msg2 = await ws.recv()
        if isinstance(msg2, str):
            raise ConnectionError("Noise handshake got a text frame")
        initiator.read_message2(bytes(msg2))
        if not self.owned():
            raise ConnectionError("this session's pairing is gone; no handshake for it")
        # The bearer already authenticated us at the upgrade; message 3
        # carries an empty payload.
        await ws.send(initiator.write_message3())
        send, recv = initiator.split()
        log.info("Noise session established")
        return NoiseTransport(send, recv)

    async def _open_control_stream(self) -> None:
        encrypted = await self._send_encrypted(
            lambda: self._transport.start_stream_request(
                "POST", CONTROL_PATH, service=CONTROL_SERVICE),
        )
        self._stream_id = encrypted.stream_id
        self._register_id = str(uuid.uuid4())
        message = self._device.register_message(self._register_id)
        if len(encode_message(message)) > MAX_CONTROL_MESSAGE_BYTES:
            raise ValueError("link.register exceeds the VM's control message budget")
        await self.send(message)
        log.info("sent link.register as %s", self._device.node_id)

    # -- Device-originated requests -------------------------------------------

    async def send_chat(
        self, message: str, session_id: str | None = None, *, output_modality: str = "text",
    ) -> dict:
        """Post a user message to the Muse from this device.

        Without ``session_id`` it goes to the owner's main chat through the
        Gadget API, which takes the device's identity from the connection.
        ``session_id`` targets a side chat instead; an id the Muse has not
        seen before starts a new one. Pass ``output_modality="voice"`` to ask
        for a reply written to be spoken.
        """
        if session_id:
            return await self._post_side_chat({
                "message": message, "output_modality": output_modality, "session_id": session_id,
            })
        return await self._post_turn({"text": message, "output_modality": output_modality})

    async def send_voice(
        self, wav_bytes: bytes, session_id: str | None = None, *, message: str = "",
        output_modality: str | None = None,
    ) -> dict:
        """Post a WAV voice note, optionally including instructions in ``message``.

        The text reaches Muse first, then the note. Muse chooses its usual
        reply format unless ``output_modality`` is set.
        """
        if not wav_bytes or len(wav_bytes) > MAX_VOICE_BYTES:
            raise ValueError("voice note must contain at most 2 MiB of WAV audio")
        voice = {
            "type": "file", "mime_type": "audio/wav", "filename": "voice_note.wav",
            "data_base64": base64.b64encode(wav_bytes).decode("ascii"),
        }
        return await self._post_with_items(message, voice, session_id, output_modality)

    async def send_image(
        self, image_bytes: bytes, mime_type: str, session_id: str | None = None, *,
        message: str = "", filename: str | None = None, output_modality: str = "text",
    ) -> dict:
        """Post a picture for Muse to look at, with ``message`` as its text.

        ``mime_type`` must be one of ``IMAGE_MIME_TYPES`` and the picture at
        most 2 MiB. The text reaches Muse first, then the picture.
        """
        check_image(image_bytes, mime_type)
        image = {
            "type": "image", "mime_type": mime_type,
            "data_base64": base64.b64encode(image_bytes).decode("ascii"),
        }
        if filename:
            image["filename"] = filename
        return await self._post_with_items(message, image, session_id, output_modality)

    async def _post_with_items(self, message: str, item: dict, session_id: str | None,
                               output_modality: str | None) -> dict:
        """Post ``message`` with one voice note or picture, to the main chat or the side chat ``session_id``."""
        if session_id:
            # The daemon reads only the items of a request that has any, so the text goes first as its own item.
            text = [{"type": "text", "text": message}] if message.strip() else []
            request_body = {"message": message, "items": text + [item], "session_id": session_id}
            if output_modality is not None:
                request_body["output_modality"] = output_modality
            return await self._post_side_chat(request_body)
        # The Gadget API puts a turn's text before its items itself.
        request_body = {"items": [item]}
        if message.strip():
            request_body["text"] = message
        if output_modality is not None:
            request_body["output_modality"] = output_modality
        return await self._post_turn(request_body)

    @staticmethod
    def _http_headers(headers: Sequence[Header] = ()) -> list[Header]:
        return [
            *headers,
            Header("x-request-id", str(uuid.uuid4())),
            Header("x-app-id", APP_ID),
        ]

    async def _post_turn(self, request_body: dict) -> dict:
        """``POST /api/gadget/chat/messages``: one turn on the main chat. Its result names the turn's ``message_id``."""
        return await self._post_json(CHAT_MESSAGES_PATH, request_body, GADGET_SERVICE)

    async def _post_side_chat(self, request_body: dict) -> dict:
        """``POST /chat/stream`` on the daemon, for a side chat; it names this device (``device_id``) itself."""
        return await self._post_json(SIDE_CHAT_PATH, {**request_body, "device_id": self._device.node_id}, "daemon")

    async def _post_json(self, path: str, request_body: dict, service: str) -> dict:
        if not self._running:
            raise ConnectionError("Muse session is not connected")
        return await self._request(
            "POST", path, json.dumps(request_body).encode(),
            headers=self._http_headers([Header("Content-Type", "application/json")]),
            timeout=REQUEST_TIMEOUT_S, finish_sends=True, service=service,
        )

    async def request(self, method: str, path: str, body: bytes = b"", *,
                      headers=None, timeout: float = REQUEST_TIMEOUT_S,
                      service: str = "daemon") -> dict:
        """Buffered request for small JSON replies, including call cleanup.

        ``service`` names the VM backend: ``"daemon"``, or ``"gadget"``
        (``GADGET_SERVICE``) for the Gadget API under ``/api/gadget/``.
        """
        return await self._request(method, path, body, headers=headers, timeout=timeout,
                                   service=service)

    async def _read_muse_name(self) -> None:
        """Read the Muse's name from the Gadget API, once per session.

        A refusal or a failure only leaves ``muse_name`` unset; it never ends
        the session.
        """
        try:
            reply = await self.request("GET", GADGET_ME_PATH, headers=self._http_headers(),
                                       service=GADGET_SERVICE)
        except Exception as exc:
            log.warning("could not read the Muse's name: %s", type(exc).__name__)
            return
        response = reply["response"]
        result = response.get("result") if isinstance(response, dict) else None
        name = result.get("muse_name") if isinstance(result, dict) else None
        if not reply["ok"]:
            log.warning("could not read the Muse's name: HTTP %d", reply["status"])
        elif isinstance(name, str) and name.strip():
            self.muse_name = name
            log.info("the Muse is called %s", printable(name))
        else:
            log.warning("the VM's reply carried no name for the Muse")

    async def _request(self, method: str, path: str, body: bytes, *,
                       headers, timeout: float, finish_sends: bool = False,
                       service: str = "daemon") -> dict:
        send = self._send_complete if finish_sends else self._send_encrypted
        upload_in_parts = len(body) > MAX_INLINE_REQUEST_BYTES
        request = _Request(asyncio.get_running_loop().create_future())
        stream_id = None

        def encrypt():
            nonlocal stream_id
            if upload_in_parts:
                encrypted = self._transport.start_stream_request(
                    method, path, service=service, headers=headers)
            else:
                encrypted = self._transport.encrypt_http_request(
                    method, path, body, service=service, headers=headers)
            stream_id = encrypted.stream_id
            self._requests[stream_id] = request
            return encrypted

        completed = False
        try:
            await send(encrypt)
            if upload_in_parts:
                for offset in range(0, len(body), REQUEST_CHUNK_BYTES):
                    part = body[offset:offset + REQUEST_CHUNK_BYTES]
                    await send(lambda: self._transport.encrypt_body_chunk(
                        stream_id, part, service=service, end_body=offset + len(part) == len(body),
                    ))
            status, response = await asyncio.wait_for(request.done, timeout)
            completed = True
        finally:
            if stream_id is not None:
                self._requests.pop(stream_id, None)
            if not request.done.done():
                request.done.cancel()
            elif not request.done.cancelled():
                request.done.exception()  # retrieve send-time failures too
            if not completed and stream_id is not None and not self._closed:
                try:
                    await asyncio.wait_for(self._send_encrypted(
                        lambda: self._transport.encrypt_reset(
                            stream_id, service=service, reason="request ended"),
                    ), 1)
                except Exception:
                    log.warning("could not reset abandoned request")
        try:
            decoded = json.loads(response) if response else None
        except (ValueError, UnicodeError, RecursionError):
            decoded = response.decode("utf-8", errors="replace")[:2000]
        return {"ok": 200 <= status < 300, "status": status, "response": decoded}

    @asynccontextmanager
    async def stream_http(
        self, method: str, path: str, body: bytes = b"", *, headers: Sequence[Header] = (),
        max_buffer_bytes: int = MAX_STREAM_BUFFER_BYTES, service: str = "daemon",
    ) -> AsyncIterator[HttpStream]:
        """Open a bounded HTTP response stream; closing it cancels its request.

        The response status and headers are available on entry. Consumers
        iterate byte chunks without holding up the control stream. Pending
        chunks coalesce into 16 KiB buffers. A consumer that exceeds its byte
        budget fails independently; the default budget is 1 MiB. ``service``
        names the VM backend, as for ``request``.
        """
        if not self._running:
            raise ConnectionError("Muse session is not connected")
        stream = HttpStream(max_buffer_bytes, service)
        stream_id = None

        def encrypt():
            nonlocal stream_id
            encrypted = self._transport.encrypt_http_request(
                method, path, body, service=service, headers=self._http_headers(headers),
            )
            stream_id = encrypted.stream_id
            self._streams[stream_id] = stream
            return encrypted

        try:
            await self._send_complete(encrypt)
            await asyncio.wait_for(stream.ready, REQUEST_TIMEOUT_S)
            yield stream
        finally:
            if stream_id is not None:
                self._streams.pop(stream_id, None)
                if not stream.ended and not stream.reset_requested:
                    stream.reset_requested = True
                    await self._reset_stream(stream_id, service)
            stream.close()

    async def open_side_chat(self, session_id: str) -> SideChat:
        """Look up the side chat ``session_id`` without reading its events.

        Raises :class:`HttpStreamError` when Muse answers with anything but
        success or 404.
        """
        path = SIDE_CHAT_EVENTS_PATH
        body = json.dumps({"session_id": session_id}).encode()
        async with self.stream_http("POST", path, body, headers=[
            Header("Content-Type", "application/json"), Header("Accept", "application/x-ndjson"),
        ]) as stream:
            if 200 <= stream.status < 300:
                exists = True
            elif stream.status == 404:
                exists = False
            else:
                raise HttpStreamError(stream.status, path)
        return SideChat(session_id, exists)

    async def subscribe_chat(
        self, session_id: str | None = None, *, opened: asyncio.Event | None = None,
    ) -> AsyncIterator[dict]:
        """Yield Muse chat events, each a dict with ``type: "event"``, ``event``, ``payload`` and ``seq``.

        The main chat's come from the Gadget API (``GET
        /api/gadget/chat/events``), as :func:`gadget_chat_event` reads them;
        a side chat's from the daemon's ``POST /chat/subscribe``, as they
        are. ``opened`` is set once Muse accepts this subscription, so events
        from then on reach it.
        """
        if session_id:
            path, method, service = SIDE_CHAT_EVENTS_PATH, "POST", "daemon"
            body = json.dumps({"session_id": session_id}).encode()
            headers = [Header("Content-Type", "application/json"), Header("Accept", "application/x-ndjson")]
        else:
            path, method, service, body = CHAT_EVENTS_PATH, "GET", GADGET_SERVICE, b""
            headers = [Header("Accept", "application/x-ndjson")]
        async with self.stream_http(method, path, body, headers=headers, service=service) as stream:
            if not 200 <= stream.status < 300:
                raise HttpStreamError(stream.status, path)
            if session_id:
                self._chat_opened(opened)   # the daemon's stream is live once it answers
            try:
                lines = _ChatLines()
                async for chunk in stream:
                    for line in lines.feed(chunk):
                        event = self._chat_event(line, session_id, opened)
                        if event is not None:
                            yield event
                for line in lines.rest():
                    event = self._chat_event(line, session_id, opened)
                    if event is not None:
                        yield event
            finally:
                self.chat_subscribed.clear()

    def _chat_event(self, line: bytes, session_id: str | None, opened: asyncio.Event | None) -> dict | None:
        """The chat event one line of ``subscribe_chat``'s stream carries, if any."""
        record = _json_object(line)
        if record is None:
            return None
        if session_id:
            return record if record.get("type") == "event" else None
        if record.get("event") == "subscribed":
            # The Gadget API writes this first, once the subscription is live.
            self._chat_opened(opened)
            return None
        return gadget_chat_event(record)

    def _chat_opened(self, opened: asyncio.Event | None) -> None:
        self.chat_subscribed.set()
        if opened is not None:
            opened.set()

    async def speak(self, text: str, *, audio_format: str = "mp3") -> AsyncIterator[bytes]:
        """Yield ``text`` spoken in the Muse's voice, as Muse produces it.

        ``audio_format`` is ``"mp3"`` or ``"pcm16"`` (16-bit mono PCM at
        24 kHz, as voice calls play it). The text goes to no chat and never
        reaches the agent: to speak a reply, pass its text.
        """
        if audio_format not in SPEECH_FORMATS:
            raise ValueError("audio_format must be mp3 or pcm16")
        body = json.dumps({"text": text, "format": audio_format, "stream": True}).encode()
        async with self.stream_http("POST", SPEAK_PATH, body, headers=[
            Header("Content-Type", "application/json"), Header("Accept", SPEECH_FORMATS[audio_format]),
        ], max_buffer_bytes=MAX_TTS_BUFFER_BYTES, service=GADGET_SERVICE) as stream:
            if not 200 <= stream.status < 300:
                raise HttpStreamError(stream.status, SPEAK_PATH)
            async for chunk in stream:
                yield chunk

    async def _reset_stream(self, stream_id: int, service: str) -> None:
        if not self._running:
            return
        try:
            await self._send_complete(
                lambda: self._transport.encrypt_reset(stream_id, service=service, reason="consumer closed"),
            )
        except Exception:
            log.debug("could not cancel closed Muse stream", exc_info=True)

    async def stream_request(self, method: str, path: str, *, headers=None,
                             max_buffer_bytes: int = MAX_BUFFER_BYTES,
                             max_buffer_chunks: int = MAX_BUFFER_CHUNKS,
                             service: str = "daemon") -> StreamingRequest:
        """Open a request whose body stays open; ``service`` names the VM backend, as for ``request``."""
        if max_buffer_bytes < 1 or max_buffer_chunks < 1:
            raise ValueError("stream limits must be positive")
        stream = None

        def encrypt():
            nonlocal stream
            encrypted = self._transport.start_stream_request(method, path, service=service, headers=headers)
            stream = StreamingRequest(self, encrypted.stream_id,
                                      max_buffer_bytes=max_buffer_bytes,
                                      max_buffer_chunks=max_buffer_chunks, service=service)
            self._requests[encrypted.stream_id] = stream
            return encrypted

        try:
            await self._send_encrypted(encrypt)
        except BaseException:
            if stream is not None:
                self._requests.pop(stream.stream_id, None)
            raise
        return stream

    # -- Sending --------------------------------------------------------------

    async def send(self, message: dict) -> None:
        if not self._register_device:
            raise ValueError("no device control stream on this session")
        await self._send_complete(lambda: self._transport.encrypt_body_chunk(
            self._stream_id, encode_message(message), service=CONTROL_SERVICE,
        ))

    async def _send_complete(self, encrypt):
        # Chat/TTS cancellation finishes the current batch, then resets only its
        # stream. Duplex voice sends instead fail the connection if interrupted.
        sender = asyncio.ensure_future(self._send_encrypted(encrypt))
        self._tasks.add(sender)
        sender.add_done_callback(self._tasks.discard)
        cancelled = False
        while True:
            try:
                await asyncio.shield(sender)
                break
            except asyncio.CancelledError:
                cancelled = True
                if sender.done():
                    break
            except Exception:
                if not cancelled:
                    raise
                break
        if cancelled:
            if not sender.cancelled():
                sender.exception()
            raise asyncio.CancelledError
        return sender.result()

    def owned(self) -> bool:
        """Whether this session still acts for the pairing it started with (owner_guard; without one, always)."""
        return self._owner_guard is None or bool(self._owner_guard())

    async def _send_encrypted(self, encrypt, *, check=None):
        # Encryption advances the Noise nonce: acquire the lock BEFORE encrypting
        # so concurrent requests and cancelled sends cannot reorder ciphertext.
        async with self._send_lock:
            if self._closed:
                raise ConnectionError("session closed")
            if not self.owned():
                raise ConnectionError("this session's pairing is gone; nothing more is sent on it")   # no nonce used
            if check is not None:
                check()  # No nonce consumed: a stale stream need not fail the session.
            try:
                result = encrypt()
                frames = result.frames if hasattr(result, "frames") else result
                for frame in frames:
                    await self._ws.send(frame)
                return result
            except BaseException:
                # Delivery is now ambiguous; never reuse this cipher state.
                self._closed = True
                self._running = False
                for request in self._requests.values():
                    request.fail(ConnectionError("send failed"))
                for stream in self._streams.values():
                    stream.fail(ConnectionError("send failed"))
                try:
                    await asyncio.wait_for(self._ws.close(), 2)
                except Exception:
                    log.warning("could not close failed Noise connection")
                raise

    # -- Receiving ------------------------------------------------------------

    async def _read_loop(self) -> Outcome:
        decoder = MessageDecoder()
        received_frames = received_bytes = 0
        while True:
            if (received_frames >= RECEIVE_FRAMES_PER_TURN
                    or received_bytes >= RECEIVE_BYTES_PER_TURN):
                # A buffered recv() may not yield to response consumers or writers.
                await asyncio.sleep(0)
                received_frames = received_bytes = 0
            try:
                raw = await self._ws.recv()
            except Exception as exc:
                log.info("control connection closed: %s", exc)
                return Outcome.CLOSED
            received_frames += 1
            received_bytes += len(raw)
            if isinstance(raw, str):
                log.warning("ignoring text frame on Noise connection")
                continue
            frame = self._transport.decrypt_frame(bytes(raw))
            if frame is None:
                continue
            if not self._register_device or frame.stream_id != self._stream_id:
                stream = self._streams.get(frame.stream_id)
                if stream is not None:
                    if not stream.on_frame(frame):
                        stream.reset_requested = True
                        task = asyncio.ensure_future(self._reset_stream(frame.stream_id, stream.service))
                        self._tasks.add(task)
                        task.add_done_callback(self._tasks.discard)
                else:
                    self._requests.get(frame.stream_id, _NO_REQUEST).on_frame(frame)
                continue
            if frame.kind == "reset":
                log.warning("control stream reset: %s", frame.value.reason)
                return Outcome.CLOSED
            if frame.kind == "response":
                if not 200 <= frame.value.status < 300:
                    log.warning("%s refused: HTTP %d", CONTROL_PATH, frame.value.status)
                    return Outcome.FORBIDDEN if frame.value.status == 403 else Outcome.CLOSED
                data, ended = frame.value.body, frame.value.end_body
            else:
                data, ended = frame.value.data, frame.value.end_body
            for message in decoder.feed(data):
                outcome = self._handle(message)
                if outcome is not None:
                    return outcome
            decoder.check()   # a framing error after them still ends the session
            if ended:
                log.info("control stream ended by VM")
                return Outcome.CLOSED

    def _handle(self, message: dict) -> Outcome | None:
        if message.get("id") == self._register_id and message.get("method") is None:
            if message.get("error") or message.get("ok") is False:
                self._registration_error = ConnectionError("link registration rejected")
                self._registration_changed.set()
                log.error("link.register rejected")
                return Outcome.FORBIDDEN
            else:
                first = self.registered_at is None
                self.registered_at = time.monotonic()
                self.registered.set()
                log.info("registered with the Muse")
                if first:
                    task = asyncio.ensure_future(self._read_muse_name())
                    self._tasks.add(task)
                    task.add_done_callback(self._tasks.discard)
            self._registration_changed.set()
            return None
        event = message.get("event")
        if event in ("link.unpaired", "node.unpaired"):
            log.warning("the Muse removed this device")
            return Outcome.UNPAIRED
        if message.get("method") == "link.invoke":
            task = asyncio.ensure_future(self._invoke(message))
            self._tasks.add(task)
            task.add_done_callback(self._tasks.discard)
        return None

    async def _invoke(self, message: dict) -> None:
        invoke_id = message.get("id")
        command = message.get("command") or ""
        params = message.get("params") if isinstance(message.get("params"), dict) else {}
        timeout_ms = message.get("timeout_ms") or None
        if not invoke_id:
            return
        if not isinstance(command, str):
            await self.send({"method": "link.result", "id": invoke_id,
                             "ok": False, "error": "command must be a string"})
            return
        shown = printable(command)
        log.info("invoke %s", shown)
        if command == device_guide.COMMAND and self._device.guide is not None:
            result = {"ok": True, "payload": device_guide.payload(self._device.guide)}
            log.info("%s %s in 0 ms", shown, describe_result(result))
            await self.send({"method": "link.result", "id": invoke_id, **result})
            return
        await self._invokes.acquire()
        started = time.monotonic()
        guard = self._owner_guard

        def run_owned():
            # When it starts, not when it was queued (a busy pool holds it): never for a pairing that's gone.
            if guard is not None and not guard():
                return _NOT_RUN
            return self._run_command(command, params, timeout_ms)
        try:
            worker = asyncio.get_running_loop().run_in_executor(None, run_owned)
        except BaseException:
            self._invokes.release()
            raise

        def finished(future: asyncio.Future) -> None:
            self._invokes.release()
            # Observe failures even when the disconnected session no longer waits.
            if not future.cancelled():
                future.exception()

        worker.add_done_callback(finished)
        try:
            # Cancelling this session cannot stop a running command thread. Keep its
            # slot until it really finishes, including across service reconnects.
            result = await asyncio.shield(worker)
            if result is _NOT_RUN:
                log.info("%s not run: this session's pairing is gone", shown)
                return
            summary = describe_result(result)
            # Validate JSON before leaving the callback boundary. Sending
            # remains outside so a broken transport is never retried as a
            # command error.
            encode_message({"method": "link.result", "id": invoke_id, **result})
        except Exception as exc:
            # Callback failures belong to this invocation. Log only the
            # exception type: its text can contain parameters or credentials.
            # Cancellation and other BaseExceptions still propagate, and
            # transport failures remain outside this boundary.
            result = {"ok": False, "error": "command failed"}
            summary = f"failed ({printable(type(exc).__name__)})"
        log.info("%s %s in %d ms", shown, summary,
                 (time.monotonic() - started) * 1000)
        await self.send({"method": "link.result", "id": invoke_id, **result})


def printable(text: str) -> str:
    """text with control characters replaced, so it can't forge log lines."""
    return "".join(ch if ch.isprintable() else "?" for ch in text)


def describe_result(result: dict) -> str:
    """How an invoke ended, for the log. Never its parameters, output or error,
    which can echo them."""
    if not result.get("ok"):
        return "failed"
    payload = result.get("payload")
    if isinstance(payload, dict) and isinstance(payload.get("exit_code"), int):
        timed_out = ", timed out" if payload.get("timed_out") else ""
        return f"ok, exit {payload['exit_code']}{timed_out}"
    return "ok"


class HttpStreamError(ConnectionError):
    """Muse refused an HTTP request carried by the Noise session."""

    def __init__(self, status: int, path: str) -> None:
        super().__init__(f"Muse request {path} failed: HTTP {status}")
        self.status = status
        self.path = path


class RequestRejected(ConnectionError):
    """Muse refused a ``send_chat``, ``send_voice`` or ``send_image`` request."""

    def __init__(self, status: int | None) -> None:
        super().__init__(f"Muse rejected conversation request: HTTP {status}")
        self.status = status


def acknowledgement(result: dict) -> dict:
    """Muse's acknowledgement in a ``send_chat``, ``send_voice`` or ``send_image`` result.

    Raises :class:`RequestRejected` when Muse refused the request, and
    ``ValueError`` when it accepted it without an acknowledgement.
    """
    if not result.get("ok"):
        raise RequestRejected(result.get("status"))
    response = result.get("response")
    if not isinstance(response, dict):
        raise ValueError("Muse did not acknowledge the request")
    return response


class HttpStream:
    """Response headers and bounded byte chunks dispatched by the reader."""

    def __init__(self, max_buffer_bytes: int = MAX_STREAM_BUFFER_BYTES, service: str = "daemon") -> None:
        self.ready = asyncio.get_running_loop().create_future()
        self.service = service   # the Noise service its request addressed, which a reset must name too
        self.status = 0
        self.headers: list[Header] = []
        self.ended = False
        self.reset_requested = False
        self._finished = False
        self._chunks: deque[bytearray] = deque()
        self._available = asyncio.Event()
        self._error: Exception | None = None
        self._buffered = 0
        self._max_buffer_bytes = max_buffer_bytes

    def on_frame(self, frame) -> bool:
        if self._finished:
            return True
        if frame.kind == "reset":
            self.ended = True
            self.fail(ConnectionError("Muse response stream reset"))
            return True
        if frame.kind == "response":
            self.status = frame.value.status
            self.headers = list(frame.value.headers)
            if not self.ready.done():
                self.ready.set_result(None)
            data, ended = frame.value.body, frame.value.end_body
        else:
            if not self.ready.done():
                self.fail(ConnectionError("Muse response body arrived without headers"))
                return False
            data, ended = frame.value.data, frame.value.end_body
        if data:
            if self._buffered + len(data) > self._max_buffer_bytes:
                self.fail(BufferError("Muse response consumer fell behind"))
                return False
            self._buffered += len(data)
            offset = 0
            if self._chunks and len(self._chunks[-1]) < STREAM_CHUNK_BYTES:
                take = min(len(data), STREAM_CHUNK_BYTES - len(self._chunks[-1]))
                self._chunks[-1].extend(data[:take])
                offset = take
            while offset < len(data):
                self._chunks.append(bytearray(data[offset:offset + STREAM_CHUNK_BYTES]))
                offset += STREAM_CHUNK_BYTES
            self._available.set()
        if ended:
            self.ended = self._finished = True
            self._available.set()
        return True

    def fail(self, error: Exception) -> None:
        if self._finished:
            return
        self._finished = True
        if not self.ready.done():
            self.ready.set_exception(error)
        self._drain()
        self._error = error
        self._available.set()

    def _drain(self) -> None:
        self._chunks.clear()
        self._buffered = 0

    def close(self) -> None:
        if not self.ready.done():
            self.ready.cancel()
        self._finished = True
        self._error = None
        self._drain()
        self._available.set()

    def __aiter__(self) -> HttpStream:
        return self

    async def __anext__(self) -> bytes:
        while True:
            if self._chunks:
                chunk = self._chunks.popleft()
                self._buffered -= len(chunk)
                return bytes(chunk)
            if self._error is not None:
                raise self._error
            if self._finished:
                raise StopAsyncIteration
            self._available.clear()
            await self._available.wait()


class _Request:
    """Collects the response to one request stream."""

    def __init__(self, done: asyncio.Future) -> None:
        self.done = done
        self.status = 0
        self.body = bytearray()

    def fail(self, error: Exception) -> None:
        if not self.done.done():
            self.done.set_exception(error)

    def on_frame(self, frame) -> None:
        if self.done.done():
            return
        if frame.kind == "reset":
            self.done.set_exception(ConnectionError(f"stream reset: {frame.value.reason}"))
            return
        if frame.kind == "response":
            if self.status or not 100 <= frame.value.status <= 599:
                self.fail(ValueError("invalid or duplicate response head"))
                return
            self.status = frame.value.status
            data, ended = frame.value.body, frame.value.end_body
        elif frame.kind == "body_chunk" and self.status:
            data, ended = frame.value.data, frame.value.end_body
        else:
            self.fail(ValueError("response body before head"))
            return
        if len(self.body) + len(data) > MAX_RESPONSE_BYTES:
            self.done.set_exception(ValueError("response too large"))
            return
        self.body += data
        if ended:
            self.done.set_result((self.status, bytes(self.body)))


class _NoRequest:
    def on_frame(self, frame) -> None:
        pass


_NO_REQUEST = _NoRequest()


@functools.lru_cache(maxsize=None)
def _connect_within_origin():
    """websockets' ``connect``, following a redirect only within the origin.

    The upgrade carries the VM bearer, which websockets 15 sends on to
    another wss origin. A refused redirect raises: a failed connection, not a
    rejected bearer.
    """
    from websockets.asyncio.client import connect
    from websockets.exceptions import InvalidStatus

    if not callable(getattr(connect, "process_redirect", None)):
        raise RuntimeError("this websockets can't be kept from following redirects")

    class Connect(connect):
        redirects_followed = 0

        def process_redirect(self, exc):
            try:
                target = super().process_redirect(exc)
            except Exception:       # a Location websockets can't take
                target = None
            if target is exc:       # not a redirect
                return exc
            status = exc.response.status_code if isinstance(exc, InvalidStatus) else 0
            # websockets' own refusals and parse errors name the target; raise the 3xx instead.
            if not isinstance(target, str) or not same_origin(self.uri, target):
                log.warning("HTTP %d: not following a redirect to another origin", status)
                return exc
            if self.redirects_followed >= MAX_REDIRECTS:
                log.warning("HTTP %d: not following more than %d redirects", status, MAX_REDIRECTS)
                return exc
            self.redirects_followed += 1
            return target

    return Connect


def _owned_connection(owned: Callable[[], bool]):
    """websockets' client connection, asking ``owned`` once the network
    connection is open, right before each upgrade request (a redirect's
    too) carries the bearer."""
    from websockets.asyncio.client import ClientConnection

    if not callable(getattr(ClientConnection, "handshake", None)):
        raise RuntimeError("this websockets has no upgrade step to check the pairing at")

    class OwnedConnection(ClientConnection):
        async def handshake(self, *args, **kwargs):
            if not owned():
                raise ConnectionError("this session's pairing is gone; its bearer isn't sent")
            return await super().handshake(*args, **kwargs)

    return OwnedConnection


class _UpgradeRejected(Exception):
    def __init__(self, status: int) -> None:
        super().__init__(status)
        self.status = status


class _VmUnreachable(Exception):
    def __init__(self, status: int) -> None:
        super().__init__(status)
        self.status = status
