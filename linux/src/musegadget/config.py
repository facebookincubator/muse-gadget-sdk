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
import pwd
import re
import secrets
import shutil
import subprocess
import sys
from pathlib import Path

STATE_DIR_ENV = "MUSEGADGET_STATE_DIR"
SOCKET_ENV = "MUSEGADGET_SOCKET"
# musegadget runs in the user's own account (install.sh's PREFIX), its SDK token in a credential store
# (save_sdk_token()).
MACOS_HOME = Path(os.path.expanduser("~/Library/Application Support/musegadget"))
LINUX_HOME = Path(os.path.expanduser("~/.local/share/musegadget"))
DEFAULT_SOCKET = LINUX_HOME / "run" / "musegadget.sock"
DEFAULT_STATE_DIR = LINUX_HOME / "state"
if sys.platform == "darwin":
    # In the user's own temporary directory (_CS_DARWIN_USER_TEMP_DIR), whose path is short whatever the home's.
    DEFAULT_SOCKET = Path(os.confstr(65537)) / "musegadget" / "musegadget.sock"
    DEFAULT_STATE_DIR = MACOS_HOME / "state"
KEYCHAIN_SERVICE = "musegadget"
KEYCHAIN = "login.keychain"   # the user's login keychain, whichever is the default
SECURITY = "/usr/bin/security"
# On Linux: the SDK token's Secret Service item has the Keychain's names, and this file, which holds no secret, says
# it's there; systemd-creds keeps it encrypted in CREDS_FILE.
SECRETS, SECRET = "org.freedesktop.secrets", "org.freedesktop.Secret"
SECRET_ATTRIBUTES = {"service": KEYCHAIN_SERVICE, "account": "sdk_token"}
KEYRING_MARK_FILE = "sdk_token.keyring"
# A keyring copy left behind when the token moved to another store with the keyring locked: removed when it can be.
KEYRING_OLD_FILE = "sdk_token.keyring-old"
# The user's own bus, in their runtime directory, which the systemd user manager's services share with their login
# sessions: the keyring a service can reach.
USER_BUS = Path(os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}") / "bus"
CREDS_FILE = "sdk_token.cred"
SYSTEMD_CREDS = "systemd-creds"
LINGER_DIR = Path("/var/lib/systemd/linger")   # holds a file for each user started at boot (loginctl enable-linger)
NO_STORE = ("the SDK token is in a file only you can read: there's no credential store here (a Secret Service "
            "keyring, or systemd-creds 256 or later)")
KEYRING_LOCKED = "the SDK token is in your login keyring, which unlocks when you log in on this computer"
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
KEEP_FILES = (IDENTITY_FILE, SDK_TOKEN_FILE, KEYRING_MARK_FILE, KEYRING_OLD_FILE, CREDS_FILE, ERROR_REPORT_FILE,
              OWNER_LOCK_FILE, OWNED_MARK_FILE, "guard-ledger.jsonl",
              ".moving-root-install")   # the installer's note of a move from a root install, the device's
# A new pairing, written beside the one it replaces until the earlier owner's files are gone (save_pairing()).
_NEXT_PAIRING_FILE = ".pairing.next"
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


class SdkTokenLocked(ValueError):
    """The SDK token is in the login keyring, which is locked (or not running yet) until the user logs in."""


def sdk_token(directory: Path | None = None) -> str | None:
    """The SDK token from $MUSEGADGET_SDK_TOKEN, else from where save_sdk_token() put it (sdk_token_store()), if any.

    Raises ValueError for a token that gadgets.muse.ai could not have issued or that can't be read, and SdkTokenLocked
    while the login keyring that holds it is locked.
    """
    token = os.environ.get(SDK_TOKEN_ENV)
    store = "" if token else sdk_token_store(directory)
    if store == "keychain":
        try:
            found = subprocess.run([SECURITY, "find-generic-password", "-s", KEYCHAIN_SERVICE, "-a", SDK_TOKEN_FILE,
                                    "-w", KEYCHAIN], capture_output=True, text=True, timeout=30)
        except (OSError, subprocess.TimeoutExpired):
            return None
        token = found.stdout if found.returncode == 0 else ""
    elif store == "secret-service":
        token = _keyring_token(_marked(directory or state_dir(), KEYRING_MARK_FILE))
    elif store == "systemd-creds":
        token = _creds("decrypt", str((directory or state_dir()) / CREDS_FILE), "-")
    elif store == "file":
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


def sdk_token_store(directory: Path | None = None) -> str:
    """Where sdk_token() reads the token: "keychain" (a Mac's login Keychain), "secret-service" or "systemd-creds"
    (Linux), else "file", in the state directory. Only the default state directory, the installer's, has a store."""
    directory = directory or state_dir()
    if directory != DEFAULT_STATE_DIR:
        return "file"
    if sys.platform == "darwin":
        return "keychain"
    if (directory / CREDS_FILE).exists():
        return "systemd-creds"
    return "secret-service" if (directory / KEYRING_MARK_FILE).exists() else "file"


def save_sdk_token(token: str, directory: Path | None = None) -> str:
    """Keeps a valid SDK token where sdk_token() reads it, never on a command line, which other programs can see, and
    says where (sdk_token_store()), having taken it out of every other place.

    A Mac uses the login Keychain. Linux uses the session's Secret Service keyring (a desktop login has one), else
    systemd-creds --user (systemd 256 and later), else a file only its owner can read (NO_STORE); systemd-creds comes
    first for a user started at boot, whose login keyring stays locked until they log in, and a locked keyring is
    passed over. Another state directory than the default keeps the file."""
    if not _SDK_TOKEN.fullmatch(token):
        raise ValueError("the SDK token is not valid; copy it again from gadgets.muse.ai")
    directory = directory or state_dir()
    store = sdk_token_store(directory)
    if store == "keychain":
        # security reads the command, token and all, from its input.
        with contextlib.suppress(subprocess.TimeoutExpired):
            subprocess.run([SECURITY, "-i"], input=f"add-generic-password -U -s {KEYCHAIN_SERVICE} -a "
                           f"{SDK_TOKEN_FILE} -w {token} {KEYCHAIN}\n", capture_output=True, text=True, timeout=30)
        if sdk_token(directory) != token:
            raise OSError("couldn't save the SDK token in the login Keychain")
        return store
    if directory == DEFAULT_STATE_DIR:
        creds = _creds_ready()
        lingers = (LINGER_DIR / pwd.getpwuid(os.getuid()).pw_name).exists()
        store = ("systemd-creds" if creds and lingers else "secret-service" if _keyring_ready() else
                 "systemd-creds" if creds else "file")
    _make_dir(directory)
    new = directory / f".{SDK_TOKEN_FILE}.{secrets.token_hex(4)}"
    try:
        if store == "systemd-creds" and not _creds_save(token, new, directory):   # it can't, after all: the next
            store = "secret-service" if _keyring_ready() else "file"
        if store == "secret-service":
            try:
                collection = _keyring_save(token)
                previous = _marked(directory, KEYRING_MARK_FILE)
                if previous and previous != collection:   # a copy in the keyring that was the default: noted, to go
                    _note_old(directory, previous)
                _write_note(directory / KEYRING_MARK_FILE, [collection])   # the collection it's in: the default may change
            except OSError:   # the keyring asked to confirm, or didn't keep it: the next store, noting a copy there
                (directory / KEYRING_OLD_FILE).touch(mode=0o600)
                store = "systemd-creds" if _creds_ready() and _creds_save(token, new, directory) else "file"
        if store == "file":
            with open(os.open(new, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "w", encoding="utf-8") as f:
                f.write(token + "\n")
            os.replace(new, directory / SDK_TOKEN_FILE)
    finally:
        with contextlib.suppress(FileNotFoundError):
            new.unlink()
    try:
        delete_sdk_token(directory, keep=store)
    except OSError:   # a keyring copy it can't reach now: noted, so a later save or purge removes it
        if store != "secret-service" and (directory / KEYRING_MARK_FILE).exists():   # in the keyring: the token's own
            _note_old(directory, _marked(directory, KEYRING_MARK_FILE) or "")
            (directory / KEYRING_MARK_FILE).unlink()
    return store


def delete_sdk_token(directory: Path | None = None, keep: str = "") -> None:
    """Forgets the SDK token on Linux, wherever save_sdk_token() may have put it but `keep`: its file, its
    systemd-creds file, and its Secret Service item, with the file that marks it or an older copy (OSError if the
    keyring can't)."""
    directory = directory or state_dir()
    for store, name in (("file", SDK_TOKEN_FILE), ("systemd-creds", CREDS_FILE)):
        if keep != store:
            with contextlib.suppress(FileNotFoundError):
                (directory / name).unlink()
    # The keyring item is the account's, the default state directory's: a copy of that directory elsewhere only
    # drops its marks.
    ours = directory == DEFAULT_STATE_DIR
    if keep != "secret-service" and (directory / KEYRING_MARK_FILE).exists():
        if ours:
            _keyring_delete(_marked(directory, KEYRING_MARK_FILE))
        (directory / KEYRING_MARK_FILE).unlink()
    if (directory / KEYRING_OLD_FILE).exists():   # copies left in keyrings, one collection a line
        current = _marked(directory, KEYRING_MARK_FILE) if keep == "secret-service" else None
        left = []
        for old in _old_collections(directory):
            if not ours or (keep == "secret-service" and (not old or old == current)):
                continue   # the kept token's own collection, or the account's item that isn't this directory's
            try:
                _keyring_delete(old or None)
            except OSError:
                left.append(old)
        if left:   # each kept for a later save or purge
            _write_note(directory / KEYRING_OLD_FILE, left)
            raise OSError("couldn't remove an old copy of the SDK token from your login keyring")
        (directory / KEYRING_OLD_FILE).unlink()


def _old_collections(directory: Path) -> list[str]:
    """The keyring collections KEYRING_OLD_FILE notes copies in ("" for the default then), one a line."""
    try:   # no note: nothing noted; one it can't read raises, and stays for a later try
        lines = (directory / KEYRING_OLD_FILE).read_text(encoding="utf-8").splitlines()
    except FileNotFoundError:
        return []
    return list(dict.fromkeys(line.strip() for line in lines)) or [""]


def _note_old(directory: Path, collection: str) -> None:
    """Notes a copy of the token left in `collection`, beside those noted already."""
    olds = [old for old in _old_collections(directory) if old != collection] + [collection]
    _write_note(directory / KEYRING_OLD_FILE, olds)


def _write_note(path: Path, lines: list[str]) -> None:
    """Writes a keyring note whole or not at all (a new file, then a rename): one cut short would read as the
    default collection and lose track of where a token is."""
    new = path.with_name(f".{path.name}.{secrets.token_hex(4)}")
    try:
        with open(os.open(new, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "w", encoding="utf-8") as f:
            f.write("".join(f"{line}\n" for line in lines))
        os.replace(new, path)
    finally:
        with contextlib.suppress(FileNotFoundError):
            new.unlink()


def _marked(directory: Path, name: str) -> str | None:
    """The keyring collection a mark names (where the token was saved), or None for the default (or no mark). A mark it
    can't read raises OSError: it isn't taken for the default."""
    try:
        return (directory / name).read_text(encoding="utf-8").strip() or None
    except FileNotFoundError:
        return None


@contextlib.contextmanager
def _keyring(session: bool = False):
    """The Secret Service on the user's own bus (USER_BUS) and, with `session`, a session of it that hands secrets
    over as they are (the bus is the user's own), closed after. Raises dbus.DBusException without a session bus or keyring, ImportError without
    python3-dbus."""
    import dbus   # python3-dbus, which Bluetooth setup needs too
    import dbus.bus
    bus = dbus.bus.BusConnection(f"unix:path={USER_BUS}")   # the bus the service has, whatever this process's is
    try:
        service = dbus.Interface(bus.get_object(SECRETS, "/org/freedesktop/secrets"), SECRET + ".Service")
        path = service.OpenSession("plain", dbus.String("", variant_level=1))[1] if session else None
        try:
            yield dbus, bus, service, path
        finally:
            if path:
                with contextlib.suppress(Exception):
                    dbus.Interface(bus.get_object(SECRETS, path), SECRET + ".Session").Close()
    finally:
        bus.close()


def _keyring_ready() -> bool:
    """Whether the session has a Secret Service with an unlocked default keyring, as a desktop login does, on the
    user's own bus, which the service will share (one locked, as over SSH with no one logged in at the desktop, or on
    a session's own bus, without systemd, is passed over)."""
    if not USER_BUS.exists():
        return False
    try:
        with _keyring() as (dbus, bus, service, _):
            default = service.ReadAlias("default")
            return default != "/" and not dbus.Interface(bus.get_object(SECRETS, default),
                                                         "org.freedesktop.DBus.Properties").Get(
                SECRET + ".Collection", "Locked")
    except Exception:   # no session bus, keyring or python3-dbus
        return False


def _keyring_token(collection: str | None = None) -> str:
    """The token in the keyring, which it reads without asking to unlock it: a service has no one to ask. Locked, or
    out of reach (a keyring that starts at login), raises SdkTokenLocked, saying which."""
    try:
        with _keyring(session=True) as (_, _, service, session):
            # The collection it was saved in (the default then), not another's.
            default = (collection or service.ReadAlias("default")) + "/"
            unlocked, locked = ([item for item in found if item.startswith(default)]
                                for found in service.SearchItems(SECRET_ATTRIBUTES))
            if unlocked:
                return bytes(service.GetSecrets(unlocked[:1], session)[unlocked[0]][2]).decode()
    except Exception as exc:
        raise SdkTokenLocked(f"can't reach your login keyring ({type(exc).__name__}), which holds the SDK token; "
                             "it should start when you log in on this computer") from exc
    if locked:
        raise SdkTokenLocked(KEYRING_LOCKED)
    return ""


def _keyring_save(token: str) -> str:
    """Saves the token in the default collection and says which that is."""
    try:
        with _keyring(session=True) as (dbus, bus, service, session):
            path = str(service.ReadAlias("default"))
            collection = dbus.Interface(bus.get_object(SECRETS, path), SECRET + ".Collection")
            _, prompt = collection.CreateItem(
                {SECRET + ".Item.Label": "Muse gadget SDK token",
                 SECRET + ".Item.Attributes": dbus.Dictionary(SECRET_ATTRIBUTES, signature="ss")},
                dbus.Struct((session, dbus.ByteArray(b""), dbus.ByteArray(token.encode()), "text/plain"),
                            signature="oayays"), True)
    except Exception as exc:   # the keyring refused or went away
        raise OSError("couldn't save the SDK token in your login keyring") from exc
    if prompt != "/":   # the keyring asks to be unlocked first
        raise OSError("your login keyring is locked: log in on this computer's desktop, which unlocks it, then run "
                      "this again")
    try:
        saved = _keyring_token(path)
    except ValueError:
        saved = ""
    if saved != token:
        raise OSError("couldn't save the SDK token in your login keyring")
    return path


def _keyring_delete(collection: str | None = None) -> None:
    try:
        with _keyring() as (dbus, bus, service, _):
            default = (collection or service.ReadAlias("default")) + "/"   # the collection it was saved in
            unlocked, locked = ([item for item in found if item.startswith(default)]
                                for found in service.SearchItems(SECRET_ATTRIBUTES))
            prompts = [dbus.Interface(bus.get_object(SECRETS, item), SECRET + ".Item").Delete() for item in unlocked]
    except Exception as exc:
        raise OSError("couldn't remove the SDK token from your login keyring") from exc
    if locked or any(prompt != "/" for prompt in prompts):   # it asks to unlock or to confirm first
        raise OSError("your login keyring asked first: unlock it, then run this again")


def _creds_save(token: str, new: Path, directory: Path) -> bool:
    """Whether systemd-creds kept the token, encrypted, in the state directory (CREDS_FILE)."""
    try:
        _creds("encrypt", "-", str(new), token=token)
    except ValueError:
        return False
    os.replace(new, directory / CREDS_FILE)
    return True


def _creds_ready() -> bool:
    """Whether systemd-creds can keep a user's credentials: --user came in systemd 256."""
    try:
        found = re.match(r"systemd (\d+)", subprocess.run([SYSTEMD_CREDS, "--version"], capture_output=True,
                                                         text=True, timeout=30).stdout)
    except (OSError, subprocess.TimeoutExpired):
        return False
    return bool(found) and int(found.group(1)) >= 256


def _creds(*args: str, token: str | None = None) -> str:
    """systemd-creds --user, with the token on its input or its output, never on its command line."""
    try:
        done = subprocess.run([SYSTEMD_CREDS, "--user", "--name=sdk_token", *args], input=token,
                              capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.TimeoutExpired) as exc:
        raise ValueError(f"couldn't run systemd-creds ({type(exc).__name__})") from exc
    if done.returncode:
        raise ValueError(f"systemd-creds couldn't {args[0]} the SDK token")
    return done.stdout


def sdk_token_hint(token: str | None) -> str:
    """The part of an SDK token gadgets.muse.ai shows, or "none" without a token.
    Kept in the pairing file, which only its owner can read, to tell which token pairing used; never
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
    try:   # the default by name, with no link below the home on its way: else the target is elsewhere, someone's
        if ".." in Path(directory).parts:   # swept as given, through whatever ".." follows: never the default
            return (directory / OWNED_MARK_FILE).exists()
        directory = Path(os.path.abspath(directory))   # a relative one too, judged by its whole path
        home = Path(os.path.expanduser("~"))
        on_its_way = [directory, *directory.parents]
        below_home = on_its_way[:on_its_way.index(home)] if home in on_its_way else [directory]
        default = (os.path.abspath(directory) == os.path.abspath(DEFAULT_STATE_DIR)
                   and not any(p.is_symlink() for p in below_home))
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
            delete_json(PAIRING_FILE, directory)
    return True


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


def _forget_owner_locked(directory: Path, keep_pairing: bool = False) -> None:
    _drop_pending_report(directory)
    try:
        entries = sorted(directory.iterdir(), key=lambda p: p.name == PAIRING_FILE)
    except FileNotFoundError:
        return
    for path in entries:
        if path.name in KEEP_FILES or (keep_pairing and path.name in (PAIRING_FILE, _NEXT_PAIRING_FILE)):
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
