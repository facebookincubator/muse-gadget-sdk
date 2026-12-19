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
import wave

import pytest

from musegadget import cli, config, identity, muse_api
from musegadget.link_client import LinkSession
from test_link_client import FakeVm, Pipe
from test_streaming import chunk, response
from test_voice_call import TONE, cavd, line


@pytest.mark.parametrize("mic_stats", [False, True])
def test_cli_uses_host_pairing_exact_vm_and_noise_upgrade_app_id(tmp_path, monkeypatch, capsys, caplog, mic_stats):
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
            assert media.value.path.startswith("/api/gadget/voice/calls?")
            assert self._register_device is False
            start = json.loads((await vm.next_frame()).value.data)
            assert json.loads((await vm.next_frame()).value.data)["type"] == "hatch.voice.capability.offer"
            assert "device_id" not in start   # the Gadget API takes the device from the connection
            await response(vm, media.stream_id, line({"type": "hatch.voice.session",
                           "call_id": start["call_id"], "session_id": "synthetic-session"}))
            assert json.loads((await vm.next_frame()).value.data)["type"] == "input_audio_buffer.append"
            await chunk(vm, media.stream_id, line(cavd()), end=True)
            end = await vm.next_frame()
            assert end.value.path == "/api/gadget/voice/calls/end?call_id=" + start["call_id"]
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
    args = ["-v", "voice-call", "--vm-id", "target", "--app-id", "1234",
            "--in-wav", str(in_wav), "--out-wav", str(out_wav)]
    if mic_stats:
        args += ["--mic-stats", "--mic-threshold", "2000"]
    assert cli.main(args) == 0
    assert calls[0] == ("wss://noise.example/v1/noise?vm_id=target&app_id=1234", "synthetic-vm-token")
    assert calls[1].done() and calls[1].exception() is None
    assert (config.state_dir() / config.PAIRING_FILE).read_bytes() == original_pairing
    out = capsys.readouterr().out
    if mic_stats:
        assert "0.040 s sent" in out and "0.040 s muted" in out and "100.0%" in out
        assert "1 frame(s) below threshold" in out
    else:
        assert "Mic:" not in out
    text = out + caplog.text
    assert "synthetic-device-token" not in text and "synthetic-vm-token" not in text
    assert logging.getLogger("websockets").level >= logging.WARNING


def test_a_call_sends_nothing_more_once_its_pairing_is_gone(tmp_path, monkeypatch):
    # Unpaired from another process mid-call: no more audio, and no end-call, reaches the old owner's Muse; the
    # command ends. The VM is named by its URL's first label (no vm_id), as a session names it.
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    monkeypatch.setenv(config.CUSTOM_SERVER_HOSTS_ENV, "1")
    ident = identity.load_or_create()
    config.save_pairing({"access_token": "synthetic", "refresh_token": "r", "noise_host": "noise.example",
                         "node_id": ident.setup_node_id})
    after = []
    guards = []

    async def open_fake(self):
        guards.append(self._owner_guard)
        incoming, outgoing = asyncio.Queue(), asyncio.Queue()
        client, server = Pipe(incoming, outgoing), Pipe(outgoing, incoming)
        vm = FakeVm(server)

        async def serve():
            await vm.handshake()
            media = await vm.next_frame()
            start = json.loads((await vm.next_frame()).value.data)
            await vm.next_frame()   # capability offer
            await response(vm, media.stream_id, line({"type": "hatch.voice.session",
                           "call_id": start["call_id"], "session_id": "synthetic-session"}))
            assert json.loads((await vm.next_frame()).value.data)["type"] == "input_audio_buffer.append"
            config.forget_owner()   # `musegadget unpair`
            while True:
                try:
                    frame = await asyncio.wait_for(vm.next_frame(), 1)
                except (asyncio.TimeoutError, Exception):
                    return
                after.append(frame)

        asyncio.create_task(serve())
        return client

    monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda *a: (
        [{"vm_id": None, "vm_url": "wss://target.vm.example/", "vm_auth_token": "synthetic-vm-token"}], 200))
    monkeypatch.setattr(LinkSession, "_open", open_fake)
    in_wav = tmp_path / "in.wav"
    with wave.open(str(in_wav), "wb") as wav:
        wav.setparams((1, 2, 24000, 0, "NONE", "not compressed"))
        wav.writeframes(TONE * 20)
    assert cli.main(["voice-call", "--vm-id", "target", "--in-wav", str(in_wav),
                     "--out-wav", str(tmp_path / "out.wav")]) != 0
    assert guards and guards[0] is not None and not guards[0]()
    # One frame may have been on its way when the unpair landed; nothing after it, and never the end-call.
    assert len(after) <= 1, [getattr(f.value, "path", None) for f in after]
    assert not any(getattr(f.value, "path", "").startswith("/api/gadget/voice/calls/end") for f in after)


def test_a_voice_call_takes_no_thread(tmp_path, monkeypatch, capsys):
    # A Gadget API voice call always joins the main chat; only a video call can name a thread.
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    fetched = []
    monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda *a: fetched.append(a) or ([], 200))
    assert cli.main(["voice-call", "--vm-id", "vm", "--thread-id", "t1", "--live"]) == 2
    assert "--thread-id is only available for video calls" in capsys.readouterr().err
    assert not fetched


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


def test_a_video_call_sends_no_more_audio_once_its_pairing_is_gone(tmp_path, monkeypatch):
    # Unpaired from another process mid-call: a video call's microphone audio goes straight to the media endpoint,
    # not through the session, and it stops too. Nothing more reaches the old owner's call, not even the end-call;
    # the command ends.
    import base64

    from rtc_fake_edge import FakeEdge, join_response, offer_fields
    from test_video_call import opus_or_skip

    from musegadget import video_call

    opus_or_skip()
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    monkeypatch.setenv(config.CUSTOM_SERVER_HOSTS_ENV, "1")
    ident = identity.load_or_create()
    config.save_pairing({"access_token": "synthetic", "refresh_token": "r", "noise_host": "noise.example",
                         "node_id": ident.setup_node_id})
    monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda *a: (
        [{"vm_id": "target", "vm_auth_token": "synthetic-vm-token"}], 200))
    seen = {}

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
                await response(vm, request.stream_id, json.dumps({"ok": True, "result": {
                    "route": "media", "host": "127.0.0.1", "port": edge.port, "vip_type": "META_AI"}}).encode(),
                    end=True)
                request, join = await read_request(vm)
                offer = offer_fields(base64.b64decode(join["payload_b64"]))
                edge.configure(offer, "updated")
                payload = base64.b64encode(join_response(offer, "updated")).decode()
                await response(vm, request.stream_id, json.dumps({"ok": True, "result": {
                    "payload_b64": payload, "call": {}}}).encode(), end=True)
                while edge.received_audio < 5:   # the call's audio is flowing
                    await asyncio.sleep(0.01)
                config.forget_owner()   # `musegadget unpair`
                seen["at_unpair"] = edge.received_audio
                seen["frames"] = frames = []
                while True:
                    try:
                        frames.append(await asyncio.wait_for(vm.next_frame(), 1))
                    except (asyncio.TimeoutError, Exception):
                        break
            finally:
                # Also when the command ends first (its loop cancels this): what reached the call's endpoint by then.
                seen["after"] = edge.received_audio
                edge.close()

        asyncio.create_task(serve())
        return client

    monkeypatch.setattr(LinkSession, "_open", open_fake)
    # Each send asks: the watchdog's own look (test_video_call.py) is not what stops the audio here.
    monkeypatch.setattr(video_call, "WATCH_SECONDS", 5)
    in_wav = tmp_path / "in.wav"
    with wave.open(str(in_wav), "wb") as wav:
        wav.setparams((1, 2, 24000, 0, "NONE", "not compressed"))
        wav.writeframes(TONE * 40)
    assert cli.main(["voice-call", "--vm-id", "target", "--in-wav", str(in_wav), "--idle-timeout", "10",
                     "--out-wav", str(tmp_path / "out.wav"), "--video-out", str(tmp_path / "muse.h264")]) != 0
    assert "at_unpair" in seen, "the call's audio never reached its endpoint"
    # One frame may have been on its way when the unpair landed; nothing after it, and never the end-call.
    assert seen["after"] - seen["at_unpair"] <= 1, seen
    assert not any(getattr(f.value, "path", "") == "/voice/end-call" for f in seen["frames"])


def test_cli_rejects_mic_stats_for_video(capsys):
    assert cli.main(["voice-call", "--vm-id", "target", "--live", "--mic-stats", "--video-out", "-"]) == 2
    output = capsys.readouterr()
    assert "--mic-stats" in output.err and not output.out


def test_cli_reports_a_missing_video_player_before_calling(tmp_path, monkeypatch, capsys):
    from musegadget.rtc import opus

    monkeypatch.setattr(opus, "_opus", lambda: None)

    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    config.save_json(config.PAIRING_FILE, {"access_token": "synthetic", "node_id": "gadget-abcdef"})
    monkeypatch.setattr("shutil.which", lambda name: None)
    monkeypatch.setattr(muse_api, "fetch_vms_with_status", lambda *a: pytest.fail("called Muse"))
    assert cli.main(["voice-call", "--vm-id", "target", "--live", "--video-player"]) == 2
    assert "install mpv or ffplay" in capsys.readouterr().err


def test_cli_reports_missing_libopus_before_calling(tmp_path, monkeypatch, capsys):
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
