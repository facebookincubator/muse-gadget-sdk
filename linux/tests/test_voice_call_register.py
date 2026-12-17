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

"""A voice call registers the device on its own connection, with the running service's commands.

The service runs in its own thread and event loop, as its own process would, against one fake VM connection; the
voice-call command runs against another. Both are real Noise sessions.
"""

from __future__ import annotations

import asyncio
import collections
import json
import os
import queue
import socket
import tempfile
import threading
import time
import wave
from pathlib import Path
from types import SimpleNamespace

import pytest

from musegadget import cli, config, identity, muse_api, service as service_module
from musegadget.executor import Account, Executor
from musegadget.identity import Identity
from musegadget.link_client import DeviceDescription, LinkSession, MessageDecoder, encode_message
from musegadget.noise import ApplicationResponse, BodyChunk, Reset, ServiceFrame
from musegadget.service import Service
from test_link_client import FakeVm, Pipe
from test_streaming import chunk, response
from test_voice_call import TONE, cavd, line

COMMANDS = {
    "lamp.on": {"description": "Turn on the lamp", "required": {}, "optional": {}},
    "slow.task": {"description": "Take a while", "required": {}, "optional": {}},
    "long.answer": {"description": "Answer at length", "required": {}, "optional": {}},
}


class ServiceThread:
    """``musegadget run`` in its own thread, connected to a fake VM that accepts every registration."""

    def __init__(self, socket_path: Path) -> None:
        self.socket_path = socket_path
        self.release = threading.Event()   # lets slow.task finish
        self.main: queue.Queue = queue.Queue()   # (time, message) on the service's control stream after it registered
        self.registered = threading.Event()
        self.registration: dict | None = None
        self.commands: list[str] = []
        self.connections = 0   # the service's own sessions so far
        self._vm: FakeVm | None = None
        self._loop: asyncio.AbstractEventLoop | None = None
        self._service: Service | None = None
        self._thread = threading.Thread(target=lambda: asyncio.run(self._main()), daemon=True)

    def start(self) -> None:
        self._thread.start()
        assert self.registered.wait(5), "the service never registered"

    def stop(self) -> None:
        self.release.set()
        if self._loop is not None and self._service is not None:
            self._loop.call_soon_threadsafe(self._service.stop)
        self._thread.join(10)

    def run_command(self, name: str, params: dict) -> dict:
        self.commands.append(name)
        if name == "slow.task":
            assert self.release.wait(10)
        if name == "long.answer":
            return {"ok": True, "payload": {"text": "x" * 100_000}}
        return {"ok": True, "payload": {"command": name, "params": params}}

    def send_main(self, message: dict) -> None:
        """Send a message on the service's own control stream, as its VM."""
        asyncio.run_coroutine_threadsafe(self._vm.send_message(message), self._loop).result(5)

    async def connect(self) -> Pipe:
        self.connections += 1
        to_device, to_vm = asyncio.Queue(), asyncio.Queue()
        vm = self._vm = FakeVm(Pipe(to_vm, to_device))
        self._vm_task = asyncio.ensure_future(self._serve(vm))
        return Pipe(to_device, to_vm)

    async def _serve(self, vm: FakeVm) -> None:
        await vm.handshake()
        await vm.accept_control_stream()
        register = await vm.next_message()
        self.registration = register["params"]
        await vm.send_message({"type": "res", "id": register["id"], "ok": True})
        self.registered.set()
        while True:
            try:
                message = await vm.next_message()
            except ConnectionError:   # the service stopped
                return
            self.main.put((time.monotonic(), message))
            if message.get("method") == "link.register":
                await vm.send_message({"type": "res", "id": message["id"], "ok": True})

    async def _main(self) -> None:
        owner = self

        class Gadget(Service):
            def describe(self):
                return DeviceDescription(self.identity.node_id, "Lamp", "2.0", COMMANDS)

            def run_command(self, name, params, timeout_ms=None):
                return owner.run_command(name, params)

        self._loop = asyncio.get_running_loop()
        self._service = Gadget(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        server = await self._service.serve_local(self.socket_path)
        try:
            await self._service.run()
        finally:
            server.close()

    def next_main(self, timeout: float = 5, *, method: str | None = None, ident: str | None = None):
        """The next message the service sent on its own control stream that matches, with when it came."""
        deadline = time.monotonic() + timeout
        while True:
            at, message = self.main.get(timeout=max(deadline - time.monotonic(), 0.01))
            if (method is None or message.get("method") == method) and (ident is None or message.get("id") == ident):
                return at, message


class CallVm:
    """The VM end of the call's connection: every frame the call sends, by stream."""

    def __init__(self, ws: Pipe) -> None:
        self.vm = FakeVm(ws)
        self.requests: asyncio.Queue = asyncio.Queue()
        self.frames: dict[int, asyncio.Queue] = collections.defaultdict(asyncio.Queue)
        self.decoders: dict[int, MessageDecoder] = collections.defaultdict(MessageDecoder)
        self.pending: dict[int, collections.deque] = collections.defaultdict(collections.deque)
        self.control_messages: list[dict] = []

    async def start(self) -> None:
        await self.vm.handshake()
        self._reader = asyncio.ensure_future(self._read())

    async def _read(self) -> None:
        while True:
            try:
                frame = await self.vm.next_frame()
            except Exception:
                return
            if frame.kind == "request":
                await self.requests.put(frame)
            else:
                self.frames[frame.stream_id].put_nowait(frame)

    async def request(self, timeout: float = 5):
        return await asyncio.wait_for(self.requests.get(), timeout)

    async def frame(self, stream_id: int, timeout: float = 5):
        return await asyncio.wait_for(self.frames[stream_id].get(), timeout)

    async def message(self, stream_id: int, timeout: float = 5) -> dict:
        while not self.pending[stream_id]:
            frame = await self.frame(stream_id, timeout)
            assert frame.kind == "body_chunk", frame.kind
            for message in self.decoders[stream_id].feed(frame.value.data):
                self.control_messages.append(message)
                self.pending[stream_id].append(message)
        return self.pending[stream_id].popleft()

    async def send_message(self, stream_id: int, message: dict) -> None:
        await self.vm.send_frame(ServiceFrame.body_chunk(stream_id, BodyChunk(data=encode_message(message))))

    async def admit(self) -> int:
        """Admit the voice call; returns its media stream."""
        media = await self.request()
        assert media.value.path.startswith("/voice/realtime?")
        start = json.loads((await self.frame(media.stream_id)).value.data)
        assert json.loads((await self.frame(media.stream_id)).value.data)["type"] == "hatch.voice.capability.offer"
        await response(self.vm, media.stream_id, line({"type": "hatch.voice.session",
                       "call_id": start["call_id"], "session_id": "synthetic-session"}))
        assert json.loads((await self.frame(media.stream_id)).value.data)["type"] == "input_audio_buffer.append"
        return media.stream_id

    async def hang_up(self, media: int) -> None:
        await chunk(self.vm, media, line(cavd()), end=True)
        end = await self.request()
        assert end.value.path == "/voice/end-call"
        await response(self.vm, end.stream_id, b'{"ok":true,"result":{"ok":true}}', end=True)

    async def take_control(self) -> tuple[int, dict]:
        """Accept the call's control stream; returns it and the link.register it sent."""
        control = await self.request()
        assert (control.value.verb, control.value.path) == ("POST", "/api/gadget/control")
        await response(self.vm, control.stream_id)
        register = await self.message(control.stream_id)
        assert register["method"] == "link.register"
        return control.stream_id, register


@pytest.fixture
def paired(monkeypatch):
    with tempfile.TemporaryDirectory(dir="/tmp") as tmp:   # AF_UNIX paths are short on macOS
        monkeypatch.setenv(config.STATE_DIR_ENV, str(Path(tmp) / "state"))
        monkeypatch.setenv(config.CUSTOM_SERVER_HOSTS_ENV, "1")
        monkeypatch.setenv(config.SOCKET_ENV, str(Path(tmp) / "mg.sock"))
        ident = identity.load_or_create()
        config.save_pairing({"access_token": "synthetic", "refresh_token": "r", "noise_host": "noise.example",
                             "access_token_saved_at": int(time.time()), "node_id": ident.setup_node_id})
        vms = [{"vm_id": "target", "vm_name": "muse", "vm_auth_token": "synthetic-vm-token", "is_default": True},
               {"vm_id": "other", "vm_name": "muse 2", "vm_auth_token": "synthetic-vm-token-2", "is_default": False}]
        monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda *a: (vms, 200))
        in_wav = Path(tmp) / "in.wav"
        with wave.open(str(in_wav), "wb") as wav:
            wav.setparams((1, 2, 24000, 0, "NONE", "not compressed"))
            wav.writeframes(TONE)
        yield SimpleNamespace(tmp=Path(tmp), socket=Path(tmp) / "mg.sock", in_wav=in_wav)


def run_call(paired, monkeypatch, service: ServiceThread | None, script, vm_id: str = "target") -> int:
    """Run ``musegadget voice-call`` with ``script(call_vm)`` as the VM end of its connection."""
    served = []

    async def open_either(self):
        if self._register_device:   # the service's own session, in its thread
            return await service.connect()
        incoming, outgoing = asyncio.Queue(), asyncio.Queue()
        call = CallVm(Pipe(outgoing, incoming))

        async def serve():
            await call.start()
            await script(call)

        served.append(asyncio.ensure_future(serve()))
        return Pipe(incoming, outgoing)

    monkeypatch.setattr(LinkSession, "_open", open_either)
    if service is not None:
        service.start()
    code = cli.main(["voice-call", "--vm-id", vm_id, "--in-wav", str(paired.in_wav),
                     "--out-wav", str(paired.tmp / "out.wav")])
    assert served and served[0].done()
    served[0].result()   # the script's own assertions
    return code


def test_a_call_registers_the_services_device_before_admission_and_answers_its_commands(paired, monkeypatch):
    service = ServiceThread(paired.socket)
    closed = []

    async def script(call):
        control, register = await call.take_control()
        assert register["params"] == service.registration   # the same node, commands and metadata
        assert call.requests.empty()   # nothing admitted before the registration
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        media = await call.admit()
        await call.send_message(control, {"method": "link.invoke", "id": "inv-1", "command": "lamp.on",
                                          "params": {"level": 3}})
        assert await call.message(control) == {
            "method": "link.result", "id": "inv-1", "ok": True,
            "payload": {"command": "lamp.on", "params": {"level": 3}},
        }
        await call.hang_up(media)
        frame = await call.frame(control)
        assert frame.kind == "reset"
        closed.append(time.monotonic())

    try:
        assert run_call(paired, monkeypatch, service, script) == 0
        # The service took the device back before the call's control stream closed.
        handed_back, _ = service.next_main(method="link.register")
        assert handed_back < closed[0]
        assert service.commands == ["lamp.on"]
    finally:
        service.stop()


@pytest.mark.parametrize("answer", ["refused", "unanswered"])
def test_a_call_goes_ahead_when_its_registration_is_refused_or_unanswered(paired, monkeypatch, answer):
    service = ServiceThread(paired.socket)
    waited = []

    async def script(call):
        control, register = await call.take_control()
        sent = time.monotonic()
        if answer == "refused":
            await call.send_message(control, {"type": "res", "id": register["id"], "ok": False,
                                              "error": "refused"})
        media = await call.admit()
        waited.append(time.monotonic() - sent)
        await call.hang_up(media)

    try:
        assert run_call(paired, monkeypatch, service, script) == 0
        if answer == "refused":
            assert waited[0] < 1.0
        else:
            assert 1.2 <= waited[0] < 3.0
    finally:
        service.stop()


def test_a_late_acceptance_after_the_hand_back_has_the_service_register_again_before_the_close(paired, monkeypatch):
    # Muse answers the call's link.register only once the call has handed the device back (in its linger): the
    # call's connection holds it again, so the service registers once more, before the call's stream closes (the
    # device is never left unregistered).
    service = ServiceThread(paired.socket)
    accepted, closed = [], []

    async def script(call):
        control, register = await call.take_control()
        media = await call.admit()   # placed unanswered
        await call.hang_up(media)
        loop = asyncio.get_running_loop()
        await loop.run_in_executor(None, lambda: service.next_main(method="link.register"))   # the hand-back
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        accepted.append(time.monotonic())
        assert (await call.frame(control)).kind == "reset"
        closed.append(time.monotonic())

    try:
        assert run_call(paired, monkeypatch, service, script) == 0
        again, _ = service.next_main(3, method="link.register")
        assert accepted[0] < again < closed[0]
    finally:
        service.stop()


def test_a_call_whose_link_register_muse_never_answered_has_the_service_register_after_the_close(
        paired, monkeypatch):
    # Muse may still take an unanswered link.register before the stream's close: the service registers again after
    # it, as well as at the hand-back.
    service = ServiceThread(paired.socket)
    closed = []

    async def script(call):
        control, register = await call.take_control()
        media = await call.admit()   # placed unanswered, and never answered
        await call.hang_up(media)
        assert (await call.frame(control)).kind == "reset"
        closed.append(time.monotonic())

    try:
        assert run_call(paired, monkeypatch, service, script) == 0
        handed_back, _ = service.next_main(3, method="link.register")
        again, _ = service.next_main(3, method="link.register")
        assert handed_back < closed[0] < again
    finally:
        service.stop()


def test_a_reclaim_takes_the_device_back_but_never_from_a_newer_call(paired, monkeypatch):
    service = ServiceThread(paired.socket)
    monkeypatch.setattr(LinkSession, "_open", lambda self: service.connect())
    service.start()
    try:
        call = Channel(paired.socket)
        call.send({"type": "holding"})
        call.send({"type": "hand_back", "ask": 1})
        assert call.read() == {"type": "handed_back", "ask": 1, "ok": True}
        service.next_main(3, method="link.register")
        call.send({"type": "reclaim", "ask": 2})   # Muse gave this call's connection the device after all
        assert call.read() == {"type": "reclaimed", "ask": 2, "ok": True}
        service.next_main(3, method="link.register")
        newer = Channel(paired.socket)
        newer.send({"type": "holding"})
        newer.sync()
        call.send({"type": "reclaim", "ask": 3})   # a newer call registered since: it holds the device
        assert call.read() == {"type": "reclaimed", "ask": 3, "ok": True}
        with pytest.raises(queue.Empty):
            service.next_main(1, method="link.register")
        call.close()
        newer.close()
    finally:
        service.stop()


def test_a_reclaim_is_not_held_off_by_a_newer_call_muse_refused(paired, monkeypatch):
    # A newer call that Muse refused holds nothing: the older call's reclaim still has the service register again.
    service = ServiceThread(paired.socket)
    monkeypatch.setattr(LinkSession, "_open", lambda self: service.connect())
    service.start()
    try:
        call = Channel(paired.socket)
        call.send({"type": "holding"})
        call.sync()
        refused = Channel(paired.socket)
        refused.send({"type": "holding"})
        refused.send({"type": "released"})   # Muse refused it: the device stays with the older call
        refused.sync()
        call.send({"type": "hand_back", "ask": 1})
        assert call.read() == {"type": "handed_back", "ask": 1, "ok": True}
        service.next_main(3, method="link.register")
        call.send({"type": "reclaim", "ask": 2})   # Muse took the older call's link.register late after all
        assert call.read() == {"type": "reclaimed", "ask": 2, "ok": True}
        service.next_main(3, method="link.register")
        call.close()
        refused.close()
    finally:
        service.stop()


def test_an_ended_call_s_commands_still_waiting_for_a_slot_never_start(paired, monkeypatch):
    # The call hung up and lingers (its channel still open): a command waiting for a slot doesn't start when one
    # frees, and the service answers it with an error on the channel.
    service = ServiceThread(paired.socket)
    monkeypatch.setattr(LinkSession, "_open", lambda self: service.connect())
    service.start()
    try:
        call = Channel(paired.socket)
        for n in range(5):
            call.send({"type": "invoke", "message": {"method": "link.invoke", "id": f"inv-{n}",
                                                      "command": "slow.task"}})
        call.sync()
        deadline = time.monotonic() + 5
        while len(service.commands) < 4 and time.monotonic() < deadline:
            time.sleep(0.02)
        call.send({"type": "ended"})
        call.sync()
        service.release.set()
        results = {}
        while len(results) < 5:
            record = call.read()
            if record.get("type") == "result":
                results[record["id"]] = record["result"]
        assert results["inv-4"]["ok"] is False
        assert results["inv-4"]["error"] == service_module.CALL_GONE_ERROR
        assert service.commands == ["slow.task"] * 4
        call.close()
    finally:
        service.stop()


def test_a_gone_call_s_commands_still_waiting_for_a_slot_never_start(paired, monkeypatch):
    # Four slow commands fill the slots and a fifth waits; the call goes. The four finish (and answer on the
    # service's session), the fifth never starts: the service answers it with an error instead.
    service = ServiceThread(paired.socket)
    monkeypatch.setattr(LinkSession, "_open", lambda self: service.connect())
    service.start()
    try:
        call = Channel(paired.socket)
        call.send({"type": "holding"})
        for n in range(5):
            call.send({"type": "invoke", "message": {"method": "link.invoke", "id": f"inv-{n}",
                                                      "command": "slow.task"}})
        call.sync()
        deadline = time.monotonic() + 5
        while len(service.commands) < 4 and time.monotonic() < deadline:
            time.sleep(0.02)
        assert service.commands == ["slow.task"] * 4
        call.close()
        service.next_main(3, method="link.register")   # it held the device: the service takes it back
        service.release.set()
        answers = {}
        for _ in range(5):
            result = service.next_main(5, method="link.result")[1]
            answers[result["id"]] = result
        # The four ran; the fifth never started, and the service says so (once: the call is gone).
        assert {n: answers[f"inv-{n}"]["ok"] for n in range(5)} == {0: True, 1: True, 2: True, 3: True, 4: False}
        assert answers["inv-4"]["error"] == service_module.CALL_GONE_ERROR
        with pytest.raises(queue.Empty):
            service.next_main(1, method="link.result")
        assert service.commands == ["slow.task"] * 4
    finally:
        service.stop()


def test_a_command_whose_answer_the_call_cannot_take_from_the_service_is_answered_once(paired, monkeypatch):
    # The service's answer is over the call's local line limit: the call loses its connection to the service, which
    # answers on its own session. The call doesn't answer it too. (Found by c0e74de7.)
    from musegadget import call_register

    monkeypatch.setattr(call_register, "MAX_LOCAL_LINE", 64 * 1024)
    service = ServiceThread(paired.socket)
    on_stream = []

    async def script(call):
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        media = await call.admit()
        await call.send_message(control, {"method": "link.invoke", "id": "long", "command": "long.answer"})
        _, answer = await asyncio.to_thread(service.next_main, 5, ident="long")
        assert answer["ok"] is True
        await call.hang_up(media)
        while True:
            frame = await call.frame(control)
            if frame.kind == "reset":
                break
            on_stream.extend(call.decoders[control].feed(frame.value.data))

    try:
        assert run_call(paired, monkeypatch, service, script) == 0
        assert not any(m.get("id") == "long" for m in on_stream)
        with pytest.raises(queue.Empty):
            service.next_main(1, ident="long")
    finally:
        service.stop()


def test_a_command_id_too_long_for_the_channel_never_breaks_it(paired, monkeypatch):
    # An id long enough that the service's answer would be over the call's line limit: the call doesn't pass it on
    # (it answers it with an error), and its channel to the service still works.
    from musegadget import call_register

    monkeypatch.setattr(call_register, "MAX_LOCAL_LINE", 64 * 1024)
    service = ServiceThread(paired.socket)
    seen = {}

    async def script(call):
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        media = await call.admit()
        await call.send_message(control, {"method": "link.invoke", "id": "A" * 40_000, "command": "lamp.on"})
        seen["long"] = await call.message(control)
        await call.send_message(control, {"method": "link.invoke", "id": "after", "command": "lamp.on"})
        seen["after"] = await call.message(control)
        await call.hang_up(media)

    try:
        assert run_call(paired, monkeypatch, service, script) == 0
        assert seen["long"]["id"] == "A" * 40_000 and seen["long"]["ok"] is False
        assert seen["after"] == {"method": "link.result", "id": "after", "ok": True,
                                 "payload": {"command": "lamp.on", "params": {}}}
        assert service.commands == ["lamp.on"]
    finally:
        service.stop()


def test_an_answer_too_long_for_the_channel_goes_on_the_service_s_session_and_the_channel_stays(paired, monkeypatch):
    # The service's answer is over the call's line limit: it goes once, on the service's own session, and the call's
    # channel still carries the next command's answer.
    from musegadget import call_register

    monkeypatch.setattr(call_register, "MAX_LOCAL_LINE", 64 * 1024)
    service = ServiceThread(paired.socket)
    seen = {}

    async def script(call):
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        media = await call.admit()
        await call.send_message(control, {"method": "link.invoke", "id": "long", "command": "long.answer"})
        _, answer = await asyncio.to_thread(service.next_main, 5, ident="long")
        assert answer["ok"] is True
        await call.send_message(control, {"method": "link.invoke", "id": "after", "command": "lamp.on"})
        seen["after"] = await call.message(control)
        await call.hang_up(media)

    try:
        assert run_call(paired, monkeypatch, service, script) == 0
        assert seen["after"]["id"] == "after" and seen["after"]["ok"] is True
        with pytest.raises(queue.Empty):
            service.next_main(1, ident="long")
    finally:
        service.stop()


@pytest.mark.parametrize("channel_record_lost", [False, True])
def test_a_removal_one_call_hears_reaches_every_other_live_call(paired, monkeypatch, channel_record_lost):
    # Another call is live for the same pairing: when this one hears Muse remove the device, the service tells the
    # other to stop too, even when the record on this call's own channel never gets there (the removal also goes
    # over a connection of its own).
    from musegadget import call_register

    service = ServiceThread(paired.socket)
    if channel_record_lost:
        write = call_register.CallRegistration._write
        monkeypatch.setattr(call_register.CallRegistration, "_write",
                            lambda self, value: value.get("type") != "unpaired" and write(self, value))
    other = []

    async def script(call):
        other.append(await asyncio.to_thread(Channel, paired.socket))   # another call, already live
        assert other[0].reply["type"] == "register"
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        await call.admit()
        await call.send_message(control, {"event": "link.unpaired"})

    try:
        assert run_call(paired, monkeypatch, service, script) != 0
        assert other[0].read() == {"type": "revoked"}
        other[0].close()
    finally:
        service.stop()


def revoke(path: Path) -> dict:
    """What a call that heard Muse remove the device sends the service on a connection of its own."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(5)
        sock.connect(str(path))
        sock.sendall(json.dumps({"op": "revoke",
                                 "owner": config.pairing_owner(config.load_json(config.PAIRING_FILE))}).encode()
                     + b"\n")
        return json.loads(sock.makefile("rb").readline())


def test_a_call_stops_at_once_when_another_call_hears_muse_remove_the_device(paired, monkeypatch):
    # Held input (the call sends nothing it could fail on): told by the service, it ends at once, with nothing more
    # sent on its connection.
    service = ServiceThread(paired.socket)
    seen = {}

    async def script(call):
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        media = await call.admit()
        await chunk(call.vm, media, line({"type": "hatch.voice.switch_input_hold", "held": True}))
        await asyncio.sleep(0.2)
        seen["media"], seen["call"] = media, call
        seen["reply"] = await asyncio.to_thread(revoke, paired.socket)
        seen["before"] = call.frames[media].qsize()

    try:
        started = time.monotonic()
        assert run_call(paired, monkeypatch, service, script) != 0
        assert seen["reply"] == {"ok": True}
        assert time.monotonic() - started < 10   # not left running to its idle timeout
        assert seen["call"].frames[seen["media"]].qsize() - seen["before"] <= 1
    finally:
        service.stop()


def test_a_removal_followed_by_a_bad_frame_in_the_same_chunk_still_stops_the_call(paired, monkeypatch):
    # Muse's link.unpaired and then a length over the limit, in one body chunk on the call's control stream: the
    # removal is complete, so it counts (the call stops, and the service hears of it) before the bad frame ends the
    # stream.
    service = ServiceThread(paired.socket)

    def read_only(*args, **kwargs):
        raise PermissionError("read-only file system")

    monkeypatch.setattr(config, "forget_owner", read_only)

    async def script(call):
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        await call.admit()
        await call.vm.send_frame(ServiceFrame.body_chunk(control, BodyChunk(
            data=encode_message({"event": "link.unpaired"}) + b"\xff\xff\xff\xff")))

    try:
        started = time.monotonic()
        assert run_call(paired, monkeypatch, service, script) != 0
        assert time.monotonic() - started < 10   # it stopped, rather than running to its timeouts
        assert service._service._removed_owners   # and nothing more acts for the pairing in the service
    finally:
        service.stop()


def test_a_bad_frame_after_a_command_runs_the_command_and_ends_the_control_stream_at_once(paired, monkeypatch):
    # A command and then a length over the limit, in one chunk: the command runs, and the broken stream ends at once,
    # so the device is handed back then (not when the call hangs up).
    service = ServiceThread(paired.socket)

    async def script(call):
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        media = await call.admit()
        await call.vm.send_frame(ServiceFrame.body_chunk(control, BodyChunk(
            data=encode_message({"method": "link.invoke", "id": "inv-1", "command": "lamp.on"}) + b"\xff\xff\xff\xff")))
        await asyncio.to_thread(service.next_main, 5, method="link.register")   # handed back, the call still on
        deadline = time.monotonic() + 5
        while not service.commands and time.monotonic() < deadline:
            await asyncio.sleep(0.01)   # (a command still waiting at the hang-up never starts)
        await call.hang_up(media)

    try:
        assert run_call(paired, monkeypatch, service, script) == 0
        assert service.commands == ["lamp.on"]
    finally:
        service.stop()


def test_a_removal_the_device_cannot_record_stops_the_service_acting_for_the_pairing(paired, monkeypatch):
    # The state directory can't be changed: after a call hears Muse remove the device, the service's own session
    # for the pairing ends, nothing is routed to it, and it doesn't connect again for it.
    service = ServiceThread(paired.socket)
    connections = []
    connect = service.connect

    async def counted():
        connections.append(time.monotonic())
        return await connect()

    service.connect = counted

    def read_only(*args, **kwargs):
        raise PermissionError("read-only file system")

    monkeypatch.setattr(config, "forget_owner", read_only)

    async def script(call):
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        await call.admit()
        await call.send_message(control, {"event": "link.unpaired"})

    try:
        assert run_call(paired, monkeypatch, service, script) != 0
        time.sleep(1.5)
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(5)
            sock.connect(str(paired.socket))
            sock.sendall(b'{"op": "muse_name"}\n')
            assert json.loads(sock.makefile("rb").readline()) == {"ok": False, "error": "not connected to the Muse"}
        assert len(connections) == 1   # no new session for the removed pairing
        assert config.load_json(config.PAIRING_FILE)   # still on disk
    finally:
        service.stop()


def test_a_call_s_queued_commands_never_start_once_it_hangs_up(paired, monkeypatch):
    # Muse ends the call (its stop) but holds the media stream open while the call drains it: a command waiting for
    # a slot when the call hung up doesn't start when one frees during the drain.
    service = ServiceThread(paired.socket)
    seen = {}

    async def script(call):
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        media = await call.admit()
        for n in range(5):
            await call.send_message(control, {"method": "link.invoke", "id": f"inv-{n}", "command": "slow.task"})
        deadline = time.monotonic() + 5
        while len(service.commands) < 4 and time.monotonic() < deadline:
            await asyncio.sleep(0.01)
        await chunk(call.vm, media, line({"type": "conversation.item.added", "item": {
            "type": "session_control", "name": "stop", "call_id": "synthetic-control", "arguments": "{}"}}))
        end = await call.request()
        assert end.value.path == "/voice/end-call"
        await response(call.vm, end.stream_id, b'{"ok":true,"result":{"ok":true}}', end=True)
        await asyncio.sleep(0.3)   # draining the media stream, still open
        service.release.set()
        await asyncio.sleep(0.5)
        seen["commands"] = list(service.commands)
        await chunk(call.vm, media, end=True)

    try:
        assert run_call(paired, monkeypatch, service, script) == 0
        assert seen["commands"] == ["slow.task"] * 4
    finally:
        service.stop()


def test_a_call_s_queued_commands_never_start_once_muse_stops_it(paired, monkeypatch):
    # Muse stops the call while its last reply still plays: a command waiting for a slot doesn't start when one frees
    # during that playback (before the end-call).
    service = ServiceThread(paired.socket)
    seen = {}

    async def script(call):
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        media = await call.admit()
        for n in range(5):
            await call.send_message(control, {"method": "link.invoke", "id": f"inv-{n}", "command": "slow.task"})
        deadline = time.monotonic() + 5
        while len(service.commands) < 4 and time.monotonic() < deadline:
            await asyncio.sleep(0.01)
        await chunk(call.vm, media, line(cavd(TONE * 40)))   # well over a second of reply to play
        await chunk(call.vm, media, line({"type": "conversation.item.added", "item": {
            "type": "session_control", "name": "stop", "call_id": "synthetic-control", "arguments": "{}"}}))
        await asyncio.sleep(0.3)   # still playing it
        service.release.set()
        await asyncio.sleep(0.5)
        seen["commands"] = list(service.commands)
        end = await call.request(10)
        assert end.value.path == "/voice/end-call"
        await response(call.vm, end.stream_id, b'{"ok":true,"result":{"ok":true}}', end=True)
        await chunk(call.vm, media, end=True)

    try:
        assert run_call(paired, monkeypatch, service, script) == 0
        assert seen["commands"] == ["slow.task"] * 4
    finally:
        service.stop()


def test_the_service_hears_of_a_removal_before_the_call_forgets_the_pairing(paired, monkeypatch):
    # Forgetting can wait (the owner lock, a slow disk): by then nothing acts for the pairing in the service already.
    service = ServiceThread(paired.socket)
    removed_when_forgetting = []

    def forget_owner(*args, **kwargs):
        removed_when_forgetting.append(list(service._service._removed_owners))
        raise PermissionError("read-only file system")

    monkeypatch.setattr(config, "forget_owner", forget_owner)

    async def script(call):
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        await call.admit()
        await call.send_message(control, {"event": "link.unpaired"})

    try:
        assert run_call(paired, monkeypatch, service, script) != 0
        assert removed_when_forgetting and removed_when_forgetting[0]
    finally:
        service.stop()


def test_a_call_the_service_lends_no_commands_still_hears_of_a_removal(paired, monkeypatch):
    # A call on the device's other VM gets no commands from the service, but stops at once when another call hears
    # Muse remove the device; and a call opened after the removal is told at once (the pairing stays on disk).
    service = ServiceThread(paired.socket)
    seen = {}

    def read_only(*args, **kwargs):
        raise PermissionError("read-only file system")

    monkeypatch.setattr(config, "forget_owner", read_only)
    admitted = threading.Event()

    def another_call_hears_it():
        assert admitted.wait(10)
        time.sleep(0.2)
        seen["reply"] = revoke(paired.socket)

    remover = threading.Thread(target=another_call_hears_it, daemon=True)

    async def script(call):
        await call.admit()   # no registration: placed without one
        admitted.set()

    try:
        remover.start()
        started = time.monotonic()
        assert run_call(paired, monkeypatch, service, script, vm_id="other") != 0
        assert time.monotonic() - started < 10   # not left running to its idle timeout
        remover.join(5)
        assert seen["reply"] == {"ok": True}
        later = Channel(paired.socket)
        assert (later.reply["type"], later.read()) == ("error", {"type": "revoked"})
        later.close()
    finally:
        service.stop()


def test_muse_removing_the_device_on_the_service_s_own_session_forgets_the_pairing(paired, monkeypatch):
    # No call is running: link.unpaired on the service's own session removes the pairing from disk (pairing again
    # isn't "already paired", and the service doesn't connect again for it), and every live call for it stops.
    service = ServiceThread(paired.socket)
    monkeypatch.setattr(LinkSession, "_open", lambda self: service.connect())
    service.start()
    try:
        other = Channel(paired.socket)
        assert other.reply["type"] == "register"
        service.send_main({"type": "evt", "event": "link.unpaired"})
        assert other.read() == {"type": "revoked"}
        deadline = time.monotonic() + 5
        while config.load_json(config.PAIRING_FILE) and time.monotonic() < deadline:
            time.sleep(0.02)
        assert not config.load_json(config.PAIRING_FILE)
        time.sleep(0.5)
        assert service.connections == 1
        other.close()
    finally:
        service.stop()


def test_a_removal_before_a_duplicate_response_head_still_stops_the_call(paired, monkeypatch):
    # Muse answers the call's control stream with the removal in its body, then a second response head at once:
    # the body that came before the bad head still counts.
    service = ServiceThread(paired.socket)

    def read_only(*args, **kwargs):
        raise PermissionError("read-only file system")

    monkeypatch.setattr(config, "forget_owner", read_only)

    async def script(call):
        control = await call.request()
        assert (control.value.verb, control.value.path) == ("POST", "/api/gadget/control")
        # Both frames before the call reads either (no await between them yields).
        await call.vm.send_frame(ServiceFrame.response(control.stream_id, ApplicationResponse(
            status=200, body=encode_message({"event": "link.unpaired"}))))
        await call.vm.send_frame(ServiceFrame.response(control.stream_id, ApplicationResponse(status=200)))

    try:
        started = time.monotonic()
        assert run_call(paired, monkeypatch, service, script) != 0
        assert time.monotonic() - started < 10   # it stopped, rather than running to its timeouts
        assert service._service._removed_owners
    finally:
        service.stop()


def test_a_call_whose_service_answers_after_the_wait_still_hears_of_a_removal(paired, monkeypatch):
    # The service is slow to answer the call's channel: the call goes ahead without registering, and still stops
    # when another call hears Muse remove the device.
    service = ServiceThread(paired.socket)
    seen = {}

    def read_only(*args, **kwargs):
        raise PermissionError("read-only file system")

    monkeypatch.setattr(config, "forget_owner", read_only)
    slow = service_module.Service._local_call

    async def slow_local_call(self, request, reader, writer):
        await asyncio.sleep(2)   # past the call's 1.5 s
        await slow(self, request, reader, writer)

    monkeypatch.setattr(service_module.Service, "_local_call", slow_local_call)
    admitted = threading.Event()

    def another_call_hears_it():
        assert admitted.wait(10)
        time.sleep(1.5)   # the late answer has come
        seen["reply"] = revoke(paired.socket)

    remover = threading.Thread(target=another_call_hears_it, daemon=True)

    async def script(call):
        await call.admit()   # placed without registering: no control stream first
        admitted.set()

    try:
        remover.start()
        started = time.monotonic()
        assert run_call(paired, monkeypatch, service, script) != 0
        assert time.monotonic() - started < 15   # not left running to its idle timeout
        remover.join(5)
        assert seen["reply"] == {"ok": True}
    finally:
        service.stop()


def test_a_removal_at_the_head_of_an_oversized_control_chunk_still_stops_the_call(paired, monkeypatch):
    # One body chunk of 4,194,309 bytes, a byte over the control stream's buffer: a complete link.unpaired, then
    # zero-length keepalives. The removal counts as it arrives, whatever the chunk's size.
    service = ServiceThread(paired.socket)

    def read_only(*args, **kwargs):
        raise PermissionError("read-only file system")

    monkeypatch.setattr(config, "forget_owner", read_only)
    data = encode_message({"event": "link.unpaired"}) + b"\0\0\0\0" * 1_048_570
    assert len(data) == 4_194_309

    async def script(call):
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        await call.admit()
        await call.vm.send_frame(ServiceFrame.body_chunk(control, BodyChunk(data=data)))

    try:
        started = time.monotonic()
        assert run_call(paired, monkeypatch, service, script) != 0
        assert time.monotonic() - started < 15   # it stopped, rather than running to its timeouts
        assert service._service._removed_owners
    finally:
        service.stop()


def test_a_removal_while_a_command_s_pairing_is_read_still_stops_the_command(paired, monkeypatch):
    # The command's last check reads the pairing from disk, which can wait: a removal meanwhile still stops it.
    service = ServiceThread(paired.socket)
    monkeypatch.setattr(LinkSession, "_open", lambda self: service.connect())
    service.start()
    reading, removed = threading.Event(), threading.Event()
    pairing_is = config.pairing_is

    def slow_pairing_is(owner):
        if threading.current_thread() is not service._thread and not reading.is_set():
            reading.set()
            assert removed.wait(5)
        return pairing_is(owner)

    monkeypatch.setattr(config, "pairing_is", slow_pairing_is)
    try:
        call = Channel(paired.socket)
        call.send({"type": "invoke", "message": {"method": "link.invoke", "id": "inv-1", "command": "lamp.on"}})
        assert reading.wait(5)
        assert revoke(paired.socket) == {"ok": True}
        removed.set()
        time.sleep(0.5)
        assert service.commands == []
        call.close()
    finally:
        service.stop()


def test_a_removal_during_a_vm_lookup_refreshes_no_token(paired, monkeypatch):
    # The service's VM lookup is still out when a call reports the removal (the pairing stays on disk), and it comes
    # back 401: no token refresh goes for the removed pairing, and the service carries on.
    looking, removed = threading.Event(), threading.Event()
    refreshed = []

    def fetch(*args):
        looking.set()
        assert removed.wait(5)
        return [], 401

    def read_only(*args, **kwargs):
        raise PermissionError("read-only file system")

    monkeypatch.setattr(muse_api, "fetch_vms_with_status", fetch)
    monkeypatch.setattr(muse_api, "refresh_device_token", lambda *args: refreshed.append(args) or (None, 401))
    monkeypatch.setattr(config, "forget_owner", read_only)

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))

        async def sleep(seconds):
            service.stop()
            await asyncio.sleep(0)

        service._sleep = sleep
        task = asyncio.ensure_future(service.run())
        await asyncio.to_thread(looking.wait, 5)
        service._revoke(config.pairing_owner(config.load_json(config.PAIRING_FILE)))
        removed.set()
        await asyncio.wait_for(task, 5)

    asyncio.run(scenario())
    assert refreshed == []


def test_a_late_answer_after_hang_up_goes_once_on_the_services_session(paired, monkeypatch):
    service = ServiceThread(paired.socket)
    calls = []

    async def script(call):
        calls.append(call)
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        media = await call.admit()
        await call.send_message(control, {"method": "link.invoke", "id": "inv-2", "command": "slow.task"})
        deadline = time.monotonic() + 5
        while not service.commands and time.monotonic() < deadline:
            await asyncio.sleep(0.01)   # running before the hang-up (one still waiting then never starts)
        await call.hang_up(media)
        assert (await call.frame(control)).kind == "reset"

    try:
        assert run_call(paired, monkeypatch, service, script) == 0
        service.release.set()   # the command finishes after the call
        _, result = service.next_main(ident="inv-2")
        assert result == {"method": "link.result", "id": "inv-2", "ok": True,
                          "payload": {"command": "slow.task", "params": {}}}
        with pytest.raises(queue.Empty):
            service.next_main(1, ident="inv-2")
        assert not any(m.get("id") == "inv-2" for m in calls[0].control_messages)
    finally:
        service.stop()


@pytest.mark.parametrize("ending", ["reset", "end"])
def test_a_dropped_control_stream_hands_the_device_back_at_once(paired, monkeypatch, ending):
    service = ServiceThread(paired.socket)

    async def script(call):
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        media = await call.admit()
        await call.send_message(control, {"method": "link.invoke", "id": "inv-3", "command": "slow.task"})
        while service.commands != ["slow.task"]:
            await asyncio.sleep(0.01)
        if ending == "reset":
            await call.vm.send_frame(ServiceFrame.reset(control, Reset(reason="dropped")))
        else:   # Muse ends the stream cleanly
            await call.vm.send_frame(ServiceFrame.body_chunk(control, BodyChunk(data=b"", end_body=True)))
        # Mid-call: the service registers again at once.
        await asyncio.to_thread(service.next_main, 3, method="link.register")
        service.release.set()
        # The answer has no stream left on the call's connection: it goes once on the service's session.
        _, result = await asyncio.to_thread(service.next_main, 3, ident="inv-3")
        assert result["ok"] is True
        await call.hang_up(media)

    try:
        assert run_call(paired, monkeypatch, service, script) == 0
        with pytest.raises(queue.Empty):
            service.next_main(1, ident="inv-3")
    finally:
        service.stop()


class Channel:
    """A voice call's channel to the service, driven by hand (as a killed call process would leave it)."""

    def __init__(self, path: Path, vm_id: str = "target", node_id: str | None = None) -> None:
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(5)
        self.sock.connect(str(path))
        self.lines = self.sock.makefile("rb")
        pairing = config.load_json(config.PAIRING_FILE)
        self.send({"op": "call", "vm_id": vm_id, "node_id": node_id or pairing["node_id"],
                   "owner": config.pairing_owner(pairing)})
        self.reply = self.read()

    def send(self, record: dict) -> None:
        self.sock.sendall(json.dumps(record).encode() + b"\n")

    def read(self) -> dict:
        return json.loads(self.lines.readline())

    def sync(self) -> None:
        """Wait until the service has read everything sent so far (it answers records in order)."""
        self.send({"type": "sending", "id": "sync"})
        assert self.read() == {"type": "send", "id": "sync", "ok": False}

    def close(self) -> None:
        self.lines.close()
        self.sock.close()


def test_a_call_that_vanishes_holding_the_device_has_the_service_register_again(paired, monkeypatch):
    # The voice-call process killed mid-call: its channel to the service just closes.
    service = ServiceThread(paired.socket)
    monkeypatch.setattr(LinkSession, "_open", lambda self: service.connect())
    service.start()
    try:
        call = Channel(paired.socket)
        assert call.reply == {"type": "register", "params": service.registration}
        call.send({"type": "holding"})
        call.close()
        service.next_main(3, method="link.register")
    finally:
        service.stop()


def test_an_older_call_ending_leaves_the_device_with_the_newer_call(paired, monkeypatch):
    service = ServiceThread(paired.socket)
    monkeypatch.setattr(LinkSession, "_open", lambda self: service.connect())
    service.start()
    try:
        older, newer = Channel(paired.socket), Channel(paired.socket)
        older.send({"type": "holding"})
        older.sync()
        newer.send({"type": "holding"})
        newer.sync()
        older.send({"type": "hand_back", "ask": 1})
        assert older.read() == {"type": "handed_back", "ask": 1, "ok": True}
        older.close()
        with pytest.raises(queue.Empty):
            service.next_main(1, method="link.register")
        newer.close()   # the newer call goes too: now the service takes the device back
        service.next_main(3, method="link.register")
    finally:
        service.stop()


@pytest.mark.parametrize("started", [False, True])
def test_a_vanished_call_s_answer_goes_on_the_service_session_only_if_it_never_started_sending(
        paired, monkeypatch, started):
    service = ServiceThread(paired.socket)
    monkeypatch.setattr(LinkSession, "_open", lambda self: service.connect())
    service.start()
    try:
        call = Channel(paired.socket)
        call.send({"type": "invoke", "message": {"method": "link.invoke", "id": "inv-4", "command": "lamp.on"}})
        result = call.read()
        assert result["type"] == "result" and result["result"]["id"] == "inv-4"
        if started:   # handed over: it may have gone on the call's stream, so it is never sent again
            call.send({"type": "sending", "id": "inv-4"})
            assert call.read() == {"type": "send", "id": "inv-4", "ok": True}
        call.close()
        if started:
            with pytest.raises(queue.Empty):
                service.next_main(1, ident="inv-4")
        else:
            _, late = service.next_main(3, ident="inv-4")
            assert late == result["result"]
    finally:
        service.stop()


def test_an_older_call_s_hand_back_waiting_to_go_never_displaces_a_newer_call(paired, monkeypatch):
    service = ServiceThread(paired.socket)
    monkeypatch.setattr(LinkSession, "_open", lambda self: service.connect())
    service.start()
    loop, session = service._loop, service._service._current
    unblock = asyncio.run_coroutine_threadsafe(_make_event(), loop).result(5)
    held = threading.Event()

    async def hold_the_session():   # a send of the service's session holds the connection meanwhile
        async with session._send_lock:
            held.set()
            await unblock.wait()

    holder = asyncio.run_coroutine_threadsafe(hold_the_session(), loop)
    try:
        assert held.wait(5)
        older, newer = Channel(paired.socket), Channel(paired.socket)
        older.send({"type": "holding"})
        older.sync()
        older.send({"type": "hand_back", "ask": 1})   # its registration waits for the connection
        time.sleep(0.2)
        newer.send({"type": "holding"})
        newer.sync()
        loop.call_soon_threadsafe(unblock.set)
        assert older.read() == {"type": "handed_back", "ask": 1, "ok": True}
        with pytest.raises(queue.Empty):
            service.next_main(1, method="link.register")
        older.close()
        newer.close()
    finally:
        loop.call_soon_threadsafe(unblock.set)
        holder.result(5)
        service.stop()


async def _make_event() -> asyncio.Event:
    return asyncio.Event()


def test_a_refused_newer_call_leaves_the_device_with_the_older_one(paired, monkeypatch):
    service = ServiceThread(paired.socket)
    monkeypatch.setattr(LinkSession, "_open", lambda self: service.connect())
    service.start()
    try:
        older, newer = Channel(paired.socket), Channel(paired.socket)
        older.send({"type": "holding"})
        older.sync()
        newer.send({"type": "holding"})
        newer.send({"type": "released"})   # Muse refused the newer call's registration
        newer.sync()
        newer.close()
        older.send({"type": "hand_back", "ask": 1})
        assert older.read() == {"type": "handed_back", "ask": 1, "ok": True}
        service.next_main(3, method="link.register")   # the older call held it: the service took it back
        older.close()
    finally:
        service.stop()


def test_a_call_gives_nothing_to_a_listener_that_is_not_the_service_s_account(paired, monkeypatch):
    # Something else at the socket path (a MUSEGADGET_SOCKET another account can write): no registration, and no
    # command of the call's goes there.
    from musegadget import call_register

    service = ServiceThread(paired.socket)
    monkeypatch.setattr(call_register, "peer_uid", lambda writer: os.geteuid() + 1)

    async def script(call):
        media = await call.request()
        assert media.value.path.startswith("/voice/realtime?")
        call.requests.put_nowait(media)
        await call.hang_up(await call.admit())

    try:
        assert run_call(paired, monkeypatch, service, script) == 0
    finally:
        service.stop()


def test_an_older_call_ceding_to_a_newer_one_that_muse_refuses_leaves_the_device_with_the_service(
        paired, monkeypatch):
    service = ServiceThread(paired.socket)
    monkeypatch.setattr(LinkSession, "_open", lambda self: service.connect())
    service.start()
    try:
        older, newer = Channel(paired.socket), Channel(paired.socket)
        older.send({"type": "holding"})
        older.sync()
        newer.send({"type": "holding"})   # its registration is still unanswered
        newer.sync()
        older.send({"type": "hand_back", "ask": 1})
        assert older.read() == {"type": "handed_back", "ask": 1, "ok": True}
        older.close()
        newer.send({"type": "released"})   # Muse refuses it: nothing holds the device now
        service.next_main(3, method="link.register")
        newer.close()
    finally:
        service.stop()


def test_a_call_for_another_node_registers_nothing(paired, monkeypatch):
    # Another state directory's pairing on the same VM and socket: the service's node isn't its to register.
    service = ServiceThread(paired.socket)
    monkeypatch.setattr(LinkSession, "_open", lambda self: service.connect())
    service.start()
    try:
        assert Channel(paired.socket, node_id="gadget-ffffff").reply["type"] == "error"
    finally:
        service.stop()


def test_a_call_to_another_vm_registers_nothing(paired, monkeypatch):
    # The service is connected to "target": its commands and late answers belong there.
    service = ServiceThread(paired.socket)

    async def script(call):
        media = await call.request()
        assert media.value.path.startswith("/voice/realtime?")
        call.requests.put_nowait(media)
        await call.hang_up(await call.admit())

    try:
        assert run_call(paired, monkeypatch, service, script, vm_id="other") == 0
        assert Channel(paired.socket, vm_id="other").reply["type"] == "error"
    finally:
        service.stop()


@pytest.mark.parametrize("then", ["nothing", "reset"])
def test_muse_removing_the_device_during_a_call_unpairs_it_and_hands_nothing_back(paired, monkeypatch, then):
    service = ServiceThread(paired.socket)
    calls = []

    async def script(call):
        calls.append(call)
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        await call.admit()
        # In one frame, as Muse may send them: nothing after the removal runs.
        await call.vm.send_frame(ServiceFrame.body_chunk(control, BodyChunk(data=encode_message(
            {"event": "link.unpaired"}) + encode_message(
            {"method": "link.invoke", "id": "inv-5", "command": "lamp.on"}))))
        if then == "reset":   # Muse drops the stream right after saying so: the removal still counts
            await call.vm.send_frame(ServiceFrame.reset(control, Reset(reason="removed")))

    try:
        assert run_call(paired, monkeypatch, service, script) != 0   # the call ends with its pairing
        assert config.load_json(config.PAIRING_FILE) is None
        time.sleep(0.5)
        assert service.commands == []
        assert not any(m.get("id") == "inv-5" for m in calls[0].control_messages)
        with pytest.raises(queue.Empty):
            service.next_main(1, method="link.register")
    finally:
        service.stop()


def test_a_removal_ends_a_call_whose_input_muse_holds(paired, monkeypatch):
    # Held input: the call sends nothing, so nothing it sends can fail; it still ends at once.
    service = ServiceThread(paired.socket)

    async def script(call):
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        media = await call.admit()
        await chunk(call.vm, media, line({"type": "hatch.voice.switch_input_hold", "held": True}))
        await asyncio.sleep(0.2)
        await call.send_message(control, {"event": "link.unpaired"})

    try:
        started = time.monotonic()
        assert run_call(paired, monkeypatch, service, script) != 0
        assert time.monotonic() - started < 10   # not left running to its idle timeout
    finally:
        service.stop()


def test_a_removal_the_device_cannot_record_still_ends_the_call(paired, monkeypatch):
    # The state directory can't be changed (read-only): the call still sends nothing more after Muse removed the device.
    service = ServiceThread(paired.socket)
    seen = {}

    async def script(call):
        control, register = await call.take_control()
        await call.send_message(control, {"type": "res", "id": register["id"], "ok": True})
        media = await call.admit()
        seen["media"], seen["call"] = media, call
        seen["before"] = call.frames[media].qsize()
        await call.send_message(control, {"event": "link.unpaired"})

    def read_only(*args, **kwargs):
        raise PermissionError("read-only file system")

    monkeypatch.setattr(config, "forget_owner", read_only)
    try:
        started = time.monotonic()
        assert run_call(paired, monkeypatch, service, script) != 0
        assert time.monotonic() - started < 10   # it ended, rather than running to its timeouts
        # One frame may have been on its way when the removal landed; nothing after it.
        assert seen["call"].frames[seen["media"]].qsize() - seen["before"] <= 1
        assert config.load_json(config.PAIRING_FILE)   # it couldn't be forgotten on disk
    finally:
        service.stop()


def test_nothing_more_runs_or_is_answered_after_muse_removed_the_device(paired, monkeypatch):
    # An earlier call's commands fill every slot and one more waits. A later call hears the removal, and the pairing
    # stays on disk (it couldn't be removed): the waiting command never starts, and the running ones' results go
    # nowhere.
    service = ServiceThread(paired.socket)
    monkeypatch.setattr(LinkSession, "_open", lambda self: service.connect())
    service.start()
    try:
        earlier, later = Channel(paired.socket), Channel(paired.socket)
        for n in range(4):
            earlier.send({"type": "invoke", "message": {"method": "link.invoke", "id": f"busy-{n}",
                                                        "command": "slow.task"}})
        earlier.send({"type": "invoke", "message": {"method": "link.invoke", "id": "queued", "command": "lamp.on"}})
        deadline = time.monotonic() + 5
        while len(service.commands) < 4 and time.monotonic() < deadline:
            time.sleep(0.01)
        later.send({"type": "unpaired"})
        later.sync()
        service.release.set()
        time.sleep(0.5)
        assert "lamp.on" not in service.commands
        assert earlier.read() == {"type": "revoked"}   # the earlier call is told to stop too
        earlier.sock.settimeout(0.5)
        with pytest.raises(socket.timeout):
            earlier.read()   # and no result reaches it
        assert Channel(paired.socket).reply["type"] == "error"   # and no new call takes the commands
        earlier.close()
        later.close()
        with pytest.raises(queue.Empty):
            service.next_main(1)   # nor the service's own session
    finally:
        service.stop()


def test_only_the_services_own_account_can_open_a_call(paired, monkeypatch):
    service = ServiceThread(paired.socket)
    monkeypatch.setattr(LinkSession, "_open", lambda self: service.connect())
    monkeypatch.setattr(service_module, "_peer_uid", lambda writer: os.geteuid() + 1)
    service.start()
    try:
        reply = Channel(paired.socket).reply
        assert reply["type"] == "error" and "params" not in reply
    finally:
        service.stop()


def test_the_call_forwards_no_command_the_service_could_not_read():
    from musegadget import call_register

    assert call_register.MAX_FORWARD_BYTES == service_module.MAX_LOCAL_REQUEST


def test_an_answer_never_goes_on_a_control_stream_muse_has_already_ended():
    # Muse ended the call's stream; the answer was waiting before the reader got to that end.
    from musegadget.call_register import CallRegistration
    from test_streaming import connected

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            registration = CallRegistration(session, vm_id="target", owner="owner")
            registration._stream = await session.stream_request("POST", "/api/gadget/control", service="gadget")
            registration._stream_open = True
            control = await vm.next_frame()
            await response(vm, control.stream_id, end=True)
            while not registration._stream.ended:
                await asyncio.sleep(0.01)
            assert await registration._send(encode_message({"method": "link.result", "id": "x", "ok": True})) is False
    asyncio.run(scenario())
