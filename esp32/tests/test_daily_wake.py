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
import re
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

    @staticmethod
    def body(source: str, signature: str) -> str:
        """The body of the function `signature` opens, to its closing brace."""
        start = source.index(signature)
        return source[start:source.index("\n}\n", start)]

    def test_hooks(self) -> None:
        app = (MAIN / "app.c").read_text()
        dw = (MAIN / "daily_wake.c").read_text()
        epd = (MAIN / "epaper_status.c").read_text()
        fetch = (MAIN / "image_fetch.c").read_text()
        for call in ("daily_wake_boot()", "daily_wake_start()"):
            self.assertIn(call, app, call)
        # Every command keeps it up, built-in ones (device.guide) too: the hook
        # is at the common dispatch, before device.health and device.guide.
        ctrl = (MAIN / "noise_control.cpp").read_text()
        self.assertLess(ctrl.index("daily_wake_command()"), ctrl.index('strcmp(command, "device.guide")'))
        # Before a sleep: every claim, any reset still queued, an image on trial.
        blocker = self.body(dw, "static const char *sleep_blocker(void)")
        for call in ("ota_claim(", "led_status_claim_panel(", "app_auth_claim(", "app_discover_claim(",
                     "image_fetch_claim(", "app_reset_pending(", "app_image_rollback_pending("):
            self.assertIn(call, blocker, call)
        # A scan that outlasts its command's minute still sends its reply:
        # the minute restarts before the slot opens to the daily wake's sleep.
        task = self.body(app, "static void discover_task(void *arg)")
        self.assertLess(task.index("daily_wake_command()"), task.index("discover_end()"))
        self.assertLess(task.index("discover_end()"), task.index("noise_ctrl_send_command_result("))
        # The server's Date reaches the daily wake, and the schedule reads only
        # it (and the clock slept with, when a Date had set that:
        # dw_schedule_clock, host-tested): SNTP's clock decides nothing, not
        # the waits, an early sleep, the sleep's length, nor the draw's time.
        self.assertIn("vm_api_on_date(", dw)
        self.assertIn("dw_schedule_clock(server_now(now)", self.body(dw, "static bool schedule_clock(time_t *out)"))
        for name in ("static void daily_wake_task(void *arg)", "void daily_wake_drawn(void)",
                     "void daily_wake_image_gone(void)"):
            self.assertNotIn("clock_known(", self.body(dw, name), name)
            self.assertIn("schedule_clock(&wall)", self.body(dw, name), name)
        # The sleep runs under the lock: it's handed the clock read before it,
        # and takes nothing that takes the lock again (server_now() does).
        sleep = self.body(dw, "static void go_to_sleep(uint8_t why, int64_t sleep_s, time_t wall, bool known)")
        for call in ("clock_known(", "schedule_clock(", "server_now(", "LOCK()"):
            self.assertNotIn(call, sleep, call)
        self.assertIn("LOCK();", self.body(dw, "static time_t server_now(int64_t now)"))
        # A reset that came in after the sleep blocker looked keeps it up: read
        # again once Wi-Fi is down, before the sleep.
        self.assertLess(sleep.index("esp_wifi_stop();"), sleep.index("if (app_reset_pending()) {"))
        self.assertLess(sleep.index("if (app_reset_pending()) {"), sleep.index("esp_deep_sleep_start();"))
        # A broken download's rows over the image open the window's wait again.
        self.assertIn("dw_awake_image_gone(&s_awake, &s_policy, now_ms(), wall, known);",
                      self.body(dw, "void daily_wake_image_gone(void)"))
        # A reset under way keeps the board up as one queued does: a server
        # unpair from its acceptance, a deferred one while it runs, and a
        # boot's unpair until it's done.
        pending = self.body(app, "bool app_reset_pending(void)")
        for flag in ("s_boot_unpair_pending", "s_resets_running"):
            self.assertIn(flag, pending)
        # A server unpair counts as running before anything on its way can wait.
        status = self.body(app, "static void on_ws_control_status(const char *status)")
        self.assertLess(status.index("if (unpaired) note_reset_running(1);"), status.index("ble_server_send_status(status);"))
        ble = self.body(app, "static void on_ble_session_status(const char *status)")
        self.assertLess(ble.index("note_reset_running(1);"), ble.index("xTaskCreate(ws_unpaired_task"))
        unpaired = self.body(app, "static void ws_unpaired_task(void *arg)")
        self.assertLess(unpaired.index("reset_setup_from_control("), unpaired.index("note_reset_running(-1)"))
        deferred = self.body(app, "static void run_deferred_resets(void)")
        self.assertEqual(deferred.count("note_reset_running(1)"), 1)
        self.assertEqual(deferred.count("note_reset_running(-1)"), 2)
        # The status screen over an image: no window counts as having it, and
        # an image under way no longer counts (dw_draw_t, host-tested).
        anim = self.body(epd, "void led_status_show_animation(void)")
        self.assertIn("daily_wake_image_gone()", anim)
        self.assertIn("dw_draw_replaced(", anim)
        self.assertIn("s_shown_for_wake = 0;", anim)   # a finished refresh not yet taken counts no more
        self.assertIn("dw_draw_finish(", self.body(epd, "static bool draw_done(int gray_levels)"))
        # The draw's result is read after its refresh.
        self.assertLess(fetch.index("led_status_draw_done()"), fetch.index("led_status_take_shown(!fail)"))
        # The draw is marked under the panel's lock, with the result's take: a
        # status screen comes before or after the pair, never between.
        take = self.body(epd, "int led_status_take_shown(bool counts)")
        self.assertLess(take.index("xSemaphoreTake(s_lock"), take.index("daily_wake_drawn()"))
        self.assertLess(take.index("daily_wake_drawn()"), take.index("xSemaphoreGive(s_lock)"))
        self.assertNotIn("daily_wake_drawn()", fetch)
        # No sleep while a phone is connected (setup's last replies), and a
        # button's reset counts as under way while it waits for the gate.
        self.assertIn('if (ble_server_has_connection()) return "phone connected";', blocker)
        press = self.body(app, "static void on_button_long_press(void)")
        self.assertLess(press.index("note_reset_running(1);"), press.index("reset_setup_from_control("))
        self.assertLess(press.index("reset_setup_from_control("), press.index("note_reset_running(-1);"))
        # Other e-paper boards build as before: every use of the daily wake's
        # state is behind its flag.
        depth = 0
        for line in epd.splitlines():
            if line.startswith("#if"):
                depth += "CONFIG_HOMEHUB_DAILY_WAKE" in line or depth > 0
            elif line.startswith("#endif") and depth:
                depth -= 1
            elif re.search(r"\b(s_kept_panel|s_shown_for_wake|s_draw)\b", line):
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
        self.assertIn('- board: reterminal-e1002-daily', ci)
        self.assertIn('overlays: ";devices/sdkconfig.reterminal-e1002;devices/sdkconfig.reterminal-e1002-daily"', ci)
        # The plain E1002 profile stays always-on.
        self.assertNotIn("DAILY_WAKE", (ROOT / "devices/sdkconfig.reterminal-e1002").read_text())


if __name__ == "__main__":
    unittest.main()
