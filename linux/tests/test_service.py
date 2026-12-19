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

from __future__ import annotations

import asyncio
import base64
import dataclasses
import json
import os
import re
import stat
import tempfile
import threading
import time
from pathlib import Path
from types import SimpleNamespace

import pytest

from musegadget import commands, config, device_guide, muse_api, service as service_module
from musegadget.executor import Account, Executor
from musegadget.identity import Identity
from musegadget.link_client import (
    MAX_CONTROL_MESSAGE_BYTES, MAX_IMAGE_BYTES, REGISTER_ID_BYTES, DeviceDescription, Outcome, encode_message,
)
from musegadget.noise import ApplicationResponse, ServiceFrame
from musegadget.service import MAX_LOCAL_REQUEST, Backoff, Service

from test_link_client import FakeVm, Pipe, bounded_scenario


class FakeSession:
    registered_at = 1.0
    muse_name: str | None = None

    def __init__(self) -> None:
        self.sent: list[str] = []

    async def send_chat(self, message: str, session_id: str | None = None) -> dict:
        self.sent.append((message, session_id))
        return {"ok": True, "status": 200, "response": None}

    async def send_image(self, image_bytes: bytes, mime_type: str, session_id: str | None = None,
                         *, message: str = "", filename: str | None = None) -> dict:
        self.sent.append((message, session_id, image_bytes, mime_type, filename))
        return {"ok": True, "status": 200, "response": None}


async def ask(path: Path, payload: bytes) -> dict:
    reader, writer = await asyncio.open_unix_connection(str(path))
    writer.write(payload)
    await writer.drain()
    reply = json.loads(await reader.readline())
    writer.close()
    return reply


def run_with_socket(check) -> None:
    async def scenario():
        # AF_UNIX paths are short on macOS, so avoid pytest's long tmp_path.
        with tempfile.TemporaryDirectory(dir="/tmp") as tmp:
            path = Path(tmp) / "mg.sock"
            service = Service(identity=Identity("02:00:00:00:00:01"),
                              executor=Executor(Account.current()))
            server = await service.serve_local(path)
            try:
                await check(service, path)
            finally:
                server.close()

    asyncio.run(scenario())


def test_local_message_is_forwarded_to_the_live_session():
    async def check(service, path):
        assert stat.S_IMODE(os.stat(path).st_mode) == 0o660
        session = FakeSession()
        service._current = session
        reply = await ask(path, json.dumps({"message": "hello from the ring"}).encode() + b"\n")
        assert reply["ok"] and session.sent == [("hello from the ring", None)]

    run_with_socket(check)


def test_local_message_can_target_a_side_chat():
    async def check(service, path):
        session = FakeSession()
        service._current = session
        sid = "4f6c7ff7-3406-4a35-8ec9-907f61fc43f3"
        assert (await ask(path, json.dumps({"message": "ring", "session_id": sid}).encode() + b"\n"))["ok"]
        assert session.sent == [("ring", sid)]
        bad = await ask(path, b'{"message": "ring", "session_id": "../x"}\n')
        assert not bad["ok"] and len(session.sent) == 1

    run_with_socket(check)


def test_local_message_can_carry_a_picture():
    async def check(service, path):
        session = FakeSession()
        service._current = session
        largest = bytes(MAX_IMAGE_BYTES)
        image = {"filename": "porch.jpg", "mime_type": "image/jpeg",
                 "data_base64": base64.b64encode(largest).decode()}
        request = {"message": "who is it?", "image": image}
        assert (await ask(path, json.dumps(request).encode() + b"\n"))["ok"]
        assert session.sent == [("who is it?", None, largest, "image/jpeg", "porch.jpg")]
        too_big = {**image, "data_base64": base64.b64encode(bytes(MAX_IMAGE_BYTES + 1)).decode()}
        for bad, error in (
            ([image], "image must be"),
            ({"filename": "porch.jpg"}, "image must be"),
            ({**image, "data_base64": 1}, "image must be"),
            ({**image, "data_base64": "not base64!"}, "not valid base64"),
            ({**image, "mime_type": "application/pdf"}, "JPEG, PNG, GIF or WebP"),
            ({**image, "data_base64": ""}, "empty"),
            (too_big, "images must be 2 MiB or less"),
        ):
            reply = await ask(path, json.dumps({"message": "hi", "image": bad}).encode() + b"\n")
            assert not reply["ok"] and error in reply["error"], reply
        assert len(session.sent) == 1

    run_with_socket(check)


def test_local_request_over_the_line_limit_gets_a_json_error():
    async def check(service, path):
        service._current = session = FakeSession()
        reader, writer = await asyncio.open_unix_connection(str(path))
        # Send the whole oversized line before reading, as the CLI does.
        writer.write(b'{"message": "' + b"x" * MAX_LOCAL_REQUEST + b'"}\n')
        await writer.drain()
        reply = json.loads(await reader.readline())
        writer.close()
        assert reply == {"ok": False, "error": "the request is over 4 MiB"}
        assert session.sent == []
        # The socket keeps serving.
        assert (await ask(path, b'{"message": "hi"}\n'))["ok"]

    run_with_socket(check)


def test_local_clients_can_ask_for_the_muses_name():
    async def check(service, path):
        assert await ask(path, b'{"op": "muse_name"}\n') == {
            "ok": False, "error": "not connected to the Muse"}
        service._current = FakeSession()
        assert await ask(path, b'{"op": "muse_name"}\n') == {"ok": True, "muse_name": None}
        service._current.muse_name = "Juniper"
        assert await ask(path, b'{"op": "muse_name"}\n') == {"ok": True, "muse_name": "Juniper"}

    run_with_socket(check)


def test_local_message_fails_cleanly_when_not_connected():
    async def check(service, path):
        reply = await ask(path, b'{"message": "hi"}\n')
        assert reply == {"ok": False, "error": "not connected to the Muse"}

    run_with_socket(check)


def test_local_message_must_be_non_empty_text():
    async def check(service, path):
        service._current = FakeSession()
        for payload in (b'{"message": ""}\n', b'{"text": "hi"}\n', b'[1]\n'):
            assert not (await ask(path, payload))["ok"]
        reply = await ask(path, b"not json\n")
        assert not reply["ok"]

    run_with_socket(check)


@pytest.fixture
def paired_device(tmp_path, monkeypatch):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path))
    config.save_json(config.PAIRING_FILE, fresh_pairing())
    vm = {"is_default": True, "vm_id": "vm-1", "vm_name": "muse", "vm_auth_token": "vm-token"}
    monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda token, api: ([vm], 200))


@pytest.mark.parametrize("failure", [None, "connection", "hook"])
def test_a_subclass_runs_its_own_device_and_work_on_the_service_session(paired_device, monkeypatch, failure):
    monkeypatch.setattr("musegadget.service.BACKOFF_BASE_S", 0)
    served = []
    commands = {"lamp.on": {"description": "Turn on the lamp", "required": {}, "optional": {}}}

    class Lamp(Service):
        def describe(self):
            return DeviceDescription(self.identity.node_id, "Lamp", "2.0", commands)

        def run_command(self, name, params, timeout_ms=None):
            return {"ok": True, "payload": {"command": name, "params": params, "timeout_ms": timeout_ms}}

        async def serve(self, session, vm, stop):
            served.append(vm["vm_id"])
            if failure == "hook" and len(served) == 1:
                raise ConnectionError("temporary gadget failure")
            return await super().serve(session, vm, stop)

    async def scenario():
        to_device, to_vm = asyncio.Queue(), asyncio.Queue()
        device_ws = Pipe(to_device, to_vm)
        vm = FakeVm(Pipe(to_vm, to_device))
        connects = []

        async def connect(url, **kwargs):
            connects.append((url, kwargs["additional_headers"]))
            if failure == "connection" and len(connects) == 1:
                raise ConnectionError("temporary network failure")
            return device_ws

        monkeypatch.setattr("musegadget.link_client._connect_within_origin", lambda: connect)
        with tempfile.TemporaryDirectory(dir="/tmp") as tmp:
            lamp = Lamp(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
            path = Path(tmp) / "mg.sock"
            server = await lamp.serve_local(path)

            async def use_gadget():
                await vm.handshake()
                await vm.accept_control_stream()
                register = await vm.next_message()
                assert register["method"] == "link.register"
                assert register["params"] == {
                    "node_id": "gadget-000001", "display_name": "Lamp", "version": "2.0",
                    "platform": "linux", "device_family": "gadget", "model_id": "muse-gadget-linux",
                    "metadata": {"model_name": "Linux gadget"}, "is_wakeup_supported": False,
                    "commands_v2": {"lamp.on": {"description": "Turn on the lamp", "required": {}, "optional": {}}},
                }
                await vm.send_message({"type": "res", "id": register["id"], "ok": True})
                await vm.send_message({
                    "method": "link.invoke", "id": "inv-1", "command": "lamp.on",
                    "params": {"brightness": 50}, "timeout_ms": 1000,
                })
                assert await vm.next_message() == {
                    "method": "link.result", "id": "inv-1", "ok": True,
                    "payload": {"command": "lamp.on", "params": {"brightness": 50}, "timeout_ms": 1000},
                }
                message = asyncio.ensure_future(ask(path, b'{"message": "hi"}\n'))
                request = await vm.next_frame()
                assert (request.value.verb, request.value.path) == ("POST", "/api/gadget/chat/messages")
                assert json.loads(request.value.body) == {"text": "hi", "output_modality": "text"}
                await vm.send_frame(ServiceFrame.response(request.stream_id, ApplicationResponse(
                    status=200, body=b'{"ok":true,"result":{"message_id":"user-1"}}', end_body=True,
                )))
                assert await message == {"ok": True, "status": 200,
                                         "response": {"ok": True, "result": {"message_id": "user-1"}}}
                assert await ask(path, b'{"op": "muse_name"}\n') == {"ok": True, "muse_name": "Muse"}
                lamp.stop()

            tasks = [asyncio.ensure_future(lamp.run()), asyncio.ensure_future(use_gadget())]
            try:
                await asyncio.gather(*tasks)
                assert await ask(path, b'{"message": "late"}\n') == {
                    "ok": False, "error": "not connected to the Muse",
                }
            finally:
                for task in tasks:
                    task.cancel()
                await asyncio.gather(*tasks, return_exceptions=True)
                server.close()
                await server.wait_closed()
        assert connects == [
            ("wss://hatch.metaaivm.com/v1/noise?vm_id=vm-1", {"Authorization": "Bearer vm-token"}),
        ] * (2 if failure == "connection" else 1)

    asyncio.run(bounded_scenario(scenario()))
    assert served == (["vm-1", "vm-1"] if failure else ["vm-1"])



def test_the_service_describes_the_linux_client_with_its_guide():
    async def describe():
        return Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current())).describe()

    params = asyncio.run(describe()).register_params()
    assert params["commands_v2"]["device.guide"] == device_guide.SPEC
    guide = device_guide.default_guide()
    assert "Hatch" not in guide and len(guide.encode()) <= 2048
    # The rules for this repository's guides (protocols/DEVICE.md, Guides in this repository).
    assert not re.search(r"https?://|www\.|<[A-Za-z!/]|^\s*(```|~~~)|[\x00-\x09\x0b-\x1f\x7f-\x9f]", guide, re.M)
    assert len(re.findall(r"^# ", guide, re.M)) == 1


def test_the_service_sizes_drop_ins_with_its_own_model_and_guide():
    # Drop-ins that overfill the registration budget: big ones, then smaller
    # and smaller ones that pack what is left down to less than the model can add.
    sizes = [4000] * 70 + [2 ** n for n in range(11, -1, -1) for _ in range(2)]
    drop_ins = [commands.DropInCommand(f"pump.p{i:03d}", "x" * size, ("/bin/true",), {}, {}, 1000)
                for i, size in enumerate(sizes)]
    model = {"model_id": "z" * 64, "model_name": "~" * 128,
             "guide": "# Acme Robot\n\n" + "x" * (device_guide.MAX_BYTES - 14)}

    def register_bytes(device):
        return len(encode_message(device.register_message("0" * REGISTER_ID_BYTES)))

    async def describe(**model):
        return Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current(), drop_ins),
                       display_name="Robot", **model).describe()

    default, robot = asyncio.run(describe()), asyncio.run(describe(**model))
    assert MAX_CONTROL_MESSAGE_BYTES - register_bytes(default) < 150
    # Changing what describe() returned would overflow; the service's own settings are sized.
    assert register_bytes(dataclasses.replace(default, **model)) > MAX_CONTROL_MESSAGE_BYTES
    assert register_bytes(robot) <= MAX_CONTROL_MESSAGE_BYTES
    assert (robot.model_id, robot.model_name, robot.guide) == tuple(model.values())
    assert robot.register_params()["commands_v2"]["device.guide"] == device_guide.SPEC
    assert len(robot.commands) < len(default.commands)


@pytest.mark.parametrize("field, value", [
    ("model_id", "Acme Robot"), ("model_name", 'Acme "Robot"'), ("guide", ""),
])
def test_the_service_refuses_a_model_muse_would_not_take(field, value):
    async def make():
        Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()), **{field: value})

    with pytest.raises(ValueError):
        asyncio.run(make())


def test_an_invalid_description_fails_before_any_request(paired_device, monkeypatch):
    def fetch(*args):
        raise AssertionError("fetched VMs")

    monkeypatch.setattr(muse_api, "fetch_vms_with_status", fetch)

    class Robot(Service):
        def describe(self):
            return dataclasses.replace(super().describe(), model_id="Acme Robot")

    async def scenario():
        await Robot(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current())).run()

    with pytest.raises(ValueError, match="model_id"):
        asyncio.run(scenario())


def test_cancelling_a_service_does_not_reconnect(paired_device):
    async def scenario():
        started = asyncio.Event()

        class Lamp(Service):
            async def serve(self, session, vm, stop):
                started.set()
                await stop.wait()
                return Outcome.STOPPED

        lamp = Lamp(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        task = asyncio.ensure_future(lamp.run())
        await started.wait()
        task.cancel()
        with pytest.raises(asyncio.CancelledError):
            await task

    asyncio.run(bounded_scenario(scenario()))


def test_backoff_stays_at_the_ceiling_through_a_long_outage():
    backoff = Backoff()
    for _ in range(1100):  # 2 ** 1024 no longer fits a float
        delay = backoff.next_delay()
    assert delay == 60


@pytest.mark.parametrize("sessions, delays", [
    ([(Outcome.CLOSED, 30, True), (Outcome.CLOSED, 0, False), (Outcome.CLOSED, 0, False)],
     [1, 2, 4]),
    ([(Outcome.CLOSED, 29, True)] * 3, [2, 4, 8]),
    ([(Outcome.CLOSED, 60, False)] * 3, [2, 4, 8]),
    ([(Outcome.AUTH_REJECTED, 30, True), (Outcome.CLOSED, 0, False)], [15, 15]),
    ([(Outcome.FORBIDDEN, 30, True), (Outcome.CLOSED, 0, False)], [15, 15]),
    ([(Outcome.CLOSED, 0, False)] * 6 + [(Outcome.CLOSED, 30, True), (Outcome.CLOSED, 0, False)],
     [2, 4, 8, 16, 32, 60, 1, 2]),
])
def test_reconnect_delay_depends_on_registered_uptime(paired_device, monkeypatch, sessions, delays):
    clock = [100.0]
    monkeypatch.setattr(service_module, "time", SimpleNamespace(
        time=time.time, monotonic=lambda: clock[0],
    ))
    pending = iter(sessions)
    waited = []

    class Lamp(Service):
        async def serve(self, session, vm, stop):
            try:
                outcome, duration, registered = next(pending)
            except StopIteration:
                return Outcome.STOPPED
            if registered:
                session.registered_at = clock[0]
            clock[0] += duration
            return outcome

        async def _sleep(self, seconds):
            waited.append(seconds)
            await asyncio.sleep(0)

    async def scenario():
        lamp = Lamp(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        await asyncio.wait_for(lamp.run(), 3)

    asyncio.run(scenario())
    assert waited == delays


def test_stop_interrupts_the_healthy_reconnect_delay(paired_device):
    async def scenario():
        entered = asyncio.Event()
        served = []

        class Lamp(Service):
            async def serve(self, session, vm, stop):
                served.append(vm["vm_id"])
                session.registered_at = time.monotonic() - 30
                return Outcome.CLOSED

            async def _sleep(self, seconds):
                assert seconds == 1
                entered.set()
                await super()._sleep(seconds)

        lamp = Lamp(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        task = asyncio.ensure_future(lamp.run())
        try:
            await asyncio.wait_for(entered.wait(), 1)
            lamp.stop()
            await asyncio.wait_for(task, 0.5)
            assert served == ["vm-1"]
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    asyncio.run(scenario())


def refresh_with(service_kwargs, pairing, calls=1):
    """Run _maybe_refresh `calls` times on a Service built inside the loop (Python 3.9)."""
    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"),
                          executor=Executor(Account.current()), **service_kwargs)
        result = pairing
        for _ in range(calls):
            result = await service._maybe_refresh(result)
        return result
    return asyncio.run(scenario())


def fresh_pairing() -> dict:
    return {"access_token": "a", "refresh_token": "r", "access_token_saved_at": int(time.time()),
            "node_id": "gadget-000001"}


@pytest.mark.parametrize("invalid_fields", [
    {"refresh_token": None},
    {"access_token_saved_at": None},
    {"node_id": None},   # made before ids were stored: tokens for another id
])
def test_service_waits_for_repaired_pairing(tmp_path, monkeypatch, caplog, invalid_fields):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path))
    valid = fresh_pairing()
    invalid = {**valid, **invalid_fields}
    for key in ("refresh_token", "node_id"):
        if invalid[key] is None:
            del invalid[key]
    config.save_json(config.PAIRING_FILE, invalid)
    path = tmp_path / config.PAIRING_FILE
    original = path.read_bytes()
    fetched = []

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"),
                          executor=Executor(Account.current()))

        def fetch(token, api):
            fetched.append(token)
            return [], 200

        async def sleep(delay):
            if not fetched:
                assert delay == service_module.UNPAIRED_POLL_S
                assert path.read_bytes() == original
                config.save_json(config.PAIRING_FILE, valid)
            else:
                service.stop()

        monkeypatch.setattr(service, "_sleep", sleep)
        monkeypatch.setattr(muse_api, "fetch_vms_with_status", fetch)
        monkeypatch.setattr(muse_api, "refresh_device_token",
                            lambda *args: pytest.fail("unexpected refresh"))
        await asyncio.wait_for(service.run(), 2)

    asyncio.run(scenario())
    assert fetched == [valid["access_token"]]
    assert "musegadget pair --force" in caplog.text


def test_a_start_with_an_sdk_token_keeps_a_fresh_token(monkeypatch):
    monkeypatch.setattr("musegadget.service.muse_api.refresh_device_token",
                        lambda *args: pytest.fail("unexpected refresh"))
    fresh = fresh_pairing()
    assert refresh_with({"sdk_token": "mgst_token"}, fresh) is fresh


def test_a_start_without_an_sdk_token_keeps_a_fresh_token(monkeypatch):
    monkeypatch.setattr("musegadget.service.muse_api.refresh_device_token",
                        lambda *args: pytest.fail("unexpected refresh"))
    fresh = fresh_pairing()
    assert refresh_with({}, fresh) is fresh


def warnings_for(sdk_token, pairing, caplog) -> list[str]:
    """Warn twice on a Service built inside the loop (Python 3.9)."""
    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"),
                          executor=Executor(Account.current()), sdk_token=sdk_token)
        service._warn_if_sdk_token_changed(pairing)
        service._warn_if_sdk_token_changed(pairing)

    caplog.clear()
    with caplog.at_level("WARNING", logger="musegadget.service"):
        asyncio.run(scenario())
    return [r.getMessage() for r in caplog.records]


def test_a_token_changed_since_pairing_says_to_pair_again_once(caplog):
    pairing = {**fresh_pairing(), "sdk_token_hint": "mgst_AAAAAAA"}
    assert warnings_for("mgst_BBBBBBBtoken", pairing, caplog) == [
        "paired with another SDK token, not this one; run `musegadget pair --force` to use it"]


def test_the_token_pairing_used_or_an_older_pairing_says_nothing(caplog):
    assert warnings_for("mgst_AAAAAAAtoken", {"sdk_token_hint": "mgst_AAAAAAA"}, caplog) == []
    assert warnings_for(None, {"sdk_token_hint": "none"}, caplog) == []
    assert warnings_for("mgst_AAAAAAAtoken", fresh_pairing(), caplog) == []


def test_api_root_uses_api_url_v2_or_the_muse_api(monkeypatch):
    monkeypatch.delenv(config.CUSTOM_SERVER_HOSTS_ENV, raising=False)
    assert muse_api.api_root("https://hatch-api.meta.ai") == "https://hatch-api.meta.ai"
    assert muse_api.api_root("https://api.example/") == "https://api.muse.ai"
    assert muse_api.api_root() == "https://api.muse.ai"
    monkeypatch.setenv(config.CUSTOM_SERVER_HOSTS_ENV, "1")
    assert muse_api.api_root("https://api.example/") == "https://api.example"


def test_output_shows_no_sdk_token_characters(tmp_path, monkeypatch, capsys):
    # `musegadget info` shows the token's length and a SHA-256 prefix, as the
    # ESP32 firmware logs it; never any run of the token's own characters.
    import hashlib

    from musegadget import cli
    secret = "FAKEfakeFAKEfake0123456789abcdefghijklmnopA"
    token = "mgst_" + secret
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path))
    monkeypatch.setenv(config.SDK_TOKEN_ENV, token)
    (tmp_path / config.IDENTITY_FILE).write_text(json.dumps({"mac": "02:00:00:ab:cd:ef"}))
    assert cli.main(["info"]) == 0
    captured = capsys.readouterr()
    shown = captured.out + captured.err
    digest = hashlib.sha256(token.encode()).hexdigest()[:8]
    assert f"SDK token: {len(token)} chars, sha256 {digest}\n" in shown
    assert not [secret[i:i + 8] for i in range(len(secret) - 7) if secret[i:i + 8] in shown]
    assert config.sdk_token_fingerprint(None) == "none"


def test_reconnected_sessions_share_command_slots(monkeypatch):
    from musegadget.link_client import MAX_CONCURRENT_INVOKES, Outcome

    sessions = []

    class Session:
        registered_at = None

        def __init__(self, **options):
            sessions.append(options)

        async def run(self, stop):
            return Outcome.CLOSED

    monkeypatch.setattr("musegadget.service.LinkSession", Session)

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        vm = {"vm_id": "test", "vm_name": "test", "vm_auth_token": "unused"}
        await service._session(vm, {})
        await service._session(vm, {})
        slots = sessions[0]["invoke_slots"]
        assert slots is sessions[1]["invoke_slots"]
        other = Service(identity=service.identity, executor=service.executor)
        assert other._invoke_slots is not slots
        for _ in range(MAX_CONCURRENT_INVOKES):
            await asyncio.wait_for(slots.acquire(), 1)
        assert slots.locked()
        for _ in range(MAX_CONCURRENT_INVOKES):
            slots.release()

    asyncio.run(scenario())


# Drive the production run loop with synthetic API responses and a recorded
# stop-aware delay. asyncio's watchdog keeps using its real monotonic clock.
def run_auth_cycles(tmp_path, monkeypatch, statuses, outcomes=(), refresh_status=200, stop_at_sleep=False):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path))
    config.save_json(config.PAIRING_FILE, fresh_pairing())
    trace = []

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"),
                          executor=Executor(Account.current()))
        loop = asyncio.get_running_loop()
        pending_statuses = iter(statuses)
        pending_outcomes = iter(outcomes)

        def fetch(token, api):
            status = next(pending_statuses)
            trace.append(("fetch", token, status))
            if len([x for x in trace if x[0] == "fetch"]) == len(statuses) and status == 401 and not stop_at_sleep:
                loop.call_soon_threadsafe(service.stop)
            return ([{"is_default": True}] if status == 200 else []), status

        def refresh(*args):
            trace.append(("refresh", refresh_status))
            return ({"access_token": "new-a", "refresh_token": "new-r"}
                    if refresh_status == 200 else None), refresh_status

        async def sleep(seconds):
            trace.append(("sleep", seconds))
            if stop_at_sleep:
                service.stop()
            await asyncio.sleep(0)

        async def session(vm, pairing):
            result = next(pending_outcomes)
            trace.append(("session", result[0]))
            return result

        monkeypatch.setattr(muse_api, "fetch_vms_with_status", fetch)
        monkeypatch.setattr(muse_api, "refresh_device_token", refresh)
        monkeypatch.setattr(service, "_sleep", sleep)
        monkeypatch.setattr(service, "_session", session)
        await asyncio.wait_for(service.run(), 3)

    asyncio.run(scenario())
    return trace


def test_repeated_rejections_after_successful_refresh_are_paced(tmp_path, monkeypatch, caplog):
    trace = run_auth_cycles(tmp_path, monkeypatch, [401] * 4)
    assert [x[2] for x in trace if x[0] == "fetch"] == [401] * 4
    # The first refresh gets one immediate retry. Later rejected refreshed
    # tokens must encounter a positive delay before another fetch/refresh cycle.
    fetch_indices = [i for i, event in enumerate(trace) if event[0] == "fetch"]
    for left, right in zip(fetch_indices[1:], fetch_indices[2:]):
        assert any(event[0] == "sleep" and event[1] >= service_module.AUTH_BACKOFF_MIN_S
                   for event in trace[left + 1:right]), trace
    assert "new-a" not in caplog.text and "new-r" not in caplog.text


def test_temporary_token_rejection_retries_immediately_with_the_saved_token(tmp_path, monkeypatch):
    trace = run_auth_cycles(tmp_path, monkeypatch, [401, 200], [(Outcome.STOPPED, 0)])
    assert [x[1] for x in trace if x[0] == "fetch"] == ["a", "new-a"]
    assert [x for x in trace if x[0] == "refresh"] == [("refresh", 200)]
    assert not [x for x in trace if x[0] == "sleep"]


def test_healthy_session_resets_rejection_backoff(tmp_path, monkeypatch):
    trace = run_auth_cycles(tmp_path, monkeypatch, [401] * 6 + [200, 401, 401, 200],
                            [(Outcome.CLOSED, service_module.HEALTHY_SESSION_S), (Outcome.STOPPED, 0)])
    assert [x[1] for x in trace if x[0] == "sleep"] == [15, 15, 15, 16, 32, 1, 15]


@pytest.mark.parametrize("refresh_status, retained", [(401, False), (503, True)])
def test_forced_refresh_failure_keeps_revocation_distinct_from_transient_failure(
    tmp_path, monkeypatch, refresh_status, retained,
):
    # Stopped at its first wait: a stop during the refresh would end the loop before it waits at all.
    trace = run_auth_cycles(tmp_path, monkeypatch, [401], refresh_status=refresh_status, stop_at_sleep=True)
    sleeps = [x[1] for x in trace if x[0] == "sleep"]
    # A transient failure waits to retry the same pairing; a revoked one is gone, and nothing waits for it.
    if retained:
        assert sleeps == [service_module.TOKEN_RETRY_S]
    else:
        assert service_module.TOKEN_RETRY_S not in sleeps
    assert (tmp_path / config.PAIRING_FILE).exists() is retained
    if retained:
        assert config.load_json(config.PAIRING_FILE)["access_token"] == "a"


def test_stop_wakes_the_real_rejection_delay_without_more_api_calls(tmp_path, monkeypatch):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path))
    config.save_json(config.PAIRING_FILE, fresh_pairing())
    fetches = []

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"),
                          executor=Executor(Account.current()))
        entered = asyncio.Event()
        original_sleep = service._sleep

        async def sleep(seconds):
            assert seconds >= service_module.AUTH_BACKOFF_MIN_S
            entered.set()
            await original_sleep(seconds)

        def fetch(*args):
            fetches.append(1)
            assert len(fetches) < 10, "unpaced rejection loop"
            return [], 401

        monkeypatch.setattr(muse_api, "fetch_vms_with_status", fetch)
        monkeypatch.setattr(muse_api, "refresh_device_token",
                            lambda *args: ({"access_token": "new-a", "refresh_token": "new-r"}, 200))
        monkeypatch.setattr(service, "_sleep", sleep)
        task = asyncio.ensure_future(service.run())
        try:
            await asyncio.wait_for(entered.wait(), 1)
            assert len(fetches) == 2
            service.stop()
            await asyncio.wait_for(task, 1)
            assert len(fetches) == 2
        finally:
            service.stop()
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    asyncio.run(scenario())


def test_age_based_refresh_keeps_pairing_and_observes_retry_cooldown(tmp_path, monkeypatch):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path))
    calls = []
    fresh = fresh_pairing()
    fresh["access_token_saved_at"] -= service_module.TOKEN_REFRESH_AGE_S + 1

    def refresh(*args):
        calls.append(1)
        return None, 503

    monkeypatch.setattr(muse_api, "refresh_device_token", refresh)
    config.save_json(config.PAIRING_FILE, fresh)   # only the saved pairing rotates
    assert refresh_with({}, fresh, calls=2) is fresh
    assert calls == [1]


def test_repeated_rejection_backoff_is_bounded_in_the_run_loop(tmp_path, monkeypatch):
    trace = run_auth_cycles(tmp_path, monkeypatch, [401] * 10)
    delays = [x[1] for x in trace if x[0] == "sleep"]
    assert len(delays) == 9
    assert all(service_module.AUTH_BACKOFF_MIN_S <= delay <= service_module.BACKOFF_MAX_S
               for delay in delays)
    assert delays[-1] == service_module.BACKOFF_MAX_S


@pytest.mark.parametrize("stored, used", [
    ({"node_id": "gadget-000001"}, "gadget-000001"),
    ({"node_id": "homelink-000001"}, "homelink-000001"),   # a stored id is never renamed
])
def test_a_token_refresh_names_and_keeps_the_paired_node_id(monkeypatch, tmp_path, stored, used):
    # The stored id is never renamed: a refresh asks for it and the
    # rotated pairing still holds it.
    calls = []

    def refresh(refresh_token, node_id, api, sdk_token):
        calls.append(node_id)
        return {"access_token": "a2", "refresh_token": "r2"}, 200

    monkeypatch.setattr("musegadget.service.muse_api.refresh_device_token", refresh)
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path))
    stale = {"access_token": "a", "refresh_token": "r", "access_token_saved_at": 0, **stored}
    config.save_json(config.PAIRING_FILE, stale)

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01").for_pairing(stale),
                          executor=Executor(Account.current()))
        return await service._maybe_refresh(stale)

    rotated = asyncio.run(scenario())
    assert calls == [used]
    assert rotated["access_token"] == "a2" and config.load_json(config.PAIRING_FILE) == rotated
    assert Identity("02:00:00:00:00:01").for_pairing(rotated).node_id == used


@pytest.mark.parametrize("stored", [{}, {"pairing_id": "synthetic-pairing"}])
def test_a_token_rotation_keeps_the_pairings_owner(monkeypatch, tmp_path, stored):
    # Whatever acts for the pairing meanwhile (a voice call, config.pairing_is()) carries on through a rotation, for a
    # pairing saved before pairings had ids too.
    monkeypatch.setattr("musegadget.service.muse_api.refresh_device_token",
                        lambda *a: ({"access_token": "a2", "refresh_token": "r2"}, 200))
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path))
    stale = {"access_token": "a", "refresh_token": "r", "access_token_saved_at": 0, "node_id": "gadget-000001",
             **stored}
    config.save_json(config.PAIRING_FILE, stale)
    owner = config.pairing_owner(stale)

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01").for_pairing(stale),
                          executor=Executor(Account.current()))
        return await service._maybe_refresh(stale)

    rotated = asyncio.run(scenario())
    assert rotated["refresh_token"] == "r2" and config.load_json(config.PAIRING_FILE) == rotated
    assert config.pairing_is(owner)


def test_a_rotation_never_brings_back_a_pairing_changed_meanwhile(monkeypatch, tmp_path):
    # Unpaired (or paired again) while the refresh was out: the rotated tokens aren't saved over what's there now.
    monkeypatch.setattr("musegadget.service.muse_api.refresh_device_token",
                        lambda *a: (config.delete_json(config.PAIRING_FILE),
                                    ({"access_token": "a2", "refresh_token": "r2"}, 200))[1])
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path))
    stale = {"access_token": "a", "refresh_token": "r", "access_token_saved_at": 0}
    config.save_json(config.PAIRING_FILE, stale)

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01").for_pairing(stale),
                          executor=Executor(Account.current()))
        return await service._maybe_refresh(stale)

    assert asyncio.run(scenario()) is None and config.load_json(config.PAIRING_FILE) is None


@pytest.mark.parametrize("stored, used", [
    ({"node_id": "gadget-000001"}, "gadget-000001"),
    ({"node_id": "homelink-000001"}, "homelink-000001"),
])
def test_the_service_registers_with_the_pairings_node_id(monkeypatch, stored, used):
    # The service follows the pairing it connects with, even one made after
    # it started (a `pair --force` meanwhile).
    pairing = {"access_token": "a", "refresh_token": "r", "access_token_saved_at": int(time.time()), **stored}
    monkeypatch.setattr(service_module.tls, "client_context", lambda: None)
    monkeypatch.setattr(service_module.config, "load_json", lambda name, *args: dict(pairing))
    monkeypatch.setattr(service_module.muse_api, "fetch_vms_with_status",
                        lambda *args: ([{"vm_id": "vm", "vm_name": "vm", "vm_auth_token": "t",
                                         "is_default": True}], 200))
    seen = []

    class Probe(Service):
        async def _session(self, vm, pairing):
            seen.append((self.identity.node_id, self.describe().node_id))
            return Outcome.STOPPED, 0.0

    async def scenario():
        probe = Probe(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        await probe.run()

    asyncio.run(scenario())
    assert seen == [(used, used)]


DEFAULT_VM = {"vm_id": "vm-default", "vm_name": "default", "vm_auth_token": "t1", "is_default": True}
SETUP_VM = {"vm_id": "vm-setup", "vm_name": "setup", "vm_auth_token": "t2", "is_default": False}


@pytest.mark.parametrize("preferred, chosen", [
    ("vm-setup", "vm-setup"),       # the VM the Muse app was on during setup
    ("vm-gone", "vm-default"),      # no longer listed (a reset replaced it): the default
    ("", "vm-default"),
    (None, "vm-default"),           # a pairing made before setup named a VM
    (42, "vm-default"),
])
def test_the_service_connects_to_the_vm_setup_named(monkeypatch, preferred, chosen):
    pairing = {"access_token": "a", "refresh_token": "r", "access_token_saved_at": int(time.time()),
               "node_id": "gadget-000001"}
    if preferred is not None:
        pairing["preferred_vm_id"] = preferred
    monkeypatch.setattr(service_module.tls, "client_context", lambda: None)
    monkeypatch.setattr(service_module.config, "load_json", lambda name, *args: dict(pairing))
    monkeypatch.setattr(service_module.muse_api, "fetch_vms_with_status",
                        lambda *args: ([dict(DEFAULT_VM), dict(SETUP_VM)], 200))
    seen = []

    class Probe(Service):
        async def _session(self, vm, pairing):
            seen.append(vm["vm_id"])
            return Outcome.STOPPED, 0.0

    async def scenario():
        await Probe(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current())).run()

    asyncio.run(scenario())
    assert seen == [chosen]


def test_select_vm_without_a_default_takes_the_first():
    plain = [dict(SETUP_VM, vm_id="a"), dict(SETUP_VM, vm_id="b")]
    assert service_module.select_vm(plain)["vm_id"] == "a"
    assert service_module.select_vm(plain, "b")["vm_id"] == "b"
    assert service_module.select_vm([], "b") is None
    # Matched as the session connects: vm_id, else its URL's first label; never its name.
    named = [dict(SETUP_VM, vm_id="", vm_name="Kitchen", vm_url="wss://vm-named.example/"), dict(DEFAULT_VM)]
    assert service_module.select_vm(named, "vm-named") is named[0]
    assert service_module.select_vm(named, "Kitchen") is named[1]


def test_an_unpair_heard_late_keeps_a_new_pairing(tmp_path, monkeypatch):
    # The Muse's unpair (or a revoked token) for the pairing a session ran with: its owner's state goes. Paired again
    # meanwhile: the new owner's stays.
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))   # made by this package: swept on unpair
    config.save_json(config.IDENTITY_FILE, {})
    old, new = {"access_token": "a", "refresh_token": "r"}, {"access_token": "b", "refresh_token": "s"}
    config.save_json(config.PAIRING_FILE, new)
    config.save_json("notes.json", {"x": 1})
    service_module.forget_owner_of(old)
    assert config.load_json(config.PAIRING_FILE) == new and config.load_json("notes.json")
    service_module.forget_owner_of(new)
    assert config.load_json(config.PAIRING_FILE) is None and config.load_json("notes.json") is None


def _owner_record(n: int) -> dict:
    return {"access_token": f"synthetic-{n}", "refresh_token": f"fixture-{n}",
            "access_token_saved_at": int(time.time()), "node_id": "gadget-000001"}


def test_a_pairing_removed_or_replaced_ends_the_session_and_routing_at_once(tmp_path, monkeypatch):
    # `musegadget unpair` and `musegadget pair --force` run in their own process: the service stops routing local
    # messages to the old owner's session at once, ends it, and moves to the pairing there is now. A token rotation
    # keeps the session.
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    monkeypatch.setattr(service_module, "OWNER_POLL_S", 0.01)
    sessions = []

    class LocalSession:
        def __init__(self, **kwargs):
            self.vm_id = kwargs["vm_id"]
            self.owner_guard = kwargs.get("owner_guard")
            self.registered_at = time.monotonic()
            self.registered = asyncio.Event()
            self.muse_name = None
            self.ended = False
            sessions.append(self)

        async def run(self, stop):
            self.registered.set()
            await stop.wait()
            self.ended = True
            return Outcome.STOPPED

    def fetched(access, api):
        return [{"vm_id": access[-1], "is_default": True, "vm_auth_token": "fixture", "vm_name": "fixture"}], 200

    monkeypatch.setattr(service_module.tls, "client_context", lambda: None)
    monkeypatch.setattr(service_module.muse_api, "fetch_vms_with_status", fetched)
    monkeypatch.setattr(service_module, "LinkSession", LocalSession)
    monkeypatch.setattr(service_module, "UNPAIRED_POLL_S", 0.01)

    async def until(check):
        for _ in range(500):
            if check():
                return
            await asyncio.sleep(0.01)
        raise AssertionError("timed out")

    async def scenario():
        config.save_pairing(_owner_record(1))
        daemon = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        task = asyncio.create_task(daemon.run())
        await until(lambda: daemon._routable() is not None)
        first = daemon._current
        assert first.owner_guard()
        # A rotation: new tokens, the same owner. The session stays.
        rotated = {**config.load_json(config.PAIRING_FILE), "access_token": "synthetic-1b", "refresh_token": "r-1b"}
        config.save_json(config.PAIRING_FILE, rotated)
        await asyncio.sleep(0.05)
        assert daemon._routable() is first and not first.ended and first.owner_guard()
        config.forget_owner()
        assert daemon._routable() is None   # at once, before the session has noticed
        assert not first.owner_guard()   # and nothing more is sent on it, a send waiting for its lock included
        await until(lambda: first.ended)
        config.save_pairing(_owner_record(2))
        await until(lambda: daemon._routable() is not None and daemon._current is not first)
        assert daemon._current.vm_id == "2"
        assert daemon._current.owner_guard() and not first.owner_guard()   # the old session's stays shut
        assert not task.done()   # the service runs on
        daemon.stop()
        await asyncio.wait_for(task, 3)

    asyncio.run(scenario())


def test_a_pairing_replaced_while_its_vms_are_fetched_is_never_connected_with(tmp_path, monkeypatch):
    # `musegadget pair --force` (or unpair) lands while the service looks up the old pairing's VMs: no session opens
    # with the old owner's VM bearer; the service reads the pairing there is now.
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    sessions = []

    class LocalSession:
        def __init__(self, **kwargs):
            sessions.append(kwargs["vm_auth_token"])
            self.registered_at = None
            self.registered = asyncio.Event()
            self.muse_name = None

        async def run(self, stop):
            await stop.wait()
            return Outcome.STOPPED

    def fetched(access, api):
        if access == "synthetic-1":
            config.save_pairing(_owner_record(2))   # meanwhile, in another process
        return [{"vm_id": "vm", "is_default": True, "vm_auth_token": f"bearer-for-{access}", "vm_name": "vm"}], 200

    monkeypatch.setattr(service_module.tls, "client_context", lambda: None)
    monkeypatch.setattr(service_module.muse_api, "fetch_vms_with_status", fetched)
    monkeypatch.setattr(service_module, "LinkSession", LocalSession)

    async def scenario():
        config.save_pairing(_owner_record(1))
        daemon = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        task = asyncio.create_task(daemon.run())
        for _ in range(500):
            if sessions:
                break
            await asyncio.sleep(0.01)
        daemon.stop()
        await asyncio.wait_for(task, 3)
        assert sessions == ["bearer-for-synthetic-2"]

    asyncio.run(scenario())


def test_a_pairing_replaced_while_the_old_one_s_lookup_fails_connects_without_waiting(tmp_path, monkeypatch):
    # The old pairing's lookup answers 401 after `pair --force` saved a new one: the service doesn't refresh or back
    # off for the old owner; it reads the new pairing at once.
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    sessions, refreshed = [], []

    class LocalSession:
        def __init__(self, **kwargs):
            sessions.append(kwargs["vm_auth_token"])
            self.registered_at = None
            self.registered = asyncio.Event()
            self.muse_name = None

        async def run(self, stop):
            await stop.wait()
            return Outcome.STOPPED

    def fetched(access, api):
        if access == "synthetic-1":
            config.save_pairing(_owner_record(2))
            return [], 401
        return [{"vm_id": "vm", "is_default": True, "vm_auth_token": f"bearer-for-{access}", "vm_name": "vm"}], 200

    monkeypatch.setattr(service_module.tls, "client_context", lambda: None)
    monkeypatch.setattr(service_module.muse_api, "fetch_vms_with_status", fetched)
    monkeypatch.setattr(service_module.muse_api, "refresh_device_token",
                        lambda *args, **kwargs: refreshed.append(args) or (None, None))
    monkeypatch.setattr(service_module, "LinkSession", LocalSession)

    async def scenario():
        config.save_pairing(_owner_record(1))
        daemon = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        task = asyncio.create_task(daemon.run())
        for _ in range(300):
            if sessions:
                break
            await asyncio.sleep(0.01)
        daemon.stop()
        await asyncio.wait_for(task, 3)
        assert sessions == ["bearer-for-synthetic-2"] and refreshed == []

    asyncio.run(scenario())


@pytest.mark.parametrize("meanwhile", ["paired again", "its tokens rotated"])
def test_a_pairing_changed_while_its_token_refreshes_is_read_without_waiting(tmp_path, monkeypatch, meanwhile):
    # The pairing's lookup answers 401, and another process saves a pairing during the refresh that follows (`pair
    # --force`, or the same owner's rotation): the service reads it at once instead of waiting to retry.
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    sessions = []

    class LocalSession:
        def __init__(self, **kwargs):
            sessions.append(kwargs["vm_auth_token"])
            self.registered_at = None
            self.registered = asyncio.Event()
            self.muse_name = None

        async def run(self, stop):
            await stop.wait()
            return Outcome.STOPPED

    def fetched(access, api):
        if access == "synthetic-1":
            return [], 401
        return [{"vm_id": "vm", "is_default": True, "vm_auth_token": f"bearer-for-{access}", "vm_name": "vm"}], 200

    def refresh(*args, **kwargs):
        if meanwhile == "paired again":   # in another process
            config.save_pairing(_owner_record(2))
        else:
            rotated = {**config.load_json(config.PAIRING_FILE), "access_token": "synthetic-2", "refresh_token": "r2"}
            with config.owner_lock():
                config.save_json(config.PAIRING_FILE, rotated)
        return None, None

    monkeypatch.setattr(service_module.tls, "client_context", lambda: None)
    monkeypatch.setattr(service_module.muse_api, "fetch_vms_with_status", fetched)
    monkeypatch.setattr(service_module.muse_api, "refresh_device_token", refresh)
    monkeypatch.setattr(service_module, "LinkSession", LocalSession)

    async def scenario():
        config.save_pairing(_owner_record(1))
        daemon = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        task = asyncio.create_task(daemon.run())
        for _ in range(300):
            if sessions:
                break
            await asyncio.sleep(0.01)
        daemon.stop()
        await asyncio.wait_for(task, 3)
        assert sessions == ["bearer-for-synthetic-2"]

    asyncio.run(scenario())


def test_the_vm_chosen_and_its_session_id_match_the_esp32():
    # protocols/test-vectors/vm-select-v1.json, which esp32/tests/test_vm_select_vectors.py runs too: the same
    # account entries and setup hint pick the same VM, named by the same id, on both clients.
    vectors = Path(__file__).resolve().parents[2] / "protocols" / "test-vectors" / "vm-select-v1.json"
    for case in json.loads(vectors.read_text())["cases"]:
        vms = [{**vm, "vm_auth_token": "token"} for vm in case["vms"]]
        chosen = service_module.select_vm(vms, case["preferred"])
        assert chosen["vm_name"] == case["expect"]["vm_name"], case["name"]
        assert (muse_api.vm_session_id(chosen) or None) == case["expect"]["session_id"], case["name"]


def test_a_session_names_a_vm_listed_without_an_id_by_its_url(tmp_path, monkeypatch):
    # The id the session connects with is the one the VM was chosen by (vm-select-v1.json): never its name.
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    named = []

    class LocalSession:
        def __init__(self, **kwargs):
            named.append(kwargs["vm_id"])
            self.registered_at = None
            self.registered = asyncio.Event()

        async def run(self, stop):
            return Outcome.CLOSED

    monkeypatch.setattr(service_module, "LinkSession", LocalSession)

    async def scenario():
        daemon = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        vm = {"vm_id": "", "vm_name": "Kitchen", "vm_url": "wss://vm-two.example/", "vm_auth_token": "t"}
        await daemon._session(vm, {"access_token": "a", "refresh_token": "r"})
        bare = {"vm_id": "", "vm_name": "Bare", "vm_url": "wss://localhost/", "vm_auth_token": "t"}
        daemon._owner_gone = True   # the last session ended for an owner change: this attempt backs off, never spins
        assert (await daemon._session(bare, {"access_token": "a", "refresh_token": "r"}))[0] is Outcome.CLOSED
        assert named == ["vm-two"] and not daemon._owner_gone   # and none for a VM with no id to take

    asyncio.run(scenario())


def test_a_message_waiting_to_go_never_goes_to_an_owner_who_left_meanwhile(monkeypatch):
    # The session is taken when the request comes; the pairing can change while it waits (for the chat, or its
    # subscription): at the send, it goes only to the session of the pairing there is then.
    async def scenario():
        daemon = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        session = FakeSession()
        answers = iter([session, None])   # routable when asked, gone by the send
        monkeypatch.setattr(daemon, "_routable", lambda: next(answers))
        with pytest.raises(ConnectionError):
            await daemon._local_request(json.dumps({"message": "hello"}).encode())
        assert session.sent == []

    asyncio.run(scenario())



@pytest.fixture
def no_wake_jitter(monkeypatch):
    monkeypatch.setattr(service_module, "_wake_jitter", lambda: 0.0)


@pytest.mark.parametrize("wake_status", [200, 401, 404, 429, 502, None])
def test_an_unreachable_vm_is_woken_at_most_once_per_interval(paired_device, no_wake_jitter, monkeypatch, caplog,
                                                                 wake_status):
    clock = [100.0]
    monkeypatch.setattr(service_module, "time", SimpleNamespace(
        time=time.time, monotonic=lambda: clock[0],
    ))
    woken, refreshed = [], []
    monkeypatch.setattr(muse_api, "wake_vm", lambda token, vm_id, api: woken.append((token, vm_id, clock[0]))
                        or muse_api.WakeAnswer(wake_status))
    monkeypatch.setattr(muse_api, "refresh_device_token",
                        lambda *args, **kwargs: refreshed.append(args) or (None, 500))
    pending = iter([Outcome.UNREACHABLE] * 5 + [Outcome.CLOSED])
    waited = []

    class Lamp(Service):
        async def serve(self, session, vm, stop):
            return next(pending, Outcome.STOPPED)

        async def _sleep(self, seconds):
            waited.append(seconds)
            if self._wake_task is not None:     # its answer lands before the clock moves on
                await asyncio.gather(self._wake_task, return_exceptions=True)
            clock[0] += seconds
            await asyncio.sleep(0)

    async def scenario():
        lamp = Lamp(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        await asyncio.wait_for(lamp.run(), 3)

    asyncio.run(scenario())
    # Waking changes nothing about the reconnect delay. The attempts come at
    # 100, 102, 106, 114 and 130 s: the fifth is the first 30 s after a wake,
    # unless the API refused it or has no wake for it (10 minutes), or limited it (60 s without a Retry-After).
    assert waited == [2, 4, 8, 16, 32, 60]
    if wake_status in (401, 404, 429):
        assert woken == [("a", "vm-1", 100.0)]
        logged = {401: "didn't let this device wake its Muse", 404: "has no wake for this device's Muse",
                  429: "limited VM wakes"}[wake_status]
        assert caplog.text.count(logged) == 1
    else:
        assert woken == [("a", "vm-1", 100.0), ("a", "vm-1", 130.0)]
    assert refreshed == []      # no wake's answer is a refused token


def test_a_limited_wake_waits_its_retry_after_else_backs_off(paired_device, no_wake_jitter, monkeypatch, caplog):
    clock = [1000.0]
    monkeypatch.setattr(service_module, "time", SimpleNamespace(time=time.time, monotonic=lambda: clock[0]))
    answers, refreshed = [], []
    monkeypatch.setattr(muse_api, "wake_vm", lambda *args: answers.pop(0))
    monkeypatch.setattr(muse_api, "refresh_device_token", lambda *args, **kwargs: refreshed.append(args) or (None, 500))
    vm = {"vm_id": "vm-1", "vm_name": "muse", "vm_auth_token": "vm-token"}

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        pairing = config.load_json(config.PAIRING_FILE)
        service._wake_owner = config.pairing_owner(pairing)   # as _start_wake sets it

        async def wake(status, retry_after=None):
            answers.append(muse_api.WakeAnswer(status, retry_after))
            service._next_wake = clock[0] + service_module.WAKE_INTERVAL_S   # as _start_wake sets it
            await service._wake(vm, pairing, "https://api.example")
            return service._wake_due("vm-1") - clock[0]

        # Its Retry-After, at least the 30 s floor and at most an hour.
        assert [await wake(429, s) for s in (120.0, 5.0, 0.0, 86400.0)] == [120, 30, 30, 3600]
        # Without one: twice the last such wait, up to an hour.
        assert [await wake(429) for _ in range(8)] == [60, 120, 240, 480, 960, 1920, 3600, 3600]
        assert await wake(200) == 30                            # a working wake starts it over
        assert await wake(429) == 60
        # No answer, or a 5xx (the API's own trouble), says nothing of the limit: the floor for it, and the
        # backoff carries on.
        assert [await wake(None), await wake(502), await wake(429)] == [30, 30, 120]
        # A 404 holds the next off like a refusal, logged once, and ends the limit too.
        assert [await wake(404), await wake(404), await wake(429)] == [600, 600, 60]
        assert [await wake(401), await wake(429)] == [600, 60]
        # A 503 that says when to come back is waited out like a limit, and leaves the backoff as it was; one that
        # doesn't is the API's own trouble: the floor.
        assert [await wake(429), await wake(503, 300.0), await wake(503), await wake(429)] == [120, 300, 30, 240]

    asyncio.run(scenario())
    assert answers == [] and refreshed == []
    assert caplog.text.count("has no wake for this device's Muse") == 1


def test_wake_limits_and_holds_are_the_owners_who_got_them(paired_device, no_wake_jitter, monkeypatch):
    # A limit or a hold that owner A's wake got never holds off the wakes of owner B, paired over A with the service
    # running; a token rotation keeps the owner's. A's answer arriving after B's first wake request holds nothing off.
    clock = [1000.0]
    monkeypatch.setattr(service_module, "time", SimpleNamespace(time=time.time, monotonic=lambda: clock[0]))
    woken, answers = [], []
    monkeypatch.setattr(muse_api, "wake_vm", lambda token, vm_id, api: woken.append(token) or answers.pop(0))
    vm = {"vm_id": "vm-1", "vm_name": "muse", "vm_auth_token": "vm-token"}

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        a = config.load_json(config.PAIRING_FILE)

        async def wake(pairing, answer):
            answers.append(answer)
            service._start_wake(vm, pairing, "https://api.example")
            if service._wake_task is not None:
                await asyncio.wait([service._wake_task])
            return service._wake_due("vm-1") - clock[0]

        assert await wake(a, muse_api.WakeAnswer(429, 3600.0)) == 3600
        rotated = {**a, "access_token": "a2", "refresh_token": "r2", "pairing_id": config.pairing_owner(a)}
        config.save_json(config.PAIRING_FILE, rotated)
        answers.append(muse_api.WakeAnswer(200))
        service._start_wake(vm, rotated, "https://api.example")   # the same owner: still held off
        assert woken == ["a"]
        answers.clear()
        b = {**fresh_pairing(), "access_token": "b", "refresh_token": "rb", "pairing_id": "owner-b"}
        config.save_json(config.PAIRING_FILE, b)
        assert await wake(b, muse_api.WakeAnswer(404)) == 600   # another owner: asked at once
        assert woken == ["a", "b"]

        # A's 429 landing once B's wakes have begun holds nothing off for B.
        config.save_json(config.PAIRING_FILE, a)
        service._next_wake = float("-inf")
        service._wake_owner, service._wake_holds = config.pairing_owner(a), {}
        late = []

        asked = threading.Event()

        def slow_wake(token, vm_id, api):
            late.append(token)
            asked.set()
            return muse_api.WakeAnswer(429, 3600.0)

        monkeypatch.setattr(muse_api, "wake_vm", slow_wake)
        held = asyncio.get_running_loop().create_future()
        real_to_thread = asyncio.to_thread

        async def to_thread(fn, *args):
            result = await real_to_thread(fn, *args)
            await held   # A's answer comes back only after B's first wake request
            return result

        monkeypatch.setattr(service_module.asyncio, "to_thread", to_thread)
        service._start_wake(vm, a, "https://api.example")
        assert await real_to_thread(asked.wait, 5)   # A's wake has gone out (its answer waits on `held`)
        config.save_json(config.PAIRING_FILE, b)
        service._start_wake(vm, b, "https://api.example")   # A's still pending: B's state starts afresh
        held.set_result(None)
        await asyncio.wait([service._wake_task])
        assert late == ["a"] and service._wake_due("vm-1") == float("-inf") and service._wake_owner == "owner-b"

    asyncio.run(scenario())


def test_wake_holds_are_each_vms_and_a_late_refusal_holds_nothing_off(paired_device, no_wake_jitter, monkeypatch):
    # A hold one VM's wake got never holds off another VM's (a reconnect that picked another, say), past the 30 s
    # floor for any wake, and going back to the first VM finds its hold still there. A refusal that comes back once
    # the pairing is gone (removed or replaced while the wake was out) holds nothing off.
    clock = [1000.0]
    monkeypatch.setattr(service_module, "time", SimpleNamespace(time=time.time, monotonic=lambda: clock[0]))
    woken, answers = [], []

    def wake_vm(token, vm_id, api):
        woken.append(vm_id)
        answer, then = answers.pop(0)
        if then:
            then()
        return answer

    monkeypatch.setattr(muse_api, "wake_vm", wake_vm)

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        pairing = config.load_json(config.PAIRING_FILE)

        async def wake(vm_id, answer, then=None):
            answers[:] = [(answer, then)]
            service._start_wake({"vm_id": vm_id, "vm_name": "muse", "vm_auth_token": "t"}, pairing,
                                "https://api.example")
            if service._wake_task is not None and not service._wake_task.done():
                await asyncio.wait([service._wake_task])
            return service._wake_due(vm_id) - clock[0]

        WakeAnswer = muse_api.WakeAnswer
        assert await wake("vm-1", WakeAnswer(429, 3600.0)) == 3600
        clock[0] += 2
        assert await wake("vm-2", WakeAnswer(404)) == 28 and woken == ["vm-1"]   # the floor, whichever VM
        clock[0] += 29
        assert await wake("vm-2", WakeAnswer(404)) == 600 and woken == ["vm-1", "vm-2"]   # vm-1's hold isn't vm-2's
        clock[0] += 31
        assert await wake("vm-1", WakeAnswer(200)) == 3600 - 62 and woken == ["vm-1", "vm-2"]   # vm-1's, still
        # However many VMs the service moves through, a hold that hasn't ended stays.
        for n in range(3, 3 + service_module.WAKE_HOLD_VMS + 4):
            clock[0] += 31
            assert await wake(f"vm-{n}", WakeAnswer(429, 3600.0)) == 3600
        clock[0] += 31
        assert await wake("vm-1", WakeAnswer(200)) > 0 and "vm-1" in service._wake_holds
        assert woken.count("vm-1") == 1
        clock[0] += 3600   # every hold has ended: the next VM's makes room
        assert await wake("vm-new", WakeAnswer(404)) == 600 and len(service._wake_holds) == 1
        clock[0] += 700
        replaced = {**pairing, "refresh_token": "r2", "pairing_id": "owner-b"}
        await wake("vm-2", WakeAnswer(401), lambda: config.save_json(config.PAIRING_FILE, replaced))
        pairing = replaced   # the new owner's first wake goes at once: the late refusal was the old owner's
        assert await wake("vm-2", WakeAnswer(200)) == 30 and woken[-2:] == ["vm-2", "vm-2"]

    asyncio.run(scenario())


def test_wake_jitter_spreads_every_wait_up_to_a_quarter(paired_device, monkeypatch):
    clock = [1000.0]
    monkeypatch.setattr(service_module, "time", SimpleNamespace(time=time.time, monotonic=lambda: clock[0]))
    monkeypatch.setattr(service_module, "_wake_jitter", lambda: 1.0)   # the longest
    answers = []
    monkeypatch.setattr(muse_api, "wake_vm", lambda *args: answers.pop(0))
    vm = {"vm_id": "vm-1", "vm_name": "muse", "vm_auth_token": "vm-token"}

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        pairing = config.load_json(config.PAIRING_FILE)
        waits = []
        for answer in (muse_api.WakeAnswer(200), muse_api.WakeAnswer(429), muse_api.WakeAnswer(429, 100.0),
                       muse_api.WakeAnswer(404)):
            answers.append(answer)
            clock[0] = max(clock[0], service._wake_due("vm-1"))
            service._start_wake(vm, pairing, "https://api.example")
            await asyncio.wait([service._wake_task])
            waits.append(service._wake_due("vm-1") - clock[0])
        return waits

    assert asyncio.run(scenario()) == [37.5, 75.0, 125.0, 750.0]


def test_a_pairing_read_failing_after_the_answer_keeps_its_limit(paired_device, no_wake_jitter, monkeypatch):
    # The pairing is checked before the wake goes, never after the answer: a read that fails then (EIO) isn't a new
    # owner, and the limit stays.
    clock = [1000.0]
    monkeypatch.setattr(service_module, "time", SimpleNamespace(time=time.time, monotonic=lambda: clock[0]))
    def wake_vm(*args):
        monkeypatch.setattr(config, "pairing_is", lambda owner: False)   # every read from now on fails
        return muse_api.WakeAnswer(429, 3600.0)

    monkeypatch.setattr(muse_api, "wake_vm", wake_vm)
    vm = {"vm_id": "vm-1", "vm_name": "muse", "vm_auth_token": "vm-token"}

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        service._start_wake(vm, config.load_json(config.PAIRING_FILE), "https://api.example")
        await asyncio.wait([service._wake_task])
        return service._wake_due("vm-1") - clock[0]

    assert asyncio.run(scenario()) == 3600


def test_a_wake_stopped_while_its_pairing_is_checked_is_never_sent(paired_device, monkeypatch):
    # The service stopping while the worker thread reads the pairing: the stop is the last thing checked.
    woken = []
    monkeypatch.setattr(muse_api, "wake_vm", lambda *args: woken.append(args) or muse_api.WakeAnswer(200))
    vm = {"vm_id": "vm-1", "vm_name": "muse", "vm_auth_token": "vm-token"}

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        real_pairing_is = config.pairing_is

        def pairing_is(owner):
            service._stop.set()
            return real_pairing_is(owner)

        monkeypatch.setattr(config, "pairing_is", pairing_is)
        await service._wake(vm, config.load_json(config.PAIRING_FILE), "https://api.example")

    asyncio.run(scenario())
    assert woken == []


def test_a_wake_cancelled_at_stop_is_never_sent(paired_device, monkeypatch):
    woken = []
    monkeypatch.setattr(muse_api, "wake_vm", lambda *args: woken.append(args) or muse_api.WakeAnswer(200))
    vm = {"vm_id": "vm-1", "vm_name": "muse", "vm_auth_token": "vm-token"}

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        service.stop()
        await service._wake(vm, config.load_json(config.PAIRING_FILE), "https://api.example")

    asyncio.run(scenario())
    assert woken == []


def test_no_wake_storm_behind_an_unreachable_edge(paired_device, monkeypatch):
    # The edge answers every reconnect with a 502 (Outcome.UNREACHABLE) for an hour; the API limits wakes with a
    # 429 now and then and fails with its own 502 in between. Wakes never come more often than every 30 s, and the
    # 429s' backoff keeps growing through the 502s.
    clock = [0.0]
    monkeypatch.setattr(service_module, "time", SimpleNamespace(time=time.time, monotonic=lambda: clock[0]))
    statuses = iter([429, 502] * 10)
    woken = []
    monkeypatch.setattr(muse_api, "wake_vm",
                        lambda *args: woken.append(clock[0]) or muse_api.WakeAnswer(next(statuses)))

    class Lamp(Service):
        async def serve(self, session, vm, stop):
            return Outcome.UNREACHABLE if clock[0] < 3600 else Outcome.STOPPED

        async def _sleep(self, seconds):
            if self._wake_task is not None:
                await asyncio.wait([self._wake_task])
                self._wake_task.result()   # a wake that raised fails the test
            clock[0] += seconds
            await asyncio.sleep(0)

    async def scenario():
        lamp = Lamp(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        await asyncio.wait_for(lamp.run(), 10)

    asyncio.run(scenario())
    assert len(woken) >= 6, woken   # the 429s and 502s were all asked about
    gaps = [b - a for a, b in zip(woken, woken[1:])]
    assert all(gap >= 30 for gap in gaps), gaps
    after_limit = gaps[0::2]   # the waits after each 429: 60, 120, 240, ... s at least
    assert all(gap >= 60 * 2 ** i for i, gap in enumerate(after_limit)), after_limit
    assert len(woken) <= 12, woken


def test_the_reconnect_backoff_does_not_wait_for_the_wake(paired_device, monkeypatch):
    sleeping = threading.Event()
    asked = threading.Event()
    answered = []

    def wake_vm(token, vm_id, api):
        asked.set()
        answered.append(sleeping.wait(2))   # the API answers only once the backoff has started
        return muse_api.WakeAnswer(200)

    monkeypatch.setattr(muse_api, "wake_vm", wake_vm)
    sessions = []

    class Lamp(Service):
        async def serve(self, session, vm, stop):
            sessions.append(vm)
            if len(sessions) == 1:
                return Outcome.UNREACHABLE
            # The service stops only once the wake has gone: a stop before its worker thread starts drops it (as
            # it should), which says nothing about the backoff.
            assert await asyncio.to_thread(asked.wait, 5)
            return Outcome.STOPPED

        async def _sleep(self, seconds):
            sleeping.set()
            await asyncio.sleep(0)

    async def scenario():
        lamp = Lamp(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        await asyncio.wait_for(lamp.run(), 3)

    asyncio.run(scenario())
    assert answered == [True]


def test_no_wake_goes_for_a_pairing_replaced_meanwhile(paired_device, monkeypatch):
    woken = []
    monkeypatch.setattr(muse_api, "wake_vm", lambda *args: woken.append(args) or muse_api.WakeAnswer(200))
    vm = {"vm_id": "vm-1", "vm_name": "muse", "vm_auth_token": "vm-token"}

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        old = config.load_json(config.PAIRING_FILE)
        await service._wake(vm, old, "https://api.example")
        config.save_json(config.PAIRING_FILE, {**fresh_pairing(), "refresh_token": "r2", "pairing_id": "new"})
        await service._wake(vm, old, "https://api.example")

    asyncio.run(scenario())
    assert woken == [("a", "vm-1", "https://api.example")]


def test_a_vm_that_was_reached_is_not_woken(paired_device, monkeypatch):
    woken = []
    monkeypatch.setattr(muse_api, "wake_vm", lambda *args: woken.append(args) or muse_api.WakeAnswer(200))
    pending = iter([Outcome.CLOSED, Outcome.AUTH_REJECTED, Outcome.FORBIDDEN])

    class Lamp(Service):
        async def serve(self, session, vm, stop):
            return next(pending, Outcome.STOPPED)

        async def _sleep(self, seconds):
            await asyncio.sleep(0)

    async def scenario():
        lamp = Lamp(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))
        await asyncio.wait_for(lamp.run(), 3)

    asyncio.run(scenario())
    assert woken == []
