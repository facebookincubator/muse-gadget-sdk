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

"""C6 flush ordering regression, without ESP-IDF or any shared dependencies.

Compile actual board flush_done/start/wait functions and registration statements
against deterministic FreeRTOS/LVGL/adapter fakes. The fake caller follows LVGL
9.5's wait_for_flushing and call_flush_cb ordering: test flushing, optionally
wait, set flushing=1, send FLUSH_START, then submit DMA. Adapter OTHER/NONE
completion gives bookkeeping notification and calls lv_display_flush_ready.

This is a single-core scheduling model, not a DMA/panel/hardware test. It
exercises early, delayed, check-to-wait-window, and synchronous completion,
including leftovers across many frames. Removing drain is a negative control.

Run: python3 -m unittest discover -s esp32/tests -p test_muse_c6_flush.py -v
"""

import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

BOARD = Path(__file__).resolve().parents[1] / "components/muse/boards/board_waveshare_c6_18.c"
CC = shlex.split(os.environ.get("CC", "cc"))


def mask_noncode(source):
    # Preserve offsets while excluding braces/semicolons in comments/strings.
    return re.sub(
        r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',
        lambda match: " " * len(match[0]), source, flags=re.S,
    )


def function(source, name):
    masked = mask_noncode(source)
    match = re.search(
        rf"\bstatic\s+[^;{{}}]+?\b{re.escape(name)}\s*\([^;{{}}]*\)\s*\{{", masked,
    )
    if not match:
        raise AssertionError(f"actual board function missing: {name}")
    depth = 1
    for index in range(match.end(), len(masked)):
        depth += (masked[index] == "{") - (masked[index] == "}")
        if depth == 0:
            return source[match.start():index + 1]
    raise AssertionError(f"unclosed actual board function: {name}")


def actual_snippets():
    source = BOARD.read_text()
    callbacks = "\n\n".join(function(source, name) for name in ("flush_done", "flush_start", "flush_wait"))
    start = function(source, "display_start")
    statements = []
    for pattern in (
        r"const\s+esp_lcd_panel_io_callbacks_t\s+cbs\s*=\s*\{[^;]*\}\s*;",
        r"esp_lcd_panel_io_register_event_callbacks\s*\([^;]*\)\s*;",
        r"lv_display_set_flush_wait_cb\s*\([^;]*\)\s*;",
        r"lv_display_add_event_cb\s*\(\s*s_disp\s*,\s*flush_start\s*,[^;]*\)\s*;",
    ):
        matches = list(re.finditer(pattern, start))
        if len(matches) != 1:
            raise AssertionError(f"expected exactly one actual registration: {pattern}")
        match = matches[0]
        if match.end() >= start.index("esp_lv_adapter_start()"):
            raise AssertionError("flush callbacks must register before adapter starts")
        statements.append(match[0])
    return callbacks, "\n".join(statements)


PRELUDE = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define IRAM_ATTR
#define pdFALSE 0
#define pdTRUE 1
#define portMAX_DELAY UINT32_MAX
#define LV_EVENT_FLUSH_START 123
#define pdMS_TO_TICKS(ms) ((uint32_t)(ms))
#define FLUSH_WAIT_MS 1000
#define ESP_LOGE(tag, ...) ((void)(tag))
static const char *TAG = "board";

typedef int BaseType_t;
typedef void *SemaphoreHandle_t;
typedef void *esp_lcd_panel_io_handle_t;
typedef struct { int unused; } esp_lcd_panel_io_event_data_t;
typedef struct { int unused; } lv_event_t;
typedef struct { bool flushing; } lv_display_t;
typedef bool (*done_cb_t)(esp_lcd_panel_io_handle_t, esp_lcd_panel_io_event_data_t *, void *);
typedef struct { done_cb_t on_color_trans_done; } esp_lcd_panel_io_callbacks_t;

static lv_display_t display;
static lv_display_t *s_disp = &display;
static int semaphore_storage;
static SemaphoreHandle_t s_flush_done = &semaphore_storage;
static done_cb_t registered_done;
static void (*registered_wait)(lv_display_t *);
static void (*registered_start)(lv_event_t *);
static int token;
static bool dma_active, waiter, notify_yield, fake_woken;
static unsigned submitted, completed, gives, notifies, blocking_takes, drains, waits, early_skips;
static unsigned display_faults;
static void muse_display_fault(void) { display_faults++; }

static void require(bool condition, const char *why)
{
    if (!condition) { fprintf(stderr, "%s\n", why); exit(1); }
}
static BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t s, BaseType_t *woken)
{
    require(s == s_flush_done && dma_active, "IRQ without current DMA");
    require(token == 0, "current completion collided with stale token");
    dma_active = false;
    completed++;
    gives++;
    token = 1;
    *woken = fake_woken || waiter ? pdTRUE : pdFALSE;
    return pdTRUE;
}
static bool esp_lv_adapter_display_notify_color_trans_done_from_isr(lv_display_t *d)
{
    require(d == s_disp && token == 1 && gives == notifies + 1,
            "semaphore must be given BEFORE adapter clears flushing");
    notifies++;
    d->flushing = false;  /* adapter OTHER/NONE reaches lv_display_flush_ready */
    return notify_yield;
}
static void complete_irq(void)
{
    bool expected = notify_yield || fake_woken || waiter;
    require(registered_done != NULL, "missing actual completion registration");
    require(registered_done(NULL, NULL, NULL) == expected, "wrong ISR yield result");
}
static BaseType_t xSemaphoreTake(SemaphoreHandle_t s, uint32_t ticks)
{
    require(s == s_flush_done, "wrong semaphore");
    if (ticks == 0) {
        /* FLUSH_START must be after old completion and before NEW submission. */
        require(!dma_active, "drain happened during active DMA");
        drains++;
        bool had = token != 0;
        token = 0;
        return had ? pdTRUE : pdFALSE;
    }
    require(ticks == pdMS_TO_TICKS(FLUSH_WAIT_MS), "flush wait must block, bounded by FLUSH_WAIT_MS");
    blocking_takes++;
    if (!token) {
        require(dma_active, "wait lacks either token or pending DMA");
        waiter = true;
        /* Deterministically deliver the pending IRQ while the task is blocked. */
        complete_irq();
        waiter = false;
    }
    /* The assertion that catches the original skipped-wait stale-token bug. */
    require(!dma_active && completed == submitted, "premature DMA release: stale token consumed");
    require(token == 1, "wait woke without completion");
    token = 0;
    return pdTRUE;
}
static void esp_lcd_panel_io_register_event_callbacks(esp_lcd_panel_io_handle_t io,
                                                     const esp_lcd_panel_io_callbacks_t *cbs, void *ctx)
{
    (void)io; (void)ctx;
    registered_done = cbs->on_color_trans_done;
}
static void lv_display_set_flush_wait_cb(lv_display_t *d, void (*cb)(lv_display_t *))
{
    require(d == s_disp, "wait callback attached to wrong display");
    registered_wait = cb;
}
static void lv_display_add_event_cb(lv_display_t *d, void (*cb)(lv_event_t *), int event, void *ctx)
{
    (void)ctx;
    require(d == s_disp && event == LV_EVENT_FLUSH_START, "drain registered for wrong display/event");
    registered_start = cb;
}
'''

POSTLUDE = r'''
static void register_actual_callbacks(void)
{
    esp_lcd_panel_io_handle_t io = NULL;
    /* ACTUAL_REGISTRATIONS */
}

static void wait_for_previous(bool irq_in_check_window)
{
    /* LVGL 9.5 lv_refr.c:1449..1455: predicate checked before wait callback. */
    bool checked_flushing = display.flushing;
    if (irq_in_check_window && checked_flushing) complete_irq();
    if (checked_flushing) {
        waits++;
        registered_wait(s_disp);
        display.flushing = false;
    } else {
        early_skips++;
    }
    require(!dma_active, "LVGL released a still-active buffer");
}

static void trial(unsigned schedule)
{
    require(!dma_active && !display.flushing, "previous transfer not released");
    /* draw_buf_flush: flushing=1; call_flush_cb sends FLUSH_START, then driver
     * flush_cb submits DMA. This reproduces the ordering of pinned LVGL. */
    display.flushing = true;
    registered_start(NULL);
    require(token == 0, "old token survived actual flush_start");
    dma_active = true;
    submitted++;
    notify_yield = (submitted & 1) != 0;
    fake_woken = (submitted & 2) != 0;
    switch (schedule) {
    case 0: /* Early IRQ, before LVGL reaches its next flag check. */
        complete_irq();
        wait_for_previous(false);
        break;
    case 1: /* Delayed IRQ: wait callback blocks and receives current completion. */
        wait_for_previous(false);
        break;
    case 2: /* IRQ between flag check and entry to board's flush_wait. */
        wait_for_previous(true);
        break;
    case 3: /* Completion synchronously before driver's flush_cb returns. */
        complete_irq();
        wait_for_previous(false);
        break;
    default: require(false, "bad schedule");
    }
    require(completed == submitted && gives == notifies, "lost transfer or adapter notification");
}

int main(void)
{
    register_actual_callbacks();
    require(registered_done == flush_done && registered_wait == flush_wait &&
            registered_start == flush_start, "actual board callback registration changed");
    /* All adjacent completion timing pairs, including early completion at end
     * of a frame leaving a token through an arbitrary idle interval. */
    for (unsigned a = 0; a < 4; a++) {
        for (unsigned b = 0; b < 4; b++) {
            trial(a);
            trial(b);
        }
    }
    /* Thousands of strips across simulated frames, with varying IRQ yields. */
    uint32_t rng = 0x9e3779b9;
    for (unsigned frame = 0; frame < 128; frame++) {
        for (unsigned strip = 0; strip < 28; strip++) {
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
            trial(rng & 3);
        }
    }
    require(submitted == 3616 && completed == submitted && gives == submitted && notifies == submitted,
            "incomplete schedule coverage");
    require(drains == submitted && waits && blocking_takes == waits && early_skips,
            "drain/wait/skip branches not covered");
    printf("%u DMA schedules passed: early/delayed/check-window/synchronous; no premature release; give-before-notify and actual callback registration checked\n", submitted);
    return 0;
}
'''


def run(args, **kwargs):
    result = subprocess.run(args, text=True, capture_output=True, **kwargs)
    if result.returncode:
        raise AssertionError(f"command failed: {shlex.join(map(str, args))}\n{result.stdout}{result.stderr}")
    return result


def build(directory, sanitized=False):
    callbacks, registration = actual_snippets()
    directory = Path(directory)
    source = directory / "c6_flush.c"
    source.write_text(PRELUDE + callbacks + POSTLUDE.replace("/* ACTUAL_REGISTRATIONS */", registration))
    exe = directory / "c6_flush"
    flags = ["-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-Werror"]
    if sanitized:
        flags += sanitizer_flags("-fno-sanitize-recover=all")
    run(CC + flags + [str(source), "-o", str(exe)])
    return exe


DRAW_PRELUDE = r'''
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
typedef struct { int unused; } lv_display_t;
typedef struct esp_lcd_panel_t *esp_lcd_panel_handle_t;
typedef struct {
    esp_err_t (*custom_draw_bitmap)(lv_display_t *, esp_lcd_panel_handle_t, int, int, int, int, const void *, void *);
} esp_lv_adapter_draw_bitmap_callbacks_t;
static void require(bool ok, const char *why) {
    if (!ok) { fprintf(stderr, "%s\n", why); exit(1); }
}
#define ESP_LOGE(tag, ...) ((void)(tag))
static const char *TAG = "board";
static unsigned display_faults, draws, flush_readies;
static bool draw_fails, started;
void muse_display_fault(void) { display_faults++; }
static esp_err_t esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t p, int x0, int y0, int x1, int y1, const void *c) {
    (void)p; (void)x0; (void)y0; (void)x1; (void)y1; (void)c;
    draws++;
    return draw_fails ? ESP_FAIL : ESP_OK;
}
static lv_display_t display;
static lv_display_t *s_disp;
static lv_display_t *esp_lv_adapter_register_display(const void *cfg) { (void)cfg; return &display; }
static esp_lv_adapter_draw_bitmap_callbacks_t registered;
static esp_err_t esp_lv_adapter_set_draw_bitmap_callbacks(lv_display_t *d, const esp_lv_adapter_draw_bitmap_callbacks_t *cbs,
                                                         void *ctx) {
    (void)ctx;
    require(d == &display && !started, "draw callbacks set on another display or after the adapter started");
    registered = *cbs;
    return ESP_OK;
}
static esp_err_t esp_lv_adapter_start(void) { started = true; return ESP_OK; }
static esp_err_t esp_lv_adapter_lock(int timeout_ms) { (void)timeout_ms; return ESP_OK; }
'''

DRAW_POSTLUDE = r'''
static void *start(void) {
    (void)TAG;
    /* START */
    return &display;
}
/* esp_lv_adapter 0.6.4's flush with TEAR_AVOID_MODE_NONE (display_bridge_v9_flush_default): the board's draw if it set
 * one, else esp_lcd_panel_draw_bitmap; on an error it tells LVGL the flush is done itself. */
static void adapter_flush(void) {
    esp_err_t err = registered.custom_draw_bitmap
                        ? registered.custom_draw_bitmap(&display, NULL, 0, 0, 8, 8, &display, NULL)
                        : esp_lcd_panel_draw_bitmap(NULL, 0, 0, 8, 8, &display);
    if (err != ESP_OK) flush_readies++;
}
int main(void) {
    (void)s_disp;
    require(start() != NULL, "display_start failed");
    adapter_flush();
    require(draws == 1 && !display_faults && !flush_readies, "a draw that works is no fault");
    draw_fails = true;
    adapter_flush();
    require(draws == 2 && flush_readies == 1, "the adapter finishes a failed flush for LVGL");
    require(display_faults == 1, "a failed draw is not counted as a display fault: the prompt would arm unseen");
    puts("failed draw counted");
    return 0;
}
'''


RGB_PRELUDE = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
typedef int esp_err_t;
#define ESP_OK 0
#define IRAM_ATTR
#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
static const char *TAG = "board";
static const char *esp_err_to_name(esp_err_t e) { (void)e; return "err"; }
static void require(bool ok, const char *why) {
    if (!ok) { fprintf(stderr, "%s\n", why); exit(1); }
}
typedef struct { int unused; } lv_display_t, lv_indev_t;
typedef struct esp_lcd_panel_t *esp_lcd_panel_handle_t;
typedef struct { int unused; } esp_lcd_rgb_panel_event_data_t;
typedef bool (*rgb_cb_t)(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t *, void *);
typedef struct { rgb_cb_t on_vsync, on_color_trans_done, on_frame_buf_complete, on_bounce_empty; }
    esp_lcd_rgb_panel_event_callbacks_t;
/* The RGB panel (esp_lcd_panel_rgb.c): one set of event callbacks, each registration replacing all of them. */
static esp_lcd_rgb_panel_event_callbacks_t panel_cbs;
static int registrations;
static esp_err_t esp_lcd_rgb_panel_register_event_callbacks(esp_lcd_panel_handle_t p,
                                                            const esp_lcd_rgb_panel_event_callbacks_t *cbs, void *ctx) {
    (void)p; (void)ctx;
    panel_cbs = *cbs;
    registrations++;
    return ESP_OK;
}
/* esp_lvgl_adapter 0.6.4: with its IDF callback registration on (the default), registering an RGB display registers
 * its own color-done and frame-buffer callbacks on the panel (display_bridge_v9_register_vsync), no VSYNC one. */
typedef enum { ESP_LV_ADAPTER_PANEL_IF_RGB = 1 } esp_lv_adapter_panel_if_t;
typedef int esp_lv_adapter_rotation_t, esp_lv_adapter_tear_avoid_mode_t;
#define ESP_LV_ADAPTER_ROTATE_0 0
#define ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_RGB 4
typedef struct { int task_core_id, task_priority; } esp_lv_adapter_config_t;
#define ESP_LV_ADAPTER_DEFAULT_CONFIG() {0, 0}
typedef struct {
    esp_lcd_panel_handle_t panel; void *panel_io;
    struct { esp_lv_adapter_panel_if_t interface; esp_lv_adapter_rotation_t rotation; int hor_res, ver_res,
             buffer_height; bool use_psram, require_double_buffer; } profile;
    esp_lv_adapter_tear_avoid_mode_t tear_avoid_mode;
} esp_lv_adapter_display_config_t;
#define LCD_W 800
#define LCD_H 480
#define LCD_DRAW_LINES 40
#define MUSE_UI_CORE 1
#define MUSE_UI_PRIORITY 5
static lv_display_t display;
static bool adapter_registers = true, started;
static int color_dones, buf_completes, frame_dones;
static esp_err_t esp_lv_adapter_init(const esp_lv_adapter_config_t *c) { (void)c; return ESP_OK; }
static esp_err_t esp_lv_adapter_set_default_display_idf_callback_registration_enabled(bool on) {
    adapter_registers = on;
    return ESP_OK;
}
static bool adapter_color_done(esp_lcd_panel_handle_t p, const esp_lcd_rgb_panel_event_data_t *e, void *c) {
    (void)p; (void)e; (void)c; color_dones++; return false;
}
static bool adapter_frame_complete(esp_lcd_panel_handle_t p, const esp_lcd_rgb_panel_event_data_t *e, void *c) {
    (void)p; (void)e; (void)c; buf_completes++; frame_dones++; return false;
}
static lv_display_t *esp_lv_adapter_register_display(const esp_lv_adapter_display_config_t *cfg) {
    require(cfg->profile.interface == ESP_LV_ADAPTER_PANEL_IF_RGB, "an RGB display");
    if (adapter_registers) {
        const esp_lcd_rgb_panel_event_callbacks_t cbs = {.on_color_trans_done = adapter_color_done,
                                                         .on_frame_buf_complete = adapter_frame_complete};
        esp_lcd_rgb_panel_register_event_callbacks(cfg->panel, &cbs, NULL);
    }
    return &display;
}
static esp_err_t esp_lv_adapter_start(void) { started = true; return ESP_OK; }
static bool esp_lv_adapter_display_notify_color_trans_done_from_isr(lv_display_t *d) {
    require(d == &display, "notified for its display"); color_dones++; return false;
}
static bool esp_lv_adapter_display_notify_frame_buf_complete_from_isr(lv_display_t *d) {
    require(d == &display, "notified for its display"); buf_completes++; return false;
}
static bool esp_lv_adapter_display_notify_frame_done_from_isr(lv_display_t *d) {
    require(d == &display, "notified for its display"); frame_dones++; return false;
}
/* muse_board.c */
static uint32_t (*display_scans)(void);
static void muse_display_set_scans(uint32_t (*scans)(void)) { display_scans = scans; }
static esp_lcd_panel_handle_t s_panel = (esp_lcd_panel_handle_t)&display;
"""

RGB_POSTLUDE = r"""
static void *start(void) {
    const esp_lv_adapter_tear_avoid_mode_t tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_DEFAULT_RGB;
    const esp_lv_adapter_rotation_t rotation = ESP_LV_ADAPTER_ROTATE_0;
    esp_err_t err = ESP_OK;
    {
    /* START */
    }
    return &display;
}
int main(void) {
    require(start() != NULL && started, "display_start failed");
    require(display_scans != NULL, "no VSYNC count: a prompt on this direct RGB panel arms before a whole scan showed it");
    require(panel_cbs.on_vsync && panel_cbs.on_color_trans_done && panel_cbs.on_frame_buf_complete,
            "the panel's events aren't all taken");
    uint32_t before = display_scans();
    for (int i = 0; i < 3; i++) panel_cbs.on_vsync(s_panel, NULL, NULL);
    require(display_scans() - before == 3, "a VSYNC isn't a scan counted");
    panel_cbs.on_color_trans_done(s_panel, NULL, NULL);
    panel_cbs.on_frame_buf_complete(s_panel, NULL, NULL);
    require(color_dones == 1 && buf_completes == 1 && frame_dones == 1,
            "the adapter's own handling of the panel's events is lost (its buffer releases)");
    puts("scans counted");
    return 0;
}
"""


class MuseC6FlushTests(unittest.TestCase):

    def test_a_failed_draw_is_a_display_fault(self):
        # Every board here draws through esp_lv_adapter's flush with no tear avoidance, which tells LVGL a flush whose
        # draw failed is done: each board's real display registration, run against the adapter's flush, counts that
        # failure as a display fault, so a prompt in that frame doesn't arm (muse_ui.c).
        helper = (BOARD.parent / "muse_adapter_draw.h").read_text()
        helper = helper[helper.index("static inline"):]
        for name in (
            "board_ai_passport.c",
            "board_aipi.c",
            "board_atk_dnesp32s3_box.c",
            "board_atk_dnesp32s3_box2.c",
            "board_dfrobot_unihiker_k10.c",
            "board_echoear.c",
            "board_fnk0104b.c",
            "board_lilygo_t_embed_cc1101.c",
            "board_m5stack_atoms3.c",
            "board_m5stack_cardputer_adv.c",
            "board_m5stack_stickc_plus2.c",
            "board_m5stack_sticks3.c",
            "board_opengnd_sku01.c",
            "board_seeed_wio_tracker_l2.c",
            "board_seeed_xiao_s3_147.c",
            "board_spotpear_esp32_ai_128.c",
            "board_viewe_smartring_plus.c",
            "board_vn_s3_183.c",
            "board_waveshare_c6_18.c",
            "board_waveshare_p4_lcd35.c",
            "board_waveshare_s3_lcd128.c",
            "board_waveshare_s3_lcd19.c",
            "board_waveshare_s3_lcd_35.c",
        ):
            with self.subTest(board=name):
                source = (BOARD.parent / name).read_text()
                start = function(source, "display_start")
                registration = re.search(r"esp_lv_adapter_register_display\(&(\w+)\);", start)
                self.assertIsNotNone(registration, "no esp_lv_adapter display registration")
                begin = start.rindex("\n", 0, registration.start()) + 1
                # From the registration to the end of the check that follows it, in a block of its own with a stand-in
                # for its config.
                end = start.index("return NULL;", begin) + len("return NULL;")
                closing = re.match(r"\s*}", start[end:])
                end += closing.end() if closing else 0
                snippet = f"{{\nstatic const int {registration.group(1)} = 0;\n{start[begin:end]}\n}}"
                code = DRAW_PRELUDE + helper + DRAW_POSTLUDE.replace("/* START */", snippet)
                with tempfile.TemporaryDirectory(prefix="muse-adapter-draw-") as directory:
                    src = Path(directory) / "draw.c"
                    exe = Path(directory) / "draw"
                    src.write_text(code)
                    run(CC + ["-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                              str(src), "-o", str(exe)])
                    result = subprocess.run([str(exe)], text=True, capture_output=True, timeout=30)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_a_direct_rgb_panel_counts_its_scans(self):
        # The CrowPanel Advance 4.3 draws through esp_lv_adapter into the frames its RGB panel scans: its real event
        # callbacks and display registration count a scan per VSYNC (muse_display_set_scans), so a prompt arms only
        # once a whole scan carried its frame (muse_ui.c), and keep the adapter's own handling of the panel's events,
        # since a panel takes one set of callbacks.
        source = (BOARD.parent / "board_crowpanel_advance_43.c").read_text()
        events = ""
        if "/* The panel's events." in source:
            events = source[source.index("/* The panel's events."):source.index("static lv_display_t *display_start(")]
        start = function(source, "display_start")
        begin = start.index("    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();")
        end = start.index("    if ((err = esp_lv_adapter_start()) != ESP_OK) {", begin)
        end = start.index("}", end) + 1
        code = RGB_PRELUDE + events + RGB_POSTLUDE.replace("/* START */", start[begin:end])
        with tempfile.TemporaryDirectory(prefix="muse-rgb-scans-") as directory:
            src = Path(directory) / "scans.c"
            exe = Path(directory) / "scans"
            src.write_text(code)
            run(CC + ["-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-variable",
                      str(src), "-o", str(exe)])
            result = subprocess.run([str(exe)], text=True, capture_output=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_actual_brightness_calls_use_recursive_adapter_lock(self):
        prelude = r'''
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#define ESP_OK 0
static int depth, calls, locks, unlocks, value;
static bool fail_lock;
static void require(bool ok, const char *why) {
    if (!ok) { fprintf(stderr, "%s\n", why); exit(1); }
}
int esp_lv_adapter_lock(int timeout) {
    require(timeout == -1, "wrong adapter lock timeout");
    locks++;
    if (fail_lock) return 1;
    depth++;
    return ESP_OK;
}
void esp_lv_adapter_unlock(void) {
    require(depth > 0, "unlock without ownership");
    depth--;
    unlocks++;
}
int bsp_display_brightness_set(int pct) {
    require(depth > 0, "QSPI brightness without LVGL lock");
    calls++;
    value = pct;
    return ESP_OK;
}
'''
        postlude = r'''
int main(void) {
    set_brightness(81);
    require(depth == 0 && calls == 1 && value == 81, "external caller failed");
    depth = 1; /* LVGL timer already owns the recursive adapter mutex. */
    set_brightness(40);
    require(depth == 1 && calls == 2 && value == 40, "recursive caller failed");
    fail_lock = true;
    set_brightness(0);
    require(depth == 1 && calls == 2 && value == 40 && locks == 3 && unlocks == 2,
            "failed lock wrote panel or released caller's ownership");
    puts("brightness serialized for external and recursive callers");
    return 0;
}
'''
        actual = function(BOARD.read_text(), "set_brightness")
        with tempfile.TemporaryDirectory(prefix="muse-c6-brightness-") as directory:
            source = Path(directory) / "brightness.c"
            exe = Path(directory) / "brightness"
            flags = ["-std=c11", "-O2", "-g", "-Wall", "-Wextra", "-Werror"]
            for sanitized in (False, True):
                source.write_text(prelude + actual + postlude)
                sanitizer = sanitizer_flags("-fno-sanitize-recover=all") if sanitized else []
                run(CC + flags + sanitizer + [str(source), "-o", str(exe)])
                env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:halt_on_error=1",
                           UBSAN_OPTIONS="halt_on_error=1")
                result = run([str(exe)], env=env, timeout=30)
                self.assertIn("brightness serialized", result.stdout)
                self.assertEqual(result.stderr, "")

    def test_actual_callbacks_under_asan_and_ubsan(self):
        with tempfile.TemporaryDirectory(prefix="muse-c6-flush-san-") as directory:
            env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:halt_on_error=1", UBSAN_OPTIONS="halt_on_error=1")
            result = run([str(build(directory, sanitized=True))], env=env, timeout=30)
            self.assertIn("3616 DMA schedules passed", result.stdout)
            self.assertEqual(result.stderr, "")


if __name__ == "__main__":
    unittest.main()
