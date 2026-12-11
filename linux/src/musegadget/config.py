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

"""Persistent device state: identity and pairing credentials."""

from __future__ import annotations

import contextlib
import fcntl
import hashlib
import json
import os
import re
import shutil
from pathlib import Path

STATE_DIR_ENV = "MUSEGADGET_STATE_DIR"
SOCKET_ENV = "MUSEGADGET_SOCKET"
DEFAULT_SOCKET = Path("/run/musegadget/musegadget.sock")
DEFAULT_STATE_DIR = Path("/var/lib/musegadget")
IDENTITY_FILE = "identity.json"
PAIRING_FILE = "pairing.json"
# A hash of a pairing the Muse removed or revoked whose cleanup hasn't gone
# through yet: never connected with again, across restarts. Goes with the owner.
REJECTED_FILE = "rejected.json"
SDK_TOKEN_ENV = "MUSEGADGET_SDK_TOKEN"
SDK_TOKEN_FILE = "sdk_token"
ERROR_REPORT_FILE = "error_report.json"
OWNER_LOCK_FILE = ".owner.lock"
# Written when this package makes the state directory: unpairing sweeps only a directory that's the default one or
# carries it, never one MUSEGADGET_STATE_DIR points at that holds other things.
OWNED_MARK_FILE = ".musegadget-state"
# What unpairing keeps in the state directory: the device's identity, its maker's SDK token, the run record
# error_report.py keeps while the service runs, the lock that orders pairing and unpairing (owner_lock()), and the
# command guard example's ledger where its earlier versions kept it (an upgraded device keeps its chain). Everything
# else there is the owner's and goes (forget_owner()), so a file added later goes too.
KEEP_FILES = (IDENTITY_FILE, SDK_TOKEN_FILE, ERROR_REPORT_FILE, OWNER_LOCK_FILE, OWNED_MARK_FILE, "guard-ledger.jsonl")
# "1": pairing and the saved pairing take any server host (server_hosts.py).
# Off by default; turn it on only for development.
CUSTOM_SERVER_HOSTS_ENV = "MUSEGADGET_CUSTOM_SERVER_HOSTS"
COMMANDS_DIR_ENV = "MUSEGADGET_COMMANDS_DIR"
DEFAULT_COMMANDS_DIR = Path("/etc/musegadget/commands.d")
# mgst_ plus 43 canonical base64url characters, as issued by gadgets.muse.ai.
_SDK_TOKEN = re.compile(r"mgst_[A-Za-z0-9_-]{42}[AEIMQUYcgkosw048]")
# A node id as a pairing stores it (identity.py).
NODE_ID_RE = re.compile(r"[a-z]+-[0-9a-f]{6}")
NO_NODE_ID = "Saved pairing has no node id (it was made by an earlier version)."


def custom_server_hosts() -> bool:
    """Whether any server host is accepted (CUSTOM_SERVER_HOSTS_ENV), for development."""
    return os.environ.get(CUSTOM_SERVER_HOSTS_ENV) == "1"


def state_dir() -> Path:
    return Path(os.environ.get(STATE_DIR_ENV) or DEFAULT_STATE_DIR)


def socket_path() -> Path:
    """Local socket where programs on this device hand messages to the service."""
    return Path(os.environ.get(SOCKET_ENV) or DEFAULT_SOCKET)


def commands_dir() -> Path:
    """Where the device's owner adds commands (see ``musegadget.commands``)."""
    return Path(os.environ.get(COMMANDS_DIR_ENV) or DEFAULT_COMMANDS_DIR)


def sdk_token(directory: Path | None = None) -> str | None:
    """The SDK token from $MUSEGADGET_SDK_TOKEN or the state dir, if any.

    Raises ValueError for a token that gadgets.muse.ai could not have issued.
    """
    token = os.environ.get(SDK_TOKEN_ENV)
    if not token:
        try:
            token = ((directory or state_dir()) / SDK_TOKEN_FILE).read_text(encoding="utf-8")
        except OSError:
            return None
    token = token.strip()
    if not token:
        return None
    if not _SDK_TOKEN.fullmatch(token):
        raise ValueError("the SDK token is not valid; copy it again from gadgets.muse.ai")
    return token


def sdk_token_hint(token: str | None) -> str:
    """The part of an SDK token gadgets.muse.ai shows, or "none" without a token.
    Kept in the root-only pairing file to tell which token pairing used; never
    printed or logged (sdk_token_fingerprint is what output shows)."""
    return token[:12] if token else "none"


def sdk_token_fingerprint(token: str | None) -> str:
    """What output may show of an SDK token: "none", or its length and a SHA-256
    prefix ("48 chars, sha256 1a2b3c4d"), never any of its characters (as the
    ESP32 firmware logs it)."""
    if not token:
        return "none"
    return f"{len(token)} chars, sha256 {hashlib.sha256(token.encode()).hexdigest()[:8]}"


def load_json(name: str, directory: Path | None = None) -> dict | None:
    path = (directory or state_dir()) / name
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except PermissionError:
        # Not the same as a missing file: identity.load_or_create() would
        # otherwise mint a new identity over one it merely can't read.
        raise
    except (OSError, ValueError):  # ValueError covers bad JSON and bad UTF-8
        return None
    return data if isinstance(data, dict) else None


def pairing_problem(saved: object) -> str | None:
    """Describe an invalid saved pairing without including credential values."""
    if not isinstance(saved, dict) or not all(
        isinstance(saved.get(key), str) and saved[key].strip()
        for key in ("access_token", "refresh_token")
    ):
        return "Saved pairing lacks device tokens."
    # Older records omit the timestamp and are refreshed on first use.
    stamp = saved.get("access_token_saved_at", 0)
    if type(stamp) not in (int, float) or not 0 <= stamp < float("inf"):
        return "Saved pairing has an invalid token timestamp."
    # The id its tokens were issued for, stored with them since pairings
    # stored it (identity.py). One made before has tokens for another id.
    node_id = saved.get("node_id")
    if not isinstance(node_id, str) or not NODE_ID_RE.fullmatch(node_id):
        return NO_NODE_ID
    return None


def save_json(name: str, data: dict, directory: Path | None = None) -> None:
    """Atomically write ``data``, readable only by the owner.

    A crash leaves either the old file or the new one, never a partial file.
    """
    directory = directory or state_dir()
    _make_dir(directory)
    path = directory / name
    tmp = path.with_suffix(path.suffix + ".tmp")
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        json.dump(data, f, indent=2)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def _make_dir(directory: Path) -> None:
    """The state directory, made (and marked as this package's) if it isn't there yet."""
    if directory.is_dir():
        return
    directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    (directory / OWNED_MARK_FILE).touch(mode=0o600)


def _owned(directory: Path) -> bool:
    """Whether unpairing may sweep the directory: the default one (by identity, through any path to it), or
    one this package made. OSError when that can't be told."""
    try:
        here = os.stat(directory)
    except FileNotFoundError:   # not made yet: the default by name; any other isn't the package's yet
        return Path(directory) == DEFAULT_STATE_DIR
    try:
        default = os.stat(DEFAULT_STATE_DIR)
    except FileNotFoundError:
        default = None
    if default is not None and (here.st_dev, here.st_ino) == (default.st_dev, default.st_ino):
        return True
    try:   # any error but "not there" is raised: whether it is can't be told
        os.stat(directory / OWNED_MARK_FILE)
    except (FileNotFoundError, NotADirectoryError):
        return False
    return True


@contextlib.contextmanager
def owner_lock(directory: Path | None = None, blocking: bool = True, shared: bool = False):
    """Held while a pairing is saved or its owner forgotten, by every process: one never runs inside the other.
    Without ``blocking``, a lock held elsewhere raises BlockingIOError. ``shared`` is a reader's: the existing
    lock file, opened read-only (a read-only state directory allows it), locked against those changes only;
    with no lock file, nothing has changed the pairing under one, and nothing is locked."""
    directory = directory or state_dir()
    if shared:
        try:
            fd = os.open(directory / OWNER_LOCK_FILE, os.O_RDONLY)
        except FileNotFoundError:
            yield
            return
        mode = fcntl.LOCK_SH
    else:
        _make_dir(directory)
        fd = os.open(directory / OWNER_LOCK_FILE, os.O_RDWR | os.O_CREAT, 0o600)
        mode = fcntl.LOCK_EX
    try:
        fcntl.flock(fd, mode if blocking else mode | fcntl.LOCK_NB)
        yield
    finally:
        os.close(fd)   # and with it the lock


def forget_owner(directory: Path | None = None, *, pairing: dict | None = None, blocking: bool = True) -> bool:
    """Unpair: remove everything in the state directory but KEEP_FILES, the pairing and whatever else the owner left.

    `pairing`: only the owner of that one; paired again meanwhile, the new owner's state stays (False). The pairing
    goes last: cut short, the device is still paired, so the next unpair (the user's, or the Muse's when the device
    connects) finishes it. A directory this package didn't make (a MUSEGADGET_STATE_DIR pointed at another) gives up
    only the pairing. Without ``blocking``, a lock held elsewhere raises BlockingIOError."""
    directory = directory or state_dir()
    if not directory.is_dir():
        return True
    with owner_lock(directory, blocking=blocking):
        return _forget_locked(directory, pairing)


def reject(pairing: dict, directory: Path | None = None, *, blocking: bool = True) -> bool | None:
    """A pairing the Muse removed or revoked, in one owner transaction: if it is still the one saved, marked
    (mark_rejected()), so it is never used again across restarts, then its owner forgotten as forget_owner()
    does; the mark goes last, with the rest. True if none is saved (nothing of it left: a removal heard twice);
    False, touching nothing, if another pairing is saved now; None, touching nothing, if the saved one can't be
    read (still to do). A mark that can't be written (no
    room for it) still lets the removal, which needs none, go on. Without ``blocking``, an owner lock held
    elsewhere raises BlockingIOError."""
    directory = directory or state_dir()
    try:
        os.stat(directory)
    except FileNotFoundError:   # no state directory: nothing left of it
        return True
    except OSError:   # can't be told: still to do
        return None
    with owner_lock(directory, blocking=blocking):
        try:
            current = load_json(PAIRING_FILE, directory)
        except OSError:
            return None
        if current is None:   # gone, or there but not read
            try:
                os.stat(directory / PAIRING_FILE)
            except FileNotFoundError:   # gone already: done, not "paired again"
                return True
            except OSError:
                pass
            return None
        if current != pairing:
            return False
        with contextlib.suppress(OSError):
            mark_rejected(pairing, directory)
        return _forget_locked(directory, None)


def _forget_locked(directory: Path, pairing: dict | None) -> bool:
    if pairing is not None and load_json(PAIRING_FILE, directory) != pairing:
        return False
    if _owned(directory):
        _forget_owner_locked(directory)
    else:
        delete_json(PAIRING_FILE, directory)
        _sync_dir(directory)
    return True


class PairedMeanwhile(Exception):
    """save_pairing(replacing=...): the saved pairing isn't the one setup opened over any more."""


ANY = object()   # save_pairing(replacing=ANY): whatever is saved now (a forced pairing)


def save_pairing(record: dict, directory: Path | None = None, *, replacing: object = ANY) -> None:
    """A new pairing, first or forced over another: it starts from the device's files alone (KEEP_FILES), as an
    unpair leaves them, so nothing an earlier owner or a hand-set gadget left reaches the new owner. A removed
    pairing's mark stays: it names only that pairing, and goes with the next owner sweep. One that can't be read
    names no pairing and would keep the new one from being used: it goes. With ``replacing``, not over another
    record than that one (none there, or content that isn't one, is fine): PairedMeanwhile, with nothing
    changed, as when the saved pairing can't be read."""
    directory = directory or state_dir()
    with owner_lock(directory):
        owned = _owned(directory)   # these, once, before anything is written
        if replacing is not ANY:
            current = _saved_record(directory)
            if current is not None and current != replacing:
                raise PairedMeanwhile()
        unclear = _unclear_mark(directory) if owned else None
        if owned:
            _forget_owner_locked(directory, keep_pairing=True)   # replaced in one step below, never lost first
        save_json(PAIRING_FILE, record, directory)
        if unclear is not None:
            _drop_mark(directory, unclear)


def _saved_record(directory: Path) -> dict | None:
    """The saved pairing record, or None if none is there (absent, or content that isn't one); one that can't
    be read raises PairedMeanwhile: what is there can't be told, so nothing is replaced."""
    try:
        record = json.loads((directory / PAIRING_FILE).read_bytes().decode("utf-8"))
    except FileNotFoundError:
        return None
    except OSError:
        raise PairedMeanwhile() from None
    except ValueError:
        return None
    return record if isinstance(record, dict) else None


def _unclear_mark(directory: Path) -> os.stat_result | None:
    """The removal mark, if one is there that can't be read (it would keep a new pairing from being used); a
    failed look raises."""
    try:
        read = os.stat(directory / REJECTED_FILE)
    except FileNotFoundError:
        return None
    return read if _mark(directory) is None else None


def _drop_mark(directory: Path, read: os.stat_result) -> None:
    """That mark goes, if it is still the one read; or this raises."""
    path = directory / REJECTED_FILE
    try:
        now = os.stat(path)
        if (now.st_dev, now.st_ino) == (read.st_dev, read.st_ino):
            path.unlink()
    except FileNotFoundError:
        pass


def _forget_owner_locked(directory: Path, keep_pairing: bool = False) -> None:
    try:   # the pairing next to last, and a removed pairing's mark last, once the pairing is gone
        entries = sorted(directory.iterdir(), key=lambda p: (p.name == REJECTED_FILE, p.name == PAIRING_FILE))
    except FileNotFoundError:
        return
    for path in entries:
        if path.name in KEEP_FILES or (keep_pairing and path.name in (PAIRING_FILE, REJECTED_FILE)):
            continue
        if path.is_dir() and not path.is_symlink():
            shutil.rmtree(path)
        else:
            try:
                path.unlink()
            except FileNotFoundError:
                pass
        if path.name == PAIRING_FILE:   # its removal lasts through a power loss, before any mark goes
            _sync_dir(directory)


GONE, VALID, INVALID, UNCLEAR, REJECTED = "gone", "valid", "invalid", "unclear", "rejected"


def pairing_fingerprint(pairing: dict) -> str:
    """A pairing's hash: what a removed pairing's mark holds, never its tokens."""
    return hashlib.sha256(json.dumps(pairing, sort_keys=True).encode()).hexdigest()


def pairing_state(directory: Path | None = None) -> tuple[str, dict | None]:
    """The saved pairing as every reader takes it: (VALID, the pairing); (GONE, None) when it is confirmed
    absent; (REJECTED, the record) when the Muse removed or revoked it and its cleanup hasn't gone through
    (its mark matches); (INVALID, the record) for one the service doesn't use (pairing_problem()), or (INVALID,
    None) for content that was read but isn't a JSON object (empty, partial); (UNCLEAR, the record or None)
    when it can't be told: a failed read, a mark that can't be read.
    Only REJECTED is reason to remove anything. The mark is read first: cleanup removes the pairing before
    it, so a matching mark is never missed."""
    directory = directory or state_dir()
    mark = _mark(directory)
    try:
        pairing = load_json(PAIRING_FILE, directory)
    except OSError:
        return UNCLEAR, None
    if pairing is None:   # gone, unreadable, or not a record: told apart by reading it as it is
        try:
            raw = (directory / PAIRING_FILE).read_bytes()
        except FileNotFoundError:
            return GONE, None
        except OSError:
            return UNCLEAR, None
        try:
            record = json.loads(raw.decode("utf-8"))   # as load_json reads it
        except ValueError:   # empty, partial, not UTF-8
            return INVALID, None
        # A record after all: the first read failed, so what it holds can't be told.
        return (UNCLEAR if isinstance(record, dict) else INVALID), None
    if mark is None:
        return UNCLEAR, pairing
    if mark == pairing_fingerprint(pairing):
        return REJECTED, pairing
    return (VALID if pairing_problem(pairing) is None else INVALID), pairing


def _mark(directory: Path) -> str | bool | None:
    """The removal mark's digest; False without one (or outside a state directory of the package's); None
    when it can't be read."""
    try:
        if not _owned(directory):   # the mark is kept only where this package keeps its state
            return False
        mark = json.loads((directory / REJECTED_FILE).read_text(encoding="utf-8"))
    except FileNotFoundError:
        return False
    except (OSError, ValueError):   # unreadable, not UTF-8, not JSON
        return None
    digest = mark.get("pairing") if isinstance(mark, dict) else None
    return digest if isinstance(digest, str) and re.fullmatch(r"[0-9a-f]{64}", digest) else None


def mark_rejected(pairing: dict, directory: Path | None = None) -> bool:
    """Mark a pairing the Muse removed or revoked, so it is never used again across restarts while its cleanup
    hasn't gone through. Only in a state directory this package owns (it never writes a file it didn't make
    elsewhere): False there."""
    directory = directory or state_dir()
    if not _owned(directory):
        return False
    save_json(REJECTED_FILE, {"pairing": pairing_fingerprint(pairing)}, directory)
    _sync_dir(directory)   # the mark is there for good before any of the owner's state goes
    return True


def _sync_dir(directory: Path) -> None:
    """Make a rename or removal in ``directory`` last through a power loss, where the file system lets a
    directory be synced (best-effort)."""
    try:
        fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
    except OSError:
        return
    try:
        os.fsync(fd)
    except OSError:
        pass
    finally:
        os.close(fd)


def delete_json(name: str, directory: Path | None = None) -> None:
    try:
        ((directory or state_dir()) / name).unlink()
    except FileNotFoundError:
        pass
