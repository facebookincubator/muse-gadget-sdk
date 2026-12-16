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

import os
import re
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]


class LinkEventsHarnessTest(unittest.TestCase):
    def setUp(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmpdir = Path(tmp.name)
        self.cc = cc
        self.binary = self.compile("link_events_harness")

    def compile(self, name: str, *defines: str) -> Path:
        binary = self.tmpdir / name
        compiled = subprocess.run(
            [
                *self.cc, "-std=c11", "-D_GNU_SOURCE", *defines,
                "-DLINK_FAKE_CUSTOM_HEAP_CAPS=1", "-DLINK_FAKE_CUSTOM_TIMER=1",
                "-Wall", "-Wextra", "-Werror", "-g",
                *sanitizer_flags(),
                "-I", str(ROOT / "tests" / "link_fakes"),
                "-I", str(ROOT / "main"),
                "-I", str(ROOT / "components" / "noise_device_key_auth" / "include"),
                str(ROOT / "tests" / "link_events_harness.c"),
                str(ROOT / "main" / "link_events.c"),
                str(ROOT / "tests" / "link_fakes" / "cJSON.c"),
                "-o", str(binary),
            ],
            text=True, capture_output=True,
        )
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        return binary

    def run_harness(self, *args: str, binary: Path | None = None) -> None:
        env = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
               "UBSAN_OPTIONS": "halt_on_error=1"}
        ran = subprocess.run([str(binary or self.binary), *args], text=True, capture_output=True,
                             env=env)
        self.assertEqual(ran.returncode, 0, f"{args}: " + ran.stdout + ran.stderr)

    def test_connectivity_history_ring(self) -> None:
        self.run_harness()

    def test_history_survives_reboots(self) -> None:
        # Each run is one boot; the fake NVS lives in a file between them.
        nvs = str(self.tmpdir / "nvs.txt")
        for boot in ("boot1", "boot2", "boot3", "boot4"):
            self.run_harness(boot, nvs)

    def test_saved_history_limits(self) -> None:
        nvs = str(self.tmpdir / "nvs.txt")
        self.run_harness("limits", nvs)
        self.run_harness("limits_reload", nvs)

    def test_a_power_cut_at_each_write_keeps_the_order(self) -> None:
        # A save of three events over the oldest slots, cut after 0, 1, 2 or all 3 slot writes.
        for writes in range(4):
            with self.subTest(writes=writes):
                nvs = str(self.tmpdir / f"cut{writes}.txt")
                self.run_harness("cut", nvs, str(writes))
                self.run_harness("cut_reload", nvs, str(writes))

    def test_a_retry_after_a_failed_save_keeps_the_order(self) -> None:
        # The first save fails at its third slot write; the retry, two events later, is cut after 0..16 writes:
        # exactly the newest 16 written come back, none missing, none out of order.
        for writes in (0, 1, 2, 13, 14, 15, 16):
            with self.subTest(writes=writes):
                nvs = str(self.tmpdir / f"retry{writes}.txt")
                self.run_harness("retry", nvs, str(writes))
                self.run_harness("retry_reload", nvs, str(writes))
        # With nothing new before the retry, all 16.
        nvs = str(self.tmpdir / "retry_same.txt")
        self.run_harness("retry_same", nvs)
        self.run_harness("retry_same_reload", nvs)

    def test_a_setting_without_room_gets_the_historys(self) -> None:
        nvs = str(self.tmpdir / "make_room.txt")
        self.run_harness("boot1", nvs)
        self.run_harness("make_room", nvs)
        self.run_harness("make_room_emptied", nvs)
        self.run_harness("make_room_blank")

    def test_a_save_leaves_room_for_a_token_refresh(self) -> None:
        # Six pages (the default partition) and twelve (Muse's): at the reserve a save goes, one entry short it doesn't.
        for mode in ("room6_fits", "room6_short", "room12_fits", "room12_short", "room_lost"):
            with self.subTest(mode=mode):
                self.run_harness(mode)
        # The reserve is sized for the longest token app.c stores.
        app = (ROOT / "main" / "app.c").read_text()
        events = (ROOT / "main" / "link_events.c").read_text()
        token = re.search(r"^#define TOKEN_BUF_BYTES\s+(\d+)", app, re.MULTILINE)
        reserve = re.search(r"^#define STORE_CREDENTIAL_BYTES\s+(\d+)", events, re.MULTILINE)
        self.assertTrue(token and reserve)
        self.assertEqual(token.group(1), reserve.group(1))

    def test_a_store_that_cant_be_read_is_left_alone(self) -> None:
        for mode in ("restore_no_memory", "restore_open_fails"):
            with self.subTest(mode=mode):
                nvs = str(self.tmpdir / f"{mode}.txt")
                self.run_harness("boot1", nvs)
                self.run_harness(mode, nvs)

    def test_a_restart_after_the_session_came_back_saves_nothing(self) -> None:
        self.run_harness("shutdown_after_reconnect")
        self.run_harness("shutdown_after_forget")

    def test_the_history_shares_config_stores_namespace(self) -> None:
        # NVS never deletes a namespace: one of the history's own would keep an entry once the history is erased.
        self.run_harness("shared_ns")
        self.run_harness("shared_ns_forget")
        events = (ROOT / "main" / "link_events.c").read_text()
        config = (ROOT / "main" / "config_store.c").read_text()
        self.assertIn('static const char *NS = "homehub";', config)
        self.assertIn('#define STORE_NAMESPACE "homehub"', events)
        self.assertNotIn("nvs_erase_all", events)

    def test_a_restart_after_five_minutes_offline_saves_the_outage(self) -> None:
        # Past the five minutes since the last tick (a heartbeat can sleep a minute).
        self.run_harness("shutdown_crossed")

    def test_a_ble_only_gadget_keeps_its_history_in_ram(self) -> None:
        # Its loop never ticks the saves: nothing is restored or saved there (its session runs over the phone).
        app = (ROOT / "main" / "app.c").read_text()
        at = app.index("    link_events_restore();")
        gate = app.rindex("#if", 0, at)
        self.assertTrue(app.startswith("#if !CONFIG_MUSE_GADGET_BLE_STANDALONE", gate), app[gate:at])
        self.assertGreater(app.index("#endif", at), app.index("config_store_set_make_room(link_events_make_room);", at))
        self.assertEqual(app.count("link_events_restore();"), 1)

    def test_the_wg1200_saves_to_its_own_partition(self) -> None:
        # Its NVS is muse_nvs, beside WeatherXM's; the stock partition is unmounted after startup.
        wg1200 = self.compile("link_events_harness_wg1200", "-DCONFIG_MUSE_BOARD_WXM_WG1200=1")
        self.run_harness("boot1", str(self.tmpdir / "wg1200.txt"), binary=wg1200)

    def test_an_outage_between_ticks_restarts_the_day_online(self) -> None:
        self.run_harness("blip")

    def test_the_servers_text_stays_in_ram(self) -> None:
        self.run_harness("ram_only")

    def test_a_failed_erase_is_reported(self) -> None:
        self.run_harness("forget_failures")
        nvs = str(self.tmpdir / "nvs.txt")
        self.run_harness("boot1", nvs)
        self.run_harness("forget_no_psram", nvs)


if __name__ == "__main__":
    unittest.main()
