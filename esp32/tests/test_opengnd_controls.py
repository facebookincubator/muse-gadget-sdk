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

"""The OpenGND S1's volume crown and power-off, from board_opengnd_sku01.c,
compiled on the host against fakes: a turn while locked or asleep changes
nothing, and power-off closes the panel and codecs under the locks their
other users take."""

import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
BOARD = ROOT / "components/muse/boards/board_opengnd_sku01.c"


def function(source: str, name: str) -> str:
    match = re.search(r"^static [\w \*]+?\b" + name + r"\([^;{]*\)\s*\{", source, re.M)
    if not match:
        raise AssertionError(f"{name} not found in {BOARD.name}")
    pos, depth = match.end(), 1
    while depth:
        depth += (source[pos] == "{") - (source[pos] == "}")
        pos += 1
    return source[match.start():pos]


HEADER = r"""
#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_TIMEOUT 0x107
#define ESP_LOGW(tag, ...) ((void)(tag))
typedef int gpio_num_t;
""" + "".join(f"#define GPIO_NUM_{n} {n}\n" for n in range(49)) + r"""
typedef void *i2c_master_bus_handle_t, *i2c_master_dev_handle_t, *esp_lcd_panel_io_handle_t,
             *esp_lcd_panel_handle_t, *pcnt_unit_handle_t, *adc_oneshot_unit_handle_t, *adc_cali_handle_t,
             *TaskHandle_t;
typedef struct { int gpio; bool pressed; } muse_gpio_button_t;
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(l) ((void)(l))
#define portEXIT_CRITICAL(l) ((void)(l))
#define pdMS_TO_TICKS(ms) (ms)
enum { GPIO_MODE_OUTPUT = 2 };
enum { ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON, ESP_EXT1_WAKEUP_ANY_LOW };

/* What happened, in order. */
enum { PA_LOW = 1, BL_LOW, PANEL_OFF, PANEL_OFF_UNLOCKED, AUDIO_REST, RWDT_DISARM, RAIL_CUT, DEEP_SLEEP };
static int g_events[64], g_nevents;
static void event(int e) { assert(g_nevents < 64); g_events[g_nevents++] = e; }
static int at(int e) { for (int i = 0; i < g_nevents; i++) if (g_events[i] == e) return i; return -1; }

static int64_t g_now;
static int64_t esp_timer_get_time(void) { return g_now; }
static bool g_locked, g_asleep;
static bool muse_passcode_locked(void) { return g_locked; }
static bool muse_state_asleep(void) { return g_asleep; }
static int g_volume = 50, g_heard = -1, g_hints, g_pokes, g_saves;
static bool g_speaker_on = true;
static int muse_settings_volume(void) { return g_volume; }
static void muse_settings_set_volume(int v) { g_volume = v; g_saves++; }
static bool muse_settings_speaker_on(void) { return g_speaker_on; }
static void muse_settings_set_speaker_on(bool on) { g_speaker_on = on; g_saves++; }
static void muse_audio_set_volume(int v) { g_heard = v; }
static void muse_state_poke(void) { g_pokes++; }
static void muse_ui_show_volume_hint(int v) { (void)v; g_hints++; }

/* Power-off's steps. */
static bool g_lvgl_free = true, g_lvgl_held;
static esp_err_t esp_lv_adapter_lock(int timeout_ms) {
    (void)timeout_ms;
    if (!g_lvgl_free) return ESP_ERR_TIMEOUT;
    g_lvgl_held = true;
    return ESP_OK;
}
static void set_brightness(int pct) { (void)pct; }
static void gpio_set_direction(int gpio, int mode) { (void)gpio; (void)mode; }
static void gpio_set_level(int gpio, int level) {
    if (gpio == 45 && !level) event(PA_LOW);
    if (gpio == 8 && !level) event(BL_LOW);
}
static int gpio_get_level(int gpio) { (void)gpio; return 1; }   /* no key held */
static void esp_lcd_panel_disp_on_off(esp_lcd_panel_handle_t panel, bool on) {
    (void)panel;
    if (!on) event(g_lvgl_held ? PANEL_OFF : PANEL_OFF_UNLOCKED);
}
static void muse_audio_power(bool on) { if (!on) event(AUDIO_REST); }
static void rwdt_disarm(void) { event(RWDT_DISARM); }
static void vTaskDelay(int ticks) { (void)ticks; }
static void gpio_deep_sleep_hold_dis(void) {}
static void rtc_gpio_hold_dis(int gpio) { (void)gpio; }
static void rtc_gpio_set_level(int gpio, int level) { if (gpio == 7 && !level) event(RAIL_CUT); }
static void gpio_pullup_en(int gpio) { (void)gpio; }
static void gpio_pulldown_dis(int gpio) { (void)gpio; }
static int esp_sleep_disable_ext1_wakeup_io(uint64_t mask) { (void)mask; return 0; }
static void esp_sleep_pd_config(int domain, int option) { (void)domain; (void)option; }
static void esp_sleep_enable_ext1_wakeup_io(uint64_t mask, int mode) { (void)mask; (void)mode; }
static jmp_buf g_slept;
static void esp_deep_sleep_start(void) { event(DEEP_SLEEP); longjmp(g_slept, 1); }
"""

CASES = r"""
/* Awake and unlocked, the crown is heard at once and saved at rest. */
static void crown_unlocked(void) {
    s_detents = 2;
    crown_apply();
    assert(g_heard == 60 && g_hints == 1 && g_pokes == 1 && !g_saves);
    g_now += CROWN_SAVE_US;
    crown_apply();
    assert(g_volume == 60 && g_saves == 1);
}

/* Locked or asleep, a turn changes nothing, now or later, and isn't kept
 * for when it unlocks or wakes. */
static void crown_ignored(bool locked) {
    g_locked = locked;
    g_asleep = !locked;
    s_detents = 3;
    crown_apply();
    g_now += CROWN_SAVE_US;
    crown_apply();
    assert(g_heard == -1 && !g_hints && !g_pokes && !g_saves && g_volume == 50);
    g_locked = g_asleep = false;
    crown_apply();
    g_now += CROWN_SAVE_US;
    crown_apply();
    assert(g_heard == -1 && !g_saves);
}

/* The amp and backlight pins first; the panel off under LVGL's lock; the
 * codecs closed through muse_audio, under its lock; then the watchdog and
 * the rail. */
static void power_off_locks(bool lvgl_free) {
    g_lvgl_free = lvgl_free;
    s_panel = (esp_lcd_panel_handle_t)1;
    if (!setjmp(g_slept)) {
        power_off();
        assert(!"power_off returned");
    }
    assert(at(PA_LOW) == 0 && at(BL_LOW) == 1);
    assert(at(PANEL_OFF_UNLOCKED) < 0);
    if (lvgl_free) assert(at(PANEL_OFF) == 2 && g_lvgl_held);
    else assert(at(PANEL_OFF) < 0);
    assert(at(AUDIO_REST) > at(BL_LOW) && at(AUDIO_REST) < at(RWDT_DISARM));
    assert(at(RWDT_DISARM) < at(RAIL_CUT) && at(RAIL_CUT) < at(DEEP_SLEEP));
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "crown")) crown_unlocked();
    else if (!strcmp(argv[1], "crown_locked")) crown_ignored(true);
    else if (!strcmp(argv[1], "crown_asleep")) crown_ignored(false);
    else if (!strcmp(argv[1], "power_off")) power_off_locks(true);
    else if (!strcmp(argv[1], "power_off_busy")) power_off_locks(false);
    else return 2;
    return 0;
}
"""


class OpenGndControlsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or not shutil.which(cc[0]):
            raise unittest.SkipTest("C compiler unavailable")
        source = BOARD.read_text()
        start = source.index('static const char *TAG = "board_sku01";')
        end = source.index("static portMUX_TYPE s_pwr_lock")
        prelude = source[start:source.index("\n", end) + 1]
        code = HEADER + prelude + "\n".join(function(source, n) for n in ("crown_apply", "display_lock", "power_off"))
        code += CASES
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        out = Path(tmp.name)
        (out / "opengnd.c").write_text(code)
        cls.exe = out / "opengnd"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                        "-Wno-unused-variable", "-Wno-unused-parameter", "-g", *sanitizer_flags(),
                        str(out / "opengnd.c"), "-o", str(cls.exe)], check=True)

    def run_case(self, case):
        result = subprocess.run([str(self.exe), case], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_the_crown_sets_the_volume_when_unlocked(self):
        self.run_case("crown")

    def test_a_turn_while_locked_changes_nothing(self):
        self.run_case("crown_locked")

    def test_a_turn_while_asleep_changes_nothing(self):
        self.run_case("crown_asleep")

    def test_power_off_closes_the_panel_and_codecs_under_their_locks(self):
        self.run_case("power_off")

    def test_power_off_goes_ahead_when_lvgl_is_stuck(self):
        self.run_case("power_off_busy")


if __name__ == "__main__":
    unittest.main()
