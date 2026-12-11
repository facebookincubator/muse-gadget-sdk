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
import json
import os
import select
import stat
import subprocess
import sys
from pathlib import Path

import pytest

from musegadget import fileops

# Source-owned inert wrapper pauses the real publication primitive. No production
# algorithm is copied: all checks, chunking, checksum and mode logic are fileops.write.
CHILD = """import json, sys
from musegadget import fileops
request = json.loads(sys.stdin.readline())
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
    result = {"ok": True, "payload": fileops.write(request)}
except (fileops.FileOpError, OSError, ValueError) as exc:
    result = {"ok": False, "error": type(exc).__name__}
print(json.dumps(result), flush=True)
"""


def leftovers(directory):
    """What a write left in a directory besides its target."""
    return sorted(p.name for p in Path(directory).iterdir() if p.name.startswith(".musegadget-"))


def b64(data):
    return base64.b64encode(data).decode()


def request_for(path, **fields):
    return {"path": str(path), "data_b64": b64(b"contents"), "final": True, "overwrite": False, **fields}


class Service:
    """Which file each write's is, kept between chunks by path, as Executor
    keeps it."""

    def __init__(self):
        self.uploads = {}

    def send(self, request):
        path, first = request["path"], not request.get("offset")
        if not first:
            request = {**request, fileops.UPLOAD: self.uploads.get(path)}
        try:
            result = fileops.write(request)
        except fileops.NotWritten:
            raise
        except Exception:
            if not first:
                self.uploads.pop(path, None)
            raise
        record = result.pop(fileops.UPLOAD, None)
        if record is not None and not result["complete"]:
            self.uploads[path] = record
        elif request.get("final"):
            self.uploads.pop(path, None)
        return result


@pytest.fixture
def service():
    return Service()


def shared(directory, mode=0o775):
    directory.mkdir()
    directory.chmod(mode)
    return directory


def test_overwrite_false_preserves_a_destination_created_before_publication(tmp_path):
    target = tmp_path / "destination"
    params = {"path": str(target), "data_b64": b64(b"new contents"), "final": True, "overwrite": False}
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
        assert not leftovers(tmp_path)
    finally:
        if child.poll() is None:
            child.kill()
            child.wait(timeout=5)


def test_no_overwrite_creates_new_file(tmp_path):
    target = tmp_path / "new"
    result = fileops.write(request_for(target))
    assert result["complete"]
    assert target.read_bytes() == b"contents"
    assert not leftovers(tmp_path)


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
    assert not leftovers(tmp_path)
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
    assert not leftovers(tmp_path)


# ENOTSUP and EOPNOTSUPP are the same number on Linux but not on macOS.
NO_HARD_LINKS = sorted({errno.EPERM, errno.EMLINK, errno.ENOSYS, errno.ENOTSUP, errno.EOPNOTSUPP})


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
    assert not leftovers(tmp_path)


@pytest.mark.parametrize("entry", ["file", "dangling"])
@pytest.mark.parametrize("code", NO_HARD_LINKS, ids=errno.errorcode.get)
def test_no_overwrite_without_hard_links_refuses_existing_entries(tmp_path, monkeypatch, code, entry):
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
    assert not leftovers(tmp_path)


def test_no_overwrite_without_hard_links_removes_placeholder_if_rename_fails(tmp_path, monkeypatch):
    fail_link(monkeypatch, errno.EPERM)

    def replace(*args, **kwargs):
        raise OSError(errno.EIO, os.strerror(errno.EIO))
    monkeypatch.setattr(fileops.os, "replace", replace)
    target = tmp_path / "new"
    with pytest.raises(fileops.NotWritten):   # nothing published: rolled back
        fileops.write(request_for(target))
    assert not os.path.lexists(target)
    assert not leftovers(tmp_path)


def test_no_overwrite_link_file_exists_error_is_not_retried(tmp_path, monkeypatch):
    fail_link(monkeypatch, errno.EEXIST)
    target = tmp_path / "new"
    with pytest.raises(fileops.FileOpError, match="^file exists and overwrite is false$"):
        fileops.write(request_for(target))
    assert not os.path.lexists(target)
    assert not leftovers(tmp_path)


@pytest.mark.parametrize("code", [errno.ENOSPC, errno.EDQUOT, errno.EROFS], ids=errno.errorcode.get)
def test_no_overwrite_link_errors_that_may_pass_can_be_sent_again(tmp_path, monkeypatch, code):
    fail_link(monkeypatch, code)
    target = tmp_path / "new"
    with pytest.raises(fileops.NotWritten):
        fileops.write(request_for(target))
    assert not os.path.lexists(target)
    assert not leftovers(tmp_path)   # a first chunk: nothing kept to send again to


def test_no_overwrite_link_io_error_with_no_target_is_final(tmp_path, monkeypatch):
    # An I/O error may hide a link already made and taken away: whether it
    # was published can't be told, so nothing is rolled back or retried.
    fail_link(monkeypatch, errno.EIO)
    with pytest.raises(fileops.FileOpError, match="couldn't tell"):
        fileops.write(request_for(tmp_path / "new"))
    assert not leftovers(tmp_path)


def test_other_link_errors_propagate(tmp_path, monkeypatch):
    fail_link(monkeypatch, errno.EACCES)
    with pytest.raises(OSError) as raised:
        fileops.write(request_for(tmp_path / "new"))
    assert raised.value.errno == errno.EACCES
    assert not leftovers(tmp_path)


# -- Where the write's file is made ---------------------------------------------


def test_in_a_private_directory_the_file_is_made_there_privately(tmp_path, service):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    [name] = leftovers(tmp_path)
    made = (tmp_path / name).lstat()
    assert stat.S_ISREG(made.st_mode) and stat.S_IMODE(made.st_mode) == 0o600
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents" and not leftovers(tmp_path)


def test_in_a_shared_directory_the_file_is_made_in_a_private_directory_of_its_own(tmp_path, service):
    drop = shared(tmp_path / "drop")
    target = drop / "new"
    service.send(request_for(target, final=False))
    [name] = leftovers(drop)
    own = drop / name
    assert own.is_dir() and stat.S_IMODE(own.stat().st_mode) == 0o700
    [inside] = os.listdir(own)
    assert stat.S_IMODE((own / inside).stat().st_mode) == 0o600
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents" and not leftovers(drop)


def test_a_sticky_shared_directory_counts_as_private(tmp_path, service):
    drop = shared(tmp_path / "drop", 0o1777)
    service.send(request_for(drop / "new", final=False))
    [name] = leftovers(drop)
    assert (drop / name).is_file()


@pytest.mark.parametrize("setgid", [True, False])
def test_a_directory_swapped_in_before_its_first_use_is_refused(tmp_path, monkeypatch, setgid):
    # Another member of the shared directory puts one of our own directories
    # where the write's was just made: without the parent's setgid bit, or
    # with another mode. Its file could get another group: refused.
    drop = shared(tmp_path / "drop", 0o2775 if setgid else 0o775)
    real_mkdir = os.mkdir

    def swapped(name, mode=0o777, *, dir_fd=None):
        elsewhere = tmp_path / "elsewhere"
        real_mkdir(elsewhere, 0o700 if setgid else 0o755)
        os.chmod(elsewhere, 0o700 if setgid else 0o755)   # no setgid bit, whatever the parent
        os.rename(elsewhere, drop / name)
    monkeypatch.setattr(fileops.os, "mkdir", swapped)
    with pytest.raises(fileops.FileOpError, match="shared"):
        fileops.write(request_for(drop / "new"))
    assert not (drop / "new").exists()
    assert not leftovers(drop)   # this account's and empty: removed


def _acl(*named_users):
    """A POSIX ACL in its extended-attribute form: rwx for the owner and each
    named user, nothing for anyone else."""
    import struct

    entries = [(0x01, 7, 0xFFFFFFFF)] + [(0x02, 7, uid) for uid in named_users] + \
        [(0x04, 0, 0xFFFFFFFF), (0x10, 7, 0xFFFFFFFF), (0x20, 0, 0xFFFFFFFF)]
    return struct.pack("<I", 2) + b"".join(struct.pack("<HHI", *e) for e in entries)


def test_a_directory_swapped_in_with_another_default_acl_is_refused(tmp_path, monkeypatch):
    # One of our own directories, made where a default ACL names another
    # account, put where the write's directory was just made: its file would
    # inherit that entry, and publication would widen it. Refused.
    if not hasattr(os, "setxattr"):
        pytest.skip("no extended attributes here")
    drop = shared(tmp_path / "drop")
    real_mkdir = os.mkdir

    def swapped(name, mode=0o777, *, dir_fd=None):
        elsewhere = tmp_path / "elsewhere"
        real_mkdir(elsewhere, 0o700)
        try:
            os.setxattr(elsewhere, "system.posix_acl_default", _acl(65534))
        except OSError:
            pytest.skip("no POSIX ACLs on this file system")
        os.chmod(elsewhere, 0o700)
        os.rename(elsewhere, drop / name)
    monkeypatch.setattr(fileops.os, "mkdir", swapped)
    with pytest.raises(fileops.FileOpError, match="default ACL"):
        fileops.write(request_for(drop / "new"))
    assert not (drop / "new").exists() and not leftovers(drop)


def test_a_shared_directory_with_a_default_acl_still_takes_writes(tmp_path, service):
    if not hasattr(os, "setxattr"):
        pytest.skip("no extended attributes here")
    drop = shared(tmp_path / "drop")
    try:
        os.setxattr(drop, "system.posix_acl_default", _acl(65534))
    except OSError:
        pytest.skip("no POSIX ACLs on this file system")
    target = drop / "new"
    assert service.send(request_for(target))["complete"]
    assert target.read_bytes() == b"contents" and not leftovers(drop)


def test_cleanup_leaves_another_directory_at_the_write_s_name_alone(tmp_path, monkeypatch):
    drop = shared(tmp_path / "drop")
    real_replace = os.replace
    swapped = []

    def publish_then_swap(*args, **kwargs):   # someone puts another empty directory at its name
        real_replace(*args, **kwargs)
        [name] = leftovers(drop)
        os.rename(drop / name, tmp_path / "ours")
        (drop / name).mkdir()
        swapped.append(name)
    monkeypatch.setattr(fileops.os, "replace", publish_then_swap)
    assert fileops.write(request_for(drop / "new", overwrite=True))["complete"]
    assert (drop / swapped[0]).is_dir()


def test_under_a_setgid_parent_the_file_takes_the_parent_s_group(tmp_path, service):
    drop = shared(tmp_path / "drop", 0o2775)
    target = drop / "new"
    assert service.send(request_for(target))["complete"]
    assert target.stat().st_gid == drop.stat().st_gid


def test_a_write_s_directory_swapped_between_chunks_is_refused(tmp_path, service):
    drop = shared(tmp_path / "drop")
    target = drop / "new"
    service.send(request_for(target, final=False))
    [name] = leftovers(drop)
    os.rename(drop / name, tmp_path / "moved")
    (drop / name).mkdir(mode=0o700)
    os.rename(tmp_path / "moved" / os.listdir(tmp_path / "moved")[0], drop / name / "x")
    with pytest.raises(fileops.FileOpError, match="no write in progress"):
        service.send(request_for(target, offset=8))
    assert not target.exists()


def test_a_write_s_file_replaced_by_another_is_refused(tmp_path, service):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    [name] = leftovers(tmp_path)
    (tmp_path / name).rename(tmp_path / "aside")   # kept, so its inode can't be reused
    (tmp_path / name).write_bytes(b"contents")   # same name, size and owner; another file
    with pytest.raises(fileops.FileOpError, match="no write in progress"):
        service.send(request_for(target, offset=8))
    assert not target.exists()


def test_a_write_s_file_with_a_second_name_is_refused(tmp_path, service):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    [name] = leftovers(tmp_path)
    os.link(tmp_path / name, tmp_path / "second")
    with pytest.raises(fileops.FileOpError, match="no write in progress"):
        service.send(request_for(target, offset=8))


def test_a_write_s_file_swapped_for_a_symlink_is_refused(tmp_path, service):
    private = tmp_path / "private"
    private.write_bytes(b"secret")
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    [name] = leftovers(tmp_path)
    (tmp_path / name).unlink()
    (tmp_path / name).symlink_to(private)
    with pytest.raises(fileops.FileOpError, match="no write in progress"):
        service.send(request_for(target, offset=8, data_b64=""))
    assert not target.exists() and private.read_bytes() == b"secret" and os.stat(private).st_nlink == 1


def test_a_directory_that_became_shared_between_chunks_is_refused(tmp_path, service):
    drop = tmp_path / "drop"
    drop.mkdir(mode=0o755)
    target = drop / "new"
    service.send(request_for(target, final=False))
    drop.chmod(0o775)
    with pytest.raises(fileops.FileOpError, match="no longer private"):
        service.send(request_for(target, offset=8))
    assert not target.exists()


def test_a_mount_that_lets_others_change_the_file_is_refused(tmp_path, monkeypatch):
    real_fchmod = os.fchmod
    monkeypatch.setattr(fileops.os, "fchmod", lambda fd, mode: real_fchmod(fd, 0o666))   # vfat fmask=0111
    with pytest.raises(fileops.FileOpError, match="other accounts"):
        fileops.write(request_for(tmp_path / "new"))
    assert not (tmp_path / "new").exists() and not leftovers(tmp_path)


def test_the_target_name_is_the_request_s(tmp_path, service):
    target = tmp_path / "café"
    service.send(request_for(target, final=False))
    assert service.send(request_for(target, offset=8))["complete"]
    assert sorted(p.name for p in tmp_path.iterdir()) == ["café"]


# -- Chunks that fail -------------------------------------------------------------


def test_a_chunk_at_the_wrong_offset_leaves_the_write_to_go_on(tmp_path, service):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    with pytest.raises(fileops.NotWritten, match="expected offset 8"):
        service.send(request_for(target, offset=5))
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"


def test_a_full_disk_partway_through_a_chunk_leaves_it_to_send_again(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real_write = os.write
    armed = [True]

    def half_then_full(fd, data):
        if armed[0]:
            armed[0] = False
            real_write(fd, bytes(data[:3]))
            raise OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))
        return real_write(fd, data)
    monkeypatch.setattr(fileops.os, "write", half_then_full)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"


def test_a_full_disk_at_the_final_fsync_leaves_it_to_send_again(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real_fsync = os.fsync
    armed = [True]

    def full(fd):
        if armed[0]:
            armed[0] = False
            raise OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))
        return real_fsync(fd)
    monkeypatch.setattr(fileops.os, "fsync", full)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"


def test_an_io_error_opening_a_write_leaves_it_to_send_again(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real_open = os.open
    armed = [True]

    def eio(path, flags, *args, **kwargs):
        if armed[0] and str(path).startswith(".musegadget-"):
            armed[0] = False
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_open(path, flags, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "open", eio)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    assert service.send(request_for(target, offset=8))["complete"]


@pytest.mark.parametrize("bad", [{"data_b64": "not base64!"}, {"data_b64": b64(b"x" * (fileops.MAX_CHUNK_BYTES + 1))}],
                         ids=["bad-data", "too-big"])
def test_a_continuation_refused_before_writing_leaves_the_write_to_go_on(tmp_path, service, bad):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8, **bad))
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"


def test_an_io_error_opening_the_target_directory_leaves_the_write_to_go_on(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real_open = os.open
    armed = [True]

    def eio(path, flags, *args, **kwargs):
        if armed[0] and str(path) == str(tmp_path):
            armed[0] = False
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_open(path, flags, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "open", eio)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    assert service.send(request_for(target, offset=8))["complete"]


def test_a_full_disk_reserving_the_name_without_hard_links_leaves_it_to_send_again(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    fail_link(monkeypatch, errno.EPERM)
    real_open = os.open
    armed = [True]

    def full(path, flags, *args, **kwargs):
        if armed[0] and path == "new" and flags & os.O_CREAT:
            armed[0] = False
            raise OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))
        return real_open(path, flags, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "open", full)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents" and not leftovers(tmp_path)


def test_a_replayed_link_that_finds_its_own_file_completes(tmp_path, monkeypatch):
    real_link = os.link

    def linked_then_exists(*args, **kwargs):   # the first reply was lost; the retry finds the name taken
        real_link(*args, **kwargs)
        raise FileExistsError(errno.EEXIST, os.strerror(errno.EEXIST))
    monkeypatch.setattr(fileops.os, "link", linked_then_exists)
    target = tmp_path / "new"
    assert fileops.write(request_for(target))["complete"]
    umask = os.umask(0)
    os.umask(umask)
    assert stat.S_IMODE(target.stat().st_mode) == 0o644 & ~umask and not leftovers(tmp_path)


@pytest.fixture
def umask022():
    """A new file's mode (0644) differs from its owner-only one, whatever the caller's umask."""
    old = os.umask(0o022)
    yield
    os.umask(old)


def test_a_writer_close_error_on_a_chunk_leaves_it_to_send_again(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real_fsync, real_close = os.fsync, os.close
    synced = []

    def fsync(fd):
        synced.append(fd)
        return real_fsync(fd)

    def close(fd):   # the writer's close reports a delayed write error
        real_close(fd)
        if synced and fd == synced[0]:
            synced.clear()
            raise OSError(errno.EIO, os.strerror(errno.EIO))
    monkeypatch.setattr(fileops.os, "fsync", fsync)
    monkeypatch.setattr(fileops.os, "close", close)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8, final=False))
    monkeypatch.setattr(fileops.os, "close", real_close)
    service.send(request_for(target, offset=8, final=False))
    assert service.send(request_for(target, offset=16))["complete"]
    assert target.read_bytes() == b"contents" * 3


def test_a_failed_rename_over_a_read_only_target_leaves_the_write_to_go_on(tmp_path, service, monkeypatch):
    target = tmp_path / "out"
    target.write_bytes(b"old")
    target.chmod(0o444)
    service.send(request_for(target, final=False, overwrite=True))
    real_replace = os.replace
    armed = [True]

    def full(*args, **kwargs):
        if armed[0]:
            armed[0] = False
            raise OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))
        return real_replace(*args, **kwargs)
    monkeypatch.setattr(fileops.os, "replace", full)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8, overwrite=True))
    assert service.send(request_for(target, offset=8, overwrite=True))["complete"]
    assert target.read_bytes() == b"contentscontents" and stat.S_IMODE(target.stat().st_mode) == 0o444


def test_an_io_error_reading_the_target_directory_leaves_the_write_to_go_on(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real_fstat = os.fstat
    armed = [True]

    def eio(fd):
        if armed[0]:   # the first look of the next chunk: the target directory
            armed[0] = False
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_fstat(fd)
    monkeypatch.setattr(fileops.os, "fstat", eio)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    assert service.send(request_for(target, offset=8))["complete"]


def test_a_full_disk_renaming_into_a_reserved_name_leaves_it_to_send_again(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    fail_link(monkeypatch, errno.EPERM)
    real_replace = os.replace
    armed = [True]

    def full(*args, **kwargs):
        if armed[0]:
            armed[0] = False
            raise OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))
        return real_replace(*args, **kwargs)
    monkeypatch.setattr(fileops.os, "replace", full)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    assert not target.exists()   # the reservation went too
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents" and not leftovers(tmp_path)


def test_a_first_chunk_that_fails_right_after_making_its_file_leaves_nothing(tmp_path, monkeypatch):
    def eio(fd, mode):
        raise OSError(errno.EIO, os.strerror(errno.EIO))
    monkeypatch.setattr(fileops.os, "fchmod", eio)
    with pytest.raises(OSError):
        fileops.write(request_for(tmp_path / "new", final=False))
    assert not leftovers(tmp_path)


@pytest.mark.parametrize("code", [errno.ETIMEDOUT, errno.EINTR], ids=errno.errorcode.get)
def test_a_link_that_took_effect_and_then_reported_an_error_completes(tmp_path, monkeypatch, code):
    real_link = os.link

    def linked_then_error(*args, **kwargs):
        real_link(*args, **kwargs)
        raise OSError(code, os.strerror(code))
    monkeypatch.setattr(fileops.os, "link", linked_then_error)
    target = tmp_path / "new"
    assert fileops.write(request_for(target))["complete"]
    umask = os.umask(0)
    os.umask(umask)
    assert stat.S_IMODE(target.stat().st_mode) == 0o644 & ~umask and not leftovers(tmp_path)


@pytest.mark.skipif(os.geteuid() == 0, reason="root reads any directory")
@pytest.mark.skipif(not hasattr(os, "O_PATH"), reason="needs handles to directories that can't be read")
def test_a_drop_box_others_can_write_but_not_read_takes_writes(tmp_path, service):
    drop = shared(tmp_path / "drop", 0o333)   # write and search only, as a drop box
    try:
        target = drop / "new"
        assert service.send(request_for(target, final=False))["complete"] is False
        assert service.send(request_for(target, offset=8))["complete"]
    finally:
        drop.chmod(0o755)
    assert target.read_bytes() == b"contentscontents" and not leftovers(drop)


def test_a_link_a_consumer_moved_before_its_late_error_can_t_be_told(tmp_path, monkeypatch):
    # The target isn't the write's file any more; another link to it doesn't
    # say which name it is: final, and the moved file is left as it is.
    target = tmp_path / "new"
    real_link = os.link

    def linked_moved_then_timeout(*args, **kwargs):
        real_link(*args, **kwargs)
        os.rename(target, tmp_path / "taken")   # a consumer took it at once
        raise OSError(errno.ETIMEDOUT, os.strerror(errno.ETIMEDOUT))
    monkeypatch.setattr(fileops.os, "link", linked_moved_then_timeout)
    with pytest.raises(fileops.FileOpError, match="couldn't tell"):
        fileops.write(request_for(target))
    umask = os.umask(0)
    os.umask(umask)
    taken = tmp_path / "taken"
    assert taken.read_bytes() == b"contents" and stat.S_IMODE(taken.stat().st_mode) == 0o644 & ~umask


def test_a_backup_link_doesn_t_make_a_failed_link_a_publication(tmp_path, monkeypatch):
    target = tmp_path / "new"
    real_link = os.link

    def backup_then_full(src, dst, *args, src_dir_fd=None, **kwargs):
        real_link(src, str(tmp_path / "backup"), src_dir_fd=src_dir_fd, follow_symlinks=False)
        raise OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))   # the destination link itself failed
    monkeypatch.setattr(fileops.os, "link", backup_then_full)
    with pytest.raises(fileops.FileOpError, match="couldn't tell"):
        fileops.write(request_for(target))
    assert not target.exists()


def test_a_target_directory_switched_for_a_moment_lets_the_write_go_on(tmp_path, service):
    real, other = tmp_path / "real", tmp_path / "other"
    real.mkdir()
    other.mkdir()
    current = tmp_path / "current"
    current.symlink_to(real)
    target = current / "f"
    service.send(request_for(target, final=False))
    current.unlink()
    current.symlink_to(other)   # the path leads elsewhere for a moment
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    current.unlink()
    current.symlink_to(real)
    assert service.send(request_for(target, offset=8))["complete"]
    assert (real / "f").read_bytes() == b"contentscontents"


def test_a_collision_with_another_link_to_the_file_is_never_complete(tmp_path, monkeypatch):
    # A same-account backup links the staging file while it is published,
    # and the destination already exists: not complete; with that second
    # name it can't be told from a link that took and was moved.
    target = tmp_path / "taken"
    target.write_bytes(b"original")
    real_link = os.link

    def backup_then_link(src, dst, *args, src_dir_fd=None, **kwargs):
        real_link(src, str(tmp_path / "backup"), src_dir_fd=src_dir_fd, follow_symlinks=False)
        return real_link(src, dst, *args, src_dir_fd=src_dir_fd, **kwargs)
    monkeypatch.setattr(fileops.os, "link", backup_then_link)
    with pytest.raises(fileops.FileOpError, match="couldn't tell"):
        fileops.write(request_for(target))
    assert target.read_bytes() == b"original"


def test_a_directory_back_where_it_was_lets_the_write_go_on(tmp_path, service):
    d = tmp_path / "d"
    d.mkdir()
    target = d / "f"
    service.send(request_for(target, final=False))
    d.rename(tmp_path / "away")   # gone for a moment
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    (tmp_path / "away").rename(d)
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"


@pytest.mark.parametrize("where", ["private", "shared"])
@pytest.mark.parametrize("left", ["read-only", "two links"])
def test_a_write_an_interrupted_final_chunk_left_behind_is_removed(tmp_path, service, where, left):
    drop = shared(tmp_path / "drop") if where == "shared" else tmp_path
    target = drop / "new"
    service.send(request_for(target, final=False))
    record = service.uploads[str(target)]
    staged = (drop / record["dir"] / record["name"]) if record["dir"] else drop / record["name"]
    if left == "read-only":
        staged.chmod(0o444)   # its mode set for publication, then the child died
    else:
        os.link(staged, target)   # linked into place, then the child died before removing its own name
    fileops.drop({"path": str(target), fileops.UPLOAD: record})
    assert not leftovers(drop)


def test_a_failed_rename_whose_own_name_is_gone_can_t_be_told(tmp_path, monkeypatch):
    target = tmp_path / "out"
    target.write_bytes(b"old")

    def gone_then_eio(src, dst, *args, src_dir_fd=None, **kwargs):
        os.unlink(src, dir_fd=src_dir_fd)   # its own name taken away; the target untouched
        raise OSError(errno.EIO, os.strerror(errno.EIO))
    monkeypatch.setattr(fileops.os, "replace", gone_then_eio)
    with pytest.raises(fileops.FileOpError, match="couldn't tell"):
        fileops.write(request_for(target, overwrite=True))
    assert target.read_bytes() == b"old"


def test_a_name_left_after_the_link_is_handed_to_the_service(tmp_path, monkeypatch):
    target = tmp_path / "new"
    real_unlink = os.unlink
    armed = [True]

    def eio_once(path, *args, dir_fd=None, **kwargs):
        if armed[0] and dir_fd is not None and str(path).startswith(".musegadget-"):
            armed[0] = False
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_unlink(path, *args, dir_fd=dir_fd, **kwargs)
    monkeypatch.setattr(fileops.os, "unlink", eio_once)
    result = fileops.write(request_for(target))
    assert result["complete"] and result[fileops.LEFT]
    monkeypatch.setattr(fileops.os, "unlink", real_unlink)
    fileops.drop({"path": str(target), fileops.UPLOAD: result[fileops.UPLOAD]})
    assert not leftovers(tmp_path) and target.stat().st_nlink == 1


def test_a_rename_timeout_that_changed_nothing_leaves_the_write_to_go_on(tmp_path, service, monkeypatch):
    target = tmp_path / "out"
    target.write_bytes(b"old")
    service.send(request_for(target, final=False, overwrite=True))
    real_replace = os.replace
    armed = [True]

    def timed_out(*args, **kwargs):   # an NFS rename that timed out without taking effect
        if armed[0]:
            armed[0] = False
            raise OSError(errno.ETIMEDOUT, os.strerror(errno.ETIMEDOUT))
        return real_replace(*args, **kwargs)
    monkeypatch.setattr(fileops.os, "replace", timed_out)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8, overwrite=True))
    assert target.read_bytes() == b"old"
    assert service.send(request_for(target, offset=8, overwrite=True))["complete"]
    assert target.read_bytes() == b"contentscontents"


def test_the_child_reports_a_publication_it_can_t_tell_with_the_write_s_record(tmp_path, monkeypatch, capsys):
    import io

    real_replace = os.replace

    def replaced_moved_then_refused(*args, **kwargs):
        real_replace(*args, **kwargs)
        os.rename(tmp_path / "out", tmp_path / "taken")   # a consumer took it at once
        raise OSError(errno.EACCES, os.strerror(errno.EACCES))
    monkeypatch.setattr(fileops.os, "replace", replaced_moved_then_refused)
    request = {"op": "write", **request_for(tmp_path / "out", overwrite=True)}
    monkeypatch.setattr(sys, "stdin", io.StringIO(json.dumps(request)))
    assert fileops.main() == 0
    result = json.loads(capsys.readouterr().out)
    assert not result["ok"] and result[fileops.MAYBE]
    assert result[fileops.UPLOAD]["name"].startswith(".musegadget-")


def test_a_replayed_link_whose_target_can_t_be_looked_at_can_t_be_told(tmp_path, monkeypatch):
    target = tmp_path / "new"
    real_link, real_stat = os.link, os.stat
    linked = []

    def linked_then_replayed(*args, **kwargs):   # the first reply lost; the replay finds the name taken
        real_link(*args, **kwargs)
        linked.append(True)
        raise FileExistsError(errno.EEXIST, os.strerror(errno.EEXIST))

    def eio_on_target(path, *args, **kwargs):
        if linked and path == "new":
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_stat(path, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "link", linked_then_replayed)
    monkeypatch.setattr(fileops.os, "stat", eio_on_target)
    with pytest.raises(fileops.MaybePublished):   # not "file exists"
        fileops.write(request_for(target))
    assert target.read_bytes() == b"contents"


def test_a_reservation_that_can_t_be_freed_ends_the_write_instead_of_promising_a_retry(tmp_path, monkeypatch):
    fail_link(monkeypatch, errno.EPERM)   # no hard links: the name is reserved, then renamed over
    real_unlink = os.unlink

    def full(*args, **kwargs):
        raise OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))

    def stuck(path, *args, dir_fd=None, **kwargs):
        if path == "new":   # the reservation won't go
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_unlink(path, *args, dir_fd=dir_fd, **kwargs)
    monkeypatch.setattr(fileops.os, "replace", full)
    monkeypatch.setattr(fileops.os, "unlink", stuck)
    with pytest.raises(fileops.FileOpError, match="reserved") as raised:
        fileops.write(request_for(tmp_path / "new"))
    assert not isinstance(raised.value, fileops.NotWritten)   # no "send the chunk again"


def test_a_reservation_whose_reply_was_lost_doesn_t_promise_a_retry(tmp_path, monkeypatch):
    fail_link(monkeypatch, errno.EPERM)   # no hard links: the name is reserved, then renamed over
    real_open = os.open

    def made_then_timed_out(path, flags, *args, **kwargs):
        if path == "new" and flags & os.O_EXCL:   # the placeholder made, its reply lost
            os.close(real_open(path, flags, *args, **kwargs))
            raise OSError(errno.ETIMEDOUT, os.strerror(errno.ETIMEDOUT))
        return real_open(path, flags, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "open", made_then_timed_out)
    with pytest.raises(fileops.FileOpError, match="reserved") as raised:
        fileops.write(request_for(tmp_path / "new"))
    assert not isinstance(raised.value, fileops.NotWritten)   # a retry would only find the name taken


def test_a_reserved_rename_that_took_effect_unseen_can_t_be_told(tmp_path, monkeypatch):
    fail_link(monkeypatch, errno.EPERM)
    real_replace, real_stat = os.replace, os.stat
    renamed = []

    def replaced_then_eio(*args, **kwargs):
        real_replace(*args, **kwargs)
        renamed.append(True)
        raise OSError(errno.EIO, os.strerror(errno.EIO))

    def eio_on_target(path, *args, **kwargs):
        if renamed and path == "new":
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_stat(path, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "replace", replaced_then_eio)
    monkeypatch.setattr(fileops.os, "stat", eio_on_target)
    with pytest.raises(fileops.MaybePublished):
        fileops.write(request_for(tmp_path / "new"))
    assert (tmp_path / "new").read_bytes() == b"contents"


def test_the_child_names_the_writes_a_case_insensitive_directory_takes_for_its_file(tmp_path, monkeypatch):
    monkeypatch.setattr(fileops, "_folds", lambda directory, record: True)   # folds names (simulated)
    real_stat = os.stat
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]

    def case_insensitive(path, *args, **kwargs):   # Report.txt is report.txt here
        return real_stat("report.txt" if path == "Report.txt" else path, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "stat", case_insensitive)
    result = fileops.write({**request_for(tmp_path / "report.txt"),
                            fileops.VARIANTS: [[here, "Report.txt"], [here, "unrelated.txt"], [[0, 0], "Report.txt"]]})
    assert result["complete"] and result[fileops.ALIASES] == ["Report.txt"]


def test_the_child_names_a_write_under_another_unicode_form_on_a_folding_directory(tmp_path, monkeypatch):
    monkeypatch.setattr(fileops, "_folds", lambda directory, record: True)   # folds names (simulated)
    real_stat = os.stat
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]
    nfc, nfd = "CAF\u00c9", "Cafe\u0301"

    def folding(path, *args, **kwargs):   # an ext4 casefold directory: CAFÉ is Café here
        return real_stat(nfd if path == nfc else path, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "stat", folding)
    result = fileops.write({**request_for(tmp_path / nfd), fileops.VARIANTS: [[here, nfc]]})
    assert result[fileops.ALIASES] == [nfc]


def test_a_lookup_that_can_t_tell_counts_when_publishing_under_the_same_name_in_any_case(tmp_path, monkeypatch):
    monkeypatch.setattr(fileops, "_folds", lambda directory, record: None)   # can't tell whether it folds names
    real_stat = os.stat
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]

    def eio(path, *args, **kwargs):
        if path in ("Report.txt", "other.txt"):
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_stat(path, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "stat", eio)
    result = fileops.write({**request_for(tmp_path / "report.txt"),
                            fileops.VARIANTS: [[here, "Report.txt"], [here, "other.txt"]]})
    assert result[fileops.ALIASES] == ["Report.txt"]


def test_a_symlink_planted_at_the_write_s_name_is_never_followed(tmp_path):
    private = tmp_path / "private"
    private.write_bytes(b"secret")
    name = fileops.new_name()
    (tmp_path / name).symlink_to(private)   # at the name the first chunk will make
    with pytest.raises(OSError):
        fileops.write({**request_for(tmp_path / "new", final=False), fileops.NAME: name})
    assert private.read_bytes() == b"secret" and (tmp_path / name).is_symlink() and not (tmp_path / "new").exists()


def test_a_published_file_moved_before_the_alias_check_leaves_an_independent_write(tmp_path, monkeypatch):
    # Compared with the published file itself, not whatever its name holds now.
    (tmp_path / "probe").write_bytes(b"")
    if (tmp_path / "PROBE").exists():
        pytest.skip("the test directory ignores case")
    (tmp_path / "Report.txt").write_bytes(b"its own")
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]
    real_link = os.link

    def consumed(*args, **kwargs):   # a consumer takes it at once
        real_link(*args, **kwargs)
        os.rename(tmp_path / "report.txt", tmp_path / "taken")
    monkeypatch.setattr(fileops.os, "link", consumed)
    result = fileops.write({**request_for(tmp_path / "report.txt"), fileops.VARIANTS: [[here, "Report.txt"]]})
    assert result["complete"] and result[fileops.ALIASES] == []


def test_a_path_with_a_nul_is_refused_before_anything_is_made(tmp_path):
    with pytest.raises(fileops.NotWritten):
        fileops.write(request_for(Path(str(tmp_path / "a") + "\0b"), final=False))
    assert not leftovers(tmp_path)


def test_an_alias_check_that_fails_leaves_the_publication_as_it_is(tmp_path, monkeypatch):
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]
    real_stat = os.stat

    def eio(path, *args, **kwargs):
        if path == "New":
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_stat(path, *args, **kwargs)

    def broken(name):   # the check itself fails
        raise RuntimeError("unexpected")
    monkeypatch.setattr(fileops.os, "stat", eio)
    monkeypatch.setattr(fileops, "caseless", broken)
    result = fileops.write({**request_for(tmp_path / "new"), fileops.VARIANTS: [[here, "New"]]})
    assert result["complete"] and (tmp_path / "new").read_bytes() == b"contents"


def test_a_published_file_moved_onto_another_write_s_name_isn_t_that_write(tmp_path, monkeypatch):
    # On a case-sensitive directory a consumer renames incoming -> archive
    # before the check: the same inode, one link, but not a name that folds
    # to this one, so the archive write goes on.
    (tmp_path / "probe").write_bytes(b"")
    if (tmp_path / "PROBE").exists():
        pytest.skip("the test directory ignores case")
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]
    real_link = os.link

    def consumed(*args, **kwargs):
        real_link(*args, **kwargs)
        os.rename(tmp_path / "incoming", tmp_path / "archive")
    monkeypatch.setattr(fileops.os, "link", consumed)
    result = fileops.write({**request_for(tmp_path / "incoming"), fileops.VARIANTS: [[here, "archive"]]})
    assert result["complete"] and result[fileops.ALIASES] == []


def test_a_refused_write_whose_file_won_t_go_hands_it_to_the_service(tmp_path, monkeypatch, capsys):
    import io

    real_unlink = os.unlink

    def stuck(path, *args, dir_fd=None, **kwargs):
        if str(path).startswith(".musegadget-"):
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_unlink(path, *args, dir_fd=dir_fd, **kwargs)
    monkeypatch.setattr(fileops.os, "unlink", stuck)
    request = {"op": "write", **request_for(tmp_path / "new"), "sha256": "0" * 64}   # a checksum that fails
    monkeypatch.setattr(sys, "stdin", io.StringIO(json.dumps(request)))
    assert fileops.main() == 0
    result = json.loads(capsys.readouterr().out)
    assert not result["ok"] and result[fileops.LEFT]
    assert [result[fileops.UPLOAD]["name"]] == leftovers(tmp_path)


def test_a_published_alias_a_consumer_took_at_once_is_still_found(tmp_path, monkeypatch):
    # A case-insensitive directory (simulated) with Report.txt already there:
    # before publishing, report.txt is that entry; a consumer then takes the
    # replacement before the comparison after publishing.
    monkeypatch.setattr(fileops, "_folds", lambda directory, record: True)   # folds names (simulated)
    (tmp_path / "Report.txt").write_bytes(b"old")
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]
    real_stat, real_replace = os.stat, os.replace
    published = []

    def case_insensitive(path, *args, **kwargs):
        if path == "report.txt" and not published:
            path = "Report.txt"
        return real_stat(path, *args, **kwargs)

    def replaced_then_taken(src, dst, *args, **kwargs):
        real_replace(src, dst, *args, **kwargs)
        published.append(True)
        os.rename(tmp_path / "report.txt", tmp_path / "taken")
    monkeypatch.setattr(fileops.os, "stat", case_insensitive)
    monkeypatch.setattr(fileops.os, "replace", replaced_then_taken)
    result = fileops.write({**request_for(tmp_path / "report.txt", overwrite=True),
                            fileops.VARIANTS: [[here, "Report.txt"]]})
    assert result["complete"] and result[fileops.ALIASES] == ["Report.txt"]


def test_removing_a_write_whose_file_is_gone_still_removes_its_directory(tmp_path):
    drop = shared(tmp_path / "drop")
    request = request_for(drop / "new", final=False)
    record = fileops.write(request)[fileops.UPLOAD]
    (drop / record["dir"] / record["name"]).unlink()   # the file already gone
    parent = os.open(drop, os.O_RDONLY | os.O_DIRECTORY)
    directory = os.open(drop / record["dir"], os.O_RDONLY | os.O_DIRECTORY)
    try:
        assert fileops._remove(parent, directory, record)
    finally:
        os.close(directory)
        os.close(parent)
    assert not leftovers(drop)


def test_a_published_file_moved_onto_a_case_variant_write_s_name_isn_t_that_write(tmp_path, monkeypatch):
    # Case-sensitive: Report.txt and report.txt are two files, report.txt has
    # its own write going; a consumer renames the published Report.txt onto
    # report.txt before the check after publishing. Before, they were different.
    (tmp_path / "probe").write_bytes(b"")
    if (tmp_path / "PROBE").exists():
        pytest.skip("the test directory ignores case")
    (tmp_path / "Report.txt").write_bytes(b"one")
    (tmp_path / "report.txt").write_bytes(b"other")
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]
    real_replace = os.replace

    def replaced_then_moved(*args, **kwargs):
        real_replace(*args, **kwargs)
        os.rename(tmp_path / "Report.txt", tmp_path / "report.txt")
    monkeypatch.setattr(fileops.os, "replace", replaced_then_moved)
    result = fileops.write({**request_for(tmp_path / "Report.txt", overwrite=True),
                            fileops.VARIANTS: [[here, "report.txt"]]})
    assert result["complete"] and result[fileops.ALIASES] == []


def test_two_new_case_variant_names_stay_two_writes_when_a_consumer_renames_the_first(tmp_path, monkeypatch):
    # Neither Report.txt nor report.txt is there yet; a consumer lowercases
    # the published Report.txt at once. The directory keeps case apart.
    (tmp_path / "probe").write_bytes(b"")
    if (tmp_path / "PROBE").exists():
        pytest.skip("the test directory ignores case")
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]
    real_link = os.link

    def linked_then_lowercased(*args, **kwargs):
        real_link(*args, **kwargs)
        os.rename(tmp_path / "Report.txt", tmp_path / "report.txt")
    monkeypatch.setattr(fileops.os, "link", linked_then_lowercased)
    result = fileops.write({**request_for(tmp_path / "Report.txt"), fileops.VARIANTS: [[here, "report.txt"]]})
    assert result["complete"] and result[fileops.ALIASES] == []


def test_a_mount_that_forces_directories_open_keeps_no_directory_per_refused_write(tmp_path, monkeypatch):
    drop = shared(tmp_path / "drop")
    real_mkdir = os.mkdir

    def forced(name, mode=0o777, *, dir_fd=None):   # vfat or CIFS with dir_mode=0777
        real_mkdir(name, mode, dir_fd=dir_fd)
        os.chmod(name, 0o777, dir_fd=dir_fd)
    monkeypatch.setattr(fileops.os, "mkdir", forced)
    for _ in range(3):
        with pytest.raises(fileops.FileOpError, match="shared"):
            fileops.write(request_for(drop / "new"))
    assert not leftovers(drop)


def test_two_starts_for_a_new_name_on_a_folding_directory_are_one_write(tmp_path, monkeypatch):
    # Nothing at Report.txt or report.txt yet, on a directory that folds case:
    # the start under the other case takes the older write's place.
    monkeypatch.setattr(fileops, "_folds", lambda directory, record: True)   # folds names (simulated)
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]
    result = fileops.write({**request_for(tmp_path / "report.txt", final=False),
                            fileops.VARIANTS: [[here, "Report.txt"]]})
    assert result[fileops.ALIASES] == ["Report.txt"]
    monkeypatch.setattr(fileops, "_folds", lambda directory, record: None)   # the probe couldn't tell: as before
    result = fileops.write({**request_for(tmp_path / "other.txt", final=False),
                            fileops.VARIANTS: [[here, "OTHER.txt"]]})
    assert result[fileops.ALIASES] == []


def test_a_staging_directory_its_owner_can_t_open_isn_t_left_behind(tmp_path, monkeypatch):
    # A default ACL that gives the owner write and search but not read.
    if os.geteuid() == 0:
        pytest.skip("root opens any directory")
    drop = shared(tmp_path / "drop")
    real_mkdir = os.mkdir

    def unreadable(name, mode=0o777, *, dir_fd=None):
        real_mkdir(name, mode, dir_fd=dir_fd)
        os.chmod(name, 0o300, dir_fd=dir_fd)
    monkeypatch.setattr(fileops.os, "mkdir", unreadable)
    with pytest.raises(PermissionError):
        fileops.write(request_for(drop / "new"))
    assert not leftovers(drop)


def test_a_replacement_between_the_alias_lookups_on_a_folding_directory_still_retires_the_case_variant(tmp_path,
                                                                                                      monkeypatch):
    # Report.txt's write is pending; report.txt is replaced by another
    # process between the two lookups before publishing, so they see two
    # inodes for one entry: it is still the same entry.
    monkeypatch.setattr(fileops, "_folds", lambda directory, record: True)   # folds names (simulated)
    (tmp_path / "report.txt").write_bytes(b"old")
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]
    real_stat, replaced = os.stat, []

    def case_insensitive(path, *args, **kwargs):   # Report.txt is report.txt here
        result = real_stat("report.txt" if path == "Report.txt" else path, *args, **kwargs)
        if path == "report.txt" and kwargs.get("dir_fd") is not None and not replaced:
            (tmp_path / "other").write_bytes(b"someone else's")
            os.replace(tmp_path / "other", tmp_path / "report.txt")   # atomically, meanwhile
            replaced.append(True)
        return result
    monkeypatch.setattr(fileops.os, "stat", case_insensitive)
    result = fileops.write({**request_for(tmp_path / "report.txt", overwrite=True),
                            fileops.VARIANTS: [[here, "Report.txt"]]})
    assert replaced and result["complete"] and result[fileops.ALIASES] == ["Report.txt"]


def test_a_new_name_published_and_taken_at_once_on_a_folding_directory_retires_its_case_variant(tmp_path,
                                                                                                 monkeypatch):
    # Nothing at Report.txt (its write pending) or report.txt; the one-chunk
    # report.txt is moved away right after it is published.
    monkeypatch.setattr(fileops, "_folds", lambda directory, record: True)   # folds names (simulated)
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]
    real_link = os.link

    def linked_then_taken(*args, **kwargs):
        real_link(*args, **kwargs)
        os.rename(tmp_path / "report.txt", tmp_path / "taken")
    monkeypatch.setattr(fileops.os, "link", linked_then_taken)
    result = fileops.write({**request_for(tmp_path / "report.txt"), fileops.VARIANTS: [[here, "Report.txt"]]})
    assert result["complete"] and result[fileops.ALIASES] == ["Report.txt"]


def test_composed_and_decomposed_new_names_on_a_non_normalizing_folding_directory_are_two_writes(tmp_path,
                                                                                                 monkeypatch):
    # Case-insensitive but keeping Unicode forms apart (NTFS): the probe shows
    # ASCII case folding only.
    monkeypatch.setattr(fileops, "_folds", lambda directory, record: True)
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]
    result = fileops.write({**request_for(tmp_path / "Cafe\u0301", final=False),
                            fileops.VARIANTS: [[here, "Caf\u00e9"]]})
    assert result[fileops.ALIASES] == []


def test_a_staging_directory_that_can_t_be_looked_at_once_made_isn_t_left_behind(tmp_path, monkeypatch):
    drop = shared(tmp_path / "drop")
    real_mkdir, real_fstat, made = os.mkdir, os.fstat, []

    def mkdir(name, mode=0o777, *, dir_fd=None):
        real_mkdir(name, mode, dir_fd=dir_fd)
        made.append(True)

    def fstat(fd):   # an EIO on the directory just made
        info = real_fstat(fd)
        if made and stat.S_ISDIR(info.st_mode):
            made.clear()
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return info
    monkeypatch.setattr(fileops.os, "mkdir", mkdir)
    monkeypatch.setattr(fileops.os, "fstat", fstat)
    with pytest.raises(OSError):
        fileops.write(request_for(drop / "new"))
    assert not leftovers(drop)


def test_a_directory_at_the_path_is_refused_before_the_file_takes_any_mode(tmp_path, monkeypatch, umask022):
    (tmp_path / "target").mkdir(mode=0o700)
    real_fchmod, modes = os.fchmod, []

    def fchmod(fd, mode):
        modes.append(mode)
        return real_fchmod(fd, mode)
    monkeypatch.setattr(fileops.os, "fchmod", fchmod)
    with pytest.raises(fileops.FileOpError, match="directory"):
        fileops.write(request_for(tmp_path / "target", overwrite=True))
    assert all(mode & 0o077 == 0 for mode in modes) and not leftovers(tmp_path)


@pytest.mark.parametrize("target_mode, published", [(0o666, 0o644), (0o600, 0o600)])
def test_an_overwritten_symlink_s_target_caps_the_mode_never_widening_it(tmp_path, umask022, target_mode,
                                                                          published):
    # A planted link to a 0666 file can't widen it; a link to a private file
    # (a managed .netrc) stays private.
    (tmp_path / "elsewhere").write_bytes(b"theirs")
    os.chmod(tmp_path / "elsewhere", target_mode)
    (tmp_path / "target").symlink_to(tmp_path / "elsewhere")
    assert fileops.write(request_for(tmp_path / "target", overwrite=True))["complete"]
    assert stat.S_IMODE(os.lstat(tmp_path / "target").st_mode) == published


def test_an_overwrite_takes_no_mode_from_another_account_s_file(tmp_path, monkeypatch, umask022):
    (tmp_path / "target").write_bytes(b"theirs")
    os.chmod(tmp_path / "target", 0o666)
    real_stat = os.stat

    def theirs(path, *args, **kwargs):   # planted by another account
        info = real_stat(path, *args, **kwargs)
        if path == "target":
            return os.stat_result((*info[:4], info.st_uid + 1, *info[5:10]))
        return info
    monkeypatch.setattr(fileops.os, "stat", theirs)
    assert fileops.write(request_for(tmp_path / "target", overwrite=True))["complete"]
    assert stat.S_IMODE(os.lstat(tmp_path / "target").st_mode) == 0o644


def test_a_unicode_form_alias_on_a_case_sensitive_normalizing_directory_is_still_found(tmp_path, monkeypatch):
    # Case-sensitive but normalizing (ZFS formD): the decomposed name is the
    # composed one's entry, which the identity shows.
    monkeypatch.setattr(fileops, "_folds", lambda directory, record: False)
    nfc, nfd = "Caf\u00e9", "Cafe\u0301"
    (tmp_path / nfc).write_bytes(b"there")
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]
    real_stat = os.stat

    def normalizing(path, *args, **kwargs):
        return real_stat(nfc if path == nfd else path, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "stat", normalizing)
    result = fileops.write({**request_for(tmp_path / nfc, overwrite=True), fileops.VARIANTS: [[here, nfd]]})
    assert result["complete"] and result[fileops.ALIASES] == [nfd]


def test_an_overwrite_of_another_account_s_private_file_stays_private(tmp_path, monkeypatch, umask022):
    (tmp_path / "target").write_bytes(b"root's")
    os.chmod(tmp_path / "target", 0o600)
    real_stat = os.stat

    def roots(path, *args, **kwargs):   # installed by root
        info = real_stat(path, *args, **kwargs)
        if path == "target":
            return os.stat_result((*info[:4], 0 if os.geteuid() else 1, *info[5:10]))
        return info
    monkeypatch.setattr(fileops.os, "stat", roots)
    assert fileops.write(request_for(tmp_path / "target", overwrite=True))["complete"]
    assert stat.S_IMODE(os.lstat(tmp_path / "target").st_mode) == 0o600


def test_the_kelvin_sign_on_a_case_sensitive_normalizing_directory_is_still_k(tmp_path, monkeypatch):
    # U+212A decomposes canonically to K: a normalizing directory takes it for
    # K.txt, whatever its case probe says.
    monkeypatch.setattr(fileops, "_folds", lambda directory, record: False)
    kelvin = "\u212a.txt"
    (tmp_path / "K.txt").write_bytes(b"there")
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]
    real_stat = os.stat

    def normalizing(path, *args, **kwargs):
        return real_stat("K.txt" if path == kelvin else path, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "stat", normalizing)
    result = fileops.write({**request_for(tmp_path / "K.txt", overwrite=True), fileops.VARIANTS: [[here, kelvin]]})
    assert result["complete"] and result[fileops.ALIASES] == [kelvin]


def test_a_staging_file_is_owner_only_until_the_final_chunk(tmp_path, service, umask022):
    target = tmp_path / "target"
    target.write_bytes(b"old")
    target.chmod(0o664)
    service.send(request_for(target, data=b"first", final=False, overwrite=True))
    staged = [p for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]
    assert len(staged) == 1 and stat.S_IMODE(staged[0].stat().st_mode) == 0o600


def test_a_consumer_s_chmod_right_after_an_overwrite_is_never_widened_back(tmp_path, monkeypatch, umask022):
    # The consumer makes the file private the moment it lands (after any look
    # the service takes at it): nothing changes its mode after that.
    target = tmp_path / "target"
    target.write_bytes(b"old")
    target.chmod(0o664)
    real_replace, real_fstat, real_fchmod = os.replace, os.fstat, os.fchmod
    published, consumed, after = [], [], []

    def replace(*args, **kwargs):
        real_replace(*args, **kwargs)
        published.append(True)

    def fstat(fd):
        info = real_fstat(fd)
        if published and stat.S_ISREG(info.st_mode) and not consumed:
            target.chmod(0o600)
            consumed.append(True)
        return info

    def fchmod(fd, mode):
        if published:
            after.append(mode)
        return real_fchmod(fd, mode)
    monkeypatch.setattr(fileops.os, "replace", replace)
    monkeypatch.setattr(fileops.os, "fstat", fstat)
    monkeypatch.setattr(fileops.os, "fchmod", fchmod)
    assert fileops.write(request_for(target, overwrite=True))["complete"]
    if not consumed:
        target.chmod(0o600)
    assert not after and stat.S_IMODE(target.stat().st_mode) == 0o600


def test_a_symlink_to_a_private_fifo_caps_the_replacement_s_mode(tmp_path, umask022):
    os.mkfifo(tmp_path / "pipe", 0o600)
    os.chmod(tmp_path / "pipe", 0o600)
    target = tmp_path / "link"
    target.symlink_to("pipe")
    assert fileops.write(request_for(target, overwrite=True))["complete"]
    assert stat.S_ISREG(target.lstat().st_mode) and stat.S_IMODE(target.stat().st_mode) == 0o600


def test_an_owned_private_fifo_at_the_name_caps_the_replacement_s_mode(tmp_path, umask022):
    target = tmp_path / "pipe"
    os.mkfifo(target, 0o600)
    os.chmod(target, 0o600)
    assert fileops.write(request_for(target, overwrite=True))["complete"]
    assert stat.S_ISREG(target.lstat().st_mode) and stat.S_IMODE(target.stat().st_mode) == 0o600


def test_a_start_refused_whose_file_won_t_go_hands_it_to_the_service(tmp_path, monkeypatch, capsys):
    import io

    real_fchmod, real_unlink = os.fchmod, os.unlink

    def mount_sets_its_own(fd, mode):   # vfat fmask=0111: the file stays writable by others
        return real_fchmod(fd, 0o666)

    def stuck(path, *args, dir_fd=None, **kwargs):
        if str(path).startswith(".musegadget-"):
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_unlink(path, *args, dir_fd=dir_fd, **kwargs)
    monkeypatch.setattr(fileops.os, "fchmod", mount_sets_its_own)
    monkeypatch.setattr(fileops.os, "unlink", stuck)
    monkeypatch.setattr(sys, "stdin", io.StringIO(json.dumps({"op": "write", **request_for(tmp_path / "new")})))
    assert fileops.main() == 0
    result = json.loads(capsys.readouterr().out)
    assert not result["ok"] and result[fileops.LEFT]
    assert [result[fileops.UPLOAD]["name"]] == leftovers(tmp_path)


def test_a_mode_that_can_t_be_read_never_widens_a_private_file(tmp_path, monkeypatch, umask022):
    target = tmp_path / "secret"
    target.write_bytes(b"old")
    target.chmod(0o600)
    real_stat = os.stat

    def remote_error(path, *args, **kwargs):   # a one-off protocol error from a network file system
        if path == "secret":
            raise OSError(errno.EPROTO, os.strerror(errno.EPROTO))
        return real_stat(path, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "stat", remote_error)
    with pytest.raises(fileops.NotWritten):
        fileops.write(request_for(target, overwrite=True))
    assert target.read_bytes() == b"old" and stat.S_IMODE(target.stat().st_mode) == 0o600
    monkeypatch.setattr(fileops.os, "stat", real_stat)
    assert fileops.write(request_for(target, overwrite=True))["complete"]
    assert stat.S_IMODE(target.stat().st_mode) == 0o600


def test_without_overwrite_an_existing_private_target_keeps_the_refused_file_private(tmp_path, monkeypatch,
                                                                                     umask022):
    target = tmp_path / "secret"
    target.write_bytes(b"theirs")
    target.chmod(0o600)
    real_link, at_link = os.link, []

    def link(src, dst, *args, src_dir_fd=None, **kwargs):
        at_link.append(stat.S_IMODE(os.stat(src, dir_fd=src_dir_fd, follow_symlinks=False).st_mode))
        return real_link(src, dst, *args, src_dir_fd=src_dir_fd, **kwargs)
    monkeypatch.setattr(fileops.os, "link", link)
    with pytest.raises(fileops.FileOpError, match="exists"):
        fileops.write(request_for(target))
    assert at_link == [0o600] and target.read_bytes() == b"theirs" and not leftovers(tmp_path)


def test_a_replayed_link_a_consumer_moved_at_once_can_t_be_told_and_keeps_its_mode(tmp_path, monkeypatch,
                                                                                  umask022):
    target, taken = tmp_path / "new", tmp_path / "taken"
    real_link = os.link

    def linked_moved_then_replayed(*args, **kwargs):   # the reply was lost and the retry saw the name taken
        real_link(*args, **kwargs)
        os.rename(target, taken)
        raise FileExistsError(errno.EEXIST, os.strerror(errno.EEXIST))
    monkeypatch.setattr(fileops.os, "link", linked_moved_then_replayed)
    with pytest.raises(fileops.FileOpError, match="couldn't tell"):
        fileops.write(request_for(target))
    assert taken.read_bytes() == b"contents" and stat.S_IMODE(taken.stat().st_mode) == 0o644


def test_a_late_link_error_after_a_consumer_took_the_file_leaves_its_mode(tmp_path, monkeypatch, umask022):
    target, taken = tmp_path / "new", tmp_path / "taken"
    real_link = os.link

    def linked_taken_then_interrupted(*args, **kwargs):
        real_link(*args, **kwargs)
        os.rename(target, taken)
        os.chmod(taken, 0o640)   # the consumer's own mode
        raise InterruptedError(errno.EINTR, os.strerror(errno.EINTR))
    monkeypatch.setattr(fileops.os, "link", linked_taken_then_interrupted)
    with pytest.raises(fileops.FileOpError, match="couldn't tell"):
        fileops.write(request_for(target))
    assert taken.read_bytes() == b"contents" and stat.S_IMODE(taken.stat().st_mode) == 0o640


def test_a_failed_rename_after_a_backup_linked_the_file_leaves_the_backup_whole(tmp_path, monkeypatch, umask022):
    target, backup = tmp_path / "out", tmp_path / "backup"
    target.write_bytes(b"old")
    target.chmod(0o644)

    def backed_up_then_full(src, dst, *args, src_dir_fd=None, **kwargs):
        os.link(src, backup, src_dir_fd=src_dir_fd, follow_symlinks=False)   # a backup tool, meanwhile
        raise OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))
    monkeypatch.setattr(fileops.os, "replace", backed_up_then_full)
    with pytest.raises(fileops.FileOpError, match="from the start") as raised:
        fileops.write(request_for(target, overwrite=True))
    assert not isinstance(raised.value, fileops.NotWritten)
    assert backup.read_bytes() == b"contents" and stat.S_IMODE(backup.stat().st_mode) == 0o644
    assert target.read_bytes() == b"old" and not leftovers(tmp_path)


@pytest.mark.parametrize("where", ["private", "shared"])
def test_a_create_whose_reply_is_lost_leaves_no_staging_entry(tmp_path, monkeypatch, where):
    # A network file system makes the file (or the write's subdirectory) and
    # then reports ETIMEDOUT.
    target_dir = tmp_path if where == "private" else shared(tmp_path / "drop", 0o777)
    real_open, real_mkdir = os.open, os.mkdir

    def made_then_lost(path, flags, *args, **kwargs):
        fd = real_open(path, flags, *args, **kwargs)
        if str(path).startswith(".musegadget-") and flags & os.O_CREAT:
            os.close(fd)
            raise TimeoutError(errno.ETIMEDOUT, os.strerror(errno.ETIMEDOUT))
        return fd

    def mkdir_then_lost(path, *args, **kwargs):
        real_mkdir(path, *args, **kwargs)
        if str(path).startswith(".musegadget-"):
            raise TimeoutError(errno.ETIMEDOUT, os.strerror(errno.ETIMEDOUT))
    monkeypatch.setattr(fileops.os, "open", made_then_lost)
    monkeypatch.setattr(fileops.os, "mkdir", mkdir_then_lost)
    with pytest.raises(OSError):
        fileops.write(request_for(target_dir / "out"))
    assert not leftovers(target_dir)


def test_a_name_too_long_for_the_file_system_is_refused_once(tmp_path, service):
    target = tmp_path / ("n" * 256)
    service.send(request_for(target, final=False))
    with pytest.raises(fileops.FileOpError, match="too long") as raised:
        service.send(request_for(target, offset=8))
    assert not isinstance(raised.value, fileops.NotWritten) and not leftovers(tmp_path)


def test_the_alias_check_never_looks_up_a_name_that_can_t_be_this_one_s(tmp_path, monkeypatch):
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]
    real_stat, looked = os.stat, []

    def stat_(path, *args, **kwargs):
        looked.append(path)
        if path == "archive":   # a stalled lookup
            raise AssertionError("looked up an unrelated name")
        return real_stat(path, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "stat", stat_)
    result = fileops.write({**request_for(tmp_path / "photo"), fileops.VARIANTS: [[here, "archive"]]})
    assert result["complete"] and "archive" not in looked


def test_a_checksum_failure_discards_the_write(tmp_path, service):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    with pytest.raises(fileops.FileOpError, match="sha256 mismatch"):
        service.send(request_for(target, offset=8, sha256="00"))
    assert not target.exists() and not leftovers(tmp_path)


def test_a_rename_that_published_despite_its_error_completes(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False, overwrite=True))
    real_replace = os.replace

    def published_then_eio(*args, **kwargs):
        real_replace(*args, **kwargs)
        raise OSError(errno.EIO, os.strerror(errno.EIO))
    monkeypatch.setattr(fileops.os, "replace", published_then_eio)
    assert service.send(request_for(target, offset=8, overwrite=True))["complete"]
    assert target.read_bytes() == b"contentscontents" and not leftovers(tmp_path)


def test_a_link_that_published_despite_its_error_completes(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real_link = os.link

    def linked_then_eio(*args, **kwargs):
        real_link(*args, **kwargs)
        raise OSError(errno.EIO, os.strerror(errno.EIO))
    monkeypatch.setattr(fileops.os, "link", linked_then_eio)
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents" and not leftovers(tmp_path)


@pytest.mark.parametrize("code", [errno.EIO, errno.ESTALE], ids=errno.errorcode.get)
def test_a_lost_link_reply_then_a_consumer_that_removes_it_touches_nothing(tmp_path, service, monkeypatch, code):
    target = tmp_path / "new"
    real_link = os.link
    held = []

    def link_then_consume(*args, **kwargs):
        real_link(*args, **kwargs)
        held.append(os.open(target, os.O_RDONLY))
        os.unlink(target)
        target.write_bytes(b"someone else's")
        raise OSError(code, os.strerror(code))
    service.send(request_for(target, final=False))
    monkeypatch.setattr(fileops.os, "link", link_then_consume)
    try:
        with pytest.raises(fileops.FileOpError, match="couldn't tell"):
            service.send(request_for(target, offset=8))
        os.lseek(held[0], 0, os.SEEK_SET)
        assert os.read(held[0], 64) == b"contentscontents"
    finally:
        for fd in held:
            os.close(fd)


def test_a_lost_reply_after_publishing_without_hard_links_completes(tmp_path, monkeypatch):
    fail_link(monkeypatch, errno.EPERM)
    real_replace = os.replace

    def replaced_then_eio(*args, **kwargs):
        real_replace(*args, **kwargs)
        raise OSError(errno.EIO, os.strerror(errno.EIO))
    monkeypatch.setattr(fileops.os, "replace", replaced_then_eio)
    target = tmp_path / "new"
    assert fileops.write(request_for(target))["complete"]   # the file at the name is the write's: published
    umask = os.umask(0)
    os.umask(umask)
    assert target.read_bytes() == b"contents" and stat.S_IMODE(target.stat().st_mode) == 0o644 & ~umask
    assert not leftovers(tmp_path)


def test_a_publication_that_can_t_be_confirmed_leaves_the_mode_alone(tmp_path, monkeypatch):
    fail_link(monkeypatch, errno.EPERM)
    real_replace = os.replace

    def replaced_moved_then_eio(*args, **kwargs):
        real_replace(*args, **kwargs)
        os.rename(tmp_path / "new", tmp_path / "taken")   # a consumer took it at once
        raise OSError(errno.EACCES, os.strerror(errno.EACCES))   # and an error that isn't one that may pass
    monkeypatch.setattr(fileops.os, "replace", replaced_moved_then_eio)
    with pytest.raises(fileops.MaybePublished):   # neither name is the write's file
        fileops.write(request_for(tmp_path / "new"))
    assert (tmp_path / "taken").read_bytes() == b"contents"


# -- Modes ----------------------------------------------------------------------------


def test_a_replaced_program_can_be_run_the_instant_it_lands(tmp_path, monkeypatch):
    target = tmp_path / "tool"
    target.write_bytes(b"#!/bin/sh\nexit 1\n")
    target.chmod(0o755)
    real_replace = os.replace
    ran = []

    def replace(*args, **kwargs):
        real_replace(*args, **kwargs)
        ran.append(subprocess.run([str(target)]).returncode)   # no ETXTBSY: nothing has it open to write
    monkeypatch.setattr(fileops.os, "replace", replace)
    request = request_for(target, overwrite=True, data_b64=b64(b"#!/bin/sh\nexit 0\n"))
    assert fileops.write(request)["complete"]
    assert ran == [0] and stat.S_IMODE(target.stat().st_mode) == 0o755


def test_a_group_writable_target_is_replaced_with_its_mode_and_nothing_after(tmp_path, monkeypatch, umask022):
    target = tmp_path / "shared.txt"
    target.write_bytes(b"old")
    target.chmod(0o664)
    real_fchmod = os.fchmod
    after, published = [], []
    real_replace = os.replace

    def replace(*args, **kwargs):
        published.append(stat.S_IMODE(os.stat(args[0], dir_fd=kwargs["src_dir_fd"]).st_mode))
        return real_replace(*args, **kwargs)

    def fchmod(fd, mode):
        if published:
            after.append(mode)
        return real_fchmod(fd, mode)
    monkeypatch.setattr(fileops.os, "replace", replace)
    monkeypatch.setattr(fileops.os, "fchmod", fchmod)
    assert fileops.write(request_for(target, overwrite=True))["complete"]
    assert published == [0o664] and not after and stat.S_IMODE(target.stat().st_mode) == 0o664


def test_a_consumer_s_mode_after_an_overwrite_is_left_alone(tmp_path, monkeypatch):
    target = tmp_path / "out"
    target.write_bytes(b"old")
    target.chmod(0o644)
    real_replace = os.replace

    def consumed(*args, **kwargs):
        real_replace(*args, **kwargs)
        os.chmod(target, 0o600)
    monkeypatch.setattr(fileops.os, "replace", consumed)
    assert fileops.write(request_for(target, overwrite=True))["complete"]
    assert stat.S_IMODE(target.stat().st_mode) == 0o600


@pytest.mark.parametrize("refusal", ["link onto an existing file", "rename refused in a sticky directory"])
def test_a_refused_publication_leaves_the_staging_file_owner_only(tmp_path, monkeypatch, umask022, refusal):
    # It takes its mode right before it is published, as main did; refused,
    # it is owner-only again (here its removal fails too, so it can be seen).
    drop = tmp_path / "drop"
    drop.mkdir()
    real_unlink, real_link, published_as = os.unlink, os.link, []

    def mode_of(src, src_dir_fd):
        published_as.append(stat.S_IMODE(os.stat(src, dir_fd=src_dir_fd, follow_symlinks=False).st_mode))
    if refusal.startswith("link"):
        (drop / "out").write_bytes(b"theirs")
        request = request_for(drop / "out")

        def link(src, dst, *args, src_dir_fd=None, **kwargs):
            mode_of(src, src_dir_fd)
            return real_link(src, dst, *args, src_dir_fd=src_dir_fd, **kwargs)
        monkeypatch.setattr(fileops.os, "link", link)
    else:
        drop.chmod(0o1777)
        (drop / "out").write_bytes(b"old")
        (drop / "out").chmod(0o644)
        request = request_for(drop / "out", overwrite=True)

        def refused(src, dst, *args, src_dir_fd=None, **kwargs):   # sticky rules: another account's file
            mode_of(src, src_dir_fd)
            raise OSError(errno.EPERM, os.strerror(errno.EPERM))
        monkeypatch.setattr(fileops.os, "replace", refused)

    def stuck(path, *args, dir_fd=None, **kwargs):
        if str(path).startswith(".musegadget-"):
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_unlink(path, *args, dir_fd=dir_fd, **kwargs)
    monkeypatch.setattr(fileops.os, "unlink", stuck)
    with pytest.raises((fileops.FileOpError, OSError)):
        fileops.write(request)
    staged = leftovers(drop)
    assert published_as == [0o644]   # its mode before the link or rename, as on main
    assert len(staged) == 1 and stat.S_IMODE((drop / staged[0]).stat().st_mode) == 0o600


def test_without_overwrite_a_file_a_consumer_moved_keeps_its_mode(tmp_path, monkeypatch):
    target = tmp_path / "out"
    archive = tmp_path / "taken"
    real_link = os.link

    def consumed(*args, **kwargs):
        real_link(*args, **kwargs)
        os.rename(target, archive)
        os.chmod(archive, 0o640)   # its own mode
    monkeypatch.setattr(fileops.os, "link", consumed)
    assert fileops.write(request_for(target))["complete"]
    assert stat.S_IMODE(archive.stat().st_mode) == 0o640


def test_a_write_s_file_opened_to_other_accounts_is_given_up(tmp_path, service):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    [name] = leftovers(tmp_path)
    (tmp_path / name).chmod(0o666)
    with pytest.raises(fileops.FileOpError) as raised:
        service.send(request_for(target, offset=8))
    assert not isinstance(raised.value, fileops.NotWritten) and not target.exists()


def test_a_start_that_can_t_tell_counts_a_write_of_the_name_in_another_case(tmp_path, monkeypatch):
    # A case-insensitive directory whose existing target has another link:
    # Report.txt is that entry, so it counts.
    monkeypatch.setattr(fileops, "_folds", lambda directory, record: True)   # folds names (simulated)
    (tmp_path / "report.txt").write_bytes(b"there")
    os.link(tmp_path / "report.txt", tmp_path / "backup")
    real_stat = os.stat
    here = [os.stat(tmp_path).st_dev, os.stat(tmp_path).st_ino]

    def case_insensitive(path, *args, **kwargs):
        return real_stat("report.txt" if path == "Report.txt" else path, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "stat", case_insensitive)
    result = fileops.write({**request_for(tmp_path / "report.txt", final=False),
                            fileops.VARIANTS: [[here, "Report.txt"], [here, "backup"]]})
    assert result[fileops.ALIASES] == ["Report.txt"]


def test_an_error_reading_the_replaced_file_s_mode_that_may_pass_is_retried(tmp_path, service, monkeypatch):
    target = tmp_path / "out"
    target.write_bytes(b"old")
    target.chmod(0o600)
    service.send(request_for(target, final=False, overwrite=True))
    real_stat = os.stat
    armed = [True]

    def eio(path, *args, **kwargs):
        if armed[0] and path == "out":
            armed[0] = False
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_stat(path, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "stat", eio)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8, overwrite=True))
    assert service.send(request_for(target, offset=8, overwrite=True))["complete"]
    assert stat.S_IMODE(target.stat().st_mode) == 0o600


@pytest.mark.skipif(os.geteuid() == 0, reason="root ignores directory permissions")
def test_a_symlink_into_a_closed_directory(tmp_path):
    closed = tmp_path / "closed"
    closed.mkdir()
    (closed / "real").write_bytes(b"x")
    target = tmp_path / "link"
    target.symlink_to(closed / "real")
    closed.chmod(0)
    try:
        with pytest.raises(fileops.FileOpError, match="exists"):   # without overwrite: the collision
            fileops.write(request_for(target))
        assert fileops.write(request_for(target, overwrite=True))["complete"]   # with: the new file's mode
    finally:
        closed.chmod(0o700)
    assert not target.is_symlink() and target.read_bytes() == b"contents"


# -- Letting go of a write ----------------------------------------------------------


@pytest.mark.parametrize("where", ["private", "shared"])
def test_a_write_let_go_of_is_removed(tmp_path, service, where):
    drop = shared(tmp_path / "drop") if where == "shared" else tmp_path
    target = drop / "new"
    service.send(request_for(target, final=False))
    fileops.drop({"path": str(target), fileops.UPLOAD: service.uploads[str(target)]})
    assert not leftovers(drop)


def test_letting_go_leaves_another_file_at_the_name_alone(tmp_path, service):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    [name] = leftovers(tmp_path)
    (tmp_path / name).rename(tmp_path / "aside")   # kept, so its inode can't be reused
    (tmp_path / name).write_bytes(b"someone's")
    fileops.drop({"path": str(target), fileops.UPLOAD: service.uploads[str(target)]})
    assert (tmp_path / name).read_bytes() == b"someone's"


def test_a_record_muse_made_up_names_nothing(tmp_path):
    (tmp_path / "victim").write_bytes(b"x")
    for record in ({"dir": "", "name": "victim", "file": [0, 0], "sub": None}, {"dir": "../x"}, "nope"):
        with pytest.raises(fileops.FileOpError, match="no write in progress"):
            fileops.write(request_for(tmp_path / "new", offset=1, **{fileops.UPLOAD: record}))
    assert (tmp_path / "victim").read_bytes() == b"x"
