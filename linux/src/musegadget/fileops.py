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

Invoked in a child process started as the account that runs commands, so file
access is limited by that account's permissions rather than the service's.
Takes a JSON request on stdin and prints a JSON result.

A write goes to a new file of its own, published atomically once the final
chunk arrives and its SHA-256 matches. Every step works by name, which is safe
only in a directory no other account can change:

- A target directory owned by this account or root, with no group or other
  write permission unless it is sticky, is private: the write's file is made
  there, under a random name.
- In any other (shared) target directory, each write gets a subdirectory of
  its own, mode 0700, and its file is made inside.

POSIX ACLs need nothing of their own: they cap named users and groups at the
ACL mask, which is what the mode's group bits show.

The subdirectory is made with mkdir and then opened by name, and another
member of the shared directory could put a directory there in between: one of
theirs, or one of ours with another group, setgid bit or default ACL. It is
used only if it is this account's, mode exactly 0700 (plus the parent's setgid
bit, which mkdir passes on), has the group a file made in the parent itself
gets (the parent's under a setgid parent, else this account's) and the
parent's default ACL, which mkdir copies. So the published file gets the group
and ACL it would get if written in place. Where new files take their
directory's group without setgid (a grpid mount) and that group isn't this
account's, or a default ACL can't be read, the write is refused; a refused
subdirectory of this account's is removed while it is empty.

Between chunks the service keeps which file the write's is (``UPLOAD``) and
holds nothing open. Each chunk opens it by name again, checks it is that same
file, this account's, a regular file with one name, in that same
subdirectory, before writing, and closes it after.
"""

from __future__ import annotations

import base64
import contextlib
import errno
import hashlib
import json
import os
import secrets
import stat
import sys
import unicodedata

MAX_CHUNK_BYTES = 64 * 1024
UPLOAD = "_upload"   # the write's file between chunks, kept by the service: {"dir", "name", "file", "sub"}
NAME = "_name"       # the name a first chunk makes its file (and subdirectory) under, chosen by the service
PUBLISHED = "_published"   # in a failed result: the file was published before the error (UPLOAD says which)
LEFT = "_left"       # in a completed result: the write's own name couldn't be removed; the service removes it
MAYBE = "_maybe"     # in a failed result: whether the file was published couldn't be told (UPLOAD says which)
VARIANTS = "_variants"   # [directory identity, name] of the service's other writes in progress
ALIASES = "_aliases"     # in a result: those of them the filesystem takes for this one
RETRY = "_retry"     # in a result: nothing changed; the same chunk can be sent again
NO_WRITE = "no write in progress; start at offset 0"

_PREFIX = ".musegadget-"
_O_PATH = getattr(os, "O_PATH", os.O_RDONLY)
_DEFAULT_ACL = "system.posix_acl_default"
# A file system without extended attributes can't carry a default ACL.
_NO_XATTRS = frozenset({errno.ENOTSUP, errno.EOPNOTSUPP})

# link() errors meaning the filesystem can't make hard links at all: FAT and
# exFAT give EPERM, some network and FUSE mounts EOPNOTSUPP/ENOTSUP or ENOSYS,
# and EMLINK for the partial, which has only one name, means one is the limit.
_NO_HARD_LINKS = frozenset(
    {errno.EPERM, errno.EMLINK, errno.ENOSYS, errno.ENOTSUP, errno.EOPNOTSUPP}
)
# Errors from the publishing rename or link that may pass and, unless a lost
# reply hides a publication (NFS), change nothing: the chunk is rolled back.
_TRANSIENT = frozenset({errno.ENOSPC, errno.EDQUOT, errno.EIO, errno.EROFS, errno.ETIMEDOUT, errno.ESTALE})
# Errors reading the replaced file's mode that may pass: retried rather than
# giving the new file the default mode, which can be wider.
_MAY_PASS = frozenset({errno.EIO, errno.ENOMEM, errno.ETIMEDOUT, errno.ESTALE})


class FileOpError(Exception):
    pass


class NotWritten(FileOpError):
    """Nothing changed: the same chunk can be sent again."""


class Published(FileOpError):
    """The write was published, then something after it failed."""

    def __init__(self, message: str, record: dict, left: bool = False):
        super().__init__(message)
        self.record = record
        self.left = left   # its own name couldn't be removed either
        self.aliases: list = []


class _Unsure(Exception):
    """Whether the write's file was published couldn't be looked at."""


class MaybePublished(Published):
    """Whether the write was published can't be told: final, nothing rolled back."""

    def __init__(self, record: dict):
        super().__init__("couldn't tell whether the file was published; nothing was rolled back", record)


class _Unpublished(Exception):
    def __init__(self, cause: OSError, by_link: bool):
        super().__init__(cause)
        self.cause, self.by_link = cause, by_link


def _require_absolute(path: object) -> str:
    if not isinstance(path, str) or not os.path.isabs(path):
        raise FileOpError("path must be an absolute path")
    return path


def _identity(info) -> list:
    return [info.st_dev, info.st_ino]


def _same(directory: int, name: str, fd: int) -> bool | None:
    """Whether ``name`` in ``directory`` is the file open at ``fd``: True;
    False (another file, or none); None (it couldn't be looked at)."""
    try:
        return _identity(os.stat(name, dir_fd=directory, follow_symlinks=False)) == _identity(os.fstat(fd))
    except (FileNotFoundError, NotADirectoryError):
        return False
    except OSError:
        return None


def new_name() -> str:
    return _PREFIX + secrets.token_hex(8)


def _is_name(name: object) -> bool:
    return isinstance(name, str) and len(name) == len(_PREFIX) + 16 and name.startswith(_PREFIX) \
        and all(c in "0123456789abcdef" for c in name[len(_PREFIX):])


def _default_acl(directory):
    """A directory's default ACL (bytes), or None without one. Any error but
    "none" or "not supported here" is raised: the caller refuses."""
    getxattr = getattr(os, "getxattr", None)
    if getxattr is None:   # no extended attributes on this system (macOS): no ACLs to inherit
        return None
    try:
        return getxattr(directory, _DEFAULT_ACL)
    except OSError as exc:
        if exc.errno == errno.ENODATA or exc.errno in _NO_XATTRS:
            return None
        raise


def _parent_acl(parent: int):
    """The target directory's default ACL, read through its held handle, so
    a directory others may write and search but not read (a drop box) is
    read too."""
    try:
        return _default_acl(f"/proc/self/fd/{parent}")
    except FileNotFoundError:   # no /proc: by opening it
        here = os.open(".", os.O_RDONLY | os.O_DIRECTORY, dir_fd=parent)
        try:
            return _default_acl(here)
        finally:
            os.close(here)


def _rmdir(parent: int, name: str, identity: list) -> None:
    """Remove the directory at ``name`` only if it is the one identified."""
    if _identity(os.stat(name, dir_fd=parent, follow_symlinks=False)) == identity:
        os.rmdir(name, dir_fd=parent)


def _private(info) -> bool:
    """Whether no other account can change entries in this directory."""
    return info.st_uid in (os.geteuid(), 0) and (not info.st_mode & 0o022 or bool(info.st_mode & stat.S_ISVTX))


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


def _start(parent: int, info, name: str) -> tuple:
    """Make the write's file: (its directory, its record, the file)."""
    sub, group = "", None
    if _private(info):
        directory = os.dup(parent)
    else:
        try:
            inherited = _parent_acl(parent)
        except OSError as exc:
            raise FileOpError(f"the target directory is shared and its default ACL couldn't be read "
                              f"({type(exc).__name__})") from None
        os.mkdir(name, 0o700, dir_fd=parent)
        directory = -1
        try:
            directory = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=parent)
            made, sub = os.fstat(directory), name
        except OSError:   # can't be opened (a default ACL without read for its owner) or looked at: removed if ours
            if directory >= 0:
                os.close(directory)
            with contextlib.suppress(OSError):
                found = os.stat(name, dir_fd=parent, follow_symlinks=False)
                if stat.S_ISDIR(found.st_mode) and found.st_uid == os.geteuid():
                    _rmdir(parent, name, _identity(found))
            raise
        setgid = info.st_mode & stat.S_ISGID
        group = info.st_gid if setgid else os.getegid()
        try:
            same_acl = _default_acl(directory) == inherited
        except OSError:
            same_acl = False
        if (made.st_uid != os.geteuid() or stat.S_IMODE(made.st_mode) != 0o700 | setgid or made.st_gid != group
                or not same_acl):
            os.close(directory)
            if made.st_uid == os.geteuid():   # this account's, while still the one made and empty
                with contextlib.suppress(OSError):
                    _rmdir(parent, name, _identity(made))
            raise FileOpError("the target directory is shared and no private directory could be made there "
                              "for the write (its group, mode or default ACL wasn't the expected one)")
    fd = -1
    try:
        fd = os.open(name, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600, dir_fd=directory)
        os.fchmod(fd, 0o600)
        made = os.fstat(fd)
        record = {"dir": sub, "name": name, "file": _identity(made), "parent": _identity(info),
                  "sub": _identity(os.fstat(directory)) if sub else None}
        if made.st_mode & 0o022 or (group is not None and made.st_gid != group):
            # A mount that sets file modes itself (vfat fmask=0111) and lets
            # others change the file, or a file that took another group.
            raise FileOpError("the target's file system would let other accounts change the file while it is "
                              "written, or give it another group")
    except BaseException:
        if fd >= 0:
            with contextlib.suppress(OSError):
                if _same(directory, name, fd):
                    os.unlink(name, dir_fd=directory)
            os.close(fd)
        if sub:
            with contextlib.suppress(OSError):
                _rmdir(parent, sub, _identity(os.fstat(directory)))
        os.close(directory)
        raise
    return directory, record, fd


def _names(record: object) -> tuple:
    """The write's subdirectory ("" if none) and file names from its record."""
    try:
        sub, name = record["dir"], record["name"]
        if not (isinstance(sub, str) and isinstance(name, str) and name.startswith(_PREFIX) and "/" not in name
                and (not sub or (sub.startswith(_PREFIX) and "/" not in sub))):
            raise TypeError
    except (KeyError, TypeError):
        raise FileOpError(NO_WRITE) from None
    return sub, name


def _reopen(parent: int, info, record: object) -> tuple:
    """The write's file again, by name, if it still is the same one: (its
    directory, the file). Not there or not the same: FileOpError(NO_WRITE)."""
    sub, name = _names(record)
    if record.get("parent") not in (None, _identity(info)):
        # The path leads to another directory for now (a switched symlink):
        # the write's file, wherever it is, is looked for again next time.
        raise NotWritten("the target directory isn't the write's for now; send the chunk again")
    directory = fd = -1
    try:
        if sub:
            directory = os.open(sub, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=parent)
            held = os.fstat(directory)
            if (_identity(held) != record["sub"] or held.st_uid != os.geteuid()
                    or held.st_mode & 0o777 != 0o700):
                raise FileOpError(NO_WRITE)
        elif _private(info):
            directory = os.dup(parent)
        else:   # shared now: by-name steps there are no longer safe
            raise FileOpError("the target directory is no longer private; start the write again at offset 0")
        fd = os.open(name, os.O_RDWR | os.O_NOFOLLOW, dir_fd=directory)
        made = os.fstat(fd)
        if (_identity(made) != record["file"] or made.st_uid != os.geteuid() or not stat.S_ISREG(made.st_mode)
                or made.st_nlink != 1):
            raise FileOpError(NO_WRITE)
        if made.st_mode & 0o022:   # made writable by others meanwhile: not trusted to be only this write's
            raise FileOpError("the write's file was opened to other accounts; start the write again at offset 0")
        return directory, fd
    except BaseException as exc:
        for held in (fd, directory):
            if held >= 0:
                os.close(held)
        if isinstance(exc, (FileNotFoundError, NotADirectoryError)) or getattr(exc, "errno", None) == errno.ELOOP:
            raise FileOpError(NO_WRITE) from None
        if isinstance(exc, OSError):   # before anything is written: the same chunk can be sent again
            raise NotWritten(f"couldn't open the write ({type(exc).__name__}); send the chunk again") from None
        raise


def _remove(parent: int, directory: int, record: dict) -> bool:
    """Remove the write's file, if its name still is it, and its subdirectory;
    False if something of it couldn't be removed."""
    done = True
    try:
        if _identity(os.stat(record["name"], dir_fd=directory, follow_symlinks=False)) == record["file"]:
            os.unlink(record["name"], dir_fd=directory)
    except FileNotFoundError:
        pass
    except OSError:
        done = False
    if record["dir"]:   # whether or not the file was still there
        try:
            _rmdir(parent, record["dir"], record["sub"])
        except FileNotFoundError:
            pass
        except OSError:
            done = False
    return done


def write(request: dict) -> dict:
    try:
        path = _require_absolute(request.get("path"))
        offset = int(request.get("offset") or 0)
        data = base64.b64decode(request.get("data_b64") or "", validate=True)
        if len(data) > MAX_CHUNK_BYTES:
            raise FileOpError(f"chunk larger than {MAX_CHUNK_BYTES} bytes")
        if offset < 0:
            raise FileOpError("offset must be >= 0")
        head, tail = os.path.split(path)
        if tail in ("", ".", "..") or "\0" in path:
            raise FileOpError("path must name a file")
    except (FileOpError, ValueError, TypeError) as exc:   # nothing touched: the write in progress goes on
        raise NotWritten(str(exc) or type(exc).__name__) from None
    if not offset and request.get("create_parents"):
        os.makedirs(head, exist_ok=True)
    try:
        parent = os.open(head, _O_PATH | os.O_DIRECTORY)
    except OSError as exc:
        if not offset:
            raise
        # Gone for now (renamed away, a mount that dropped), or unreadable:
        # the write's file, wherever it is, is checked again on the next try.
        raise NotWritten(f"couldn't open the target directory ({type(exc).__name__}); send the chunk again") \
            from None
    try:
        try:
            info = os.fstat(parent)
        except OSError as exc:
            if not offset:
                raise
            raise NotWritten(f"couldn't read the target directory ({type(exc).__name__}); send the chunk "
                             "again") from None
        if offset:
            record = request.get(UPLOAD)
            directory, fd = _reopen(parent, info, record)
        else:
            name = request.get(NAME)
            directory, record, fd = _start(parent, info, name if _is_name(name) else new_name())
        held = [fd]   # the writer, then (final chunk) a reader
        variants = request.get(VARIANTS)
        # Before publishing too, against what is at the name now: a consumer
        # may take the published file before it is compared.
        folds = _folds(directory, record) if variants else None
        before = _verdicts(parent, info, tail, variants, None, folds) if variants and request.get("final") else None
        try:
            result = _write(request, path, tail, parent, directory, held, record, offset, data)
            if variants:
                published = held[-1] if result.get("complete") else None
                result[ALIASES] = _aliases(tail, _verdicts(parent, info, tail, variants, published, folds),
                                           before if published is not None else None, folds)
            return result
        except BaseException as exc:
            if isinstance(exc, Published):
                exc.aliases = _aliases(tail, _verdicts(parent, info, tail, variants, held[-1], folds), before,
                                       folds)
            if not offset or not isinstance(exc, NotWritten):   # over: nothing of it stays
                if not _remove(parent, directory, record) and isinstance(exc, Exception):
                    exc.left_record = record   # for the service to remove
            raise
        finally:
            for fd in held:
                with contextlib.suppress(OSError):
                    os.close(fd)
            os.close(directory)
    finally:
        os.close(parent)


def _folds(directory: int, record: dict) -> bool | None:
    """Whether this directory takes names that differ only in case for one
    entry: a lookup of the write's own random name in upper case, creating
    nothing. None when that can't be told."""
    probe = record["name"].upper()
    if probe == record["name"]:
        return None
    try:
        found = os.stat(probe, dir_fd=directory, follow_symlinks=False)
    except FileNotFoundError:
        return False
    except (OSError, ValueError):
        return None
    return True if _identity(found) == record["file"] else None


def _ascii_fold(name: str) -> str:
    return "".join(c.lower() if "A" <= c <= "Z" else c for c in name)


def caseless(name: str) -> str:
    """A name as compared ignoring case, by Unicode's canonical rule."""
    return unicodedata.normalize("NFD", unicodedata.normalize("NFD", name).casefold())


def _verdicts(parent: int, info, tail: str, variants: object, published: int | None,
              folds: bool | None = None) -> dict:
    """Of ``variants`` (the service's other writes in progress), in this
    directory, whether each name is the same entry as this write's: compared
    with the published file itself (``published``, its descriptor) or, before
    publishing, with what is at ``tail``. True: that inode; False: different;
    None: can't tell. Nothing at ``tail`` while a name exists is different (a
    lookup that folds names would have found it). Nothing at either is the
    same on a directory that folds case (``folds``) for names that match under
    ASCII case folding, all the probe shows; otherwise the name is left out.
    Never raises."""
    try:
        if not isinstance(variants, list):
            return {}
        names = [item[1] for item in variants
                 if isinstance(item, list) and len(item) == 2 and item[0] == _identity(info)
                 and isinstance(item[1], str) and item[1] not in ("", ".", "..", tail)
                 and "/" not in item[1] and "\0" not in item[1]]
        if not names:
            return {}
        try:
            target = os.fstat(published) if published is not None \
                else os.stat(tail, dir_fd=parent, follow_symlinks=False)
        except FileNotFoundError:
            target = False
        except OSError:
            target = None
        verdicts = {}
        for name in names:
            try:
                other = os.stat(name, dir_fd=parent, follow_symlinks=False)
            except FileNotFoundError:
                other = False
            except ValueError:   # a name that can't be looked up
                continue
            except OSError:
                verdicts[name] = None
                continue
            if target is False:
                if other is not False:
                    verdicts[name] = False
                elif folds and _ascii_fold(name) == _ascii_fold(tail):
                    verdicts[name] = True
            elif other is False:
                verdicts[name] = False
            elif target is None:
                verdicts[name] = None
            else:
                verdicts[name] = _identity(other) == _identity(target)
        return verdicts
    except Exception:  # noqa: BLE001 - the aliases are advice; the write's own outcome stands
        return {}


def _aliases(tail: str, verdicts: dict, before: dict | None = None, folds: bool | None = None) -> list:
    """The names the filesystem takes for this write's: the same entry, or one
    that can't be told, under a name that folds to this one (a file moved onto
    another write's name isn't that write's); on a directory that keeps names
    differing in case apart (``folds`` False), none that differs in case
    alone. With ``before`` (the verdicts before publishing), one found
    different there stays different, one found the same stays the same, and
    only what couldn't be told then goes by ``verdicts``."""
    try:
        before = before or {}
        found = []
        for name in dict.fromkeys([*before, *verdicts]):
            if caseless(name) != caseless(tail) or before.get(name) is False:
                continue
            if (folds is False and name.casefold() == tail.casefold()
                    and unicodedata.normalize("NFD", name) != unicodedata.normalize("NFD", tail)):
                continue   # case alone: another entry here; canonically equivalent ones go by identity
            if before.get(name) is True or (name in verdicts and verdicts[name] is not False):
                found.append(name)
        return found
    except Exception:  # noqa: BLE001
        return []


def _write(request, path, tail, parent, directory, held, record, offset, data) -> dict:
    fd = held[0]
    try:
        size = os.fstat(fd).st_size
    except OSError as exc:
        raise NotWritten(f"couldn't get the write ready ({type(exc).__name__}); send the chunk again") from None
    if size != offset:
        raise NotWritten(f"expected offset {size}, got {offset}")
    final = bool(request.get("final"))
    try:
        os.lseek(fd, offset, os.SEEK_SET)
        view = memoryview(data)
        while view:
            view = view[os.write(fd, view):]
        os.fsync(fd)
        if not final:
            held.remove(fd)
            os.close(fd)   # its error is the chunk's: rolled back
            result = {"path": path, "received": offset + len(data), "complete": False}
            return {**result, UPLOAD: record} if not offset else result
        # The writer is closed before publication, so a program can be run
        # the instant it lands (no ETXTBSY); a reader stands in for it.
        reader = os.open(record["name"], os.O_RDONLY | os.O_NOFOLLOW, dir_fd=directory)
        held.append(reader)
        if _identity(os.fstat(reader)) != record["file"]:
            raise FileOpError(NO_WRITE)
        held.remove(fd)
        os.close(fd)
        fd = reader
        digest = hashlib.sha256()
        os.lseek(fd, 0, os.SEEK_SET)
        for block in iter(lambda: os.read(fd, 1 << 20), b""):
            digest.update(block)
        expected = request.get("sha256")
        if expected and str(expected).lower() != digest.hexdigest():
            raise FileOpError("sha256 mismatch; write discarded")
        mode = _mode(request, parent, tail)
        # Out of everyone's reach in its own subdirectory, it takes its mode
        # now. Made in the target itself, where others may hold a handle to
        # it, it takes it now only when replacing a file in a directory only
        # its owner can write (a rename, which fails only on errors that undo
        # the chunk), so it lands readable and runnable; any group or other
        # write bit comes only once it is published, so a chunk rolled back
        # and sent again was never writable through a handle opened meanwhile.
        # Without overwrite (a link, refused when the name is taken), or in a
        # sticky directory others write too (where the rename itself can be
        # refused for another account's file), it keeps its owner's bits until
        # it is published, so a write refused there was never readable by
        # others.
        sticky = os.fstat(parent).st_mode & 0o022
        early = (mode if record["dir"] else mode & ~0o022 if request.get("overwrite", True) and not sticky
                 else mode & 0o700)
        os.fchmod(fd, early)
    except OSError as exc:
        _roll_back(directory, record, offset, exc, held)
    try:
        _publish(request, parent, directory, tail, record["name"], fd)
    except _Unpublished as exc:
        published = _published(parent, directory, tail, record["name"], fd, exc.by_link, exc.cause.errno)
        if published is None:
            raise MaybePublished(record) from None
        if not published:
            _roll_back(directory, record, offset, exc.cause, held)
    except _Unsure:
        raise MaybePublished(record) from None
    except FileOpError:   # a definite collision (the name is taken): refused
        with contextlib.suppress(OSError):
            os.fchmod(fd, 0o600)
        raise
    except BaseException:
        # A definite error (an ambiguous one is reconciled above): refused for
        # good, unless the target is the write's file after all; can't tell
        # if neither name, looked at, is.
        target = _same(parent, tail, fd)
        if target is not True:
            if target is False and _same(directory, record["name"], fd) is True:
                with contextlib.suppress(OSError):   # nobody else's to read while it goes
                    os.fchmod(fd, 0o600)
                raise
            raise MaybePublished(record) from None
    left = False
    if not request.get("overwrite", True):
        try:   # the link left the write's own name too
            os.unlink(record["name"], dir_fd=directory)
        except FileNotFoundError:
            pass
        except OSError:
            left = True
    if mode != early:
        # Only while its mode is still the one set here, wherever the file is
        # now: a consumer may have moved it, or set its own (left alone).
        try:
            if stat.S_IMODE(os.fstat(fd).st_mode) == early:
                os.fchmod(fd, mode)
        except OSError as exc:
            raise Published(f"published, but couldn't give it its mode ({type(exc).__name__})", record, left) \
                from None
    if record["dir"]:
        try:
            _rmdir(parent, record["dir"], record["sub"])
        except FileNotFoundError:
            pass
        except OSError:
            left = True
    result = {"path": path, "size": offset + len(data), "sha256": digest.hexdigest(), "complete": True}
    if left:
        result[LEFT] = True
    return {**result, UPLOAD: record} if not offset else result   # which file it was, for the service


def _mode(request: dict, parent: int, tail: str) -> int:
    """Keep the permission bits of this account's own file being replaced,
    such as 0600 or 0755, but not its setuid, setgid or sticky bits; another
    account's file, or a symlink's regular target, caps the default with its
    bits (one that can't be looked at, owner-only); a directory is refused. A
    new file gets 0644, less the umask, but only where nothing is at the
    name: any other error looking at it rolls the chunk back to be sent
    again, rather than widening its mode."""
    umask = os.umask(0)
    os.umask(umask)
    mode = 0o644 & ~umask
    if request.get("overwrite", True):   # without overwrite, nothing is there to keep
        try:
            replaced = os.stat(tail, dir_fd=parent, follow_symlinks=False)
            if stat.S_ISDIR(replaced.st_mode):   # refused before the file takes any mode
                raise FileOpError("the path is a directory")
            if stat.S_ISREG(replaced.st_mode):   # this account's own keeps its bits; another's caps the default
                bits = stat.S_IMODE(replaced.st_mode) & 0o777
                mode = bits if replaced.st_uid == os.geteuid() else mode & bits
            elif stat.S_ISLNK(replaced.st_mode):   # replaced itself; a regular target caps the default
                try:
                    target = os.stat(tail, dir_fd=parent)
                except (FileNotFoundError, NotADirectoryError):   # dangling: nothing to keep
                    pass
                except OSError as exc:   # a loop or a closed directory: no target it can be told from
                    if exc.errno in _MAY_PASS:
                        raise
                    mode &= 0o700
                else:
                    if stat.S_ISREG(target.st_mode):
                        mode &= stat.S_IMODE(target.st_mode)
        except FileNotFoundError:   # nothing there: a new file
            pass
    return mode


def _roll_back(directory: int, record: dict, offset: int, exc: OSError, held: list):
    """Undo a chunk that failed after its first byte: the write is as before
    it. Its mode goes back to 0600 through the chunk's own descriptor first
    (the publication mode may not let even its owner write, 0444), then a
    writer of its own, by name and checked, truncates it."""
    try:
        for fd in held:
            os.fchmod(fd, 0o600)
        writer = os.open(record["name"], os.O_WRONLY | os.O_NOFOLLOW, dir_fd=directory)
        try:
            if _identity(os.fstat(writer)) != record["file"]:
                raise OSError(errno.ESTALE, "not the write's file")
            os.fchmod(writer, 0o600)
            os.ftruncate(writer, offset)
        finally:
            os.close(writer)
    except OSError:
        raise FileOpError(f"couldn't undo a failed chunk ({type(exc).__name__})") from None
    raise NotWritten(f"chunk not written ({type(exc).__name__}); send it again") from None


def _publish(request: dict, parent: int, directory: int, tail: str, name: str, fd: int) -> None:
    if request.get("overwrite", True):
        try:
            os.replace(name, tail, src_dir_fd=directory, dst_dir_fd=parent)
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
            os.link(name, tail, src_dir_fd=directory, dst_dir_fd=parent, follow_symlinks=False)
        except OSError as exc:
            if exc.errno in _TRANSIENT:
                raise _Unpublished(exc, by_link=True) from None
            if exc.errno not in _NO_HARD_LINKS:
                raise
            _publish_without_link(parent, directory, tail, name)
    except FileExistsError:
        same = _same(parent, tail, fd)
        if same:   # a replayed link whose first reply was lost: it is the write's
            return
        if same is None:
            raise _Unsure from None
        raise FileOpError("file exists and overwrite is false") from None


def _publish_without_link(parent: int, directory: int, tail: str, name: str) -> None:
    """Rename the write's file to ``tail``, refusing an existing entry, without link().

    O_EXCL reserves the name atomically and never follows a symlink, so an
    existing entry still raises FileExistsError. Unlike link(), the rename()
    that fills the reservation would replace anything another process puts at
    that name between the two calls, by deleting the empty placeholder or
    renaming over it.
    """
    try:
        fd = os.open(tail, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600, dir_fd=parent)
    except OSError as exc:
        if exc.errno in _TRANSIENT:
            # Its reply may have been lost after the placeholder was made: the
            # chunk is sent again only once the name is known to be free.
            try:
                os.stat(tail, dir_fd=parent, follow_symlinks=False)
            except FileNotFoundError:
                raise _Unpublished(exc, by_link=False) from None   # rolled back
            except OSError:
                pass
            raise FileOpError("couldn't tell whether the name was reserved; nothing was published") from None
        raise
    try:
        reserved = os.fstat(fd)
    finally:
        os.close(fd)
    try:
        os.replace(name, tail, src_dir_fd=directory, dst_dir_fd=parent)
    except OSError as exc:
        # Remove the placeholder, unless something else has taken the name. A
        # chunk is only ever sent again once it is gone: otherwise the retry
        # would find its own reservation in the way.
        try:
            held = os.stat(tail, dir_fd=parent, follow_symlinks=False)
        except FileNotFoundError:
            held = None
        except OSError:
            raise _Unsure from None   # what holds the name can't be seen: maybe the write's file
        if held is not None and _identity(held) == _identity(reserved):
            try:
                os.unlink(tail, dir_fd=parent)
            except FileNotFoundError:
                pass
            except OSError:   # the reservation still holds the name: nothing published
                raise FileOpError("the name reserved for the file couldn't be freed after a failed rename") \
                    from None
        if exc.errno in _TRANSIENT:   # reconciled and, if nothing was published, rolled back
            raise _Unpublished(exc, by_link=False) from None
        raise


def _published(parent: int, directory: int, tail: str, name: str, fd: int, by_link: bool, error: int):
    """Whether a rename or link that reported an error published the write's
    file anyway; None when that can't be told. Published only if the target
    is the write's file; not published if the write's own name still is (its
    only name, after a link); anything else can't be told."""
    target = _same(parent, tail, fd)
    if target is not False:
        return target
    if by_link:
        # Another link to the file (made, then moved by a consumer, or
        # someone's backup), or an I/O error that may hide a link already
        # taken away: can't tell. A full disk, quota or read-only file
        # system made nothing.
        try:
            linked = os.fstat(fd).st_nlink > 1
        except OSError:
            return None
        return None if linked or error in (errno.EIO, errno.ETIMEDOUT, errno.ESTALE) else False
    return False if _same(directory, name, fd) else None


def _drop_unknown(parent: int, info, name: object) -> dict:
    """A first chunk that failed before its file was known (a timeout): its
    name, the service's own random choice, is enough to find it. Removed if it
    is this account's regular file (in its own subdirectory, if shared)."""
    if not _is_name(name):
        return {}
    uid = os.geteuid()
    with contextlib.suppress(FileNotFoundError, NotADirectoryError):
        if _private(info):
            made = os.stat(name, dir_fd=parent, follow_symlinks=False)
            if made.st_uid == uid and stat.S_ISREG(made.st_mode):
                os.unlink(name, dir_fd=parent)
            return {}
        directory = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=parent)
        try:
            held = os.fstat(directory)
            if held.st_uid != uid or held.st_mode & 0o777 != 0o700:
                return {}
            with contextlib.suppress(FileNotFoundError):
                made = os.stat(name, dir_fd=directory, follow_symlinks=False)
                if made.st_uid == uid and stat.S_ISREG(made.st_mode):
                    os.unlink(name, dir_fd=directory)
            _rmdir(parent, name, _identity(held))
        finally:
            os.close(directory)
    return {}


def _drop_known(parent: int, info, record: object) -> dict:
    """Remove a write's file by name if the name still is it (device and
    inode), opening nothing: whatever mode or links an interrupted final
    chunk left it with. In its own subdirectory (checked first), or in the
    target while that is still private."""
    try:
        sub, name = _names(record)
    except FileOpError:
        return {}
    if record.get("parent") not in (None, _identity(info)):   # the path leads elsewhere now
        raise FileOpError("the target directory isn't the write's")
    if not sub:
        if _private(info) and not _remove(parent, parent, record):
            raise FileOpError("couldn't remove the write's file")
        return {}
    try:
        directory = os.open(sub, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=parent)
    except (FileNotFoundError, NotADirectoryError):
        return {}
    except OSError as exc:
        if exc.errno == errno.ELOOP:
            return {}
        raise
    try:
        held = os.fstat(directory)
        if _identity(held) != record["sub"] or held.st_uid != os.geteuid() or held.st_mode & 0o777 != 0o700:
            return {}
        if not _remove(parent, directory, record):
            raise FileOpError("couldn't remove the write's file")
    finally:
        os.close(directory)
    return {}


def drop(request: dict) -> dict:
    """Remove the file of a write the service lets go of, if it still is it."""
    head = os.path.dirname(_require_absolute(request.get("path")))
    parent = os.open(head, _O_PATH | os.O_DIRECTORY)
    try:
        record = request.get(UPLOAD)
        if isinstance(record, dict) and record.get("file") is None:
            return _drop_unknown(parent, os.fstat(parent), record.get("name"))
        return _drop_known(parent, os.fstat(parent), record)
    finally:
        os.close(parent)


OPERATIONS = {"read": read, "write": write, "drop": drop}


def main() -> int:
    try:
        request = json.load(sys.stdin)
        result = {"ok": True, "payload": OPERATIONS[request["op"]](request)}
    except (FileOpError, OSError, ValueError, KeyError) as exc:
        result = {"ok": False, "error": str(exc) or type(exc).__name__}
        if isinstance(exc, NotWritten):
            result[RETRY] = True
        elif isinstance(exc, MaybePublished):
            result.update({MAYBE: True, UPLOAD: exc.record})
        elif isinstance(exc, Published):
            result.update({PUBLISHED: True, UPLOAD: exc.record})
            if exc.left:
                result[LEFT] = True
            if exc.aliases:
                result[ALIASES] = exc.aliases
        left = getattr(exc, "left_record", None)
        if left is not None:   # it couldn't be removed: the service does
            result.update({UPLOAD: left, LEFT: True})
    json.dump(result, sys.stdout)
    return 0


if __name__ == "__main__":
    sys.exit(main())
