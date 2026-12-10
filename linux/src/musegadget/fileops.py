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

"""File reads and chunked writes, run as the command account.

Invoked as ``python -m musegadget.fileops`` in a child process started as the
account that runs commands, so file access is limited by that account's
permissions rather than the service's. Takes a JSON request on stdin and
prints a JSON result.

Writes land in a hidden partial file next to the target and publish it
atomically once the final chunk arrives and its SHA-256 matches. Without
overwrite, publication refuses any existing destination directory entry; on a
filesystem without hard links, see ``_publish_without_link`` for the limit.

The partial is opened without following a link, and every check on it is
made on the open descriptor: a regular file of this account's with one link,
chmodded, written and hashed through it. Each chunk runs in its own process,
so the first chunk hands the service a descriptor for the file it made, which
the service keeps open and passes to each later chunk of that path
(``Executor.file_op``): a later chunk looks up no name, and no other file can
stand in for the one it continues. Publication links that same open file into
place (through /proc/self/fd), whatever its own name holds by then. Where that
can't be done (no hard links, as on FAT, or no /proc), it is a rename by name,
made only while the name holds the file; see ``_publish_by_name``.
"""

from __future__ import annotations

import base64
import contextlib
import errno
import hashlib
import json
import os
import secrets
import socket
import stat
import sys

MAX_CHUNK_BYTES = 64 * 1024

# link() errors meaning the filesystem can't make hard links at all: FAT and
# exFAT give EPERM, some network and FUSE mounts EOPNOTSUPP/ENOTSUP or ENOSYS,
# and EMLINK for the partial, which has only one name, means one is the limit.
_NO_HARD_LINKS = frozenset(
    {errno.EPERM, errno.EMLINK, errno.ENOSYS, errno.ENOTSUP, errno.EOPNOTSUPP}
)


# Between the service and this child only (``Executor.file_op``): the
# descriptor the service holds for a write's partial, which a later chunk
# writes to, and the socket a first chunk hands its own descriptor back over.
HELD_FD = "_held_fd"
KEEP_SOCKET = "_keep_socket"
_NOT_OURS = "the partial file is not this write's; start at offset 0"
# A directory (O_PATH: search permission is enough), or an entry to fstat.
_O_PATH = getattr(os, "O_PATH", os.O_RDONLY)


class FileOpError(Exception):
    pass


def _partial_name(tail: str) -> str:
    return f".{tail}.musegadget-partial"


def _ours(info: os.stat_result) -> bool:
    """A partial this account can write to and publish: a regular file of
    its own with no other name."""
    return stat.S_ISREG(info.st_mode) and info.st_uid == os.geteuid() and info.st_nlink == 1


def _identity(info: os.stat_result) -> list:
    return [info.st_dev, info.st_ino]


def _create_partial(parent: int, name: str) -> int:
    """Create the partial for a write's first chunk.

    An earlier write's partial is removed first, but only a regular file of
    this account's with one link that it can write, as a partial is;
    anything else at the name (a link, a directory, another account's file,
    a read-only file) stays and the write fails. The removal is by name: an
    account that could swap the entry before it can remove entries in this
    directory anyway.
    """
    for _ in range(3):   # another first chunk may be making it at the same time
        try:
            return os.open(name, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600, dir_fd=parent)
        except FileExistsError:
            pass
        try:
            old = os.open(name, _O_PATH | os.O_NOFOLLOW, dir_fd=parent)
        except FileNotFoundError:
            continue
        try:
            info = os.fstat(old)
            if not _ours(info) or not info.st_mode & stat.S_IWUSR:
                raise FileOpError(f"{name} is in the way; remove it to write here")
            with contextlib.suppress(FileNotFoundError):
                os.unlink(name, dir_fd=parent)
        finally:
            os.close(old)
    raise FileOpError("another write to this file is starting; try again")


def _held_partial(held: object) -> int:
    """A later chunk's partial: the file its write's first chunk made, held
    open by the service between chunks, so no name is looked up for it."""
    if not isinstance(held, int) or isinstance(held, bool) or held < 0:
        raise FileOpError("no write in progress; start at offset 0")
    try:
        fd = os.dup(held)
    except OSError:
        raise FileOpError("no write in progress; start at offset 0") from None
    if not _ours(os.fstat(fd)):   # removed (no link left) or changed hands
        os.close(fd)
        raise FileOpError(_NOT_OURS)
    return fd


def _discard(parent: int, name: str, fd: int) -> None:
    """Remove the partial, if its name still holds the file ``fd`` is."""
    with contextlib.suppress(OSError):
        if _identity(os.stat(name, dir_fd=parent, follow_symlinks=False)) == _identity(os.fstat(fd)):
            os.unlink(name, dir_fd=parent)


def _require_absolute(path: object) -> str:
    if not isinstance(path, str) or not os.path.isabs(path):
        raise FileOpError("path must be an absolute path")
    return path


def _publish_without_link(parent: int, partial: str, tail: str) -> None:
    """Rename partial to path, refusing an existing entry, without link().

    O_EXCL reserves the name atomically and never follows a symlink, so an
    existing entry still raises FileExistsError. Unlike link(), the rename()
    that fills the reservation would replace anything another process puts at
    that name between the two calls, by deleting the empty placeholder or
    renaming over it.
    """
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW
    fd = os.open(tail, flags, 0o600, dir_fd=parent)
    try:
        reserved = os.fstat(fd)
    finally:
        os.close(fd)
    try:
        os.replace(partial, tail, src_dir_fd=parent, dst_dir_fd=parent)
    except OSError:
        # Remove the placeholder, unless something else has taken the name.
        with contextlib.suppress(OSError):
            current = os.stat(tail, dir_fd=parent, follow_symlinks=False)
            if (current.st_dev, current.st_ino) == (reserved.st_dev, reserved.st_ino):
                os.unlink(tail, dir_fd=parent)
        raise


def read(request: dict) -> dict:
    path = _require_absolute(request.get("path"))
    offset = int(request.get("offset") or 0)
    limit = min(int(request.get("limit") or MAX_CHUNK_BYTES), MAX_CHUNK_BYTES)
    if offset < 0 or limit <= 0:
        raise FileOpError("offset must be >= 0 and limit > 0")
    with open(path, "rb") as f:
        size = os.fstat(f.fileno()).st_size
        f.seek(offset)
        # procfs reports zero and sysfs often reports a page, regardless of
        # the content length. Look ahead one byte to find the actual EOF.
        data = f.read(limit + 1)
    eof = len(data) <= limit
    data = data[:limit]
    next_offset = offset + len(data)
    return {
        "path": path,
        "size": size,
        "offset": offset,
        "next_offset": next_offset,
        "eof": eof,
        "data_b64": base64.b64encode(data).decode("ascii"),
    }


def write(request: dict, partial_fd: int | None = None, keep=None) -> dict:
    """Write one chunk. A later chunk writes to ``partial_fd``, the first
    chunk's file held open between chunks; a first chunk that isn't the last
    hands ``keep`` a new descriptor for the file it made, which the caller
    then owns and passes back as ``partial_fd``."""
    path = _require_absolute(request.get("path"))
    offset = int(request.get("offset") or 0)
    data = base64.b64decode(request.get("data_b64") or "", validate=True)
    if len(data) > MAX_CHUNK_BYTES:
        raise FileOpError(f"chunk larger than {MAX_CHUNK_BYTES} bytes")
    head, tail = os.path.split(path)
    if offset == 0 and request.get("create_parents"):
        os.makedirs(head, exist_ok=True)
    # Every name below is looked up in this directory, whatever happens to
    # the path above it.
    parent = os.open(head, _O_PATH | os.O_DIRECTORY)
    try:
        return _write(request, parent, path, tail, offset, data, partial_fd, keep)
    finally:
        os.close(parent)


def _write(request: dict, parent: int, path: str, tail: str, offset: int, data: bytes,
           partial_fd: int | None, keep) -> dict:
    partial = _partial_name(tail)
    if offset == 0:
        fd = _create_partial(parent, partial)
        if not _ours(os.fstat(fd)):
            # Made here, it belongs to another account: a FAT or CIFS mount
            # with a fixed uid= for another account.
            _discard(parent, partial, fd)
            os.close(fd)
            raise FileOpError("can't write here: files made in this directory belong to another "
                              "account (a mount with a fixed uid); mount it with this account's uid")
        # Keep the content private while it arrives, whatever the umask:
        # the final mode, which may be wider, is applied just before the rename.
        os.fchmod(fd, 0o600)
    else:
        fd = _held_partial(partial_fd)
    try:
        size = os.lseek(fd, 0, os.SEEK_END)
        if offset != size:
            raise FileOpError(f"expected offset {size}, got {offset}")
        view = memoryview(data)
        while view:
            view = view[os.write(fd, view):]
        written = size + len(data)
        if not request.get("final"):
            if offset == 0 and keep is not None:
                keep(os.dup(fd))
            return {"path": path, "received": written, "complete": False}
        digest = hashlib.sha256()
        os.lseek(fd, 0, os.SEEK_SET)
        for block in iter(lambda: os.read(fd, 1 << 20), b""):
            digest.update(block)
        expected = request.get("sha256")
        if expected and expected.lower() != digest.hexdigest():
            _discard(parent, partial, fd)
            raise FileOpError("sha256 mismatch; write discarded")
        # Keep the permission bits of the file being replaced, such as 0600 or
        # 0755, but not its setuid, setgid or sticky bits. A new file gets 0644,
        # less the umask.
        try:
            mode = stat.S_IMODE(os.stat(tail, dir_fd=parent).st_mode) & 0o777
        except OSError:
            umask = os.umask(0)
            os.umask(umask)
            mode = 0o644 & ~umask
        _publish(request, parent, partial, tail, fd, mode)
        return {"path": path, "size": written, "sha256": digest.hexdigest(), "complete": True}
    finally:
        os.close(fd)


def _link_open_file(fd: int, parent: int, name: str) -> bool:
    """Give the open file ``fd`` one more name in ``parent``: that file itself,
    whatever its partial name holds now. False where the system can't
    (no /proc, or a file system without hard links)."""
    try:
        os.link(f"/proc/self/fd/{fd}", name, dst_dir_fd=parent, follow_symlinks=True)
    except FileExistsError:
        raise
    except OSError as exc:
        if exc.errno in _NO_HARD_LINKS or exc.errno in (errno.ENOENT, errno.EXDEV):
            return False
        raise
    return True


def _publish(request: dict, parent: int, partial: str, tail: str, fd: int, mode: int) -> None:
    """Put the file this write made at ``tail`` with ``mode``, then drop its
    partial name if the name still holds it."""
    os.fchmod(fd, mode)
    if request.get("overwrite", True):
        # A fresh name for exactly this file, then a rename over the target.
        fresh = f".{tail}.musegadget-{secrets.token_hex(8)}"
        if _link_open_file(fd, parent, fresh):
            linked = os.fstat(fd).st_nlink
            try:
                os.replace(fresh, tail, src_dir_fd=parent, dst_dir_fd=parent)
            except OSError:
                _discard(parent, fresh, fd)
                raise
            # Had something replaced the fresh name first, the rename would
            # have published that, and this file would have one name fewer.
            if os.fstat(fd).st_nlink < linked:
                raise FileOpError("the file changed while it was published; write it again")
            _discard(parent, partial, fd)
            return
    else:
        try:
            # link() atomically refuses an existing entry, a dangling
            # symlink included.
            if _link_open_file(fd, parent, tail):
                _discard(parent, partial, fd)
                return
        except FileExistsError:
            _discard(parent, partial, fd)
            raise FileOpError("file exists and overwrite is false") from None
        except OSError:
            _discard(parent, partial, fd)
            raise
    _publish_by_name(request, parent, partial, tail, fd)


def _publish_by_name(request: dict, parent: int, partial: str, tail: str, fd: int) -> None:
    """Publish by renaming the partial's name, where the open file can't be
    linked: only while the name holds this write's file, and a rename that
    still published another one (swapped in between) reports failure, as
    does a target gone before it could be checked."""
    try:
        named = os.stat(partial, dir_fd=parent, follow_symlinks=False)
    except FileNotFoundError:
        named = None
    if named is None or _identity(named) != _identity(os.fstat(fd)):
        raise FileOpError("the partial file changed before it was published; write it again")
    if request.get("overwrite", True):
        os.replace(partial, tail, src_dir_fd=parent, dst_dir_fd=parent)
    else:
        # Like rename(), publish the partial entry itself, never a symlink's
        # target (Python 3.14 changed link()'s default to follow it).
        try:
            try:
                os.link(partial, tail, src_dir_fd=parent, dst_dir_fd=parent, follow_symlinks=False)
            except OSError as exc:
                if exc.errno not in _NO_HARD_LINKS:
                    raise
                _publish_without_link(parent, partial, tail)
        except FileExistsError:
            raise FileOpError("file exists and overwrite is false") from None
        finally:
            _discard(parent, partial, fd)
    try:
        published = os.stat(tail, dir_fd=parent, follow_symlinks=False)
    except FileNotFoundError:
        published = None
    if published is None or _identity(published) != _identity(os.fstat(fd)):
        raise FileOpError("the file changed while it was published; write it again")


OPERATIONS = {"read": read, "write": write}


def _keeper(sock: object):
    """Hand a first chunk's descriptor back to the service over ``sock``."""
    if not isinstance(sock, int) or isinstance(sock, bool):
        return None

    def keep(fd: int) -> None:
        try:
            with socket.socket(fileno=os.dup(sock)) as channel:
                socket.send_fds(channel, [b"p"], [fd])
        finally:
            os.close(fd)
    return keep


def main() -> int:
    try:
        request = json.load(sys.stdin)
        held, keep = request.pop(HELD_FD, None), _keeper(request.pop(KEEP_SOCKET, None))
        if request["op"] == "write":
            result = {"ok": True, "payload": write(request, partial_fd=held, keep=keep)}
        else:
            result = {"ok": True, "payload": OPERATIONS[request["op"]](request)}
    except (FileOpError, OSError, ValueError, KeyError) as exc:
        result = {"ok": False, "error": str(exc) or type(exc).__name__}
    json.dump(result, sys.stdout)
    return 0


if __name__ == "__main__":
    sys.exit(main())
