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

from __future__ import annotations

import argparse
import errno
import os
import sys
from pathlib import Path
from unittest import mock

import pytest

from musegadget import cli, config

TOKEN = "mgst_" + "A" * 42 + "w"


def test_sdk_token_is_absent_by_default(tmp_path, monkeypatch):
    monkeypatch.delenv(config.SDK_TOKEN_ENV, raising=False)
    assert config.sdk_token(tmp_path) is None


def test_sdk_token_reads_the_state_file(tmp_path, monkeypatch):
    monkeypatch.delenv(config.SDK_TOKEN_ENV, raising=False)
    (tmp_path / config.SDK_TOKEN_FILE).write_text(TOKEN + "\n")
    assert config.sdk_token(tmp_path) == TOKEN


def test_sdk_token_environment_overrides_the_file(tmp_path, monkeypatch):
    (tmp_path / config.SDK_TOKEN_FILE).write_text("mgst_" + "B" * 43)
    monkeypatch.setenv(config.SDK_TOKEN_ENV, TOKEN)
    assert config.sdk_token(tmp_path) == TOKEN


@pytest.mark.parametrize("bad", ["mgst_short", "mgst_" + "A" * 43 + "x", "mgst_" + "A" * 42 + "B"])
def test_sdk_token_rejects_tokens_gadgets_could_not_issue(tmp_path, monkeypatch, bad):
    monkeypatch.setenv(config.SDK_TOKEN_ENV, bad)
    with pytest.raises(ValueError):
        config.sdk_token(tmp_path)


def test_load_json_treats_undecodable_bytes_as_missing(tmp_path):
    (tmp_path / "pairing.json").write_bytes(bytes.fromhex("fffe") + b'{"mac": "x"}')
    assert config.load_json("pairing.json", tmp_path) is None


@pytest.mark.skipif(
    os.name == "nt" or getattr(os, "geteuid", lambda: 1)() == 0,
    reason="needs POSIX file modes and a user the mode applies to",
)
def test_load_json_does_not_mistake_permission_denied_for_missing(tmp_path):
    path = tmp_path / "identity.json"
    path.write_text('{"mac": "x"}')
    path.chmod(0)
    try:
        with pytest.raises(PermissionError):
            config.load_json("identity.json", tmp_path)
    finally:
        path.chmod(0o600)


def _owned(tmp_path):
    (tmp_path / config.OWNED_MARK_FILE).touch()   # as when this package makes the directory
    return tmp_path


def test_unpairing_keeps_only_the_device_files(tmp_path):
    _owned(tmp_path)
    # Everything an owner left goes, a file no one listed included; the identity, the SDK token and the run record stay.
    for name in (*config.KEEP_FILES, config.PAIRING_FILE, "a_gadgets_own_notes.json"):
        (tmp_path / name).write_text("{}")
    (tmp_path / "cache").mkdir()
    (tmp_path / "cache" / "clip").write_text("1")
    config.forget_owner(tmp_path)
    assert sorted(p.name for p in tmp_path.iterdir()) == sorted(config.KEEP_FILES)
    # The command guard example's ledger where its earlier versions kept it is among them: an upgrade keeps its chain.
    assert "guard-ledger.jsonl" in config.KEEP_FILES


def test_unpairing_a_directory_this_package_didnt_make_takes_only_the_pairing(tmp_path):
    # MUSEGADGET_STATE_DIR pointed at another directory: pairing there (which gives it a device identity) and then
    # unpairing takes only the pairing; the rest of it stays.
    (tmp_path / "project.json").write_text("{}")
    (tmp_path / "src").mkdir()
    (tmp_path / config.IDENTITY_FILE).write_text("{}")
    config.save_pairing({"access_token": "a"}, tmp_path)
    assert (tmp_path / "project.json").exists() and (tmp_path / "src").is_dir()
    config.forget_owner(tmp_path)
    assert {p.name for p in tmp_path.iterdir()} - {config.OWNER_LOCK_FILE} == {"project.json", "src", config.IDENTITY_FILE}


def test_a_state_directory_this_package_makes_is_swept(tmp_path):
    d = tmp_path / "state"
    config.save_json(config.IDENTITY_FILE, {}, d)
    config.save_pairing({"access_token": "a"}, d)
    config.save_json("notes.json", {}, d)
    config.forget_owner(d)
    assert sorted(p.name for p in d.iterdir()) == sorted({config.IDENTITY_FILE, config.OWNED_MARK_FILE,
                                                           config.OWNER_LOCK_FILE})


def test_a_pairing_saved_meanwhile_stays(tmp_path):
    _owned(tmp_path)
    # An unpair for the pairing a session ran with, after a new pairing was saved: the new owner's state stays.
    (tmp_path / config.IDENTITY_FILE).write_text("{}")
    config.save_json(config.PAIRING_FILE, {"access_token": "new"}, tmp_path)
    config.save_json("notes.json", {}, tmp_path)
    assert not config.forget_owner(tmp_path, pairing={"access_token": "old"})
    assert config.load_json(config.PAIRING_FILE, tmp_path) and config.load_json("notes.json", tmp_path) == {}
    assert config.forget_owner(tmp_path, pairing={"access_token": "new"})
    assert config.load_json(config.PAIRING_FILE, tmp_path) is None


def test_pairing_waits_for_an_unpair_under_way(tmp_path):
    _owned(tmp_path)
    # The lock orders them across processes: a save can't land inside the sweep, where it would be taken with it.
    import subprocess, sys, textwrap
    (tmp_path / config.IDENTITY_FILE).write_text("{}")
    with config.owner_lock(tmp_path):
        child = subprocess.Popen([sys.executable, "-c", textwrap.dedent(f"""
            import sys, time
            sys.path.insert(0, {str(config.__file__.rsplit("/musegadget/", 1)[0])!r})
            from pathlib import Path
            from musegadget import config
            t = time.monotonic()
            with config.owner_lock(Path({str(tmp_path)!r})):
                print(round(time.monotonic() - t, 1))
        """)], stdout=subprocess.PIPE, text=True)
        import time
        time.sleep(0.5)
    assert float(child.communicate(timeout=10)[0]) >= 0.4


def test_unpairing_without_a_state_directory_does_nothing(tmp_path):
    config.forget_owner(tmp_path / "missing")


def test_unpairing_takes_the_pairing_last(tmp_path, monkeypatch):
    _owned(tmp_path)
    # Cut short, the device is still paired, so the next unpair finishes it.
    (tmp_path / config.IDENTITY_FILE).write_text("{}")
    (tmp_path / config.PAIRING_FILE).write_text("{}")
    (tmp_path / "notes.json").write_text("{}")
    order = []
    real = config.Path.unlink
    monkeypatch.setattr(config.Path, "unlink", lambda self, *a, **k: (order.append(self.name), real(self, *a, **k)))
    config.forget_owner(tmp_path)
    assert order == ["notes.json", config.PAIRING_FILE]


def test_a_new_pairing_starts_from_the_devices_files(tmp_path):
    _owned(tmp_path)
    # First or forced over another (`musegadget pair --force`): what an earlier owner left doesn't reach the new one.
    (tmp_path / config.IDENTITY_FILE).write_text("{}")
    config.save_json(config.PAIRING_FILE, {"access_token": "theirs"}, tmp_path)
    config.save_json("notes.json", {"x": 1}, tmp_path)
    config.save_pairing({"access_token": "mine"}, tmp_path)
    assert config.load_json(config.PAIRING_FILE, tmp_path)["access_token"] == "mine"
    assert config.load_json("notes.json", tmp_path) is None and config.load_json(config.IDENTITY_FILE, tmp_path) == {}
    assert not (tmp_path / ".pairing.next").exists()


def test_a_forced_pairing_that_fails_to_save_keeps_the_old_one_and_its_files(tmp_path, monkeypatch):
    # The new pairing is written before anything of the old owner's goes: a write that fails (a full disk) leaves the
    # old pairing and its files, never one without the other.
    _owned(tmp_path)
    config.save_pairing({"access_token": "theirs", "refresh_token": "r"}, tmp_path)
    config.save_json("notes.json", {"note": "theirs"}, tmp_path)
    old = config.load_json(config.PAIRING_FILE, tmp_path)

    def full(*args, **kwargs):
        raise OSError(28, "no space")
    monkeypatch.setattr(config.os, "replace", full)
    with pytest.raises(OSError):
        config.save_pairing({"access_token": "mine", "refresh_token": "s"}, tmp_path)
    monkeypatch.undo()
    assert config.load_json(config.PAIRING_FILE, tmp_path) == old
    assert config.load_json("notes.json", tmp_path) == {"note": "theirs"}


def test_each_pairing_has_its_own_owner_whatever_its_tokens(tmp_path):
    # What a running service follows (service.py): a new pairing is another owner; a token rotation isn't.
    _owned(tmp_path)
    config.save_pairing({"access_token": "a", "refresh_token": "r"}, tmp_path)
    first = config.load_json(config.PAIRING_FILE, tmp_path)
    rotated = {**first, "access_token": "b", "refresh_token": "s"}
    assert config.pairing_owner(rotated) == config.pairing_owner(first)
    config.save_pairing({"access_token": "a", "refresh_token": "r"}, tmp_path)
    assert config.pairing_owner(config.load_json(config.PAIRING_FILE, tmp_path)) != config.pairing_owner(first)
    assert config.pairing_owner(None) is None
    # One saved before pairings had ids: named by its refresh token, never holding it.
    legacy = config.pairing_owner({"access_token": "a", "refresh_token": "synthetic-refresh"})
    assert legacy and "synthetic-refresh" not in legacy
    assert legacy == config.pairing_owner({"access_token": "b", "refresh_token": "synthetic-refresh"})


def test_a_waiting_crash_report_goes_with_the_owner(tmp_path):
    # Neither a report waiting to be sent nor the run record a stopped or crashed service left (its next start would
    # report it) reaches the next owner, in a directory this package made or another.
    for owned in (True, False):
        for change in ("unpair", "pair"):
            d = tmp_path / f"{owned}-{change}"
            d.mkdir()
            if owned:
                _owned(d)
            config.save_json(config.PAIRING_FILE, {"access_token": "a", "refresh_token": "r"}, d)
            config.save_json(config.ERROR_REPORT_FILE, {"run": {"version": "1", "fault": {"cause": "E"}},
                                                        "pending": {"reason": "panic"}}, d)
            if change == "unpair":
                config.forget_owner(d)
            else:
                config.save_pairing({"access_token": "b", "refresh_token": "s"}, d)
            assert config.load_json(config.ERROR_REPORT_FILE, d) is None, (owned, change)


def test_unpairing_a_directory_this_package_didnt_make_takes_a_pairing_cut_short_too(tmp_path):
    # A new pairing a cut stopped writing (beside the old one) goes with the pairing, never left to be found later.
    (tmp_path / "project.json").write_text("{}")
    config.save_json(config.PAIRING_FILE, {"access_token": "a", "refresh_token": "r"}, tmp_path)
    config.save_json(".pairing.next", {"access_token": "b", "refresh_token": "s"}, tmp_path)
    config.forget_owner(tmp_path)
    assert not (tmp_path / ".pairing.next").exists() and not (tmp_path / config.PAIRING_FILE).exists()
    assert (tmp_path / "project.json").exists()


def test_a_new_pairing_that_cant_take_the_old_ones_place_leaves_no_pairing(tmp_path, monkeypatch):
    # The earlier owner's files went before the last step: if the new pairing can't be put in place, the old pairing
    # goes too (as an unpair leaves the device), never kept without its files.
    _owned(tmp_path)
    config.save_json(config.PAIRING_FILE, {"access_token": "a", "refresh_token": "r"}, tmp_path)
    (tmp_path / "notes.txt").write_text("the earlier owner's")
    real = os.replace

    def replace(src, dst):
        if Path(dst).name == config.PAIRING_FILE:
            raise OSError(errno.EIO, "final step")
        return real(src, dst)
    monkeypatch.setattr(config.os, "replace", replace)
    with pytest.raises(OSError):
        config.save_pairing({"access_token": "b", "refresh_token": "s"}, tmp_path)
    assert not (tmp_path / config.PAIRING_FILE).exists() and not (tmp_path / ".pairing.next").exists()
    assert not (tmp_path / "notes.txt").exists()


@pytest.mark.parametrize("change", ["unpair", "pair"])
def test_a_crash_record_that_cant_be_read_goes_at_an_owner_change(tmp_path, change):
    # It can't be told from a report waiting for the last owner, so it never stays to be read later for the next.
    config.save_json(config.PAIRING_FILE, {"access_token": "a", "refresh_token": "r"}, tmp_path)
    (tmp_path / config.ERROR_REPORT_FILE).write_bytes(b'{"pending": {"reason": "pan')
    if change == "unpair":
        config.forget_owner(tmp_path)
    else:
        config.save_pairing({"access_token": "b", "refresh_token": "s"}, tmp_path)
    assert not (tmp_path / config.ERROR_REPORT_FILE).exists()


@pytest.mark.parametrize("change", ["unpair", "pair"])
def test_a_pairing_a_cut_left_mid_write_goes_from_a_directory_this_package_didnt_make(tmp_path, change):
    # Stopped between writing a pairing's copy and putting it in place (a new pairing's, a token rotation's), the copy
    # holds tokens: an unpair takes it, and a new pairing takes the earlier owner's.
    (tmp_path / "project.json").write_text("{}")
    config.save_json(config.PAIRING_FILE, {"access_token": "a", "refresh_token": "r"}, tmp_path)
    for name in (".pairing.next.tmp", config.PAIRING_FILE + ".tmp"):
        (tmp_path / name).write_text('{"access_token": "cut", "refresh_token": "cut"}')
    if change == "unpair":
        config.forget_owner(tmp_path)
    else:
        config.save_pairing({"access_token": "b", "refresh_token": "s"}, tmp_path)
    left = sorted(p.name for p in tmp_path.iterdir())
    assert not any(name.endswith(".tmp") for name in left), left
    assert (tmp_path / "project.json").exists()


@pytest.fixture
def keychain(tmp_path, monkeypatch):
    """A Mac's own install, with security a stand-in that keeps one item and notes each command line."""
    monkeypatch.setattr(config.sys, "platform", "darwin")
    monkeypatch.delenv(config.STATE_DIR_ENV, raising=False)
    monkeypatch.delenv(config.SDK_TOKEN_ENV, raising=False)
    item, argv = tmp_path / "item", tmp_path / "argv"
    security = tmp_path / "security"
    security.write_text(f"""#!/bin/sh
echo "$*" >> {argv}
case "$1" in
    find-generic-password) [ "$*" = "find-generic-password -s musegadget -a sdk_token -w login.keychain" ] &&
        cat {item} 2>/dev/null || exit 44 ;;
    -i) read -r command && echo "$command" | sed 's/mgst_[^ ]*/TOKEN/' >> {argv} && set -- $command && shift 7 &&
        echo "$1" > {item} ;;
esac
""")
    security.chmod(0o755)
    monkeypatch.setattr(config, "SECURITY", str(security))
    return item, argv


def test_on_a_mac_the_sdk_token_goes_into_the_login_keychain_by_its_input_alone(keychain, tmp_path):
    item, argv = keychain
    assert config.sdk_token() is None
    config.save_sdk_token(TOKEN)
    assert config.sdk_token() == TOKEN and item.read_text().strip() == TOKEN
    assert TOKEN not in argv.read_text()   # never on a command line
    assert "add-generic-password -U -s musegadget -a sdk_token -w TOKEN login.keychain" in argv.read_text()
    assert [p.name for p in tmp_path.iterdir() if p.is_file() and TOKEN in p.read_text()] == ["item"]


def test_on_a_mac_the_environment_still_comes_first_and_a_bad_keychain_token_is_refused(keychain, monkeypatch):
    item, argv = keychain
    item.write_text("mgst_short\n")
    with pytest.raises(ValueError):
        config.sdk_token()
    monkeypatch.setenv(config.SDK_TOKEN_ENV, TOKEN)
    assert config.sdk_token() == TOKEN


class FakeKeyring:
    """A Secret Service as python3-dbus sees it, which notes what it's told: one keyring, unlocked or locked."""

    def __init__(self):
        self.items, self.running, self.default, self.locked = {}, True, True, False
        self.sessions, self.delete_prompt, self.create_prompt, self.buses = set(), "/", "/", []
        self.alias = "/org/freedesktop/secrets/collection/login"

    def module(self):
        import types
        keyring = self

        class DBusException(Exception):
            pass

        class Object:
            def __init__(self, path, interface):
                self.path, self.interface = path, interface

            def OpenSession(self, algorithm, _input):
                assert algorithm == "plain"
                path = f"/org/freedesktop/secrets/session/{len(keyring.sessions) + 1}"
                keyring.sessions.add(path)
                return "", path

            def Close(self):
                keyring.sessions.remove(self.path)

            def Get(self, interface, name):
                assert (interface, name) == ("org.freedesktop.Secret.Collection", "Locked")
                return keyring.locked

            def ReadAlias(self, name):
                return keyring.alias if keyring.default and name == "default" else "/"

            def SearchItems(self, attributes):
                found = [path for path, (attrs, _) in keyring.items.items() if attrs == attributes]
                return ([], found) if keyring.locked else (found, [])

            def GetSecrets(self, items, session):
                assert not keyring.locked
                return {path: (session, b"", keyring.items[path][1], "text/plain") for path in items}

            def CreateItem(self, properties, secret, replace):
                if keyring.locked or keyring.create_prompt != "/":
                    return "/", "/org/freedesktop/secrets/prompt/1"
                attributes = dict(properties["org.freedesktop.Secret.Item.Attributes"])
                for path in [p for p, (a, _) in keyring.items.items()   # in this collection only
                             if a == attributes and replace and p.startswith(self.path + "/")]:
                    del keyring.items[path]
                path = f"{self.path}/{len(keyring.items) + 1}"
                keyring.items[path] = (attributes, bytes(secret[2]))
                return path, "/"

            def Delete(self):
                if keyring.delete_prompt == "/":
                    del keyring.items[self.path]
                return keyring.delete_prompt

        class Bus:
            def __init__(self, address):
                keyring.buses.append(address)

            def close(self):
                pass

            def get_object(self, name, path):
                if not keyring.running:
                    raise DBusException("org.freedesktop.DBus.Error.ServiceUnknown")
                assert name == "org.freedesktop.secrets"
                return path

        return types.SimpleNamespace(
            bus=types.SimpleNamespace(BusConnection=Bus), Interface=Object, String=lambda value, variant_level=0: value, ByteArray=bytes,
            Struct=lambda value, signature: tuple(value), Dictionary=lambda value, signature: dict(value),
            exceptions=types.SimpleNamespace(DBusException=DBusException))


@pytest.fixture
def linux(tmp_path, monkeypatch):
    """A Linux install's own state directory, with a fake session keyring and a stand-in systemd-creds (its
    version in $FAKE_SYSTEMD) that encrypts by base64 and notes each command line."""
    monkeypatch.setattr(config.sys, "platform", "linux")
    monkeypatch.setattr(config, "DEFAULT_STATE_DIR", tmp_path / "state")
    monkeypatch.setattr(config, "LINGER_DIR", tmp_path / "linger")
    (tmp_path / "bus").touch()
    monkeypatch.setattr(config, "USER_BUS", tmp_path / "bus")   # the user's own bus, which a desktop login has
    monkeypatch.delenv(config.STATE_DIR_ENV, raising=False)
    monkeypatch.delenv(config.SDK_TOKEN_ENV, raising=False)
    monkeypatch.setenv("FAKE_SYSTEMD", "257")
    keyring = FakeKeyring()
    module = keyring.module()
    monkeypatch.setitem(sys.modules, "dbus", module)
    monkeypatch.setitem(sys.modules, "dbus.bus", module.bus)
    creds = tmp_path / "systemd-creds"
    creds.write_text(f"""#!/bin/sh
echo "$*" >> {tmp_path / "argv"}
[ "$1" = --version ] && echo "systemd $FAKE_SYSTEMD (fake)" && exit 0
[ "$1 $2" = "--user --name=sdk_token" ] || exit 2
case "$3" in
    encrypt) {{ printf 'cred:'; base64; }} > "$5" ;;
    decrypt) sed 's/^cred://' "$4" | base64 -d ;;
esac
""")
    creds.chmod(0o755)
    monkeypatch.setattr(config, "SYSTEMD_CREDS", str(creds))
    return keyring


def holding_token(tmp_path):
    """The files the token is in, as written, anywhere under tmp_path."""
    return sorted(str(p.relative_to(tmp_path)) for p in tmp_path.rglob("*") if p.is_file() and TOKEN in p.read_text())


def test_linux_keeps_the_sdk_token_in_the_session_keyring_never_in_a_file(linux, tmp_path):
    assert config.save_sdk_token(TOKEN) == "secret-service"
    assert config.sdk_token() == TOKEN and config.sdk_token_store() == "secret-service"
    assert [attrs for attrs, _ in linux.items.values()] == [{"service": "musegadget", "account": "sdk_token"}]
    assert holding_token(tmp_path) == []
    assert config.save_sdk_token(TOKEN) == "secret-service" and len(linux.items) == 1   # a rerun replaces it


def test_a_headless_box_keeps_it_encrypted_by_systemd_creds_off_every_command_line(linux, tmp_path):
    linux.default = False   # a session bus with no login keyring, as over SSH to a headless box
    assert config.save_sdk_token(TOKEN) == "systemd-creds"
    assert config.sdk_token() == TOKEN
    assert (tmp_path / "state" / config.CREDS_FILE).exists() and holding_token(tmp_path) == []
    assert "encrypt" in (tmp_path / "argv").read_text()


@pytest.mark.parametrize("version", ["255", "not there"])
def test_with_no_credential_store_the_token_stays_in_its_file(linux, tmp_path, monkeypatch, version):
    linux.running = False
    if version == "not there":
        monkeypatch.setattr(config, "SYSTEMD_CREDS", str(tmp_path / "missing"))
    monkeypatch.setenv("FAKE_SYSTEMD", version)
    assert config.save_sdk_token(TOKEN) == "file"
    assert holding_token(tmp_path) == ["state/sdk_token"]
    assert (tmp_path / "state" / "sdk_token").stat().st_mode & 0o777 == 0o600
    assert config.sdk_token() == TOKEN


def test_a_user_started_at_boot_gets_systemd_creds_ahead_of_the_keyring(linux, tmp_path):
    """The login keyring stays locked until a login, which a boot start doesn't wait for."""
    (tmp_path / "linger").mkdir()
    (tmp_path / "linger" / __import__("pwd").getpwuid(os.getuid()).pw_name).touch()
    assert config.save_sdk_token(TOKEN) == "systemd-creds"
    assert not linux.items


def test_a_token_moves_to_a_store_that_appeared_and_purge_forgets_it_everywhere(linux, tmp_path):
    linux.running = False
    linux_env = os.environ.copy()
    assert config.save_sdk_token(TOKEN) == "systemd-creds"
    linux.running = True
    assert config.save_sdk_token(config.sdk_token()) == "secret-service"
    assert not (tmp_path / "state" / config.CREDS_FILE).exists() and len(linux.items) == 1
    config.delete_sdk_token()
    assert not linux.items and not (tmp_path / "state" / config.KEYRING_MARK_FILE).exists()
    assert config.sdk_token() is None and os.environ == linux_env


def test_a_locked_or_absent_keyring_holds_the_token_back_without_asking_to_unlock_it(linux, tmp_path):
    config.save_sdk_token(TOKEN)
    linux.locked = True
    with pytest.raises(config.SdkTokenLocked):
        config.sdk_token()
    linux.running = False   # at boot, before the login that starts the keyring
    with pytest.raises(config.SdkTokenLocked, match="can't reach your login keyring"):
        config.sdk_token()
    assert not linux.sessions   # each look closes the session it opened


def test_a_keyring_copy_that_cant_go_never_hides_the_new_token_and_goes_later(linux, tmp_path, monkeypatch):
    config.save_sdk_token(TOKEN)
    linux.locked = True    # over SSH, the desktop keyring locked: the token goes to a file, the old copy stays
    monkeypatch.setenv("FAKE_SYSTEMD", "252")
    other = "mgst_" + "B" * 42 + "w"
    assert config.save_sdk_token(other) == "file"
    assert config.sdk_token_store() == "file" and config.sdk_token() == other and len(linux.items) == 1
    linux.locked = False   # unlocked again, a purge takes the copy too
    config.delete_sdk_token()
    assert not linux.items and not any((tmp_path / "state").glob("sdk_token*"))


def test_systemd_creds_that_cant_encrypt_hands_the_token_to_the_next_store(linux, tmp_path, monkeypatch):
    linux.default = False   # no keyring either: the file
    creds = tmp_path / "systemd-creds"
    creds.write_text(creds.read_text().replace('case "$3" in', '[ "$3" = encrypt ] && exit 1\ncase "$3" in'))
    assert config.save_sdk_token(TOKEN) == "file" and config.sdk_token() == TOKEN


def test_the_keyring_is_the_one_on_the_users_own_bus_whatever_this_processs_is(linux, tmp_path, monkeypatch):
    monkeypatch.setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/tmp/a-session-of-its-own")
    assert config.save_sdk_token(TOKEN) == "secret-service" and config.sdk_token() == TOKEN
    assert set(linux.buses) == {f"unix:path={tmp_path / 'bus'}"}


def test_a_keyring_that_asks_before_it_keeps_the_token_hands_it_to_the_next_store(linux, tmp_path):
    linux.create_prompt = "/org/freedesktop/secrets/prompt/1"   # say, a password manager's confirmation
    assert config.save_sdk_token(TOKEN) == "systemd-creds" and config.sdk_token() == TOKEN
    assert holding_token(tmp_path) == [] and config.sdk_token_store() == "systemd-creds"


def test_a_copy_of_the_state_directory_never_takes_the_accounts_keyring_token(linux, tmp_path, monkeypatch):
    config.save_sdk_token(TOKEN)
    copy = tmp_path / "copy"
    copy.mkdir()
    (copy / "sdk_token.keyring").touch()   # copied with the rest of the state directory
    monkeypatch.setenv(config.STATE_DIR_ENV, str(copy))
    assert config.save_sdk_token("mgst_" + "B" * 42 + "w") == "file"
    assert len(linux.items) == 1 and not (copy / "sdk_token.keyring").exists()
    monkeypatch.delenv(config.STATE_DIR_ENV)
    assert config.sdk_token() == TOKEN


def test_the_token_is_read_from_the_default_keyring_where_it_was_saved(linux, tmp_path):
    config.save_sdk_token(TOKEN)
    linux.items["/org/freedesktop/secrets/collection/other/1"] = (
        {"service": "musegadget", "account": "sdk_token"}, b"mgst_" + b"B" * 42 + b"w")
    assert config.sdk_token() == TOKEN


def test_the_token_stays_found_in_its_keyring_when_another_becomes_the_default(linux, tmp_path):
    config.save_sdk_token(TOKEN)
    linux.alias = "/org/freedesktop/secrets/collection/other"
    assert config.sdk_token() == TOKEN
    config.delete_sdk_token()
    assert linux.items == {}


def test_a_new_save_after_the_default_keyring_changed_leaves_no_copy_in_the_old_one(linux, tmp_path):
    config.save_sdk_token(TOKEN)
    linux.alias = "/org/freedesktop/secrets/collection/other"
    other = "mgst_" + "B" * 42 + "w"
    assert config.save_sdk_token(other) == "secret-service" and config.sdk_token() == other
    assert [path.rsplit("/", 1)[0] for path in linux.items] == [linux.alias]


def test_a_copy_the_old_keyring_wont_let_go_of_leaves_the_new_token_found(linux, tmp_path):
    config.save_sdk_token(TOKEN)
    linux.alias = "/org/freedesktop/secrets/collection/other"
    linux.delete_prompt = "/org/freedesktop/secrets/prompt/2"   # the old one asks before it deletes
    other = "mgst_" + "B" * 42 + "w"
    assert config.save_sdk_token(other) == "secret-service" and config.sdk_token() == other
    assert (tmp_path / "state/sdk_token.keyring-old").read_text().strip() == "/org/freedesktop/secrets/collection/login"


def test_copies_left_in_two_old_keyrings_are_both_noted_and_both_purged(linux, tmp_path):
    login, other, third = (f"/org/freedesktop/secrets/collection/{name}" for name in ("login", "other", "third"))
    config.save_sdk_token(TOKEN)
    linux.delete_prompt = "/org/freedesktop/secrets/prompt/2"   # none lets go, for now
    linux.alias = other
    config.save_sdk_token("mgst_" + "B" * 42 + "w")
    linux.alias = third
    config.save_sdk_token("mgst_" + "C" * 42 + "w")
    assert (tmp_path / "state/sdk_token.keyring-old").read_text().split() == [login, other]
    linux.delete_prompt = "/"
    config.delete_sdk_token()
    assert linux.items == {}


def test_unpairing_through_a_linked_home_directory_sweeps_nothing_it_didnt_make(tmp_path, monkeypatch):
    home = tmp_path / "home"
    (tmp_path / "elsewhere/state").mkdir(parents=True)
    (tmp_path / "elsewhere/state/unrelated").write_text("x")
    (home / ".local/share").mkdir(parents=True)
    (home / ".local/share/musegadget").symlink_to(tmp_path / "elsewhere")
    monkeypatch.setenv("HOME", str(home))
    monkeypatch.setattr(config, "DEFAULT_STATE_DIR", home / ".local/share/musegadget/state")
    state = home / ".local/share/musegadget/state"
    config.save_json(config.PAIRING_FILE, {"refresh_token": "r"}, state)
    config.forget_owner(state)
    assert (tmp_path / "elsewhere/state/unrelated").exists()


def test_unpairing_the_real_target_of_a_linked_default_sweeps_nothing_it_didnt_make(tmp_path, monkeypatch):
    home = tmp_path / "home"
    (tmp_path / "elsewhere/state").mkdir(parents=True)
    (tmp_path / "elsewhere/state/unrelated").write_text("x")
    (home / ".local/share").mkdir(parents=True)
    (home / ".local/share/musegadget").symlink_to(tmp_path / "elsewhere")
    monkeypatch.setenv("HOME", str(home))
    monkeypatch.setattr(config, "DEFAULT_STATE_DIR", home / ".local/share/musegadget/state")
    target = tmp_path / "elsewhere/state"   # MUSEGADGET_STATE_DIR naming it as it really is
    config.save_json(config.PAIRING_FILE, {"refresh_token": "r"}, target)
    config.forget_owner(target)
    assert (target / "unrelated").exists()


def test_unpairing_a_relative_path_through_a_link_sweeps_nothing_it_didnt_make(tmp_path, monkeypatch):
    home = tmp_path / "home"
    (tmp_path / "elsewhere/state").mkdir(parents=True)
    (tmp_path / "elsewhere/state/unrelated").write_text("x")
    (home / ".local/share").mkdir(parents=True)
    (home / ".local/share/musegadget").symlink_to(tmp_path / "elsewhere")
    monkeypatch.setenv("HOME", str(home))
    monkeypatch.setattr(config, "DEFAULT_STATE_DIR", home / ".local/share/musegadget/state")
    monkeypatch.chdir(home)
    relative = Path(".local/share/musegadget/state")   # MUSEGADGET_STATE_DIR given from the home
    config.save_json(config.PAIRING_FILE, {"refresh_token": "r"}, relative)
    config.forget_owner(relative)
    assert (tmp_path / "elsewhere/state/unrelated").exists()


@pytest.mark.skipif(os.getuid() == 0, reason="root reads any file")
def test_an_old_keyring_note_that_cant_be_read_stays_for_a_later_try(linux, tmp_path):
    config.save_sdk_token(TOKEN)
    old = tmp_path / "state/sdk_token.keyring-old"
    old.write_text("/org/freedesktop/secrets/collection/other\n")
    old.chmod(0)
    try:
        with pytest.raises(OSError):
            config.delete_sdk_token()
        assert old.exists()
    finally:
        old.chmod(0o600)


def test_unpairing_a_path_through_a_link_and_dotdot_sweeps_nothing_it_didnt_make(tmp_path, monkeypatch):
    state = tmp_path / "state"
    (tmp_path / "project/sub").mkdir(parents=True)
    (tmp_path / "project/unrelated").write_text("x")
    state.mkdir()
    (state / "link").symlink_to(tmp_path / "project/sub")
    monkeypatch.setattr(config, "DEFAULT_STATE_DIR", state)
    given = state / "link" / ".."   # names the default by its spelling; reaches the project
    config.save_json(config.PAIRING_FILE, {"refresh_token": "r"}, given)
    config.forget_owner(given)
    assert (tmp_path / "project/unrelated").exists()


@pytest.mark.skipif(os.getuid() == 0, reason="root reads any file")
def test_a_keyring_mark_that_cant_be_read_isnt_taken_for_the_default(linux, tmp_path):
    config.save_sdk_token(TOKEN)
    mark = tmp_path / "state/sdk_token.keyring"
    mark.chmod(0)
    try:
        with pytest.raises(OSError):
            config.delete_sdk_token()
        assert mark.exists() and len(linux.items) == 1
    finally:
        mark.chmod(0o600)


def test_a_keyring_note_rewrite_cut_short_keeps_the_note_it_had(linux, tmp_path, monkeypatch):
    config.save_sdk_token(TOKEN)
    note = tmp_path / "state/sdk_token.keyring-old"
    note.write_text("/org/freedesktop/secrets/collection/a\n/org/freedesktop/secrets/collection/b\n")
    linux.delete_prompt = "/org/freedesktop/secrets/prompt/2"   # neither lets go: the note is rewritten
    monkeypatch.setattr(config.os, "replace", lambda *a: (_ for _ in ()).throw(OSError("cut short")))
    with pytest.raises(OSError):
        config.delete_sdk_token()
    assert note.read_text() == "/org/freedesktop/secrets/collection/a\n/org/freedesktop/secrets/collection/b\n"
    assert [p.name for p in note.parent.iterdir() if p.name.startswith(".sdk_token")] == []


def test_unpairing_keeps_the_installers_note_of_an_unfinished_move(tmp_path, monkeypatch):
    monkeypatch.setattr(config, "DEFAULT_STATE_DIR", tmp_path)
    config.save_json(config.PAIRING_FILE, {"refresh_token": "r"}, tmp_path)
    (tmp_path / ".moving-root-install").write_text("copied\n")
    config.forget_owner(tmp_path)
    assert (tmp_path / ".moving-root-install").read_text() == "copied\n"


def test_a_purge_takes_only_the_default_keyrings_token(linux, tmp_path):
    config.save_sdk_token(TOKEN)
    other = "/org/freedesktop/secrets/collection/other/1"
    linux.items[other] = ({"service": "musegadget", "account": "sdk_token"}, b"mgst_" + b"B" * 42 + b"w")
    config.delete_sdk_token()
    assert list(linux.items) == [other]


def test_info_with_a_locked_keyring_says_paired_not_paired_with_another_token(linux, tmp_path, capsys):
    config.save_sdk_token(TOKEN)
    config.save_json(config.PAIRING_FILE, {"sdk_token_hint": config.sdk_token_hint(TOKEN)})
    linux.locked = True
    with mock.patch.object(config, "pairing_problem", return_value=None):
        cli.cmd_info(argparse.Namespace())
    output = capsys.readouterr().out
    assert "locked until you log in" in output and "paired:    yes\n" in output


def test_a_keyring_only_a_login_session_can_reach_is_passed_over(linux, tmp_path):
    # Without the user's own bus (no systemd user manager), the service could never reach the session's keyring.
    (tmp_path / "bus").unlink()
    assert config.save_sdk_token(TOKEN) == "systemd-creds" and not linux.items


def test_purge_that_the_keyring_asks_to_confirm_is_not_taken_as_done(linux, tmp_path):
    config.save_sdk_token(TOKEN)
    linux.delete_prompt = "/org/freedesktop/secrets/prompt/2"
    with pytest.raises(OSError, match="asked first"):
        config.delete_sdk_token()
    assert len(linux.items) == 1 and config.sdk_token_store() == "secret-service"


def test_a_locked_keyring_is_passed_over_for_the_next_store(linux, tmp_path):
    linux.locked = True    # over SSH, no one logged in at the desktop
    assert config.save_sdk_token(TOKEN) == "systemd-creds"
    assert holding_token(tmp_path) == [] and not linux.items


def test_another_state_directory_keeps_its_file_whatever_stores_there_are(linux, tmp_path, monkeypatch):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "mine"))
    assert config.save_sdk_token(TOKEN) == "file" and holding_token(tmp_path) == ["mine/sdk_token"]
    assert not linux.items


@pytest.fixture
def service_run(monkeypatch):
    """musegadget run, up to the service it would start, which notes the SDK token it was given."""
    from musegadget import cli, service
    tokens, sleeps = [], []
    monkeypatch.setattr(service, "run_service", lambda identity, executor, token: tokens.append(token))
    monkeypatch.setattr(cli.identity, "load_or_create", lambda: None)
    monkeypatch.setattr(cli.time, "sleep", sleeps.append)
    return cli, tokens, sleeps


def test_started_at_boot_the_service_waits_for_the_login_keyring_then_runs_with_its_token(linux, service_run,
                                                                                          caplog, monkeypatch):
    cli, tokens, sleeps = service_run
    config.save_sdk_token(TOKEN)
    linux.running = False   # no keyring yet, then a locked one, then the user logs in
    monkeypatch.setattr(cli.time, "sleep", lambda seconds: (
        sleeps.append(seconds), setattr(linux, "running", True), setattr(linux, "locked", len(sleeps) < 3)))
    with caplog.at_level("INFO", logger="musegadget"):
        assert cli.main(["run"]) == 0
    assert tokens == [TOKEN] and sleeps == [cli.KEYRING_WAIT_S] * 3
    waiting = [record for record in caplog.records if record.getMessage().startswith("waiting:")]
    assert len(waiting) == 1 and waiting[0].levelname == "WARNING" and "can't reach" in waiting[0].getMessage()


def test_the_service_says_once_that_the_token_is_in_a_plain_file(linux, service_run, caplog, monkeypatch):
    cli, tokens, _ = service_run
    linux.running = False
    monkeypatch.setenv("FAKE_SYSTEMD", "252")
    config.save_sdk_token(TOKEN)
    with caplog.at_level("INFO", logger="musegadget"):
        assert cli.main(["run"]) == 0
    assert tokens == [TOKEN]
    assert [record.getMessage() for record in caplog.records].count(config.NO_STORE) == 1


def test_musegadget_refuses_to_run_as_root_in_its_own_account(service_run, monkeypatch, capsys, tmp_path):
    cli, tokens, _ = service_run
    monkeypatch.delenv(config.STATE_DIR_ENV, raising=False)
    monkeypatch.setattr(cli.os, "geteuid", lambda: 0)
    assert cli.main(["run"]) == 1 and tokens == []
    assert "without sudo" in capsys.readouterr().err
    # Nor does a state directory of root's make root the account Muse's commands run as.
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    monkeypatch.setenv("MUSEGADGET_RUN_AS", "nobody")
    assert cli.main(["run"]) == 1 and tokens == []
    assert "never as root" in capsys.readouterr().err


@pytest.mark.skipif(sys.platform != "darwin", reason="macOS paths")
def test_on_a_mac_the_service_socket_fits_a_unix_socket_address_whatever_the_home():
    assert len(os.fsencode(config.DEFAULT_SOCKET)) < 104 and not str(config.DEFAULT_SOCKET).startswith(str(Path.home()))


def test_writers_saving_one_file_at_once_each_land_whole(tmp_path):
    # Two processes starting at once (the installer's service and its pairing) both save; each save is atomic.
    import threading

    errors, records = [], [{"writer": n, "pad": "x" * 4096} for n in range(4)]
    start = threading.Barrier(len(records))

    def writer(record):
        try:
            start.wait()
            for _ in range(200):
                config.save_json("shared.json", record, tmp_path)
        except Exception as exc:  # noqa: BLE001
            errors.append(exc)
    threads = [threading.Thread(target=writer, args=(r,)) for r in records]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    assert errors == []
    assert config.load_json("shared.json", tmp_path) in records
    assert sorted(p.name for p in tmp_path.iterdir() if p.name.endswith(".tmp")) == []
    config.save_json("n" * 245 + ".json", {"x": 1}, tmp_path)   # a copy's name fits whatever the file's
    assert config.load_json("n" * 245 + ".json", tmp_path) == {"x": 1}
    (tmp_path / "profiles").mkdir()
    config.save_json("profiles/ui.json", {"y": 2}, tmp_path)   # and goes beside it
    assert config.load_json("profiles/ui.json", tmp_path) == {"y": 2}
    assert sorted(p.name for p in (tmp_path / "profiles").iterdir()) == ["ui.json"]
