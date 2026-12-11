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

"""The macOS setup transport, against a stand-in for its helper app that plays the phone.

The stand-in speaks the helper's line protocol over the real Unix socket, so
everything but CoreBluetooth runs: the transport, SetupController and the
pairing crypto. The last test builds the real helper app.
"""

from __future__ import annotations

import base64
import json
import logging
import os
import plistlib
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import types
from pathlib import Path

import pytest

from musegadget import ble_macos
from musegadget.ble_framing import ChunkAssembler, encode_chunks
from musegadget.ble_setup import ProvisionFailed, SetupController
from musegadget.pairing import PairingState

from test_ble_setup import APP, IDENTITY, PROVISION, FakeNetwork, client_finished_record, hello, make_device
from test_pairing import Mobile


class Phone:
    """The helper app as the transport sees it, driven by the test as if a phone were on the other side."""

    def __init__(self, args: list[str]) -> None:
        self.args = args
        self.returncode = None
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.connect(args[-2])
        self.sock.settimeout(5)
        self.lines = self.sock.makefile("rb")
        self.assembler = ChunkAssembler()
        self.packets: list[bytes] = []

    # What open(1) returns, for the transport.
    def poll(self):
        return self.returncode

    def wait(self, timeout=None):
        return self.returncode

    def say(self, line: str) -> None:
        self.sock.sendall(line.encode() + b"\n")

    def write(self, obj: dict, mtu: int = 185) -> None:
        for packet in encode_chunks(json.dumps(obj).encode(), mtu):
            self.say("write " + base64.b64encode(packet).decode())

    def _line(self) -> bytes:
        line = self.lines.readline()
        return self.lines.readline() if line == b"go\n" else line   # root's word to start

    def receive(self):
        """The next message the device notified: a dict, or a plaintext status."""
        while True:
            line = self._line()
            assert line.startswith(b"notify "), line
            packet = base64.b64decode(line.split()[1])
            self.packets.append(packet)
            message = self.assembler.feed(packet)
            if message is not None:
                return json.loads(message) if packet[0] == 0xFE else message.decode()

    def closed(self) -> bool:
        return self._line() == b""


class Device:
    """The transport and SetupController as pair() wires them, the helper app replaced by a Phone."""

    def __init__(self, monkeypatch, provision=None) -> None:
        self.phones: list[Phone] = []
        monkeypatch.setattr(ble_macos, "helper_app", lambda: Path("/Applications/Muse Gadget.app"))
        monkeypatch.setattr(ble_macos.subprocess, "Popen", lambda args, **_: self._start(args))
        self.saved: list = []
        self.completed = threading.Event()
        self.pairing = make_device()

        def save(credentials, commit):
            if not commit(lambda: self.saved.append(credentials) or True):
                raise ProvisionFailed("error_storage")

        self.server = ble_macos.BleServer(
            "MuseGadgetABCDEF",
            on_write=lambda packet: self.controller.on_write(packet),
            on_disconnect=lambda: self.controller.on_disconnect(),
        )
        self.controller = SetupController(
            pairing=self.pairing, identity=IDENTITY, version=APP["firmware_version"],
            transport=self.server, network=FakeNetwork(), provision=provision or save,
            on_complete=self.completed.set,
        )
        self.controller.start()
        self.thread = threading.Thread(target=self.server.run, daemon=True)
        self.thread.start()
        deadline = time.monotonic() + 5
        while not self.phones:
            assert time.monotonic() < deadline, "the helper app was never opened"
            time.sleep(0.01)
        self.phone = self.phones[0]

    def _start(self, args: list[str]) -> Phone:
        self.phones.append(Phone(args))
        return self.phones[-1]

    def stop(self) -> None:
        self.server.stop()
        self.controller.stop()
        self.thread.join(5)


@pytest.fixture
def device(monkeypatch):
    devices = []
    yield lambda **kw: devices.append(Device(monkeypatch, **kw)) or devices[-1]
    for d in devices:
        d.stop()


def test_the_muse_app_sets_up_the_mac_through_the_helper(device):
    d = device()
    assert d.phone.args[:6] == ["open", "-W", "-n", "-g", "-a", "/Applications/Muse Gadget.app"]
    assert d.phone.args[-1] == "MuseGadgetABCDEF"
    d.phone.say("state poweredOn")
    d.phone.say("advertising")
    d.phone.say("subscribed 185")

    d.phone.write({"action": "get_device_info"})
    assert d.phone.receive()["pairing_policy"] == "confirm_app"
    d.phone.write(hello())
    assert d.phone.receive()["type"] == "pairing_ready"
    d.phone.write(client_finished_record())
    mobile = Mobile(APP)
    assert mobile.open(d.phone.receive())["status"] == "pairing_confirmed"
    mobile.tx_counter = 1
    d.phone.write(mobile.seal(PROVISION))
    statuses = [mobile.open(d.phone.receive())["status"] for _ in range(3)]

    assert statuses == ["wifi_connecting", "wifi_connected", "auth_ok"]
    assert d.completed.wait(2)
    assert d.saved[0].access_token == "device-access"


def test_notifications_fit_the_mtu_the_phone_subscribed_with(device):
    d = device()
    d.phone.say("subscribed 23")
    d.phone.write({"action": "get_device_info"}, mtu=23)

    assert d.phone.receive()["type"] == "device_info"
    assert len(d.phone.packets) > 1
    assert max(len(p) for p in d.phone.packets) <= 20


def test_a_phone_that_unsubscribes_leaves_no_session_behind(device):
    d = device()
    d.phone.say("subscribed 185")
    d.phone.write(hello())
    d.phone.receive()
    assert d.pairing.state is not PairingState.IDLE

    d.phone.say("unsubscribed")
    deadline = time.monotonic() + 2
    while d.pairing.state is not PairingState.IDLE:
        assert time.monotonic() < deadline
        time.sleep(0.01)


def test_after_a_failed_setup_the_session_resets_though_macos_cant_hang_up(device):
    def reject(credentials, commit):
        raise ProvisionFailed("auth_failed")

    d = device(provision=reject)
    d.phone.say("subscribed 185")
    d.phone.write(hello())
    d.phone.receive()
    d.phone.write(client_finished_record())
    mobile = Mobile(APP)
    mobile.open(d.phone.receive())
    mobile.tx_counter = 1
    d.phone.write(mobile.seal(PROVISION))
    assert [mobile.open(d.phone.receive())["status"] for _ in range(3)][-1] == "auth_failed"

    deadline = time.monotonic() + 2
    while d.pairing.state is not PairingState.IDLE:
        assert time.monotonic() < deadline
        time.sleep(0.01)


def test_a_late_reset_leaves_the_next_phones_session_alone(device):
    def reject(credentials, commit):
        raise ProvisionFailed("auth_failed")

    d = device(provision=reject)
    d.phone.say("subscribed 185")
    d.phone.write(hello())
    d.phone.receive()
    d.phone.write(client_finished_record())
    mobile = Mobile(APP)
    mobile.open(d.phone.receive())
    mobile.tx_counter = 1
    d.phone.write(mobile.seal(PROVISION))
    assert [mobile.open(d.phone.receive())["status"] for _ in range(3)][-1] == "auth_failed"
    d.phone.say("unsubscribed")
    d.phone.say("subscribed 185")
    d.phone.write(hello())
    assert d.phone.receive()["type"] == "pairing_ready"

    time.sleep(1)   # past the reset the failed setup asked for
    assert d.pairing.state is not PairingState.IDLE


def test_a_failure_after_the_phone_left_leaves_the_next_phone_alone(device):
    release = threading.Event()

    def reject_later(credentials, commit):
        release.wait(5)
        raise ProvisionFailed("error_storage")   # its session is gone, so nothing can be saved

    d = device(provision=reject_later)
    d.phone.say("subscribed 185")
    d.phone.write(hello())
    d.phone.receive()
    d.phone.write(client_finished_record())
    mobile = Mobile(APP)
    mobile.open(d.phone.receive())
    mobile.tx_counter = 1
    d.phone.write(mobile.seal(PROVISION))
    assert [mobile.open(d.phone.receive())["status"] for _ in range(2)] == ["wifi_connecting", "wifi_connected"]
    d.phone.say("unsubscribed")
    d.phone.say("subscribed 185")
    d.phone.write(hello())
    assert d.phone.receive()["type"] == "pairing_ready"

    release.set()
    time.sleep(1)   # past any reset the failure could ask for
    assert d.pairing.state is not PairingState.IDLE


def test_setup_in_flight_ends_when_the_helper_app_goes_away(device):
    d = device()
    d.phone.say("subscribed 185")
    d.phone.write(hello())
    d.phone.receive()
    d.phone.sock.shutdown(socket.SHUT_RDWR)   # the helper app quits
    d.thread.join(5)

    assert not d.thread.is_alive()
    assert d.pairing.state is PairingState.IDLE


def as_root_at_the_screen(monkeypatch, console=501):
    real_stat = os.stat
    monkeypatch.setattr(ble_macos.os, "geteuid", lambda: 0)
    monkeypatch.setattr(ble_macos.os, "stat", lambda path, *a, **k: (
        types.SimpleNamespace(st_uid=console) if path == "/dev/console" else real_stat(path, *a, **k)))
    monkeypatch.setattr(ble_macos.os, "chown", lambda *a, **k: None)
    monkeypatch.setattr(ble_macos.os, "chmod", lambda *a, **k: None)
    monkeypatch.delenv("SUDO_UID", raising=False)


def test_as_root_only_the_helper_itself_gets_in(device, monkeypatch):
    as_root_at_the_screen(monkeypatch)
    rogue = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    verdicts = iter([None])   # the first to connect isn't the helper's process; the helper is, and writes
    monkeypatch.setattr(ble_macos, "_helper_token", lambda link, app: next(verdicts, b"helper"))
    monkeypatch.setattr(ble_macos, "_peer", lambda link: b"helper")
    start = Device._start

    def rogue_first(self, args):
        rogue.connect(args[-2])
        return start(self, args)

    monkeypatch.setattr(Device, "_start", rogue_first)
    d = device()
    rogue.settimeout(5)

    assert rogue.recv(1) == b""   # refused and closed
    d.phone.say("subscribed 185")
    d.phone.write(hello())
    assert d.phone.receive()["type"] == "pairing_ready"


def test_as_root_setup_gives_up_on_programs_that_keep_connecting(device, monkeypatch, caplog):
    as_root_at_the_screen(monkeypatch)
    monkeypatch.setattr(ble_macos, "_helper_token", lambda link, app: None)   # none of them is the helper
    rogues = [socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) for _ in range(ble_macos.MAX_REFUSED - 1)]
    start = Device._start

    def rogues_first(self, args):
        for rogue in rogues:
            rogue.connect(args[-2])
        return start(self, args)

    monkeypatch.setattr(Device, "_start", rogues_first)
    with caplog.at_level(logging.ERROR, logger=ble_macos.__name__):
        d = device()
        d.thread.join(5)

    assert not d.thread.is_alive()
    assert "keep connecting" in caplog.text


@pytest.mark.skipif(sys.platform != "darwin", reason="macOS audit tokens")
def test_the_helper_is_told_from_other_programs_by_its_binary(tmp_path):
    # nc stands in for the helper's binary; this test's Python is any other program.
    app = tmp_path / "Muse Gadget.app"
    (app / "Contents" / "MacOS").mkdir(parents=True)
    (app / "Contents" / "MacOS" / ble_macos.EXECUTABLE).symlink_to("/usr/bin/nc")
    with tempfile.TemporaryDirectory(dir="/tmp") as tmp, socket.socket(socket.AF_UNIX) as listener:
        listener.bind(os.path.join(tmp, "ble"))
        listener.listen(2)
        listener.settimeout(5)
        helper = subprocess.Popen(["/usr/bin/nc", "-U", os.path.join(tmp, "ble")], stdin=subprocess.PIPE)
        other = subprocess.Popen([sys.executable, "-c", "import socket, sys, time; s = socket.socket(socket.AF_UNIX); "
                                  "s.connect(sys.argv[1]); time.sleep(5)", os.path.join(tmp, "ble")])
        try:
            verdicts = set()
            for _ in range(2):
                link = listener.accept()[0]
                verdicts.add(ble_macos._helper_token(link, app) is not None)
                link.close()
        finally:
            helper.kill()
            other.kill()
    assert verdicts == {True, False}


def test_as_root_a_write_from_another_program_ends_setup(device, monkeypatch, caplog):
    as_root_at_the_screen(monkeypatch)
    writers = iter([b"helper"])   # the helper writes; then something else does
    monkeypatch.setattr(ble_macos, "_helper_token", lambda link, app: b"helper")
    monkeypatch.setattr(ble_macos, "_peer", lambda link: next(writers, b"another"))
    d = device()
    with caplog.at_level(logging.ERROR, logger=ble_macos.__name__):
        d.phone.say("state poweredOn")
        time.sleep(0.2)
        d.phone.say("subscribed 185")
        d.thread.join(5)

    assert not d.thread.is_alive() and d.phone.closed()
    assert "other than the Bluetooth helper wrote" in caplog.text


@pytest.mark.skipif(sys.platform != "darwin", reason="macOS audit tokens")
def test_a_program_that_becomes_the_helper_is_caught_by_its_childs_write(tmp_path):
    # /bin/sleep stands in for the helper's binary: the program connects, keeps the socket in a
    # child and execs it, so the connection passes; the child's write is from another program.
    app = tmp_path / "Muse Gadget.app"
    (app / "Contents" / "MacOS").mkdir(parents=True)
    (app / "Contents" / "MacOS" / ble_macos.EXECUTABLE).symlink_to("/bin/sleep")
    with tempfile.TemporaryDirectory(dir="/tmp") as tmp, socket.socket(socket.AF_UNIX) as listener:
        path = os.path.join(tmp, "ble")
        listener.bind(path)
        listener.listen(1)
        listener.settimeout(5)
        code = ("import os, socket, sys, time\n"
                "s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); os.set_inheritable(s.fileno(), True)\n"
                "if os.fork() == 0:\n"
                "    time.sleep(1); s.sendall(b'state poweredOn\\n'); time.sleep(2); os._exit(0)\n"
                "os.execv('/bin/sleep', ['sleep', '3'])\n")
        program = subprocess.Popen([sys.executable, "-c", code, path])
        try:
            time.sleep(0.5)   # it has exec'd by now
            link = listener.accept()[0]
            link.settimeout(5)
            token = ble_macos._helper_token(link, app)
            link.recv(100)
            writer = ble_macos._peer(link)
            link.close()
        finally:
            program.kill()
    assert token and writer != token


@pytest.mark.skipif(sys.platform != "darwin", reason="macOS audit tokens")
def test_a_program_that_writes_then_becomes_the_helper_is_refused(tmp_path):
    app = tmp_path / "Muse Gadget.app"
    (app / "Contents" / "MacOS").mkdir(parents=True)
    (app / "Contents" / "MacOS" / ble_macos.EXECUTABLE).symlink_to("/bin/sleep")
    with tempfile.TemporaryDirectory(dir="/tmp") as tmp, socket.socket(socket.AF_UNIX) as listener:
        path = os.path.join(tmp, "ble")
        listener.bind(path)
        listener.listen(1)
        listener.settimeout(5)
        code = ("import os, socket, sys\n"
                "s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.set_inheritable(True)\n"
                "s.sendall(b'subscribed 185\\n')\n"
                "os.execv('/bin/sleep', ['sleep', '3'])\n")
        program = subprocess.Popen([sys.executable, "-c", code, path])
        try:
            time.sleep(0.5)   # it has written and exec'd by now: the helper's binary connected, so to speak
            link = listener.accept()[0]
            token = ble_macos._helper_token(link, app)
            link.close()
        finally:
            program.kill()
    assert token is None


def test_pairing_over_sudo_refuses_an_account_not_at_the_screen(monkeypatch, caplog):
    as_root_at_the_screen(monkeypatch)
    monkeypatch.setenv("SUDO_UID", "502")
    monkeypatch.setattr(ble_macos, "helper_app", lambda: Path("/Library/musegadget/Muse Gadget.app"))
    opened = []
    monkeypatch.setattr(ble_macos.subprocess, "Popen", lambda *a, **k: opened.append(a))
    server = ble_macos.BleServer("MuseGadgetABCDEF", on_write=lambda packet: None, on_disconnect=lambda: None)
    with caplog.at_level(logging.ERROR, logger=ble_macos.__name__):
        server.run()

    assert "logged in at this Mac's screen" in caplog.text and not opened


def test_root_opens_the_helper_as_the_account_at_the_screen(device, monkeypatch):
    real_stat, owners = os.stat, {}
    monkeypatch.delenv("SUDO_UID", raising=False)
    monkeypatch.setattr(ble_macos, "_helper_token", lambda link, app: b"helper")
    monkeypatch.setattr(ble_macos, "_peer", lambda link: b"helper")
    monkeypatch.setattr(ble_macos.os, "geteuid", lambda: 0)
    monkeypatch.setattr(ble_macos.os, "stat", lambda path, *a, **k: (
        types.SimpleNamespace(st_uid=501) if path == "/dev/console" else real_stat(path, *a, **k)))
    monkeypatch.setattr(ble_macos.os, "chown", lambda path, uid, gid, **kw: owners.__setitem__(path, uid))
    real_chmod, modes = os.chmod, {}
    monkeypatch.setattr(ble_macos.os, "chmod", lambda path, mode: (modes.__setitem__(path, mode),
                                                                   real_chmod(path, mode)))
    d = device()

    assert d.phone.args[:7] == ["launchctl", "asuser", "501", "sudo", "-u", "#501", "open"]
    socket_path = d.phone.args[-2]
    assert owners == {socket_path: 501}   # the directory stays root's: nothing in it can be swapped
    assert modes == {socket_path: 0o600, os.path.dirname(socket_path): 0o711}


def test_with_nobody_at_the_screen_pairing_says_to_log_in(monkeypatch, caplog):
    monkeypatch.setattr(ble_macos, "helper_app", lambda: Path("/Library/musegadget/Muse Gadget.app"))
    monkeypatch.setattr(ble_macos.os, "geteuid", lambda: 0)
    monkeypatch.setattr(ble_macos.os, "stat", lambda path, *a, **k: types.SimpleNamespace(st_uid=0))
    opened = []
    monkeypatch.setattr(ble_macos.subprocess, "Popen", lambda *a, **k: opened.append(a))
    server = ble_macos.BleServer("MuseGadgetABCDEF", on_write=lambda packet: None, on_disconnect=lambda: None)
    with caplog.at_level(logging.ERROR, logger=ble_macos.__name__):
        server.run()

    assert "log in to this Mac's desktop" in caplog.text and not opened


def test_a_garbled_line_from_the_helper_ends_setup_with_an_error(device, caplog):
    d = device()
    with caplog.at_level(logging.ERROR, logger=ble_macos.__name__):
        d.phone.say("subscribed many")
        d.thread.join(5)

    assert not d.thread.is_alive()
    assert "bad subscribed line" in caplog.text and d.phone.closed()


def test_refused_bluetooth_ends_setup_and_says_where_to_allow_it(device, caplog):
    d = device()
    with caplog.at_level(logging.ERROR, logger=ble_macos.__name__):
        d.phone.say("state unauthorized")
        d.thread.join(5)

    assert not d.thread.is_alive()
    assert "Privacy & Security > Bluetooth" in caplog.text
    assert d.phone.closed()


def test_stopping_setup_closes_the_helper_app(device):
    d = device()
    d.phone.say("advertising")
    d.server.stop()
    d.thread.join(5)

    assert not d.thread.is_alive()
    assert d.phone.closed()


@pytest.mark.skipif(sys.platform != "darwin" or not shutil.which("xcrun"),
                    reason="builds with the Xcode Command Line Tools")
def test_the_helper_app_asks_for_bluetooth_and_is_kept_until_its_source_changes(tmp_path, monkeypatch):
    monkeypatch.setattr(ble_macos, "APP_DIR", tmp_path)
    app = ble_macos.helper_app()
    with open(app / "Contents" / "Info.plist", "rb") as f:
        info = plistlib.load(f)
    binary = app / "Contents" / "MacOS" / info["CFBundleExecutable"]
    built = binary.stat().st_mtime_ns

    assert info["NSBluetoothAlwaysUsageDescription"]
    subprocess.run(["codesign", "--verify", "--strict", str(app)], check=True)
    signature = subprocess.run(["codesign", "-dv", str(app)], capture_output=True, text=True).stderr
    assert "runtime" in signature   # the hardened runtime: no other code in the app macOS lets use Bluetooth
    assert ble_macos.helper_app() == app and binary.stat().st_mtime_ns == built

    changed = tmp_path / "ble_helper.swift"
    changed.write_text(ble_macos.SOURCE.read_text() + "\n")
    monkeypatch.setattr(ble_macos, "SOURCE", changed)
    ble_macos.helper_app()
    assert binary.stat().st_mtime_ns != built


@pytest.mark.skipif(sys.platform != "darwin" or not shutil.which("xcrun"),
                    reason="builds with the Xcode Command Line Tools")
def test_the_account_at_the_screen_can_open_the_helper_whatever_umask_root_has(tmp_path, monkeypatch):
    monkeypatch.setattr(ble_macos, "APP_DIR", tmp_path)
    umask = os.umask(0o077)
    try:
        app = ble_macos.helper_app()
    finally:
        os.umask(umask)

    binary = app / "Contents" / "MacOS" / ble_macos.EXECUTABLE
    for path in (app, app / "Contents", binary.parent, binary):
        assert path.stat().st_mode & 0o005 == 0o005, path   # others may read and enter or run it
    assert (app / "Contents" / "Info.plist").stat().st_mode & 0o004
