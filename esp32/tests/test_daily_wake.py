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

"""The daily wake (CONFIG_HOMEHUB_DAILY_WAKE, main/daily_wake.h): the
schedule and the awake budget on the host, and the hooks the
firmware needs for it."""

from __future__ import annotations

import os
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MAIN = ROOT / "main"


class DailyWakeCore(unittest.TestCase):
    def test_core(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dwake-") as name:
            exe = Path(name) / "a.out"
            cc = shlex.split(os.environ.get("CC", "cc"))
            # localtime_r is POSIX: glibc hides it under -std=c11 without this.
            cmd = [*cc, "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-Wall", "-Wextra", "-Werror", *sanitizer_flags(), "-g",
                   "-I", str(MAIN), str(MAIN / "daily_wake_core.c"), str(ROOT / "tests/daily_wake_harness.c"),
                   "-o", str(exe)]
            r = subprocess.run(cmd, text=True, capture_output=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = subprocess.run([str(exe)], text=True, capture_output=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertEqual(r.stdout.strip(), "ok")


class DailyWakeWiring(unittest.TestCase):
    """The firmware calls the module where the decisions need it."""

    def test_hooks(self) -> None:
        app = (MAIN / "app.c").read_text()
        for call in ("daily_wake_boot()", "daily_wake_start()"):
            self.assertIn(call, app, call)
        # Every command keeps it up, built-in ones (device.guide) too: the hook
        # is at the common dispatch, before device.health and device.guide.
        ctrl = (MAIN / "noise_control.cpp").read_text()
        hook = ctrl.index("daily_wake_command();")
        self.assertLess(hook, ctrl.index('strcmp(command, "device.guide") == 0'))
        # A deep sleep never cuts a device-token refresh short.
        self.assertIn("bool app_auth_claim(void)", app)
        self.assertIn("void app_auth_release(void)", app)
        self.assertIn("bool app_discover_claim(void)", app)
        dw = (MAIN / "daily_wake.c").read_text()
        self.assertIn("app_auth_claim()", dw)
        # A scan that outlasts its command's minute still sends its reply:
        # the minute restarts before the slot opens to the daily wake's sleep.
        task = app[app.index("static void discover_task(void *arg)"):]
        task = task[:task.index("\n}\n")]
        self.assertLess(task.index("daily_wake_command();"), task.index("discover_end();"))
        self.assertLess(task.index("discover_end();"), task.index("noise_ctrl_send_command_result("))
        # A new image's health check holds off the sleep, and so does an OTA
        # state that can't be read: app.c's check, both otadata copies.
        self.assertIn("esp_err_t app_image_rollback_pending(bool *pending)", app)
        self.assertIn("app_image_rollback_pending(&on_trial) != ESP_OK || on_trial", dw)
        # The draw time, as SNTP last dated it (either way), survives the sleep.
        self.assertIn("    s_rtc_last_draw = s_awake.last_draw;", dw)
        self.assertNotIn("if (wall) s_rtc_last_draw", dw)
        # SNTP is shared (device-key auth may own the client): never its callback.
        self.assertNotIn("sync_cb", dw)
        # A failed SNTP start is tried again: started only once it succeeded.
        self.assertIn("static bool sntp_begin(void)", dw)
        self.assertIn("!sntp_begin()", dw)
        begin = dw[dw.index("static bool sntp_begin(void)"):]
        begin = begin[:begin.index("\n}\n")]
        self.assertLess(begin.index("esp_netif_sntp_init"), begin.rindex("s_sntp_started = true"))
        # Every claim is held into the sleep and given back if it's called off.
        for claim in ("ota_claim(OTA_OWNER_WIFI)", "led_status_claim_panel()", "app_discover_claim()",
                      "image_fetch_claim()"):
            self.assertIn(claim, dw)
        epd = (MAIN / "epaper_status.c").read_text()
        self.assertIn("daily_wake_keep_panel()", epd)
        # Only a whole download the panel showed counts as drawn: not the
        # rows of one that broke off (image_fetch.c still shows them).
        self.assertNotIn("daily_wake_drawn", epd)
        # (test_link_image_fetch runs it: a broken transfer, a failed refresh.)
        self.assertIn("int led_status_take_shown(void)", epd)
        fetch = (MAIN / "image_fetch.c").read_text()
        self.assertLess(fetch.index("led_status_draw_done();"), fetch.index("led_status_take_shown()"))
        # A companion's BLE connection to a board still set up keeps the picture.
        # The status screen over the image unmarks the window.
        anim = epd[epd.index("void led_status_show_animation(void)"):]
        self.assertIn("daily_wake_image_gone();", anim[:anim.index("\n}\n")])
        # A pairing confirmation always shows its prompt.
        self.assertIn("(state == LED_STATE_BLE_CONNECTED && !config_setup_complete())", epd)
        self.assertIn("|| state == LED_STATE_PAIRING_CONFIRM_REQUIRED || state == LED_STATE_UNPAIRED;", epd)
        # The drift is measured from the boot's clock, before device-key auth's
        # SNTP can set it; the buttons go through dw_debounce().
        boot = dw[dw.index("void daily_wake_boot(void)"):dw.index("bool daily_wake_keep_panel(void)")]
        self.assertIn("s_rtc_us_at_start = esp_timer_get_time();", boot)
        self.assertNotIn("s_rtc_us_at_start =", dw[dw.index("static bool sntp_begin(void)"):])
        self.assertIn("dw_debounce(&buttons[i]", dw)
        # An open window is never an early wake for the next one.
        self.assertIn("dw_woke_early_for(wall, &s_policy, EARLY_SLACK_S)", dw)
        # A kept picture gives way to the setup screen when the boot unpairs.
        self.assertIn("s_kept_panel = false;", epd)
        self.assertIn("led_status_claim_panel", epd)
        # Other e-paper boards build as before: every use of the kept panel is
        # behind the daily wake's flag.
        depth = 0
        for line in epd.splitlines():
            if line.startswith("#if"):
                depth += "CONFIG_HOMEHUB_DAILY_WAKE" in line or depth > 0
            elif line.startswith("#endif") and depth:
                depth -= 1
            elif "s_kept_panel" in line or "s_shown_for_wake" in line:
                self.assertTrue(depth, line)
        cmake = (MAIN / "CMakeLists.txt").read_text()
        self.assertIn('"daily_wake.c"', cmake)
        self.assertIn('"daily_wake_core.c"', cmake)

    def test_profile(self) -> None:
        overlay = (ROOT / "devices/sdkconfig.reterminal-e1002-daily").read_text()
        self.assertIn("CONFIG_HOMEHUB_DAILY_WAKE=y", overlay)
        guide = overlay.split('CONFIG_MUSE_DEVICE_GUIDE="')[1].split('"')[0]
        self.assertTrue((ROOT / guide).is_file(), guide)
        board = (ROOT / "tools/board.sh").read_text()
        self.assertIn("reterminal-e1002-daily", board)
        # The board tables list it.
        for doc in ("AGENTS.md", "README.md", "devices/README.md"):
            self.assertIn("reterminal-e1002-daily", (ROOT / doc).read_text(), doc)
        # CI builds the profile with both overlays.
        ci = (ROOT.parent / ".github/workflows/esp32.yml").read_text()
        row = '- board: reterminal-e1002-daily'
        self.assertIn('overlays: ";devices/sdkconfig.reterminal-e1002;devices/sdkconfig.reterminal-e1002-daily"', ci)
        # Last in the list, so the other build groups keep their caches.
        boards = ci[:ci.index("          BOARDS\n")]
        self.assertEqual(boards.rindex("- board: "), boards.index(row))
        # The plain E1002 profile stays always-on.
        self.assertNotIn("DAILY_WAKE", (ROOT / "devices/sdkconfig.reterminal-e1002").read_text())


if __name__ == "__main__":
    unittest.main()
