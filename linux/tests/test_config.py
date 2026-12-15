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

import errno
import os
import sys
from pathlib import Path

import pytest

from musegadget import config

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
    import select, subprocess, sys, textwrap
    (tmp_path / config.IDENTITY_FILE).write_text("{}")
    with config.owner_lock(tmp_path):
        child = subprocess.Popen([sys.executable, "-c", textwrap.dedent(f"""
            import sys, time
            sys.path.insert(0, {str(config.__file__.rsplit("/musegadget/", 1)[0])!r})
            from pathlib import Path
            from musegadget import config
            print("ready", flush=True)
            t = time.monotonic()
            with config.owner_lock(Path({str(tmp_path)!r})):
                print(round(time.monotonic() - t, 1))
        """)], stdout=subprocess.PIPE, text=True)
        # Hold the lock from when the child asks for it: starting Python can outlast the hold on a slow board.
        assert select.select([child.stdout], [], [], 10)[0] and child.stdout.readline() == "ready\n"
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
