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
from pathlib import Path

import pytest

from musegadget import fileops

# Source-owned inert wrapper pauses the real publication primitive. No production
# algorithm is copied: all checks, chunking, checksum and mode logic are fileops.write.
CHILD = """import json, sys
from musegadget import fileops
request = json.loads(sys.stdin.readline())
upload = request.pop(fileops.UPLOAD, None)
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
    result = {"ok": True, "payload": fileops.write(request, upload=upload)}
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
        assert not leftovers(tmp_path)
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


def leftovers(directory):
    """What a write left in a directory besides its target."""
    return sorted(p.name for p in Path(directory).iterdir() if p.name.startswith(".musegadget-"))


class Service:
    """Each write's directory and file held open between chunks, by path, as
    Executor.file_op holds them."""

    def __init__(self):
        self.uploads = {}

    def send(self, request):
        path, first = request["path"], not request.get("offset")
        held = self.uploads.get(path)
        kept = []
        try:
            result = fileops.write(request, upload=None if first else held,
                                   keep=lambda p, d, f, n, t: kept.append(
                                       {"parent": p, "dir": d, "file": f, "name": n, "tail": t}))
        except fileops.NotWritten:
            raise
        except Exception:
            if not first:
                self.forget(path)
            raise
        if first and held:
            fileops._drop(held)   # taken over, as the executor drops it
        if kept:
            self.forget(path)
            self.uploads[path] = kept[0]
        elif result["complete"]:
            self.forget(path)
        return result

    def forget(self, path):
        upload = self.uploads.pop(path, None)
        if upload:
            for key in ("parent", "dir", "file"):
                os.close(upload[key])

    def close(self):
        for path in list(self.uploads):
            self.forget(path)


@pytest.fixture
def service():
    held = Service()
    yield held
    held.close()


def b64(data):
    return base64.b64encode(data).decode()


def test_a_write_s_partial_is_private_in_a_directory_of_its_own(tmp_path, service):
    umask = os.umask(0)
    try:
        service.send(request_for(tmp_path / "new", final=False))
    finally:
        os.umask(umask)
    [name] = leftovers(tmp_path)
    directory = tmp_path / name
    assert stat.S_IMODE(directory.lstat().st_mode) == 0o700
    assert [p.name for p in directory.iterdir()] == ["partial"]
    assert stat.S_IMODE((directory / "partial").lstat().st_mode) == 0o600
    assert service.send(request_for(tmp_path / "new", offset=8))["complete"]
    assert (tmp_path / "new").read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


def test_each_write_gets_a_directory_of_its_own(tmp_path):
    first = Service()
    second = Service()
    try:
        first.send(request_for(tmp_path / "a", final=False))
        second.send(request_for(tmp_path / "a", final=False))
        assert len(leftovers(tmp_path)) == 2
    finally:
        first.close()
        second.close()


@pytest.mark.parametrize("planted", ["symlink", "file", "directory"])
def test_nothing_planted_beside_the_target_is_written_through(tmp_path, service, planted):
    # The old fixed partial name means nothing now.
    victim = tmp_path / "victim"
    victim.write_bytes(b"secret")
    victim.chmod(0o600)
    old = tmp_path / ".report.txt.musegadget-partial"
    if planted == "symlink":
        old.symlink_to(victim)
    elif planted == "file":
        old.write_bytes(b"theirs")
    else:
        old.mkdir()
    assert service.send(request_for(tmp_path / "report.txt"))["complete"]
    assert (tmp_path / "report.txt").read_bytes() == b"contents"
    assert victim.read_bytes() == b"secret"
    assert os.path.lexists(old)


@pytest.mark.parametrize("swap", ["symlink", "renamed directory", "empty directory"])
def test_a_write_s_directory_swapped_between_chunks_is_not_followed(tmp_path, service, swap):
    # Something is put at the write's directory name between two chunks: the
    # write goes on in its own directory, wherever that went, publishes its
    # own file and leaves the thing at the name alone.
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    [name] = leftovers(tmp_path)
    (tmp_path / name).rename(tmp_path / "set-aside")
    private = tmp_path / "private"
    private.mkdir(mode=0o700)
    (private / "partial").write_bytes(b"theirs!!")
    if swap == "symlink":
        (tmp_path / name).symlink_to(private)
    elif swap == "renamed directory":
        private.rename(tmp_path / name)
        private = tmp_path / name
    else:
        (tmp_path / name).mkdir()
    assert service.send(request_for(target, offset=8, data_b64=""))["complete"]
    assert target.read_bytes() == b"contents"
    if swap != "empty directory":
        assert (private / "partial").read_bytes() == b"theirs!!"
    assert os.path.lexists(tmp_path / name)


def test_a_partial_moved_out_of_its_directory_is_no_longer_the_write_s(tmp_path, service):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    [name] = leftovers(tmp_path)
    moved = tmp_path / "moved"
    (tmp_path / name / "partial").rename(moved)
    with pytest.raises(fileops.FileOpError, match="not this write's"):
        service.send(request_for(target, offset=8))
    assert moved.read_bytes() == b"contents"
    assert stat.S_IMODE(moved.stat().st_mode) == 0o600
    assert not target.exists()


def test_a_later_chunk_needs_the_service_s_descriptors(tmp_path, service):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    [name] = leftovers(tmp_path)
    info = (tmp_path / name / "partial").stat()
    for upload in (None, {"parent": 0, "dir": 0, "file": 1, "name": name, "tail": "new"},
                   [info.st_dev, info.st_ino]):
        with pytest.raises(fileops.FileOpError, match="no write in progress|not this write's"):
            fileops.write(request_for(target, offset=8), upload=upload)
    assert not target.exists()


def _paused_writer(params, upload=None):
    """A fileops.write child that stops just before it publishes, until told to go on."""
    env = {"PATH": "/usr/bin:/bin", "PYTHONPATH": str(Path(fileops.__file__).parent.parent)}
    passed = (upload["parent"], upload["dir"], upload["file"]) if upload else ()
    child = subprocess.Popen(
        [sys.executable, "-c", CHILD], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, text=True, env=env, pass_fds=passed,
    )
    child.stdin.write(json.dumps({**params, fileops.UPLOAD: upload}) + "\n")
    child.stdin.flush()
    ready, _, _ = select.select([child.stdout], [], [], 5)
    assert ready, "child never reached publication barrier"
    assert child.stdout.readline().strip() == "READY"
    return child


def test_a_write_publishes_exactly_the_file_it_hashed(tmp_path, service):
    # Just before the rename, the write's directory is moved aside and a
    # private file of this account's is put in its place: the rename goes
    # through the write's own directory, not the name.
    target = tmp_path / "destination"
    service.send(request_for(target, final=False, overwrite=True))
    [name] = leftovers(tmp_path)
    paused = _paused_writer(request_for(target, offset=8, data_b64=b64(b"!"), overwrite=True),
                            upload=service.uploads[str(target)])
    try:
        (tmp_path / name).rename(tmp_path / "aside")
        impostor = tmp_path / name
        impostor.mkdir(mode=0o700)
        (impostor / "partial").write_bytes(b"theirs")
        paused.stdin.write("publish\n")
        paused.stdin.flush()
        output, stderr = paused.communicate(timeout=5)
        result = json.loads(output)
        assert result["ok"], (result, stderr)
        assert result["payload"]["sha256"] == hashlib.sha256(b"contents!").hexdigest()
        assert target.read_bytes() == b"contents!"
        assert (impostor / "partial").read_bytes() == b"theirs"
    finally:
        if paused.poll() is None:
            paused.kill()
            paused.wait(timeout=5)


def test_two_writes_to_one_target_each_publish_their_own(tmp_path):
    first, second = Service(), Service()
    try:
        target = tmp_path / "new"
        first.send(request_for(target, final=False, overwrite=True, data_b64=b64(b"aaaa")))
        second.send(request_for(target, final=False, overwrite=True, data_b64=b64(b"bbbb")))
        done = first.send(request_for(target, offset=4, overwrite=True, data_b64=b64(b"AAAA")))
        assert done["sha256"] == hashlib.sha256(b"aaaaAAAA").hexdigest()
        assert target.read_bytes() == b"aaaaAAAA"
        second.send(request_for(target, offset=4, overwrite=True, data_b64=b64(b"BBBB")))
        assert target.read_bytes() == b"bbbbBBBB"
    finally:
        first.close()
        second.close()


def test_a_destination_directory_swapped_between_chunks_gets_nothing(tmp_path, service):
    # Between chunks, the target's directory is moved aside and a link to a
    # private directory of this account's put at its path: the write still
    # publishes into the directory it started in.
    shared = tmp_path / "shared"
    shared.mkdir()
    private = tmp_path / "private"
    private.mkdir(mode=0o700)
    service.send(request_for(shared / "authorized_keys", final=False, overwrite=False))
    shared.rename(tmp_path / "aside")
    shared.symlink_to(private)
    assert service.send(request_for(shared / "authorized_keys", offset=8, overwrite=False))["complete"]
    assert not (private / "authorized_keys").exists()
    assert (tmp_path / "aside" / "authorized_keys").read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path / "aside")


@pytest.mark.parametrize("victim_mode", [0o700, 0o555, 0o600])
def test_a_directory_swapped_in_before_it_is_opened_is_left_whole(tmp_path, service, monkeypatch,
                                                                 victim_mode):
    # Another account renames a non-empty directory of this account's to
    # the new directory's name before the write opens it.
    mkdir = os.mkdir
    victim = tmp_path / "victim"
    victim.mkdir(mode=0o700)
    (victim / "partial").write_bytes(b"keep me")
    (victim / "partial").chmod(0o400)
    victim.chmod(victim_mode)

    def swapped(path, mode=0o777, *, dir_fd=None):
        mkdir(path, mode, dir_fd=dir_fd)
        os.rename(path, "made", src_dir_fd=dir_fd, dst_dir_fd=dir_fd)
        os.rename(victim, tmp_path / path)
    monkeypatch.setattr(fileops.os, "mkdir", swapped)
    with pytest.raises(fileops.FileOpError, match="changed"):
        service.send(request_for(tmp_path / "new"))
    [name] = leftovers(tmp_path)
    assert stat.S_IMODE((tmp_path / name).stat().st_mode) == victim_mode
    (tmp_path / name).chmod(0o700)
    assert (tmp_path / name / "partial").read_bytes() == b"keep me"


@pytest.mark.parametrize("bad", [{"data_b64": "not base64!"}, {"data_b64": b64(b"x" * 65537)},
                                 {"offset": "eight"}, {"offset": -8}])
def test_a_continuation_refused_before_writing_can_be_sent_again(tmp_path, service, bad):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    with pytest.raises(fileops.NotWritten):
        service.send({**request_for(target, offset=8), **bad})
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


def test_a_setgid_project_directory_s_group_holds_without_membership(tmp_path, service, monkeypatch):
    others = [g for g in os.getgroups() if g != os.getegid()]
    if not others:
        pytest.skip("this account has no other group to give the project")
    shared = tmp_path / "project"
    shared.mkdir()
    os.chown(shared, -1, others[0])
    shared.chmod(0o2775)
    if not shared.stat().st_mode & stat.S_ISGID:
        pytest.skip("this file system has no setgid directories")
    fchmod = os.fchmod

    def nonmember_fchmod(fd, mode):
        # As for an account outside the directory's group: chmod drops setgid.
        if stat.S_ISDIR(os.fstat(fd).st_mode):
            mode &= ~stat.S_ISGID
        fchmod(fd, mode)
    monkeypatch.setattr(fileops.os, "fchmod", nonmember_fchmod)
    assert service.send(request_for(shared / "new"))["complete"]
    assert (shared / "new").stat().st_gid == others[0]


def test_a_directory_whose_default_acl_drops_search_still_takes_writes(tmp_path, service, monkeypatch):
    # A default ACL of u::rw- on the target's directory makes new
    # directories 0600: the owner can't create the file inside until it is
    # given search permission.
    mkdir = os.mkdir

    def acl_mkdir(path, mode=0o777, *, dir_fd=None):
        mkdir(path, mode, dir_fd=dir_fd)
        os.chmod(path, 0o600, dir_fd=dir_fd)
    monkeypatch.setattr(fileops.os, "mkdir", acl_mkdir)
    assert service.send(request_for(tmp_path / "new"))["complete"]
    assert (tmp_path / "new").read_bytes() == b"contents"
    assert not leftovers(tmp_path)


@pytest.mark.parametrize("name", [".", ".."])
def test_a_path_naming_a_directory_is_refused_before_anything_is_made(tmp_path, service, name):
    with pytest.raises(fileops.FileOpError, match="must name a file"):
        service.send(request_for(f"{tmp_path}/{name}"))
    assert not leftovers(tmp_path) and not leftovers(tmp_path.parent)


def test_a_published_program_can_be_run_at_once(tmp_path, service, monkeypatch):
    # Run the instant it is published, while the write's descriptors are
    # still held: nothing may have it open for writing (ETXTBSY).
    target = tmp_path / "run.sh"
    target.write_bytes(b"#!/bin/sh\necho old\n")
    target.chmod(0o755)
    script = b"#!/bin/sh\necho new\n"
    publish = fileops._publish
    ran = []

    def publish_and_run(*args):
        publish(*args)
        ran.append(subprocess.run([str(target)], capture_output=True).stdout)
    monkeypatch.setattr(fileops, "_publish", publish_and_run)
    service.send(request_for(target, data_b64=b64(script[:8]), final=False, overwrite=True))
    assert service.send(request_for(target, data_b64=b64(script[8:]), offset=8, overwrite=True))["complete"]
    assert ran == [b"new\n"]


@pytest.mark.parametrize("member", [True, False])
def test_a_setgid_directory_repaired_for_a_nonmember_keeps_its_group_or_refuses(tmp_path, service,
                                                                               monkeypatch, member):
    # A default ACL of u::rw- makes the upload directory 0600, so it is
    # chmodded to 0700; for an account outside the directory's group that
    # clears setgid, and the file would take the writer's own group.
    others = [g for g in os.getgroups() if g != os.getegid()]
    if not others:
        pytest.skip("this account has no other group to give the project")
    project = tmp_path / "project"
    project.mkdir()
    os.chown(project, -1, others[0])
    project.chmod(0o2755)   # nobody else can rename here (a shared one is refused outright)
    if not project.stat().st_mode & stat.S_ISGID:
        pytest.skip("this file system has no setgid directories")
    target = project / "job.sh"
    target.write_bytes(b"old")
    target.chmod(0o770)
    mkdir, chmod, fchmod, fchown = os.mkdir, os.chmod, os.fchmod, os.fchown

    def acl_mkdir(path, mode=0o777, *, dir_fd=None):
        mkdir(path, mode, dir_fd=dir_fd)
        chmod(path, 0o2600, dir_fd=dir_fd)

    # As for an account outside the directory's group: chmod drops setgid.
    def nonmember_fchmod(fd, mode):
        if stat.S_ISDIR(os.fstat(fd).st_mode):
            mode &= ~stat.S_ISGID
        fchmod(fd, mode)

    def nonmember_chmod(path, mode, *, dir_fd=None, follow_symlinks=True):
        if stat.S_ISDIR(os.stat(path, dir_fd=dir_fd).st_mode):
            mode &= ~stat.S_ISGID
        chmod(path, mode, dir_fd=dir_fd, follow_symlinks=follow_symlinks)

    def nonmember_fchown(fd, uid, gid):
        if gid == others[0] and not member:
            raise PermissionError(errno.EPERM, "not a member")
        fchown(fd, uid, gid)
    monkeypatch.setattr(fileops.os, "mkdir", acl_mkdir)
    monkeypatch.setattr(fileops.os, "fchmod", nonmember_fchmod)
    monkeypatch.setattr(fileops.os, "chmod", nonmember_chmod)
    monkeypatch.setattr(fileops.os, "fchown", nonmember_fchown)
    request = request_for(target, overwrite=True)
    if member:
        assert service.send(request)["complete"]
        assert target.read_bytes() == b"contents"
    else:
        with pytest.raises(fileops.FileOpError, match="group") as raised:
            service.send(request)
        assert not isinstance(raised.value, fileops.NotWritten)
        assert target.read_bytes() == b"old"
    assert target.stat().st_gid == others[0]
    assert not leftovers(project)


def test_a_partial_a_default_acl_makes_read_only_still_takes_its_next_chunk(tmp_path, service, monkeypatch):
    # An inherited default ACL of r-x for the owner creates the file 0400.
    real_open = os.open

    def acl_open(path, flags, mode=0o777, *, dir_fd=None):
        fd = real_open(path, flags, mode, dir_fd=dir_fd)
        if path == "partial" and flags & os.O_CREAT:
            os.fchmod(fd, 0o400)
        return fd
    monkeypatch.setattr(fileops.os, "open", acl_open)
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"


_NEEDS_O_PATH = pytest.mark.skipif(sys.platform != "linux",
                                   reason="a directory without read permission needs O_PATH (Linux)")


@_NEEDS_O_PATH
def test_a_directory_a_default_acl_leaves_unreadable_still_takes_writes(tmp_path, service, monkeypatch):
    # A default ACL of u::-wx: the new upload directory can't be opened to
    # read until its owner's permissions are given back.
    mkdir = os.mkdir

    def acl_mkdir(path, mode=0o777, *, dir_fd=None):
        mkdir(path, mode, dir_fd=dir_fd)
        os.chmod(path, 0o300, dir_fd=dir_fd)
    monkeypatch.setattr(fileops.os, "mkdir", acl_mkdir)
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


@pytest.mark.parametrize("mode", [0o700, pytest.param(0o300, marks=_NEEDS_O_PATH), 0o600])   # u::-wx, u::rw-
def test_writes_work_without_proc(tmp_path, service, monkeypatch, mode):
    # A chroot or a minimal container: no /proc/self/fd.
    real_isdir, real_open, mkdir = os.path.isdir, os.open, os.mkdir

    def no_proc_isdir(path):
        return False if str(path).startswith("/proc") else real_isdir(path)

    def no_proc_open(path, *args, **kwargs):
        if str(path).startswith("/proc"):
            raise FileNotFoundError(errno.ENOENT, "no /proc", path)
        return real_open(path, *args, **kwargs)

    def acl_mkdir(path, m=0o777, *, dir_fd=None):
        mkdir(path, m, dir_fd=dir_fd)
        os.chmod(path, mode, dir_fd=dir_fd)
    monkeypatch.setattr(fileops.os.path, "isdir", no_proc_isdir)
    monkeypatch.setattr(fileops.os, "open", no_proc_open)
    monkeypatch.setattr(fileops.os, "mkdir", acl_mkdir)
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


def _swap_in_after_mkdir(monkeypatch, tmp_path, prepare):
    """Another account renames a directory of this account's (made by
    ``prepare``) to the new upload directory's name right after mkdir."""
    mkdir = os.mkdir

    def swapped(path, mode=0o777, *, dir_fd=None):
        mkdir(path, mode, dir_fd=dir_fd)
        os.rename(path, "made", src_dir_fd=dir_fd, dst_dir_fd=dir_fd)
        victim = tmp_path / "victim"
        mkdir(str(victim), 0o700)   # the real mkdir: pathlib may call the patched one
        prepare(victim)
        os.rename(victim, tmp_path / path)
    monkeypatch.setattr(fileops.os, "mkdir", swapped)


def test_a_swapped_in_setgid_directory_can_t_give_the_file_its_group(tmp_path, service, monkeypatch):
    others = [g for g in os.getgroups() if g != os.getegid()]
    if not others:
        pytest.skip("this account has no other group")
    target = tmp_path / "private.txt"
    target.write_bytes(b"old")
    target.chmod(0o640)

    def prepare(victim):
        os.chown(victim, -1, others[0])
        victim.chmod(0o2700)
        if not victim.stat().st_mode & stat.S_ISGID:
            pytest.skip("this file system has no setgid directories")
    _swap_in_after_mkdir(monkeypatch, tmp_path, prepare)
    with pytest.raises(fileops.FileOpError, match="changed"):
        service.send(request_for(target, overwrite=True))
    assert target.read_bytes() == b"old" and target.stat().st_gid == os.getegid()


def test_a_swapped_in_directory_s_default_acl_can_t_reach_the_file(tmp_path, service, monkeypatch):
    import shutil
    import subprocess

    if not shutil.which("setfacl"):
        pytest.skip("needs setfacl")
    target = tmp_path / "private.txt"
    target.write_bytes(b"old")
    target.chmod(0o640)

    def prepare(victim):
        victim.chmod(0o700)
        if subprocess.run(["setfacl", "-d", "-m", "u:nobody:rwx", str(victim)]).returncode:
            pytest.skip("this file system has no ACLs")
    _swap_in_after_mkdir(monkeypatch, tmp_path, prepare)
    with pytest.raises(fileops.FileOpError, match="changed"):
        service.send(request_for(target, overwrite=True))
    assert target.read_bytes() == b"old"
    assert "user:nobody" not in subprocess.run(["getfacl", "-p", str(target)], capture_output=True,
                                               text=True).stdout


def test_a_destination_s_own_default_acl_still_reaches_the_file(tmp_path, service):
    import shutil
    import subprocess

    if not shutil.which("setfacl"):
        pytest.skip("needs setfacl")
    shared = tmp_path / "shared"
    shared.mkdir()
    if subprocess.run(["setfacl", "-d", "-m", "u:nobody:rwx", str(shared)]).returncode:
        pytest.skip("this file system has no ACLs")
    assert service.send(request_for(shared / "new"))["complete"]
    assert "user:nobody" in subprocess.run(["getfacl", "-p", str(shared / "new")], capture_output=True,
                                           text=True).stdout   # as when made there directly
    assert not leftovers(shared)


def test_a_rejected_unreadable_directory_keeps_its_mode(tmp_path, service, monkeypatch):
    def prepare(victim):
        (victim / "keep").write_bytes(b"keep me")
        victim.chmod(0o300)
    _swap_in_after_mkdir(monkeypatch, tmp_path, prepare)
    with pytest.raises(fileops.FileOpError, match="changed"):
        service.send(request_for(tmp_path / "new"))
    [name] = leftovers(tmp_path)
    assert stat.S_IMODE((tmp_path / name).stat().st_mode) == 0o300
    (tmp_path / name).chmod(0o700)


@_NEEDS_O_PATH
def test_a_drop_box_with_a_default_acl_takes_writes_without_proc(tmp_path, service, monkeypatch):
    import shutil
    import subprocess

    if not shutil.which("setfacl"):
        pytest.skip("needs setfacl")
    drop = tmp_path / "drop"
    drop.mkdir()
    if subprocess.run(["setfacl", "-d", "-m", "u:nobody:rwx", str(drop)]).returncode:
        pytest.skip("this file system has no ACLs")
    drop.chmod(0o300)   # write and search only
    real_isdir, real_open = os.path.isdir, os.open
    monkeypatch.setattr(fileops.os.path, "isdir",
                        lambda path: False if str(path).startswith("/proc") else real_isdir(path))

    def no_proc_open(path, *args, **kwargs):
        if str(path).startswith("/proc"):
            raise FileNotFoundError(errno.ENOENT, "no /proc", path)
        return real_open(path, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "open", no_proc_open)
    try:
        assert service.send(request_for(drop / "new"))["complete"]
    finally:
        drop.chmod(0o700)
    assert (drop / "new").read_bytes() == b"contents"
    assert not leftovers(drop)


@_NEEDS_O_PATH
def test_a_staging_directory_that_can_t_be_repaired_without_proc_still_takes_writes(tmp_path, service,
                                                                                     monkeypatch):
    # No /proc, and a default ACL of u::-w-: the owner can neither read nor
    # search the new directory, so the file is made in the target directory
    # itself, as on main.
    real_isdir, real_open, mkdir = os.path.isdir, os.open, os.mkdir
    monkeypatch.setattr(fileops.os.path, "isdir",
                        lambda path: False if str(path).startswith("/proc") else real_isdir(path))

    def no_proc_open(path, *args, **kwargs):
        if str(path).startswith("/proc"):
            raise FileNotFoundError(errno.ENOENT, "no /proc", path)
        return real_open(path, *args, **kwargs)

    def acl_mkdir(path, mode=0o777, *, dir_fd=None):
        mkdir(path, mode, dir_fd=dir_fd)
        os.chmod(path, 0o200, dir_fd=dir_fd)
    monkeypatch.setattr(fileops.os, "open", no_proc_open)
    monkeypatch.setattr(fileops.os, "mkdir", acl_mkdir)
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    [name] = [p.name for p in tmp_path.iterdir() if p.name.startswith(".musegadget-")]
    assert name.endswith(".partial") and stat.S_IMODE((tmp_path / name).stat().st_mode) == 0o600
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


def test_the_group_probe_reads_what_a_file_made_there_gets_and_leaves_nothing(tmp_path):
    plain = os.open(tmp_path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        # Not setgid: this account's group (or the directory's, on a group mount).
        assert fileops._probe_group(plain) in (os.getegid(), os.stat(tmp_path).st_gid)
    finally:
        os.close(plain)
    assert not list(tmp_path.iterdir())
    others = [g for g in os.getgroups() if g != os.getegid()]
    if others:
        project = tmp_path / "project"
        project.mkdir()
        os.chown(project, -1, others[0])
        project.chmod(0o2775)
        fd = os.open(project, os.O_RDONLY | os.O_DIRECTORY)
        try:
            assert fileops._probe_group(fd) == others[0]
        finally:
            os.close(fd)
        assert not list(project.iterdir())


def _fake_group_mount(monkeypatch, directory, group):
    """A mount where every new file and directory under ``directory`` gets
    ``group`` (grpid/BSD groups, or vfat with a fixed gid=), on a file
    system that doesn't do that itself."""
    mkdir = os.mkdir
    monkeypatch.setattr(fileops, "_probe_group", lambda parent: group, raising=False)

    def group_mkdir(path, mode=0o777, *, dir_fd=None):
        mkdir(path, mode, dir_fd=dir_fd)
        os.chown(path, -1, group, dir_fd=dir_fd)
    monkeypatch.setattr(fileops.os, "mkdir", group_mkdir)


@pytest.mark.parametrize("mount", ["grpid", "vfat gid="])
def test_a_mount_that_gives_files_their_group_still_does(tmp_path, service, monkeypatch, mount):
    others = [g for g in os.getgroups() if g != os.getegid()]
    if not others:
        pytest.skip("this account has no other group")
    shared = tmp_path / "shared"
    shared.mkdir()
    os.chown(shared, -1, others[0])   # not setgid: the mount gives the group
    _fake_group_mount(monkeypatch, shared, others[0])
    assert service.send(request_for(shared / "new"))["complete"]
    assert (shared / "new").stat().st_gid == others[0]
    assert not leftovers(shared)


def test_a_swap_with_this_account_s_own_group_is_refused_on_a_group_mount(tmp_path, service, monkeypatch):
    # On a grpid mount a file made in the shared directory gets its group G;
    # a directory of this account's with its own group P, swapped in at the
    # staging name, would give the file P.
    others = [g for g in os.getgroups() if g != os.getegid()]
    if not others:
        pytest.skip("this account has no other group")
    shared = tmp_path / "shared"
    shared.mkdir()
    os.chown(shared, -1, others[0])
    target = shared / "private.txt"
    target.write_bytes(b"old")
    os.chown(target, -1, others[0])
    target.chmod(0o640)
    monkeypatch.setattr(fileops, "_probe_group", lambda parent: others[0], raising=False)
    mkdir = os.mkdir

    def swapped(path, mode=0o777, *, dir_fd=None):
        mkdir(path, mode, dir_fd=dir_fd)
        os.chown(path, -1, others[0], dir_fd=dir_fd)
        os.rename(path, "made", src_dir_fd=dir_fd, dst_dir_fd=dir_fd)
        victim = shared / "victim"
        mkdir(str(victim), 0o700)   # this account's own group, as on any mount
        os.rename(victim, shared / path)
    monkeypatch.setattr(fileops.os, "mkdir", swapped)
    try:
        service.send(request_for(target, overwrite=True))
    except fileops.FileOpError as exc:
        assert "changed" in str(exc)
    assert target.stat().st_gid == others[0]   # never this account's own group


@pytest.mark.parametrize("refusal", [errno.EACCES, errno.EPERM, errno.EDQUOT, errno.EMLINK, errno.ENOSPC,
                                     errno.ENOSYS])
def test_a_target_that_refuses_directories_still_takes_writes(tmp_path, service, monkeypatch, refusal):
    # Some FUSE, NFS or quota setups let files be made but not directories.
    def no_directories(path, mode=0o777, *, dir_fd=None):
        raise OSError(refusal, os.strerror(refusal), path)
    monkeypatch.setattr(fileops.os, "mkdir", no_directories)
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


@pytest.mark.parametrize("full", [errno.EDQUOT, errno.ENOSPC])
def test_a_staging_directory_that_takes_the_last_inode_still_lets_the_write_through(tmp_path, service,
                                                                                     monkeypatch, full):
    # One inode left: the staging directory takes it and its file can't be
    # made; without the directory, the file is made in the target, as on main.
    real_open = os.open

    def last_inode(path, flags, *args, **kwargs):
        if path == "partial" and flags & os.O_CREAT:
            raise OSError(full, os.strerror(full), path)
        return real_open(path, flags, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "open", last_inode)
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


def test_dropping_a_write_tells_a_failed_removal_from_one_already_gone(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    upload = service.uploads[str(target)]
    rmdir = os.rmdir
    monkeypatch.setattr(fileops.os, "rmdir", lambda *a, **k: (_ for _ in ()).throw(
        PermissionError(errno.EACCES, "read-only")))
    assert fileops._drop(upload) == (True, False)   # the file went, the directory didn't
    monkeypatch.setattr(fileops.os, "rmdir", rmdir)
    assert fileops._drop(upload) == (True, True) and not leftovers(tmp_path)
    assert fileops._drop(upload) == (True, True)   # already gone


def test_a_zero_byte_write_on_a_full_disk_still_lands(tmp_path, service, monkeypatch):
    # A directory needs a data block, an empty file doesn't.
    def full(path, mode=0o777, *, dir_fd=None):
        raise OSError(errno.ENOSPC, os.strerror(errno.ENOSPC), path)
    monkeypatch.setattr(fileops.os, "mkdir", full)
    target = tmp_path / "empty"
    assert service.send(request_for(target, data_b64=""))["complete"]
    assert target.read_bytes() == b""
    assert not leftovers(tmp_path)


@pytest.mark.parametrize("mode,writes", [(0o700, True), (0o1777, True), (0o770, False), (0o777, False)])
def test_the_file_is_made_in_the_target_only_where_nobody_else_can_rename(tmp_path, service, monkeypatch,
                                                                          mode, writes):
    # The fallback that makes the file in the target (here: directories
    # refused) can't stop another account swapping it before the publish,
    # so it is used only where no other account can rename there.
    target_dir = tmp_path / "target"
    target_dir.mkdir()
    target_dir.chmod(mode)

    def no_directories(path, m=0o777, *, dir_fd=None):
        raise OSError(errno.EACCES, os.strerror(errno.EACCES), path)
    monkeypatch.setattr(fileops.os, "mkdir", no_directories)
    target = target_dir / "new"
    if writes:
        assert service.send(request_for(target))["complete"]
        assert target.read_bytes() == b"contents"
    else:
        with pytest.raises(fileops.FileOpError, match="another account can rename") as refused:
            service.send(request_for(target))
        assert not isinstance(refused.value, fileops.NotWritten)
        assert "refuses a staging directory" in str(refused.value)
        assert not target.exists()
    assert not leftovers(target_dir)


def test_a_swapped_in_setgid_directory_in_a_shared_target_is_never_chmodded(tmp_path, service, monkeypatch):
    # A non-empty directory of this account's, setgid with mode 2301 (its
    # owner can't read it), swapped in at the staging name in a shared
    # setgid target: changing its mode to look inside could drop its setgid
    # bit for good, so it is left untouched and the write refused.
    others = [g for g in os.getgroups() if g != os.getegid()]
    if not others:
        pytest.skip("this account has no other group")
    shared = tmp_path / "shared"
    shared.mkdir()
    os.chown(shared, -1, others[0])
    shared.chmod(0o2777)
    if not shared.stat().st_mode & stat.S_ISGID:
        pytest.skip("this file system has no setgid directories")
    victim = tmp_path / "victim"
    victim.mkdir()
    (victim / "job").write_bytes(b"keep")
    os.chown(victim, -1, others[0])
    victim.chmod(0o2301)
    before = []
    mkdir = os.mkdir

    def swapped(path, mode=0o777, *, dir_fd=None):
        mkdir(path, mode, dir_fd=dir_fd)
        os.rename(path, "made", src_dir_fd=dir_fd, dst_dir_fd=dir_fd)
        os.rename(victim, shared / path)
        before.append((shared / path).stat())   # as swapped in (a rename changes ctime)
    monkeypatch.setattr(fileops.os, "mkdir", swapped)
    with pytest.raises(fileops.FileOpError, match="another account can rename"):
        service.send(request_for(shared / "new"))
    [name] = leftovers(shared)
    after = (shared / name).stat()
    assert (after.st_mode, after.st_ctime_ns) == (before[0].st_mode, before[0].st_ctime_ns)   # never chmodded
    (shared / name).chmod(0o700)


def test_a_staging_directory_needing_repair_in_a_shared_target_is_refused(tmp_path, service, monkeypatch):
    shared = tmp_path / "shared"
    shared.mkdir()
    shared.chmod(0o777)   # not sticky: others can rename here
    mkdir = os.mkdir

    def acl_mkdir(path, mode=0o777, *, dir_fd=None):
        mkdir(path, mode, dir_fd=dir_fd)
        os.chmod(path, 0o770, dir_fd=dir_fd)   # a default ACL opening it to the group
    monkeypatch.setattr(fileops.os, "mkdir", acl_mkdir)
    with pytest.raises(fileops.FileOpError, match="another account can rename"):
        service.send(request_for(shared / "new"))
    assert not (shared / "new").exists() and not leftovers(shared)


def test_a_private_target_with_a_default_acl_still_writes(tmp_path, service, monkeypatch):
    mkdir = os.mkdir

    def acl_mkdir(path, mode=0o777, *, dir_fd=None):
        mkdir(path, mode, dir_fd=dir_fd)
        os.chmod(path, 0o770, dir_fd=dir_fd)
    monkeypatch.setattr(fileops.os, "mkdir", acl_mkdir)
    assert service.send(request_for(tmp_path / "new"))["complete"]
    assert not leftovers(tmp_path)




def test_a_read_only_remount_between_chunks_leaves_the_write_to_resume(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real_open = os.open

    def read_only(path, flags, *args, **kwargs):
        if path == "partial" and flags & os.O_WRONLY:
            raise OSError(errno.EROFS, os.strerror(errno.EROFS), path)
        return real_open(path, flags, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "open", read_only)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    monkeypatch.setattr(fileops.os, "open", real_open)   # writable again
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


def test_an_io_error_checking_the_write_leaves_it_to_resume(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real_stat = os.stat

    def flaky(path, *args, **kwargs):
        if path == "partial":
            raise OSError(errno.EIO, os.strerror(errno.EIO), path)
        return real_stat(path, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "stat", flaky)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    monkeypatch.setattr(fileops.os, "stat", real_stat)
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


@pytest.mark.parametrize("shared,writes", [(False, True), (True, False)])
def test_cifs_with_working_chmod_repairs_only_where_nobody_else_can_rename(tmp_path, service, monkeypatch,
                                                                         shared, writes):
    # A CIFS share with POSIX modes: chmod works, and a staging directory
    # can inherit 0600 (its owner can't search it), so it needs repair.
    target_dir = tmp_path / "share"
    target_dir.mkdir()
    target_dir.chmod(0o777 if shared else 0o700)
    mkdir, real_chmod = os.mkdir, os.chmod

    def inherited(path, mode=0o777, *, dir_fd=None):
        mkdir(path, mode, dir_fd=dir_fd)
        real_chmod(path, 0o600, dir_fd=dir_fd)
    monkeypatch.setattr(fileops.os, "mkdir", inherited)
    if writes:
        assert service.send(request_for(target_dir / "new"))["complete"]
        assert (target_dir / "new").read_bytes() == b"contents"
    else:
        with pytest.raises(fileops.FileOpError, match="another account can rename"):
            service.send(request_for(target_dir / "new"))
        assert not (target_dir / "new").exists()
    assert not leftovers(target_dir)


def _fixed_mode_mount(monkeypatch, directory_mode, file_mode):
    """A mount that sets modes itself (vfat dmask=/fmask=, CIFS
    dir_mode=/file_mode=): every new directory and file gets the mount's
    mode, and chmod changes nothing."""
    mkdir, real_open, real_fchmod = os.mkdir, os.open, os.fchmod

    def fixed_mkdir(path, mode=0o777, *, dir_fd=None):
        mkdir(path, mode, dir_fd=dir_fd)
        fd = real_open(path, os.O_RDONLY | os.O_DIRECTORY, dir_fd=dir_fd)
        try:
            real_fchmod(fd, directory_mode)
        finally:
            os.close(fd)

    def fixed_open(path, flags, mode=0o777, *, dir_fd=None):
        fd = real_open(path, flags, mode, dir_fd=dir_fd)
        if flags & os.O_CREAT:
            real_fchmod(fd, file_mode)
        return fd
    monkeypatch.setattr(fileops.os, "mkdir", fixed_mkdir)
    monkeypatch.setattr(fileops.os, "open", fixed_open)
    monkeypatch.setattr(fileops.os, "fchmod", lambda fd, mode: None)


@pytest.mark.parametrize("directory_mode,file_mode", [(0o777, 0o666), (0o777, 0o600), (0o777, 0o777)])
def test_a_world_writable_mount_is_refused_with_the_reason(tmp_path, service, monkeypatch, directory_mode,
                                                           file_mode):
    # umask=000, or dir_mode=0777 with any file_mode: every directory is
    # 0777, so a staging directory can never be private and others can
    # rename in the target.
    usb = tmp_path / "usb"
    usb.mkdir()
    usb.chmod(0o777)
    _fixed_mode_mount(monkeypatch, directory_mode, file_mode)
    with pytest.raises(fileops.FileOpError, match="another account can rename"):
        service.send(request_for(usb / "new"))
    assert not (usb / "new").exists() and not leftovers(usb)


def test_a_private_automounted_vfat_target_still_writes(tmp_path, service, monkeypatch):
    # udisks: uid= this account, dmask=022, so directories are 0755 and only
    # this account can rename; the chmod changes nothing and isn't needed.
    usb = tmp_path / "usb"
    usb.mkdir()
    usb.chmod(0o755)
    _fixed_mode_mount(monkeypatch, 0o755, 0o644)
    assert service.send(request_for(usb / "new"))["complete"]
    assert (usb / "new").read_bytes() == b"contents"
    assert not leftovers(usb)


def test_a_swapped_in_writable_directory_on_posix_cifs_is_refused(tmp_path, service, monkeypatch):
    # CIFS with POSIX modes (chmod works) and a shared target: an empty
    # directory of this account's, group-writable, swapped in at the staging
    # name is never used, whatever the file system's type.
    group = os.getegid()
    share = tmp_path / "share"
    share.mkdir()
    share.chmod(0o777)
    victim = tmp_path / "victim"
    victim.mkdir()
    victim.chmod(0o770)
    os.chown(victim, -1, group)
    mkdir = os.mkdir

    def swapped(path, mode=0o777, *, dir_fd=None):
        mkdir(path, mode, dir_fd=dir_fd)
        os.rename(path, "made", src_dir_fd=dir_fd, dst_dir_fd=dir_fd)
        os.rename(victim, share / path)
    monkeypatch.setattr(fileops.os, "mkdir", swapped)
    with pytest.raises(fileops.FileOpError, match="another account can rename"):
        service.send(request_for(share / "new"))
    assert not (share / "new").exists()


def test_an_io_error_reading_the_write_s_descriptors_leaves_it_to_resume(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real_fstat = os.fstat
    armed = [True]

    def flaky(fd):
        if armed[0]:
            armed[0] = False
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_fstat(fd)
    monkeypatch.setattr(fileops.os, "fstat", flaky)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    monkeypatch.setattr(fileops.os, "fstat", real_fstat)
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


@pytest.mark.parametrize("step", ["fstat", "lseek"])
def test_an_io_error_getting_a_chunk_ready_leaves_the_write_to_resume(tmp_path, service, monkeypatch, step):
    # The size check and the seek come before any byte is written.
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real = getattr(os, step)
    armed = [True]

    def flaky(*args, **kwargs):
        if armed[0] and (step == "lseek" or sys._getframe(1).f_code.co_name in ("_ready", "_write_data")):
            armed[0] = False
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real(*args, **kwargs)
    monkeypatch.setattr(fileops.os, step, flaky)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    monkeypatch.setattr(fileops.os, step, real)
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


def test_a_full_disk_partway_through_a_chunk_leaves_the_write_as_acknowledged(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real_write = os.write
    armed = [True]

    def full_disk(fd, data):
        if armed[0]:
            armed[0] = False
            real_write(fd, bytes(data[:3]))   # some of the chunk lands, then the disk is full
            raise OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))
        return real_write(fd, data)
    monkeypatch.setattr(fileops.os, "write", full_disk)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


@pytest.mark.parametrize("step", ["fsync", "read", "close"])
def test_a_full_disk_finishing_the_last_chunk_leaves_the_write_as_acknowledged(tmp_path, service, monkeypatch,
                                                                              step):
    # Delayed writes can fail at the sync (or at close, on NFS), after the
    # chunk's bytes went in; reading the file back can fail too.
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real = getattr(os, step)
    armed = [True]

    def failing(*args, **kwargs):
        if armed[0] and sys._getframe(1).f_code.co_name in ("_write_data", "<lambda>", "_close"):
            armed[0] = False
            if step == "close":
                real(*args, **kwargs)   # the descriptor goes, the error stays
            raise OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))
        return real(*args, **kwargs)
    monkeypatch.setattr(fileops.os, step, failing)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    monkeypatch.setattr(fileops.os, step, real)
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


def test_a_quota_error_closing_a_middle_chunk_leaves_the_write_as_acknowledged(tmp_path, service, monkeypatch):
    # NFS or a quota reports delayed write errors when the file is closed.
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real_close = os.close
    armed = [True]

    def quota(fd):
        real_close(fd)
        if armed[0] and sys._getframe(1).f_code.co_name == "_close":
            armed[0] = False
            raise OSError(errno.EDQUOT, os.strerror(errno.EDQUOT))
    monkeypatch.setattr(fileops.os, "close", quota)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8, final=False))
    monkeypatch.setattr(fileops.os, "close", real_close)
    service.send(request_for(target, offset=8, final=False))
    assert service.send(request_for(target, offset=16))["complete"]
    assert target.read_bytes() == b"contents" * 3
    assert not leftovers(tmp_path)


def test_a_group_writable_target_replaced_in_the_target_has_its_mode_as_it_lands(tmp_path, service, monkeypatch):
    # Made in the target itself (the staging directory refused), replacing a
    # 0664 file: it has the whole mode before the rename, so it lands as it
    # will stay and nothing changes its mode after a consumer may have.
    # Whoever that lets change the bytes first can change the published file.
    target = tmp_path / "shared.txt"
    target.write_bytes(b"old")
    target.chmod(0o664)
    _no_staging_directories(monkeypatch)
    real_publish = fileops._publish
    seen = []

    def publish(request, parent, directory, tail, partial):
        seen.append(stat.S_IMODE(os.stat(partial, dir_fd=directory).st_mode))
        return real_publish(request, parent, directory, tail, partial)
    monkeypatch.setattr(fileops, "_publish", publish)
    real_fchmod = os.fchmod
    after = []

    def fchmod(fd, mode):
        if seen:
            after.append(mode)
        return real_fchmod(fd, mode)
    monkeypatch.setattr(fileops.os, "fchmod", fchmod)
    assert service.send(request_for(target, overwrite=True))["complete"]
    assert seen == [0o664] and not after
    assert stat.S_IMODE(target.stat().st_mode) == 0o664 and target.read_bytes() == b"contents"


def test_a_program_made_in_the_target_can_be_run_the_instant_it_lands(tmp_path, service, monkeypatch):
    program = tmp_path / "job.sh"
    program.write_text("#!/bin/sh\necho old\n")
    program.chmod(0o755)

    def no_directories(path, mode=0o777, *, dir_fd=None):
        raise OSError(errno.EACCES, os.strerror(errno.EACCES), path)
    monkeypatch.setattr(fileops.os, "mkdir", no_directories)
    real_replace = os.replace
    ran = []

    def replace_then_run(*args, **kwargs):
        real_replace(*args, **kwargs)
        ran.append(subprocess.run([str(program)], capture_output=True, text=True).stdout)
    monkeypatch.setattr(fileops.os, "replace", replace_then_run)
    new = base64.b64encode(b"#!/bin/sh\necho new\n").decode()
    assert service.send(request_for(program, data_b64=new, overwrite=True))["complete"]
    assert ran == ["new\n"]   # run at once, before anything else touched its mode


@pytest.mark.parametrize("old_mode", [0o644, 0o444])
def test_a_quota_error_publishing_leaves_the_write_to_resend(tmp_path, service, monkeypatch, old_mode):
    target = tmp_path / "target"
    target.write_bytes(b"old")
    target.chmod(old_mode)
    service.send(request_for(target, final=False, overwrite=True))
    real_replace = os.replace
    armed = [True]

    def quota(*args, **kwargs):
        if armed[0]:
            armed[0] = False
            raise OSError(errno.EDQUOT, os.strerror(errno.EDQUOT))
        return real_replace(*args, **kwargs)
    monkeypatch.setattr(fileops.os, "replace", quota)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8, overwrite=True))
    assert target.read_bytes() == b"old"
    assert service.send(request_for(target, offset=8, overwrite=True))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert stat.S_IMODE(target.stat().st_mode) == old_mode
    assert not leftovers(tmp_path)


def test_an_io_error_reading_the_target_s_mode_never_widens_it(tmp_path, service, monkeypatch):
    target = tmp_path / "secret"
    target.write_bytes(b"old")
    target.chmod(0o600)
    real_stat = os.stat
    armed = [True]

    def flaky(path, *args, **kwargs):
        if armed[0] and path == "secret":
            armed[0] = False
            raise OSError(errno.EIO, os.strerror(errno.EIO), path)
        return real_stat(path, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "stat", flaky)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, overwrite=True))
    assert service.send(request_for(target, overwrite=True))["complete"]
    assert stat.S_IMODE(target.stat().st_mode) == 0o600


@pytest.mark.parametrize("overwrite", [False, True])
def test_a_publish_whose_reply_was_lost_isn_t_rolled_back(tmp_path, service, monkeypatch, overwrite):
    # NFS: the server links or renames the file, the client gets EIO.
    target = tmp_path / "new"
    if overwrite:
        target.write_bytes(b"old")
    step = "replace" if overwrite else "link"
    real = getattr(os, step)

    def lost_reply(*args, **kwargs):
        real(*args, **kwargs)
        raise OSError(errno.EIO, os.strerror(errno.EIO))
    monkeypatch.setattr(fileops.os, step, lost_reply)
    service.send(request_for(target, final=False, overwrite=overwrite))
    assert service.send(request_for(target, offset=8, overwrite=overwrite))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


def test_a_lost_link_reply_then_an_immediate_pickup_leaves_the_consumer_every_byte(tmp_path, service,
                                                                                  monkeypatch):
    # NFS links the file but the reply is lost, and a drop-box consumer moves
    # the target away before the write looks: the target's name is gone, but
    # the file is published.
    drop = tmp_path / "drop"
    drop.mkdir()
    taken = tmp_path / "taken"
    target = drop / "new"
    real_link = os.link

    def link_then_pickup(*args, **kwargs):
        real_link(*args, **kwargs)
        os.rename(target, taken)   # the consumer
        raise OSError(errno.EIO, os.strerror(errno.EIO))
    monkeypatch.setattr(fileops.os, "link", link_then_pickup)
    service.send(request_for(target, final=False))
    assert service.send(request_for(target, offset=8))["complete"]
    assert taken.read_bytes() == b"contentscontents"
    assert not leftovers(drop)


def test_a_mount_that_makes_files_writable_by_others_is_refused(tmp_path, service, monkeypatch):
    # vfat with fmask=0111 and dmask=022: directories 0755, files 0666,
    # and chmod changes nothing, so others could change the bytes after
    # their hash.
    usb = tmp_path / "usb"
    usb.mkdir()
    usb.chmod(0o755)
    _fixed_mode_mount(monkeypatch, 0o755, 0o666)
    with pytest.raises(fileops.FileOpError, match="writable by others"):
        service.send(request_for(usb / "new"))
    assert not (usb / "new").exists() and not leftovers(usb)


def test_a_lost_link_reply_then_a_consumer_that_removes_it_touches_nothing(tmp_path, service, monkeypatch):
    # The link is made, the reply lost, and a consumer opens the file and
    # removes its name before the write looks: whether it was published
    # can't be told, so the consumer's open file keeps every byte.
    drop = tmp_path / "drop"
    drop.mkdir()
    target = drop / "new"
    real_link = os.link
    held = []

    def link_then_consume(*args, **kwargs):
        real_link(*args, **kwargs)
        held.append(os.open(target, os.O_RDONLY))
        os.unlink(target)
        raise OSError(errno.EIO, os.strerror(errno.EIO))
    monkeypatch.setattr(fileops.os, "link", link_then_consume)
    service.send(request_for(target, final=False))
    try:
        with pytest.raises(fileops.FileOpError, match="couldn't tell"):
            service.send(request_for(target, offset=8))
        os.lseek(held[0], 0, os.SEEK_SET)
        assert os.read(held[0], 64) == b"contentscontents"
    finally:
        for fd in held:
            os.close(fd)


def test_no_overwrite_onto_a_symlink_into_a_closed_directory_reports_the_collision(tmp_path, service):
    closed = tmp_path / "closed"
    closed.mkdir()
    (closed / "real").write_bytes(b"x")
    target = tmp_path / "link"
    target.symlink_to(closed / "real")
    closed.chmod(0)
    try:
        with pytest.raises(fileops.FileOpError, match="exists"):
            service.send(request_for(target))
    finally:
        closed.chmod(0o700)
    assert not leftovers(tmp_path)


@pytest.mark.skipif(os.geteuid() == 0, reason="root ignores directory permissions")
def test_overwriting_a_symlink_into_a_closed_directory_takes_the_new_file_s_mode(tmp_path, service):
    closed = tmp_path / "closed"
    closed.mkdir()
    (closed / "real").write_bytes(b"x")
    target = tmp_path / "link"
    target.symlink_to(closed / "real")
    closed.chmod(0)
    try:
        assert service.send(request_for(target, overwrite=True))["complete"]
    finally:
        closed.chmod(0o700)
    assert not target.is_symlink() and target.read_bytes() == b"contents"


def test_a_lost_link_reply_then_a_name_taken_by_someone_else_touches_nothing(tmp_path, service, monkeypatch):
    # The link is made, the reply lost; a consumer opens the file and removes
    # its name, and someone else puts a file of their own there: the target
    # isn't the write's, but that doesn't say the link failed.
    drop = tmp_path / "drop"
    drop.mkdir()
    target = drop / "new"
    real_link = os.link
    held = []

    def link_consume_replace(*args, **kwargs):
        real_link(*args, **kwargs)
        held.append(os.open(target, os.O_RDONLY))
        os.unlink(target)
        target.write_bytes(b"someone else's")
        raise OSError(errno.EIO, os.strerror(errno.EIO))
    monkeypatch.setattr(fileops.os, "link", link_consume_replace)
    service.send(request_for(target, final=False))
    try:
        with pytest.raises(fileops.FileOpError, match="couldn't tell"):
            service.send(request_for(target, offset=8))
        os.lseek(held[0], 0, os.SEEK_SET)
        assert os.read(held[0], 64) == b"contentscontents"
        assert target.read_bytes() == b"someone else's"
    finally:
        for fd in held:
            os.close(fd)


def test_a_file_made_in_the_target_stays_its_owner_s_until_published(tmp_path, service, monkeypatch):
    # No overwrite onto an existing private file: the publication fails, and
    # until then the file in the target (which other accounts can reach and
    # hold a handle to) was never readable by anyone else.
    victim = tmp_path / "secret"
    victim.write_bytes(b"victim")
    victim.chmod(0o600)

    def no_directories(path, mode=0o777, *, dir_fd=None):
        raise OSError(errno.EACCES, os.strerror(errno.EACCES), path)
    monkeypatch.setattr(fileops.os, "mkdir", no_directories)
    real_link = os.link
    modes = []

    def link(src, dst, *args, src_dir_fd=None, **kwargs):
        modes.append(stat.S_IMODE(os.stat(src, dir_fd=src_dir_fd, follow_symlinks=False).st_mode))
        return real_link(src, dst, *args, src_dir_fd=src_dir_fd, **kwargs)
    monkeypatch.setattr(fileops.os, "link", link)
    with pytest.raises(fileops.FileOpError, match="exists"):
        service.send(request_for(victim))
    assert modes and not modes[0] & 0o077
    assert victim.read_bytes() == b"victim" and not leftovers(tmp_path)


def test_a_published_write_whose_staging_directory_stays_says_so(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real_rmdir = os.rmdir

    def busy(path, *args, **kwargs):
        raise OSError(errno.EIO, os.strerror(errno.EIO), path)
    monkeypatch.setattr(fileops.os, "rmdir", busy)
    result = service.send(request_for(target, offset=8))
    assert result["complete"] and result[fileops.STAGING_LEFT] == {"file_removed": True}
    assert target.read_bytes() == b"contentscontents"
    monkeypatch.setattr(fileops.os, "rmdir", real_rmdir)
    assert leftovers(tmp_path)   # left for the service to remove


def test_running_out_of_descriptors_for_a_write_leaves_it_to_resume(tmp_path, service, monkeypatch):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    real_dup = os.dup
    armed = [True]

    def emfile(fd):
        if armed[0]:
            armed[0] = False
            raise OSError(errno.EMFILE, os.strerror(errno.EMFILE))
        return real_dup(fd)
    monkeypatch.setattr(fileops.os, "dup", emfile)
    with pytest.raises(fileops.NotWritten):
        service.send(request_for(target, offset=8))
    upload = service.uploads[str(target)]
    armed[0] = True
    assert fileops._drop(upload) == (False, False)   # not removed: tried again later
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


def _create_but_not_delete(monkeypatch):
    # An ACL that lets this account make files in the target but not remove them.
    real_unlink = os.unlink

    def refused(path, *args, **kwargs):
        if str(path).endswith(".probe"):
            raise PermissionError(errno.EACCES, os.strerror(errno.EACCES), path)
        return real_unlink(path, *args, **kwargs)
    monkeypatch.setattr(fileops.os, "unlink", refused)


def test_learning_the_group_leaves_nothing_where_files_can_t_be_removed(tmp_path, service, monkeypatch):
    try:   # this file system's own support, not just Python's flag
        os.close(os.open(tmp_path, os.O_TMPFILE | os.O_WRONLY, 0o600))
    except (AttributeError, OSError):
        pytest.skip("tmp_path's file system has no unnamed files (O_TMPFILE)")
    _create_but_not_delete(monkeypatch)
    for i in range(3):
        assert service.send(request_for(tmp_path / f"f{i}"))["complete"]
    assert not [p for p in tmp_path.iterdir() if p.name.endswith(".probe")]


def test_a_named_probe_that_can_t_be_removed_is_reported(tmp_path, service, monkeypatch):
    monkeypatch.delattr(fileops.os, "O_TMPFILE", raising=False)   # a file system without them
    monkeypatch.setattr(fileops, "_probes_left", [])
    _create_but_not_delete(monkeypatch)
    assert service.send(request_for(tmp_path / "f"))["complete"]
    assert len(fileops._probes_left) == 1


def test_a_file_a_consumer_moved_keeps_the_mode_it_gave_it(tmp_path, service, monkeypatch):
    # Made in the target (no staging directory there); a consumer takes the
    # published file at once and makes it private before the write finishes.
    target = tmp_path / "out"
    target.write_bytes(b"old")
    target.chmod(0o644)
    archive = tmp_path / "archive"
    archive.mkdir()

    def no_directories(path, mode=0o777, *, dir_fd=None):
        raise OSError(errno.EACCES, os.strerror(errno.EACCES), path)
    monkeypatch.setattr(fileops.os, "mkdir", no_directories)
    real_replace = os.replace

    def consumed(src, dst, *args, **kwargs):
        real_replace(src, dst, *args, **kwargs)
        real_replace(target, archive / "taken")
        os.chmod(archive / "taken", 0o600)
    monkeypatch.setattr(fileops.os, "replace", consumed)
    assert service.send(request_for(target, overwrite=True))["complete"]
    assert stat.S_IMODE(os.stat(archive / "taken").st_mode) == 0o600
    assert (archive / "taken").read_bytes() == b"contents"


def _no_staging_directories(monkeypatch):
    def refused(path, mode=0o777, *, dir_fd=None):
        raise OSError(errno.EACCES, os.strerror(errno.EACCES), path)
    monkeypatch.setattr(fileops.os, "mkdir", refused)


def test_a_program_replaced_in_the_target_is_runnable_by_all_as_it_lands(tmp_path, service, monkeypatch):
    target = tmp_path / "tool"
    target.write_bytes(b"#!/bin/sh\nexit 1\n")
    target.chmod(0o755)
    _no_staging_directories(monkeypatch)
    real_replace = os.replace
    landed = []

    def replace(src, dst, *args, **kwargs):
        real_replace(src, dst, *args, **kwargs)
        landed.append(stat.S_IMODE(os.stat(target).st_mode))   # what a reader sees at once
    monkeypatch.setattr(fileops.os, "replace", replace)
    assert service.send(request_for(target, overwrite=True))["complete"]
    assert landed == [0o755]


def test_a_consumer_s_mode_after_an_overwrite_is_left_alone(tmp_path, service, monkeypatch):
    target = tmp_path / "out"
    target.write_bytes(b"old")
    target.chmod(0o644)
    _no_staging_directories(monkeypatch)
    real_replace = os.replace

    def consumed(src, dst, *args, **kwargs):
        real_replace(src, dst, *args, **kwargs)
        os.chmod(target, 0o600)   # a consumer makes it private the moment it lands
    monkeypatch.setattr(fileops.os, "replace", consumed)
    assert service.send(request_for(target, overwrite=True))["complete"]
    assert stat.S_IMODE(os.stat(target).st_mode) == 0o600


def test_a_lost_reply_after_publishing_without_hard_links_leaves_the_mode_alone(tmp_path, service, monkeypatch):
    # No hard links (FAT): without overwrite, the name is reserved and the
    # file renamed over it; that rename succeeds but its reply is lost.
    target = tmp_path / "new"

    def no_links(*args, **kwargs):
        raise OSError(errno.EPERM, os.strerror(errno.EPERM))
    monkeypatch.setattr(fileops.os, "link", no_links)
    real_replace = os.replace

    def replaced_then_eio(*args, **kwargs):
        real_replace(*args, **kwargs)
        raise OSError(errno.EIO, os.strerror(errno.EIO))
    monkeypatch.setattr(fileops.os, "replace", replaced_then_eio)
    with pytest.raises(fileops.FileOpError, match="couldn't be confirmed"):
        service.send(request_for(target))
    assert target.read_bytes() == b"contents"
    assert stat.S_IMODE(target.stat().st_mode) != 0o600 or (0o644 & ~os.umask(os.umask(0))) == 0o600


def test_a_checksum_failure_discards_the_write(tmp_path, service):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    with pytest.raises(fileops.FileOpError, match="sha256 mismatch"):
        service.send(request_for(target, offset=8, sha256="00"))
    assert not target.exists()
    assert not leftovers(tmp_path)
    assert str(target) not in service.uploads


def test_a_wrong_offset_leaves_the_write_to_go_on(tmp_path, service):
    target = tmp_path / "new"
    service.send(request_for(target, final=False))
    with pytest.raises(fileops.NotWritten, match="expected offset 8"):
        service.send(request_for(target, offset=9))
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"


def test_a_new_first_chunk_takes_over_and_clears_the_old_write(tmp_path, service):
    target = tmp_path / "new"
    service.send(request_for(target, final=False, data_b64=b64(b"old")))
    [old] = leftovers(tmp_path)
    service.send(request_for(target, final=False))
    assert old not in leftovers(tmp_path) and len(leftovers(tmp_path)) == 1
    assert service.send(request_for(target, offset=8))["complete"]
    assert target.read_bytes() == b"contentscontents"
    assert not leftovers(tmp_path)


@pytest.mark.parametrize("mask", [0o277, 0o477, 0o777])
def test_a_restrictive_umask_does_not_stop_the_next_chunk(tmp_path, service, mask):
    target = tmp_path / "new"
    umask = os.umask(mask)
    try:
        service.send(request_for(target, final=False))
        result = service.send(request_for(target, offset=len(b"contents")))
    finally:
        os.umask(umask)
    assert result["complete"]
    assert stat.S_IMODE(target.stat().st_mode) == 0o644 & ~mask   # the umask still sets the file's mode
    target.chmod(0o600)
    assert target.read_bytes() == b"contentscontents"


def test_any_target_name_up_to_the_limit_can_be_written(tmp_path, service):
    for name in ("partial", ".musegadget-0123456789abcdef", "x" * 255):
        assert service.send(request_for(tmp_path / name))["complete"], name
        assert (tmp_path / name).read_bytes() == b"contents"


def test_a_staging_directory_others_can_still_write_is_never_used(tmp_path, service, monkeypatch):
    # New directories come out writable by others and chmod changes nothing:
    # the write is refused rather than kept where others could reach it.
    mkdir = os.mkdir

    def mount_mkdir(path, mode=0o777, *, dir_fd=None):
        mkdir(path, mode, dir_fd=dir_fd)
        os.chmod(path, 0o777, dir_fd=dir_fd)
    monkeypatch.setattr(fileops.os, "mkdir", mount_mkdir)
    monkeypatch.setattr(fileops.os, "fchmod", lambda fd, mode: None)
    target = tmp_path / "new"
    with pytest.raises(fileops.FileOpError, match="writable by others"):
        service.send(request_for(target))
    assert not target.exists() and not leftovers(tmp_path)


def test_a_mount_that_gives_new_files_to_another_account_is_refused_plainly(tmp_path, service, monkeypatch):
    euid = os.geteuid()
    monkeypatch.setattr(fileops.os, "geteuid", lambda: euid + 1)
    with pytest.raises(fileops.FileOpError, match="belong to another account"):
        service.send(request_for(tmp_path / "new"))
    assert not leftovers(tmp_path)
    assert not (tmp_path / "new").exists()


@pytest.mark.skipif(os.geteuid() == 0, reason="root ignores directory permissions")
@_NEEDS_O_PATH
def test_a_directory_without_read_permission_takes_writes(tmp_path, service):
    drop = tmp_path / "drop"
    drop.mkdir()
    drop.chmod(0o300)   # write and search only, like an upload drop box
    try:
        service.send(request_for(drop / "new", final=False))
        assert service.send(request_for(drop / "new", offset=8))["complete"]
    finally:
        drop.chmod(0o700)
    assert (drop / "new").read_bytes() == b"contentscontents"
    assert not leftovers(drop)


def test_the_file_takes_a_setgid_directory_s_group(tmp_path, service):
    shared = tmp_path / "project"
    shared.mkdir()
    shared.chmod(0o2775)
    if not shared.stat().st_mode & stat.S_ISGID:
        pytest.skip("this file system has no setgid directories")
    assert service.send(request_for(shared / "new"))["complete"]
    assert (shared / "new").stat().st_gid == shared.stat().st_gid


def test_a_file_a_drop_box_takes_at_once_was_still_written(tmp_path, service, monkeypatch):
    # The directory's reader moves each new file away as soon as it lands.
    replace = os.replace

    def taken(src, dst, **kwargs):
        replace(src, dst, **kwargs)
        replace(dst, "taken", src_dir_fd=kwargs["dst_dir_fd"], dst_dir_fd=kwargs["dst_dir_fd"])
    monkeypatch.setattr(fileops.os, "replace", taken)
    assert service.send(request_for(tmp_path / "new", overwrite=True))["complete"]
    assert (tmp_path / "taken").read_bytes() == b"contents"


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
    assert not leftovers(tmp_path)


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
    assert not leftovers(tmp_path)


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
    assert not leftovers(tmp_path)


def test_no_overwrite_link_file_exists_error_is_not_retried(tmp_path, monkeypatch):
    fail_link(monkeypatch, errno.EEXIST)
    target = tmp_path / "new"
    with pytest.raises(fileops.FileOpError, match="^file exists and overwrite is false$"):
        fileops.write(request_for(target))
    assert not os.path.lexists(target)
    assert not leftovers(tmp_path)


def test_no_overwrite_other_link_errors_propagate(tmp_path, monkeypatch):
    fail_link(monkeypatch, errno.EACCES)
    target = tmp_path / "new"
    with pytest.raises(OSError) as raised:
        fileops.write(request_for(target))
    assert raised.value.errno == errno.EACCES
    assert not os.path.lexists(target)
    assert not leftovers(tmp_path)


@pytest.mark.parametrize("code", [errno.ENOSPC, errno.EDQUOT, errno.EROFS], ids=errno.errorcode.get)
def test_no_overwrite_link_errors_that_may_pass_can_be_sent_again(tmp_path, monkeypatch, code):
    # Nothing was published, so the same chunk can be sent again.
    fail_link(monkeypatch, code)
    target = tmp_path / "new"
    with pytest.raises(fileops.NotWritten):
        fileops.write(request_for(target))
    assert not os.path.lexists(target)
    assert not leftovers(tmp_path)


def test_no_overwrite_link_io_error_with_no_target_is_final(tmp_path, monkeypatch):
    # An I/O error may hide a link already made and taken away: whether it
    # was published can't be told, so nothing is rolled back or retried.
    fail_link(monkeypatch, errno.EIO)
    target = tmp_path / "new"
    with pytest.raises(fileops.FileOpError, match="couldn't tell"):
        fileops.write(request_for(target))
    assert not os.path.lexists(target)
    assert not leftovers(tmp_path)
