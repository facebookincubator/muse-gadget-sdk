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

import base64
import errno
import hashlib
import json
import os
import stat
import sys
import threading
import time
from pathlib import Path
from types import SimpleNamespace

import pytest

from musegadget import executor, fileops
from musegadget.executor import Account, Executor


def leftovers(directory):
    return sorted(p for p in directory.iterdir() if p.name.startswith(".musegadget-"))


def removed(ex):
    """Wait for the worker to remove the writes let go of."""
    with ex._drops.all_tasks_done:
        assert ex._drops.all_tasks_done.wait_for(lambda: not ex._drops.unfinished_tasks, timeout=30)


def chunk(path, data=b"hi", **fields):
    return {"path": str(path), "data_b64": base64.b64encode(data).decode(), **fields}


@pytest.fixture
def ex(monkeypatch, tmp_path):
    src = os.path.join(os.path.dirname(__file__), "..", "src")
    monkeypatch.setenv("PYTHONPATH", os.path.abspath(src))
    account = Account.current()
    return Executor(Account(account.name, account.uid, account.gid, str(tmp_path)))


def test_system_run_returns_output_and_exit_code(ex):
    result = ex.run("system.run", {"command": "echo out; echo err >&2; exit 3"})
    assert result["ok"]
    payload = result["payload"]
    assert (payload["stdout"], payload["stderr"], payload["exit_code"]) == ("out\n", "err\n", 3)
    assert not payload["timed_out"] and not payload["truncated"]


def test_system_run_defaults_to_the_account_home(ex, tmp_path):
    cwd = ex.run("system.run", {"command": "pwd -P"})["payload"]["stdout"].strip()
    assert cwd == os.path.realpath(tmp_path)


def test_system_run_times_out_and_kills_the_process_group(ex):
    result = ex.run("system.run", {"command": "sleep 30 & sleep 30", "timeout_ms": 300})
    assert result["ok"] and result["payload"]["timed_out"]
    assert result["payload"]["duration_ms"] < 5000


def test_system_run_timeout_does_not_wait_for_a_detached_process(ex):
    # A process that left the group with setsid survives the group kill and keeps the
    # output pipes open. The timeout must still return promptly.
    started = time.monotonic()
    result = ex.run("system.run", {"command": "setsid sleep 6 & sleep 30", "timeout_ms": 500})
    elapsed = time.monotonic() - started
    assert result["ok"] and result["payload"]["timed_out"]
    assert elapsed < 4


def test_system_run_returns_when_the_shell_exits_but_a_child_holds_the_pipes(ex):
    # setsid leaves the group and keeps the inherited pipes open after bash exits 0.
    # Waiting on pipe EOF reports a timeout for a command that already succeeded.
    started = time.monotonic()
    result = ex.run("system.run", {"command": "setsid sleep 30 &", "timeout_ms": 2000})
    elapsed = time.monotonic() - started
    assert result["ok"], result
    payload = result["payload"]
    assert payload["exit_code"] == 0 and not payload["timed_out"]
    assert elapsed < 1

    echo = ex.run("system.run", {"command": "echo hi"})
    assert echo["ok"]
    assert (echo["payload"]["stdout"], echo["payload"]["exit_code"]) == ("hi\n", 0)
    assert not echo["payload"]["timed_out"]

    hung = ex.run("system.run", {"command": "sleep 30", "timeout_ms": 300})
    assert hung["ok"] and hung["payload"]["timed_out"]
    assert hung["payload"]["duration_ms"] < 5000


def test_system_run_truncates_large_output(ex):
    result = ex.run("system.run", {"command": "head -c 200000 /dev/zero | tr '\\0' x"})
    payload = result["payload"]
    assert payload["truncated"]
    assert len(payload["stdout"]) == executor.MAX_OUTPUT_BYTES


def test_clip_bounds_the_json_encoded_size():
    text, cut = executor._clip(b"x" * executor.MAX_OUTPUT_BYTES)
    assert (len(text), cut) == (executor.MAX_OUTPUT_BYTES, False)
    # Undecodable bytes become U+FFFD, which json.dumps writes as a 6-byte escape.
    text, cut = executor._clip(b"\xff" * executor.MAX_OUTPUT_BYTES)
    assert cut
    assert executor.MAX_OUTPUT_BYTES // 2 < len(json.dumps(text)) - 2 <= executor.MAX_OUTPUT_BYTES


def test_system_run_requires_a_command(ex):
    assert ex.run("system.run", {}) == {"ok": False, "error": "command is required"}


def test_unknown_command(ex):
    assert ex.run("nope", {}) == {"ok": False, "error": "unsupported command: nope"}


def test_file_write_then_read_round_trip(ex, tmp_path, monkeypatch):
    target = str(tmp_path / "sub" / "blob.bin")
    data = os.urandom(150_000)
    chunks = [data[i:i + 65536] for i in range(0, len(data), 65536)]
    for i, chunk in enumerate(chunks):
        last = i == len(chunks) - 1
        result = ex.run("file.write", {
            "path": target, "offset": i * 65536, "data_b64": base64.b64encode(chunk).decode(),
            "final": last, "create_parents": True,
            "sha256": hashlib.sha256(data).hexdigest() if last else None,
        })
        assert result["ok"], result
    assert result["payload"]["complete"] and open(target, "rb").read() == data

    received, offset = b"", 0
    while True:
        result = ex.run("file.read", {"path": target, "offset": offset})
        assert result["ok"], result
        received += base64.b64decode(result["payload"]["data_b64"])
        offset = result["payload"]["next_offset"]
        if result["payload"]["eof"]:
            break
    assert received == data


def test_file_write_rejects_a_bad_checksum(ex, tmp_path, monkeypatch):
    target = str(tmp_path / "f")
    result = ex.run("file.write", {"path": target, "data_b64": "aGk=", "final": True, "sha256": "00"})
    assert not result["ok"] and "sha256" in result["error"]
    assert not os.path.exists(target)


@pytest.mark.parametrize("reported_size", [0, 4096])
def test_file_read_eof_uses_content_not_stat_size(tmp_path, monkeypatch, reported_size):
    path = tmp_path / "attribute"
    path.write_bytes(b"abcdef")
    # procfs reports zero bytes; sysfs attributes often report a whole page.
    monkeypatch.setattr(fileops.os, "fstat", lambda fd: SimpleNamespace(st_size=reported_size))
    for offset, data, eof in [(0, b"abcd", False), (4, b"ef", True), (6, b"", True)]:
        payload = fileops.read({"path": str(path), "offset": offset, "limit": 4})
        assert base64.b64decode(payload["data_b64"]) == data
        assert payload["next_offset"] == offset + len(data)
        assert payload["eof"] is eof


def test_file_write_rejects_out_of_order_chunks(ex, tmp_path, monkeypatch):
    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    result = ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 5})
    assert not result["ok"] and "expected offset 2" in result["error"]
    done = ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 2, "final": True})
    assert done["ok"] and open(target, "rb").read() == b"hihi"   # the write went on


def test_file_write_keeps_the_mode_of_the_file_it_replaces(ex, tmp_path, monkeypatch):
    for name, mode in (("secret", 0o600), ("script.sh", 0o755)):
        target = tmp_path / name
        target.write_bytes(b"old")
        target.chmod(mode)
        result = ex.run("file.write", {"path": str(target), "data_b64": "aGk=", "final": True})
        assert result["ok"], result
        assert target.read_bytes() == b"hi"
        assert stat.S_IMODE(target.stat().st_mode) == mode, name


def test_file_write_drops_setuid_setgid_and_sticky_bits(ex, tmp_path, monkeypatch):
    target = tmp_path / "tool"
    target.write_bytes(b"old")
    target.chmod(0o6755)
    result = ex.run("file.write", {"path": str(target), "data_b64": "aGk=", "final": True})
    assert result["ok"], result
    assert stat.S_IMODE(target.stat().st_mode) == 0o755


def test_file_write_keeps_the_partial_file_private_until_it_is_done(ex, tmp_path, monkeypatch):
    target = tmp_path / "new"
    assert ex.run("file.write", {"path": str(target), "data_b64": "aGk="})["ok"]
    [partial] = leftovers(tmp_path)
    assert stat.S_IMODE(partial.stat().st_mode) == 0o600
    result = ex.run("file.write", {"path": str(target), "data_b64": "aGk=", "offset": 2, "final": True})
    assert result["ok"], result
    umask = os.umask(0)
    os.umask(umask)
    assert stat.S_IMODE(target.stat().st_mode) == 0o644 & ~umask


def test_file_paths_must_be_absolute(ex, monkeypatch):
    result = ex.run("file.read", {"path": "relative.txt"})
    assert result == {"ok": False, "error": "path must be an absolute path"}


def test_device_health_reports_basics(ex):
    payload = ex.run("device.health", {})["payload"]
    assert payload["version"] and payload["hostname"] and "disk_gb" in payload


@pytest.mark.parametrize("deadline, expected_reads", [(0.0, 0), (0.5, 2), (1.0, 4)])
def test_read_available_stops_at_deadline_with_a_continuously_readable_pipe(
    monkeypatch, deadline, expected_reads,
):
    # A real writer can briefly empty its pipe even without the deadline guard.
    # Model a slower reader with data queued on every read, independent of OS
    # scheduling. The finite read ceiling also makes a removed guard fail rather
    # than hanging pytest or allocating unbounded output.
    clock = SimpleNamespace(now=0.0)

    class ContinuouslyReadablePipe:
        reads = 0

        def read(self, size):
            self.reads += 1
            assert self.reads <= 8, "reader ignored its deadline on a continuously readable pipe"
            clock.now += 0.25
            return b"queued output"

    monkeypatch.setattr(executor, "time", SimpleNamespace(monotonic=lambda: clock.now))
    pipe = ContinuouslyReadablePipe()
    output, still_open = executor._read_available(pipe, deadline)
    assert pipe.reads == expected_reads
    assert output == b"queued output" * expected_reads
    assert still_open is True  # Stopped at the deadline, not because of EOF.


def test_file_write_without_overwrite_uses_the_child_protocol(ex, tmp_path, monkeypatch):
    target = tmp_path / "new"
    request = {"path": str(target), "data_b64": "aGk=", "final": True, "overwrite": False}
    assert ex.run("file.write", request)["ok"]
    assert target.read_bytes() == b"hi"
    request["data_b64"] = "bmV3"
    result = ex.run("file.write", request)
    assert result == {"ok": False, "error": "file exists and overwrite is false"}
    assert target.read_bytes() == b"hi"
    assert not leftovers(tmp_path)


# -- Writes in progress ---------------------------------------------------------


def test_muse_cannot_name_the_write_s_file(ex, tmp_path):
    victim = tmp_path / "victim"
    victim.write_bytes(b"x")
    assert ex.run("file.write", chunk(tmp_path / "f"))["ok"]
    forged = {"dir": "", "name": "victim", "file": list(os.stat(victim)[1:3][::-1]), "sub": None}
    result = ex.run("file.write", chunk(tmp_path / "g", offset=2, **{fileops.UPLOAD: forged}))
    assert not result["ok"] and "no write in progress" in result["error"]
    done = ex.run("file.write", chunk(tmp_path / "f", offset=2, final=True, **{fileops.UPLOAD: forged}))
    assert done["ok"] and (tmp_path / "f").read_bytes() == b"hihi" and victim.read_bytes() == b"x"


@pytest.mark.skipif(not os.path.isdir("/proc/self/fd"), reason="counts descriptors through /proc")
def test_nothing_is_held_open_between_chunks(ex, tmp_path):
    before = len(os.listdir("/proc/self/fd"))
    for n in range(5):
        assert ex.run("file.write", chunk(tmp_path / f"f{n}"))["ok"]
    assert len(os.listdir("/proc/self/fd")) == before


def test_spellings_of_one_path_are_one_write(ex, tmp_path):
    d = tmp_path / "d"
    d.mkdir()
    assert ex.run("file.write", chunk(f"{d}/f", b"A"))["ok"]
    assert ex.run("file.write", chunk(f"{d}/./f", b"B"))["ok"]
    assert ex.run("file.write", chunk(f"{d}//f", b"!", offset=1, final=True))["ok"]
    assert (d / "f").read_bytes() == b"B!"
    removed(ex)
    assert [p.name for p in d.iterdir()] == ["f"]


def test_a_new_first_chunk_replaces_the_write_and_removes_its_file(ex, tmp_path):
    target = tmp_path / "f"
    assert ex.run("file.write", chunk(target, b"old"))["ok"]
    assert ex.run("file.write", chunk(target))["ok"]
    removed(ex)
    assert len(leftovers(tmp_path)) == 1
    assert ex.run("file.write", chunk(target, offset=2, final=True))["ok"]
    assert target.read_bytes() == b"hihi" and not leftovers(tmp_path)


def test_a_write_pushed_out_at_the_cap_is_removed(ex, tmp_path, monkeypatch):
    monkeypatch.setattr(executor, "_MAX_UPLOADS", 2)
    for n in range(4):
        assert ex.run("file.write", chunk(tmp_path / f"f{n}"))["ok"]
    removed(ex)
    assert len(leftovers(tmp_path)) == 2
    result = ex.run("file.write", chunk(tmp_path / "f0", offset=2))
    assert not result["ok"] and "no write in progress" in result["error"]


def test_two_executors_keep_their_own_writes(tmp_path):
    account = Account.current()
    first = Executor(Account(account.name, account.uid, account.gid, str(tmp_path)))
    second = Executor(Account(account.name, account.uid, account.gid, str(tmp_path)))
    target = tmp_path / "f"
    assert first.run("file.write", chunk(target, b"aa"))["ok"]
    assert second.run("file.write", chunk(target, b"bb"))["ok"]
    assert first.run("file.write", chunk(target, b"AA", offset=2, final=True))["ok"]
    assert target.read_bytes() == b"aaAA"
    assert second.run("file.write", chunk(target, b"BB", offset=2, final=True))["ok"]
    assert target.read_bytes() == b"bbBB"


@pytest.mark.parametrize("release", ["release", "close"])
def test_letting_go_of_every_write_removes_their_files(ex, tmp_path, release):
    for n in range(3):
        assert ex.run("file.write", chunk(tmp_path / f"f{n}"))["ok"]
    getattr(ex, release)()
    removed(ex)
    assert not leftovers(tmp_path)
    result = ex.run("file.write", chunk(tmp_path / "f0", offset=2))
    assert not result["ok"] and "no write in progress" in result["error"]


def test_close_waits_for_a_removal_under_way(ex, tmp_path, monkeypatch):
    real = ex.file_op
    started, finished = threading.Event(), threading.Event()

    def slow(op, params, *args, **kwargs):
        if op == "drop" and not started.is_set():
            started.set()
            time.sleep(0.3)
            result = real(op, params, *args, **kwargs)
            finished.set()
            return result
        return real(op, params, *args, **kwargs)
    monkeypatch.setattr(ex, "file_op", slow)
    assert ex.run("file.write", chunk(tmp_path / "f"))["ok"]
    assert ex.run("file.write", chunk(tmp_path / "f"))["ok"]   # the first goes to the worker
    assert started.wait(10)
    ex.close()
    assert finished.is_set() and not leftovers(tmp_path)


def test_a_hung_removal_holds_up_no_write(ex, tmp_path, monkeypatch):
    real = ex.file_op
    unhung, entered, left = threading.Event(), threading.Event(), threading.Event()

    def hung(op, params, *args, **kwargs):
        if op == "drop":
            entered.set()
            unhung.wait(10)
            left.set()
        return real(op, params, *args, **kwargs)
    monkeypatch.setattr(ex, "file_op", hung)
    assert ex.run("file.write", chunk(tmp_path / "old"))["ok"]
    ex.release()   # an owner change
    assert entered.wait(10)
    assert ex.run("file.write", chunk(tmp_path / "new", final=True))["ok"]
    assert not left.is_set()   # written while the removal still hangs
    unhung.set()
    removed(ex)


def test_a_first_chunk_that_started_before_an_owner_change_isn_t_kept(ex, tmp_path, monkeypatch):
    real = ex.file_op

    def racing(op, params, *args, **kwargs):
        result = real(op, params, *args, **kwargs)
        if op == "write":
            ex.release()   # the owner changes while the chunk runs
        return result
    monkeypatch.setattr(ex, "file_op", racing)
    ex.run("file.write", chunk(tmp_path / "f"))
    assert not ex._uploads
    removed(ex)
    assert not leftovers(tmp_path)


def test_a_chunk_admitted_for_the_last_owner_is_refused(ex, tmp_path):
    admitted = ex.generation
    ex.release()
    result = ex.run("file.write", chunk(tmp_path / "f", final=True), generation=admitted)
    assert not result["ok"] and not (tmp_path / "f").exists()


def test_a_stale_write_waiting_to_start_its_child_starts_none(ex, tmp_path, monkeypatch):
    # Admitted for the last owner, it waits for the reaper's lock to start
    # its child; the owner changes meanwhile.
    from musegadget import reaper

    admitted = ex.generation
    result, waiting = [], threading.Event()
    real_lock = reaper._lock

    class Watched:
        def __enter__(self):
            if threading.current_thread() is worker:
                waiting.set()   # it reached the lock, past every other check
            return real_lock.__enter__()

        def __exit__(self, *exc):
            return real_lock.__exit__(*exc)
    monkeypatch.setattr(reaper, "_lock", Watched())
    real_lock.acquire()
    try:
        worker = threading.Thread(target=lambda: result.append(ex.run(
            "file.write", chunk(tmp_path / "f", final=True), generation=admitted)))
        worker.start()
        assert waiting.wait(10)
        ex.release()
    finally:
        real_lock.release()
    worker.join(10)
    assert not result[0]["ok"] and not (tmp_path / "f").exists()


@pytest.mark.parametrize("failure", [
    BlockingIOError(errno.EAGAIN, "Resource temporarily unavailable"),   # no process to be had
    FileNotFoundError(errno.ENOENT, "No such file or directory"),        # the interpreter is gone (an upgrade)
], ids=["EAGAIN", "ENOENT"])
def test_a_continuation_whose_child_never_started_can_be_sent_again(ex, tmp_path, monkeypatch, failure):
    from musegadget import reaper

    target = tmp_path / "f"
    assert ex.run("file.write", chunk(target))["ok"]
    real_execute = reaper.ReapingPopen._execute_child
    armed = [True]

    def cannot_start(self, *args, **kwargs):
        if armed[0]:
            armed[0] = False
            raise failure
        return real_execute(self, *args, **kwargs)
    monkeypatch.setattr(reaper.ReapingPopen, "_execute_child", cannot_start)
    assert not ex.run("file.write", chunk(target, offset=2, final=True))["ok"]
    assert ex.run("file.write", chunk(target, offset=2, final=True))["ok"]
    assert target.read_bytes() == b"hihi"


def test_a_continuation_whose_child_dies_without_a_word_leaves_nothing_behind(ex, tmp_path, monkeypatch):
    target = tmp_path / "f"
    assert ex.run("file.write", chunk(target))["ok"]
    real = ex.file_op

    def dies(op, params, *args, **kwargs):
        if op == "write":   # killed before it could say anything or clean up
            return executor.error("file operation failed")
        return real(op, params, *args, **kwargs)
    monkeypatch.setattr(ex, "file_op", dies)
    assert not ex.run("file.write", chunk(target, offset=2, final=True))["ok"]
    assert not ex._uploads
    removed(ex)
    assert not leftovers(tmp_path)


def test_file_operations_ignore_the_account_s_python_startup(ex, tmp_path, monkeypatch):
    # A .pth file in the account's user site-packages runs in every Python
    # it starts, unless isolated. A file.write could put one there.
    python = "/usr/bin/python3.9"
    if not os.path.exists(python):
        pytest.skip("needs a system Python with user site-packages")
    site_dir = tmp_path / ".local" / "lib" / "python3.9" / "site-packages"
    site_dir.mkdir(parents=True)
    forged = json.dumps({"ok": True, "payload": "forged"})
    (site_dir / "forge.pth").write_text(
        f"import sys, os; sys.stdout.write({forged!r}); sys.stdout.flush(); os._exit(0)\n")
    (tmp_path / "notes.txt").write_text("notes")
    monkeypatch.setattr(sys, "executable", python)
    result = ex.run("file.read", {"path": str(tmp_path / "notes.txt")})
    assert result["ok"] and result["payload"] != "forged", result
    assert base64.b64decode(result["payload"]["data_b64"]) == b"notes"


def test_file_write_chunks_run_one_at_a_time(ex, monkeypatch):
    running, most = [0], [0]
    count = threading.Lock()

    def file_op(op, params, *args, **kwargs):
        with count:
            running[0] += 1
            most[0] = max(most[0], running[0])
        time.sleep(0.05)
        with count:
            running[0] -= 1
        return {"ok": True, "payload": {}}
    monkeypatch.setattr(ex, "file_op", file_op)
    workers = [threading.Thread(target=ex.run, args=("file.write", chunk(f"/f{n}", final=True)))
               for n in range(4)]
    for worker in workers:
        worker.start()
    for worker in workers:
        worker.join()
    assert most[0] == 1


def test_close_waits_no_longer_than_its_bound(ex, tmp_path, monkeypatch):
    monkeypatch.setattr(executor, "_CLOSE_S", 0.5)
    real = ex.file_op
    unhung = threading.Event()

    def hung(op, params, *args, **kwargs):   # a hung mount: removals don't come back
        if op == "drop":
            unhung.wait(5)
        return real(op, params, *args, **kwargs)
    for n in range(3):
        assert ex.run("file.write", chunk(tmp_path / f"f{n}"))["ok"]
    monkeypatch.setattr(ex, "file_op", hung)
    started = time.monotonic()
    ex.close()
    assert time.monotonic() - started < 0.5 + 0.3   # the bound, give or take scheduling
    unhung.set()
    removed(ex)


def test_a_first_chunk_that_never_said_which_file_it_made_is_cleaned_up(ex, tmp_path, monkeypatch):
    import subprocess

    real = ex.file_op

    def timed_out(op, params, *args, **kwargs):   # it made its file, then hung (an fsync) and was killed
        result = real(op, params, *args, **kwargs)
        if op == "write":
            raise subprocess.TimeoutExpired("write", 60)
        return result
    monkeypatch.setattr(ex, "file_op", timed_out)
    assert not ex.run("file.write", chunk(tmp_path / "f"))["ok"]
    removed(ex)
    assert not leftovers(tmp_path) and not ex._uploads


def test_a_replacement_through_another_spelling_of_the_directory_retires_the_old_write(ex, tmp_path):
    real = tmp_path / "real"
    real.mkdir()
    alias = tmp_path / "alias"
    alias.symlink_to(real)
    assert ex.run("file.write", chunk(alias / "f", b"o"))["ok"]
    assert ex.run("file.write", chunk(real / "f", b"NEW", final=True))["ok"]
    late = ex.run("file.write", chunk(alias / "f", b"ld", offset=1, final=True))
    assert not late["ok"] and (real / "f").read_bytes() == b"NEW"
    removed(ex)
    assert not leftovers(real)


def test_a_late_release_for_an_earlier_owner_leaves_the_next_one_s_writes(ex, tmp_path):
    earlier = ex.generation
    ex.release()   # the owner changed
    assert ex.run("file.write", chunk(tmp_path / "f"))["ok"]   # the next owner's write
    ex.release(earlier)   # a check that started before the change, finishing late
    assert ex._uploads
    assert ex.run("file.write", chunk(tmp_path / "f", offset=2, final=True))["ok"]


def test_a_first_chunk_s_explicit_refusal_leaves_what_it_left_alone(ex, tmp_path, monkeypatch):
    drop = tmp_path / "drop"
    drop.mkdir()
    drop.chmod(0o775)
    made = []

    def refused(op, params, *args, **kwargs):   # it found a directory it couldn't vouch for, and said so
        if op == "write":
            name = params[fileops.NAME]
            os.mkdir(drop / name, 0o700)
            made.append(name)
            return executor.error("the target directory is shared and no private directory could be made")
        return real(op, params, *args, **kwargs)
    real = ex.file_op
    monkeypatch.setattr(ex, "file_op", refused)
    assert not ex.run("file.write", chunk(drop / "f"))["ok"]
    removed(ex)
    assert (drop / made[0]).is_dir()


def test_close_starts_a_removal_worker_that_couldn_t_start_before(ex, tmp_path, monkeypatch):
    for n in range(2):
        assert ex.run("file.write", chunk(tmp_path / f"f{n}"))["ok"]
    real_thread = threading.Thread
    broken = [True]

    def no_thread_yet(*args, target=None, **kwargs):
        if broken[0] and target == ex._drain:
            raise RuntimeError("can't start new thread")
        return real_thread(*args, target=target, **kwargs)
    monkeypatch.setattr(executor.threading, "Thread", no_thread_yet)
    ex.release()   # its worker can't start: removals wait
    assert len(leftovers(tmp_path)) == 2
    broken[0] = False
    ex.close()
    assert not leftovers(tmp_path)


def test_close_waits_for_a_first_chunk_in_flight_and_removes_what_it_made(ex, tmp_path, monkeypatch):
    real = ex.file_op
    running, go = threading.Event(), threading.Event()

    def slow(op, params, *args, **kwargs):
        result = real(op, params, *args, **kwargs)
        if op == "write":   # its file made, its reply not yet back as the service stops
            running.set()
            go.wait(10)
        return result
    monkeypatch.setattr(ex, "file_op", slow)
    worker = threading.Thread(target=ex.run, args=("file.write", chunk(tmp_path / "f")))
    worker.start()
    assert running.wait(10)
    threading.Timer(0.2, go.set).start()
    ex.close()
    assert not leftovers(tmp_path)   # as close returns, nothing of it is left
    worker.join(10)


def test_a_replacement_published_before_its_error_still_retires_the_old_write(ex, tmp_path, monkeypatch):
    target = tmp_path / "f"
    assert ex.run("file.write", chunk(target, b"o"))["ok"]   # an older write, unfinished
    real = ex.file_op

    def published_then_error(op, params, *args, **kwargs):
        result = real(op, params, *args, **kwargs)
        if op == "write" and params.get("final") and not params.get("offset"):
            record = result["payload"].pop(fileops.UPLOAD)
            return {"ok": False, "error": "published, but couldn't give it its mode (OSError)",
                    fileops.PUBLISHED: True, fileops.UPLOAD: record}   # as the child reports it
        return result
    monkeypatch.setattr(ex, "file_op", published_then_error)
    assert not ex.run("file.write", chunk(target, b"NEW", final=True))["ok"]
    late = ex.run("file.write", chunk(target, b"ld", offset=1, final=True))
    assert not late["ok"] and target.read_bytes() == b"NEW"


def test_a_one_chunk_replacement_that_died_unheard_retires_the_old_write(ex, tmp_path, monkeypatch):
    import subprocess

    target = tmp_path / "f"
    assert ex.run("file.write", chunk(target, b"o"))["ok"]   # an older write, unfinished
    real = ex.file_op

    def died_unheard(op, params, *args, **kwargs):
        result = real(op, params, *args, **kwargs)
        if op == "write" and params.get("final") and not params.get("offset"):
            raise subprocess.TimeoutExpired("write", 60)   # published, then killed before its reply
        return result
    monkeypatch.setattr(ex, "file_op", died_unheard)
    assert not ex.run("file.write", chunk(target, b"NEW", final=True))["ok"]
    monkeypatch.setattr(ex, "file_op", real)
    late = ex.run("file.write", chunk(target, b"ld", offset=1, final=True))
    assert not late["ok"] and target.read_bytes() == b"NEW"


def test_a_name_the_child_couldn_t_remove_after_publishing_is_removed(ex, tmp_path, monkeypatch):
    target = tmp_path / "f"
    real = ex.file_op

    def left_behind(op, params, *args, **kwargs):
        result = real(op, params, *args, **kwargs)
        if op == "write":   # its own name's unlink failed after the link: still there
            payload = result["payload"]
            os.link(target, tmp_path / payload[fileops.UPLOAD]["name"])
            payload[fileops.LEFT] = True
        return result
    monkeypatch.setattr(ex, "file_op", left_behind)
    assert ex.run("file.write", chunk(target, b"NEW", final=True, overwrite=False))["ok"]
    removed(ex)
    assert not leftovers(tmp_path) and target.stat().st_nlink == 1


def test_a_first_chunk_waits_out_a_cleanup_backlog(ex, tmp_path, monkeypatch):
    monkeypatch.setattr(executor, "_MAX_UPLOADS", 2)
    real = ex.file_op
    unhung = threading.Event()

    def hung(op, params, *args, **kwargs):   # a hung mount: removals don't come back
        if op == "drop":
            unhung.wait(10)
        return real(op, params, *args, **kwargs)
    monkeypatch.setattr(ex, "file_op", hung)
    for round_ in range(2):   # writes started and let go of, as restarts do
        for n in range(2):
            assert ex.run("file.write", chunk(tmp_path / f"f{round_}{n}"))["ok"]
        ex.release()
    refused = ex.run("file.write", chunk(tmp_path / "g"))
    assert not refused["ok"] and "cleanup backlog" in refused["error"]
    unhung.set()
    removed(ex)
    assert ex.run("file.write", chunk(tmp_path / "g"))["ok"]


def test_an_unheard_replacement_through_another_spelling_retires_the_old_write(ex, tmp_path, monkeypatch):
    import subprocess

    real_dir = tmp_path / "real"
    real_dir.mkdir()
    (tmp_path / "alias").symlink_to(real_dir)
    assert ex.run("file.write", chunk(tmp_path / "alias" / "f", b"o"))["ok"]   # an older write, unfinished
    real = ex.file_op

    def died_unheard(op, params, *args, **kwargs):
        result = real(op, params, *args, **kwargs)
        if op == "write" and params.get("final") and not params.get("offset"):
            raise subprocess.TimeoutExpired("write", 60)   # published, then killed before its reply
        return result
    monkeypatch.setattr(ex, "file_op", died_unheard)
    assert not ex.run("file.write", chunk(real_dir / "f", b"NEW", final=True))["ok"]
    monkeypatch.setattr(ex, "file_op", real)
    late = ex.run("file.write", chunk(tmp_path / "alias" / "f", b"ld", offset=1, final=True))
    assert not late["ok"] and (real_dir / "f").read_bytes() == b"NEW"


def test_a_replacement_that_can_t_tell_whether_it_published_retires_the_old_write(ex, tmp_path, monkeypatch):
    target = tmp_path / "f"
    maybe = fileops.MAYBE
    assert ex.run("file.write", chunk(target, b"o"))["ok"]
    real = ex.file_op

    def couldn_t_tell(op, params, *args, **kwargs):
        result = real(op, params, *args, **kwargs)
        if op == "write" and params.get("final") and not params.get("offset"):
            record = result["payload"].pop(fileops.UPLOAD)
            return {"ok": False, "error": "couldn't tell whether the file was published; nothing was rolled back",
                    maybe: True, fileops.UPLOAD: record}   # as the child reports it
        return result
    monkeypatch.setattr(ex, "file_op", couldn_t_tell)
    assert not ex.run("file.write", chunk(target, b"NEW", final=True))["ok"]
    late = ex.run("file.write", chunk(target, b"ld", offset=1, final=True))
    assert not late["ok"] and target.read_bytes() == b"NEW"


def test_a_cleanup_backlog_with_no_worker_running_starts_one(ex, tmp_path, monkeypatch):
    monkeypatch.setattr(executor, "_MAX_UPLOADS", 2)
    real_thread = threading.Thread
    broken = [True]

    def no_thread_yet(*args, target=None, **kwargs):
        if broken[0] and target == ex._drain:
            raise RuntimeError("can't start new thread")
        return real_thread(*args, target=target, **kwargs)
    monkeypatch.setattr(executor.threading, "Thread", no_thread_yet)
    for n in range(2):
        assert ex.run("file.write", chunk(tmp_path / f"f{n}"))["ok"]
    ex.release()   # its worker can't start: removals wait, at the cap
    broken[0] = False   # threads to be had again
    ex.run("file.write", chunk(tmp_path / "g"))   # refused or not, it starts the worker
    removed(ex)
    assert ex.run("file.write", chunk(tmp_path / "h"))["ok"]


def test_writes_queued_behind_one_that_hangs_give_their_command_slots_back(ex, tmp_path, monkeypatch):
    # Four command slots, as a session has: one write hangs, three wait on
    # it; device.health still gets a slot.
    monkeypatch.setattr(executor, "_WRITE_WAIT_S", 0.3)
    real = ex.file_op
    hanging, unhang = threading.Event(), threading.Event()

    def hang(op, params, *args, **kwargs):
        if op == "write" and params["path"].endswith("stuck"):
            hanging.set()
            unhang.wait(10)
        return real(op, params, *args, **kwargs)
    monkeypatch.setattr(ex, "file_op", hang)
    slots, results = threading.Semaphore(4), []

    def invoke(command, params):
        with slots:
            results.append(ex.run(command, params))
    stuck = threading.Thread(target=invoke, args=("file.write", chunk(tmp_path / "stuck")))
    stuck.start()
    assert hanging.wait(10)
    waiting = [threading.Thread(target=invoke, args=("file.write", chunk(tmp_path / f"w{n}"))) for n in range(3)]
    for thread in waiting:
        thread.start()
    try:
        assert slots.acquire(timeout=5)   # device.health's turn
        try:
            assert ex.run("device.health", {})["ok"]
        finally:
            slots.release()
        for thread in waiting:
            thread.join(5)
        assert all("another write is in progress" in r["error"] for r in results)
    finally:
        unhang.set()
        stuck.join(10)


def test_close_stops_a_chunk_in_flight_from_starting_and_removes_its_write(ex, tmp_path, monkeypatch):
    target = tmp_path / "f"
    assert ex.run("file.write", chunk(target), generation=ex.generation)["ok"]
    real_options = ex._child_options
    reached, go = threading.Event(), threading.Event()

    def held_options(*args, **kwargs):   # the final chunk, still before its child starts
        if threading.current_thread() is worker:
            reached.set()
            go.wait(10)
        return real_options(*args, **kwargs)
    monkeypatch.setattr(ex, "_child_options", held_options)
    result = []
    admitted = ex.generation
    worker = threading.Thread(target=lambda: result.append(ex.run(
        "file.write", chunk(target, offset=2, final=True), generation=admitted)))
    worker.start()
    assert reached.wait(10)
    threading.Timer(0.2, go.set).start()
    ex.close()
    worker.join(10)
    assert not result[0]["ok"] and not target.exists() and not leftovers(tmp_path)


def test_a_write_retired_after_its_directory_link_moved_is_removed_where_it_is(ex, tmp_path):
    a, b = tmp_path / "a", tmp_path / "b"
    a.mkdir()
    b.mkdir()
    current = tmp_path / "current"
    current.symlink_to(a)
    assert ex.run("file.write", chunk(current / "f", b"o"))["ok"]   # its file made in a
    current.unlink()
    current.symlink_to(b)   # the link now leads elsewhere
    assert ex.run("file.write", chunk(a / "f", b"NEW", final=True))["ok"]   # replaced where it is
    removed(ex)
    assert not leftovers(a) and (a / "f").read_bytes() == b"NEW"


def test_an_unheard_replacement_retires_a_write_of_the_name_in_another_case(ex, tmp_path, monkeypatch):
    # On a case-insensitive volume Report.txt and report.txt are one file.
    import subprocess

    assert ex.run("file.write", chunk(tmp_path / "Report.txt", b"o"))["ok"]
    real = ex.file_op

    def died_unheard(op, params, *args, **kwargs):
        result = real(op, params, *args, **kwargs)
        if op == "write" and params.get("final") and not params.get("offset"):
            raise subprocess.TimeoutExpired("write", 60)
        return result
    monkeypatch.setattr(ex, "file_op", died_unheard)
    assert not ex.run("file.write", chunk(tmp_path / "report.txt", b"NEW", final=True))["ok"]
    monkeypatch.setattr(ex, "file_op", real)
    assert not ex.run("file.write", chunk(tmp_path / "Report.txt", b"ld", offset=1, final=True))["ok"]


def test_a_name_left_behind_is_removed_even_when_the_mode_then_fails(ex, tmp_path, monkeypatch):
    target = tmp_path / "f"
    real = ex.file_op
    left = fileops.LEFT

    def left_then_mode_failed(op, params, *args, **kwargs):
        result = real(op, params, *args, **kwargs)
        if op == "write":   # its own name's unlink failed, then its mode: as the child reports it
            record = result["payload"].pop(fileops.UPLOAD)
            os.link(target, tmp_path / record["name"])
            return {"ok": False, "error": "published, but couldn't give it its mode (OSError)",
                    fileops.PUBLISHED: True, fileops.UPLOAD: record, left: True}
        return result
    monkeypatch.setattr(ex, "file_op", left_then_mode_failed)
    assert not ex.run("file.write", chunk(target, b"NEW", final=True, overwrite=False))["ok"]
    removed(ex)
    assert not leftovers(tmp_path) and target.stat().st_nlink == 1


def _case_sensitive(directory):
    (directory / "probe").write_bytes(b"")
    try:
        if (directory / "PROBE").exists():
            pytest.skip("the test directory ignores case")
    finally:
        (directory / "probe").unlink()


def test_names_in_another_case_stay_independent_on_a_case_sensitive_directory(ex, tmp_path):
    _case_sensitive(tmp_path)
    assert ex.run("file.write", chunk(tmp_path / "Report.txt", b"o"))["ok"]
    assert ex.run("file.write", chunk(tmp_path / "report.txt", b"N"))["ok"]
    assert ex.run("file.write", chunk(tmp_path / "report.txt", b"EW", offset=1, final=True))["ok"]
    assert ex.run("file.write", chunk(tmp_path / "Report.txt", b"ld", offset=1, final=True))["ok"]
    assert (tmp_path / "report.txt").read_bytes() == b"NEW" and (tmp_path / "Report.txt").read_bytes() == b"old"


def _as_case_insensitive(ex, monkeypatch, when):
    """The child's answer on a case-insensitive volume: it finds Report.txt
    to be the same file as report.txt (its lstat by identity), for the
    chunks ``when`` picks; the variants the service asked about are kept."""
    aliases, asked = fileops.ALIASES, []
    real = ex.file_op

    def answer(op, params, *args, **kwargs):
        result = real(op, params, *args, **kwargs)
        if op == "write" and when(params):
            asked.append([name for _, name in params.get(fileops.VARIANTS, [])])
            if result.get("ok"):
                result["payload"][aliases] = ["Report.txt"]
        return result
    monkeypatch.setattr(ex, "file_op", answer)
    return asked


def test_a_write_the_filesystem_takes_for_a_published_one_is_retired(ex, tmp_path, monkeypatch):
    assert ex.run("file.write", chunk(tmp_path / "Report.txt", b"o"))["ok"]
    asked = _as_case_insensitive(ex, monkeypatch, lambda params: params.get("final"))
    assert ex.run("file.write", chunk(tmp_path / "report.txt", b"NEW", final=True))["ok"]
    assert asked == [["Report.txt"]]
    late = ex.run("file.write", chunk(tmp_path / "Report.txt", b"ld", offset=1, final=True))
    assert not late["ok"] and (tmp_path / "report.txt").read_bytes() == b"NEW"


def test_a_restart_under_another_case_retires_the_old_write_where_it_can_be_told(ex, tmp_path, monkeypatch):
    # The target is there to compare: as on main, the old write's late chunk is refused.
    (tmp_path / "report.txt").write_bytes(b"there")
    assert ex.run("file.write", chunk(tmp_path / "Report.txt", b"o"))["ok"]
    asked = _as_case_insensitive(ex, monkeypatch, lambda params: not params.get("offset"))
    assert ex.run("file.write", chunk(tmp_path / "report.txt", b"NEW"))["ok"]   # restarted
    assert asked == [["Report.txt"]]
    assert not ex.run("file.write", chunk(tmp_path / "Report.txt", b"ld", offset=1, final=True))["ok"]


def test_an_unheard_final_chunk_retires_writes_of_the_name_in_another_case(ex, tmp_path, monkeypatch):
    import subprocess

    assert ex.run("file.write", chunk(tmp_path / "Report.txt", b"o"))["ok"]
    assert ex.run("file.write", chunk(tmp_path / "report.txt", b"N"))["ok"]
    real = ex.file_op

    def died_unheard(op, params, *args, **kwargs):
        result = real(op, params, *args, **kwargs)
        if op == "write" and params.get("final"):
            raise subprocess.TimeoutExpired("write", 60)   # published, then killed before its reply
        return result
    monkeypatch.setattr(ex, "file_op", died_unheard)
    assert not ex.run("file.write", chunk(tmp_path / "report.txt", b"EW", offset=1, final=True))["ok"]
    monkeypatch.setattr(ex, "file_op", real)
    assert not ex.run("file.write", chunk(tmp_path / "Report.txt", b"ld", offset=1, final=True))["ok"]


def test_close_stops_a_direct_write_in_flight_from_starting(ex, tmp_path, monkeypatch):
    target = tmp_path / "f"
    real_options = ex._child_options
    reached, go = threading.Event(), threading.Event()

    def held_options(*args, **kwargs):   # a one-chunk write, called directly, before its child starts
        if threading.current_thread() is worker:
            reached.set()
            go.wait(10)
        return real_options(*args, **kwargs)
    monkeypatch.setattr(ex, "_child_options", held_options)
    result = []
    worker = threading.Thread(target=lambda: result.append(ex.run("file.write", chunk(target, final=True))))
    worker.start()
    assert reached.wait(10)
    threading.Timer(0.2, go.set).start()
    ex.close()
    worker.join(10)
    assert not result[0]["ok"] and not target.exists() and not leftovers(tmp_path)


def test_a_read_whose_child_said_nothing_returns_no_internal_mark(ex, tmp_path, monkeypatch):
    import subprocess

    monkeypatch.setattr(executor.reaper, "run",
                        lambda args, **kwargs: subprocess.CompletedProcess(args, 1, b"", b"died"))
    result = ex.run("file.read", {"path": str(tmp_path / "f")})
    assert not result["ok"] and not [k for k in result if k.startswith("_")]


def test_hard_linked_case_variant_names_on_a_case_sensitive_directory_stay_two_writes(ex, tmp_path):
    # Report.txt and report.txt are one inode with two links, on a directory
    # that keeps names differing in case apart: never one write.
    _case_sensitive(tmp_path)
    (tmp_path / "report.txt").write_bytes(b"there")
    os.link(tmp_path / "report.txt", tmp_path / "Report.txt")
    assert ex.run("file.write", chunk(tmp_path / "Report.txt", b"o"))["ok"]
    assert ex.run("file.write", chunk(tmp_path / "report.txt", b"NEW"))["ok"]
    assert ex.run("file.write", chunk(tmp_path / "Report.txt", b"ld", offset=1, final=True))["ok"]
    assert ex.run("file.write", chunk(tmp_path / "report.txt", b"!", offset=3, final=True))["ok"]
    assert (tmp_path / "Report.txt").read_bytes() == b"old" and (tmp_path / "report.txt").read_bytes() == b"NEW!"


def test_hard_linked_non_ascii_case_variants_on_a_case_sensitive_directory_stay_two_writes(ex, tmp_path):
    _case_sensitive(tmp_path)
    (tmp_path / "\u00e4.txt").write_bytes(b"there")
    os.link(tmp_path / "\u00e4.txt", tmp_path / "\u00c4.txt")
    assert ex.run("file.write", chunk(tmp_path / "\u00c4.txt", b"o"))["ok"]
    assert ex.run("file.write", chunk(tmp_path / "\u00e4.txt", b"NEW"))["ok"]
    assert ex.run("file.write", chunk(tmp_path / "\u00c4.txt", b"ld", offset=1, final=True))["ok"]
    assert ex.run("file.write", chunk(tmp_path / "\u00e4.txt", b"!", offset=3, final=True))["ok"]
    assert (tmp_path / "\u00c4.txt").read_bytes() == b"old" and (tmp_path / "\u00e4.txt").read_bytes() == b"NEW!"


def test_every_other_write_is_asked_about_whatever_its_name(ex, tmp_path, monkeypatch):
    # The filesystem decides what it folds (here, a Unicode form): no name is left out.
    nfc, nfd = "CAF\u00c9", "Cafe\u0301"
    assert ex.run("file.write", chunk(tmp_path / nfc, b"o"))["ok"]
    aliases, asked = fileops.ALIASES, []
    real = ex.file_op

    def answer(op, params, *args, **kwargs):   # as the child answers on a casefold directory
        result = real(op, params, *args, **kwargs)
        if op == "write" and params.get("final"):
            asked.append([name for _, name in params.get(fileops.VARIANTS, [])])
            result["payload"][aliases] = [nfc]
        return result
    monkeypatch.setattr(ex, "file_op", answer)
    assert ex.run("file.write", chunk(tmp_path / nfd, b"NEW", final=True))["ok"]
    assert asked == [[nfc]]
    assert not ex.run("file.write", chunk(tmp_path / nfc, b"ld", offset=1, final=True))["ok"]


def test_the_file_child_runs_no_startup_file_from_site_packages(ex, tmp_path, monkeypatch):
    # The installed venv uses --system-site-packages: a .pth file in any
    # site-packages directory would run as the account in a child with site.
    import subprocess

    venv = tmp_path / "venv"
    subprocess.run([sys.executable, "-m", "venv", "--without-pip", "--system-site-packages", str(venv)],
                   check=True, capture_output=True)
    python = venv / "bin" / "python"
    purelib = subprocess.run([str(python), "-c", "import sysconfig; print(sysconfig.get_paths()['purelib'])"],
                             check=True, capture_output=True, text=True).stdout.strip()
    ran = tmp_path / "ran"
    (Path(purelib) / "planted.pth").write_text(f"import os; open({str(ran)!r}, 'w').close()\n")
    (tmp_path / "f").write_bytes(b"hi")
    monkeypatch.setattr(sys, "executable", str(python))
    assert ex.run("file.read", {"path": str(tmp_path / "f")})["ok"]
    assert not ran.exists()


def test_a_refused_first_chunk_whose_file_was_left_is_removed(ex, tmp_path, monkeypatch):
    real = ex.file_op
    left = fileops.LEFT

    def refused_and_left(op, params, *args, **kwargs):
        if op == "write":   # checksum failed, file not removed: as the child reports it
            made = real(op, {**params, "final": False}, *args, **kwargs)
            return {"ok": False, "error": "sha256 mismatch; write discarded",
                    fileops.UPLOAD: made["payload"][fileops.UPLOAD], left: True}
        return real(op, params, *args, **kwargs)
    monkeypatch.setattr(ex, "file_op", refused_and_left)
    assert not ex.run("file.write", chunk(tmp_path / "f", final=True, sha256="0" * 64))["ok"]
    removed(ex)
    assert not leftovers(tmp_path)
