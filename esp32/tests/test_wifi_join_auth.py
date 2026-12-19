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

"""Which access point a Wi-Fi join can land on when another shares the name.

Builds the real main/wifi_mgr.c against a fake radio
(tests/wifi_mgr_join_harness.c, tests/wifi_mgr_fakes/) and checks that a join
with a password never takes an open (or WEP) access point named like the
network, that the access point a join pins from the last scan is one of the
kind it can join, that a scan says a network is open only when no access
point under its name asks for a password, that an OWE network joins as OWE,
and that a join whose password doesn't fit its kind reaches no driver.
"""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]


class WifiJoinAuthTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        cls.tmp = tempfile.TemporaryDirectory(prefix="wifi-join-auth-")
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.binary = Path(cls.tmp.name) / "harness"
        built = subprocess.run(
            # GNU C for strnlen, as the firmware; its callbacks' unused parameters are ESP-IDF's.
            [*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Dstrlcpy=fake_strlcpy",
             "-pthread", *sanitizer_flags(),
             # ESP-IDF's default: stations join OWE networks.
             "-DCONFIG_ESP_WIFI_ENABLE_WPA3_OWE_STA=1",
             # A BLE controller that sleeps between events (the S3 boards'): wifi_mgr holds it awake (ble_awake.h).
             "-DCONFIG_BT_CTRL_MODEM_SLEEP_MODE_1=1",
             # The fakes first: they stand in for ESP-IDF's headers of the same names.
             "-I", str(ROOT / "tests" / "wifi_mgr_fakes"),
             "-I", str(ROOT / "main"),
             "-I", str(ROOT / "components" / "network_proxy" / "include"),
             "-I", str(ROOT / "tests" / "link_fakes"),
             str(ROOT / "tests" / "wifi_mgr_join_harness.c"), str(ROOT / "main" / "wifi_mgr.c"),
             "-o", str(cls.binary)],
            capture_output=True, text=True)
        if built.returncode:
            raise AssertionError(built.stdout + built.stderr)

    def run_case(self, case: str) -> None:
        ran = subprocess.run([str(self.binary), case], capture_output=True, text=True)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertIn(f"PASS {case}", ran.stdout)

    def test_a_password_asks_for_wpa2_or_better(self) -> None:
        self.run_case("floor")

    def test_a_short_password_never_joins_an_open_lookalike(self) -> None:
        self.run_case("no_open_lookalike")

    def test_a_secured_join_pins_the_secured_access_point(self) -> None:
        self.run_case("pin_secured")

    def test_an_open_join_pins_the_open_access_point(self) -> None:
        self.run_case("pin_open")

    def test_the_joined_access_point_is_cached_for_its_kind(self) -> None:
        self.run_case("joined_ap_cached_by_kind")

    def test_a_refresh_scan_never_turns_a_secured_network_open(self) -> None:
        self.run_case("merge_keeps_secured")

    def test_open_only_when_no_access_point_asks_for_a_password(self) -> None:
        self.run_case("network_auth")

    def test_an_owe_network_joins_as_owe(self) -> None:
        self.run_case("owe")

    def test_a_wpa3_network_never_joins_a_wpa2_lookalike(self) -> None:
        self.run_case("sae")

    def test_a_network_heard_only_as_wpa3_is_wpa3(self) -> None:
        self.run_case("wpa3_only")

    def test_a_crowded_scan_keeps_the_saved_networks(self) -> None:
        self.run_case("dense")

    def test_heard_and_cached_evidence_merge_by_strength(self) -> None:
        self.run_case("heard_merge")

    def test_a_scan_does_not_depend_on_record_order(self) -> None:
        self.run_case("order")

    def test_a_very_crowded_scan_keeps_the_strongest_and_the_saved(self) -> None:
        self.run_case("deep")

    def test_the_strongest_broadcasters_are_remembered_in_any_order(self) -> None:
        self.run_case("broadcasts_late")

    def test_a_read_that_fails_partway_is_no_scan(self) -> None:
        self.run_case("short_read")

    def test_a_failed_read_leaves_what_the_last_scan_knew(self) -> None:
        self.run_case("short_read_keeps")

    def test_what_an_unheld_record_says_counts(self) -> None:
        self.run_case("unheld_owe")

    def test_what_a_record_past_the_list_says_counts(self) -> None:
        self.run_case("past_the_list")

    def test_every_saved_network_keeps_a_record(self) -> None:
        self.run_case("kept_each")

    def test_what_a_scan_heard_of_every_network_counts(self) -> None:
        self.run_case("many_networks")

    def test_what_was_heard_before_stays_with_a_listed_network(self) -> None:
        self.run_case("history_kept")

    def test_a_scan_whose_count_fails_is_no_scan(self) -> None:
        self.run_case("ap_num_fails")

    def test_records_a_scan_did_not_hold_are_no_word_of_wpa3_alone(self) -> None:
        self.run_case("partial")

    def test_a_saved_network_with_many_access_points_keeps_its_strongest(self) -> None:
        self.run_case("kept_full")

    def test_a_full_cache_makes_room_for_every_saved_network(self) -> None:
        self.run_case("cache_keeps_saved")

    def test_connections_and_time_are_counted_per_network(self) -> None:
        self.run_case("link_stats")

    def test_whether_the_joined_access_point_broadcasts_its_name(self) -> None:
        self.run_case("broadcasts")

    def test_an_owe_lookalike_never_hides_a_secured_access_point(self) -> None:
        self.run_case("owe_shadow")

    def test_a_password_that_doesnt_fit_the_kind_reaches_no_driver(self) -> None:
        self.run_case("kind_mismatch")

    def test_the_network_in_use_and_since_when(self) -> None:
        self.run_case("connected")

    def test_an_answer_is_noted_against_the_connection_it_came_over(self) -> None:
        self.run_case("answered")

    def test_the_scan_list_keeps_every_kind_it_heard(self) -> None:
        self.run_case("cached_kinds")

    def test_a_scan_reads_a_bounded_number_of_records_whatever_the_count(self) -> None:
        self.run_case("records_bound")

    def test_config_changes_from_two_tasks_both_stand(self) -> None:
        self.run_case("cfg_race")

    def test_stopping_retries_never_cuts_a_scan_short(self) -> None:
        self.run_case("scan_through_disconnect")

    def test_a_scan_cut_short_is_no_scan(self) -> None:
        self.run_case("scan_cut_short")

    def test_a_reconnect_waits_for_a_scan(self) -> None:
        self.run_case("reconnect_waits_for_scan")

    def test_wifi_turned_off_during_a_scan_stays_off(self) -> None:
        self.run_case("reconnect_cancelled_during_scan")

    def test_wifi_turned_off_as_a_reconnect_comes_due_stays_off(self) -> None:
        self.run_case("reconnect_cancelled_as_due")

    def test_wifi_turned_off_during_a_reconnect_ends_it(self) -> None:
        self.run_case("reconnect_mid_connect")

    def test_a_stale_reconnect_leaves_a_join_alone(self) -> None:
        self.run_case("reconnect_during_join")

    def test_the_ble_controller_stays_awake_while_wifi_scans_or_joins(self) -> None:
        self.run_case("ble_awake")


if __name__ == "__main__":
    unittest.main()
