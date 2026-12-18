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

import asyncio
import json
import logging
import socket
import struct
import threading
import uuid
import wave
from types import SimpleNamespace

import pytest

from musegadget import cli, config, identity, muse_api
from musegadget.link_client import LinkSession
from test_link_client import FakeVm, Pipe
from test_streaming import chunk, response
from test_voice_call import TONE, cavd, line


def test_cli_audiosocket_mode_rejects_other_io_and_video_options(capsys):
    for options in (["--live"], ["--in-wav", "in.wav", "--out-wav", "out.wav"],
                    ["--video-player"], ["--wake-word"]):
        assert cli.main(["voice-call", "--vm-id", "target", "--audiosocket", *options]) == 2
    errors = capsys.readouterr().err
    assert "Choose --audiosocket" in errors
    assert "voice-only" in errors


def test_cli_audiosocket_port_must_be_valid(capsys):
    import pytest

    with pytest.raises(SystemExit):
        cli.main(["voice-call", "--vm-id", "target", "--audiosocket",
                  "--audiosocket-port", "0"])
    assert "port must be between 1 and 65535" in capsys.readouterr().err


@pytest.mark.parametrize("value", [None, "not-a-uuid"])
def test_cli_audiosocket_uuid_must_be_valid_before_listening(tmp_path, monkeypatch, capsys, value):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    monkeypatch.delenv(cli.AUDIO_SOCKET_UUID_ENV, raising=False)
    secret = tmp_path / "missing.uuid"
    monkeypatch.setenv(cli.AUDIO_SOCKET_SECRET_FILE_ENV, str(secret))
    if value is not None:
        monkeypatch.setenv(cli.AUDIO_SOCKET_UUID_ENV, value)
    assert cli.main(["voice-call", "--vm-id", "target", "--audiosocket"]) == 2
    error = capsys.readouterr().err
    assert "Invalid AudioSocket configuration" in error


def test_audiosocket_uuid_reads_secret_file(tmp_path, monkeypatch):
    secret = tmp_path / "audiosocket.uuid"
    secret.write_text("12345678-1234-5678-1234-567812345678\n")
    secret.chmod(0o640)
    monkeypatch.delenv(cli.AUDIO_SOCKET_UUID_ENV, raising=False)
    monkeypatch.setenv(cli.AUDIO_SOCKET_SECRET_FILE_ENV, str(secret))
    assert cli._audiosocket_uuid() == uuid.UUID("12345678-1234-5678-1234-567812345678")


def test_audiosocket_wrong_uuid_closes_without_vm_lookup(tmp_path, monkeypatch, capsys):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    monkeypatch.setenv(cli.AUDIO_SOCKET_UUID_ENV, "12345678-1234-5678-1234-567812345678")
    ident = identity.load_or_create()
    config.save_json(config.PAIRING_FILE, {"access_token": "synthetic", "node_id": ident.setup_node_id})
    lookups = []
    monkeypatch.setattr(muse_api, "fetch_vms_with_status",
                        lambda *args: lookups.append(args) or ([], 200))

    class Writer:
        def __init__(self):
            self.closed = False

        def write(self, data):
            pass

        async def drain(self):
            pass

        def close(self):
            self.closed = True

        async def wait_closed(self):
            pass

    class Server:
        sockets = [SimpleNamespace(getsockname=lambda: ("127.0.0.1", 9019))]

        def close(self):
            pass

        async def wait_closed(self):
            pass

    async def start_server(callback, host, port):
        server = Server()
        async def serve():
            reader = asyncio.StreamReader()
            wrong = uuid.UUID("87654321-4321-8765-4321-876543218765")

            def packet(kind, payload=b""):
                return struct.pack("!BH", kind, len(payload)) + payload

            reader.feed_data(packet(0x01, wrong.bytes))
            await callback(reader, Writer())
            stop_waiter = getattr(server, "_musegadget_stop_waiter", None)
            if stop_waiter is not None:
                stop_waiter.set_result(None)
        asyncio.create_task(serve())
        return server

    monkeypatch.setattr(asyncio, "start_server", start_server)
    assert cli.main(["voice-call", "--vm-id", "target", "--audiosocket"]) == 0
    assert lookups == []
    assert "UUID mismatch" in capsys.readouterr().err


def test_audiosocket_hangup_before_readiness_allows_immediate_redial(tmp_path, monkeypatch, capsys):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    stream_id = uuid.UUID("12345678-1234-5678-1234-567812345678")
    monkeypatch.setenv(cli.AUDIO_SOCKET_UUID_ENV, str(stream_id))
    ident = identity.load_or_create()
    config.save_json(config.PAIRING_FILE, {"access_token": "synthetic", "node_id": ident.setup_node_id})
    monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda *args: (
        [{"vm_id": "target", "vm_auth_token": "synthetic-vm-token"}], 200))
    invokes = []

    class Session:
        def __init__(self, **options):
            pass

        async def run(self, stop):
            await stop.wait()

        async def wait_transport_ready(self, timeout):
            pass

    class Call:
        cleanup_error = None

        def __init__(self, session, **options):
            pass

        async def run(self, source, output, *, realtime_input):
            invokes.append("invoke")
            await asyncio.sleep(3600)
            return "remote_end"

    class Writer:
        def write(self, data):
            pass

        async def drain(self):
            pass

        def close(self):
            pass

        async def wait_closed(self):
            pass

    class Server:
        sockets = [SimpleNamespace(getsockname=lambda: ("127.0.0.1", 9019))]

        def close(self):
            pass

        async def wait_closed(self):
            pass

    async def start_server(callback, host, port):
        server = Server()
        async def serve():
            def packet(kind, payload=b""):
                return struct.pack("!BH", kind, len(payload)) + payload

            first = asyncio.StreamReader()
            first.feed_data(packet(0x01, stream_id.bytes) + packet(0x00))
            await callback(first, Writer())

            second = asyncio.StreamReader()
            second.feed_data(packet(0x01, stream_id.bytes)
                             + packet(0x13, b"\0" * 1920))
            task = asyncio.create_task(callback(second, Writer()))
            await asyncio.sleep(0.01)
            second.feed_data(packet(0x00))
            await task

            stop_waiter = getattr(server, "_musegadget_stop_waiter", None)
            if stop_waiter is not None:
                stop_waiter.set_result(None)
        asyncio.create_task(serve())
        return server

    monkeypatch.setattr("musegadget.link_client.LinkSession", Session)
    monkeypatch.setattr("musegadget.voice_call.VoiceCall", Call)
    monkeypatch.setattr(asyncio, "start_server", start_server)
    assert cli.main(["voice-call", "--vm-id", "target", "--audiosocket"]) == 0
    assert invokes == ["invoke"]
    output = capsys.readouterr()
    assert "closed before the Muse call started" in output.out + output.err


def test_audiosocket_failed_end_call_after_hangup_is_reported(tmp_path, monkeypatch, capsys):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    stream_id = uuid.UUID("12345678-1234-5678-1234-567812345678")
    monkeypatch.setenv(cli.AUDIO_SOCKET_UUID_ENV, str(stream_id))
    ident = identity.load_or_create()
    config.save_json(config.PAIRING_FILE, {"access_token": "synthetic", "node_id": ident.setup_node_id})
    monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda *args: (
        [{"vm_id": "target", "vm_auth_token": "synthetic-vm-token"}], 200))

    class Session:
        def __init__(self, **options):
            pass

        async def run(self, stop):
            await stop.wait()

        async def wait_transport_ready(self, timeout):
            pass

    class Call:
        def __init__(self, session, **options):
            self.cleanup_error = ConnectionError("synthetic end-call failure")

        async def run(self, source, output, *, realtime_input):
            await asyncio.sleep(3600)
            return "remote_end"

    class Writer:
        def write(self, data):
            pass

        async def drain(self):
            pass

        def close(self):
            pass

        async def wait_closed(self):
            pass

    class Server:
        sockets = [SimpleNamespace(getsockname=lambda: ("127.0.0.1", 9019))]

        def close(self):
            pass

        async def wait_closed(self):
            pass

    async def start_server(callback, host, port):
        server = Server()
        async def serve():
            reader = asyncio.StreamReader()
            reader.feed_data(struct.pack("!BH", 0x01, 16) + stream_id.bytes
                             + struct.pack("!BH", 0x13, 1920) + b"\0" * 1920)
            task = asyncio.create_task(callback(reader, Writer()))
            await asyncio.sleep(0.01)
            reader.feed_data(struct.pack("!BH", 0x00, 0))
            await task
            stop_waiter = getattr(server, "_musegadget_stop_waiter", None)
            if stop_waiter is not None:
                stop_waiter.set_result(None)
        asyncio.create_task(serve())
        return server

    monkeypatch.setattr("musegadget.link_client.LinkSession", Session)
    monkeypatch.setattr("musegadget.voice_call.VoiceCall", Call)
    monkeypatch.setattr(asyncio, "start_server", start_server)
    assert cli.main(["voice-call", "--vm-id", "target", "--audiosocket"]) == 0
    output = capsys.readouterr()
    assert "AudioSocket call failed (ConnectionError)" in output.err


def test_audiosocket_sigterm_cancels_active_handler_and_preserves_session_cleanup(
        tmp_path, monkeypatch):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    stream_id = uuid.UUID("12345678-1234-5678-1234-567812345678")
    monkeypatch.setenv(cli.AUDIO_SOCKET_UUID_ENV, str(stream_id))
    ident = identity.load_or_create()
    config.save_json(config.PAIRING_FILE, {"access_token": "synthetic", "node_id": ident.setup_node_id})
    monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda *args: (
        [{"vm_id": "target", "vm_auth_token": "synthetic-vm-token"}], 200))

    started = threading.Event()
    end_sent = threading.Event()
    session_closed = threading.Event()

    class Session:
        def __init__(self, **options):
            pass

        async def run(self, stop):
            try:
                await stop.wait()
            finally:
                session_closed.set()

        async def wait_transport_ready(self, timeout):
            pass

    class Call:
        def __init__(self, session, **options):
            self.cleanup_error = None

        async def run(self, source, output, *, realtime_input):
            started.set()
            try:
                await asyncio.sleep(3600)
            except asyncio.CancelledError:
                end_sent.set()
                raise

    monkeypatch.setattr("musegadget.link_client.LinkSession", Session)
    monkeypatch.setattr("musegadget.voice_call.VoiceCall", Call)

    reserve = socket.socket()
    reserve.bind(("127.0.0.1", 0))
    port = reserve.getsockname()[1]
    reserve.close()

    captured = {}

    def add_signal_handler(loop, sig, callback, *args):
        captured["loop"] = loop
        captured["callback"] = callback

    def remove_signal_handler(loop, sig):
        return True

    monkeypatch.setattr(asyncio.unix_events._UnixSelectorEventLoop,
                        "add_signal_handler", add_signal_handler)
    monkeypatch.setattr(asyncio.unix_events._UnixSelectorEventLoop,
                        "remove_signal_handler", remove_signal_handler)

    result = {}

    def target():
        result["exit"] = cli.main([
            "voice-call", "--vm-id", "target", "--audiosocket",
            "--audiosocket-port", str(port),
        ])

    thread = threading.Thread(target=target)
    thread.start()
    deadline = __import__("time").monotonic() + 5
    connection = None
    while __import__("time").monotonic() < deadline:
        if "loop" in captured:
            try:
                connection = socket.create_connection(("127.0.0.1", port), timeout=0.2)
                break
            except OSError:
                pass
        __import__("time").sleep(0.01)
    assert connection is not None
    connection.sendall(struct.pack("!BH", 0x01, 16) + stream_id.bytes)
    connection.sendall(struct.pack("!BH", 0x13, 1920) + b"\0" * 1920)
    assert started.wait(2)

    captured["loop"].call_soon_threadsafe(captured["callback"])
    thread.join(5)
    connection.close()

    assert not thread.is_alive()
    assert result["exit"] == 130
    assert end_sent.is_set()
    assert session_closed.is_set()


def test_cli_runs_realtime_voice_call_for_audiosocket_connection(tmp_path, monkeypatch, capsys):
    import pytest

    from musegadget.voice_audio import AudioSocketHangup
    from musegadget.voice_call import FRAME_BYTES

    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    monkeypatch.setenv(cli.AUDIO_SOCKET_UUID_ENV, "12345678-1234-5678-1234-567812345678")
    ident = identity.load_or_create()
    config.save_json(config.PAIRING_FILE, {"access_token": "synthetic", "node_id": ident.setup_node_id})
    monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda *a: (
        [{"vm_id": "target", "vm_auth_token": "synthetic-vm-token"}], 200))
    calls = []

    class Session:
        def __init__(self, **options):
            pass

        async def run(self, stop):
            await stop.wait()

        async def wait_transport_ready(self, timeout):
            pass

    class Call:
        def __init__(self, session, **options):
            calls.append(options)

        async def run(self, source, output, *, realtime_input):
            assert realtime_input
            assert len(await source.__anext__()) == FRAME_BYTES
            with pytest.raises(AudioSocketHangup):
                await source.__anext__()
            return "remote_end"

    class Writer:
        def write(self, data):
            pass

        async def drain(self):
            pass

        def close(self):
            pass

        async def wait_closed(self):
            pass

    class Server:
        sockets = [SimpleNamespace(getsockname=lambda: ("127.0.0.1", 9019))]

        def __init__(self, callback):
            self.callback = callback
            self.closed = False

        async def __aenter__(self):
            return self

        async def __aexit__(self, *unused):
            return False

        def close(self):
            self.closed = True

        async def wait_closed(self):
            pass

    async def start_server(callback, host, port):
        server = Server(callback)
        async def serve():
            reader = asyncio.StreamReader()
            stream_id = uuid.UUID("12345678-1234-5678-1234-567812345678")

            def packet(kind, payload=b""):
                return struct.pack("!BH", kind, len(payload)) + payload

            pcm = struct.pack("<960h", *([1000] * 960))
            reader.feed_data(packet(0x01, stream_id.bytes) + packet(0x13, b"\0\0"))
            task = asyncio.create_task(callback(reader, Writer()))
            await asyncio.sleep(0.01)
            reader.feed_data(packet(0x13, pcm))
            await asyncio.sleep(0.01)
            reader.feed_eof()
            await task
            stop_waiter = getattr(server, "_musegadget_stop_waiter", None)
            if stop_waiter is not None:
                stop_waiter.set_result(None)
        asyncio.create_task(serve())
        return server

    monkeypatch.setattr("musegadget.link_client.LinkSession", Session)
    monkeypatch.setattr("musegadget.voice_call.VoiceCall", Call)
    monkeypatch.setattr(asyncio, "start_server", start_server)
    assert cli.main(["voice-call", "--vm-id", "target", "--audiosocket"]) == 0
    assert calls == [{"device_id": ident.setup_node_id, "thread_id": None, "half_duplex": True,
                      "mic_threshold": 0, "idle_timeout": 45, "overall_timeout": 300}]
    output = capsys.readouterr().out
    assert "Listening for Asterisk AudioSocket" in output
    assert "Voice call ended: asterisk_hangup." in output


def test_cli_uses_host_pairing_exact_vm_and_noise_upgrade_app_id(tmp_path, monkeypatch, capsys, caplog):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    # A development pairing's own hosts (test_server_hosts.py has the default).
    monkeypatch.setenv(config.CUSTOM_SERVER_HOSTS_ENV, "1")
    ident = identity.load_or_create()
    pairing = {"access_token": "synthetic-device-token", "noise_host": "noise.example",
               "api_url_v2": "https://api.example", "node_id": ident.setup_node_id}
    config.save_json(config.PAIRING_FILE, pairing)
    original_pairing = (config.state_dir() / config.PAIRING_FILE).read_bytes()
    calls = []

    def fetch(token, root):
        assert token == pairing["access_token"] and root == pairing["api_url_v2"]
        return [{"vm_id": "other", "vm_auth_token": "wrong", "is_default": True},
                {"vm_id": "target", "vm_auth_token": "synthetic-vm-token", "is_default": False}], 200

    async def open_fake(self):
        calls.append((self._url, self._token))
        incoming, outgoing = asyncio.Queue(), asyncio.Queue()
        client, server = Pipe(incoming, outgoing), Pipe(outgoing, incoming)
        vm = FakeVm(server)

        async def serve():
            await vm.handshake()
            media = await vm.next_frame()
            assert media.value.path.startswith("/voice/realtime?")
            assert self._register_device is False
            start = json.loads((await vm.next_frame()).value.data)
            assert json.loads((await vm.next_frame()).value.data)["type"] == "hatch.voice.capability.offer"
            assert start["device_id"] == ident.for_pairing(pairing).node_id
            await response(vm, media.stream_id, line({"type": "hatch.voice.session",
                           "call_id": start["call_id"], "session_id": "synthetic-session"}))
            assert json.loads((await vm.next_frame()).value.data)["type"] == "input_audio_buffer.append"
            await chunk(vm, media.stream_id, line(cavd()), end=True)
            end = await vm.next_frame()
            assert end.value.path == "/voice/end-call"
            await response(vm, end.stream_id, b'{"ok":true,"result":{"ok":true}}', end=True)
            assert (await vm.next_frame()).value.end_body

        task = asyncio.create_task(serve())
        calls.append(task)
        return client

    monkeypatch.setattr(muse_api, "fetch_vms_with_status", fetch)
    monkeypatch.setattr(LinkSession, "_open", open_fake)
    in_wav, out_wav = tmp_path / "in.wav", tmp_path / "out.wav"
    with wave.open(str(in_wav), "wb") as wav:
        wav.setparams((1, 2, 24000, 0, "NONE", "not compressed"))
        wav.writeframes(TONE)
    assert cli.main(["-v", "voice-call", "--vm-id", "target", "--app-id", "1234",
                     "--in-wav", str(in_wav), "--out-wav", str(out_wav)]) == 0
    assert calls[0] == ("wss://noise.example/v1/noise?vm_id=target&app_id=1234", "synthetic-vm-token")
    assert calls[1].done() and calls[1].exception() is None
    assert (config.state_dir() / config.PAIRING_FILE).read_bytes() == original_pairing
    text = capsys.readouterr().out + caplog.text
    assert "synthetic-device-token" not in text and "synthetic-vm-token" not in text
    assert logging.getLogger("websockets").level >= logging.WARNING


def test_cli_refuses_a_pairing_without_a_node_id(tmp_path, monkeypatch, capsys):
    # Made before ids were stored: its tokens are another id's.
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    config.save_json(config.PAIRING_FILE, {"access_token": "synthetic"})
    fetched = []
    monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda *a: fetched.append(a) or ([], 200))
    in_wav = tmp_path / "in.wav"
    with wave.open(str(in_wav), "wb") as wav:
        wav.setparams((1, 2, 24000, 0, "NONE", "not compressed"))
    assert cli.main(["voice-call", "--vm-id", "vm", "--in-wav", str(in_wav),
                     "--out-wav", str(tmp_path / "out.wav")]) == 1
    assert "no node id" in capsys.readouterr().err
    assert not fetched


def test_cli_does_not_fall_back_to_default_vm(tmp_path, monkeypatch):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    config.save_json(config.PAIRING_FILE, {"access_token": "synthetic", "node_id": "gadget-abcdef"})
    monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda *a: (
        [{"vm_id": "default", "is_default": True}], 200))
    opened = []
    monkeypatch.setattr(LinkSession, "_open", lambda *a: opened.append(True))
    in_wav = tmp_path / "in.wav"
    with wave.open(str(in_wav), "wb") as wav:
        wav.setparams((1, 2, 24000, 0, "NONE", "not compressed"))
    assert cli.main(["voice-call", "--vm-id", "missing", "--in-wav", str(in_wav),
                     "--out-wav", str(tmp_path / "out.wav")]) == 1
    assert not opened


async def read_request(vm):
    request = await vm.next_frame()
    body = bytearray(request.value.body)
    done = request.value.end_body
    while not done:
        frame = await vm.next_frame()
        body += frame.value.data
        done = frame.value.end_body
    return request, json.loads(body) if body else None


def test_cli_video_call_signals_over_noise_and_writes_h264(tmp_path, monkeypatch, capsys):
    import base64

    from rtc_fake_edge import IDR, PPS, SPS, FakeEdge, join_response, offer_fields
    from test_video_call import opus_or_skip

    from musegadget.rtc.rtp import START_CODE

    opus_or_skip()
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    config.save_json(config.PAIRING_FILE, {"access_token": "synthetic", "noise_host": "noise.example", "node_id": "gadget-abcdef"})
    monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda *a: (
        [{"vm_id": "target", "vm_auth_token": "synthetic-vm-token"}], 200))
    served = []

    async def open_fake(self):
        incoming, outgoing = asyncio.Queue(), asyncio.Queue()
        client, server = Pipe(incoming, outgoing), Pipe(outgoing, incoming)
        vm = FakeVm(server)

        async def serve():
            edge = FakeEdge()
            await edge.start()
            try:
                await vm.handshake()
                request, _ = await read_request(vm)
                assert (request.value.verb, request.value.path) == ("GET", "/voice/calls/media-endpoint")
                await response(vm, request.stream_id, json.dumps({"ok": True, "result": {
                    "route": "media", "host": "127.0.0.1", "port": edge.port, "vip_type": "META_AI",
                    "enable_media_to_cosmos": True}}).encode(), end=True)
                request, join = await read_request(vm)
                assert request.value.path == "/voice/calls/join" and join["call_media_type"] == "video"
                offer = offer_fields(base64.b64decode(join["payload_b64"]))
                edge.configure(offer, "updated")
                payload = base64.b64encode(join_response(offer, "updated")).decode()
                await response(vm, request.stream_id, json.dumps({"ok": True, "result": {
                    "payload_b64": payload, "call": {}}}).encode(), end=True)
                request, end = await read_request(vm)
                assert request.value.path == "/voice/end-call" and end["call_id"] == join["call_id"]
                await response(vm, request.stream_id, b'{"ok":true,"result":{"ok":true}}', end=True)
            finally:
                edge.close()

        served.append(asyncio.create_task(serve()))
        return client

    monkeypatch.setattr(LinkSession, "_open", open_fake)
    in_wav, video = tmp_path / "in.wav", tmp_path / "muse.h264"
    with wave.open(str(in_wav), "wb") as wav:
        wav.setparams((1, 2, 24000, 0, "NONE", "not compressed"))
        wav.writeframes(TONE)
    assert cli.main(["voice-call", "--vm-id", "target", "--in-wav", str(in_wav), "--idle-timeout", "0.5",
                     "--out-wav", str(tmp_path / "out.wav"), "--video-out", str(video)]) == 0
    assert served[0].done() and served[0].exception() is None
    assert video.read_bytes() == START_CODE + SPS + START_CODE + PPS + START_CODE + IDR
    out = capsys.readouterr().out
    assert "Video: 1 frame(s) (448x768)" in out and "Video call ended: idle_timeout." in out


def test_cli_reports_a_missing_video_player_before_calling(tmp_path, monkeypatch, capsys):
    import pytest

    from musegadget.rtc import opus

    monkeypatch.setattr(opus, "_opus", lambda: None)

    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    config.save_json(config.PAIRING_FILE, {"access_token": "synthetic", "node_id": "gadget-abcdef"})
    monkeypatch.setattr("shutil.which", lambda name: None)
    monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda *a: pytest.fail("called Muse"))
    assert cli.main(["voice-call", "--vm-id", "target", "--live", "--video-player"]) == 2
    assert "install mpv or ffplay" in capsys.readouterr().err


def test_cli_reports_missing_libopus_before_calling(tmp_path, monkeypatch, capsys):
    import pytest

    from musegadget.rtc import opus

    def missing():
        raise opus.OpusUnavailable("libopus not found; install it (e.g. apt install libopus0)")

    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    config.save_json(config.PAIRING_FILE, {"access_token": "synthetic", "node_id": "gadget-abcdef"})
    monkeypatch.setattr(opus, "_opus", missing)
    monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda *a: pytest.fail("called Muse"))
    assert cli.main(["voice-call", "--vm-id", "target", "--live", "--video-player"]) == 2
    assert "apt install libopus0" in capsys.readouterr().err


def test_cli_refuses_video_outputs_that_would_destroy_audio_or_cannot_run(tmp_path, monkeypatch, capsys):
    import os

    import pytest

    from musegadget.rtc import opus

    monkeypatch.setattr(opus, "_opus", lambda: None)

    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    config.save_json(config.PAIRING_FILE, {"access_token": "synthetic", "node_id": "gadget-abcdef"})
    monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda *a: pytest.fail("called Muse"))
    in_wav = tmp_path / "in.wav"
    with wave.open(str(in_wav), "wb") as wav:
        wav.setparams((1, 2, 24000, 0, "NONE", "not compressed"))
        wav.writeframes(TONE)
    before = in_wav.read_bytes()
    alias = tmp_path / "alias.wav"
    os.link(in_wav, alias)
    base = ["voice-call", "--vm-id", "target", "--in-wav", str(in_wav), "--out-wav", str(tmp_path / "out.wav")]
    assert cli.main(base + ["--video-out", str(in_wav)]) == 2
    assert cli.main(base + ["--video-out", str(alias)]) == 2
    assert in_wav.read_bytes() == before
    assert cli.main(base + ["--video-player", "   "]) == 2
    assert cli.main(base + ["--video-player", "'unbalanced"]) == 2
    monkeypatch.setattr("sys.stdout.isatty", lambda: True, raising=False)
    assert cli.main(base + ["--video-out", "-"]) == 2
    assert capsys.readouterr().err.count("Video output failed") == 5
