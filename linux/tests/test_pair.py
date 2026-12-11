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

import json
import sys
import threading
import types

import pytest

from musegadget import cli, config
from musegadget import pair as pair_module
from musegadget.pair import PairOutcome, PairResult, SetupWindow, pair


class FakeBleServer:
    def __init__(self, name, *, on_write, on_disconnect):
        self.name = name
        self.stopped = threading.Event()

    def run(self):
        self.stopped.wait(5)

    def stop(self):
        self.stopped.set()


class CompletingController:
    def __init__(self, *, transport, on_complete, **kwargs):
        self.on_complete = on_complete
        self.transport = transport

    def start(self):
        self.on_complete()

    def stop(self):
        pass


class SilentController(CompletingController):
    def start(self):
        self.transport.stop()


@pytest.fixture
def state(tmp_path, monkeypatch):
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path))
    monkeypatch.delenv(config.SDK_TOKEN_ENV, raising=False)
    monkeypatch.setitem(sys.modules, "musegadget.ble_server",
                        types.SimpleNamespace(BleServer=FakeBleServer))
    monkeypatch.setattr(pair_module, "BLE_SHUTDOWN_DELAY_S", 0)
    (tmp_path / config.IDENTITY_FILE).write_text(json.dumps({"mac": "02:00:00:ab:cd:ef"}))
    return tmp_path


def test_a_paired_device_is_left_alone_unless_forced(state, monkeypatch, capsys):
    (state / config.PAIRING_FILE).write_text('{"access_token": "kept"}')
    monkeypatch.setattr(pair_module, "SetupController", CompletingController)

    assert cli.main(["pair", "--timeout", "60"]) == 1
    assert capsys.readouterr().err == "Already paired. Run `musegadget unpair` first, or pass --force.\n"
    assert cli.main(["pair", "--force", "--timeout", "60"]) == 0


def test_an_invalid_sdk_token_stops_pairing_before_setup_opens(state, monkeypatch, capsys):
    monkeypatch.setenv(config.SDK_TOKEN_ENV, "not-a-token")
    monkeypatch.setattr(pair_module, "SetupController", CompletingController)

    assert cli.main(["pair", "--timeout", "60"]) == 1
    output = capsys.readouterr()
    assert output.err == "Can't pair: the SDK token is not valid; copy it again from gadgets.muse.ai.\n"
    assert output.out == ""


def test_completed_setup_reports_paired(state, monkeypatch, capsys):
    monkeypatch.setattr(pair_module, "SetupController", CompletingController)

    assert cli.main(["pair", "--timeout", "120"]) == 0
    output = capsys.readouterr()
    assert output.out == ("Setup open for 2 minutes. In the Muse app, add a device\n"
                          "and choose MuseGadgetABCDEF.\nPaired.\n")
    assert output.err == ("No SDK token yet. Get one at gadgets.muse.ai and run "
                          "`bash install.sh --sdk-token mgst_…`; gadgets without one will stop pairing.\n")


def test_a_setup_window_that_closes_unpaired_says_so(state, monkeypatch, capsys):
    monkeypatch.setattr(pair_module, "SetupController", SilentController)

    assert cli.main(["pair", "--timeout", "60"]) == 1
    assert capsys.readouterr().err.endswith("Setup window closed without pairing.\n")


def test_pair_prints_nothing_and_hands_the_setup_window_to_the_caller(state, monkeypatch, capsys):
    monkeypatch.setattr(pair_module, "SetupController", CompletingController)
    windows = []

    assert pair(on_open=windows.append, timeout_s=120) == PairResult(PairOutcome.PAIRED)
    assert windows == [SetupWindow("MuseGadgetABCDEF", 120, has_sdk_token=False)]
    (state / config.PAIRING_FILE).write_text('{"access_token": "kept"}')
    assert pair(on_open=windows.append, timeout_s=120) == PairResult(PairOutcome.ALREADY_PAIRED)
    monkeypatch.setenv(config.SDK_TOKEN_ENV, "not-a-token")
    assert pair(on_open=windows.append, force=True, timeout_s=120) == PairResult(
        PairOutcome.INVALID_SDK_TOKEN,
        sdk_token_problem="the SDK token is not valid; copy it again from gadgets.muse.ai")
    assert len(windows) == 1
    assert capsys.readouterr() == ("", "")


def test_the_pairing_remembers_the_sdk_token_it_presented(state, monkeypatch):
    monkeypatch.setattr(pair_module.muse_api, "fetch_vms_with_status",
                        lambda *args: ([{"vm_id": "vm"}], 200))
    credentials = types.SimpleNamespace(
        access_token="a", refresh_token="r", username="u", noise_host="",
        api_url="https://api.example", api_url_v2="https://api.example")

    pair_module._verify_and_save(credentials, lambda save: save(), "gadget-abcdef", "mgst_AbC1234token")
    assert config.load_json(config.PAIRING_FILE)["sdk_token_hint"] == "mgst_AbC1234"
    pair_module._verify_and_save(credentials, lambda save: save(), "gadget-abcdef")
    assert config.load_json(config.PAIRING_FILE)["sdk_token_hint"] == "none"


@pytest.mark.parametrize("preferred", ["vm-setup", ""])
def test_the_pairing_keeps_the_vm_setup_named(state, monkeypatch, preferred):
    monkeypatch.setattr(pair_module.muse_api, "fetch_vms_with_status",
                        lambda *args: ([{"vm_id": "vm"}], 200))
    credentials = types.SimpleNamespace(**vars(_credentials()), preferred_vm_id=preferred)
    pair_module._verify_and_save(credentials, lambda save: save(), "gadget-abcdef")
    saved = config.load_json(config.PAIRING_FILE)
    assert saved.get("preferred_vm_id") == (preferred or None)
    assert saved["node_id"] == "gadget-abcdef"


class CapturingController(CompletingController):
    """Records what pair() hands the setup controller."""

    seen: dict = {}

    def __init__(self, *, pairing, identity, provision, **kwargs):
        super().__init__(**kwargs)
        CapturingController.seen = {"pairing": pairing, "identity": identity, "provision": provision}


def _credentials(access: str = "a"):
    return types.SimpleNamespace(
        access_token=access, refresh_token="r", username="u", noise_host="",
        api_url="https://api.example", api_url_v2="https://api.example")


def test_a_new_pairing_offers_and_stores_its_node_id(state, monkeypatch):
    # A new pairing offers gadget- + the identity's six hex digits in
    # get_device_info and the transcript, and stores it in the same write as
    # the tokens it was issued for.
    offered = "gadget-abcdef"
    monkeypatch.setattr(pair_module, "SetupController", CapturingController)
    monkeypatch.setattr(pair_module.muse_api, "fetch_vms_with_status",
                        lambda *args: ([{"vm_id": "vm"}], 200))
    assert pair(on_open=lambda window: None, timeout_s=60).outcome is PairOutcome.PAIRED
    seen = CapturingController.seen
    assert seen["identity"].setup_node_id == offered
    seen["provision"](_credentials(), lambda save: save())
    saved = config.load_json(config.PAIRING_FILE)
    assert saved["node_id"] == offered and saved["access_token"] == "a"


def test_pairing_again_replaces_a_homelink_node_id(state, monkeypatch, capsys):
    # A pairing stored with homelink- keeps it until the device is paired
    # again; the new pairing stores the gadget id with its tokens.
    (state / config.PAIRING_FILE).write_text(json.dumps(
        {"access_token": "old", "refresh_token": "r", "node_id": "homelink-abcdef"}))
    assert cli.main(["info"]) == 0
    assert "node id:   homelink-abcdef\n" in capsys.readouterr().out
    monkeypatch.setattr(pair_module.muse_api, "fetch_vms_with_status",
                        lambda *args: ([{"vm_id": "vm"}], 200))
    pair_module._verify_and_save(_credentials("new"), lambda save: save(), "gadget-abcdef")
    assert config.load_json(config.PAIRING_FILE)["node_id"] == "gadget-abcdef"
    assert cli.main(["info"]) == 0
    assert "node id:   gadget-abcdef\n" in capsys.readouterr().out
    assert cli.main(["unpair"]) == 0
    capsys.readouterr()
    assert cli.main(["info"]) == 0
    assert "node id:   gadget-abcdef (when paired)\n" in capsys.readouterr().out


def test_a_pairing_without_a_node_id_is_paired_again(state, capsys):
    # Made before ids were stored: its tokens are another id's, so it isn't
    # used, and info says to pair again.
    (state / config.PAIRING_FILE).write_text(json.dumps({"access_token": "old", "refresh_token": "r"}))
    assert cli.main(["info"]) == 0
    out = capsys.readouterr().out
    assert "node id:   gadget-abcdef (when paired)\n" in out
    assert "paired:    no. Saved pairing has no node id" in out and "musegadget pair --force" in out


def _removed_pairing(state):
    (state / config.OWNED_MARK_FILE).touch()   # a state directory of this package's
    pairing = {"access_token": "a", "refresh_token": "r", "access_token_saved_at": 1, "node_id": "gadget-abcdef"}
    config.save_json(config.PAIRING_FILE, pairing)
    config.mark_rejected(pairing)


def test_a_pairing_the_muse_removed_doesn_t_keep_setup_from_opening(state, monkeypatch):
    _removed_pairing(state)
    monkeypatch.setattr(pair_module, "SetupController", CompletingController)
    windows = []
    assert pair(on_open=windows.append, timeout_s=120) == PairResult(PairOutcome.PAIRED)
    assert windows


def test_info_says_a_pairing_the_muse_removed_isn_t_paired(state, capsys):
    _removed_pairing(state)
    assert cli.main(["info"]) == 0
    assert "paired:    no. The Muse removed this device" in capsys.readouterr().out


def test_a_forced_pairing_isn_t_stopped_by_a_removal_mark_that_isn_t_text(state, monkeypatch):
    _removed_pairing(state)
    (state / config.REJECTED_FILE).write_bytes(b"\xff\xfe")
    monkeypatch.setattr(pair_module, "SetupController", CompletingController)
    assert pair(on_open=lambda window: None, force=True, timeout_s=120) == PairResult(PairOutcome.PAIRED)


@pytest.mark.parametrize("saved", ["", '{"access_token": "a"', "[]"])
def test_a_pairing_file_that_holds_no_record_doesn_t_keep_setup_from_opening(state, monkeypatch, saved):
    (state / config.PAIRING_FILE).write_text(saved)   # empty, a partial write, not a record
    monkeypatch.setattr(pair_module, "SetupController", CompletingController)
    assert pair(on_open=lambda window: None, timeout_s=120) == PairResult(PairOutcome.PAIRED)


def test_plain_pair_leaves_a_pairing_whose_removal_mark_can_t_be_read(state, monkeypatch):
    (state / config.OWNED_MARK_FILE).touch()
    pairing = {"access_token": "a", "refresh_token": "r", "access_token_saved_at": 1, "node_id": "gadget-abcdef"}
    config.save_json(config.PAIRING_FILE, pairing)
    config.save_json("owner-notes.json", {"kept": True})
    (state / config.REJECTED_FILE).write_text('{"pairing": "ab')   # can't be read
    monkeypatch.setattr(pair_module, "SetupController", CompletingController)
    assert pair(on_open=lambda window: None, timeout_s=120) == PairResult(PairOutcome.ALREADY_PAIRED)
    assert config.load_json(config.PAIRING_FILE) == pairing
    assert config.load_json("owner-notes.json") == {"kept": True}


def test_plain_pair_leaves_a_pairing_it_couldn_t_read_for_a_moment(state, monkeypatch):
    (state / config.OWNED_MARK_FILE).touch()
    pairing = {"access_token": "a", "refresh_token": "r", "access_token_saved_at": 1, "node_id": "gadget-abcdef"}
    config.save_json(config.PAIRING_FILE, pairing)
    config.save_json("owner-notes.json", {"kept": True})
    real_load, denied = config.load_json, []

    def once_denied(name, *args, **kwargs):   # a transient EACCES
        if name == config.PAIRING_FILE and not denied:
            denied.append(True)
            raise PermissionError(13, "Permission denied")
        return real_load(name, *args, **kwargs)
    monkeypatch.setattr(config, "load_json", once_denied)
    monkeypatch.setattr(pair_module, "SetupController", CompletingController)
    assert pair(on_open=lambda window: None, timeout_s=120) == PairResult(PairOutcome.ALREADY_PAIRED)
    assert config.load_json(config.PAIRING_FILE) == pairing
    assert config.load_json("owner-notes.json") == {"kept": True}


def test_a_pairing_saved_while_setup_is_open_survives_a_plain_pair(state, monkeypatch):
    # Setup opened over a pairing the Muse removed; another setup saves a
    # valid one before this one completes: it stays.
    (state / config.OWNED_MARK_FILE).touch()
    old = {"access_token": "a", "refresh_token": "r", "access_token_saved_at": 1, "node_id": "gadget-abcdef"}
    config.save_json(config.PAIRING_FILE, old)
    config.mark_rejected(old)
    newer = {**old, "access_token": "newer"}
    monkeypatch.setattr(pair_module.muse_api, "fetch_vms_with_status", lambda *args: ([{"vm_id": "vm"}], 200))
    statuses = []

    class ProvisioningController:
        def __init__(self, *, transport, on_complete, provision, **kwargs):
            self.transport, self.provision = transport, provision

        def start(self):
            config.save_pairing(newer)   # the other setup, meanwhile
            try:
                self.provision(_credentials("this one"), lambda save: save())
            except pair_module.ProvisionFailed as err:
                statuses.append(err.status)
            self.transport.stop()

        def stop(self):
            pass
    monkeypatch.setattr(pair_module, "SetupController", ProvisioningController)
    pair(on_open=lambda window: None, timeout_s=120)
    assert statuses == ["error_storage"] and config.load_json(config.PAIRING_FILE) == newer


def test_a_pairing_that_can_t_be_saved_for_an_ownership_error_tells_the_app(state, monkeypatch):
    # The state directory's ownership can't be looked at (EIO): nothing is
    # written, and setup reports a storage error instead of going silent.
    custom = state / "custom"
    custom.mkdir()
    (custom / config.OWNED_MARK_FILE).touch()
    monkeypatch.setenv(config.STATE_DIR_ENV, str(custom))
    real_stat = config.os.stat

    def eio(path, *args, **kwargs):
        if str(path).endswith(config.OWNED_MARK_FILE):
            raise OSError(5, "Input/output error")
        return real_stat(path, *args, **kwargs)
    monkeypatch.setattr(config.os, "stat", eio)
    monkeypatch.setattr(pair_module.muse_api, "fetch_vms_with_status", lambda *args: ([{"vm_id": "vm"}], 200))
    with pytest.raises(pair_module.ProvisionFailed) as failed:
        pair_module._verify_and_save(_credentials("new"), lambda save: save(), "gadget-abcdef")
    assert failed.value.status == "error_storage" and not (custom / config.PAIRING_FILE).exists()


def test_a_forced_pairing_whose_unclear_mark_won_t_go_tells_the_app(state, monkeypatch):
    # The new pairing is saved, but a mark that can't be read stays (EIO
    # removing it): the service won't use the pairing, so the app is told.
    (state / config.OWNED_MARK_FILE).touch()
    (state / config.REJECTED_FILE).write_text("not a mark")
    path_type = type(state)
    real_unlink = path_type.unlink

    def eio(self, *args, **kwargs):
        if self.name == config.REJECTED_FILE:
            raise OSError(5, "Input/output error")
        return real_unlink(self, *args, **kwargs)
    monkeypatch.setattr(path_type, "unlink", eio)
    monkeypatch.setattr(pair_module.muse_api, "fetch_vms_with_status", lambda *args: ([{"vm_id": "vm"}], 200))
    with pytest.raises(pair_module.ProvisionFailed) as failed:
        pair_module._verify_and_save(_credentials("new"), lambda save: save(), "gadget-abcdef")
    assert failed.value.status == "error_storage" and config.pairing_state()[0] == config.UNCLEAR


def test_a_pairing_whose_mark_can_t_be_looked_at_saves_nothing_and_tells_the_app(state, monkeypatch):
    # An EIO looking for the removal mark, before anything is written: the
    # app is told, and nothing is saved (no pairing the service would use).
    (state / config.OWNED_MARK_FILE).touch()
    real_stat = config.os.stat

    def eio(path, *args, **kwargs):
        if str(path).endswith(config.REJECTED_FILE):
            raise OSError(5, "Input/output error")
        return real_stat(path, *args, **kwargs)
    monkeypatch.setattr(config.os, "stat", eio)
    monkeypatch.setattr(pair_module.muse_api, "fetch_vms_with_status", lambda *args: ([{"vm_id": "vm"}], 200))
    with pytest.raises(pair_module.ProvisionFailed) as failed:
        pair_module._verify_and_save(_credentials("new"), lambda save: save(), "gadget-abcdef")
    assert failed.value.status == "error_storage" and not (state / config.PAIRING_FILE).exists()


def test_plain_pair_without_access_to_the_state_says_to_use_sudo(state, monkeypatch, capsys):
    real_load = config.load_json

    def no_access(name, *args, **kwargs):   # the installed root-only state directory, as an ordinary user
        if name == config.PAIRING_FILE:
            raise PermissionError(13, "Permission denied", str(state / name))
        return real_load(name, *args, **kwargs)

    def never_opened(*args, **kwargs):
        raise AssertionError("setup opened")
    monkeypatch.setattr(config, "load_json", no_access)
    monkeypatch.setattr(pair_module, "SetupController", never_opened)
    assert cli.main(["pair", "--timeout", "60"]) == 1
    err = capsys.readouterr().err
    assert "run this with sudo" in err and "Already paired" not in err
