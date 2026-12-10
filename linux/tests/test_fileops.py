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

import base64
import errno
import hashlib
import json
import os
import select
import stat
import subprocess
import sys
import time
from pathlib import Path

import pytest

from musegadget import fileops

# Source-owned inert wrapper pauses the real publication primitive. No production
# algorithm is copied: all checks, chunking, checksum and mode logic are fileops.write.
CHILD = """import json, sys
from musegadget import fileops
request = json.loads(sys.stdin.readline())
held = request.pop(fileops.HELD_FD, None)
replace, link = fileops.os.replace, fileops.os.link

def pause(publish):
    def wrapped(source, destination, **kwargs):
        print("READY", flush=True)
        assert sys.stdin.readline().strip() == "publish"
        return publish(source, destination, **kwargs)
    return wrapped

fileops.os.replace = pause(replace)
fileops.os.link = pause(link)
try:
    result = {"ok": True, "payload": fileops.write(request, partial_fd=held)}
except (fileops.FileOpError, OSError, ValueError) as exc:
    result = {"ok": False, "error": type(exc).__name__}
print(json.dumps(result), flush=True)
"""


def test_overwrite_false_preserves_a_destination_created_before_publication(tmp_path):
    target = tmp_path / "destination"
    params = {"path": str(target), "data_b64": base64.b64encode(b"new contents").decode(),
              "final": True, "overwrite": False}
    env = {"PATH": "/usr/bin:/bin", "PYTHONPATH": str(Path(fileops.__file__).parent.parent)}
    child = subprocess.Popen(
        [sys.executable, "-c", CHILD], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, text=True, env=env,
    )
    try:
        child.stdin.write(json.dumps(params) + "\n")
        child.stdin.flush()
        ready, _, _ = select.select([child.stdout], [], [], 5)
        assert ready, "child never reached publication barrier"
        assert child.stdout.readline().strip() == "READY"
        # Another process creates the destination just before the actual OS
        # publication, with deterministic IPC rather than timing a race.
        target.write_bytes(b"concurrent contents")
        child.stdin.write("publish\n")
        child.stdin.flush()
        output, stderr = child.communicate(timeout=5)
        assert child.returncode == 0, stderr
        result = json.loads(output)
        assert target.read_bytes() == b"concurrent contents", result
        assert result["ok"] is False, result
        assert not (tmp_path / ".destination.musegadget-partial").exists()
    finally:
        if child.poll() is None:
            child.kill()
            child.wait(timeout=5)


def request_for(path, **fields):
    return {"path": str(path), "data_b64": base64.b64encode(b"contents").decode(),
            "final": True, "overwrite": False, **fields}


def test_no_overwrite_creates_new_file(tmp_path):
    target = tmp_path / "new"
    result = fileops.write(request_for(target))
    assert result["complete"]
    assert target.read_bytes() == b"contents"
    assert not (tmp_path / ".new.musegadget-partial").exists()


@pytest.mark.parametrize("entry", ["file", "directory", "dangling", "symlink"])
def test_no_overwrite_refuses_existing_directory_entries(tmp_path, entry):
    target = tmp_path / "existing"
    if entry == "file":
        target.write_bytes(b"original")
    elif entry == "directory":
        target.mkdir()
    else:
        referent = tmp_path / "referent"
        if entry == "symlink":
            referent.write_bytes(b"original")
        target.symlink_to(referent)
    with pytest.raises(fileops.FileOpError, match="overwrite is false"):
        fileops.write(request_for(target))
    assert os.path.lexists(target)
    assert not (tmp_path / ".existing.musegadget-partial").exists()
    if entry == "file":
        assert target.read_bytes() == b"original"
    if entry in ("symlink", "dangling"):
        assert target.is_symlink()


def test_no_overwrite_publication_failure_discards_partial(tmp_path, monkeypatch):
    def unsupported(*args, **kwargs):
        raise OSError("hard links unavailable")
    monkeypatch.setattr(fileops.os, "link", unsupported)
    target = tmp_path / "new"
    with pytest.raises(OSError, match="hard links unavailable"):
        fileops.write(request_for(target))
    assert not target.exists()
    assert not (tmp_path / ".new.musegadget-partial").exists()


chunk = request_for

# Each write's partial, held open between its chunks as the service holds it
# (Executor.file_op), by path.
_HELD: dict = {}


def _drop(path):
    fd = _HELD.pop(path, None)
    if fd is not None:
        os.close(fd)


@pytest.fixture(autouse=True)
def _close_held():
    yield
    for path in list(_HELD):
        _drop(path)


def send(request):
    """fileops.write as the service runs a chunk: a first chunk's file is held
    open for the path's later chunks, which write to it."""
    path = request["path"]
    if not request.get("offset"):
        _drop(path)

    def keep(fd):
        _drop(path)
        _HELD[path] = fd
    try:
        return fileops.write(request, partial_fd=_HELD.get(path), keep=keep)
    finally:
        if request.get("final"):
            _drop(path)


def _with_held(request):
    """A later chunk's request for a child process, and the descriptor to pass it."""
    held = _HELD.get(request["path"])
    return {**request, fileops.HELD_FD: held}, (held,) if held is not None else ()


def test_a_partial_is_a_private_file_beside_the_target_while_it_arrives(tmp_path):
    umask = os.umask(0)
    try:
        first = send(chunk(tmp_path / "new", final=False))
    finally:
        os.umask(umask)
    partial = tmp_path / ".new.musegadget-partial"
    assert stat.S_ISREG(partial.lstat().st_mode)
    assert stat.S_IMODE(partial.stat().st_mode) == 0o600
    assert os.fstat(_HELD[str(tmp_path / "new")]).st_ino == partial.stat().st_ino   # the service holds it


@pytest.mark.parametrize("overwrite", [True, False])
def test_a_symlink_planted_at_the_partial_name_is_never_written_through(tmp_path, overwrite):
    # Another account that can write to the directory knows the partial file's name.
    victim = tmp_path / "victim"
    victim.write_bytes(b"secret")
    victim.chmod(0o600)
    (tmp_path / ".report.txt.musegadget-partial").symlink_to(victim)
    with pytest.raises(fileops.FileOpError, match="in the way"):
        send(chunk(tmp_path / "report.txt", overwrite=overwrite))
    assert victim.read_bytes() == b"secret"
    assert stat.S_IMODE(victim.stat().st_mode) == 0o600
    assert not (tmp_path / "report.txt").exists()


@pytest.mark.parametrize("swap", ["symlink", "renamed file", "hard link", "directory"])
def test_a_partial_swapped_between_chunks_is_never_written_or_published(tmp_path, swap):
    # Another account that can rename entries in the directory puts something
    # of this account's at the partial name between two chunks. The write
    # goes on with the file its first chunk made, wherever that was moved,
    # and leaves what is at the name alone.
    target = tmp_path / "new"
    first = send(chunk(target, final=False))
    partial = tmp_path / ".new.musegadget-partial"
    partial.rename(tmp_path / "set-aside")
    victim = tmp_path / "private"
    victim.write_bytes(b"contents")   # the size the next chunk expects
    victim.chmod(0o600)
    if swap == "symlink":
        partial.symlink_to(victim)
    elif swap == "renamed file":
        victim.rename(partial)
        victim = partial
    elif swap == "hard link":
        os.link(victim, partial)
    else:
        partial.mkdir()
    victim.write_bytes(b"theirs!!")
    assert send(chunk(target, offset=len(b"contents"), data_b64=""))["complete"]
    assert target.read_bytes() == b"contents"          # the first chunk's file
    assert victim.read_bytes() == b"theirs!!"
    assert stat.S_IMODE(victim.stat().st_mode) == 0o600


def test_a_continuation_named_only_by_device_and_inode_is_refused(tmp_path):
    # Numbers can be reused by another file once the first is gone; only the
    # first chunk's file itself, held open, continues a write.
    target = tmp_path / "new"
    fileops.write(chunk(target, final=False))
    partial = (tmp_path / ".new.musegadget-partial").stat()
    with pytest.raises(fileops.FileOpError, match="no write in progress"):
        fileops.write(chunk(target, offset=len(b"contents"), _partial=[partial.st_dev, partial.st_ino]))
    assert not target.exists()


def test_a_file_a_drop_box_takes_at_once_was_still_written(tmp_path, monkeypatch):
    # The directory's reader moves each new file away as soon as it lands.
    replace = os.replace

    def taken(src, dst, **kwargs):
        replace(src, dst, **kwargs)
        replace(dst, "taken", src_dir_fd=kwargs["dst_dir_fd"], dst_dir_fd=kwargs["dst_dir_fd"])
    monkeypatch.setattr(fileops.os, "replace", taken)
    result = fileops.write(chunk(tmp_path / "new", overwrite=True))
    assert result["complete"]
    assert (tmp_path / "taken").read_bytes() == b"contents"


def test_a_later_chunk_needs_its_first_chunk_s_file(tmp_path):
    target = tmp_path / "new"
    send(chunk(target, final=False))
    with pytest.raises(fileops.FileOpError, match="no write in progress"):
        fileops.write(chunk(target, offset=len(b"contents")))   # no file held for it
    assert not target.exists()


def _paused_writer(params):
    """A fileops.write child that stops just before it publishes, until told to go on."""
    env = {"PATH": "/usr/bin:/bin", "PYTHONPATH": str(Path(fileops.__file__).parent.parent)}
    params, passed = _with_held(params)
    child = subprocess.Popen(
        [sys.executable, "-c", CHILD], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, text=True, env=env, pass_fds=passed,
    )
    child.stdin.write(json.dumps(params) + "\n")
    child.stdin.flush()
    ready, _, _ = select.select([child.stdout], [], [], 5)
    assert ready, "child never reached publication barrier"
    assert child.stdout.readline().strip() == "READY"
    return child


@pytest.mark.parametrize("second", ["finished", "started"])
def test_a_write_never_reports_publishing_a_file_it_did_not_hash(tmp_path, second):
    # Another write to the same target starts over (removing this one's
    # partial) while this one is about to publish: this one reports a
    # failure and publishes nothing, rather than the other's file.
    target = tmp_path / "destination"
    first = send(chunk(target, final=False, overwrite=True))
    paused = _paused_writer(chunk(target, offset=8, data_b64=base64.b64encode(b"!").decode(),
                                  overwrite=True))
    try:
        other = send(chunk(target, final=second == "finished", overwrite=True,
                                    data_b64=base64.b64encode(b"other").decode()))
        paused.stdin.write("publish\n")
        paused.stdin.flush()
        output, stderr = paused.communicate(timeout=5)
        result = json.loads(output)
        assert result["ok"] is False, (result, stderr)
        if second == "finished":
            assert other["complete"]
            assert target.read_bytes() == b"other"
        else:
            assert not target.exists()
    finally:
        if paused.poll() is None:
            paused.kill()
            paused.wait(timeout=5)


@pytest.mark.parametrize("publish", ["linked", "by name"])
def test_a_partial_name_reused_just_before_publication_is_left_alone(tmp_path, publish):
    # The final chunk stops after chmodding its file, just before publishing;
    # meanwhile a private file of this account's is put at the partial name.
    # Linked, the write publishes its own file; by name (no hard links, as on
    # FAT), it publishes nothing and says so. Either way that file stays.
    target = tmp_path / "destination"
    send(chunk(target, final=False, overwrite=True))
    stall = ("import errno, json, sys\n"
             "from musegadget import fileops\n"
             "request = json.loads(sys.stdin.readline())\n"
             "held = request.pop(fileops.HELD_FD, None)\n"
             "fchmod, link = fileops.os.fchmod, fileops.os.link\n"
             "def paused(fd, mode):\n"
             "    fchmod(fd, mode)\n"
             "    print('READY', flush=True)\n"
             "    sys.stdin.readline()\n"
             "def no_hard_links(src, dst, **kwargs):\n"
             "    raise OSError(errno.EPERM, 'no hard links')\n"
             "fileops.os.fchmod = paused\n"
             + ("fileops.os.link = no_hard_links\n" if publish == "by name" else "") +
             "try:\n"
             "    result = {'ok': True, 'payload': fileops.write(request, partial_fd=held)}\n"
             "except (fileops.FileOpError, OSError) as exc:\n"
             "    result = {'ok': False, 'error': str(exc)}\n"
             "print(json.dumps(result), flush=True)\n")
    env = {"PATH": "/usr/bin:/bin", "PYTHONPATH": str(Path(fileops.__file__).parent.parent)}
    request, passed = _with_held(chunk(target, offset=8, overwrite=True))
    child = subprocess.Popen([sys.executable, "-c", stall], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, text=True, env=env, pass_fds=passed)
    try:
        child.stdin.write(json.dumps(request) + "\n")
        child.stdin.flush()
        ready, _, _ = select.select([child.stdout], [], [], 5)
        assert ready and child.stdout.readline().strip() == "READY"
        partial = tmp_path / ".destination.musegadget-partial"
        partial.rename(tmp_path / "set-aside")
        victim = tmp_path / "private"
        victim.write_bytes(b"secret")
        victim.chmod(0o600)
        victim.rename(partial)
        child.stdin.write("go\n")
        child.stdin.flush()
        output, stderr = child.communicate(timeout=5)
        result = json.loads(output)
        if publish == "linked":
            assert result["ok"], (result, stderr)
            assert target.read_bytes() == b"contentscontents"
        else:
            assert result["ok"] is False, (result, stderr)
            assert not target.exists()
        assert partial.read_bytes() == b"secret"           # left where it was
        assert stat.S_IMODE(partial.stat().st_mode) == 0o600
    finally:
        if child.poll() is None:
            child.kill()
            child.wait(timeout=5)


@pytest.mark.parametrize("mask", [0o277, 0o477, 0o777])
def test_a_restrictive_umask_does_not_stop_the_next_chunk(tmp_path, mask):
    target = tmp_path / "new"
    umask = os.umask(mask)
    try:
        first = send(chunk(target, final=False))
        result = send(chunk(target, offset=len(b"contents")))
    finally:
        os.umask(umask)
    assert result["complete"]
    assert stat.S_IMODE(target.stat().st_mode) == 0o644 & ~mask   # the umask still sets the file's mode
    target.chmod(0o600)
    assert target.read_bytes() == b"contentscontents"


@pytest.mark.parametrize("contents", ["notes", None])
def test_a_directory_at_the_partial_name_stays(tmp_path, contents):
    keep = tmp_path / ".new.musegadget-partial"
    keep.mkdir(mode=0o700)
    if contents:
        (keep / contents).write_bytes(b"someone's")
    with pytest.raises(fileops.FileOpError, match="in the way"):
        send(chunk(tmp_path / "new"))
    assert keep.is_dir()
    if contents:
        assert (keep / contents).read_bytes() == b"someone's"
    assert not (tmp_path / "new").exists()


def test_a_read_only_file_at_the_partial_name_stays(tmp_path):
    # This account's own file, but not a partial a write could have left.
    keep = tmp_path / ".new.musegadget-partial"
    keep.write_bytes(b"keep me")
    keep.chmod(0o400)
    with pytest.raises(fileops.FileOpError, match="in the way"):
        send(chunk(tmp_path / "new"))
    assert keep.read_bytes() == b"keep me"
    assert not (tmp_path / "new").exists()


def test_another_account_s_file_at_the_partial_name_stays(tmp_path, monkeypatch):
    # Another account's unfinished upload, a 0600 file at the same name in a
    # shared directory: a new write leaves it.
    theirs = tmp_path / ".new.musegadget-partial"
    theirs.write_bytes(b"their upload")
    euid = os.geteuid()
    monkeypatch.setattr(fileops.os, "geteuid", lambda: euid + 1)   # the file is now another account's
    with pytest.raises(fileops.FileOpError, match="in the way"):
        send(chunk(tmp_path / "new", overwrite=False))
    assert theirs.read_bytes() == b"their upload"
    assert not (tmp_path / "new").exists()


def test_an_abandoned_write_is_replaced_by_a_new_one(tmp_path):
    target = tmp_path / "new"
    send(chunk(target, final=False, data_b64=base64.b64encode(b"old").decode()))
    assert send(chunk(target))["complete"]
    assert target.read_bytes() == b"contents"
    assert not (tmp_path / ".new.musegadget-partial").exists()


@pytest.mark.parametrize("shown", [0o755, 0o777])
def test_a_file_system_that_sets_modes_itself_takes_writes(tmp_path, monkeypatch, shown):
    # vfat, exFAT or CIFS: every file shows the mount's mode (0755 with
    # umask=022, 0777 with umask=000) and chmod changes nothing, as writes
    # worked there before.
    real_open = os.open

    def mount_open(path, flags, mode=0o777, *, dir_fd=None):
        fd = real_open(path, flags, mode, dir_fd=dir_fd)
        if flags & os.O_CREAT:
            os.chmod(fd, shown)
        return fd
    monkeypatch.setattr(fileops.os, "open", mount_open)
    monkeypatch.setattr(fileops.os, "fchmod", lambda fd, mode: None)
    target = tmp_path / "new"
    first = send(chunk(target, final=False))
    second = send(chunk(target, offset=8, final=False))
    assert send(chunk(target, offset=16))["complete"]
    assert target.read_bytes() == b"contents" * 3
    assert not (tmp_path / ".new.musegadget-partial").exists()


def test_a_mount_that_gives_new_files_to_another_account_is_refused_plainly(tmp_path, monkeypatch):
    # FAT or CIFS mounted with a fixed uid= for another account: what this
    # write makes there can't be told from that account's, so it says so
    # instead of asking for a retry, and leaves nothing behind.
    euid = os.geteuid()
    monkeypatch.setattr(fileops.os, "geteuid", lambda: euid + 1)
    with pytest.raises(fileops.FileOpError, match="belong to another account"):
        send(chunk(tmp_path / "new"))
    assert not (tmp_path / ".new.musegadget-partial").exists()
    assert not (tmp_path / "new").exists()


@pytest.mark.parametrize("name", ["staged", "transfer", ".musegadget-staging"])
def test_any_target_name_can_be_written(tmp_path, name):
    assert send(chunk(tmp_path / name))["complete"]
    assert (tmp_path / name).read_bytes() == b"contents"


@pytest.mark.skipif(os.geteuid() == 0, reason="root ignores directory permissions")
def test_a_directory_without_read_permission_takes_writes(tmp_path):
    drop = tmp_path / "drop"
    drop.mkdir()
    drop.chmod(0o300)   # write and search only, like an upload drop box
    try:
        first = send(chunk(drop / "new", final=False))
        assert send(chunk(drop / "new", offset=8))["complete"]
    finally:
        drop.chmod(0o700)
    assert (drop / "new").read_bytes() == b"contentscontents"


def test_the_partial_takes_a_setgid_directory_s_group(tmp_path):
    shared = tmp_path / "project"
    shared.mkdir()
    shared.chmod(0o2775)
    if not shared.stat().st_mode & stat.S_ISGID:
        pytest.skip("this file system has no setgid directories")
    send(chunk(shared / "new", final=False))
    assert (shared / ".new.musegadget-partial").stat().st_gid == shared.stat().st_gid


# ENOTSUP and EOPNOTSUPP are the same number on Linux but not on macOS.
NO_HARD_LINKS = sorted(
    {errno.EPERM, errno.EMLINK, errno.ENOSYS, errno.ENOTSUP, errno.EOPNOTSUPP}
)


def fail_link(monkeypatch, code):
    def link(*args, **kwargs):
        raise OSError(code, os.strerror(code))
    monkeypatch.setattr(fileops.os, "link", link)


@pytest.mark.parametrize("code", NO_HARD_LINKS, ids=errno.errorcode.get)
def test_no_overwrite_without_hard_links_creates_new_file(tmp_path, monkeypatch, code):
    fail_link(monkeypatch, code)
    target = tmp_path / "new"
    result = fileops.write(request_for(target))
    assert result["complete"]
    assert target.read_bytes() == b"contents"
    umask = os.umask(0)
    os.umask(umask)
    assert stat.S_IMODE(os.lstat(target).st_mode) == 0o644 & ~umask
    assert not (tmp_path / ".new.musegadget-partial").exists()


@pytest.mark.parametrize("entry", ["file", "dangling"])
@pytest.mark.parametrize("code", NO_HARD_LINKS, ids=errno.errorcode.get)
def test_no_overwrite_without_hard_links_refuses_existing_entries(
    tmp_path, monkeypatch, code, entry
):
    fail_link(monkeypatch, code)
    target = tmp_path / "existing"
    if entry == "file":
        target.write_bytes(b"original")
    else:
        target.symlink_to(tmp_path / "referent")
    with pytest.raises(fileops.FileOpError, match="^file exists and overwrite is false$"):
        fileops.write(request_for(target))
    if entry == "file":
        assert target.read_bytes() == b"original"
    else:
        assert target.is_symlink() and not (tmp_path / "referent").exists()
    assert not (tmp_path / ".existing.musegadget-partial").exists()


def test_no_overwrite_without_hard_links_removes_placeholder_if_rename_fails(
    tmp_path, monkeypatch
):
    fail_link(monkeypatch, errno.EPERM)

    def replace(*args, **kwargs):
        raise OSError(errno.EIO, os.strerror(errno.EIO))
    monkeypatch.setattr(fileops.os, "replace", replace)
    target = tmp_path / "new"
    with pytest.raises(OSError) as raised:
        fileops.write(request_for(target))
    assert raised.value.errno == errno.EIO
    assert not os.path.lexists(target)
    assert not (tmp_path / ".new.musegadget-partial").exists()


def test_no_overwrite_link_file_exists_error_is_not_retried(tmp_path, monkeypatch):
    fail_link(monkeypatch, errno.EEXIST)
    target = tmp_path / "new"
    with pytest.raises(fileops.FileOpError, match="^file exists and overwrite is false$"):
        fileops.write(request_for(target))
    assert not os.path.lexists(target)
    assert not (tmp_path / ".new.musegadget-partial").exists()


@pytest.mark.parametrize(
    "code", [errno.ENOSPC, errno.EACCES, errno.EROFS, errno.EIO], ids=errno.errorcode.get
)
def test_no_overwrite_other_link_errors_propagate(tmp_path, monkeypatch, code):
    fail_link(monkeypatch, code)
    target = tmp_path / "new"
    with pytest.raises(OSError) as raised:
        fileops.write(request_for(target))
    assert raised.value.errno == code
    assert not os.path.lexists(target)
    assert not (tmp_path / ".new.musegadget-partial").exists()
