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

import importlib.util
import json
import sys
import threading
import time
import types
from pathlib import Path

import pytest

from musegadget import cli, config
from musegadget import pair as pair_module
from musegadget.pair import PairOutcome, PairResult, SetupWindow, pair


class FakeBleServer:
    def __init__(self, name, *, on_write, on_disconnect):
        self.name = name
        self.stopped = threading.Event()

    def open(self):
        pass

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
    monkeypatch.setattr(pair_module.network, "is_online", lambda timeout=5.0: True)  # no network in tests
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


def test_setup_probes_the_network_before_it_opens_and_never_on_a_request(state, monkeypatch):
    events = []
    monkeypatch.setattr(pair_module.network, "is_online",
                        lambda timeout=5.0: events.append("probe") or True)
    handed = {}

    class NetworkCapturingController(CompletingController):
        def __init__(self, *, network, **kwargs):
            super().__init__(**kwargs)
            handed["network"] = network

    monkeypatch.setattr(pair_module, "SetupController", NetworkCapturingController)
    assert pair(on_open=lambda window: events.append("open"), timeout_s=60).outcome is PairOutcome.PAIRED
    assert events == ["probe", "open"]
    assert handed["network"].cached_online() is True
    assert events == ["probe", "open"]  # answered from that probe


def test_a_slow_first_probe_does_not_hold_setup_back(state, monkeypatch):
    release = threading.Event()
    monkeypatch.setattr(pair_module.network, "is_online", lambda timeout=5.0: release.wait(5))
    monkeypatch.setattr(pair_module, "FIRST_PROBE_WAIT_S", 0.2, raising=False)
    seen = {}

    class NetworkCapturingController(SilentController):
        def __init__(self, *, network, **kwargs):
            super().__init__(**kwargs)
            seen["network"] = network

    def on_open(window):
        seen["opened_after"] = time.monotonic() - start
        seen["online_at_open"] = seen["network"].cached_online()

    monkeypatch.setattr(pair_module, "SetupController", NetworkCapturingController)
    answer = threading.Timer(2.0, release.set)  # the probe answers after 2 s
    answer.start()
    start = time.monotonic()
    try:
        assert pair(on_open=on_open, timeout_s=60).outcome is PairOutcome.WINDOW_CLOSED
    finally:
        release.set()
        answer.cancel()
    assert seen["opened_after"] < 1.0
    assert seen["online_at_open"] is False  # offline until the probe answers


def test_ctrl_c_while_the_first_probe_runs_closes_setup_quietly(state, monkeypatch):
    made = []

    class InterruptedNetwork(pair_module._SystemNetwork):
        def start(self, *args):
            made.append(self)
            super().start(*args)
            raise KeyboardInterrupt  # Ctrl-C while pair() waits for the first answer

    monkeypatch.setattr(pair_module, "_SystemNetwork", InterruptedNetwork)
    monkeypatch.setattr(pair_module, "SetupController", CompletingController)
    opened = []
    try:
        result = pair(on_open=opened.append, timeout_s=60)
    except KeyboardInterrupt:
        pytest.fail("Ctrl-C while the network was probed escaped pair()")
    assert result.outcome is PairOutcome.WINDOW_CLOSED and opened == []
    assert made[0]._stopped.is_set()  # its probe thread stops with setup


def test_bluetooth_that_wont_turn_on_is_reported_without_probing_the_network(state, monkeypatch):
    probes = []
    release = threading.Event()

    def slow_probe(timeout=5.0):
        probes.append(timeout)
        return release.wait(5)

    class BlockedBleServer(FakeBleServer):
        def open(self):
            raise pair_module.BluetoothUnavailable("Bluetooth is turned off (rfkill soft block).")

    monkeypatch.setattr(pair_module.network, "is_online", slow_probe)
    monkeypatch.setitem(sys.modules, "musegadget.ble_server", types.SimpleNamespace(BleServer=BlockedBleServer))
    answer = threading.Timer(2.0, release.set)
    answer.start()
    start = time.monotonic()
    try:
        with pytest.raises(pair_module.BluetoothUnavailable):
            pair(on_open=lambda window: None, timeout_s=60)
    finally:
        release.set()
        answer.cancel()
    assert time.monotonic() - start < 1.0
    assert probes == []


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
            self.on_complete()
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


class DBusException(Exception):
    def __init__(self, name):
        super().__init__(name)
        self.name = name

    def get_dbus_name(self):
        return self.name


class FakeAdapter:
    """One BlueZ adapter: setting Powered raises ``powered_error``; ``le`` is whether it can advertise LE, and
    ``slots`` how many advertisements it has room for (SupportedInstances)."""

    def __init__(self, powered_error=None, powered=False, le=True, slots=4, gone=None):
        self.powered_error, self.powered, self.le, self.slots, self.alias = powered_error, powered, le, slots, None
        self.gone = gone   # unplugged after BlueZ listed it: the error BlueZ answers with

    def interfaces(self):
        ifaces = {"org.bluez.Adapter1": {"Powered": self.powered}, "org.bluez.GattManager1": {}}
        if self.le:
            ifaces["org.bluez.LEAdvertisingManager1"] = {"SupportedInstances": self.slots}
        return ifaces

    def Get(self, interface, key):
        if self.gone:
            raise DBusException(self.gone)
        return key

    def Set(self, interface, key, value):
        if key == "Powered":
            if isinstance(self.powered_error, str):
                raise DBusException(self.powered_error)
            if self.powered_error:
                raise self.powered_error
            self.powered = value
        if key == "Alias" and value != "Alias":   # setup's name, not the one teardown puts back
            self.alias = value

    def __getattr__(self, name):  # (un)registering the GATT app and advertisement
        return lambda *args, **kwargs: None


class FakeBlueZ:
    """The system bus and BlueZ: ``adapters`` are paths whose adapters raise ``powered_error``, or a dict of
    path to FakeAdapter."""

    def __init__(self, adapters, powered_error):
        self.adapters = adapters if isinstance(adapters, dict) else {
            path: FakeAdapter(powered_error) for path in adapters}

    @property
    def powered(self):
        return any(adapter.powered for adapter in self.adapters.values())

    def get_object(self, service, path):
        return self.adapters.get(path, self)

    def GetManagedObjects(self, dbus_interface):
        return {path: adapter.interfaces() for path, adapter in self.adapters.items()}

    def __getattr__(self, name):  # signal receivers
        return lambda *args, **kwargs: None


def pair_over_bluez(state, monkeypatch, rfkill=(), adapters=("/org/bluez/hci0",), powered_error=None):
    """``musegadget pair`` with the real BleServer over a fake system bus, its setup window closing at once.

    ``rfkill`` are fake rfkill switches, each (adapter, type, soft, hard): the adapter (such as hci0) owns
    it, or None for one that belongs to no adapter. Returns the exit code and the bus.
    """
    bus = FakeBlueZ(adapters, powered_error)
    decorator = lambda *args, **kwargs: (lambda f: f)  # noqa: E731
    service = types.SimpleNamespace(Object=type("Object", (), {"__init__": lambda self, *args: None}),
                                    method=decorator, signal=decorator)
    exceptions = types.SimpleNamespace(DBusException=DBusException)
    mainloop = types.SimpleNamespace(glib=types.SimpleNamespace(DBusGMainLoop=lambda **kwargs: None))
    dbus = types.SimpleNamespace(SystemBus=lambda: bus, Interface=lambda obj, interface: obj, Boolean=bool,
                                 String=str, ObjectPath=str, exceptions=exceptions, service=service,
                                 mainloop=mainloop)
    loop = types.SimpleNamespace(run=lambda: None, quit=lambda: None)
    glib = types.SimpleNamespace(MainLoop=lambda: loop, unix_signal_add=lambda *args: None, PRIORITY_DEFAULT=0)
    for name, module in {"dbus": dbus, "dbus.exceptions": exceptions, "dbus.service": service,
                         "dbus.mainloop": mainloop, "dbus.mainloop.glib": mainloop.glib,
                         "gi": types.SimpleNamespace(), "gi.repository": types.SimpleNamespace(GLib=glib)}.items():
        monkeypatch.setitem(sys.modules, name, module)
    spec = importlib.util.spec_from_file_location(
        "musegadget.ble_server", Path(pair_module.__file__).with_name("ble_server.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    monkeypatch.setitem(sys.modules, "musegadget.ble_server", module)
    module.SYSFS_CLASS = state / "class"
    for index, (adapter, kind, soft, hard) in enumerate(rfkill):
        entry = state / "class" / "rfkill" / f"rfkill{index}"
        entry.mkdir(parents=True)
        for name, value in (("type", kind), ("soft", soft), ("hard", hard)):
            (entry / name).write_text(f"{value}\n")
        if adapter:   # as sysfs shows it under its adapter too
            (state / "class" / "bluetooth" / adapter).mkdir(parents=True, exist_ok=True)
            (state / "class" / "bluetooth" / adapter / entry.name).symlink_to(entry)
    monkeypatch.setattr(pair_module, "SetupController", SilentController)
    return cli.main(["pair", "--timeout", "60"]), bus


SOFT_BLOCK = "Bluetooth is turned off (rfkill soft block): run `rfkill unblock bluetooth` as root and pair again.\n"
HARD_BLOCK = "Bluetooth is turned off by a hardware switch (rfkill hard block): turn the switch on and pair again.\n"
NOT_ON = "Bluetooth didn't turn on: check `rfkill list` and `bluetoothctl show`, then pair again.\n"


@pytest.mark.parametrize("rfkill,error,message", [
    ([("hci0", "bluetooth", 1, 0), (None, "bluetooth", 0, 1), (None, "wlan", 0, 0)], "org.bluez.Error.Failed",
     SOFT_BLOCK),
    ([("hci0", "bluetooth", 1, 1)], "org.bluez.Error.Blocked", HARD_BLOCK),
    ([("hci0", "bluetooth", 0, 0), ("hci1", "bluetooth", 1, 0)], "org.bluez.Error.Failed", NOT_ON),
], ids=["soft block", "hard block", "only another radio blocked"])
def test_an_adapter_that_wont_turn_on_says_why_before_setup_opens(state, monkeypatch, capsys, rfkill, error,
                                                                 message):
    assert pair_over_bluez(state, monkeypatch, rfkill, powered_error=error)[0] == 1
    assert capsys.readouterr() == ("", message)


@pytest.mark.parametrize("rfkill,message", [
    ([], "No Bluetooth adapter found; pairing needs Bluetooth LE.\n"),
    ([(None, "bluetooth", 0, 1)], HARD_BLOCK),
], ids=["none", "switched off"])
def test_no_adapter_says_so(state, monkeypatch, capsys, rfkill, message):
    assert pair_over_bluez(state, monkeypatch, rfkill, adapters=())[0] == 1
    assert capsys.readouterr() == ("", message)


def test_an_adapter_that_turns_on_opens_setup_whatever_other_radios_are_blocked(state, monkeypatch, capsys):
    code, bus = pair_over_bluez(state, monkeypatch, [(None, "bluetooth", 0, 1), ("hci1", "bluetooth", 1, 0),
                                                     (None, "wlan", 1, 0)])

    assert bus.powered and code == 1
    output = capsys.readouterr()
    assert output.out.startswith("Setup open for 1 minutes.")
    assert output.err.endswith("Setup window closed without pairing.\n")


@pytest.mark.parametrize("first, second, used", [
    ({"powered_error": "org.bluez.Error.Blocked"}, {}, 1),   # an onboard radio soft-blocked, a USB one working
    ({"powered_error": "org.bluez.Error.Busy"}, {}, 1),      # one still changing power
    ({"le": False}, {}, 1),                                  # a radio that can't advertise LE
    ({}, {"powered": True}, 0),                              # BlueZ's order, as main, even with the other on
    ({}, {"powered": True, "slots": 0}, 0),                  # on, but its advertising slots are all taken
    ({"gone": "org.freedesktop.DBus.Error.UnknownObject"}, {}, 1),   # unplugged once listed
    ({"gone": "org.freedesktop.DBus.Error.UnknownMethod"}, {}, 1),   # the same, as libdbus names it
], ids=["first blocked", "first busy", "first not LE", "first off second on", "second on but full", "first gone",
        "first gone (libdbus)"])
def test_setup_opens_on_an_adapter_that_can_serve_it(state, monkeypatch, capsys, first, second, used):
    first, second = FakeAdapter(**first), FakeAdapter(**second)
    code, bus = pair_over_bluez(state, monkeypatch, [("hci0", "bluetooth", 1 if first.powered_error else 0, 0)],
                                adapters={"/org/bluez/hci0": first, "/org/bluez/hci1": second})

    assert code == 1 and capsys.readouterr().out.startswith("Setup open for 1 minutes.")
    chosen, other = (first, second) if used == 0 else (second, first)
    assert chosen.powered and chosen.alias and not other.alias
    if used == 1:
        assert not first.powered


def test_setup_opens_on_an_adapter_still_publishing_its_le_manager(state, monkeypatch, capsys):
    attached = FakeAdapter(le=False)   # BlueZ publishes Adapter1 before LEAdvertisingManager1
    code, _ = pair_over_bluez(state, monkeypatch, adapters={"/org/bluez/hci0": attached})

    assert code == 1 and capsys.readouterr().out.startswith("Setup open for 1 minutes.")
    assert attached.powered and attached.alias


def test_setup_prefers_an_adapter_still_starting_to_one_with_no_advertising_slot(state, monkeypatch, capsys):
    starting, full = FakeAdapter(le=False), FakeAdapter(powered=True, slots=0)
    code, _ = pair_over_bluez(state, monkeypatch, adapters={"/org/bluez/hci0": starting, "/org/bluez/hci1": full})

    assert code == 1 and capsys.readouterr().out.startswith("Setup open for 1 minutes.")
    assert starting.powered and starting.alias and not full.alias


def test_with_no_adapter_advertising_yet_setup_takes_them_in_bluez_order(state, monkeypatch, capsys):
    starting, classic = FakeAdapter(le=False), FakeAdapter(le=False, powered=True)   # being on says nothing of LE
    code, _ = pair_over_bluez(state, monkeypatch, adapters={"/org/bluez/hci0": starting, "/org/bluez/hci1": classic})

    assert code == 1 and capsys.readouterr().out.startswith("Setup open for 1 minutes.")
    assert starting.powered and starting.alias and not classic.alias


def test_a_blocked_adapter_doesnt_hide_one_still_starting(state, monkeypatch, capsys):
    starting, blocked = FakeAdapter(le=False), FakeAdapter("org.bluez.Error.Blocked")
    code, _ = pair_over_bluez(state, monkeypatch, [("hci1", "bluetooth", 1, 0)],
                              adapters={"/org/bluez/hci0": starting, "/org/bluez/hci1": blocked})

    assert code == 1 and capsys.readouterr().out.startswith("Setup open for 1 minutes.")
    assert starting.powered and starting.alias


def test_setup_looks_again_when_the_adapters_it_listed_fail(state, monkeypatch, capsys):
    starting = FakeAdapter(le=False)   # hci0 not yet publishing its LE manager
    unplugged = FakeAdapter(powered=True, gone="org.freedesktop.DBus.Error.UnknownObject")
    listings = []
    listing = FakeBlueZ.GetManagedObjects

    def list_again(self, dbus_interface):
        listings.append(dbus_interface)
        if len(listings) > 1:   # by the second listing hci0 has started and hci1 is gone
            starting.le = True
            self.adapters.pop("/org/bluez/hci1", None)
        return listing(self, dbus_interface)

    monkeypatch.setattr(FakeBlueZ, "GetManagedObjects", list_again)
    code, _ = pair_over_bluez(state, monkeypatch, adapters={"/org/bluez/hci0": starting,
                                                            "/org/bluez/hci1": unplugged})

    assert code == 1 and capsys.readouterr().out.startswith("Setup open for 1 minutes.")
    assert starting.powered and starting.alias


def test_a_blocked_adapter_is_reported_rather_than_one_with_no_advertising_slot(state, monkeypatch, capsys):
    full = FakeAdapter(powered=True, slots=0)
    code, _ = pair_over_bluez(state, monkeypatch, [("hci0", "bluetooth", 1, 0)],
                              adapters={"/org/bluez/hci0": FakeAdapter("org.bluez.Error.Blocked"),
                                        "/org/bluez/hci1": full})

    assert code == 1 and capsys.readouterr() == ("", SOFT_BLOCK)
    assert not full.alias


def test_ctrl_c_while_bluetooth_starts_closes_setup_quietly(state, monkeypatch, capsys):
    assert pair_over_bluez(state, monkeypatch, powered_error=KeyboardInterrupt)[0] == 1
    assert capsys.readouterr() == ("", "Setup window closed without pairing.\n")
