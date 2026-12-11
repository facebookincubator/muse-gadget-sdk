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

"""CoreBluetooth peripheral for Muse Gadget setup on macOS.

The macOS counterpart of ``ble_server.py``, with the same interface. macOS
gives Bluetooth to an app, so the radio side is a small one,
``data/ble_helper.swift``: built on first use with the Xcode Command Line
Tools and opened through LaunchServices as the account at the screen, which
makes it the app macOS asks about ("Muse Gadget" would like to use
Bluetooth) however pairing was started. It talks to this process, which
runs as root as on Linux, over a Unix socket in a directory of its own.

What CoreBluetooth does differently: the advertisement has only the name and
the setup service (no manufacturer data, which the apps read as an unpaired
device), the GAP name stays the Mac's own, and a peripheral can't drop a
phone, so ``disconnect`` resets the setup session instead.
"""

from __future__ import annotations

import base64
import ctypes
import hashlib
import logging
import os
import plistlib
import select
import shutil
import socket
import subprocess
import tempfile
import threading
import time
from pathlib import Path
from typing import Callable

from musegadget.ble_framing import CHUNK_STAGGER_S, DEFAULT_ATT_MTU

log = logging.getLogger(__name__)

SOURCE = Path(__file__).parent / "data" / "ble_helper.swift"
APP_DIR = Path("/Library/musegadget")   # install.sh's PREFIX on a Mac, which only root can change
APP_NAME = "Muse Gadget"
BUNDLE_ID = "musegadget.ble"
EXECUTABLE = "musegadget-ble"
# For LaunchServices to start the helper; the Bluetooth prompt comes after it connects.
START_TIMEOUT_S = 30
MAX_REFUSED = 8   # connections from other programs before setup gives up
REFUSED = {
    "unauthorized": "macOS doesn't let Muse Gadget use Bluetooth. Allow it in System Settings > "
                    "Privacy & Security > Bluetooth, then pair again",
    "unsupported": "this Mac can't advertise as a Bluetooth LE peripheral",
}


class _Fatal(Exception):
    pass


def _peer(link: socket.socket) -> bytes:
    """The audit token of the process that last wrote to ``link``, read when asked."""
    try:
        return link.getsockopt(0, 6, 32)   # SOL_LOCAL, LOCAL_PEERTOKEN
    except OSError:
        return b""


def _helper_token(link: socket.socket, app: Path) -> bytes | None:
    """The audit token of the helper app's own process, if that is what connected.

    The kernel reads the token from the socket's last writer when asked, so a
    program could write and then exec the helper: the helper writes nothing
    before root's "go", and anything sent earlier means someone else. Every
    read after must come from this very process (its pid and pid version), so
    a child the program kept the socket in, or another exec, is caught."""
    token = _peer(link)
    try:
        path = ctypes.create_string_buffer(4096)
        size = ctypes.CDLL(None).proc_pidpath_audittoken(
            ctypes.byref((ctypes.c_char * 32).from_buffer_copy(token)), path, ctypes.c_uint32(len(path)))
    except (AttributeError, ValueError):
        return None
    # The kernel's path is already resolved: compared as it is, never resolved again, so the
    # caller can't swap a directory of its own for a link while the check runs.
    helper = size > 0 and os.fsdecode(path.value) == os.path.realpath(app / "Contents" / "MacOS" / EXECUTABLE)
    return token if helper and not select.select([link], [], [], 0)[0] else None


def helper_app() -> Path:
    """The helper app for this version of ``SOURCE``, built if it isn't yet."""
    version = hashlib.sha256(SOURCE.read_bytes()).hexdigest()[:16]
    app = APP_DIR / f"{APP_NAME}.app"
    try:
        with open(app / "Contents" / "Info.plist", "rb") as f:
            if plistlib.load(f).get("CFBundleVersion") == version:
                return app
    except (OSError, plistlib.InvalidFileException):
        pass
    log.info("building the Bluetooth helper app")
    # The account at the screen opens it, so it's readable whatever umask root has.
    umask = os.umask(0o022)
    try:
        return _build(app, version)
    finally:
        os.umask(umask)


def _build(app: Path, version: str) -> Path:
    APP_DIR.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=APP_DIR) as tmp:
        built = Path(tmp) / app.name
        (built / "Contents" / "MacOS").mkdir(parents=True)
        with open(built / "Contents" / "Info.plist", "wb") as f:
            plistlib.dump({
                "CFBundleIdentifier": BUNDLE_ID,
                "CFBundleName": APP_NAME,
                "CFBundleExecutable": EXECUTABLE,
                "CFBundlePackageType": "APPL",
                "CFBundleVersion": version,
                "LSUIElement": True,
                "NSBluetoothAlwaysUsageDescription":
                    "Muse Gadget uses Bluetooth while the Muse app sets up this Mac.",
            }, f)
        for command in (
            ["xcrun", "swiftc", "-O", "-swift-version", "5", "-module-cache-path", tmp,
             "-o", str(built / "Contents" / "MacOS" / EXECUTABLE), str(SOURCE)],
            # Ad hoc, for this Mac; the hardened runtime keeps other code out of the app macOS lets use Bluetooth.
            ["codesign", "--force", "--sign", "-", "--options", "runtime", str(built)],
        ):
            # Its caches stay in tmp, not in the home folder sudo kept.
            result = subprocess.run(command, capture_output=True, text=True, errors="replace",
                                    env={**os.environ, "HOME": tmp, "TMPDIR": tmp})
            if result.returncode:
                log.debug("%s", result.stderr)
                raise _Fatal(f"couldn't build the Bluetooth helper ({command[0]} {command[1]} exit "
                             f"{result.returncode}); it needs the Xcode Command Line Tools: "
                             "xcode-select --install")
        shutil.rmtree(app, ignore_errors=True)
        built.rename(app)
    return app


class BleServer:
    """Owns Bluetooth through the helper app while setup is open; implements the setup Transport."""

    def __init__(
        self,
        local_name: str,
        on_write: Callable[[bytes], None],
        on_disconnect: Callable[[], None],
    ) -> None:
        self._local_name = local_name
        self._on_write = on_write
        self._on_disconnect = on_disconnect
        self._mtu = DEFAULT_ATT_MTU
        self._lock = threading.Lock()
        self._send_lock = threading.Lock()
        self._session_lock = threading.Lock()   # writes and resets reach setup one at a time, as on GLib's thread
        self._session = 0   # counts phones and resets, so a delayed reset ends only the session it was for
        self._link: socket.socket | None = None
        self._stopped = threading.Event()

    # -- Transport --------------------------------------------------------------

    def mtu(self) -> int:
        with self._lock:
            return self._mtu

    def send_packets(self, packets: list[bytes]) -> None:
        for i, packet in enumerate(packets):
            if i:
                time.sleep(CHUNK_STAGGER_S)
            self._send(b"notify " + base64.b64encode(packet))

    def disconnect(self, delay: float) -> None:
        # CoreBluetooth can't drop a central: reset the session as a disconnect
        # would. The app hangs up after the error status it got first.
        with self._session_lock:
            session = self._session
        timer = threading.Timer(delay, self._reset, args=(session,))
        timer.daemon = True
        timer.start()

    # -- Lifecycle --------------------------------------------------------------

    def run(self) -> None:
        """Start advertising and serve until :meth:`stop`. Blocks."""
        try:
            self._serve()
        except _Fatal as err:
            log.error("%s", err)

    def stop(self) -> None:
        self._stopped.set()
        with self._lock:
            if self._link:
                try:
                    self._link.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass

    # -- Internals --------------------------------------------------------------

    def _serve(self) -> None:
        app = helper_app()
        # macOS asks the account at the screen about Bluetooth, so root opens the helper as it.
        user = os.stat("/dev/console").st_uid if os.geteuid() == 0 else None
        if user == 0:
            raise _Fatal("log in to this Mac's desktop, then pair again: macOS asks the account there "
                         "to allow Bluetooth")
        if user and os.environ.get("SUDO_UID", str(user)) != str(user):
            raise _Fatal("pair from the account logged in at this Mac's screen: the helper runs as it")
        as_user = ["launchctl", "asuser", str(user), "sudo", "-u", f"#{user}"] if user else []
        with tempfile.TemporaryDirectory(prefix="musegadget-", dir="/tmp") as tmp, \
                socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
            path = os.path.join(tmp, "ble")
            listener.bind(path)
            if as_user:
                # The directory stays root's (0711 lets the account reach the socket it alone owns).
                os.chown(path, user, -1, follow_symlinks=False)
                os.chmod(path, 0o600)
                os.chmod(tmp, 0o711)
            listener.listen(8)   # room for the helper behind anything else that connects first
            listener.settimeout(1)
            log.info("starting Bluetooth; if macOS asks, allow %s to use it", APP_NAME)
            opener = subprocess.Popen(
                as_user + ["open", "-W", "-n", "-g", "-a", str(app), "--args", path, self._local_name],
                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
            )
            link, token = self._accept(listener, opener, app if as_user else None)
        if link is None:
            return
        try:
            with link:
                with self._lock:
                    self._link = link
                pending = b""
                while not self._stopped.is_set() and (data := link.recv(65536)):
                    if token and _peer(link) != token:
                        raise _Fatal("a program other than the Bluetooth helper wrote to its socket")
                    *lines, pending = (pending + data).split(b"\n")
                    if len(pending) > 65536:
                        raise _Fatal("the Bluetooth helper sent an overlong line")
                    for line in lines:
                        self._event(line.split())
        finally:
            with self._lock:
                self._link = None
            self._reset()   # no phone can finish this setup now
            try:
                opener.wait(timeout=5)   # the helper quits once the socket closes
            except subprocess.TimeoutExpired:
                pass

    def _accept(self, listener: socket.socket, opener: subprocess.Popen,
                helper: Path | None) -> tuple[socket.socket | None, bytes | None]:
        # As root, only the helper itself: another of the account's programs could otherwise speak for it.
        deadline = time.monotonic() + START_TIMEOUT_S
        refused = 0
        while not self._stopped.is_set():
            if opener.poll() is not None:
                raise _Fatal(f"the Bluetooth helper didn't start (open exit {opener.returncode})")
            if refused >= MAX_REFUSED:
                raise _Fatal("other programs keep connecting to the Bluetooth helper's socket")
            if time.monotonic() > deadline:
                raise _Fatal("the Bluetooth helper didn't start in time")
            try:
                link = listener.accept()[0]
            except socket.timeout:
                continue
            token = _helper_token(link, helper) if helper else None
            if helper is None or token:
                link.sendall(b"go\n")
                return link, token
            log.warning("refused a connection from a program other than the Bluetooth helper")
            link.close()
            refused += 1
        return None, None

    def _reset(self, session: int | None = None) -> None:
        with self._session_lock:
            if session not in (None, self._session):
                return   # that phone is gone already
            self._session += 1
            self._on_disconnect()

    def _send(self, line: bytes) -> None:
        with self._lock:
            link = self._link
        if link is None:
            return
        with self._send_lock:
            try:
                link.sendall(line + b"\n")
            except OSError:
                pass   # the helper is gone, which ends run()

    def _event(self, words: list[bytes]) -> None:
        kind = words[0].decode(errors="replace") if words else ""
        value = words[1].decode(errors="replace") if len(words) > 1 else ""
        try:
            data, mtu = (base64.b64decode(value, validate=True) if kind == "write" else b"",
                         max(int(value), DEFAULT_ATT_MTU) if kind == "subscribed" else 0)
        except ValueError:
            raise _Fatal(f"the Bluetooth helper sent a bad {kind} line") from None
        if kind == "write":
            with self._session_lock:
                self._on_write(data)
        elif kind == "subscribed":
            with self._session_lock:
                self._session += 1
            with self._lock:
                self._mtu = mtu
            log.info("client subscribed (ATT MTU %d)", mtu)
        elif kind == "unsubscribed":
            with self._lock:
                self._mtu = DEFAULT_ATT_MTU
            log.info("client unsubscribed")
            self._reset()
        elif kind == "advertising":
            log.info("advertising as %s", self._local_name)
        elif kind == "state" and value in REFUSED:
            raise _Fatal(REFUSED[value])
        elif kind == "state":
            log.info("Bluetooth is %s", value)
        elif kind == "error":
            raise _Fatal(b" ".join(words[1:]).decode(errors="replace"))
