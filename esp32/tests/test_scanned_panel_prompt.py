#!/usr/bin/env python3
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

"""A panel that scans its own frame buffer arms the setup prompt only once a whole scan carried its frame, its scan
count failing to start included: the Waveshare RLCD-4.2's TE probe, and the VSYNC callback of the direct RGB panels
(Waveshare LCD-7, WeatherXM WG1200). The real count_scans() of each board, the real scan hook (muse_board.c) and the
real prompt-frame steps (muse_ui.c's on_prompt_frame), on fake GPIO, esp_lcd and LVGL events."""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"


def _between(text: str, start: str, end: str) -> str:
    a = text.index(start)
    return text[a:text.index(end, a)]


HARNESS = r"""
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_STATE 0x103
static const char *esp_err_to_name(esp_err_t e) { return e == ESP_OK ? "ESP_OK" : "ESP_FAIL"; }
static void log_sink(const char *fmt, ...) { (void)fmt; }
#define ESP_LOGW(tag, ...) log_sink(__VA_ARGS__)
#define ESP_LOGE(tag, ...) log_sink(__VA_ARGS__)
#define TAG "rlcd42"
#define IRAM_ATTR
#define pdMS_TO_TICKS(ms) (ms)
/* GPIO: the TE line, which pulses (te_pulses: at each 10 ms wait) or not; its interrupt service may fail. */
typedef struct { uint64_t pin_bit_mask; int mode, pull_down_en, intr_type; } gpio_config_t;
#define GPIO_MODE_INPUT 1
#define GPIO_PULLDOWN_ENABLE 1
#define GPIO_INTR_POSEDGE 1
static esp_err_t isr_result = ESP_OK;
static void (*te_handler)(void *);
static int te_pulses_per_wait;
static esp_err_t gpio_config(const gpio_config_t *c) { (void)c; return ESP_OK; }
static esp_err_t gpio_install_isr_service(int f) { (void)f; return isr_result; }
static esp_err_t gpio_isr_handler_add(int pin, void (*h)(void *), void *arg) { (void)pin; (void)arg; te_handler = h; return ESP_OK; }
static esp_err_t gpio_isr_handler_remove(int pin) { (void)pin; te_handler = NULL; return ESP_OK; }
static void te_pulse(void) { if (te_handler) te_handler(NULL); }
static void vTaskDelay(int ticks) { (void)ticks; for (int i = 0; i < te_pulses_per_wait; i++) te_pulse(); }
/* muse_board.c (real) */
@BOARD_HOOK@
/* board_waveshare_s3_rlcd42.c (real) */
#define LCD_PIN_TE 6
@TE_PROBE@
@COUNT@
/* muse_ui.c's prompt-frame steps (real), on fake LVGL events. */
typedef enum { LV_EVENT_RENDER_READY = 1, LV_EVENT_REFR_READY, LV_EVENT_FLUSH_WAIT_FINISH } lv_event_code_t;
typedef struct { lv_event_code_t code; } lv_event_t;
static lv_event_code_t lv_event_get_code(lv_event_t *e) { return e->code; }
typedef struct lv_obj lv_obj_t;
static lv_obj_t *s_pair;
static int invalidations;
static void lv_obj_invalidate(lv_obj_t *o) { (void)o; invalidations++; }
static uint32_t muse_display_faults(void) { return 0; }
static int armed;
static void muse_link_prompt_shown(void) { armed++; }
@PROMPT_STATE@
static void prompt_frame_ask(prompt_kind_t kind)
{
    s_prompt_kind = kind;
    s_prompt_frame = PROMPT_FRAME_ASKED;
    s_prompt_faults = muse_display_faults();
}
@ON_PROMPT_FRAME@
static void ev(lv_event_code_t c) { lv_event_t e = { c }; on_prompt_frame(&e); }
/* The setup prompt asked for, its frame rendered and handed over, then refreshes with `pulses` TE pulses before each. */
static void show_prompt(void)
{
    prompt_frame_ask(PROMPT_SETUP);
    ev(LV_EVENT_RENDER_READY);
    ev(LV_EVENT_REFR_READY);
    ev(LV_EVENT_FLUSH_WAIT_FINISH);
}
static void refresh(int pulses) { for (int i = 0; i < pulses; i++) te_pulse(); ev(LV_EVENT_REFR_READY); }
int main(void)
{
    /* The TE line silent through the boot probe: the prompt's frame is in GRAM, but no scan has shown it, so no
     * refresh arms it; once the panel scans (two pulses since the frame), it does. */
    te_pulses_per_wait = 0;
    count_scans();
    show_prompt();
    for (int i = 0; i < 20; i++) refresh(0);
    assert(armed == 0);
    refresh(1);
    assert(armed == 0);
    refresh(1);
    assert(armed == 1);
    printf("PASS a silent TE probe arms no prompt until the panel scans\n");
    return 0;
}
"""

HARNESS_ISR_FAILS = r"""
int main(void)
{
    /* The TE interrupt can't be set up: no scan is ever counted, so the prompt never arms. */
    isr_result = ESP_FAIL;
    count_scans();
    show_prompt();
    for (int i = 0; i < 20; i++) refresh(1);
    assert(armed == 0);
    printf("PASS no TE interrupt arms no prompt\n");
    return 0;
}
"""


RGB_FAKES = r"""
/* esp_lcd's RGB panel: its VSYNC callback, which the board registers (reg_result) and each scan calls. */
typedef struct esp_lcd_panel_t *esp_lcd_panel_handle_t;
typedef struct { int unused; } esp_lcd_rgb_panel_event_data_t;
typedef bool (*vsync_cb_t)(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *, void *);
typedef struct { vsync_cb_t on_vsync; } esp_lcd_rgb_panel_event_callbacks_t;
static esp_lcd_panel_handle_t s_panel;
static esp_err_t reg_result = ESP_OK;
static vsync_cb_t vsync;
static esp_err_t esp_lcd_rgb_panel_register_event_callbacks(esp_lcd_panel_handle_t p,
                                                            const esp_lcd_rgb_panel_event_callbacks_t *cbs, void *ctx)
{
    (void)p; (void)ctx;
    if (reg_result == ESP_OK) vsync = cbs->on_vsync;
    return reg_result;
}
static void te_pulse(void) { esp_lcd_rgb_panel_event_data_t d = {0}; if (vsync) vsync(s_panel, &d, NULL); }
"""

RGB_MAIN = r"""
int main(void)
{
    reg_result = ESP_FAIL;
    count_scans();
    show_prompt();
    for (int i = 0; i < 20; i++) refresh(1);
    assert(armed == 0);
    reg_result = ESP_OK;
    s_prompt_frame = PROMPT_FRAME_NONE;
    count_scans();
    show_prompt();
    refresh(0);
    refresh(1);
    assert(armed == 0);
    refresh(1);
    assert(armed == 1);
    printf("PASS a refused VSYNC count arms no prompt\n");
    return 0;
}
"""


class ScannedPanelPromptTest(unittest.TestCase):
    def setUp(self) -> None:
        self.cc = shlex.split(os.environ.get("CC", "cc"))
        if not self.cc or shutil.which(self.cc[0]) is None:
            self.skipTest("C compiler not available")

    def source(self, main: str | None = None) -> str:
        board = (MUSE / "boards" / "board_waveshare_s3_rlcd42.c").read_text()
        hook = _between((MUSE / "muse_board.c").read_text(), "static uint32_t (*s_display_scans)(void);",
                        "static bool raw_pressed(")
        probe = next(ln for ln in board.splitlines() if ln.startswith("#define TE_PROBE_TRIES"))
        count = _between(board, "static volatile uint32_t s_scans;", "static const uint8_t s_bayer[64]")
        ui = (MUSE / "muse_ui.c").read_text()
        state = _between(ui, "typedef enum {\n    PROMPT_FRAME_NONE,", "/* The update card is armed")
        frame = _between(ui, "static void on_prompt_frame(lv_event_t *e)", "/* This touch went down on Confirm")
        src = (HARNESS.replace("@BOARD_HOOK@", hook).replace("@TE_PROBE@", probe).replace("@COUNT@", count)
               .replace("@PROMPT_STATE@", state).replace("@ON_PROMPT_FRAME@", frame))
        if main is not None:
            src = src[:src.index("int main(void)\n{")] + main
        return src

    def run_c(self, source: str) -> str:
        with tempfile.TemporaryDirectory(prefix="rlcd42-") as d:
            path = Path(d) / "harness.c"
            path.write_text(source)
            binary = Path(d) / "harness"
            r = subprocess.run([*self.cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                                "-Wno-unused-parameter", str(path), "-o", str(binary)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            return r.stdout

    def test_a_direct_rgb_panel_without_its_vsync_count_arms_no_prompt(self) -> None:
        # The same on the boards whose RGB panel counts its scans by VSYNC (LCD-7, WG1200): the callback refused, no
        # prompt arms on LVGL's refreshes alone; registered, it arms two VSYNCs after the frame.
        for name in ("board_waveshare_s3_lcd7.c", "board_wxm_wg1200.c"):
            with self.subTest(board=name):
                board = (MUSE / "boards" / name).read_text()
                count = _between(board, "static volatile uint32_t s_scans;", "static void count_scans(void)")
                body = board[board.index("static void count_scans(void)"):]
                count += body[:body.index("\n}\n") + 3]
                src = self.source(RGB_MAIN)
                start = src.index("/* board_waveshare_s3_rlcd42.c (real) */")
                end = src.index("/* muse_ui.c's prompt-frame steps (real)")
                src = src[:start] + RGB_FAKES + count + "\n" + src[end:]
                gpio = src.index("/* GPIO: the TE line")
                src = src[:gpio] + src[src.index("/* muse_board.c (real) */"):]
                self.assertIn("PASS a refused VSYNC count arms no prompt", self.run_c(src))

    def test_a_failed_scan_probe_arms_no_prompt_until_the_panel_scans(self) -> None:
        self.assertIn("PASS a silent TE probe arms no prompt until the panel scans", self.run_c(self.source()))
        self.assertIn("PASS no TE interrupt arms no prompt", self.run_c(self.source(HARNESS_ISR_FAILS)))


if __name__ == "__main__":
    unittest.main()
