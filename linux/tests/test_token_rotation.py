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

"""A device token rotation cut short (a stop, an upgrade's restart, a cancelled service, a power cut) keeps the
pairing working.

The fake Muse API below keeps device tokens as the server does: each refresh token is one generation, taken as the
request arrives (before its answer goes), and only the current access token lists VMs. ``gap`` is how many
generations behind it still takes (the server takes one; 0 is the strictest case). Its answers can be slowed, held or
dropped. The tokens are synthetic; no test logs or prints them.
"""

from __future__ import annotations

import asyncio
import json
import os
import random
import re
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import textwrap
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import pytest

from musegadget import cli, config, muse_api
from musegadget import service as service_module
from musegadget.executor import Account, Executor
from musegadget.identity import Identity
from musegadget.service import Service

SRC = Path(__file__).resolve().parents[1] / "src"
_TOKEN = re.compile(r"synthetic-[ar](\d+)")


class FakeApi:
    def __init__(self, gap: int = 0) -> None:
        self.gap = gap
        self.generation = 0
        self.revoked = False
        self.lock = threading.Lock()
        self.refreshes: list[tuple[int | None, int]] = []   # (generation presented, status)
        self.fetches: list[int] = []
        self.answer_after = 0.0
        self.release = threading.Event()   # cleared: a refresh's answer waits for it
        self.release.set()
        self.drop_answer = False   # the rotation happens; the connection closes without an answer
        self.received = threading.Event()   # set as a refresh arrives
        api = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def _presented(self) -> int | None:
                m = _TOKEN.search(self.headers.get("Authorization", ""))
                return int(m.group(1)) if m else None

            def _send(self, status: int, body: dict) -> None:
                data = json.dumps(body).encode()
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def do_POST(self):
                self.rfile.read(int(self.headers.get("Content-Length", 0)))
                if self.path != "/device_token/refresh":
                    return self._send(404, {})
                presented = self._presented()
                with api.lock:
                    behind = None if presented is None else api.generation - presented
                    ok = not api.revoked and behind is not None and 0 <= behind <= api.gap
                    if ok:
                        api.generation += 1
                    generation = api.generation
                    api.refreshes.append((presented, 200 if ok else 401))
                api.received.set()
                if not ok:
                    return self._send(401, {"type": "refreshTokenInvalid"})
                time.sleep(api.answer_after)
                api.release.wait(60)
                if api.drop_answer:
                    self.close_connection = True
                    return
                self._send(200, {"payload": {"access_token": f"synthetic-a{generation}",
                                             "refresh_token": f"synthetic-r{generation}", "expires_in": 14400}})

            def do_GET(self):
                if self.path != "/fetch_vms":
                    return self._send(404, {})
                with api.lock:
                    ok = not api.revoked and self._presented() == api.generation
                    api.fetches.append(200 if ok else 401)
                self._send(200, {"vm_list": []}) if ok else self._send(401, {})

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    @property
    def url(self) -> str:
        return f"http://127.0.0.1:{self.server.server_address[1]}"

    def close(self) -> None:
        self.drop_answer = True
        self.release.set()
        self.server.shutdown()
        self.server.server_close()


def _join_rotations(timeout: float = 30) -> None:
    for thread in threading.enumerate():
        if thread.name == "musegadget-token-rotation":
            thread.join(timeout)


@pytest.fixture
def state(tmp_path, monkeypatch):
    directory = tmp_path / "state"
    monkeypatch.setenv(config.STATE_DIR_ENV, str(directory))
    monkeypatch.setenv(config.CUSTOM_SERVER_HOSTS_ENV, "1")
    return directory


@pytest.fixture
def api(state):
    server = FakeApi()
    yield server
    server.close()
    _join_rotations()   # before the state directory's variable goes: a late rotation writes nowhere else


def due_pairing(api: FakeApi, generation: int = 0) -> dict:
    return {"access_token": f"synthetic-a{generation}", "refresh_token": f"synthetic-r{generation}",
            "access_token_saved_at": 0, "node_id": "gadget-000001", "pairing_id": "p-1", "api_url_v2": api.url,
            "username": "synthetic-owner"}


def make_service() -> Service:
    return Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))


async def _event(event: threading.Event, timeout: float = 10) -> None:
    deadline = time.monotonic() + timeout
    while not event.is_set():
        assert time.monotonic() < deadline, "the refresh never arrived"
        await asyncio.sleep(0.01)


def next_start(api: FakeApi) -> list[float]:
    """Run a new service until its first wait: what the next start does. Returns the waits it asked for."""
    sleeps: list[float] = []

    async def scenario():
        service = make_service()

        async def sleep(seconds):
            sleeps.append(seconds)
            service.stop()

        service._sleep = sleep
        await asyncio.wait_for(service.run(), 20)

    asyncio.run(scenario())
    return sleeps


def assert_authenticates(api: FakeApi) -> None:
    saved = config.load_json(config.PAIRING_FILE)
    assert saved is not None, "the pairing is gone"
    fetches, refreshes = len(api.fetches), len(api.refreshes)
    next_start(api)
    assert api.fetches[fetches:] == [200]                       # listed its VMs at once
    assert all(status == 200 for _, status in api.refreshes[refreshes:])   # and no refresh was refused
    assert config.load_json(config.PAIRING_FILE) is not None


def _child_script(tmp_path: Path) -> Path:
    script = tmp_path / "run_service.py"
    script.write_text(textwrap.dedent(f"""
        import sys
        sys.path.insert(0, {str(SRC)!r})
        from musegadget import tls
        tls.trust_store_problem = lambda: None
        tls.trust_store_warning = lambda: None
        from musegadget import identity, service
        from musegadget.executor import Account, Executor
        if len(sys.argv) > 1:
            service.ROTATION_STOP_WAIT_S = float(sys.argv[1])
        service.run_service(identity.load_or_create(), Executor(Account.current()))
    """))
    return script


@pytest.fixture
def sock_dir():
    # AF_UNIX paths are short on macOS, so avoid pytest's long tmp_path.
    with tempfile.TemporaryDirectory(dir="/tmp") as tmp:
        yield Path(tmp)


def _child_env(state: Path, sock_dir: Path) -> dict:
    env = {k: v for k, v in os.environ.items() if "proxy" not in k.lower()}
    env.update({config.STATE_DIR_ENV: str(state), config.CUSTOM_SERVER_HOSTS_ENV: "1",
                config.SOCKET_ENV: str(sock_dir / "mg.sock"), "PYTHONUNBUFFERED": "1"})
    return env


# -- A stop or a cancellation mid-rotation ---------------------------------------------------------------------------

def test_a_cancelled_service_still_saves_the_rotation_it_started(state, api):
    # asyncio.run() cancels the main task on Ctrl-C, and a gadget may cancel Service.run() itself: the rotation that
    # was out still saves the pair its answer brings, so the next start authenticates with it.
    api.answer_after = 0.5
    config.save_json(config.PAIRING_FILE, due_pairing(api))

    async def scenario():
        task = asyncio.ensure_future(make_service().run())
        await _event(api.received)
        task.cancel()
        with pytest.raises(asyncio.CancelledError):
            await asyncio.wait_for(task, 10)

    asyncio.run(scenario())
    _join_rotations()
    assert config.load_json(config.PAIRING_FILE)["refresh_token"] == "synthetic-r1"
    assert api.refreshes == [(0, 200)]
    assert_authenticates(api)


def test_a_stop_waits_for_the_rotation_under_way_and_ends_without_more_requests(state, api):
    api.answer_after = 0.5
    config.save_json(config.PAIRING_FILE, due_pairing(api))

    async def scenario():
        service = make_service()
        task = asyncio.ensure_future(service.run())
        await _event(api.received)
        service.stop()
        await asyncio.wait_for(task, 10)

    asyncio.run(scenario())
    assert config.load_json(config.PAIRING_FILE)["refresh_token"] == "synthetic-r1"
    assert not (state / config.ROTATION_FILE).exists()
    assert api.fetches == []   # stopping: no VM lookup after the rotation
    assert_authenticates(api)


def test_sigterm_mid_rotation_keeps_the_pairing(state, api, tmp_path, sock_dir):
    # The service as systemd, OpenRC, dinit and the installer's restart stop it.
    api.answer_after = 0.5
    config.save_json(config.PAIRING_FILE, due_pairing(api))
    log = (tmp_path / "child.log").open("w")
    proc = subprocess.Popen([sys.executable, str(_child_script(tmp_path))], env=_child_env(state, sock_dir),
                            stdout=log, stderr=subprocess.STDOUT)
    try:
        assert api.received.wait(30)
        proc.send_signal(signal.SIGTERM)
        assert proc.wait(timeout=20) == 0
    finally:
        proc.kill()
        log.close()
    assert config.load_json(config.PAIRING_FILE)["refresh_token"] == "synthetic-r1"
    assert_authenticates(api)
    assert "synthetic-" not in (tmp_path / "child.log").read_text()


# -- Past the bound: the stop never hangs, and the saved pair stays whole ----------------------------------------------

def test_a_stop_never_waits_past_its_bound_and_keeps_the_saved_pair_whole(state, api, monkeypatch):
    monkeypatch.setattr(service_module, "ROTATION_STOP_WAIT_S", 0.3, raising=False)
    api.release.clear()   # the answer doesn't come
    config.save_json(config.PAIRING_FILE, due_pairing(api))
    before = (state / config.PAIRING_FILE).read_bytes()

    async def scenario():
        service = make_service()
        task = asyncio.ensure_future(service.run())
        await _event(api.received)
        service.stop()
        started = time.monotonic()
        await asyncio.wait_for(task, 5)
        return time.monotonic() - started

    assert asyncio.run(scenario()) < 2
    assert (state / config.PAIRING_FILE).read_bytes() == before
    assert config.rotation_journaled(config.load_json(config.PAIRING_FILE))


def test_sigterm_with_a_hung_rotation_exits_within_the_bound(state, api, tmp_path, sock_dir):
    # The rotation's thread doesn't hold the process: it ends within the bound, before any supervisor's SIGKILL.
    api.release.clear()
    config.save_json(config.PAIRING_FILE, due_pairing(api))
    before = (state / config.PAIRING_FILE).read_bytes()
    proc = subprocess.Popen([sys.executable, str(_child_script(tmp_path)), "1.0"], env=_child_env(state, sock_dir),
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        assert api.received.wait(30)
        proc.send_signal(signal.SIGTERM)
        started = time.monotonic()
        assert proc.wait(timeout=8) == 0
        assert time.monotonic() - started < 6
    finally:
        proc.kill()
    assert (state / config.PAIRING_FILE).read_bytes() == before


# -- After a cut rotation: the next start, the hold ----------------------------------------------------------------

def test_after_a_cut_rotation_the_next_start_presents_its_token_once_and_the_server_takes_it(state, api):
    # The server takes a token one generation behind (gap 1): the one rotation lost costs nothing.
    api.gap = 1
    config.save_json(config.PAIRING_FILE, due_pairing(api))
    with config.owner_lock():
        config.begin_rotation(config.load_json(config.PAIRING_FILE))   # as a rotation cut short leaves it
    api.generation = 1                                                 # the server rotated it meanwhile
    next_start(api)
    assert api.refreshes == [(0, 200)]
    assert config.load_json(config.PAIRING_FILE)["refresh_token"] == "synthetic-r2"
    assert not (state / config.ROTATION_FILE).exists()
    assert_authenticates(api)


def test_a_refusal_after_a_cut_rotation_holds_the_pairing_and_the_device_is_unpaired(state, api, caplog, capsys):
    # The strictest server (gap 0) took the token of a rotation cut short: the refusal at the next start sets the
    # pairing aside, the device behaves as an unpaired one (no more requests with the dead token, setup needed), and
    # a new pairing replaces what was held.
    pairing = due_pairing(api)
    config.save_json(config.PAIRING_FILE, pairing)
    config.save_json("owner-notes.json", {"x": 1})   # the owner's own state goes, as with any unpair
    with config.owner_lock():
        config.begin_rotation(pairing)
    api.generation = 1

    sleeps = next_start(api)
    assert api.refreshes == [(0, 401)]
    assert not (state / config.PAIRING_FILE).exists()
    assert not (state / config.ROTATION_FILE).exists()
    assert config.load_json("owner-notes.json") is None
    held = config.held_pairing()
    assert held is not None and held["node_id"] == "gadget-000001"
    raw = (state / config.HELD_PAIRING_FILE).read_text()
    assert "synthetic-" not in raw and "access_token" not in held and "refresh_token" not in held
    # The device's own id and when, nothing of the owner's (an unpair keeps none of it).
    assert set(held) == {"node_id", "held_at"}
    assert sleeps == [service_module.UNPAIRED_POLL_S]

    # As unpaired: the next start sends nothing, and says how to set up again.
    next_start(api)
    assert api.refreshes == [(0, 401)] and api.fetches == []
    assert cli.cmd_info(None) == 0
    assert "set up again" in capsys.readouterr().out
    assert "synthetic-r" not in caplog.text and "synthetic-a" not in caplog.text

    config.save_pairing({**due_pairing(api, 1), "access_token_saved_at": int(time.time())})
    assert config.held_pairing() is None


def test_a_refusal_after_a_cut_rotation_unpairs_even_when_its_record_cannot_be_written(state, api, monkeypatch):
    # A full disk: the record set aside is only a note, so its write failing never keeps the refused pairing (and
    # the owner's files) on the device, re-presenting the dead token at every start.
    pairing = due_pairing(api)
    config.save_json(config.PAIRING_FILE, pairing)
    config.save_json("owner-notes.json", {"x": 1})
    with config.owner_lock():
        config.begin_rotation(pairing)
    api.generation = 1
    save_json = config.save_json

    def full(name, data, directory=None):
        if name == config.HELD_PAIRING_FILE:
            raise OSError(28, "No space left on device")
        save_json(name, data, directory)

    monkeypatch.setattr(config, "save_json", full)
    next_start(api)
    assert api.refreshes == [(0, 401)]
    assert not (state / config.PAIRING_FILE).exists()
    assert not (state / config.ROTATION_FILE).exists()
    assert config.load_json("owner-notes.json") is None
    next_start(api)
    assert api.refreshes == [(0, 401)]   # nothing more goes with the dead token


def test_a_refusal_with_no_rotation_cut_short_still_ends_the_pairing(state, api):
    # A revocation (or any refusal of a token no cut rotation presented) unpairs as before: nothing is held.
    config.save_json(config.PAIRING_FILE, due_pairing(api))
    api.revoked = True
    next_start(api)
    assert api.refreshes == [(0, 401)]
    assert not (state / config.PAIRING_FILE).exists()
    assert config.held_pairing() is None


@pytest.mark.parametrize("owned", [True, False])
def test_an_unpair_or_a_new_pairing_removes_a_held_pairing(tmp_path, monkeypatch, owned):
    directory = tmp_path / "state"
    if not owned:   # a MUSEGADGET_STATE_DIR this package didn't make: only the pairing's own files go
        directory.mkdir()
    monkeypatch.setenv(config.STATE_DIR_ENV, str(directory))
    pairing = {"access_token": "synthetic-a0", "refresh_token": "synthetic-r0", "node_id": "gadget-000001"}
    for replace in (lambda: config.forget_owner(), lambda: config.save_pairing({**pairing, "node_id": "gadget-000002"})):
        config.save_json(config.PAIRING_FILE, pairing)
        with config.owner_lock():
            config.begin_rotation(pairing)
        assert config.hold_pairing(pairing)
        assert config.held_pairing() is not None and config.load_json(config.PAIRING_FILE) is None
        replace()
        assert config.held_pairing() is None
        assert not (directory / config.ROTATION_FILE).exists()


def test_hold_leaves_a_pairing_made_meanwhile(state):
    old = {"access_token": "synthetic-a0", "refresh_token": "synthetic-r0", "node_id": "gadget-000001"}
    new = {"access_token": "synthetic-a9", "refresh_token": "synthetic-r9", "node_id": "gadget-000001"}
    config.save_json(config.PAIRING_FILE, new)
    assert not config.hold_pairing(old)
    assert config.load_json(config.PAIRING_FILE) == new and config.held_pairing() is None


# -- A rotation with no answer is not sent again at once -----------------------------------------------------------

def test_an_unanswered_rotation_is_not_sent_again_at_once(state, api):
    # The API rotated the pair but its answer was lost: the access token it replaced is refused at once, and
    # presenting the old refresh token right away again would risk the last generation the server allows on the same
    # bad link. It waits TOKEN_RETRY_S (or the next start), then goes once, and the server takes it.
    api.gap = 1
    api.drop_answer = True
    config.save_json(config.PAIRING_FILE, due_pairing(api))
    sleeps = next_start(api)
    assert api.refreshes == [(0, 200)]           # one request in this run, though the lookup was then refused
    assert api.fetches == [401]
    assert sleeps == [service_module.TOKEN_RETRY_S]
    assert config.load_json(config.PAIRING_FILE)["refresh_token"] == "synthetic-r0"
    assert config.rotation_journaled(config.load_json(config.PAIRING_FILE))

    api.drop_answer = False
    next_start(api)                              # later: the one generation behind is taken
    assert api.refreshes == [(0, 200), (0, 200)]
    assert config.load_json(config.PAIRING_FILE)["refresh_token"] == "synthetic-r2"
    assert_authenticates(api)


def test_a_rotation_that_cannot_journal_does_not_start(state, api, monkeypatch):
    # It couldn't save its pair either: the old pair keeps working, and nothing is presented.
    config.save_json(config.PAIRING_FILE, due_pairing(api))

    def full(*args, **kwargs):
        raise OSError(28, "No space left on device")

    monkeypatch.setattr(config, "begin_rotation", full)
    next_start(api)
    assert api.refreshes == []
    assert config.load_json(config.PAIRING_FILE)["refresh_token"] == "synthetic-r0"


# -- The save itself -----------------------------------------------------------------------------------------------

def test_a_save_syncs_the_file_then_its_directory_after_the_rename(state, monkeypatch):
    # The rename is what a power cut can undo: without the directory's sync, ext4 can bring back the replaced
    # pairing, whose refresh token the server has already used.
    events = []
    real_fsync, real_replace = os.fsync, os.replace

    def fsync(fd):
        events.append("sync directory" if stat.S_ISDIR(os.fstat(fd).st_mode) else "sync file")
        real_fsync(fd)

    def replace(src, dst):
        events.append("rename")
        real_replace(src, dst)

    config.save_json(config.IDENTITY_FILE, {})   # the directory exists
    monkeypatch.setattr(os, "fsync", fsync)
    monkeypatch.setattr(os, "replace", replace)
    config.save_json(config.PAIRING_FILE, {"access_token": "synthetic-a1", "refresh_token": "synthetic-r1"})
    assert events == ["sync file", "rename", "sync directory"]
    events.clear()
    config.save_pairing({"access_token": "synthetic-a2", "refresh_token": "synthetic-r2"})
    assert events[-2:] == ["rename", "sync directory"]


@pytest.mark.parametrize("owned", [True, False])
def test_a_new_pairing_put_in_place_stays_when_only_its_directory_sync_fails(tmp_path, monkeypatch, owned):
    # The rename went: the new pairing is the device's, whatever the directory's sync then says (it is never taken
    # back for it, and the pairing isn't reported as failed).
    directory = tmp_path / "state"
    if not owned:
        directory.mkdir()
    monkeypatch.setenv(config.STATE_DIR_ENV, str(directory))
    config.save_json(config.PAIRING_FILE, {"access_token": "synthetic-a0", "refresh_token": "synthetic-r0"})
    placed = []
    real_fsync, real_replace = os.fsync, os.replace

    def replace(src, dst):
        real_replace(src, dst)
        placed.append(Path(dst).name == config.PAIRING_FILE)

    def fsync(fd):
        if any(placed) and stat.S_ISDIR(os.fstat(fd).st_mode):
            raise OSError(5, "I/O error")
        real_fsync(fd)

    monkeypatch.setattr(os, "replace", replace)
    monkeypatch.setattr(os, "fsync", fsync)
    new = {"access_token": "synthetic-a1", "refresh_token": "synthetic-r1", "node_id": "gadget-000001"}
    config.save_pairing(new)
    monkeypatch.setattr(os, "fsync", real_fsync)
    saved = config.load_json(config.PAIRING_FILE)
    assert saved is not None and saved["refresh_token"] == "synthetic-r1"


def test_a_failed_write_leaves_the_old_pairing_whole(state, monkeypatch):
    old = {"access_token": "synthetic-a0", "refresh_token": "synthetic-r0"}
    config.save_json(config.PAIRING_FILE, old)

    def fail(fd):
        raise OSError(5, "I/O error")

    real_fsync = os.fsync
    monkeypatch.setattr(os, "fsync", fail)
    with pytest.raises(OSError):
        config.save_json(config.PAIRING_FILE, {"access_token": "synthetic-a1", "refresh_token": "synthetic-r1"})
    monkeypatch.setattr(os, "fsync", real_fsync)
    assert config.load_json(config.PAIRING_FILE) == old
    assert not list(state.glob("*.tmp"))


def test_a_kill_mid_write_leaves_the_old_or_the_new_pairing_whole(state, tmp_path):
    # SIGKILL at random points while pairings are written back to back: the file is always one of them, whole.
    records = [{"access_token": f"synthetic-a{n}", "refresh_token": f"synthetic-r{n}", "padding": str(n) * 200_000}
               for n in (1, 2)]
    config.save_json(config.PAIRING_FILE, records[0])
    writer, records_file = tmp_path / "writer.py", tmp_path / "records.json"
    records_file.write_text(json.dumps(records))   # too long for an argument on Linux
    writer.write_text(textwrap.dedent(f"""
        import json, sys
        sys.path.insert(0, {str(SRC)!r})
        from musegadget import config
        with open(sys.argv[1]) as f:
            records = json.load(f)
        print("ready", flush=True)
        n = 0
        while True:
            config.save_json(config.PAIRING_FILE, records[n % 2])
            n += 1
    """))
    rng = random.Random(1)
    for _ in range(12):
        proc = subprocess.Popen([sys.executable, str(writer), str(records_file)],
                                env={**os.environ, config.STATE_DIR_ENV: str(state)}, stdout=subprocess.PIPE)
        try:
            assert proc.stdout.readline() == b"ready\n"
            time.sleep(rng.uniform(0.0, 0.2))
        finally:
            proc.send_signal(signal.SIGKILL)
            proc.wait()
            proc.stdout.close()
        assert config.load_json(config.PAIRING_FILE) in records


def test_no_token_reaches_the_log(state, api, caplog):
    api.gap = 1
    api.drop_answer = True
    config.save_json(config.PAIRING_FILE, due_pairing(api))
    next_start(api)
    api.drop_answer = False
    next_start(api)
    assert "synthetic-r" not in caplog.text and "synthetic-a" not in caplog.text
