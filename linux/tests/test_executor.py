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
import socket
import stat
import sys
import threading
import types
import time
from types import SimpleNamespace

import pytest

from musegadget import executor, fileops
from musegadget.executor import Account, Executor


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
    first = ex.run("file.write", {"path": str(target), "data_b64": "aGk="})
    assert first["ok"] and set(first["payload"]) == {"path", "received", "complete"}   # the service keeps the rest
    [directory] = [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]
    assert stat.S_IMODE(directory.lstat().st_mode) == 0o700
    assert stat.S_IMODE((directory / "partial").lstat().st_mode) == 0o600
    result = ex.run("file.write", {"path": str(target), "data_b64": "aGk=", "offset": 2, "final": True})
    assert result["ok"], result
    umask = os.umask(0)
    os.umask(umask)
    assert stat.S_IMODE(target.stat().st_mode) == 0o644 & ~umask
    assert not directory.exists()


def test_muse_cannot_name_the_partial_file_itself(ex, tmp_path):
    # Only the service's record of a write's first chunk opens its later
    # ones; the same field in Muse's request counts for nothing.
    target = tmp_path / "f"
    first = fileops.write({"path": str(target), "data_b64": "aGk="})   # not through this service
    [name] = [p.name for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]
    result = ex.run("file.write", {"path": str(target), "data_b64": "aGk=", "offset": 2, "final": True,
                                   fileops.UPLOAD: {"parent": 0, "dir": 0, "file": 1, "name": name,
                                                    "tail": "f"},
                                   fileops.KEEP_SOCKET: 1})
    assert not result["ok"] and "no write in progress" in result["error"]
    assert not target.exists()


def test_failed_final_chunks_do_not_push_out_a_write_in_progress(ex, tmp_path, monkeypatch):
    monkeypatch.setattr(executor, "_MAX_UPLOADS", 3)
    live = str(tmp_path / "live")
    assert ex.run("file.write", {"path": live, "data_b64": "aGk="})["ok"]
    for n in range(5):   # each started, then discarded on a bad checksum
        other = str(tmp_path / f"other{n}")
        assert ex.run("file.write", {"path": other, "data_b64": "aGk="})["ok"]
        assert not ex.run("file.write", {"path": other, "data_b64": "aGk=", "offset": 2,
                                         "final": True, "sha256": "00"})["ok"]
    done = ex.run("file.write", {"path": live, "data_b64": "aGk=", "offset": 2, "final": True})
    assert done["ok"], done
    assert (tmp_path / "live").read_bytes() == b"hihi"


def test_a_final_chunk_at_the_wrong_offset_can_be_sent_again(ex, tmp_path):
    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    wrong = ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 3, "final": True})
    assert not wrong["ok"] and "expected offset 2" in wrong["error"]
    right = ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 2, "final": True})
    assert right["ok"], right
    assert (tmp_path / "f").read_bytes() == b"hihi"


@pytest.mark.skipif(not os.path.isdir("/proc/self/fd"), reason="counts descriptors through /proc")
def test_an_offset_of_text_zero_starts_a_write_and_holds_one_file(ex, tmp_path):
    target = str(tmp_path / "f")
    before = len(os.listdir("/proc/self/fd"))
    assert ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 0})["ok"]
    assert ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": "0"})["ok"]
    _removals_done(ex)
    assert len(os.listdir("/proc/self/fd")) == before + 3   # the second's directories and file, not both
    done = ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 2, "final": True})
    assert done["ok"], done
    assert (tmp_path / "f").read_bytes() == b"hihi"
    assert len(os.listdir("/proc/self/fd")) == before


def test_two_executors_keep_their_own_writes(tmp_path):
    account = Account.current()
    first = Executor(Account(account.name, account.uid, account.gid, str(tmp_path)))
    second = Executor(Account(account.name, account.uid, account.gid, str(tmp_path)))
    target = str(tmp_path / "f")
    assert first.run("file.write", {"path": target, "data_b64": base64.b64encode(b"aa").decode()})["ok"]
    assert second.run("file.write", {"path": target, "data_b64": base64.b64encode(b"bb").decode()})["ok"]
    done = first.run("file.write", {"path": target, "data_b64": base64.b64encode(b"AA").decode(),
                                    "offset": 2, "final": True})
    assert done["ok"], done
    assert (tmp_path / "f").read_bytes() == b"aaAA"
    second.run("file.write", {"path": target, "data_b64": base64.b64encode(b"BB").decode(),
                              "offset": 2, "final": True})
    assert (tmp_path / "f").read_bytes() == b"bbBB"


def test_a_write_pushed_out_by_newer_ones_leaves_nothing_behind(ex, tmp_path, monkeypatch):
    monkeypatch.setattr(executor, "_MAX_UPLOADS", 2)
    for n in range(4):
        assert ex.run("file.write", {"path": str(tmp_path / f"f{n}"), "data_b64": "aGk="})["ok"]
    _removals_done(ex)
    assert len([p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]) == 2


@pytest.mark.skipif(not os.path.isdir("/proc/self/fd"), reason="counts descriptors through /proc")
@pytest.mark.parametrize("release", ["close", "drop"])
def test_releasing_an_executor_lets_go_of_its_writes(tmp_path, release):
    import gc

    account = Account.current()
    gc.collect()   # earlier tests' garbage, so only this test's descriptors count
    before = len(os.listdir("/proc/self/fd"))
    ex = Executor(Account(account.name, account.uid, account.gid, str(tmp_path)))
    for n in range(2):
        assert ex.run("file.write", {"path": str(tmp_path / f"f{n}"), "data_b64": "aGk="})["ok"]
    assert len(os.listdir("/proc/self/fd")) == before + 6
    if release == "close":
        ex.close()
    else:
        del ex
        gc.collect()
    assert len(os.listdir("/proc/self/fd")) == before
    assert not [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]


@pytest.mark.skipif(not os.path.isdir("/proc/self/fd"), reason="counts descriptors through /proc")
def test_a_low_descriptor_limit_still_lets_writes_finish(ex, tmp_path):
    import resource

    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    if len(os.listdir("/proc/self/fd")) > 24:
        pytest.skip("too many descriptors already open for a limit of 64")
    resource.setrlimit(resource.RLIMIT_NOFILE, (64, hard))
    try:
        def sent(chunk):   # as Muse does: a chunk refused for now is sent again
            result = ex.run("file.write", chunk)
            for _ in range(20):
                if result["ok"] or "send the chunk again" not in result["error"]:
                    break
                _removals_done(ex)   # older writes went, in the background: room now
                result = ex.run("file.write", chunk)
            return result

        for n in range(20):
            started = sent({"path": str(tmp_path / f"f{n}"), "data_b64": "aGk="})
            assert started["ok"], (n, started)
        done = sent({"path": str(tmp_path / "f19"), "data_b64": "aGk=", "offset": 2, "final": True})
        assert done["ok"], done
        assert (tmp_path / "f19").read_bytes() == b"hihi"
        held = [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]
        assert len(held) <= 64 // 2 // 3
    finally:
        ex.close()
        resource.setrlimit(resource.RLIMIT_NOFILE, (soft, hard))


def test_a_write_whose_descriptors_never_came_back_is_not_acknowledged(ex, tmp_path, monkeypatch):
    # The service didn't get the write's descriptors (cut short, out of
    # descriptors): the write is an error and its child removes it, so
    # retries leave nothing behind.
    def lost(message, fds, flags):
        for fd in fds:
            os.close(fd)
        return None
    monkeypatch.setattr(executor, "_handoff", lost)
    for _ in range(3):
        result = ex.run("file.write", {"path": str(tmp_path / "f"), "data_b64": "aGk="})
        assert not result["ok"] and "start again" in result["error"]
    assert not [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]


@pytest.mark.parametrize("how", ["raised", "returned"])
def test_a_chunk_that_fails_after_its_handoff_leaves_nothing_behind(ex, tmp_path, monkeypatch, how):
    # Stopped after the service took the write's descriptors (the 60 s
    # timeout while it removed the write it replaced; reaper.run raises):
    # the new write and its descriptors are discarded.
    import gc
    import subprocess

    real = ex._file_op

    def stopped(op, params, pass_fds=(), **kwargs):
        result = real(op, params, pass_fds, **kwargs)
        if op != "write":
            return result
        if how == "raised":
            raise subprocess.TimeoutExpired("fileops", 60)
        return executor.error("file operation timed out")
    monkeypatch.setattr(ex, "_file_op", stopped)
    gc.collect()
    before = len(os.listdir("/proc/self/fd")) if os.path.isdir("/proc/self/fd") else None
    assert not ex.run("file.write", {"path": str(tmp_path / "f"), "data_b64": "aGk="})["ok"]
    assert not [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]
    if before is not None:
        assert len(os.listdir("/proc/self/fd")) == before


def test_a_replacement_stopped_after_its_handoff_leaves_the_old_write_to_go_on(ex, tmp_path, monkeypatch):
    import subprocess

    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    real = ex._file_op

    def stopped(op, params, pass_fds=(), **kwargs):
        result = real(op, params, pass_fds, **kwargs)
        if op == "write" and not params.get("offset"):
            raise subprocess.TimeoutExpired("fileops", 60)
        return result
    monkeypatch.setattr(ex, "_file_op", stopped)
    assert not ex.run("file.write", {"path": target, "data_b64": "eW8="})["ok"]
    monkeypatch.setattr(ex, "_file_op", real)
    done = ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 2, "final": True})
    assert done["ok"], done
    assert (tmp_path / "f").read_bytes() == b"hihi"
    assert not [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]


def test_a_failed_handoff_leaves_the_write_in_progress(ex, tmp_path, monkeypatch):
    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    real = executor._handoff
    monkeypatch.setattr(executor, "_handoff",
                        lambda message, fds, flags: real(message, fds, flags | socket.MSG_CTRUNC))
    assert not ex.run("file.write", {"path": target, "data_b64": "eW8="})["ok"]
    monkeypatch.setattr(executor, "_handoff", real)
    assert ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 2, "final": True})["ok"]
    assert (tmp_path / "f").read_bytes() == b"hihi"


def test_a_failed_cleanup_is_logged_and_tried_again(ex, tmp_path, monkeypatch, caplog):
    assert ex.run("file.write", {"path": str(tmp_path / "f"), "data_b64": "aGk="})["ok"]
    real = ex._file_op

    def failing(op, params, pass_fds=(), **kwargs):
        if op == "drop":
            raise OSError(errno.EMFILE, "Too many open files")
        return real(op, params, pass_fds, **kwargs)
    monkeypatch.setattr(ex, "_file_op", failing)
    ex.close()   # doesn't raise
    assert "couldn't remove" in caplog.text
    assert [p.name for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]
    monkeypatch.setattr(ex, "_file_op", real)
    ex.close()
    assert not [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]


def test_a_removal_that_reports_failure_is_tried_again(ex, tmp_path, monkeypatch, caplog):
    # A read-only remount: the cleanup child runs but can't remove anything.
    assert ex.run("file.write", {"path": str(tmp_path / "f"), "data_b64": "aGk="})["ok"]
    real = ex._file_op

    def read_only(op, params, pass_fds=(), **kwargs):
        if op == "drop":
            return executor.error("couldn't remove the write's directory")
        return real(op, params, pass_fds, **kwargs)
    monkeypatch.setattr(ex, "_file_op", read_only)
    ex.close()
    assert "couldn't remove" in caplog.text
    assert [p.name for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]
    monkeypatch.setattr(ex, "_file_op", real)   # writable again
    ex.close()
    assert not [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]


def test_an_nfs_removal_lets_go_of_the_file_and_retries_only_the_directory(ex, tmp_path, monkeypatch):
    # NFSv3 keeps a removed file that a descriptor still holds in its
    # directory as .nfs…, so the directory can't go while the service holds
    # the file; the client removes .nfs… once the last descriptor closes.
    assert ex.run("file.write", {"path": str(tmp_path / "f"), "data_b64": "aGk="})["ok"]
    [upload] = ex._uploads.values()
    [staging] = [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]
    real = ex._file_op
    held = upload.file

    def nfs(op, params, pass_fds=(), **kwargs):
        if op == "drop" and held in pass_fds:
            (staging / "partial").rename(staging / ".nfs0001")
            return {"ok": False, "error": "couldn't remove the write's directory", "file_removed": True}
        if op == "drop":
            for leftover in staging.glob(".nfs*"):
                leftover.unlink()
        return real(op, params, pass_fds, **kwargs)
    monkeypatch.setattr(ex, "_file_op", nfs)
    ex.close()
    assert upload.file == -1   # the service let go of the file
    ex.close()   # the retry removes only the directory
    assert not staging.exists()


def _removals_done(ex):
    """Wait for the background worker to remove replaced or evicted writes
    (without doing its work for it)."""
    import time as clock

    deadline = clock.monotonic() + 10
    while (ex._fresh or ex._draining) and clock.monotonic() < deadline:
        clock.sleep(0.01)


def _settled(ex, tmp_path, real):
    """Let the background removals finish with a working mount, so they
    don't reach into later tests."""
    import time as clock

    ex._file_op = real
    deadline = clock.monotonic() + 30
    while clock.monotonic() < deadline and (
            ex._discards or ex._retrying.locked()
            or [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]):
        ex._retry_discards(force=True)
        clock.sleep(0.05)


def test_a_new_owner_doesn_t_wait_for_hung_removals(ex, tmp_path, monkeypatch):
    for i in range(10):
        assert ex.run("file.write", {"path": str(tmp_path / f"old{i}"), "data_b64": "aGk="})["ok"]
    real = ex._file_op
    unhung, entered, left = threading.Event(), threading.Event(), threading.Event()

    def hung(op, params, pass_fds=(), **kwargs):
        if op == "drop":   # a hung mount, until the test lets it go
            entered.set()
            unhung.wait(30)
            left.set()
            raise OSError(errno.ETIMEDOUT, "timed out")
        return real(op, params, pass_fds, **kwargs)
    monkeypatch.setattr(ex, "_file_op", hung)
    ex.release()   # an owner change
    assert not ex._uploads   # nothing of the last owner's stays
    assert entered.wait(10)   # a removal is hanging now
    assert ex.run("file.write", {"path": str(tmp_path / "new"), "data_b64": "aGk=", "final": True})["ok"]
    assert not left.is_set()   # written while that removal still hangs
    unhung.set()
    _settled(ex, tmp_path, real)


class _InlineRemoval:
    """Runs release()'s background removal in place (other threads as usual)."""

    def __init__(self, target, args=(), daemon=None):
        self.thread = None if getattr(target, "__name__", "") == "_discard_all" else \
            threading.Thread(target=target, args=args, daemon=daemon)
        self.target, self.args = target, args

    def start(self):
        if self.thread is None:
            self.target(*self.args)
        else:
            self.thread.start()

    def join(self, timeout=None):
        if self.thread is not None:
            self.thread.join(timeout)


def test_a_release_during_a_chunk_never_hands_its_child_another_descriptor(ex, tmp_path, monkeypatch):
    # An owner change while a continuation is about to start its child: the
    # descriptors the child gets must still be the write's, whatever this
    # process opens meanwhile in the numbers the release freed.
    secret = tmp_path / "pairing.json"
    secret.write_text("{}")
    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    monkeypatch.setattr(executor, "threading", types.SimpleNamespace(Thread=_InlineRemoval, Lock=threading.Lock))
    real = ex._file_op
    opened, given = [], []

    def racing(op, params, pass_fds=(), **kwargs):
        if op == "write" and params.get("offset"):
            ex.release()   # the owner changes now
            opened.extend(os.open(secret, os.O_RDONLY) for _ in range(4))   # root reuses the numbers
            given.extend(os.fstat(fd) for fd in pass_fds)
        return real(op, params, pass_fds, **kwargs)
    monkeypatch.setattr(ex, "_file_op", racing)
    try:
        ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 2, "final": True})
        mine = os.stat(secret)
        assert given and not [g for g in given if (g.st_dev, g.st_ino) == (mine.st_dev, mine.st_ino)]
    finally:
        for fd in opened:
            os.close(fd)


def test_a_first_chunk_that_started_before_an_owner_change_isn_t_kept(ex, tmp_path, monkeypatch):
    real = ex._file_op

    def racing(op, params, pass_fds=(), **kwargs):
        result = real(op, params, pass_fds, **kwargs)
        if op == "write" and not params.get("offset"):
            ex.release()   # the owner changes while the chunk runs
        return result
    monkeypatch.setattr(ex, "_file_op", racing)
    ex.run("file.write", {"path": str(tmp_path / "f"), "data_b64": "aGk="})
    assert not ex._uploads   # nothing goes to the next owner
    _removals_done(ex)
    assert not [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]


def test_a_release_at_the_commit_keeps_the_write_from_the_next_owner(ex, tmp_path, monkeypatch):
    # The owner changes just as a first chunk commits its write: the write
    # must not land in the next owner's table.
    monkeypatch.setattr(executor, "threading", types.SimpleNamespace(Thread=_InlineRemoval, Lock=threading.Lock))
    real_install = getattr(ex, "_install", None)
    fired = []

    def install(key, kept, generation):
        fired.append(True)
        ex.release()   # the owner changes now
        return real_install(key, kept, generation)
    monkeypatch.setattr(ex, "_install", install, raising=False)
    ex.run("file.write", {"path": str(tmp_path / "f"), "data_b64": "aGk="})
    assert fired and not ex._uploads
    _removals_done(ex)
    assert not [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]


@pytest.mark.parametrize("length,taken", [(2000, True), (9000, False)])
def test_a_handoff_is_taken_only_whole(tmp_path, length, taken):
    # A file system can allow a file name longer than 1024 bytes; a cut one
    # would publish under another name.
    ours, theirs = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
    fds = [os.open(tmp_path, os.O_RDONLY) for _ in range(3)]
    tail = "n" * length
    try:
        socket.send_fds(theirs, [b".musegadget-0123456789abcdef/" + tail.encode()], fds)
        box = []
        executor._receive(ours, box)
        assert theirs.recv(8) == (b"ok" if taken else b"no")
        assert [u.tail for u in box] == ([tail] if taken else [])
        for upload in box:
            upload.close()
    finally:
        for fd in fds:
            os.close(fd)
        ours.close()
        theirs.close()


def test_an_owner_change_retries_earlier_removals_with_nothing_in_progress(ex, tmp_path, monkeypatch):
    assert ex.run("file.write", {"path": str(tmp_path / "f"), "data_b64": "aGk="})["ok"]
    real = ex._file_op

    def failing(op, params, pass_fds=(), **kwargs):
        if op == "drop":
            raise OSError(errno.EMFILE, "Too many open files")
        return real(op, params, pass_fds, **kwargs)
    monkeypatch.setattr(ex, "_file_op", failing)
    ex.release()   # the removal fails and is kept for later
    deadline = time.monotonic() + 10
    while not ex._discards and time.monotonic() < deadline:
        time.sleep(0.02)
    assert ex._discards and not ex._uploads
    monkeypatch.setattr(ex, "_file_op", real)
    monkeypatch.setattr(executor, "threading", types.SimpleNamespace(Thread=_InlineRemoval, Lock=threading.Lock))
    ex.release()   # the next owner change, nothing in progress
    assert not ex._discards
    assert not [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]


def test_only_a_first_chunk_that_isn_t_the_last_opens_a_handoff(ex, tmp_path, monkeypatch):
    opened = []
    real = socket.socketpair

    def counting(*args, **kwargs):
        opened.append(True)
        return real(*args, **kwargs)
    monkeypatch.setattr(executor.socket, "socketpair", counting)
    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    assert len(opened) == 1   # the first chunk hands back the write
    assert ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 2, "final": True})["ok"]
    assert ex.run("file.write", {"path": str(tmp_path / "g"), "data_b64": "aGk=", "final": True})["ok"]
    assert len(opened) == 1   # a continuation and a one-chunk write hand back nothing


def test_a_stale_write_waiting_for_room_starts_no_child(ex, tmp_path, monkeypatch):
    # Admitted for the last owner, it waits for room (an eviction) while the
    # owner changes: nothing of it is written.
    admitted = ex.generation
    real_make_room = ex._make_room

    def waiting(keep):
        ex.release()   # the owner changes meanwhile
        return real_make_room(keep)
    monkeypatch.setattr(ex, "_make_room", waiting)
    result = ex.run("file.write", {"path": str(tmp_path / "f"), "data_b64": "aGk=", "final": True},
                    generation=admitted)
    assert not result["ok"] and not (tmp_path / "f").exists()


def test_a_continuation_whose_child_dies_without_a_word_leaves_nothing_behind(ex, tmp_path, monkeypatch):
    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    real = ex._file_op

    def dies(op, params, pass_fds=(), **kwargs):
        if op == "write":   # killed before it could say anything or clean up
            return executor.error("file operation failed")
        return real(op, params, pass_fds, **kwargs)
    monkeypatch.setattr(ex, "_file_op", dies)
    assert not ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 2, "final": True})["ok"]
    assert not ex._uploads
    _removals_done(ex)
    assert not [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]


@pytest.mark.parametrize("failure", [
    BlockingIOError(errno.EAGAIN, "Resource temporarily unavailable"),   # no process to be had
    FileNotFoundError(errno.ENOENT, "No such file or directory"),        # the interpreter is gone (an upgrade)
], ids=["EAGAIN", "ENOENT"])
def test_a_continuation_whose_child_never_started_can_be_sent_again(ex, tmp_path, monkeypatch, failure):
    from musegadget import reaper

    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    real_execute = reaper.ReapingPopen._execute_child
    armed = [True]

    def cannot_start(self, *args, **kwargs):
        if armed[0]:
            armed[0] = False
            raise failure
        return real_execute(self, *args, **kwargs)
    monkeypatch.setattr(reaper.ReapingPopen, "_execute_child", cannot_start)
    chunk = {"path": target, "data_b64": "aGk=", "offset": 2, "final": True}
    assert not ex.run("file.write", chunk)["ok"]
    assert ex.run("file.write", chunk)["ok"]   # the same chunk again
    assert (tmp_path / "f").read_bytes() == b"hihi"


def test_a_staging_directory_left_after_publication_is_removed_later(ex, tmp_path, monkeypatch):
    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    real = ex._file_op

    def left(op, params, pass_fds=(), **kwargs):
        result = real(op, params, pass_fds, **kwargs)
        if op == "write" and isinstance(result.get("payload"), dict):
            result["payload"][fileops.STAGING_LEFT] = {"file_removed": True}   # its rmdir failed
        return result
    monkeypatch.setattr(ex, "_file_op", left)
    done = ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 2, "final": True})
    assert done["ok"] and fileops.STAGING_LEFT not in done["payload"]
    assert not ex._uploads and [u.file for u in ex._discards] == [-1]   # its directory, to remove later
    monkeypatch.setattr(ex, "_file_op", real)
    ex.close()
    assert not ex._discards


def test_a_release_racing_a_staging_left_final_chunk_disposes_of_the_write_once(ex, tmp_path, monkeypatch):
    monkeypatch.setattr(executor, "threading", types.SimpleNamespace(Thread=_InlineRemoval, Lock=threading.Lock))
    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    [upload] = ex._uploads.values()
    closes = []
    real_close = executor._Upload.close

    def counting(self):
        if self is upload and self.directory >= 0:
            closes.append(True)
        return real_close(self)
    monkeypatch.setattr(executor._Upload, "close", counting)
    real = ex._file_op

    def published_then_released(op, params, pass_fds=(), **kwargs):
        result = real(op, params, pass_fds, **kwargs)
        if op == "write":
            ex.release()   # the owner changes as the chunk finishes
            result["payload"][fileops.STAGING_LEFT] = {"file_removed": True}
        return result
    monkeypatch.setattr(ex, "_file_op", published_then_released)
    assert ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 2, "final": True})["ok"]
    assert upload not in ex._discards and len(closes) == 1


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
            "file.write", {"path": str(tmp_path / "f"), "data_b64": "aGk=", "final": True}, generation=admitted)))
        worker.start()
        assert waiting.wait(10)
        ex.release()
    finally:
        real_lock.release()
    worker.join(10)
    assert not result[0]["ok"] and not (tmp_path / "f").exists()


def test_a_one_chunk_write_never_shows_its_staging_note(ex, tmp_path, monkeypatch):
    real = ex._file_op

    def left(op, params, pass_fds=(), **kwargs):
        result = real(op, params, pass_fds, **kwargs)
        if op == "write":
            result["payload"][fileops.STAGING_LEFT] = {"file_removed": True}
        return result
    monkeypatch.setattr(ex, "_file_op", left)
    done = ex.run("file.write", {"path": str(tmp_path / "f"), "data_b64": "aGk=", "final": True})
    assert done["ok"] and fileops.STAGING_LEFT not in done["payload"]


def test_a_write_s_name_doesn_t_depend_on_how_the_service_decodes_it(ex, tmp_path, monkeypatch):
    # The service decodes file names in another encoding than its children
    # (LC_ALL=Latin-1 for the service, LANG only for the child): the name
    # handed back after the first chunk reads differently here.
    real_handoff = executor._handoff

    def latin1(message, fds, flags):
        upload = real_handoff(message, fds, flags)
        if upload is not None:
            upload.tail = os.fsencode(upload.tail).decode("latin-1")
        return upload
    monkeypatch.setattr(executor, "_handoff", latin1)
    target = str(tmp_path / "café")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    assert ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 2, "final": True})["ok"]
    assert sorted(p.name for p in tmp_path.iterdir()) == ["café"]
    assert (tmp_path / "café").read_bytes() == b"hihi"


def test_a_probe_the_service_couldn_t_remove_is_logged(ex, tmp_path, monkeypatch, caplog):
    real_run = executor.reaper.run

    def with_note(*args, **kwargs):   # the child reports a probe it couldn't remove
        proc = real_run(*args, **kwargs)
        data = json.loads(proc.stdout)
        data[fileops.PROBES_LEFT] = 1
        proc.stdout = json.dumps(data).encode()
        return proc
    monkeypatch.setattr(executor.reaper, "run", with_note)
    with caplog.at_level("WARNING", logger="musegadget.executor"):
        done = ex.run("file.write", {"path": str(tmp_path / "f"), "data_b64": "aGk=", "final": True})
    assert done["ok"] and fileops.PROBES_LEFT not in done
    assert "learn its group" in caplog.text


def test_spellings_of_one_path_are_one_write(ex, tmp_path):
    # A restart under another spelling of the same path takes over the
    # write, as it took over the one partial file before.
    d = tmp_path / "d"
    d.mkdir()
    assert ex.run("file.write", {"path": f"{d}/f", "data_b64": base64.b64encode(b"A").decode()})["ok"]
    assert ex.run("file.write", {"path": f"{d}/./f", "data_b64": base64.b64encode(b"B").decode()})["ok"]
    done = ex.run("file.write", {"path": f"{d}//f", "data_b64": base64.b64encode(b"!").decode(),
                                 "offset": 1, "final": True})
    assert done["ok"], done
    assert (d / "f").read_bytes() == b"B!"
    _removals_done(ex)
    assert [p.name for p in d.iterdir()] == ["f"]


def test_a_hung_evicted_write_holds_up_nothing(ex, tmp_path, monkeypatch):
    # At the cap, a new write pushes out the oldest, whose mount hangs: neither
    # this write's acknowledgement nor another write waits for its removal.
    monkeypatch.setattr(executor, "_MAX_UPLOADS", 2)
    for n in range(2):
        assert ex.run("file.write", {"path": str(tmp_path / f"old{n}"), "data_b64": "aGk="})["ok"]
    real = ex._file_op
    unhung, entered, left = threading.Event(), threading.Event(), threading.Event()

    def hung(op, params, pass_fds=(), **kwargs):
        if op == "drop":
            entered.set()
            unhung.wait(5)
            left.set()
            raise OSError(errno.ETIMEDOUT, "timed out")
        return real(op, params, pass_fds, **kwargs)
    monkeypatch.setattr(ex, "_file_op", hung)
    assert ex.run("file.write", {"path": str(tmp_path / "new"), "data_b64": "aGk="})["ok"]   # pushes out old0
    assert entered.wait(10) and not left.is_set()   # acknowledged while the removal hangs
    assert ex.run("file.write", {"path": str(tmp_path / "other"), "data_b64": "aGk=", "final": True})["ok"]
    assert not left.is_set()   # another write too
    unhung.set()
    ex._file_op = real
    ex.close()   # the writes still in progress go too
    _settled(ex, tmp_path, real)


def test_a_removal_queued_while_another_hangs_still_happens(ex, tmp_path, monkeypatch):
    # Removal A hangs; B is queued meanwhile. Once A is let go, B is removed
    # by the background worker, with nothing else driving it.
    import time as clock

    real = ex._file_op
    unhung, entered = threading.Event(), threading.Event()
    hangs = [True]

    def first_hangs(op, params, pass_fds=(), **kwargs):
        if op == "drop" and hangs[0]:
            hangs[0] = False
            entered.set()
            unhung.wait(10)
        return real(op, params, pass_fds, **kwargs)
    monkeypatch.setattr(ex, "_file_op", first_hangs)
    for name in ("a", "b"):
        target = str(tmp_path / name)
        assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
        assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]   # replaces it: its removal is queued
        if name == "a":
            assert entered.wait(10)   # A's removal hangs now
    unhung.set()
    deadline = clock.monotonic() + 10
    while len([p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]) > 2 \
            and clock.monotonic() < deadline:
        clock.sleep(0.02)
    assert len([p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]) == 2   # a's and b's current writes


def test_descriptor_pressure_refuses_rather_than_waits_on_a_hung_eviction(ex, tmp_path, monkeypatch):
    target = str(tmp_path / "old")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    real = ex._file_op
    unhung, entered, left = threading.Event(), threading.Event(), threading.Event()

    def hung(op, params, pass_fds=(), **kwargs):
        if op == "drop":
            entered.set()
            unhung.wait(5)
            left.set()
            raise OSError(errno.ETIMEDOUT, "timed out")
        return real(op, params, pass_fds, **kwargs)
    monkeypatch.setattr(ex, "_file_op", hung)
    short = [True]
    monkeypatch.setattr(executor, "_free_fds", lambda: 0 if short[0] else None)   # until the eviction
    refused = ex.run("file.write", {"path": str(tmp_path / "new"), "data_b64": "aGk=", "final": True})
    assert not refused["ok"] and "send the chunk again" in refused["error"]
    assert entered.wait(10) and not left.is_set()   # refused at once, the eviction still hanging
    short[0] = False
    assert ex.run("file.write", {"path": str(tmp_path / "new"), "data_b64": "aGk=", "final": True})["ok"]
    assert not left.is_set()   # a healthy write, while it still hangs
    unhung.set()
    ex._file_op = real
    ex.close()
    _settled(ex, tmp_path, real)


def test_a_sole_write_short_of_descriptors_still_finishes(ex, tmp_path, monkeypatch):
    # Admitted with exactly enough descriptors free, it holds three: later
    # chunks have nothing to let go of, so they go ahead.
    free = [executor._CHUNK_FDS]
    monkeypatch.setattr(executor, "_free_fds", lambda: free[0])
    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    free[0] = executor._CHUNK_FDS - 3
    assert ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 2})["ok"]
    assert ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 4, "final": True})["ok"]
    assert (tmp_path / "f").read_bytes() == b"hihihi"


def test_restarts_behind_a_hung_removal_orphan_nothing(ex, tmp_path, monkeypatch):
    # One removal hangs; a write keeps restarting meanwhile. New writes wait
    # (refused, to be sent again) rather than any removal being given up, so
    # once the mount recovers nothing is left but the write in progress.
    import time as clock

    monkeypatch.setattr(executor, "_MAX_UPLOADS", 2)
    real = ex._file_op
    unhung, entered = threading.Event(), threading.Event()

    def hung(op, params, pass_fds=(), **kwargs):
        if op == "drop":
            entered.set()
            unhung.wait(10)
        return real(op, params, pass_fds, **kwargs)
    monkeypatch.setattr(ex, "_file_op", hung)
    target = str(tmp_path / "f")
    refused = 0
    for _ in range(8):
        result = ex.run("file.write", {"path": target, "data_b64": "aGk="})
        if not result["ok"]:
            assert "cleanup backlog" in result["error"]
            refused += 1
    assert refused and entered.is_set()
    unhung.set()
    deadline = clock.monotonic() + 10
    while (ex._fresh or ex._draining) and clock.monotonic() < deadline:
        clock.sleep(0.02)
    assert len([p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]) == len(ex._uploads) == 1


def test_another_spelling_of_a_published_file_can_t_publish_over_it(ex, tmp_path, monkeypatch):
    # On a case-insensitive volume (vfat, a casefolded directory) Report.txt
    # and report.txt are one file. Two names for one file stand in for that
    # here: once report.txt is published, Report.txt names it too.
    old = str(tmp_path / "Report.txt")
    new = tmp_path / "report.txt"
    assert ex.run("file.write", {"path": old, "data_b64": base64.b64encode(b"o").decode()})["ok"]
    real = ex._file_op

    def same_file(op, params, pass_fds=(), **kwargs):
        result = real(op, params, pass_fds, **kwargs)
        if op == "write" and params.get("path") == str(new) and result.get("ok"):
            os.link(new, old)   # the volume folds case: one file
        return result
    monkeypatch.setattr(ex, "_file_op", same_file)
    assert ex.run("file.write", {"path": str(new), "data_b64": base64.b64encode(b"NEW").decode(),
                                 "final": True})["ok"]
    late = ex.run("file.write", {"path": old, "data_b64": base64.b64encode(b"ld").decode(),
                                 "offset": 1, "final": True})
    assert not late["ok"]   # the older write went when the newer one landed
    assert new.read_bytes() == b"NEW" and os.path.samefile(old, new)


def test_close_waits_for_a_removal_already_under_way(ex, tmp_path, monkeypatch):
    real = ex._file_op
    started, finished = threading.Event(), threading.Event()

    def slow(op, params, pass_fds=(), **kwargs):
        if op == "drop" and not started.is_set():   # only the worker's removal is slow
            started.set()
            time.sleep(0.3)
            result = real(op, params, pass_fds, **kwargs)
            finished.set()
            return result
        return real(op, params, pass_fds, **kwargs)
    monkeypatch.setattr(ex, "_file_op", slow)
    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]   # the first is queued for removal
    assert started.wait(10)   # the worker has it
    ex.close()
    assert finished.is_set()
    assert not [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]


def test_a_removal_with_no_worker_is_closed_when_the_executor_goes(ex, tmp_path, monkeypatch):
    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    [old] = ex._uploads.values()

    def no_worker(*args, target=None, **kwargs):   # the removal worker can't start; others can
        if target == ex._drain_fresh:
            raise RuntimeError("can't start new thread")
        return threading.Thread(*args, target=target, **kwargs)
    monkeypatch.setattr(executor, "threading", types.SimpleNamespace(Thread=no_worker, Lock=threading.Lock,
                                                                     current_thread=threading.current_thread))
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]   # replaces it; no worker
    assert ex._fresh == [old]
    with ex._table:
        ex._uploads.clear()   # only the queued removal is left
    ex.__del__()
    assert old.directory == old.parent == old.file == -1


def test_a_hung_removal_doesn_t_hold_up_other_writes(ex, tmp_path, monkeypatch):
    import time as clock

    assert ex.run("file.write", {"path": str(tmp_path / "old"), "data_b64": "aGk="})["ok"]
    real = ex._file_op

    unhung, entered, left, failed_once = threading.Event(), threading.Event(), threading.Event(), []

    def hung(op, params, pass_fds=(), **kwargs):
        if op == "drop":   # a hung mount: the first removal fails, the retry hangs
            if failed_once:
                entered.set()
                unhung.wait(30)
                left.set()
            failed_once.append(True)
            raise OSError(errno.ETIMEDOUT, "timed out")
        return real(op, params, pass_fds, **kwargs)
    monkeypatch.setattr(ex, "_file_op", hung)
    ex.close()   # the removal fails and is kept for later
    monkeypatch.setattr(executor, "_RETRY_S", 0.0, raising=False)   # due again at once
    assert ex.run("file.write", {"path": str(tmp_path / "new"), "data_b64": "aGk=", "final": True})["ok"]
    assert entered.wait(10)   # the retried removal started (in the background) and hangs
    assert ex.run("file.write", {"path": str(tmp_path / "newer"), "data_b64": "aGk=", "final": True})["ok"]
    assert not left.is_set()   # written while it still hangs
    unhung.set()
    _settled(ex, tmp_path, real)


def test_a_continuation_with_bad_data_can_be_sent_again(ex, tmp_path):
    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    bad = ex.run("file.write", {"path": target, "data_b64": "not base64!", "offset": 2, "final": True})
    assert not bad["ok"] and "_retry" not in bad
    done = ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 2, "final": True})
    assert done["ok"], done
    assert sorted(p.name for p in tmp_path.iterdir()) == ["f"]


def test_a_rejected_first_chunk_leaves_the_write_in_progress(ex, tmp_path):
    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    rejected = ex.run("file.write", {"path": target, "data_b64": "not base64!"})
    assert not rejected["ok"]
    done = ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 2, "final": True})
    assert done["ok"], done
    assert (tmp_path / "f").read_bytes() == b"hihi"


def test_a_new_first_chunk_replaces_the_write_and_its_directory(ex, tmp_path):
    target = str(tmp_path / "f")
    assert ex.run("file.write", {"path": target, "data_b64": base64.b64encode(b"old").decode()})["ok"]
    assert ex.run("file.write", {"path": target, "data_b64": "aGk="})["ok"]
    _removals_done(ex)
    assert len([p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]) == 1
    done = ex.run("file.write", {"path": target, "data_b64": "aGk=", "offset": 2, "final": True})
    assert done["ok"], done
    assert (tmp_path / "f").read_bytes() == b"hihi"
    assert [p.name for p in tmp_path.iterdir()] == ["f"]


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
    assert not (tmp_path / ".new.musegadget-partial").exists()


def test_file_write_chunks_run_one_at_a_time(ex, monkeypatch):
    running, most = [0], [0]
    gate = threading.Lock()

    def file_op(self, op, params, pass_fds=(), **kwargs):
        with gate:
            running[0] += 1
            most[0] = max(most[0], running[0])
        time.sleep(0.05)
        with gate:
            running[0] -= 1
        return {"ok": True, "payload": {}}
    monkeypatch.setattr(executor.Executor, "_file_op", file_op)
    workers = [threading.Thread(target=ex.file_op, args=("write", {})) for _ in range(4)]
    for worker in workers:
        worker.start()
    for worker in workers:
        worker.join()
    assert most[0] == 1
