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

"""main/ble_server.c, whole, on the host (tests/ble_server_harness.c): the pairing gates on the Link write path,
the encrypted senders' order on the wire, and SAFE mode's identity on the air."""

from __future__ import annotations

import os
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_cjson import cjson_dir, cjson_source  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
LEAKS = "0" if sys.platform == "darwin" else "1"   # Apple's ASan aborts with LeakSanitizer on
# Every ESP-IDF, FreeRTOS and NimBLE header ble_server.c includes is empty here; the harness supplies the API.
IDF_HEADERS = (
    "esp_timer.h", "esp_attr.h", "esp_log.h", "esp_err.h", "sdkconfig.h", "esp_bt.h", "esp_app_desc.h",
    "mbedtls/platform_util.h", "freertos/FreeRTOS.h", "freertos/task.h", "freertos/semphr.h",
    "nimble/nimble_port.h", "nimble/nimble_port_freertos.h", "host/ble_hs.h", "host/ble_store.h", "nvs.h",
    "host/util/util.h", "host/ble_uuid.h", "host/ble_gap.h", "host/ble_gatt.h", "services/gap/ble_svc_gap.h",
    "services/gatt/ble_svc_gatt.h",
)


class BleServerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        tmp = Path(cls.tmp.name)
        for header in IDF_HEADERS:
            path = tmp / header
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()
        flags = sanitizer_flags()
        cls.binary = tmp / "ble-server"
        compiled = subprocess.run([
            *shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-Wno-unused-parameter", "-g", *flags,
            "-I", str(tmp), "-I", str(ROOT / "components/muse_restart/include"),
            "-I", str(ROOT / "components/network_proxy/include"), "-I", str(ROOT / "components/muse"),
            str(ROOT / "tests/ble_server_harness.c"), *cjson_source(cjson_dir()),
            "-o", str(cls.binary), "-pthread", "-lm",
        ], capture_output=True, text=True)
        if compiled.returncode != 0:
            raise AssertionError(compiled.stdout + compiled.stderr)

    def scenario(self, name: str) -> None:
        ran = subprocess.run([str(self.binary), name], capture_output=True, text=True, timeout=60,
                             env={**os.environ, "ASAN_OPTIONS": f"detect_leaks={LEAKS}:abort_on_error=1",
                                  "UBSAN_OPTIONS": "halt_on_error=1"})
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_a_client_finished_counts_only_when_exact(self) -> None:
        # A decrypted pairing_client_finished with any field beside "action" (a client_proof, a duplicate key) is
        # refused: the session ends and the link drops. Only the exact one starts the confirmation, and the hello
        # never does.
        self.scenario("client_finished")

    def test_a_delayed_disconnect_never_drops_a_link_that_came_up_since(self) -> None:
        # A dismissed prompt's drop (app.c, during a takeover's hello) or a failed hello's comes 100-300 ms later: it
        # drops the link it was asked for, never a phone that connected in the meantime.
        self.scenario("delayed_disconnect")

    def test_a_dismissed_takeovers_drop_never_takes_a_phone_that_connected_after_it(self) -> None:
        # A dismiss during a takeover's hello ends that session from its own task and asks for its link's drop 100 ms
        # on. If that link goes and a new phone connects between the session's end and the ask, the new phone keeps
        # its link; the session's own link still drops at 100 ms, and a session already gone drops nothing.
        self.scenario("end_session_vs_replacement")

    def test_a_dismiss_for_a_gone_link_never_takes_over_the_drop_of_the_phone_after_it(self) -> None:
        """A dismiss that read its link just before that link went: a new phone connected meanwhile and its refused
        write has its own drop on the way. The old link's ask drops nothing and leaves that drop as it is: the new
        phone is dropped once, 300 ms after its write."""
        self.scenario("stale_ask_vs_newer_drop")

    def test_malformed_writes_share_one_delayed_disconnect(self) -> None:
        # Each malformed pairing_encrypted is answered and asks for the link's drop 300 ms on: twenty of them on one
        # link start one wait and take one NimBLE event (a pool the controller shares; empty, it asserts), and the
        # link drops once, at the first one's time.
        self.scenario("malformed_burst")

    def test_a_drop_being_posted_as_ble_stops_never_reaches_a_stopped_stack(self) -> None:
        # A delayed disconnect or a pairing session's drop posted from its own task while BLE stops (ble.power off,
        # the post-setup shutdown): it's in the host's queue ahead of the stop and runs there, or it's dropped. No
        # NimBLE event call after the stop, the lock is free, and a drop after the next start comes as before.
        self.scenario("post_vs_shutdown")

    def test_ble_server_takes_its_nimble_events_once_at_start_whatever_asks(self) -> None:
        """NimBLE's NPL events come from one finite pool shared with the host, and an empty pool asserts: ble_server's
        drop and session-end events take their blocks once at the start and give them back at the stop; with the host
        backed up, any number of asks to end a session queue one event, and the newest session ends."""
        self.scenario("npl_budget")

    def test_ota_and_unpair_run_only_encrypted_on_a_confirmed_session(self) -> None:
        # Plaintext ota, device.ota and unpair get error_encryption_required; decrypted ones wait for the press.
        self.scenario("sensitive_gate")

    def test_setup_passes_on_the_vm_the_phone_named(self) -> None:
        # provision_v2's preferred_vm_id reaches the application when it is a VM id, and is dropped otherwise
        # without refusing the setup.
        self.scenario("preferred_vm")

    def test_encrypted_replies_leave_whole_in_counter_order(self) -> None:
        # An encrypted status and an encrypted JSON reply from two tasks at once: neither's record can go out
        # before an earlier counter's, nor between another record's chunks.
        self.scenario("tx_order")

    def test_safe_mode_advertises_as_someone_else(self) -> None:
        # SAFE can't serve Muse: a static random address set before advertising, the SAFE- name, no service
        # UUIDs. Without a random address that works, the public address with the same identity and the Muse GATT
        # refused, never the Muse identity.
        for name in ("normal_identity", "safe_random", "safe_second_random", "safe_public", "safe_no_random",
                     "safe_adv_refused"):
            with self.subTest(scenario=name):
                self.scenario(name)

    def test_safe_on_the_public_address_refuses_link_writes(self) -> None:
        self.scenario("safe_link_write")

    def test_provision_carries_the_networks_kind_as_the_app_names_it(self) -> None:
        self.scenario("provision_auth")

    def test_no_setup_on_a_setup_marker_that_cant_be_read(self) -> None:
        self.scenario("unknown_marker")


if __name__ == "__main__":
    unittest.main()
