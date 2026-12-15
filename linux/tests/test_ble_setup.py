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
import threading
import time

import pytest

from musegadget import ble_setup
from musegadget import config
from musegadget import pair as pair_module
from musegadget.ble_framing import ChunkAssembler, encode_chunks
from musegadget.ble_setup import ProvisionFailed, SetupController
from musegadget.identity import Identity
from musegadget.pairing import PairingState

import test_pairing
from test_pairing import Mobile

TIMEOUT = "pairing_confirm_timeout"

# A new pairing offers gadget-000001, so the transcript the app checks carries
# it: the gadget vector.
APP = test_pairing.APP_GADGET


def hello(**overrides) -> dict:
    return test_pairing.hello(APP, **overrides)


def client_finished_record() -> dict:
    return test_pairing.client_finished_record(APP)


def make_device():
    return test_pairing.make_device(APP)


class FakeTransport:
    def __init__(self, mtu: int = 185) -> None:
        self._mtu = mtu
        self.messages: list = []
        self.disconnects: list[float] = []
        self._assembler = ChunkAssembler()
        self._lock = threading.Lock()

    def mtu(self) -> int:
        return self._mtu

    def send_packets(self, packets: list[bytes]) -> None:
        with self._lock:
            for packet in packets:
                assert len(packet) <= max(self._mtu - 3, 20)
                message = self._assembler.feed(packet)
                if message is None:
                    continue
                if packet[0] == 0xFE:
                    self.messages.append(json.loads(message))
                else:
                    self.messages.append(message.decode())

    def disconnect(self, delay: float) -> None:
        self.disconnects.append(delay)


class FakeNetwork:
    def __init__(self, online: bool = True) -> None:
        self.online = online

    def is_online(self) -> bool:
        return self.online

    def current_connection_entry(self) -> dict:
        return {"ssid": "HomeNet", "rssi": -40, "secure": False}


IDENTITY = Identity(APP["mac"])


class Harness:
    def __init__(self, online: bool = True, provision=None, mtu: int = 185) -> None:
        self.transport = FakeTransport(mtu)
        self.network = FakeNetwork(online)
        self.clock = test_pairing.FakeClock()
        self.pairing = test_pairing.make_device(APP, clock=self.clock)
        self.timers: list = []   # (seconds, action) the controller scheduled
        self.saved: list = []
        self.completed = threading.Event()

        def default_provision(credentials, commit):
            if not commit(lambda: self.saved.append(credentials) or True):
                raise ProvisionFailed("error_storage")

        self.controller = SetupController(
            pairing=self.pairing,
            identity=IDENTITY,
            version=APP["firmware_version"],
            transport=self.transport,
            network=self.network,
            provision=provision or default_provision,
            on_complete=self.completed.set,
            schedule=lambda seconds, action: self.timers.append((seconds, action)),
        )
        self.mobile = Mobile(APP)

    def wait(self, seconds: float) -> None:
        """Lets ``seconds`` pass: the clock moves on and every timer due by then fires."""
        self.clock.now += seconds
        due, self.timers = self.timers, []
        for when, action in due:
            if when <= seconds:
                action()
            else:
                self.timers.append((when - seconds, action))

    def send(self, obj: dict) -> None:
        self.controller.handle_message(json.dumps(obj).encode())

    def send_encrypted(self, command: dict) -> None:
        self.send(self.mobile.seal(command))

    def pair(self) -> None:
        self.send(hello())
        self.send(client_finished_record())
        self.mobile.tx_counter = 1

    def opened(self) -> list:
        return [self.mobile.open(m) for m in self.transport.messages
                if isinstance(m, dict) and m.get("type") == "pairing_encrypted"]

    def statuses(self) -> list[str]:
        return [m["status"] for m in self.opened() if m.get("type") == "status"]

    def wait_for_status(self, status: str, timeout: float = 2.0) -> None:
        deadline = time.monotonic() + timeout
        while status not in self.statuses():
            assert time.monotonic() < deadline, f"no {status}; got {self.statuses()}"
            time.sleep(0.01)


PROVISION = {
    "action": "provision_v2",
    "ssid": "HomeNet",
    "password": "",
    "access_token": "device-access",
    "refresh_token": "device-refresh",
    "token_type": "device",
    "username": "someone",
    "api_url": "https://hatch-api.meta.ai",
    "api_url_v2": "https://api.muse.ai",
    "noise_host": "hatch.metaaivm.com",
}


def test_device_info_matches_the_pairing_transcript_fields():
    h = Harness()
    h.send({"action": "get_device_info"})
    info = h.transport.messages[-1]
    assert info["type"] == "device_info"
    assert info["node_id"] == APP["node_id"]
    assert info["version"] == APP["firmware_version"]
    assert info["model"] == "hatch_link"
    assert info["pairing_protocol"] == 5
    assert info["pairing_auth"] == "none"
    assert info["pairing_policy"] == "confirm_app"
    assert info["network_ready"] is True


def test_hello_returns_pairing_ready_in_chunks_at_minimum_mtu():
    h = Harness(mtu=23)
    h.send(hello())
    ready = h.transport.messages[-1]
    assert ready["type"] == "pairing_ready"
    assert ready["session_id"] == APP["session_id"]


def test_full_setup_flow():
    h = Harness()
    h.pair()
    assert h.statuses() == ["pairing_confirmed"]

    h.send_encrypted({"action": "wifi_scan"})
    scan = h.opened()[-1]
    assert scan == {"type": "wifi_scan_result",
                    "networks": [{"ssid": "HomeNet", "rssi": -40, "secure": False}]}

    h.send_encrypted(PROVISION)
    h.wait_for_status("auth_ok")
    assert h.statuses() == ["pairing_confirmed", "wifi_connecting", "wifi_connected", "auth_ok"]
    assert h.completed.is_set()
    saved = h.saved[0]
    assert (saved.access_token, saved.refresh_token, saved.username) == (
        "device-access", "device-refresh", "someone")
    assert (saved.api_url, saved.api_url_v2, saved.noise_host) == (
        "https://hatch-api.meta.ai", "https://api.muse.ai", "hatch.metaaivm.com")
    assert h.pairing.state is PairingState.PROVISIONING


def test_setup_and_unpair_leave_no_wifi_behind(tmp_path, monkeypatch):
    """This client stores no Wi-Fi: setup drops the network the app sends (it sets up only when already online), and
    unpairing, which forgets the saved networks on every board that keeps them, leaves no Wi-Fi state of its own."""
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path))
    monkeypatch.setattr(pair_module.muse_api, "fetch_vms_with_status", lambda *args: ([{"vm_id": "vm"}], 200))
    h = Harness(provision=lambda credentials, commit: pair_module._verify_and_save(credentials, commit, APP["node_id"]))
    h.pair()
    h.send_encrypted({**PROVISION, "ssid": "OwnerHomeNet", "password": "owner-wifi-secret"})
    h.wait_for_status("auth_ok")
    assert config.load_json(config.PAIRING_FILE)["access_token"] == "device-access"

    def wifi_left() -> list[str]:
        return [p.name for p in tmp_path.rglob("*")
                if p.is_file() and any(w in p.read_bytes() for w in (b"OwnerHomeNet", b"owner-wifi-secret"))]

    assert wifi_left() == []
    assert config.forget_owner()
    assert config.load_json(config.PAIRING_FILE) is None
    assert wifi_left() == []


def test_setup_commands_need_encryption():
    h = Harness()
    h.send({"action": "wifi_scan"})
    h.send({"action": "provision_v2", **PROVISION})
    assert h.transport.messages == ["error_encryption_required", "error_encryption_required"]


def test_plaintext_is_ignored_once_pairing_starts():
    h = Harness()
    h.send(hello())
    h.send({"action": "wifi_scan"})
    assert len(h.transport.messages) == 1


def test_device_info_is_answered_mid_session_and_a_new_hello_restarts():
    h = Harness()
    h.pair()
    h.send({"action": "get_device_info"})
    assert h.transport.messages[-1]["type"] == "device_info"
    assert h.pairing.confirmed
    h.send(hello())
    assert h.transport.messages[-1]["type"] == "pairing_ready"
    assert h.pairing.state is PairingState.WAIT_CLIENT_FINISHED


def test_bad_hello_gets_a_plaintext_error():
    h = Harness()
    h.send(hello(pairing_policy="confirm_press"))
    assert h.transport.messages == ["error_pairing_invalid_hello"]


def test_decrypt_failure_disconnects_without_a_plaintext_reply():
    h = Harness()
    h.send(hello())
    record = client_finished_record()
    record["counter"] = "1"
    h.send(record)
    assert len(h.transport.messages) == 1  # just pairing_ready
    assert h.transport.disconnects == [0.3]
    assert h.pairing.state is PairingState.IDLE


def test_wrong_first_record_means_the_session_can_never_confirm():
    h = Harness()
    h.send(hello())
    h.send_encrypted({"action": "wifi_scan"})
    assert h.statuses() == ["error_pairing_confirm_required"]
    h.send_encrypted({"action": "pairing_client_finished"})
    assert h.transport.disconnects == [0.3]
    assert h.pairing.state is PairingState.IDLE


@pytest.mark.parametrize(
    "change",
    [
        {"refresh_token": ""},
        {"token_type": "user"},
        {"access_token": None},
        {"password": None},
    ],
)
def test_provision_requires_device_tokens(change):
    h = Harness()
    h.pair()
    h.send_encrypted({**PROVISION, **change})
    assert h.statuses()[-1] == "error_missing_credentials"
    assert h.pairing.state is PairingState.READY


@pytest.mark.parametrize(
    "value, kept",
    [
        ("4e024627-69ec-4c83-a7fa-9ff8b8d73c61", "4e024627-69ec-4c83-a7fa-9ff8b8d73c61"),
        ("x" * 64, "x" * 64),
        (None, ""),
        ("", ""),
        ("vm one", ""),
        ("x" * 65, ""),
        (42, ""),
    ],
)
def test_provision_passes_on_the_vm_the_app_named(value, kept):
    # preferred_vm_id is the VM the Muse app was connected to during setup. It
    # is only a hint: a value that isn't a VM id is dropped, never refused.
    h = Harness()
    h.pair()
    command = dict(PROVISION) if value is None else {**PROVISION, "preferred_vm_id": value}
    h.send_encrypted(command)
    h.wait_for_status("auth_ok")
    assert h.saved[0].preferred_vm_id == kept


def test_the_wifi_scan_answers_at_once_whatever_the_network_probe_would_say():
    h = Harness()

    def probe():
        raise AssertionError("the scan waited on a network probe")

    h.network.is_online = probe
    h.pair()
    h.send_encrypted({"action": "wifi_scan"})
    assert h.opened()[-1] == {"type": "wifi_scan_result", "networks": [{"ssid": "HomeNet", "rssi": -40, "secure": False}]}


def test_offline_device_reports_wifi_failure_and_can_retry(monkeypatch):
    monkeypatch.setattr(ble_setup, "REACH_RETRY_S", 0)
    h = Harness(online=False)
    h.pair()

    h.send_encrypted(PROVISION)
    h.wait_for_status("wifi_failed")
    assert not h.transport.disconnects

    h.network.online = True
    h.send_encrypted(PROVISION)
    h.wait_for_status("auth_ok")


def test_rejected_token_reports_auth_failed_and_disconnects():
    def reject(credentials, commit):
        raise ProvisionFailed("auth_failed")

    h = Harness(provision=reject)
    h.pair()
    h.send_encrypted(PROVISION)
    h.wait_for_status("auth_failed")
    time.sleep(0.7)   # once the app has had the status
    assert h.transport.disconnects == [0]
    assert not h.completed.is_set()


def test_a_failure_after_its_phone_left_hangs_up_on_no_one_else():
    def reject(credentials, commit):
        raise ProvisionFailed("auth_failed")

    h = Harness(provision=reject)
    h.pair()
    h.send_encrypted(PROVISION)
    h.wait_for_status("auth_failed")
    h.controller.on_disconnect()   # that phone left; the next one may connect within the half second
    time.sleep(0.7)
    assert h.transport.disconnects == []


def test_what_a_phone_left_queued_never_reaches_the_next_phone():
    h = Harness()   # its worker isn't running: the command stays queued
    for packet in encode_chunks(json.dumps({"action": "get_device_info"}).encode(), 23):
        h.controller.on_write(packet)
    h.controller.on_disconnect()
    h.controller.stop()
    h.controller._run()   # returns at stop(): nothing left before it
    assert h.transport.messages == []


def test_disconnect_clears_the_session():
    h = Harness()
    h.pair()
    h.controller.on_disconnect()
    assert h.pairing.state is PairingState.IDLE
    h.send({"action": "wifi_scan"})
    assert h.transport.messages[-1] == "error_encryption_required"


def test_writes_are_reassembled_before_dispatch():
    h = Harness()
    h.controller.start()
    try:
        for packet in encode_chunks(json.dumps(hello()).encode(), 23):
            h.controller.on_write(packet)
        deadline = time.monotonic() + 2
        while not h.transport.messages:
            assert time.monotonic() < deadline
            time.sleep(0.01)
    finally:
        h.controller.stop()
    assert h.transport.messages[0]["type"] == "pairing_ready"


def test_provision_refusal_without_session_keys_does_not_deadlock():
    # The session can expire between the dispatcher's confirmed check and
    # mark_provisioning(). The refusal then goes out without keys, and that
    # path of send_status() takes the state lock itself.
    h = Harness()
    h.pair()
    sealed = h.mobile.seal(PROVISION)

    def expire_then_refuse() -> int:
        h.pairing.reset()
        return 0

    h.pairing.mark_provisioning = expire_then_refuse
    worker = threading.Thread(target=h.send, args=(sealed,), daemon=True)
    worker.start()
    worker.join(2.0)
    assert not worker.is_alive(), "provision refusal deadlocked on the state lock"
    assert h.pairing.encrypt_status("probe") is None


def test_a_confirmed_session_with_no_provisioning_in_time_says_so_and_hangs_up():
    h = Harness()
    h.pair()
    h.wait(119)
    assert TIMEOUT not in h.statuses() and not h.transport.disconnects
    h.wait(2)
    assert h.statuses()[-1] == TIMEOUT   # sealed with the session's keys: the phone can read it
    assert h.transport.disconnects == [ble_setup.DISCONNECT_AFTER_TIMEOUT_S]
    h.send_encrypted({"action": "wifi_scan"})   # the keys are gone with the session
    assert h.statuses()[-1] == TIMEOUT


def test_provisioning_in_time_keeps_the_session():
    h = Harness()
    h.pair()
    h.wait(60)
    h.send_encrypted(PROVISION)
    h.wait_for_status("auth_ok")
    h.wait(120)
    assert TIMEOUT not in h.statuses() and not h.transport.disconnects


def test_a_retry_after_a_failed_join_gets_a_window_of_its_own(monkeypatch):
    monkeypatch.setattr(ble_setup, "REACH_RETRY_S", 0)
    h = Harness(online=False)
    h.pair()
    h.send_encrypted(PROVISION)
    h.wait_for_status("wifi_failed")
    h.wait(100)
    failed = h.statuses().count("wifi_failed")
    h.send_encrypted(PROVISION)   # the retry, 100 s on
    deadline = time.monotonic() + 2
    while h.statuses().count("wifi_failed") == failed:
        assert time.monotonic() < deadline
        time.sleep(0.01)
    h.wait(60)   # past the first window, inside the retry's
    assert TIMEOUT not in h.statuses() and not h.transport.disconnects
    h.wait(61)
    assert h.statuses()[-1] == TIMEOUT and h.transport.disconnects == [ble_setup.DISCONNECT_AFTER_TIMEOUT_S]


def test_a_window_the_online_checks_use_up_ends_as_a_timeout(monkeypatch):
    # Each check takes 50 s (addresses that time out): the window runs out before wifi_failed could go.
    monkeypatch.setattr(ble_setup, "REACH_RETRY_S", 0)
    h = Harness()

    def slow_and_offline():
        h.clock.now += 50
        return False

    h.network.is_online = slow_and_offline
    h.pair()
    h.send_encrypted(PROVISION)
    h.wait_for_status(TIMEOUT)
    assert "wifi_failed" not in h.statuses()
    assert h.transport.disconnects == [ble_setup.DISCONNECT_AFTER_TIMEOUT_S]


def test_a_check_that_comes_back_online_after_the_window_ends_as_a_timeout():
    h = Harness()

    def slow_and_online():
        h.clock.now += 121   # past the window
        return True

    h.network.is_online = slow_and_online
    h.pair()
    h.send_encrypted(PROVISION)
    h.wait_for_status(TIMEOUT)
    assert "wifi_connected" not in h.statuses() and h.saved == []
    assert h.transport.disconnects == [ble_setup.DISCONNECT_AFTER_TIMEOUT_S]


def test_a_reply_that_crosses_the_window_still_ends_as_a_timeout():
    # The scan arrives just inside the window; its answer is sealed just outside it.
    h = Harness()
    h.pair()
    h.wait(119.9)
    entry = h.network.current_connection_entry

    def slow_entry():
        h.clock.now += 0.6
        return entry()

    h.network.current_connection_entry = slow_entry
    h.send_encrypted({"action": "wifi_scan"})
    assert not any(m.get("type") == "wifi_scan_result" for m in h.opened())
    h.wait(0.2)   # the watcher, 0.1 s after the deadline
    assert h.statuses()[-1] == TIMEOUT
    assert h.transport.disconnects == [ble_setup.DISCONNECT_AFTER_TIMEOUT_S]


def test_a_message_after_the_window_ends_as_a_timeout_before_the_watcher():
    h = Harness()
    h.pair()
    h.wait(119.95)
    h.clock.now += 0.1   # past the deadline; the watcher hasn't fired yet
    h.send_encrypted({"action": "wifi_scan"})
    assert h.statuses()[-1] == TIMEOUT
    assert h.transport.disconnects == [ble_setup.DISCONNECT_AFTER_TIMEOUT_S]


def test_provisioning_that_runs_past_the_window_ends_as_a_timeout():
    h = None

    def slow_save(credentials, commit):
        h.clock.now += 121   # checking the tokens took past the window
        if not commit(lambda: True):
            raise ProvisionFailed("error_storage")

    h = Harness(provision=slow_save)
    h.pair()
    h.send_encrypted(PROVISION)
    h.wait_for_status(TIMEOUT)
    assert "error_storage" not in h.statuses()
    time.sleep(0.6)   # the provisioning failure's own hang-up would come at 0.5 s
    assert h.transport.disconnects == [ble_setup.DISCONNECT_AFTER_TIMEOUT_S]
