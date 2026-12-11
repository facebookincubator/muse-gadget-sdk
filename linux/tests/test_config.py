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
import json
import os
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
    assert config.load_json(config.PAIRING_FILE, tmp_path) == {"access_token": "mine"}
    assert config.load_json("notes.json", tmp_path) is None and config.load_json(config.IDENTITY_FILE, tmp_path) == {}


def test_a_forced_pairing_that_fails_to_save_keeps_the_old_one(tmp_path, monkeypatch):
    # The old pairing is replaced in one step: a write that fails leaves it, never neither.
    _owned(tmp_path)
    config.save_json(config.PAIRING_FILE, {"access_token": "theirs"}, tmp_path)

    def broken(name, data, directory=None):
        raise OSError("disk full")
    monkeypatch.setattr(config, "save_json", broken)
    with pytest.raises(OSError):
        config.save_pairing({"access_token": "mine"}, tmp_path)
    assert config.load_json(config.PAIRING_FILE, tmp_path) == {"access_token": "theirs"}


def _a_pairing() -> dict:
    return {"access_token": "a", "refresh_token": "r", "access_token_saved_at": 1, "node_id": "gadget-000001"}


def test_a_removed_pairing_stays_rejected_when_its_cleanup_is_cut_short(tmp_path, monkeypatch):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    pairing = _a_pairing()
    config.save_json(config.PAIRING_FILE, pairing)
    assert config.mark_rejected(pairing)
    real_unlink = Path.unlink

    def stuck(self, *args, **kwargs):   # the pairing won't go
        if self.name == config.PAIRING_FILE:
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_unlink(self, *args, **kwargs)
    monkeypatch.setattr(Path, "unlink", stuck)
    with pytest.raises(OSError):
        config.forget_owner(pairing=pairing)
    monkeypatch.setattr(Path, "unlink", real_unlink)
    assert config.pairing_state() == (config.REJECTED, pairing)   # as a restart reads it


def test_a_new_pairing_that_fails_to_save_leaves_the_removed_one_rejected(tmp_path, monkeypatch):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    old = _a_pairing()
    config.save_json(config.PAIRING_FILE, old)
    config.mark_rejected(old)
    real_save = config.save_json

    def failing(name, *args, **kwargs):
        if name == config.PAIRING_FILE:
            raise OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))
        return real_save(name, *args, **kwargs)
    monkeypatch.setattr(config, "save_json", failing)
    with pytest.raises(OSError):
        config.save_pairing({**old, "access_token": "new"})
    assert config.pairing_state() == (config.REJECTED, old)
    monkeypatch.setattr(config, "save_json", real_save)
    config.save_pairing({**old, "access_token": "new"})
    assert config.pairing_state() == (config.VALID, {**old, "access_token": "new"})


def test_a_state_directory_this_package_didn_t_make_takes_no_removal_mark(tmp_path, monkeypatch):
    custom = tmp_path / "custom"
    custom.mkdir()
    (custom / config.REJECTED_FILE).write_text("the user's own")
    monkeypatch.setenv(config.STATE_DIR_ENV, str(custom))
    pairing = _a_pairing()
    config.save_json(config.PAIRING_FILE, pairing)
    assert not config.mark_rejected(pairing)
    assert (custom / config.REJECTED_FILE).read_text() == "the user's own"
    assert config.pairing_state() == (config.VALID, pairing)   # nor is that file read as one


def test_a_new_pairing_leaves_a_user_s_rejected_json_in_a_directory_the_package_didn_t_make(tmp_path, monkeypatch):
    custom = tmp_path / "custom"
    custom.mkdir()
    (custom / config.REJECTED_FILE).write_text("the user's own")
    monkeypatch.setenv(config.STATE_DIR_ENV, str(custom))
    config.save_pairing(_a_pairing())
    assert (custom / config.REJECTED_FILE).read_text() == "the user's own"


def test_a_state_directory_whose_ownership_can_t_be_told_takes_nothing_as_certain(tmp_path, monkeypatch):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    pairing = _a_pairing()
    config.save_json(config.PAIRING_FILE, pairing)
    config.mark_rejected(pairing)
    mark = tmp_path / "state" / config.OWNED_MARK_FILE
    real_stat = os.stat

    def eio(path, *args, **kwargs):
        if str(path) == str(mark):
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_stat(path, *args, **kwargs)
    monkeypatch.setattr(config.os, "stat", eio)
    assert config.pairing_state() == (config.UNCLEAR, pairing)   # not taken as valid
    with pytest.raises(OSError):
        config.mark_rejected(pairing)
    with pytest.raises(OSError):
        config.forget_owner(pairing=pairing)
    monkeypatch.setattr(config.os, "stat", real_stat)
    assert config.pairing_state() == (config.REJECTED, pairing)


def test_a_reader_racing_the_cleanup_never_takes_the_removed_pairing_for_valid(tmp_path, monkeypatch):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    pairing = _a_pairing()
    config.save_json(config.PAIRING_FILE, pairing)
    config.mark_rejected(pairing)
    real_load, raced = config.load_json, []

    def racing(name, *args, **kwargs):   # the cleanup runs right after the pairing is read
        result = real_load(name, *args, **kwargs)
        if name == config.PAIRING_FILE and not raced:
            raced.append(True)
            config.forget_owner(pairing=pairing)
        return result
    monkeypatch.setattr(config, "load_json", racing)
    assert config.pairing_state()[0] in (config.REJECTED, config.GONE)
    assert raced


def test_a_pairing_file_that_starts_with_a_byte_order_mark_holds_no_record(tmp_path, monkeypatch):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    config.save_json(config.IDENTITY_FILE, {})
    (tmp_path / "state" / config.PAIRING_FILE).write_bytes(b"\xef\xbb\xbf" + json.dumps(_a_pairing()).encode())
    assert config.pairing_state() == (config.INVALID, None)


def test_a_setup_s_save_that_can_t_read_the_saved_pairing_replaces_nothing(tmp_path, monkeypatch):
    # Setup opened with no pairing; another saved B since; the guard's own
    # read of the pairing fails.
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    b = _a_pairing()
    config.save_json(config.PAIRING_FILE, b)
    config.save_json("b-notes.json", {"kept": True})
    real_bytes, real_text = Path.read_bytes, Path.read_text

    def eio_bytes(self, *args, **kwargs):
        if self.name == config.PAIRING_FILE:
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_bytes(self, *args, **kwargs)

    def eio_text(self, *args, **kwargs):
        if self.name == config.PAIRING_FILE:
            raise OSError(errno.EIO, os.strerror(errno.EIO))
        return real_text(self, *args, **kwargs)
    monkeypatch.setattr(Path, "read_bytes", eio_bytes)
    monkeypatch.setattr(Path, "read_text", eio_text)
    with pytest.raises(config.PairedMeanwhile):
        config.save_pairing({**b, "access_token": "this one"}, replacing=None)
    monkeypatch.setattr(Path, "read_bytes", real_bytes)
    monkeypatch.setattr(Path, "read_text", real_text)
    assert config.load_json(config.PAIRING_FILE) == b and config.load_json("b-notes.json") == {"kept": True}


def test_a_setup_opened_over_a_removed_pairing_saves_once_the_service_removed_it(tmp_path, monkeypatch):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    a = _a_pairing()
    config.save_json(config.PAIRING_FILE, a)
    config.mark_rejected(a)
    assert config.reject(a)   # the service's cleanup, before this setup commits
    config.save_pairing({**a, "access_token": "new"}, replacing=a)
    assert config.pairing_state() == (config.VALID, {**a, "access_token": "new"})


def test_forget_owner_without_blocking_raises_while_the_lock_is_held_elsewhere(tmp_path, monkeypatch):
    import threading

    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    pairing = _a_pairing()
    config.save_json(config.PAIRING_FILE, pairing)
    held, release = threading.Event(), threading.Event()

    def holder():
        with config.owner_lock():
            held.set()
            release.wait(10)
    keeper = threading.Thread(target=holder)
    keeper.start()
    try:
        assert held.wait(10)
        with pytest.raises(BlockingIOError):
            config.forget_owner(blocking=False)
        assert config.load_json(config.PAIRING_FILE) == pairing
    finally:
        release.set()
        keeper.join(10)


def test_a_removal_lasts_through_a_power_loss_in_order(tmp_path, monkeypatch):
    # The mark's rename is synced before the pairing goes, and the pairing's
    # removal before the mark goes.
    import stat as stat_module

    state = tmp_path / "state"
    monkeypatch.setenv(config.STATE_DIR_ENV, str(state))
    pairing = _a_pairing()
    config.save_json(config.PAIRING_FILE, pairing)
    (state / config.OWNED_MARK_FILE).touch()
    events = []
    real_replace, real_fsync, real_unlink = os.replace, os.fsync, Path.unlink

    def replace(src, dst, *args, **kwargs):
        real_replace(src, dst, *args, **kwargs)
        if str(dst).endswith(config.REJECTED_FILE):
            events.append("mark renamed")

    def fsync(fd):
        if stat_module.S_ISDIR(os.fstat(fd).st_mode):
            events.append("directory synced")
        return real_fsync(fd)

    def unlink(self, *args, **kwargs):
        if self.name in (config.PAIRING_FILE, config.REJECTED_FILE):
            events.append(f"{self.name} removed")
        return real_unlink(self, *args, **kwargs)
    monkeypatch.setattr(config.os, "replace", replace)
    monkeypatch.setattr(config.os, "fsync", fsync)
    monkeypatch.setattr(Path, "unlink", unlink)
    assert config.reject(pairing)
    assert events == ["mark renamed", "directory synced", f"{config.PAIRING_FILE} removed", "directory synced",
                      f"{config.REJECTED_FILE} removed"]


def test_a_removal_with_no_room_for_its_mark_still_syncs_the_pairing_s_removal(tmp_path, monkeypatch):
    import stat as stat_module

    state = tmp_path / "state"
    monkeypatch.setenv(config.STATE_DIR_ENV, str(state))
    pairing = _a_pairing()
    config.save_json(config.PAIRING_FILE, pairing)
    (state / config.OWNED_MARK_FILE).touch()
    events = []
    real_save, real_fsync, real_unlink = config.save_json, os.fsync, Path.unlink

    def no_room(name, *args, **kwargs):
        if name == config.REJECTED_FILE:
            raise OSError(errno.ENOSPC, os.strerror(errno.ENOSPC))
        return real_save(name, *args, **kwargs)

    def fsync(fd):
        if stat_module.S_ISDIR(os.fstat(fd).st_mode):
            events.append("directory synced")
        return real_fsync(fd)

    def unlink(self, *args, **kwargs):
        if self.name == config.PAIRING_FILE:
            events.append("pairing removed")
        return real_unlink(self, *args, **kwargs)
    monkeypatch.setattr(config, "save_json", no_room)
    monkeypatch.setattr(config.os, "fsync", fsync)
    monkeypatch.setattr(Path, "unlink", unlink)
    assert config.reject(pairing)
    assert events == ["pairing removed", "directory synced"] and not (state / config.PAIRING_FILE).exists()


def test_the_default_state_directory_is_told_by_identity(tmp_path, monkeypatch):
    # Reached through another path (a bind mount, simulated: a spelling that
    # doesn't resolve to it), it is still the default, and keeps the mark; a
    # failed look at it (EIO) reads as can't tell, never a valid pairing.
    real = tmp_path / "real"
    real.mkdir(mode=0o700)
    (tmp_path / "alias").symlink_to(real)
    monkeypatch.setattr(config, "DEFAULT_STATE_DIR", real)
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "alias"))
    monkeypatch.setattr(Path, "resolve", lambda self, *args, **kwargs: self)   # the alias's spelling stays
    pairing = _a_pairing()
    config.save_json(config.PAIRING_FILE, pairing)
    (real / config.OWNED_MARK_FILE).unlink(missing_ok=True)   # the installer made it: no ownership file
    config.mark_rejected(pairing, real)
    assert config.pairing_state() == (config.REJECTED, pairing)
    real_stat = config.os.stat

    def eio(path, *args, **kwargs):
        if str(path) == str(real):
            raise OSError(5, "Input/output error")
        return real_stat(path, *args, **kwargs)
    monkeypatch.setattr(config.os, "stat", eio)
    assert config.pairing_state()[0] == config.UNCLEAR


def test_a_removal_heard_twice_is_done_the_second_time(tmp_path, monkeypatch):
    # The service's retry while the worker is still on the first: nothing is
    # left, which is not another pairing saved meanwhile.
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "state"))
    pairing = _a_pairing()
    config.save_json(config.PAIRING_FILE, pairing)
    assert config.reject(pairing) is True and config.reject(pairing) is True
