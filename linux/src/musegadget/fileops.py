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

A write's chunks land in a file of its own, ``partial``, inside a directory
of its own, ``.musegadget-<random>``, made in the target's directory for that
write: this account's, mode 0700, so no other account can add, swap or change
what is in it. Once the final chunk arrives and its SHA-256 matches, the file
is renamed into place from that directory (``renameat`` through the
directory's descriptor), and the directory is removed. Without overwrite,
publication refuses any existing destination directory entry; on a file
system without hard links, see ``_publish_without_link`` for the limit.

Each chunk runs in its own process, so the first hands the service
descriptors for the target's directory, its own directory and its file, which the service keeps
open and passes to the path's later chunks (``Executor.file_op``): a later
chunk looks up no name outside its own directory (it writes and publishes
through the descriptors, whatever the path names by then), and nothing is
kept on disk to say which write a directory is for. Where another account
can rename in the target's directory, only a staging directory that is
private as made is used; anything else (a default ACL to repair, a
world-writable vfat, exFAT or CIFS mount) is refused, as is making the file
in the target itself there.
"""

from __future__ import annotations

import base64
import contextlib
import errno
import hashlib
import json
import os
import re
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

# Between the service and this child only (``Executor.file_op``):
UPLOAD = "_upload"          # a write in progress: {"parent", "dir", "file" (read-only): fds, "name", "tail"}
KEEP_SOCKET = "_keep_socket"   # where a first chunk hands its descriptors back
RETRY = "_retry"            # in a result: refused before anything was written
STAGING_LEFT = "_staging_left"   # in a published write's payload: its staging directory couldn't be removed
PROBES_LEFT = "_probes_left"     # in a result: group probes that couldn't be removed (a count)
PUBLISHED = "_published"         # in a published write's payload: {"parent": [dev, ino], "file": [dev, ino]}

# Group probes made by this process that couldn't be removed (main() reports them).
_probes_left: list = []

# A write's own directory in the target's, and its file there: short, fixed
# names, whatever the target is called.
_DIRECTORY_NAME = re.compile(r"\.musegadget-[0-9a-f]{16}")
_PARTIAL = "partial"
# Without /proc, a staging directory its owner can neither read nor search
# (a default ACL of u::-w-) can't be repaired: then the file is made in the
# target directory itself, as main made it, under a fresh name of this form,
# with the same descriptor checks on every chunk.
_FLAT_NAME = re.compile(r"\.musegadget-[0-9a-f]{16}\.partial")
# How long a first chunk waits for the service to say it took the write's
# descriptors before it removes the write itself.
_HANDOFF_S = 15
_NOT_OURS = "the partial file is not this write's; start at offset 0"
_NO_WRITE = "no write in progress; start at offset 0"
# A directory (O_PATH: search permission is enough).
_O_PATH = getattr(os, "O_PATH", os.O_RDONLY)


class FileOpError(Exception):
    pass


class NotWritten(FileOpError):
    """A chunk refused before anything was written: the write can go on."""


class _NoPrivateDirectory(Exception):
    """The staging directory can't be made usable here (see _FLAT_NAME); the
    message says why."""


def _shared(parent: int) -> bool:
    """Whether another account can rename entries in ``parent``: it isn't
    this account's or root's, or it is writable by group or others and not
    sticky."""
    info = os.fstat(parent)
    open_to_others = info.st_mode & (stat.S_IWGRP | stat.S_IWOTH) and not info.st_mode & stat.S_ISVTX
    return info.st_uid not in (os.geteuid(), 0) or bool(open_to_others)


def _refuse_shared(why: str) -> FileOpError:
    return FileOpError(f"can't write here safely: {why}, and another account can rename files in "
                       "this directory")


def _flat_directory(parent: int, why: str) -> tuple:
    """The target directory as the write's own, for a file made there as main
    made it: only where no other account can rename in it. Elsewhere another
    account could swap the file between its hash and its publish, which no
    check by name can prevent, so the write is refused."""
    if _shared(parent):
        raise _refuse_shared(why)
    return os.dup(parent), f".musegadget-{secrets.token_hex(8)}.partial"


def _keeps_setgid(info: os.stat_result) -> bool:
    """Whether a chmod by this account keeps the directory's setgid bit
    (Linux clears it for an owner outside the directory's group)."""
    return (not info.st_mode & stat.S_ISGID or os.geteuid() == 0 or info.st_gid == os.getegid()
            or info.st_gid in os.getgroups())


_NONMEMBER = ("can't write here: files in this directory take its group, which this account can't "
              "give them (it isn't in that group); nothing was replaced")


def _flat(name: str) -> bool:
    return bool(_FLAT_NAME.fullmatch(name))


def _partial(name: str) -> str:
    """The write's file, by its name in the write's directory."""
    return name if _flat(name) else _PARTIAL


def _require_absolute(path: object) -> str:
    if not isinstance(path, str) or not os.path.isabs(path):
        raise FileOpError("path must be an absolute path")
    return path


def _identity(info: os.stat_result) -> tuple:
    return info.st_dev, info.st_ino


def _ours(info: os.stat_result) -> bool:
    """A partial this account can write to and publish: a regular file of
    its own with no other name."""
    return stat.S_ISREG(info.st_mode) and info.st_uid == os.geteuid() and info.st_nlink == 1


def _probe_group(parent: int) -> int:
    """The group a file made in ``parent`` gets here (its setgid, a mount
    that gives files their directory's group, a fixed gid=): read from a
    throwaway file made there. An unnamed one (O_TMPFILE) where the file
    system has them, so nothing is left even where files can be made but not
    removed; else a named one, then removed (one that can't be is reported)."""
    tmpfile = getattr(os, "O_TMPFILE", 0)
    if tmpfile:
        try:
            fd = os.open(".", tmpfile | os.O_WRONLY, 0o600, dir_fd=parent)
        except OSError:
            pass   # not on this file system (vfat, NFS): a named one, which says why if it fails too
        else:
            try:
                return os.fstat(fd).st_gid
            finally:
                os.close(fd)
    name = f".musegadget-{secrets.token_hex(8)}.probe"
    fd = os.open(name, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600, dir_fd=parent)
    try:
        info = os.fstat(fd)
        try:
            if _identity(os.stat(name, dir_fd=parent, follow_symlinks=False)) == _identity(info):
                os.unlink(name, dir_fd=parent)
        except OSError:
            _probes_left.append(name)
    finally:
        os.close(fd)
    return info.st_gid


# A staging directory refused where files can still be made (some FUSE, NFS
# or quota setups): the file is then made in the target, as main made it.
_NO_DIRECTORIES = frozenset({errno.EACCES, errno.EPERM, errno.ENOTSUP,
                             getattr(errno, "EOPNOTSUPP", errno.ENOTSUP), errno.EDQUOT, errno.EMLINK,
                             errno.ENOSPC, errno.ENOSYS})


def _make_directory(parent: int, group: int) -> tuple:
    """Make a write's own directory in ``parent``: (descriptor, name).

    A directory that needs its permissions changed (a default ACL) is
    changed only where no other account can rename in ``parent``: elsewhere
    the directory at the name might not be ours to change, so it is left
    untouched and the write refused. A chmod that would drop a setgid bit
    isn't made at all."""
    name = f".musegadget-{secrets.token_hex(8)}"
    umask = os.umask(0o077)   # 0700 from the start, whatever the caller's umask
    try:
        os.mkdir(name, 0o700, dir_fd=parent)
    except OSError as exc:
        if exc.errno in _NO_DIRECTORIES:
            raise _NoPrivateDirectory(f"this directory refuses a staging directory "
                                      f"({errno.errorcode.get(exc.errno, exc.errno)})") from None
        raise
    finally:
        os.umask(umask)
    # A handle that needs no permission on the directory itself (O_PATH): a
    # default ACL can leave its owner without read or search.
    try:
        handle = os.open(name, _O_PATH | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=parent)
    except OSError:
        raise FileOpError("the upload directory changed; try again") from None
    info = None
    try:
        info = os.fstat(handle)
        if info.st_uid != os.geteuid():
            # Made here, it belongs to another account: a FAT or CIFS mount
            # with a fixed uid= for another account (or another account put
            # its own directory at the name).
            raise FileOpError("can't write here: files made in this directory belong to another "
                              "account (a mount with a fixed uid); mount it with this account's uid")
        if not _as_made_here(parent, info, group):
            raise FileOpError("the upload directory changed; try again")
        if not info.st_mode & stat.S_IRUSR:
            _may_repair(parent, info)
        directory = _open_to_read(parent, name, handle, info)
    except BaseException:
        if info is not None and not info.st_mode & stat.S_IRUSR:
            with contextlib.suppress(OSError):
                if stat.S_IMODE(os.fstat(handle).st_mode) != stat.S_IMODE(info.st_mode):
                    _chmod_handle(handle, stat.S_IMODE(info.st_mode))   # as it was
        _remove_directory(parent, name, handle)   # only while empty
        os.close(handle)
        raise
    os.close(handle)
    made = stat.S_IMODE(info.st_mode)
    repaired = not made & stat.S_IRUSR
    try:
        if not _same_default_acl(parent, directory) or os.listdir(directory):
            # Not the directory just made: left as it was.
            raise FileOpError("the upload directory changed; try again")
        info = os.fstat(directory)
        if stat.S_IMODE(info.st_mode) & 0o777 != 0o700:
            # Not 0700 as asked (a default ACL can take the owner's search
            # permission away, or open it to others; a file system that sets
            # modes itself gives every directory the same mode). Left alone
            # otherwise, so a setgid directory's group stays for the file.
            _may_repair(parent, info)
            repaired = True
            os.fchmod(directory, 0o700 | (info.st_mode & stat.S_ISGID))
            if stat.S_IMODE(os.fstat(directory).st_mode) & 0o022:
                # The chmod changed nothing (modes set by the file system):
                # never a staging directory others can write in.
                raise FileOpError("can't write here: this file system makes every directory writable "
                                  "by others, so a write can't be kept private")
    except BaseException:
        if repaired:
            with contextlib.suppress(OSError):
                os.fchmod(directory, made)   # as it was
        _remove_directory(parent, name, directory)   # only while empty
        os.close(directory)
        raise
    return directory, name


def _may_repair(parent: int, info: os.stat_result) -> None:
    """Refuse, before any chmod, where changing a staging directory's
    permissions isn't safe: in a directory other accounts can rename in (the
    directory at the name might not be ours to change), or where the chmod
    would drop a setgid bit."""
    if _shared(parent):
        raise _refuse_shared("the staging directory isn't private as made (a default ACL, or a file "
                             "system that sets modes itself)")
    if not _keeps_setgid(info):
        raise FileOpError(_NONMEMBER)


def _as_made_here(parent: int, info: os.stat_result, group: int) -> bool:
    """Whether a directory's group and setgid bit are what one made in
    ``parent`` gets: exactly the group a file made there gets (_probe_group),
    and ``parent``'s setgid bit. Another, renamed to the name, could give
    the file another group."""
    setgid = bool(os.fstat(parent).st_mode & stat.S_ISGID)
    return info.st_gid == group and bool(info.st_mode & stat.S_ISGID) == setgid


_ACL_DEFAULT = "system.posix_acl_default"
_UNKNOWN = object()


def _default_acl(target):
    """A directory's default ACL (None for none, or no ACLs here)."""
    if not hasattr(os, "getxattr"):
        return None
    try:
        return os.getxattr(target, _ACL_DEFAULT)
    except OSError as exc:
        if exc.errno in (errno.ENODATA, errno.ENOTSUP, getattr(errno, "EOPNOTSUPP", errno.ENOTSUP)):
            return None
        raise


def _same_default_acl(parent: int, directory: int) -> bool:
    """Whether ``directory`` has the default ACL one made in ``parent`` gets
    (the same as ``parent``'s): another's would reach the file. When
    ``parent``'s can't be read, only none at all is taken."""
    ours = _default_acl(directory)
    if os.path.isdir("/proc/self/fd") and _O_PATH != os.O_RDONLY:
        theirs = _default_acl(f"/proc/self/fd/{parent}")
    else:
        theirs = _parent_default_acl(parent)
    return ours is None if theirs is _UNKNOWN else ours == theirs


def _parent_default_acl(parent: int):
    """The target directory's default ACL without /proc: through a
    descriptor to read it, else from inside it ("." needs only search, as
    in a drop box); _UNKNOWN when neither works."""
    try:
        above = os.open(".", os.O_RDONLY | os.O_DIRECTORY, dir_fd=parent)
    except OSError:
        pass
    else:
        try:
            return _default_acl(above)
        finally:
            os.close(above)
    try:
        here = os.open(".", _O_PATH | os.O_DIRECTORY)
    except OSError:
        return _UNKNOWN
    try:
        os.fchdir(parent)
        try:
            return _default_acl(".")
        finally:
            os.fchdir(here)
    except OSError:
        return _UNKNOWN
    finally:
        os.close(here)


def _open_to_read(parent: int, name: str, handle: int, info: os.stat_result) -> int:
    """A descriptor to read the directory ``handle`` holds. One its owner can
    read is opened by name and checked to be that directory, changing
    nothing (it is checked empty before any chmod); one it can't (a default
    ACL) gets its owner's permissions back through the handle first."""
    if info.st_mode & stat.S_IRUSR:
        directory = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=parent)
        if _identity(os.fstat(directory)) != _identity(info):
            os.close(directory)
            raise FileOpError("the upload directory changed; try again")
        return directory
    if not (_O_PATH != os.O_RDONLY and os.path.isdir("/proc/self/fd")) and not info.st_mode & stat.S_IXUSR:
        raise _NoPrivateDirectory("a staging directory can't be used here (no /proc, and a default "
                                  "ACL gives its owner neither read nor search)")
    _chmod_handle(handle, 0o700 | (info.st_mode & stat.S_ISGID))
    return _reopen(handle)


def _chmod_handle(handle: int, mode: int) -> None:
    """chmod the directory an O_PATH ``handle`` holds (fchmod refuses one):
    through /proc/self/fd, which needs no permission on it, or else as "."
    in it, which needs search."""
    if _O_PATH != os.O_RDONLY and os.path.isdir("/proc/self/fd"):
        os.chmod(f"/proc/self/fd/{handle}", mode)
    else:
        os.chmod(".", mode, dir_fd=handle)


def _reopen(handle: int) -> int:
    """A descriptor to read the directory ``handle`` holds: "." in it."""
    directory = os.open(".", os.O_RDONLY | os.O_DIRECTORY, dir_fd=handle)
    if _identity(os.fstat(directory)) != _identity(os.fstat(handle)):
        os.close(directory)
        raise FileOpError("the upload directory changed; try again")
    return directory


def _remove_directory(parent: int, name: str, directory: int, fd: int | None = None,
                      ours: bool = False) -> bool:
    """Remove a write's directory: its file, if it is the write's own (``fd``),
    then the directory, if the name in ``parent`` still holds it and it is
    empty (a file made in the target directory itself has no directory).
    False when a removal failed (not when the entry was already gone or,
    unless ``ours``, isn't empty because it isn't the write's)."""
    return all(_remove_parts(parent, name, directory, fd, ours or fd is not None))


def _remove_parts(parent: int, name: str, directory: int, fd: int | None, ours: bool) -> tuple:
    """(file removed, directory removed) for _remove_directory."""
    file_removed = True
    partial = _partial(name)
    if fd is not None:
        try:
            if _identity(os.stat(partial, dir_fd=directory, follow_symlinks=False)) == _identity(os.fstat(fd)):
                os.unlink(partial, dir_fd=directory)
        except FileNotFoundError:
            pass
        except OSError:
            file_removed = False
    if _flat(name):
        return file_removed, True
    directory_removed = True
    try:
        if _identity(os.stat(name, dir_fd=parent, follow_symlinks=False)) == _identity(os.fstat(directory)):
            os.rmdir(name, dir_fd=parent)
    except FileNotFoundError:
        pass
    except OSError as exc:
        # Not empty when it isn't the write's own (left alone on purpose); for
        # the write's own, an NFS client can hold its removed file there
        # (.nfs…) until the last descriptor to it closes.
        if exc.errno not in (errno.ENOTEMPTY, errno.EEXIST) or ours:
            directory_removed = False
    return file_removed, directory_removed


def _held(upload: object, file_optional: bool = False) -> tuple:
    """A later chunk's write, held open by the service between chunks:
    (target directory, write directory, file, name, target name). With
    ``file_optional``, a write whose file is already removed has file None."""
    if not isinstance(upload, dict):
        raise FileOpError(_NO_WRITE)
    keys = ("parent", "dir") if file_optional and upload.get("file") is None else ("parent", "dir", "file")
    fds = [upload.get(key) for key in keys]
    name, tail = upload.get("name"), upload.get("tail")
    if (not all(isinstance(fd, int) and not isinstance(fd, bool) and fd >= 0 for fd in fds)
            or not isinstance(name, str) or not (_DIRECTORY_NAME.fullmatch(name) or _flat(name))
            or not isinstance(tail, str) or tail in ("", ".", "..") or "/" in tail):
        raise FileOpError(_NO_WRITE)
    held: list = []
    try:
        for fd in fds:
            held.append(os.dup(fd))
    except OSError as exc:
        for fd in held:
            os.close(fd)
        if exc.errno == errno.EBADF:
            raise FileOpError(_NO_WRITE) from None   # not descriptors this child was given
        # Out of descriptors, say: the write is there, and it stays.
        raise NotWritten(f"couldn't take the write's descriptors ({type(exc).__name__}); send the chunk "
                         "again") from None
    return held[0], held[1], held[2] if len(held) == 3 else None, name, tail


def _still_ours(directory: int, fd: int, name: str) -> bool:
    """Whether the write's directory is this account's and its file is still
    in it (a file moved out, or anything put in its place, is not). One it
    can't tell (an I/O error) raises NotWritten: nothing is written, and the
    write stays for the same chunk to be sent again."""
    try:
        info = os.fstat(directory)
        partial = os.fstat(fd)
        if not (stat.S_ISDIR(info.st_mode) and (_flat(name) or info.st_uid == os.geteuid())) \
                or not _ours(partial):
            return False
        named = os.stat(_partial(name), dir_fd=directory, follow_symlinks=False)
    except FileNotFoundError:
        return False
    except OSError as exc:
        raise NotWritten(f"couldn't check the write's file ({type(exc).__name__}); send the chunk "
                         "again") from None
    return _identity(named) == _identity(partial)


def _drop(upload: object) -> tuple:
    """Remove the directory of a write the service lets go of: (file removed,
    directory removed). A write whose file is already gone (``file`` None)
    has only its directory left to remove."""
    try:
        parent, directory, fd, name, _tail = _held(upload, file_optional=True)
    except NotWritten:
        return False, False   # couldn't even look: tried again later
    except FileOpError:
        return True, True
    try:
        return _remove_parts(parent, name, directory, fd, True)
    finally:
        for held in (fd, directory, parent):
            if held is not None:
                os.close(held)


def _publish_without_link(parent: int, directory: int, tail: str, partial: str) -> None:
    """Rename the partial to ``tail``, refusing an existing entry, without link().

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
        os.replace(partial, tail, src_dir_fd=directory, dst_dir_fd=parent)
    except OSError:
        # Remove the placeholder, unless something else has taken the name.
        with contextlib.suppress(OSError):
            current = os.stat(tail, dir_fd=parent, follow_symlinks=False)
            if _identity(current) == _identity(reserved):
                os.unlink(tail, dir_fd=parent)
        raise


# Errors reading the replaced file's mode that may pass: retried rather than
# giving the new file the default mode, which can be wider.
_MAY_PASS = frozenset({errno.EIO, errno.ENOMEM, errno.ETIMEDOUT, errno.ESTALE})

# Errors from the one rename or link that publishes a write which leave
# nothing changed and may pass (a full disk or quota, an I/O error, a
# read-only remount): the write is rolled back for the chunk to be sent again.
_TRANSIENT = frozenset({errno.ENOSPC, errno.EDQUOT, errno.EIO, errno.EROFS})


class _Unpublished(Exception):
    """The publishing rename or link failed with a _TRANSIENT error."""

    def __init__(self, cause: OSError, by_link: bool):
        super().__init__(str(cause))
        self.cause = cause
        self.by_link = by_link


def _publish(request: dict, parent: int, directory: int, tail: str, partial: str) -> None:
    """Put the partial at ``tail``, from the write's own directory."""
    if request.get("overwrite", True):
        try:
            os.replace(partial, tail, src_dir_fd=directory, dst_dir_fd=parent)
        except OSError as exc:
            if exc.errno in _TRANSIENT:
                raise _Unpublished(exc, by_link=False) from None
            raise
        return
    # link() atomically refuses an existing entry (including a dangling
    # symlink); an exists()/rename() pair would let another writer's file be
    # replaced between the calls. Like rename(), it publishes the entry
    # itself, never a symlink's target (Python 3.14 changed link()'s default
    # to follow it).
    try:
        try:
            os.link(partial, tail, src_dir_fd=directory, dst_dir_fd=parent, follow_symlinks=False)
        except OSError as exc:
            if exc.errno in _TRANSIENT:
                raise _Unpublished(exc, by_link=True) from None
            if exc.errno not in _NO_HARD_LINKS:
                raise
            _publish_without_link(parent, directory, tail, partial)   # several steps: errors are final
    except FileExistsError:
        raise FileOpError("file exists and overwrite is false") from None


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


def write(request: dict, upload: object = None, keep=None) -> dict:
    """Write one chunk.

    A first chunk (offset 0) makes the write's directory and file; one that
    isn't the last hands ``keep(target directory, directory, file, name,
    target name)`` new descriptors for them, which the caller then owns and
    passes back as ``upload`` with the write's later chunks: those write and
    publish there, whatever the path names by then. A write a first chunk
    takes over from is the caller's to drop, once this one has succeeded.
    """
    try:
        path = _require_absolute(request.get("path"))
        offset = int(request.get("offset") or 0)
        if offset < 0:
            raise FileOpError("offset must be >= 0")
        data = base64.b64decode(request.get("data_b64") or "", validate=True)
        if len(data) > MAX_CHUNK_BYTES:
            raise FileOpError(f"chunk larger than {MAX_CHUNK_BYTES} bytes")
        head, tail = os.path.split(path)
        if tail in ("", ".", ".."):
            raise FileOpError("path must name a file")
    except (FileOpError, ValueError, TypeError) as exc:
        raise NotWritten(str(exc) or type(exc).__name__) from None
    umask = os.umask(0)
    os.umask(umask)
    if offset:
        return _continue(request, path, tail, offset, data, upload, umask)
    if request.get("create_parents"):
        os.makedirs(head, exist_ok=True)
    # Every name below is looked up in this directory, whatever happens to
    # the path above it, now or between chunks.
    parent = os.open(head, _O_PATH | os.O_DIRECTORY)
    try:
        group = _probe_group(parent)
        try:
            directory, name = _make_directory(parent, group)
        except _NoPrivateDirectory as exc:
            directory, name = _flat_directory(parent, str(exc))
        try:
            writer = [_create(directory, name)]
        except OSError as exc:
            _remove_directory(parent, name, directory)
            os.close(directory)
            if exc.errno not in (errno.EDQUOT, errno.ENOSPC) or _flat(name):
                raise
            # The staging directory took the last inode the file needed: with
            # it gone, the file is made in the target, as main made it.
            directory, name = _flat_directory(parent, "the staging directory took the last inode "
                                                      "the file needed")
            try:
                writer = [_create(directory, name)]
            except BaseException:
                os.close(directory)
                raise
        except BaseException:
            _remove_directory(parent, name, directory)
            os.close(directory)
            raise
        fd = -1
        try:
            # 0600 whatever a default ACL gave it: later chunks open it to write.
            os.fchmod(writer[0], 0o600)
            if stat.S_IMODE(os.fstat(writer[0]).st_mode) & 0o022:
                # The chmod changed nothing (file modes set by the file system,
                # vfat fmask=0111): others could change the bytes after their hash.
                raise FileOpError("can't write here: this file system makes files writable by others, so "
                                  "a write can't be kept private")
            _keep_group(writer[0], group)
            # Held between chunks and at publication: read-only, so nothing
            # holds the file open for writing once it is published.
            fd = _reader(directory, writer[0], _partial(name))
            result = _write_data(request, parent, directory, fd, writer, name, tail, path, 0, data, umask)
            if not result["complete"] and keep is not None:
                keep(os.dup(parent), os.dup(directory), os.dup(fd), name, tail)
            return result
        except BaseException:
            _remove_directory(parent, name, directory, fd if fd >= 0 else writer[0])
            raise
        finally:
            _close(writer)
            if fd >= 0:
                os.close(fd)
            os.close(directory)
    finally:
        os.close(parent)


def _keep_group(writer: int, group: int) -> None:
    """Give the file exactly the group one made in the target directory gets
    (_probe_group). Its own directory can lose setgid on the way (made 0700
    for an account outside that group); then the file takes the group
    itself, or the write is refused."""
    if os.fstat(writer).st_gid == group:
        return
    try:
        os.fchown(writer, -1, group)
    except OSError:
        raise FileOpError(_NONMEMBER) from None


def _create(directory: int, name: str) -> int:
    """Make the write's file, 0600 whatever the caller's umask (later chunks
    open it to write)."""
    mask = os.umask(0o077)
    try:
        return os.open(_partial(name), os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600,
                       dir_fd=directory)
    finally:
        os.umask(mask)


def _reader(directory: int, writer: int, partial: str) -> int:
    """A read-only descriptor for the file ``writer`` writes, in the write's
    directory."""
    fd = os.open(partial, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=directory)
    if _identity(os.fstat(fd)) != _identity(os.fstat(writer)):
        os.close(fd)
        raise FileOpError(_NOT_OURS)
    return fd


def _writer(directory: int, fd: int, partial: str) -> int:
    """A descriptor to write the file ``fd`` reads, in the write's directory:
    the same file, which ``fd`` keeps from being replaced by another."""
    writer = os.open(partial, os.O_WRONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=directory)
    if _identity(os.fstat(writer)) != _identity(os.fstat(fd)):
        os.close(writer)
        raise FileOpError(_NOT_OURS)
    return writer


def _close(writer: list) -> None:
    """Close the writer held in ``writer`` once, if still open."""
    fd, writer[0] = writer[0], -1
    if fd >= 0:
        os.close(fd)


def _continue(request: dict, path: str, tail: str, offset: int, data: bytes, upload: object, umask: int) -> dict:
    # The target's name is the request's, read here as the first chunk read
    # it, never the one handed back (whose bytes the service may decode in
    # another encoding).
    parent, directory, fd, name, _handed_tail = _held(upload)
    writer = [-1]
    try:
        if not _still_ours(directory, fd, name):
            _remove_directory(parent, name, directory)   # only if empty
            raise FileOpError(_NOT_OURS)
        try:
            # Everything before the first byte is written: an error here (a
            # read-only remount, an I/O error) leaves the write for the same
            # chunk to be sent again.
            writer[0] = _writer(directory, fd, _partial(name))
            size = _ready(writer[0], fd, offset)
        except OSError as exc:
            raise NotWritten(f"couldn't get the write ready ({type(exc).__name__}); send the chunk "
                             "again") from None
        try:
            return _write_data(request, parent, directory, fd, writer, name, tail, path, size, data, umask)
        except NotWritten:
            raise
        except BaseException:
            # The write is over: nothing of it stays.
            _remove_directory(parent, name, directory, fd)
            raise
    finally:
        _close(writer)
        for held in (fd, directory, parent):
            with contextlib.suppress(OSError):   # read-only and directory descriptors: nothing to lose
                os.close(held)


def _ready(writer: int, fd: int, offset: int) -> int:
    """Check that a chunk goes on where the file ends and seek there: the
    file's size."""
    size = os.fstat(fd).st_size
    if offset != size:
        raise NotWritten(f"expected offset {size}, got {offset}")
    os.lseek(writer, size, os.SEEK_SET)
    return size


def _published(parent: int, directory: int, tail: str, partial: str, fd: int, by_link: bool, error: int):
    """Whether a rename or link that reported an error published the write's
    file (``fd``) anyway; None when that can't be told. Told by the file
    itself, not only the target's name, which a consumer can move at once: a
    link left it a second name; a rename took its name in the staging
    directory."""
    try:
        info = os.fstat(fd)
        if by_link:
            if info.st_nlink > 1:
                return True
            try:
                if _identity(os.stat(tail, dir_fd=parent, follow_symlinks=False)) == _identity(info):
                    return True
            except FileNotFoundError:
                pass
            # After an I/O error the link may have been made and already taken
            # away (a consumer that opened and removed it, and maybe someone
            # else's file at the name since): can't tell. A full disk, quota or
            # read-only file system made nothing.
            return None if error == errno.EIO else False
        try:
            still = os.stat(partial, dir_fd=directory, follow_symlinks=False)
        except FileNotFoundError:
            return True
        return False if _identity(still) == _identity(info) else None
    except OSError:
        return None


def _roll_back(directory: int, fd: int, writer: list, name: str, size: int, exc: OSError) -> None:
    """Cut the write's file back to ``size`` and raise NotWritten; if that
    fails too, ``exc`` stands."""
    try:
        if writer[0] < 0:
            os.fchmod(fd, 0o600)   # as between chunks (it may have the target's mode by now)
        opened = writer[0] if writer[0] >= 0 else _writer(directory, fd, _partial(name))
        try:
            os.ftruncate(opened, size)
        finally:
            if opened != writer[0]:
                os.close(opened)
    except (OSError, FileOpError):
        raise exc from None
    raise NotWritten(f"couldn't write the chunk ({type(exc).__name__}); send it again") from None


def _write_data(request: dict, parent: int, directory: int, fd: int, writer: list, name: str,
                tail: str, path: str, size: int, data: bytes, umask: int) -> dict:
    """Write ``data`` at ``size`` (where the file ends, _ready) through
    ``writer[0]``; on the last chunk, check, close the writer and publish the
    file ``fd`` reads."""
    written = size + len(data)
    try:
        # From the first byte to publication, an I/O error (a full disk, at
        # the write or at the sync of delayed writes) takes the file back to
        # where the chunk started: the write stays exactly as acknowledged,
        # for the same chunk to be sent again.
        view = memoryview(data)
        while view:
            view = view[os.write(writer[0], view):]
        if not request.get("final"):
            _close(writer)   # delayed write errors (NFS, quotas) show up here
            return {"path": path, "received": written, "complete": False}
        os.fsync(writer[0])
        digest = hashlib.sha256()
        os.lseek(fd, 0, os.SEEK_SET)
        for block in iter(lambda: os.read(fd, 1 << 20), b""):
            digest.update(block)
        expected = request.get("sha256")
        if expected and expected.lower() != digest.hexdigest():
            raise FileOpError("sha256 mismatch; write discarded")
        # No descriptor for writing stays open once the file is published, so
        # it can be run at once (no ETXTBSY), as when it was written in place.
        _close(writer)
        # Keep the permission bits of the file being replaced, such as 0600 or
        # 0755, but not its setuid, setgid or sticky bits. A new file gets
        # 0644, less the umask; an error reading the replaced one's that may
        # pass (_MAY_PASS) is retried rather than widening its mode.
        mode = 0o644 & ~umask
        if request.get("overwrite", True):   # without overwrite, nothing is there to keep
            try:
                mode = stat.S_IMODE(os.stat(tail, dir_fd=parent).st_mode) & 0o777
            except OSError as exc:
                if exc.errno in _MAY_PASS:
                    raise
                # Not there or not readable (a symlink into a directory this
                # account can't search): the new file's mode, as before.
        # In its own 0700 directory, out of everyone's reach, it takes all of
        # its mode now. Made in the target itself, where other accounts can
        # reach it (and hold a handle to it), it never has a group or other
        # write bit before it is published, so nobody else can change the
        # bytes between their hash and publication. Replacing a file (a
        # rename, which won't fail but for errors that roll it back), it takes
        # the rest of its mode now, so it is readable and runnable the instant
        # it lands. Without overwrite (a link, refused when the name is taken),
        # it keeps only its owner's bits until the link is made: a write
        # refused for an existing file was never readable by anyone else.
        # A target that gives its group or others write permission (0664,
        # 0666) gets all of it now too: whoever that lets change the bytes
        # before the rename can change the published file anyway.
        early = mode
        if _flat(name) and not mode & 0o022:
            early = mode if request.get("overwrite", True) else mode & 0o700
        elif _flat(name) and not request.get("overwrite", True):
            early = mode & 0o700
        os.fchmod(fd, early)
    except OSError as exc:
        _roll_back(directory, fd, writer, name, size, exc)
    try:
        _publish(request, parent, directory, tail, _partial(name))
    except _Unpublished as exc:
        # The server can carry out a rename or link whose reply was lost (NFS):
        # only a write that is certainly not published is rolled back.
        published = _published(parent, directory, tail, _partial(name), fd, exc.by_link, exc.cause.errno)
        if published is None:
            raise FileOpError("couldn't tell whether the file was published; nothing was rolled back") \
                from None
        if not published:
            _roll_back(directory, fd, writer, name, size, exc.cause)
    except BaseException:
        # Refused for good: nobody else's to read while it goes, if it is
        # still where it was made. If not, a publication whose reply was lost
        # (the rename after a reservation, without hard links) may have put it
        # in place: its mode is left alone.
        try:
            unpublished = _identity(os.stat(_partial(name), dir_fd=directory, follow_symlinks=False)) \
                == _identity(os.fstat(fd))
        except OSError:
            unpublished = False
        if not unpublished:
            raise FileOpError("publication couldn't be confirmed") from None
        with contextlib.suppress(OSError):
            os.fchmod(fd, 0o600)
        raise
    if _flat(name) and mode != early:
        try:
            # Only while the target still is this file: one a consumer has
            # already moved or replaced keeps whatever mode it was given since.
            try:
                named = _identity(os.stat(tail, dir_fd=parent, follow_symlinks=False))
            except FileNotFoundError:
                named = None
            if named == _identity(os.fstat(fd)):
                os.fchmod(fd, mode)
        except OSError as exc:
            raise FileOpError(f"published, but couldn't give it the target's group or other permissions "
                              f"({type(exc).__name__})") from None
    result = {"path": path, "size": written, "sha256": digest.hexdigest(), "complete": True}
    with contextlib.suppress(OSError):   # so the service can retire other writes to the same file
        held, made = os.fstat(parent), os.fstat(fd)
        result[PUBLISHED] = {"parent": [held.st_dev, held.st_ino], "file": [made.st_dev, made.st_ino]}
    file_removed, directory_removed = _remove_parts(parent, name, directory, fd, True)
    if not (file_removed and directory_removed):
        # Published; its staging directory is left for the service to remove.
        result[STAGING_LEFT] = {"file_removed": file_removed}
    return result


OPERATIONS = {"read": read, "write": write}


def _keeper(sock: object):
    """Hand a first chunk's descriptors back to the service over ``sock``."""
    if not isinstance(sock, int) or isinstance(sock, bool):
        return None

    def keep(parent: int, directory: int, fd: int, name: str, tail: str) -> None:
        # The write stays this child's to remove until the service says it
        # holds the descriptors: without that, nothing would ever remove it.
        try:
            with socket.socket(fileno=os.dup(sock)) as channel:
                socket.send_fds(channel, [name.encode("ascii") + b"/" + os.fsencode(tail)],
                                [parent, directory, fd])
                channel.settimeout(_HANDOFF_S)
                try:
                    taken = channel.recv(16) == b"ok"
                except OSError:
                    taken = False
        finally:
            for held in (fd, directory, parent):
                os.close(held)
        if not taken:
            raise FileOpError("the service couldn't take the write's descriptors; start again at offset 0")
    return keep


def main() -> int:
    try:
        request = json.load(sys.stdin)
        upload = request.pop(UPLOAD, None)
        keep = _keeper(request.pop(KEEP_SOCKET, None))
        if request["op"] == "write":
            result = {"ok": True, "payload": write(request, upload=upload, keep=keep)}
        elif request["op"] == "drop":   # the service lets go of a write
            file_removed, directory_removed = _drop(upload)
            result = ({"ok": True, "payload": {}} if file_removed and directory_removed
                      else {"ok": False, "error": "couldn't remove the write's directory",
                            "file_removed": file_removed})
        else:
            result = {"ok": True, "payload": OPERATIONS[request["op"]](request)}
    except NotWritten as exc:
        result = {"ok": False, "error": str(exc), RETRY: True}
    except (FileOpError, OSError, ValueError, KeyError) as exc:
        result = {"ok": False, "error": str(exc) or type(exc).__name__}
    if _probes_left:
        result[PROBES_LEFT] = len(_probes_left)
    json.dump(result, sys.stdout)
    return 0


if __name__ == "__main__":
    sys.exit(main())
