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

    def test_a_delayed_disconnect_closes_only_its_own_link(self) -> None:
        # An error's delayed disconnect closes the link it was asked for. When that link ends first and the phone
        # connects again before the delay is over (NimBLE gives the new link the same handle), the new link stays up.
        self.scenario("stale_delayed_disconnect")

    def test_a_burst_of_rejected_records_is_one_pending_disconnect(self) -> None:
        # 20 rejected records while the host task is busy: one event waits for it (NimBLE's event pool is fixed and
        # asserts when empty), and the link is closed once.
        self.scenario("delayed_disconnect_burst")

    def test_no_delayed_disconnect_is_posted_after_ble_stops(self) -> None:
        # BLE powers off between a delayed disconnect's wait and its post: nothing reaches the host queue after the
        # host has stopped. Back on, a delayed disconnect closes its link again.
        self.scenario("delayed_disconnect_at_shutdown")


if __name__ == "__main__":
    unittest.main()
