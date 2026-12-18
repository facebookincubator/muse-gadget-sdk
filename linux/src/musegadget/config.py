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
import errno
import fcntl
import hashlib
import json
import os
import re
import secrets
import shutil
import time
from pathlib import Path

STATE_DIR_ENV = "MUSEGADGET_STATE_DIR"
SOCKET_ENV = "MUSEGADGET_SOCKET"
DEFAULT_SOCKET = Path("/run/musegadget/musegadget.sock")
DEFAULT_STATE_DIR = Path("/var/lib/musegadget")
IDENTITY_FILE = "identity.json"
PAIRING_FILE = "pairing.json"
SDK_TOKEN_ENV = "MUSEGADGET_SDK_TOKEN"
SDK_TOKEN_FILE = "sdk_token"
ERROR_REPORT_FILE = "error_report.json"
OWNER_LOCK_FILE = ".owner.lock"
# Written when this package makes the state directory: unpairing sweeps only a directory that's the default one or
# carries it, never one MUSEGADGET_STATE_DIR points at that holds other things.
OWNED_MARK_FILE = ".musegadget-state"
# What unpairing keeps in the state directory: the device's identity, its maker's SDK token, the file of the run
# record error_report.py keeps while the service runs (what's in it goes with the owner), the lock that
# orders pairing and unpairing (owner_lock()), and the command guard example's ledger where its earlier versions kept
# it: an administrator's audit record of the commands Muse ran, kept on purpose across owners (archive or remove it
# when the device changes hands). Everything else there is the owner's and goes (forget_owner()), so a file added
# later goes too.
KEEP_FILES = (IDENTITY_FILE, SDK_TOKEN_FILE, ERROR_REPORT_FILE, OWNER_LOCK_FILE, OWNED_MARK_FILE, "guard-ledger.jsonl")
# A new pairing, written beside the one it replaces until the earlier owner's files are gone (save_pairing()).
_NEXT_PAIRING_FILE = ".pairing.next"
# The device token rotation's journal (begin_rotation()): which refresh token a rotation presented (its hash, never
# the token), saved before the request goes and removed once the rotated pair is saved. Still there later, a
# request with that token may have reached the Muse API with no rotated pair saved for its answer. The owner's:
# unpairing removes it.
ROTATION_FILE = ".rotation.json"
# A pairing set aside, without its tokens, after the Muse API refused the refresh token of a rotation cut short
# (hold_pairing()): the device is unpaired, and a new pairing or an unpair removes it.
HELD_PAIRING_FILE = ".pairing.held"
# What a held pairing keeps of the pairing: the device's own id, nothing of the owner's (an unpair keeps none of it).
_HELD_FIELDS = ("node_id",)
# save_json()'s copy of a file before it takes the file's place: hidden, at most the name's first 32 characters,
# then a random part, so it is short whatever the name. The pairing's files are written only under owner_lock(), so
# theirs is NAME.tmp, which _drop_pairing_copies() finds without listing the directory.
_COPY_NAME_CHARS = 32
_LOCKED_FILES = (PAIRING_FILE, _NEXT_PAIRING_FILE)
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
    """Atomically and durably write ``data``, readable only by the owner.

    A crash or a power cut leaves either the old file or the new one, never a partial file; once this returns, the
    new one survives a power cut (the file and then its directory are synced).
    """
    directory = directory or state_dir()
    _make_dir(directory)
    path = directory / name
    # A copy beside it, its own unless it is one of _LOCKED_FILES, so writers at once never share one; a cut in
    # between leaves it there.
    while True:
        if name in _LOCKED_FILES:
            tmp = _tmp_path(path)
            flags = os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_NOFOLLOW
        else:
            tmp = path.parent / f".{path.name[:_COPY_NAME_CHARS]}.{secrets.token_hex(8)}.tmp"
            flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW
        try:
            fd = os.open(tmp, flags, 0o600)
            break
        except FileExistsError:
            continue
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            json.dump(data, f, indent=2)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, path)
    except BaseException:
        with contextlib.suppress(OSError):
            os.unlink(tmp)
        raise
    _sync_dir(directory)


def _sync_dir(directory: Path) -> None:
    """Make a rename into ``directory`` survive a power cut: the file's own sync doesn't cover its name, and without
    this a cut soon after can bring back the file it replaced (on ext4, for the next few seconds)."""
    fd = os.open(directory, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
    try:
        os.fsync(fd)
    except OSError as exc:
        if exc.errno not in (errno.EINVAL, errno.ENOTSUP, errno.EBADF):   # a filesystem that can't sync a directory
            raise
    finally:
        os.close(fd)


def _tmp_path(path: Path) -> Path:
    """Where save_json() writes one of _LOCKED_FILES before it takes the file's place: a cut in between leaves it."""
    return path.with_suffix(path.suffix + ".tmp")


def _drop_pairing_copies(directory: Path) -> None:
    """The copies of a pairing a cut left mid-write (save_json()), the new pairing's and the saved one's: in a
    directory this package didn't make, which no sweep empties, they'd keep the tokens."""
    for name in (_NEXT_PAIRING_FILE, PAIRING_FILE):
        try:
            _tmp_path(directory / name).unlink()
        except FileNotFoundError:
            pass


def _make_dir(directory: Path) -> None:
    """The state directory, made (and marked as this package's) if it isn't there yet."""
    if directory.is_dir():
        return
    directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    (directory / OWNED_MARK_FILE).touch(mode=0o600)


def _owned(directory: Path) -> bool:
    """Whether unpairing may sweep the directory: the default one, or one this package made."""
    try:
        default = directory.resolve() == DEFAULT_STATE_DIR.resolve()
    except OSError:
        default = False
    return default or (directory / OWNED_MARK_FILE).exists()


@contextlib.contextmanager
def owner_lock(directory: Path | None = None):
    """Held while a pairing is saved or its owner forgotten, by every process: one never runs inside the other."""
    directory = directory or state_dir()
    _make_dir(directory)
    fd = os.open(directory / OWNER_LOCK_FILE, os.O_RDWR | os.O_CREAT, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX)
        yield
    finally:
        os.close(fd)   # and with it the lock


def forget_owner(directory: Path | None = None, *, pairing: dict | None = None) -> bool:
    """Unpair: remove everything in the state directory but KEEP_FILES, the pairing and whatever else the owner left.

    `pairing`: only the owner of that one; paired again meanwhile, the new owner's state stays (False). The pairing
    goes last: cut short, the device is still paired, so the next unpair (the user's, or the Muse's when the device
    connects) finishes it. A directory this package didn't make (a MUSEGADGET_STATE_DIR pointed at another) gives up
    only the pairing."""
    directory = directory or state_dir()
    if not directory.is_dir():
        return True
    with owner_lock(directory):
        if pairing is not None and load_json(PAIRING_FILE, directory) != pairing:
            return False
        if _owned(directory):
            _forget_owner_locked(directory)
        else:
            _drop_pending_report(directory)
            delete_json(_NEXT_PAIRING_FILE, directory)   # a new pairing a cut stopped writing
            _drop_pairing_copies(directory)
            _drop_rotation_records(directory)
            delete_json(PAIRING_FILE, directory)
    return True


def hold_pairing(pairing: dict, directory: Path | None = None) -> bool:
    """Unpair after the Muse API refused the refresh token of a token rotation cut short (``rotation_journaled()``):
    as forget_owner(pairing=...) does, the device ends up unpaired, except that the pairing's record is set aside
    as the device's id alone (HELD_PAIRING_FILE), so it can be told from a revocation, when that note can be written.
    Nothing uses it: the refused tokens are gone, and a new pairing or an unpair removes it. False, with nothing
    changed, when the device was paired again meanwhile."""
    directory = directory or state_dir()
    if not directory.is_dir():
        return True
    with owner_lock(directory):
        if load_json(PAIRING_FILE, directory) != pairing:
            return False
        held = {key: pairing[key] for key in _HELD_FIELDS if key in pairing}
        held["held_at"] = int(time.time())
        # Only a note: a write that fails (a full disk) never keeps the refused pairing, which the unpair below
        # removes all the same.
        with contextlib.suppress(OSError):
            save_json(HELD_PAIRING_FILE, held, directory)
        if _owned(directory):
            _forget_owner_locked(directory, keep=(HELD_PAIRING_FILE,))
        else:
            _drop_pending_report(directory)
            delete_json(_NEXT_PAIRING_FILE, directory)
            _drop_pairing_copies(directory)
            delete_json(ROTATION_FILE, directory)
            delete_json(PAIRING_FILE, directory)
    return True


def held_pairing(directory: Path | None = None) -> dict | None:
    """The record hold_pairing() set aside, while the device hasn't been paired again or unpaired since."""
    return load_json(HELD_PAIRING_FILE, directory)


def token_hash(token: object) -> str:
    """What names a token in the device's own records: a SHA-256 prefix, never any of its characters."""
    return hashlib.sha256(token.encode()).hexdigest()[:32] if isinstance(token, str) and token else ""


def begin_rotation(pairing: dict, directory: Path | None = None) -> bool:
    """Journal a token rotation of ``pairing`` before its request goes (ROTATION_FILE): saved and synced, so a stop,
    crash or power cut before the rotated pair is saved leaves it. Under owner_lock(). Returns whether this pairing's
    refresh token was journalled already (an earlier rotation of it was cut short, or had no answer). Raises OSError
    when it can't be saved: a rotation that can't journal couldn't save its pair either, so it doesn't start."""
    journaled = rotation_journaled(pairing, directory)
    if not journaled:
        save_json(ROTATION_FILE, {"refresh_token_hash": token_hash(pairing.get("refresh_token")),
                                  "started_at": int(time.time())}, directory)
    return journaled


def rotation_journaled(pairing: object, directory: Path | None = None) -> bool:
    """Whether a rotation that presented this pairing's refresh token was cut short or had no answer: the journal
    names that token. One that can't be read names none."""
    record = load_json(ROTATION_FILE, directory)
    token = pairing.get("refresh_token") if isinstance(pairing, dict) else None
    return bool(record and token and record.get("refresh_token_hash") == token_hash(token))


def end_rotation(directory: Path | None = None) -> None:
    """Close the journal: the rotated pair is saved, or the request provably never used the token. Under
    owner_lock(). A journal left by a failed delete names a token no pairing has any more, so it's harmless."""
    with contextlib.suppress(OSError):
        delete_json(ROTATION_FILE, directory)


def _drop_rotation_records(directory: Path) -> None:
    """The rotation's journal and a held pairing, the last owner's: in a directory this package didn't make, which
    no sweep empties."""
    delete_json(ROTATION_FILE, directory)
    delete_json(HELD_PAIRING_FILE, directory)


def pairing_is(owner: object) -> bool:
    """Whether the pairing saved now is still that owner's (pairing_owner()): what anything acting for an owner (a
    session's sends and commands, a voice call's audio) asks at the moment it acts. Can't tell: as if gone."""
    try:
        return pairing_owner(load_json(PAIRING_FILE)) == owner
    except OSError:
        return False


def pairing_owner(pairing: object) -> object:
    """What names a pairing's owner whatever its tokens: the id save_pairing() gave it, or, for one saved before
    pairings had ids, one its refresh token names (a hash, never the token). A token rotation keeps it: the service
    writes it into the rotated pairing as its id. None: not paired."""
    if not isinstance(pairing, dict):
        return None
    if pairing.get("pairing_id"):
        return pairing["pairing_id"]
    token = pairing.get("refresh_token")
    if not isinstance(token, str) or not token:
        return ""
    return "token-" + hashlib.sha256(token.encode()).hexdigest()[:32]


def save_pairing(record: dict, directory: Path | None = None) -> None:
    """A new pairing, first or forced over another: it starts from the device's files alone (KEEP_FILES), as an
    unpair leaves them, so nothing an earlier owner or a hand-set gadget left reaches the new owner.

    The new pairing is written first beside the old one, so a write that fails leaves the old pairing and its files;
    then the earlier owner's files go, then it takes the old one's place in one step (a step that fails drops both
    pairings, as an unpair would, rather than leave the old one without its files). Cut short after the files went,
    the device is still paired to the old owner, with nothing of theirs left; the next pairing or unpair replaces or
    drops what was written. A running service sees the change (pairing_owner()) and moves to it."""
    directory = directory or state_dir()
    record = {**record, "pairing_id": secrets.token_hex(16)}
    with owner_lock(directory):
        save_json(_NEXT_PAIRING_FILE, record, directory)
        owned = _owned(directory)
        if owned:
            _forget_owner_locked(directory, keep_pairing=True)
        else:
            _drop_pending_report(directory)
            _drop_pairing_copies(directory)   # the earlier owner's
            _drop_rotation_records(directory)
        try:
            os.replace(directory / _NEXT_PAIRING_FILE, directory / PAIRING_FILE)
        except OSError:
            # Not put in place: the new pairing goes, and, with the earlier owner's files gone, so does their pairing,
            # as an unpair leaves the device, rather than stay without them.
            with contextlib.suppress(OSError):
                delete_json(_NEXT_PAIRING_FILE, directory)
            if owned:
                with contextlib.suppress(OSError):
                    delete_json(PAIRING_FILE, directory)
            raise
        # In place: the device's pairing now, whatever the directory's sync says (a failed one only leaves the rename
        # to the filesystem's own time).
        with contextlib.suppress(OSError):
            _sync_dir(directory)


def _drop_pending_report(directory: Path) -> None:
    """A crash report waiting to be sent, and what the run record holds of the last owner's time (a stopped or crashed
    service's record, whose next start would make a report of it; a running one's fault and count), are the last
    owner's: none reaches the next one. A service still running starts its record afresh, so a crash after the change
    is the new owner's to hear of. Under owner_lock(), as error_report.py's run start is."""
    report = load_json(ERROR_REPORT_FILE, directory)
    if not isinstance(report, dict):
        # One there that can't be read now (or isn't a record) can't be told from a report waiting: it goes, never
        # read later for the next owner.
        if (directory / ERROR_REPORT_FILE).exists():
            delete_json(ERROR_REPORT_FILE, directory)
        return
    changed = report.pop("pending", None) is not None
    run = report.get("run")
    if run is not None:
        from . import error_report   # it imports this module
        if isinstance(run, dict) and error_report.run_alive(run):
            fresh = {k: run[k] for k in ("boot_id", "pid", "version") if k in run}
            fresh["count"] = 0
            changed = changed or fresh != run
            report["run"] = fresh
        else:
            del report["run"]
            changed = True
    if not changed:
        return
    if report:
        save_json(ERROR_REPORT_FILE, report, directory)
    else:
        delete_json(ERROR_REPORT_FILE, directory)


def _forget_owner_locked(directory: Path, keep_pairing: bool = False, keep: tuple[str, ...] = ()) -> None:
    _drop_pending_report(directory)
    try:
        entries = sorted(directory.iterdir(), key=lambda p: p.name == PAIRING_FILE)
    except FileNotFoundError:
        return
    for path in entries:
        if path.name in KEEP_FILES or path.name in keep or (
                keep_pairing and path.name in (PAIRING_FILE, _NEXT_PAIRING_FILE)):
            continue
        if path.is_dir() and not path.is_symlink():
            shutil.rmtree(path)
        else:
            try:
                path.unlink()
            except FileNotFoundError:
                pass


def delete_json(name: str, directory: Path | None = None) -> None:
    try:
        ((directory or state_dir()) / name).unlink()
    except FileNotFoundError:
        pass
