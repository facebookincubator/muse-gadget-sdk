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

import importlib
import json
import sys
import threading
import types

import pytest

from musegadget import cli, config
from musegadget import pair as pair_module
from musegadget.pair import PairOutcome, PairResult, SetupWindow, pair


class FakeBleServer:
    # The real one runs its GLib loop until stop(), then tears Bluetooth down
    # over D-Bus, which takes a while; tearing_down runs at that point.
    tearing_down = None

    def __init__(self, name, *, on_write, on_disconnect, on_stop=None):
        self.name = name
        self.on_stop = on_stop
        self.stopped = threading.Event()

    def run(self):
        self.stopped.wait(5)
        if self.on_stop is not None:
            self.on_stop()
        if FakeBleServer.tearing_down is not None:
            FakeBleServer.tearing_down()

    def stop(self):
        self.stopped.set()


class CompletingController:
    def __init__(self, *, transport, on_complete, **kwargs):
        self.on_complete = on_complete
        self.transport = transport
        self.saved = False

    def start(self):
        self.saved = True
        self.on_complete()

    def stop(self):
        return self.saved


class SilentController(CompletingController):
    def start(self):
        self.transport.stop()


class LateController(SilentController):
    """Its token check finishes while Bluetooth is being torn down."""
    last = None

    def __init__(self, **kwargs):
        super().__init__(**kwargs)
        self.closed = False
        LateController.last = self

    def stop(self):
        self.closed = True
        return self.saved

    def check_finishes(self):
        if not self.closed:   # SetupController's commit, fenced by stop()
            self.saved = True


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


def test_nothing_is_saved_while_bluetooth_is_torn_down(state, monkeypatch):
    monkeypatch.setattr(pair_module, "SetupController", LateController)
    monkeypatch.setattr(FakeBleServer, "tearing_down", lambda: LateController.last.check_finishes())
    result = pair(on_open=lambda window: None, force=True, timeout_s=60)
    assert result.outcome is PairOutcome.WINDOW_CLOSED
    assert LateController.last.saved is False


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


def test_setup_closed_before_its_shutdown_delay_leaves_nothing_running(state, monkeypatch):
    # Paired, then the window closed (or Ctrl-C) before the delay that lets the phone read the last status: pair()
    # returns and nothing stops the next setup's server later.
    class PairedThenClosed(CompletingController):
        def start(self):
            super().start()   # saved, then setup completes
            self.transport.stop()

    monkeypatch.setattr(pair_module, "SetupController", PairedThenClosed)
    monkeypatch.setattr(pair_module, "BLE_SHUTDOWN_DELAY_S", 3)
    before = set(threading.enumerate())
    try:
        assert pair(on_open=lambda window: None, timeout_s=60) == PairResult(PairOutcome.PAIRED)
        left = [t for t in set(threading.enumerate()) - before if isinstance(t, threading.Timer)]
        for timer in left:
            timer.join(0.5)
        assert [t for t in left if t.is_alive()] == []
    finally:
        for timer in set(threading.enumerate()) - before:
            if isinstance(timer, threading.Timer):
                timer.cancel()


def _real_ble_server_on_stub_bluez(monkeypatch, *, ready):
    """The real ble_server module over stand-ins for dbus and gi: BlueZ start-up
    (dbus.SystemBus()) waits for ``ready``; returns the module and the calls."""
    calls = []

    class Proxy:
        def GetManagedObjects(self, dbus_interface=None):
            return {"/org/bluez/hci0": {"org.bluez.Adapter1": {}}}

        def __getattr__(self, name):
            return lambda *args, **kwargs: calls.append(name) or "saved"

    class Bus:
        def get_object(self, service, path):
            return Proxy()

        def add_signal_receiver(self, *args, **kwargs):
            pass

    def system_bus():
        assert ready.wait(5)
        return Bus()

    class Loop:
        def __init__(self):
            self.quitting = threading.Event()

        def run(self):
            calls.append("loop.run")
            Controller.last.saved = True   # setup is open: the phone pairs
            self.quitting.wait(0.5)

        def quit(self):
            self.quitting.set()

    passthrough = lambda value=None, *args, **kwargs: value
    service = types.SimpleNamespace(Object=type("Object", (), {"__init__": lambda self, *args: None}),
                                    method=lambda *a, **k: (lambda f: f), signal=lambda *a, **k: (lambda f: f))
    dbus = types.SimpleNamespace(
        SystemBus=system_bus, Interface=lambda obj, iface: obj, service=service,
        String=passthrough, Boolean=passthrough, Array=passthrough, Dictionary=passthrough,
        UInt16=passthrough, Byte=passthrough, ObjectPath=passthrough,
        exceptions=types.SimpleNamespace(DBusException=type("DBusException", (Exception,), {})),
        mainloop=types.SimpleNamespace(glib=types.SimpleNamespace(DBusGMainLoop=lambda **kwargs: None)))
    glib = types.SimpleNamespace(MainLoop=Loop, idle_add=lambda fn, *args: fn(*args),
                                 unix_signal_add=lambda *args: None, timeout_add=lambda *args: None,
                                 PRIORITY_DEFAULT=0)
    for name, module in (("dbus", dbus), ("dbus.exceptions", dbus.exceptions), ("dbus.mainloop", dbus.mainloop),
                         ("dbus.mainloop.glib", dbus.mainloop.glib), ("dbus.service", service),
                         ("gi", types.SimpleNamespace()), ("gi.repository", types.SimpleNamespace(GLib=glib))):
        monkeypatch.setitem(sys.modules, name, module)
    monkeypatch.delitem(sys.modules, "musegadget.ble_server", raising=False)
    return importlib.import_module("musegadget.ble_server"), calls


class Controller(CompletingController):
    last = None

    def __init__(self, **kwargs):
        super().__init__(**kwargs)
        Controller.last = self

    def start(self):
        pass


def test_a_setup_window_that_ends_during_bluetooth_start_up_still_closes_it(state, monkeypatch):
    # The window's timer fires while BlueZ is still starting (a short
    # --timeout): setup never opens, so nothing can be paired or saved after it.
    stop_asked = threading.Event()
    ble_server, calls = _real_ble_server_on_stub_bluez(monkeypatch, ready=stop_asked)
    stop = ble_server.BleServer.stop

    def stop_and_note(self):
        stop(self)
        stop_asked.set()
    monkeypatch.setattr(ble_server.BleServer, "stop", stop_and_note)
    monkeypatch.setattr(pair_module, "SetupController", Controller)
    assert pair(on_open=lambda window: None, timeout_s=0) == PairResult(PairOutcome.WINDOW_CLOSED)
    assert "loop.run" not in calls and Controller.last.saved is False
    assert {"UnregisterAdvertisement", "UnregisterApplication"} <= set(calls)   # Bluetooth is put back
    assert not (state / config.PAIRING_FILE).exists()
