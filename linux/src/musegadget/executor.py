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

import contextvars
import json
import logging
import os
import pwd
import queue
import select
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
from dataclasses import dataclass
from typing import Iterable

from musegadget import __version__, device_guide, fileops, reaper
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
# One write chunk at a time: two at once could append to a file the other has
# just hashed or published.
_FILE_WRITES = threading.Lock()
# The executor's generation when the running command's session began, set by
# the session's callback (Service): whatever the command waits for after that,
# a write it carries touches nothing of a later owner's. None outside one.
ADMITTED = contextvars.ContextVar("musegadget_admitted_generation", default=None)
# Writes in progress kept at once (a record each, nothing held open); past
# that the oldest is let go of.
_MAX_UPLOADS = 64
_CLOSE_S = 60.0   # close() waits this long at most for the files to go
_NO_REPLY = "_no_reply"   # in file_op's result: the child said nothing (it died, or was killed)
_DEFINITE, _POSSIBLE, _NONE = "published", "possibly published", "not published"   # what a chunk published
_WRITE_WAIT_S = 5.0   # a chunk waits this long at most for the write before it, then is refused to be sent again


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
        # Writes in progress, by path: which file each is (fileops.UPLOAD),
        # nothing held open. Guarded against release() from other threads.
        self._uploads: dict = {}
        self._table = threading.Lock()
        self._generation = 0   # one more at each release (an owner change)
        # Writes let go of, whose files one background worker removes.
        self._drops: queue.Queue = queue.Queue()
        self._dropper: threading.Thread | None = None
        # The service's check, asked right before a write's child starts, that
        # the write's owner is still the device's (Service sets it).
        self.owner_check = None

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
        """One more at each owner change (release)."""
        with self._table:
            return self._generation

    def run(self, command: str, params: dict, timeout_ms: int | None = None, *,
            generation: int | None = None) -> dict:
        """Run one command; ``generation`` is the executor's when the command
        was admitted (by default ADMITTED, set for each session's commands)."""
        if generation is None:
            generation = ADMITTED.get()
        if generation is None:   # a direct call: admitted now, so a close meanwhile still stops it
            generation = self.generation
        try:
            if command == "system.run":
                return self.system_run(params, timeout_ms)
            if command == "file.read":
                result = self.file_op("read", params)
                if isinstance(result, dict):
                    result.pop(_NO_REPLY, None)   # the child's bookkeeping, not Muse's
                return result
            if command == "file.write":
                # Bounded, so writes queued behind one that hangs give their
                # command slots back instead of holding every one.
                if not _FILE_WRITES.acquire(timeout=_WRITE_WAIT_S):
                    return error("another write is in progress; send the chunk again")
                try:
                    return self._write_chunk(params, generation)
                finally:
                    _FILE_WRITES.release()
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

    def file_op(self, op: str, params: dict, options: dict | None = None, gate=None,
                timeout: float = 60) -> dict:
        request = json.dumps({**params, "op": op})
        options = options if options is not None else self._child_options()
        # The child runs isolated (-I) and without site (-S): no PYTHON*
        # variables, no user site-packages, and no site-packages at all (the
        # installed venv sees the system's), so no .pth or sitecustomize
        # anyone wrote decides what the child does. Only the package root is
        # added to its path: it imports musegadget.fileops (standard library
        # only) from the package this process is running, wherever that is
        # (an installed package, a checkout, an embedded port).
        package_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        launch = ("import sys; sys.path.insert(0, %r); "
                  "from musegadget.fileops import main; sys.exit(main())" % package_root)
        proc = reaper.run(
            [sys.executable, "-I", "-S", "-c", launch], input=request.encode(),
            capture_output=True, timeout=timeout, cwd="/", gate=gate, **options,
        )
        try:
            return json.loads(proc.stdout)
        except json.JSONDecodeError:
            return {**error(proc.stderr.decode(errors="replace")[-2000:] or "file operation failed"), _NO_REPLY: True}

    # -- Writes in progress ---------------------------------------------------

    def _write_chunk(self, params: dict, admitted: int | None) -> dict:
        key = _upload_key(params.get("path"))
        # Muse's own record, name or candidates never stand in for the service's.
        request = {k: v for k, v in params.items() if k not in (fileops.UPLOAD, fileops.NAME, fileops.VARIANTS)}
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
        if not first:
            if current is None:
                return error(fileops.NO_WRITE)
            request[fileops.UPLOAD] = current
        else:
            if self._drops.qsize() >= _MAX_UPLOADS:
                self._start_dropper()   # one that couldn't start before
                if self._drops.qsize() >= _MAX_UPLOADS:   # removals stalled (a hung mount): no more files for now
                    return error("cleanup backlog; send the chunk again")
            # Its name is chosen here, so a first chunk that fails unseen can still be removed.
            request[fileops.NAME] = fileops.new_name()
        final = bool(params.get("final"))
        if first or final:
            # The other writes in progress: the child says which of them the
            # filesystem takes for this one (by identity, in its directory).
            with self._table:
                variants = [[u.get("parent"), os.path.basename(u["path"])] for k, u in self._uploads.items()
                            if k != key]
            if variants:
                request[fileops.VARIANTS] = variants
        # Everything that can take time (the account's groups can come from a
        # directory service) before the last check, which the reaper asks
        # right before the child starts: an owner change meanwhile starts none.
        options = self._child_options()
        # The owner check reads the state directory: here, after every wait
        # but the spawn's own, never under the process-wide spawn lock, where
        # a stalled mount would hold up every child. The gate under it checks
        # only the generation the check bumps when the owner is gone.
        check = self.owner_check
        if admitted is not None and check is not None and not check(admitted):
            return error("the device's owner couldn't be confirmed; send the chunk again")
        gate = None if admitted is None else (lambda: self.generation == admitted)
        unknown = {"dir": "", "name": request.get(fileops.NAME), "file": None, "path": params.get("path")}
        try:
            result = self.file_op("write", request, options, gate)
        except Exception as exc:
            # Unless its child never started (couldn't be made, or its gate refused):
            if not isinstance(exc, (reaper.SpawnRefused, reaper.SpawnFailed)):   # stopped unheard
                if first:
                    self._drop_later([unknown])   # before saying which file it made
                else:
                    self._let_go(key, current)    # mid-chunk: its file can't be trusted
                if final:
                    self._settle(_POSSIBLE, key, generation, params["path"], None if first else current, [])
            raise
        if not isinstance(result, dict):
            return error("file operation failed")
        no_reply = result.pop(_NO_REPLY, False)
        retry = result.pop(fileops.RETRY, False)
        payload = result.get("payload")
        record = payload.pop(fileops.UPLOAD, None) if isinstance(payload, dict) else result.pop(fileops.UPLOAD, None)
        payload = payload if isinstance(payload, dict) else {}
        left = payload.pop(fileops.LEFT, False) or result.pop(fileops.LEFT, False)   # published; its own name stays
        aliases = payload.pop(fileops.ALIASES, None) or result.pop(fileops.ALIASES, None) or []
        # The one decision on what the chunk published, which retirement follows.
        if result.get("ok") and payload.get("complete"):
            outcome = _DEFINITE
        elif result.pop(fileops.MAYBE, False) or (final and no_reply):
            outcome = _POSSIBLE
        else:
            outcome = _NONE
        if first and no_reply:
            self._drop_later([unknown])   # it died before cleaning up after itself; a refusal cleaned up
        if first and left and record is not None and outcome is _NONE and not result.get("ok"):
            self._drop_later([{**record, "path": params["path"]}])   # a refusal that couldn't remove its file
        if first and (result.get("ok") or outcome is not _NONE) and record is not None:
            gone = []
            with self._table:
                if self._generation == generation:
                    replaced = self._uploads.pop(key, None)   # a new write takes over the path
                    if replaced is not None:
                        gone.append(replaced)
                    if payload.get("complete") is False:   # written in one chunk: nothing to keep
                        self._uploads[key] = {**record, "path": params["path"]}
                elif payload.get("complete") is False:
                    gone.append({**record, "path": params["path"]})   # started before an owner change: nobody's
            if left:
                gone.append({**record, "path": params["path"]})
            self._drop_later(gone)
            # ... and under any spelling of the same name in the same directory
            # (a symlinked parent), or one the filesystem takes for it.
            self._settle(outcome if outcome is not _NONE else _DEFINITE, key, generation, params["path"],
                         record, aliases, keep=key if payload.get("complete") is False else None)
            with self._table:
                over = [self._uploads.pop(next(iter(self._uploads)))
                        for _ in range(max(0, len(self._uploads) - _MAX_UPLOADS))]
            self._drop_later(over)
        elif first and outcome is _POSSIBLE:   # unheard, its file unknown
            self._settle(_POSSIBLE, key, generation, params["path"], None, [])
        elif not first and not retry and (final or not result.get("ok")):
            # Published, or over: the child removed its file, or, if it died
            # without a word, the removal makes sure. Refused before writing
            # (a wrong offset, bad data): it can be sent again.
            self._let_go(key, current, drop=left or not result.get("ok"))
            if outcome is not _NONE:
                self._settle(outcome, key, generation, params["path"], current, aliases)
        return result

    def _settle(self, outcome, key, generation: int, path: str, record: dict | None, aliases: list,
                keep=None) -> None:
        """Retire the writes a publication supersedes: definitely published,
        those of the same name in the same directory (by the child's identity
        of it) and those the child found the filesystem takes for it;
        possibly published, not knowing what the filesystem took it for, the
        same path's and those of the same name in any case, in the same
        directory (through the same spelling of it when even that is
        unknown). ``keep``: the key of the write that is still going on."""
        name = os.path.basename(path)
        parent = record.get("parent") if record is not None else None
        with self._table:
            if self._generation != generation:
                return
            if outcome is _DEFINITE:
                names = {name, *aliases}
                keys = [k for k, u in self._uploads.items()
                        if u.get("parent") == parent and os.path.basename(u["path"]) in names]
            else:
                keys = [k for k, u in self._uploads.items()
                        if k == key or (fileops.caseless(os.path.basename(u["path"])) == fileops.caseless(name)
                                        and (u.get("parent") == parent if record is not None
                                             else os.path.dirname(_upload_key(u["path"]))
                                             == os.path.dirname(_upload_key(path))))]
            # Removed through this path's directory when it is theirs (as the child found it).
            gone = [{**self._uploads.pop(k), **({"path": path} if record is not None else {})}
                    for k in keys if k != keep]
        self._drop_later(gone)

    def _let_go(self, key, upload: dict, drop: bool = True) -> None:
        with self._table:
            if self._uploads.get(key) is not upload:
                return
            del self._uploads[key]
        if drop:
            self._drop_later([upload])

    def release(self, only: int | None = None) -> None:
        """Let go of every write in progress at once (an owner change): they
        leave this executor now, and their files are removed in the
        background, so nothing waits on the disk. With ``only``, only while
        the generation still is that one: a late check doesn't undo a newer
        owner's writes."""
        with self._table:
            if only is not None and self._generation != only:
                return
            old, self._uploads = self._uploads, {}
            self._generation += 1
        self._drop_later(list(old.values()))

    def close(self, wait: bool = True) -> None:
        """Let go of every write in progress and remove their files; with
        ``wait``, until they are removed (_CLOSE_S at most)."""
        if not wait:
            self.release()
            return
        deadline = time.monotonic() + _CLOSE_S
        self.release()   # first: a chunk in flight can no longer start its child
        # Then it finishes, so whatever it leaves is let go of too, before the
        # removals are waited for.
        if _FILE_WRITES.acquire(timeout=_CLOSE_S):
            _FILE_WRITES.release()
        self._start_dropper()   # one that couldn't start before
        with self._drops.all_tasks_done:
            self._drops.all_tasks_done.wait_for(lambda: not self._drops.unfinished_tasks,
                                                timeout=max(0.0, deadline - time.monotonic()))

    def _drop_later(self, uploads: list) -> None:
        """Queue writes let go of for the worker, which removes their files off
        the write path; started if none is running."""
        for upload in uploads:
            self._drops.put(upload)
        if uploads:
            self._start_dropper()

    def _start_dropper(self) -> None:
        if self._drops.empty():
            return
        with self._table:
            if self._dropper is not None:
                return
            try:
                self._dropper = threading.Thread(target=self._drain, daemon=True)
                self._dropper.start()
            except RuntimeError:   # no thread to be had: the next one, or close, removes them
                self._dropper = None

    def _drain(self) -> None:
        while True:
            try:
                upload = self._drops.get(timeout=1)
            except queue.Empty:
                with self._table:   # a write queued after this check starts another worker
                    if self._drops.empty():
                        self._dropper = None
                        return
                continue
            try:
                self._drop(upload)
            finally:
                self._drops.task_done()

    def _drop(self, upload: dict) -> None:
        try:
            result = self.file_op("drop", {"path": upload["path"], fileops.UPLOAD: upload})
        except Exception as exc:  # noqa: BLE001 - cleanup must not end the worker
            log.warning("couldn't remove an unfinished write (%s)", type(exc).__name__)
            return
        if not (isinstance(result, dict) and result.get("ok")):
            log.warning("couldn't remove an unfinished write")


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
