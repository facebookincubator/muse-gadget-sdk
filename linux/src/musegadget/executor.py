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

"""The commands a Muse can invoke on this device.

Shell commands, file operations and the owner's drop-in commands
(``musegadget.commands``) run in child processes as a separate,
unprivileged account (``run_as``), never as the service account, which owns
the device credentials. A command gets exactly the access that account has.
"""

from __future__ import annotations

import contextlib
import contextvars
import errno
import json
import logging
import os
import pwd
import select
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
from collections import OrderedDict
from dataclasses import dataclass
from typing import Iterable

from musegadget import __version__, device_guide, reaper
from musegadget import fileops
from musegadget.commands import DropInCommand, InvalidCommand
from musegadget.link_client import (
    DEFAULT_MODEL_ID, DEFAULT_MODEL_NAME, DeviceDescription, MAX_CONTROL_MESSAGE_BYTES,
    REGISTER_ID_BYTES, encode_message,
)

log = logging.getLogger(__name__)

DEFAULT_TIMEOUT_S = 120
MAX_TIMEOUT_S = 600
# How long to wait for output after killing a timed-out command's process group.
KILL_GRACE_S = 2
# Bound draining after the direct child exits, even if descendants hold its pipes.
DRAIN_S = 0.5
# Give all three pipes a turn, even if one output stream stays readable.
READ_SLICE_S = 0.01
# The control stream accepts at most 256 KiB per message from the device; leave
# room for the JSON envelope and escaping.
MAX_OUTPUT_BYTES = 96 * 1024
SAFE_PATH = "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
# Held while a file.write chunk runs (Executor.file_op).
_FILE_WRITES = threading.Lock()
# The executor's generation when the running command's session began, set by
# the session's callback (Service): whatever the command waits for after that,
# a write it carries touches nothing of a later owner's. None outside one.
ADMITTED = contextvars.ContextVar("musegadget_admitted_generation", default=None)
# Writes one Executor keeps in progress at once; past this, the oldest is
# discarded (fileops removes its directory). Each holds 3 descriptors, so
# fewer under a low descriptor limit (_upload_cap).
_MAX_UPLOADS = 64
# Descriptors a chunk needs while it runs (its socket pair, the child's
# pipes, the drop child for an eviction), kept free for any write to finish.
_CHUNK_FDS = 16
# How often removals that failed are tried again, besides close and owner change.
_RETRY_S = 60.0


def _upload_cap() -> int:
    """Uploads to hold at once: at most half the descriptor limit, so the
    rest of the service and the next chunk always have descriptors."""
    try:
        import resource
        soft = resource.getrlimit(resource.RLIMIT_NOFILE)[0]
    except (ImportError, OSError, ValueError):
        return _MAX_UPLOADS
    if soft < 0 or soft == getattr(resource, "RLIM_INFINITY", -1):
        return _MAX_UPLOADS
    return max(1, min(_MAX_UPLOADS, soft // 2 // 3))


def _free_fds() -> int | None:
    """Descriptors this process can still open, where it can tell."""
    try:
        import resource
        soft = resource.getrlimit(resource.RLIMIT_NOFILE)[0]
        if soft < 0 or soft == resource.RLIM_INFINITY:
            return None
        return soft - len(os.listdir("/proc/self/fd"))
    except (ImportError, OSError, ValueError):
        return None


@dataclass
class _Upload:
    parent: int
    directory: int
    file: int
    name: str
    tail: str

    def fds(self) -> tuple:
        return (self.parent, self.directory) + ((self.file,) if self.file >= 0 else ())

    def message(self) -> dict:
        return {"parent": self.parent, "dir": self.directory, "file": self.file if self.file >= 0 else None,
                "name": self.name, "tail": self.tail}

    def borrow(self) -> "_Upload":
        """A copy with descriptors of its own (dup), for one chunk's child:
        closing this upload meanwhile can't change what the child gets."""
        fds: list = []
        try:
            for fd in (self.parent, self.directory, self.file):
                fds.append(os.dup(fd) if fd >= 0 else -1)
        except OSError:
            for fd in fds:
                if fd >= 0:
                    os.close(fd)
            raise
        return _Upload(fds[0], fds[1], fds[2], self.name, self.tail)

    def release_file(self) -> None:
        """Let go of the file once it is removed: an NFS client keeps a
        removed file (.nfs…) in the directory while a descriptor holds it."""
        if self.file >= 0:
            fd, self.file = self.file, -1
            os.close(fd)

    def close(self) -> None:
        """Close its descriptors, once: each is -1 after."""
        self.release_file()
        for field in ("directory", "parent"):
            fd = getattr(self, field)
            if fd >= 0:
                setattr(self, field, -1)
                os.close(fd)


def _receive(channel: socket.socket, box: list) -> None:
    """Take the descriptors a first chunk hands back and tell it whether they
    arrived (it removes the write itself otherwise). Ends when the channel
    is shut down."""
    try:
        message, fds, flags, _ = socket.recv_fds(channel, _HANDOFF_BYTES, 3)
    except OSError:
        return
    upload = _handoff(message, fds, flags)
    try:
        channel.send(b"ok" if upload is not None else b"no")
    except OSError:
        if upload is not None:
            upload.close()
        return
    if upload is not None:
        box.append(upload)


def _upload_key(path) -> str | None:
    """The table key for a write's path: spellings of the same path that differ
    only in repeated separators or ``.`` components are one write, as they
    named one partial file before. Nothing is resolved: a symlink or ``..``
    keeps its own spelling."""
    if not isinstance(path, str):
        return None
    if not path.startswith("/"):
        return path   # refused by the child
    return "/" + "/".join(part for part in path.split("/") if part not in ("", "."))


def _never_started(exc: BaseException) -> bool:
    """Whether a failed chunk's child never started (it couldn't be made, or
    its gate refused), so nothing was written."""
    return isinstance(exc, (reaper.SpawnRefused, reaper.SpawnFailed))


# Room for the staging name, "/" and any file name a file system allows.
_HANDOFF_BYTES = 8192


def _handoff(message: bytes, fds: list, flags: int):
    """The write a first chunk handed back, if all of it arrived (its
    descriptors and its whole message: a cut file name would publish
    elsewhere)."""
    name, slash, tail = message.partition(b"/")
    if len(fds) == 3 and slash and not flags & (socket.MSG_CTRUNC | socket.MSG_TRUNC):
        try:
            return _Upload(fds[0], fds[1], fds[2], name.decode("ascii"), os.fsdecode(tail))
        except UnicodeDecodeError:
            pass
    for fd in fds:
        os.close(fd)
    return None


COMMAND_SPECS = {
    "system.run": {
        "description": (
            "Run a shell command on this Linux device with bash and return its "
            "stdout, stderr and exit code. Output over 96 KiB per stream is "
            "truncated."
        ),
        "required": {
            "command": {"type": "string", "description": "Shell command line to run."},
        },
        "optional": {
            "cwd": {"type": "string", "description": "Working directory. Default: the account's home."},
            "timeout_ms": {"type": "integer", "description": "Kill the command after this long. Default 120000, max 600000."},
        },
        "timeout_ms": MAX_TIMEOUT_S * 1000 + 5000,
    },
    "file.read": {
        "description": "Read up to 64 KiB of a file, base64-encoded. Call again with next_offset until eof.",
        "required": {
            "path": {"type": "string", "description": "Absolute path."},
        },
        "optional": {
            "offset": {"type": "integer", "description": "Byte offset. Default 0."},
            "limit": {"type": "integer", "description": "Max bytes, up to 65536."},
        },
    },
    "file.write": {
        "description": (
            "Write a file in chunks of up to 64 KiB (base64). Start at offset 0, "
            "send chunks in order, and set final=true on the last one; the file "
            "is replaced atomically, and only if sha256 (when given) matches."
        ),
        "required": {
            "path": {"type": "string", "description": "Absolute destination path."},
            "data_b64": {"type": "string", "description": "This chunk's bytes, base64-encoded."},
        },
        "optional": {
            "offset": {"type": "integer", "description": "Byte offset of this chunk. Default 0."},
            "final": {"type": "boolean", "description": "True on the last chunk. Default false."},
            "sha256": {"type": "string", "description": "Hex SHA-256 of the whole file, checked on the final chunk."},
            "create_parents": {"type": "boolean", "description": "Create missing parent directories. Default false."},
            "overwrite": {"type": "boolean", "description": "Replace an existing file. Default true."},
        },
    },
    "device.health": {
        "description": "Device status: uptime, load, memory, disk, temperature, software version.",
        "required": {},
        "optional": {},
    },
}


@dataclass(frozen=True)
class Account:
    name: str
    uid: int
    gid: int
    home: str

    @classmethod
    def lookup(cls, name: str) -> "Account":
        entry = pwd.getpwnam(name)
        return cls(entry.pw_name, entry.pw_uid, entry.pw_gid, entry.pw_dir)

    @classmethod
    def current(cls) -> "Account":
        entry = pwd.getpwuid(os.getuid())
        return cls(entry.pw_name, entry.pw_uid, entry.pw_gid, entry.pw_dir)


def ok(payload: dict) -> dict:
    return {"ok": True, "payload": payload}


def error(message: str) -> dict:
    return {"ok": False, "error": message}


class Executor:
    def __init__(self, account: Account, drop_ins: Iterable[DropInCommand] = ()) -> None:
        self.account = account
        # The session answers device.guide itself, so a drop-in by that name would never run.
        self._drop_ins = {c.name: c for c in drop_ins
                          if c.name not in COMMAND_SPECS and c.name != device_guide.COMMAND}
        self.drop_ins = dict(self._drop_ins)
        # Each write in progress, by path: the target's directory and the
        # directory and file its first chunk made, held open for its later
        # chunks (fileops).
        self._uploads: OrderedDict = OrderedDict()
        # Writes let go of whose directories couldn't be removed yet (the
        # drop child couldn't start): tried again at the next cleanup.
        self._discards: list = []
        # Writes let go of on the write path (replaced or evicted), removed by
        # one background worker that runs until none is left (_draining).
        self._fresh: list = []
        self._draining = False
        self._drainer = None
        self._discards_lock = threading.Lock()
        # Guards the table of uploads against release() and close() from
        # other threads; a chunk borrows its upload's descriptors under it.
        self._table = threading.Lock()
        self._generation = 0   # one more at each release (an owner change)
        self._retried = 0.0
        self._retrying = threading.Lock()

    def specs(self, *, node_id: str = "", display_name: str = "", version: str = __version__,
              model_id: str = DEFAULT_MODEL_ID, model_name: str = DEFAULT_MODEL_NAME,
              guide: str | None = None) -> dict:
        """Admit whole definitions in name order using the actual register envelope.

        Service supplies its metadata. Refused definitions aren't executable; the
        built-ins are always retained. No command count or character-count estimate.
        """
        specs = dict(COMMAND_SPECS)
        device = DeviceDescription(node_id, display_name, version, specs, model_id, model_name, guide)

        def fits() -> bool:
            encoded = encode_message(device.register_message("0" * REGISTER_ID_BYTES))
            return len(encoded) <= MAX_CONTROL_MESSAGE_BYTES

        if not fits():
            raise ValueError("device metadata and built-in commands exceed the registration budget")
        admitted = {}
        for name, command in sorted(self._drop_ins.items()):
            specs[name] = command.spec
            if fits():
                admitted[name] = command
            else:
                del specs[name]
                log.warning("skipping command %s: link.register would exceed %d bytes",
                            name, MAX_CONTROL_MESSAGE_BYTES)
        self.drop_ins = admitted
        return specs

    @property
    def generation(self) -> int:
        """One more at each owner change (release). Read when a command is
        admitted, it fences the command from the next owner's writes."""
        with self._table:
            return self._generation

    def run(self, command: str, params: dict, timeout_ms: int | None = None, *,
            generation: int | None = None) -> dict:
        """Run one command; ``generation`` is the executor's when the command
        was admitted (by default ADMITTED, set for each session's commands)."""
        if generation is None:
            generation = ADMITTED.get()
        try:
            if command == "system.run":
                return self.system_run(params, timeout_ms)
            if command in ("file.read", "file.write"):
                return self.file_op(command.split(".")[1], params, generation=generation)
            if command == "device.health":
                return ok(device_health())
            if command in self.drop_ins:
                return self.run_drop_in(self.drop_ins[command], params)
        except Exception as exc:
            log.exception("%s failed", command)
            return error(f"{type(exc).__name__}: {exc}")
        return error(f"unsupported command: {command}")

    # -- Child processes ------------------------------------------------------

    def _child_options(self) -> dict:
        env = {
            "HOME": self.account.home,
            "USER": self.account.name,
            "LOGNAME": self.account.name,
            "PATH": SAFE_PATH,
            "LANG": os.environ.get("LANG", "C.UTF-8"),
        }
        options: dict = {"env": env, "start_new_session": True}
        if os.geteuid() == 0 and self.account.uid != 0:
            options.update(user=self.account.uid, group=self.account.gid,
                           extra_groups=os.getgrouplist(self.account.name, self.account.gid))
        return options

    def system_run(self, params: dict, timeout_ms: int | None) -> dict:
        command = params.get("command")
        if not isinstance(command, str) or not command.strip():
            return error("command is required")
        requested = params.get("timeout_ms") or timeout_ms
        timeout_s = min(int(requested) / 1000 if requested else DEFAULT_TIMEOUT_S, MAX_TIMEOUT_S)
        cwd = params.get("cwd") or self.account.home
        log.info("system.run as %s (timeout %ss)", self.account.name, timeout_s)
        started = time.monotonic()
        try:
            stdout, stderr, exit_code, timed_out = self._run_child(
                ["/bin/bash", "-c", command], cwd, timeout_s)
        except OSError as exc:
            return error(f"could not start command: {exc}")
        out, out_cut = _clip(stdout)
        err, err_cut = _clip(stderr)
        return ok({
            "stdout": out,
            "stderr": err,
            "exit_code": exit_code,
            "timed_out": timed_out,
            "truncated": out_cut or err_cut,
            "duration_ms": int((time.monotonic() - started) * 1000),
        })

    def run_drop_in(self, command: DropInCommand, params: dict) -> dict:
        try:
            request = json.dumps(command.check_params(params)).encode()
        except InvalidCommand as exc:
            return error(str(exc))
        timeout_s = command.timeout_ms / 1000
        log.info("%s as %s (timeout %ss)", command.name, self.account.name, timeout_s)
        try:
            stdout, stderr, exit_code, timed_out = self._run_child(
                list(command.argv), self.account.home, timeout_s, stdin=request)
        except OSError as exc:
            return error(f"could not start {command.argv[0]}: {exc}")
        if timed_out:
            return error(f"{command.name} timed out after {timeout_s:g}s")
        if exit_code != 0:
            lines = stderr.decode(errors="replace").strip().splitlines()
            reason = f": {lines[-1][:500]}" if lines else ""
            return error(f"{command.name} exited with {exit_code}{reason}")
        out, cut = _clip(stdout)
        if not cut:
            try:
                payload = json.loads(out)
            except ValueError:
                payload = None
            if isinstance(payload, dict):
                return ok(payload)
        return ok({"output": out, "truncated": True} if cut else {"output": out})

    def _run_child(self, argv: list, cwd: str, timeout_s: float,
                   stdin: bytes | None = None) -> tuple[bytes, bytes, int, bool]:
        """Run ``argv`` as the account. Returns stdout, stderr, exit code, timed out.

        On timeout the whole process group is killed. Raises OSError if it
        can't start.
        """
        proc = reaper.ReapingPopen(
            argv, cwd=cwd,
            stdin=subprocess.DEVNULL if stdin is None else subprocess.PIPE,
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0,
            **self._child_options(),
        )
        try:
            timed_out, stdout, stderr = _wait_for_shell(proc, timeout_s, stdin)
            if timed_out:
                _kill_group(proc)
                _, more_out, more_err = _wait_for_shell(proc, KILL_GRACE_S)
                stdout = (stdout + more_out)[:MAX_OUTPUT_BYTES + 1]
                stderr = (stderr + more_err)[:MAX_OUTPUT_BYTES + 1]
            proc.wait(timeout=KILL_GRACE_S)
            return stdout, stderr, proc.returncode, timed_out
        except BaseException:
            # Close and reap our own child on cancellation or a pipe failure, too.
            _kill_group(proc)
            proc.wait(timeout=KILL_GRACE_S)
            raise
        finally:
            for pipe in (proc.stdin, proc.stdout, proc.stderr):
                if pipe is not None:
                    pipe.close()

    def file_op(self, op: str, params: dict, generation: int | None = None) -> dict:
        if op != "write":
            return self._file_op(op, params)
        # One chunk at a time: two at once could append to a file the other
        # has just hashed or published.
        with _FILE_WRITES:
            return self._write_chunk(params, generation)

    def _write_chunk(self, params: dict, admitted: int | None = None) -> dict:
        key = _upload_key(params.get("path"))
        # Each chunk runs in a new child. The first hands back descriptors
        # for the target's directory and the directory and file it made,
        # which this process keeps open and passes to the path's later
        # chunks. Muse's own values for these never stand in.
        try:   # as the child reads it: "0" starts a write too
            first = int(params.get("offset") or 0) == 0
        except (TypeError, ValueError):
            first = False   # the child refuses it
        with self._table:
            if admitted is not None and admitted != self._generation:
                # Admitted for the last owner (a command still running after
                # an unpair): nothing of it touches the next owner's writes.
                return error("the device's owner changed; start the write again at offset 0")
            current = self._uploads.get(key)
            generation = self._generation
        if first:
            with self._discards_lock:
                backlog = len(self._fresh) >= _upload_cap()
            if backlog:
                # As many writes as can be held are still waiting to be
                # removed (a hung mount): a new one, which could push out
                # another, waits until they are.
                return error("cleanup backlog; send the chunk again")
        if not self._make_room(keep=current):
            return error("out of descriptors; send the chunk again")
        # Everything that can take time (the account's groups can come from a
        # directory service) before the last check: after it, only the spawn.
        options = self._child_options()
        try:
            with self._table:
                if admitted is not None and admitted != self._generation:
                    # The owner changed while it waited for room: no child
                    # starts for it (between here and the child's start there
                    # is no I/O for a release to fall into but a few steps).
                    return error("the device's owner changed; start the write again at offset 0")
                # Its own copies: a release meanwhile closes only the table's.
                held = None if first or current is None or self._uploads.get(key) is not current \
                    else current.borrow()
        except OSError:
            return error("out of descriptors for the write; send the chunk again")
        # Asked last, under the reaper's lock right before the child starts:
        # whatever this chunk waited for (that lock too), an owner change
        # meanwhile starts no child. Only the fork and exec themselves follow.
        gate = None if admitted is None else (lambda: self.generation == admitted)
        try:
            return self._run_chunk(params, key, first, current, held, generation, options, gate)
        finally:
            if held is not None:
                held.close()

    def _run_chunk(self, params: dict, key, first: bool, current, held, generation: int,
                   options: dict | None = None, gate=None) -> dict:
        clean = {k: v for k, v in params.items()
                 if k not in (fileops.UPLOAD, fileops.KEEP_SOCKET, fileops.RETRY)}
        # Only a first chunk that isn't the last hands back descriptors.
        handoff = first and not params.get("final")
        ours, theirs = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM) if handoff else (None, None)
        box: list = []
        receiver = threading.Thread(target=_receive, args=(ours, box), daemon=True) if handoff else None
        if receiver is not None:
            receiver.start()
        failure = None
        result = None
        try:
            request = {**clean, fileops.KEEP_SOCKET: theirs.fileno() if theirs else None,
                       fileops.UPLOAD: held.message() if held else None}
            passed = ((theirs.fileno(),) if theirs else ()) + (held.fds() if held else ())
            result = self._file_op("write", request, pass_fds=passed, options=options, gate=gate)
        except Exception as exc:  # noqa: BLE001 - raised again below, after the cleanup
            failure = exc   # such as a timeout that stopped the child
        finally:
            if receiver is not None:
                with contextlib.suppress(OSError):
                    ours.shutdown(socket.SHUT_RDWR)
                receiver.join()
                theirs.close()
                ours.close()
        kept = box[0] if box else None
        if kept is not None and (failure is not None or not (isinstance(result, dict) and result.get("ok"))):
            # The chunk failed after the handoff (the child removed the write,
            # or was stopped before it could): make sure it is gone.
            self._discard(kept)
            kept = None
        if failure is not None:
            if held is not None and not _never_started(failure):
                self._let_go(key, current)   # stopped mid-chunk: its file can't be trusted
            raise failure
        retry = result.pop(fileops.RETRY, False) if isinstance(result, dict) else False
        payload = result.get("payload") if isinstance(result, dict) else None
        left = payload.pop(fileops.STAGING_LEFT, None) if isinstance(payload, dict) else None
        published = payload.pop(fileops.PUBLISHED, None) if isinstance(payload, dict) else None
        if published is not None and isinstance(result, dict) and result.get("ok"):
            self._retire_aliases(key, published)
        if kept is not None:
            self._discard_soon(self._install(key, kept, generation))
        elif first:
            if left is not None:
                # Written in one chunk: no descriptors to remove it with later.
                log.warning("a published write's staging directory couldn't be removed")
            if isinstance(result, dict) and result.get("ok"):
                with self._table:   # written in one chunk, over the old write
                    replaced = self._uploads.pop(key, None) if self._generation == generation else None
                if replaced is not None:
                    self._discard_soon([replaced])
                payload = result.get("payload")
                if isinstance(payload, dict) and payload.get("complete") is False:
                    # Started, but its descriptors never came back: its next
                    # chunk would find no write.
                    return error("the write could not be kept for its next chunk; start again at offset 0")
            # Refused: the write in progress, if any, goes on.
        elif held is not None and not retry and result.get("ok") and params.get("final"):
            if left is None:
                self._forget(key, current)   # published: the child removed its directory
            else:
                # Published, but its staging directory stayed (an I/O error, an
                # NFS client holding the removed file): removed later, by the
                # same retries as any other. Only if this chunk still owns the
                # write: one an owner change took is its new owner's to dispose of.
                with self._table:
                    claimed = self._uploads.get(key) is current
                    if claimed:
                        del self._uploads[key]
                if claimed:
                    if isinstance(left, dict) and left.get("file_removed"):
                        current.release_file()
                    self._keep_for_retry(current)
        elif held is not None and not retry and not result.get("ok"):
            # Failed for good. The child removes the write's directory when it
            # can say so; one that died without a word didn't, so the removal
            # goes the way of any other (retried if it fails). Refused before
            # writing (a wrong offset, bad data): it can be sent again.
            self._let_go(key, current)
        return result

    def _install(self, key, kept: _Upload, generation: int) -> list:
        """Make ``kept`` the path's write; the writes to discard. A new write
        takes over the path: the old one goes only now that this one
        succeeded (a failed one leaves it to go on). One that started before
        an owner change goes to nobody: checked and installed under one hold
        of the lock, so a release can't come in between."""
        with self._table:
            if key is None or self._generation != generation:
                return [kept]
            replaced = self._uploads.pop(key, None)
            self._uploads[key] = kept
            gone = [replaced] if replaced is not None else []
            while len(self._uploads) > _upload_cap():
                gone.append(self._uploads.popitem(last=False)[1])
            return gone

    def _make_room(self, keep) -> bool:
        """Whether the chunk may run now. Short of descriptors, the oldest
        upload (not ``keep``) is let go of, its removal in the background, and
        the chunk is refused, to be sent again: nothing here waits on a disk.
        With none to let go of, it runs."""
        self._retry_later()
        free = _free_fds()
        if free is None or free >= _CHUNK_FDS:
            return True
        wanted = -(-(_CHUNK_FDS - free) // 3)   # each holds three: enough for the chunk to run once they go
        with self._table:
            oldest = [key for key, upload in self._uploads.items() if upload is not keep][:wanted]
            gone = [self._uploads.pop(key) for key in oldest]
        if not gone:
            return True   # nothing to let go of: the chunk tries (a child that can't start keeps its write)
        self._discard_soon(gone)
        return False

    def close(self, wait: bool = True) -> None:
        """Let go of every write in progress: their descriptors are closed and
        their directories removed. Without ``wait``, when another thread is
        writing, only the descriptors are closed."""
        if not _FILE_WRITES.acquire(blocking=wait):
            with self._table:
                old, self._uploads = self._uploads, OrderedDict()
                self._generation += 1
            for upload in old.values():   # a chunk in flight has its own copies
                upload.close()
            return
        try:
            self._retry_discards(force=True)
            with self._table:
                old, self._uploads = self._uploads, OrderedDict()
            with self._discards_lock:   # those the worker hasn't taken yet
                fresh, self._fresh = self._fresh, []
            for upload in [*fresh, *old.values()]:
                self._discard(upload)
            drainer = self._drainer   # and the one it has: its removal finishes first
            if drainer is not None and drainer is not threading.current_thread():
                drainer.join(60)
        finally:
            _FILE_WRITES.release()

    def __del__(self) -> None:
        if getattr(self, "_uploads", None) or getattr(self, "_discards", None) or getattr(self, "_fresh", None):
            with contextlib.suppress(Exception):
                self.close(wait=False)
                with self._discards_lock:
                    pending, self._discards = self._discards + self._fresh, []
                    self._fresh = []
                for upload in pending:
                    upload.close()

    def _retire_aliases(self, key, published) -> None:
        """A write was published: any other write in progress whose target
        name, in the same held directory, now is that very file (another
        spelling of it on a case-insensitive volume) goes, so it can't
        publish over the newer file. Names are compared by what they are, not
        by spelling."""
        try:
            parent, made = tuple(published["parent"]), tuple(published["file"])
        except (KeyError, TypeError):
            return
        with self._table:
            others = [(k, u) for k, u in self._uploads.items() if k != key]
        for other_key, upload in others:
            try:
                held = os.fstat(upload.parent)
                if (held.st_dev, held.st_ino) != parent:
                    continue
                named = os.stat(upload.tail, dir_fd=upload.parent, follow_symlinks=False)
            except (OSError, ValueError):
                continue
            if (named.st_dev, named.st_ino) == made:
                self._let_go(other_key, upload)

    def _let_go(self, key, upload) -> None:
        """Take a write that won't go on out of the table and discard it."""
        with self._table:
            if self._uploads.get(key) is not upload:
                return
            del self._uploads[key]
        self._discard_soon([upload])

    def _forget(self, key, upload) -> None:
        """Close a write that is over, if the table still holds it."""
        with self._table:
            if self._uploads.get(key) is not upload:
                return
            del self._uploads[key]
        upload.close()

    def _discard(self, upload: _Upload) -> bool:
        """Let go of a write that won't go on, removing its directory. Never
        raises: if the child that removes it can't start (out of
        descriptors), the write is kept to try again at the next cleanup."""
        try:
            result = self._file_op("drop", {fileops.UPLOAD: upload.message()}, pass_fds=upload.fds())
        except Exception as exc:  # noqa: BLE001 - cleanup must not end the caller
            log.warning("couldn't remove an unfinished write's directory (%s); trying again later",
                        type(exc).__name__)
            self._keep_for_retry(upload)
            return False
        if not (isinstance(result, dict) and result.get("ok")):
            log.warning("couldn't remove an unfinished write's directory; trying again later")
            if isinstance(result, dict) and result.get("file_removed"):
                upload.release_file()   # only the directory is left to remove
            self._keep_for_retry(upload)
            return False
        upload.close()
        return True

    def _keep_for_retry(self, upload: _Upload) -> None:
        """Keep a write whose directory couldn't be removed, to try again."""
        with self._discards_lock:
            self._discards.append(upload)
            self._bound_removals()

    def _bound_removals(self) -> None:
        """Writes waiting for removal hold about as many descriptors as
        uploads: past that, the oldest whose removal already failed are given
        up. One not yet tried is never given up (new writes wait instead, as
        a backlog). Called holding _discards_lock."""
        while self._discards and len(self._discards) + len(self._fresh) > _upload_cap():
            self._discards.pop(0).close()
            log.warning("gave up removing an unfinished write's directory")

    def release(self) -> None:
        """Let go of every write in progress at once (an owner change): they
        leave this executor now, and their directories are removed in the
        background, so nothing waits on the disk."""
        with self._table:
            old, self._uploads = self._uploads, OrderedDict()
            self._generation += 1
        if not old and not self._discards and not self._fresh:
            return
        try:
            threading.Thread(target=self._discard_all, args=(list(old.values()),), daemon=True).start()
        except RuntimeError:   # no thread to be had: tried again later
            for upload in old.values():
                self._keep_for_retry(upload)

    def _discard_all(self, uploads: list) -> None:
        with self._discards_lock:   # any the worker couldn't be started for
            fresh = [] if self._draining else self._fresh
            if not self._draining:
                self._fresh = []
        for upload in [*fresh, *uploads]:
            self._discard(upload)
        self._retry_discards(force=True)   # an owner change retries earlier removals too

    def _discard_soon(self, uploads: list) -> None:
        """Let go of writes from the write path (a replaced or evicted one):
        queued for one background worker, which removes them until none is
        left, so a hung mount holds up neither this chunk nor any other write.
        Their descriptors count against the removals' bound; one that fails
        goes to the retries."""
        if not uploads:
            return
        with self._discards_lock:
            self._fresh.extend(uploads)
            self._bound_removals()
            start, self._draining = not self._draining, True
        if start:
            try:
                drainer = threading.Thread(target=self._drain_fresh, daemon=True)
                drainer.start()
                self._drainer = drainer
            except RuntimeError:   # no thread to be had: removed at close or an owner change
                with self._discards_lock:
                    self._draining = False

    def _drain_fresh(self) -> None:
        while True:
            with self._discards_lock:
                if not self._fresh:
                    self._draining = False
                    return
                upload = self._fresh.pop(0)
            self._discard(upload)   # a failure goes to the retries

    def _retry_discards(self, force: bool = False) -> None:
        """Try again to remove the directories of writes let go of earlier:
        at close and owner change (``force``), otherwise at most once a
        minute."""
        if not self._discards or not self._retrying.acquire(blocking=force):
            return
        try:
            if not force and time.monotonic() - self._retried < _RETRY_S:
                return
            self._retried = time.monotonic()
            with self._discards_lock:
                pending, self._discards = self._discards, []
            for upload in pending:
                self._discard(upload)
        finally:
            self._retrying.release()

    def _retry_later(self) -> None:
        """Retry earlier removals off the write path (a hung one can take the
        whole timeout), at most once a minute."""
        if self._discards and time.monotonic() - self._retried >= _RETRY_S:
            threading.Thread(target=self._retry_discards, daemon=True).start()

    def _file_op(self, op: str, params: dict, pass_fds: tuple = (), options: dict | None = None,
                 gate=None) -> dict:
        request = json.dumps({**params, "op": op})
        options = options if options is not None else self._child_options()
        # The child runs in isolated mode (-I): the account's own Python
        # startup files (user site-packages, a .pth file there) and PYTHON*
        # variables don't run in it, so nothing the account wrote decides
        # what the child does. It imports musegadget.fileops from the
        # package this process is running, wherever that is (an installed
        # package, a checkout, an embedded port).
        package_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        launch = ("import sys; sys.path.insert(0, %r); "
                  "from musegadget.fileops import main; sys.exit(main())" % package_root)
        proc = reaper.run(
            [sys.executable, "-I", "-c", launch], input=request.encode(),
            capture_output=True, timeout=60, cwd="/", pass_fds=pass_fds, gate=gate, **options,
        )
        try:
            result = json.loads(proc.stdout)
        except json.JSONDecodeError:
            return error(proc.stderr.decode(errors="replace")[-2000:] or "file operation failed")
        if isinstance(result, dict) and result.pop(fileops.PROBES_LEFT, None):
            log.warning("a file the write made to learn its group couldn't be removed")
        return result


def _read_available(pipe, deadline: float) -> tuple[bytes, bool]:
    # Stop at the deadline too: a writer that outpaces the reads would
    # otherwise keep this loop from ever seeing an empty pipe.
    chunks = bytearray()
    while time.monotonic() < deadline:
        try:
            chunk = pipe.read(65536)
        except BlockingIOError:
            return bytes(chunks), True
        if chunk is None:
            return bytes(chunks), True
        if chunk == b"":
            return bytes(chunks), False
        chunks.extend(chunk[:max(0, MAX_OUTPUT_BYTES + 1 - len(chunks))])
    return bytes(chunks), True


def _wait_for_shell(proc, timeout_s: float, stdin: bytes | None = None) -> tuple[bool, bytes, bytes]:
    # Wait until the shell exits. Read only bytes already queued so a grandchild
    # that inherited the pipes cannot hold this open until EOF.
    streams: dict = {}
    for pipe in (proc.stdout, proc.stderr):
        if pipe is None:
            continue
        os.set_blocking(pipe.fileno(), False)
        streams[pipe] = bytearray()
    watching = list(streams)
    pending = memoryview(stdin or b"")
    writer = proc.stdin if proc.stdin is not None and pending else None
    if writer is not None:
        os.set_blocking(writer.fileno(), False)
    elif proc.stdin is not None:
        proc.stdin.close()
    deadline = time.monotonic() + timeout_s
    while proc.poll() is None:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return True, _joined(streams, proc.stdout), _joined(streams, proc.stderr)
        if not watching and writer is None:
            time.sleep(min(remaining, 0.05))
            continue
        ready, writable, _ = select.select(
            watching, [writer] if writer is not None else [], [], min(remaining, 0.05))
        if writable:
            try:
                sent = os.write(writer.fileno(), pending[:4096])
                pending = pending[sent:]
            except BlockingIOError:
                pass
            except BrokenPipeError:
                pending = pending[len(pending):]
            if not pending:
                writer.close()
                writer = None
        for pipe in ready:
            data, still_open = _read_available(
                pipe, min(deadline, time.monotonic() + READ_SLICE_S))
            if data:
                _keep_output(streams[pipe], data)
            if not still_open:
                watching.remove(pipe)
    drain_deadline = time.monotonic() + DRAIN_S
    for pipe in streams:
        if pipe.closed:
            continue
        data, _ = _read_available(pipe, drain_deadline)
        if data:
            _keep_output(streams[pipe], data)
    return False, _joined(streams, proc.stdout), _joined(streams, proc.stderr)


def _joined(streams: dict, pipe) -> bytes:
    return bytes(streams.get(pipe, b""))


def _keep_output(buffer: bytearray, data: bytes) -> None:
    # One extra byte lets _clip report truncation without retaining unbounded output.
    buffer.extend(data[:max(0, MAX_OUTPUT_BYTES + 1 - len(buffer))])


def _kill_group(proc) -> None:
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass


def _clip(data: bytes) -> tuple[str, bool]:
    cut = len(data) > MAX_OUTPUT_BYTES
    text = data[:MAX_OUTPUT_BYTES].decode("utf-8", errors="replace")
    # The budget is for the message, where json.dumps writes every non-ASCII
    # character as a 6- or 12-byte escape and each undecodable byte became
    # U+FFFD, so binary or non-Latin output can grow sixfold.
    while len(json.dumps(text)) - 2 > MAX_OUTPUT_BYTES:
        text = text[: len(text) * 3 // 4]
        cut = True
    return text, cut


def device_health() -> dict:
    health: dict = {"version": __version__, "hostname": socket.gethostname()}
    try:
        health["uptime_s"] = int(float(open("/proc/uptime").read().split()[0]))
    except OSError:
        pass
    try:
        health["load"] = [round(x, 2) for x in os.getloadavg()]
    except OSError:
        pass
    try:
        meminfo = dict(line.split(":", 1) for line in open("/proc/meminfo"))
        health["memory_mb"] = {
            "total": int(meminfo["MemTotal"].split()[0]) // 1024,
            "available": int(meminfo["MemAvailable"].split()[0]) // 1024,
        }
    except (OSError, KeyError, ValueError):
        pass
    disk = shutil.disk_usage("/")
    health["disk_gb"] = {"total": round(disk.total / 1e9, 1), "free": round(disk.free / 1e9, 1)}
    try:
        health["temperature_c"] = int(open("/sys/class/thermal/thermal_zone0/temp").read()) / 1000
    except (OSError, ValueError):
        pass
    try:
        health["model"] = open("/proc/device-tree/model").read().strip("\x00\n")
    except OSError:
        pass
    return health
