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

"""The LED matrix status (main/matrix_status.c) on the M5Stack CoreMatrix's
board support (components/m5stack_corematrix), against a fake I2C bus: the
chips' setup and the bits left alone, the TM1680 frame layout, the status
pictures, image thresholds and bounds, the setup button, and what happens
when the matrix or the power chip doesn't answer."""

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
BOARD = ROOT / "components/m5stack_corematrix"

FAKES = {
    "esp_err.h": """#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_NOT_FOUND 0x105
const char *esp_err_to_name(esp_err_t err);
""",
    "esp_log.h": """#pragma once
#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGW ESP_LOGE
#define ESP_LOGI ESP_LOGE
""",
    "esp_check.h": """#pragma once
#include "esp_err.h"
#include "esp_log.h"
#define ESP_RETURN_ON_ERROR(x, tag, ...) do { esp_err_t err_ = (x); (void)(tag); if (err_ != ESP_OK) return err_; } while (0)
#define ESP_RETURN_ON_FALSE(c, e, tag, ...) do { (void)(tag); if (!(c)) return (e); } while (0)
""",
    "driver/i2c_master.h": """#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
typedef void *i2c_master_dev_handle_t;
typedef void *i2c_master_bus_handle_t;
#define I2C_ADDR_BIT_LEN_7 0
#define I2C_CLK_SRC_DEFAULT 0
#define I2C_NUM_0 0
typedef struct { int dev_addr_length; uint16_t device_address; uint32_t scl_speed_hz; } i2c_device_config_t;
typedef struct { int i2c_port, sda_io_num, scl_io_num, clk_source, glitch_ignore_cnt;
                 struct { bool enable_internal_pullup; } flags; } i2c_master_bus_config_t;
esp_err_t i2c_master_transmit_receive(void *d, const uint8_t *tx, size_t tn, uint8_t *rx, size_t rn, int ms);
esp_err_t i2c_master_transmit(void *d, const uint8_t *tx, size_t n, int ms);
esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *c, void **out);
esp_err_t i2c_master_bus_add_device(void *bus, const i2c_device_config_t *c, void **out);
esp_err_t i2c_master_bus_rm_device(void *d);
""",
    "esp_lcd_types.h": """#pragma once
typedef struct esp_lcd_panel_t esp_lcd_panel_t;
typedef esp_lcd_panel_t *esp_lcd_panel_handle_t;
""",
    "esp_lcd_panel_interface.h": """#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_lcd_types.h"
#ifndef __containerof
#define __containerof(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#endif
struct esp_lcd_panel_t {
    esp_err_t (*init)(esp_lcd_panel_t *panel);
    esp_err_t (*del)(esp_lcd_panel_t *panel);
    esp_err_t (*draw_bitmap)(esp_lcd_panel_t *panel, int x0, int y0, int x1, int y1, const void *data);
};
""",
    "esp_lcd_panel_ops.h": """#pragma once
#include "esp_lcd_panel_interface.h"
static inline esp_err_t esp_lcd_panel_init(esp_lcd_panel_handle_t p) { return p->init(p); }
static inline esp_err_t esp_lcd_panel_del(esp_lcd_panel_handle_t p) { return p->del(p); }
static inline esp_err_t esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t p, int x0, int y0, int x1, int y1,
                                                  const void *data) {
    if (x0 >= x1 || y0 >= y1) return ESP_ERR_INVALID_ARG;
    return p->draw_bitmap(p, x0, y0, x1, y1, data);
}
""",
    "cJSON.h": "#pragma once\ntypedef struct cJSON cJSON;\n",   # link_pairing.h's, unused here
    "freertos/FreeRTOS.h": "#pragma once\n#define pdTRUE 1\n#define pdPASS 1\n#define portMAX_DELAY 0xffffffffu\n"
                           "#define pdMS_TO_TICKS(x) (x)\n",
    "freertos/task.h": "#pragma once\nvoid vTaskDelay(unsigned ticks);\n"
                       "int xTaskCreate(void (*f)(void *), const char *name, int stack, void *arg, int prio, void *out);\n",
    "freertos/semphr.h": "#pragma once\ntypedef void *SemaphoreHandle_t;\nvoid *xSemaphoreCreateMutex(void);\n"
                         "int xSemaphoreTake(void *m, unsigned wait);\nvoid xSemaphoreGive(void *m);\n",
}

HARNESS = r"""
#include <assert.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include "driver/i2c_master.h"
#include "matrix_status.c"

/* Link's setup prompt (link_pairing.c): armed, and reported on the matrix. */
static bool late_prompt, armed;
static int presented, hidden;
void link_pairing_set_late_prompt(void) { late_prompt = true; }
bool link_pairing_confirmation_armed(void) { return armed; }
void link_pairing_prompt_presented(void) { presented++; }
void link_pairing_prompt_hidden(void) { hidden++; }
/* An update over Bluetooth asking for its press (muse_local_press.c): asking, its prompt count, its showings, and the
 * hook that says whether its prompt is on show. */
static bool prompting;
static int update_showings;
static bool (*update_on_show)(void);
bool muse_local_press_prompting(void) { return prompting; }
uint32_t muse_local_press_prompt_gen(void) { return 1; }
void muse_local_press_light_shown(uint32_t gen) { assert(gen == 1); update_showings++; }
void muse_local_press_set_shown(bool (*shown)(void)) { update_on_show = shown; }
/* matrix_task's frames: after frame k, frame_step(k); the run ends after frame_end frames. */
static jmp_buf frames_done;
static void (*frame_step)(int k);
static int frame_k, frame_end;

static uint8_t pm[256], ioe[256], ram[33];
static bool pm_missing, matrix_missing, fail_reads;
static int starts, frames, held, tasks;
static button_read_cb reader;

void button_set_reader(button_read_cb read) { reader = read; }
void *xSemaphoreCreateMutex(void) { return (void *)1; }
int xSemaphoreTake(void *m, unsigned wait) { (void)wait; assert(m && !held); held = 1; return pdTRUE; }
void xSemaphoreGive(void *m) { assert(m && held); held = 0; }
void vTaskDelay(unsigned ticks) {
    (void)ticks;
    if (!frame_step) return;
    frame_step(frame_k);
    if (++frame_k == frame_end) longjmp(frames_done, 1);
}
int xTaskCreate(void (*f)(void *), const char *name, int stack, void *arg, int prio, void *out) {
    (void)f; (void)name; (void)stack; (void)arg; (void)prio; (void)out;
    tasks++;
    return pdPASS;
}
const char *esp_err_to_name(esp_err_t err) { (void)err; return "fake"; }
esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *c, void **out) {
    assert(c->sda_io_num == 0 && c->scl_io_num == 1);
    *out = (void *)1;
    return ESP_OK;
}
esp_err_t i2c_master_bus_add_device(void *bus, const i2c_device_config_t *c, void **out) {
    assert(bus && c->dev_addr_length == I2C_ADDR_BIT_LEN_7);
    *out = (void *)(uintptr_t)c->device_address;
    return ESP_OK;
}
esp_err_t i2c_master_bus_rm_device(void *d) { assert(d); return ESP_OK; }
static uint8_t *regs(void *d) {
    if ((uintptr_t)d == 0x6e) return pm;
    assert((uintptr_t)d == 0x4f);   // the TM1680 is never read
    return ioe;
}
esp_err_t i2c_master_transmit_receive(void *d, const uint8_t *tx, size_t tn, uint8_t *rx, size_t rn, int ms) {
    assert(tn == 1 && ms == 50);
    if (fail_reads || ((uintptr_t)d == 0x6e && pm_missing)) return ESP_FAIL;
    memcpy(rx, regs(d) + tx[0], rn);
    return ESP_OK;
}
esp_err_t i2c_master_transmit(void *d, const uint8_t *tx, size_t n, int ms) {
    assert(ms == 50);
    if ((uintptr_t)d == 0x72) {
        if (matrix_missing) return ESP_FAIL;
        if (n == 6) {
            static const uint8_t start[] = {0x80, 0xa4, 0x98, 0x81, 0xb1, 0x83};
            assert(!memcmp(tx, start, 6));
            starts++;
        } else {
            assert(n == 33 && tx[0] == 0x00);
            memcpy(ram, tx, 33);
            frames++;
        }
        return ESP_OK;
    }
    assert(n == 2);
    regs(d)[tx[0]] = tx[1];
    return ESP_OK;
}

// Pixel (x, y) as the TM1680 was sent it (M5GFX Panel_TM1680.inl).
static int lit(int x, int y) {
    int k = x & 7, bit = k < 4 ? k + 4 : k - 4;
    return (ram[1 + 2 * y + (x >> 3)] >> bit) & 1;
}

static int count_lit(void) {
    int n = 0;
    for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) n += lit(x, y);
    return n;
}

/* Link's setup prompt over an image: the matrix takes the press once a frame with the "!" lit is on it (not a dark
 * phase, not a frame that failed to go out), hides it when the "!" fails to light again after a dark frame went out,
 * keeps the prompt through a status that came in meanwhile, and shows the image again once it's over, trying again
 * each frame until it goes out. */
static void prompt_frames(int k) {
    switch (k) {
    case 0: assert(!presented && count_lit() == 0); break;           /* the "!" dark: the image is gone */
    case 1: assert(presented == 1 && lit(7, 3) && !hidden); break;
    case 2: assert(count_lit() == 0 && !hidden); matrix_missing = true; break;   /* the dark frame went out */
    case 3: assert(presented == 1 && hidden == 1 && count_lit() == 0);   /* the "!" failed to light: hidden */
            matrix_missing = false; led_status_set_state(LED_STATE_BLE_CONNECTED); break;
    case 5: assert(presented == 2 && lit(7, 3) && hidden == 1); armed = false;   /* still the prompt's, shown anew */
            matrix_missing = true; break;
    case 6: assert(count_lit() < 256 && hidden == 1); matrix_missing = false; break;   /* over, the image didn't go out */
    case 7: assert(count_lit() == 256); break;                       /* the image again */
    default: break;
    }
}

/* An update's prompt over an image: the matrix shows the "!" for it, and the prompt is on show (a press may confirm
 * it) once a frame with the "!" lit is on the matrix, a new showing then and not at each lit frame after; a lit frame
 * that fails to go out after a dark one takes it off show until the next lit frame goes out, a new showing; the setup
 * prompt isn't presented, and the image comes back once the prompt is over. */
static void update_frames(int k) {
    switch (k) {
    case 0: assert(!update_on_show() && !update_showings && count_lit() == 0); break;   /* dark: not on show yet */
    case 1: assert(update_on_show() && update_showings == 1 && lit(7, 3) && !presented); break;
    case 3: assert(update_on_show() && update_showings == 1); break;                      /* one showing */
    case 4: assert(update_on_show() && count_lit() == 0); matrix_missing = true; break;   /* the dark frame went out */
    case 5: assert(!update_on_show() && update_showings == 1); matrix_missing = false; break;   /* the "!" failed */
    case 7: assert(update_on_show() && update_showings == 2 && lit(7, 3)); prompting = false; break;
    case 8: assert(!update_on_show() && count_lit() == 256 && !hidden); break;            /* over: the image */
    default: break;
    }
}

/* A picture that comes while a prompt has the matrix, the prompt over before the matrix's next frame (no frame saw
 * it): that frame shows the picture. One that comes with no prompt but fails to go out is shown at the next frame. */
static const uint8_t white_px[16 * 16 * 2] = {[0 ... 16 * 16 * 2 - 1] = 0xff};
static const uint8_t black_one[2] = {0x00, 0x00};
static void brief_frames(int k) {
    switch (k) {
    case 0: assert(count_lit() < 256);                                  /* the status */
            prompting = true;                                           /* an update asks, a moment */
            assert(led_status_draw_rect(0, 0, 16, 16, (const uint16_t *)white_px) && count_lit() < 256);   /* held */
            prompting = false; break;
    case 1: assert(count_lit() == 256 && !update_showings);          /* the picture */
            matrix_missing = true;
            assert(led_status_draw_rect(0, 0, 1, 1, (const uint16_t *)black_one) && lit(0, 0));   /* didn't go out */
            matrix_missing = false; break;
    case 2: assert(!lit(0, 0) && count_lit() == 255); break;          /* out at the next frame */
    default: break;
    }
}

/* Two prompts, one matrix: each has its own picture (the setup's "!", the update's arrow). The setup prompt's "!" is up
 * when an update asks: the "!" stays, the update isn't on show (a press confirms it never), and once the setup is over
 * the arrow comes, the update's showing from its first lit frame. */
static void owner_frames(int k) {
    switch (k) {
    case 1: assert(presented == 1 && lit(7, 12)); prompting = true; break;   /* the "!" on show; an update asks */
    case 3: assert(presented == 2 && lit(7, 12) && !update_on_show() && !update_showings); /* still the setup's */
            armed = false; led_status_set_state(LED_STATE_VM_OK); break;           /* the setup's over */
    case 4: assert(count_lit() == 0 && !update_on_show() && presented == 2); break;
    case 5: assert(update_on_show() && update_showings == 1 && lit(4, 7) && !lit(7, 12) && !hidden);   /* the arrow */
            prompting = false; break;
    default: break;
    }
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const char *mode = argv[1];
    pm_missing = !strcmp(mode, "no-pm1");
    matrix_missing = !strcmp(mode, "no-matrix");
    pm[0x00] = 0x50; pm[0x01] = 0x20; pm[0x12] = 0xff;
    pm[0x09] = 0x55; pm[0x0a] = 0x55; pm[0x16] = 0xff; pm[0x10] = 0xff;
    // IOE1: IO3 high (charge current 180 mA) and IO5/IO6 outputs to keep.
    ioe[0x03] = 0x34; ioe[0x05] = 0x04; ioe[0x13] = 0xff;
    memset(ram, 0xff, sizeof(ram));   // the last image, kept over a restart

    bool ok = led_status_init();
    assert(!held);
    if (pm_missing) {
        assert(!ok && !reader && starts == 0 && late_prompt);   // no prompt confirmable unshown
        assert(update_on_show && !update_on_show());            // an update's neither
        return 0;
    }
    // PM1: awake, no watchdog, G0-G2 GPIO inputs, its other bits unchanged.
    assert(pm[0x09] == 0 && pm[0x0a] == 0 && pm[0x16] == 0xc0 && pm[0x10] == 0xf8);

    // BtnA is the setup button whether or not the matrix works.
    assert(reader);
    bool pressed = true;
    assert(reader(&pressed) && !pressed);
    pm[0x12] = 0xfe;
    assert(reader(&pressed) && pressed);
    pm[0x12] = 0xfd;                        // BtnB isn't the setup button
    assert(reader(&pressed) && !pressed);
    pm[0x12] = 0xff;
    pressed = true;
    fail_reads = true;
    assert(!reader(&pressed) && pressed);   // unread: left alone
    fail_reads = false;

    int w = 0, h = 0;
    if (matrix_missing) {
        assert(!ok && tasks == 0 && late_prompt);   // the "!" never lights: no press confirms a prompt
        assert(update_on_show && !update_on_show());   // nor the arrow: no press confirms an update over Bluetooth
        // Matrix power is turned back off; the charge-current pin is kept.
        assert(!(ioe[0x05] & 0x08) && (ioe[0x05] & 0x04));
        static const uint8_t white[2] = {0xff, 0xff};
        assert(!led_status_display_info(&w, &h) && led_status_display_bits() == 0);
        assert(!led_status_draw_rect(0, 0, 1, 1, (const uint16_t *)white) && frames == 0);
        led_status_show_animation();
        return 0;
    }
    assert(ok && tasks == 1);
    // IO4 output, push-pull, high; nothing else on the expander changed.
    assert(ioe[0x03] == 0x3c && ioe[0x05] == 0x0c && ioe[0x13] == 0xf7 && ioe[0x23] == 0);
    // Started once, cleared, then the boot face.
    assert(starts == 1 && frames == 2);
    assert(lit(3, 4) && lit(4, 5) && lit(10, 4) && lit(11, 5) && lit(5, 12) && lit(10, 12));
    assert(!lit(0, 0) && !lit(15, 0) && !lit(0, 15) && !lit(15, 15) && !lit(7, 4));
    led_status_set_state(LED_STATE_VM_OK);

    // Images: 16x16, one bit.
    assert(led_status_display_info(&w, &h) && w == 16 && h == 16 && led_status_display_bits() == 1);
    uint8_t px[16 * 16 * 2];
    memset(px, 0xff, sizeof(px));
    assert(led_status_draw_rect(0, 0, 16, 16, (const uint16_t *)px) && count_lit() == 256);
    // A later part changes only its own pixels.
    static const uint8_t black[2] = {0x00, 0x00}, white[2] = {0xff, 0xff};
    assert(led_status_draw_rect(0, 0, 1, 1, (const uint16_t *)black));
    assert(!lit(0, 0) && lit(1, 0) && lit(0, 1) && count_lit() == 255);
    // Each byte's pixels land where M5's driver puts them.
    led_status_show_animation();
    assert(led_status_draw_rect(4, 0, 1, 1, (const uint16_t *)white) && ram[1] == 0x01 && count_lit() == 1);
    assert(led_status_draw_rect(0, 0, 1, 1, (const uint16_t *)white) && ram[1] == 0x11);
    assert(led_status_draw_rect(8, 0, 1, 1, (const uint16_t *)white) && ram[2] == 0x10);
    assert(led_status_draw_rect(15, 15, 1, 1, (const uint16_t *)white) && ram[32] == 0x08);
    // Brighter than mid-gray lights; darker doesn't.
    static const uint8_t light[2] = {0x84, 0x10}, dark[2] = {0x7b, 0xef};
    assert(led_status_draw_rect(3, 3, 1, 1, (const uint16_t *)dark) && !lit(3, 3));
    assert(led_status_draw_rect(3, 3, 1, 1, (const uint16_t *)light) && lit(3, 3));
    // Outside the matrix changes nothing.
    uint8_t saved[33];
    memcpy(saved, ram, sizeof(saved));
    int before = frames;
    assert(!led_status_draw_rect(16, 0, 1, 1, (const uint16_t *)px));
    assert(!led_status_draw_rect(0, 16, 1, 1, (const uint16_t *)px));
    assert(!led_status_draw_rect(0, 0, 17, 1, (const uint16_t *)px));
    assert(!led_status_draw_rect(1, 0, 16, 1, (const uint16_t *)px));
    assert(!led_status_draw_rect(-1, 0, 1, 1, (const uint16_t *)px));
    assert(!led_status_draw_rect(0, 0, 0x7fffffff, 1, (const uint16_t *)px));
    assert(!led_status_draw_rect(0, 0, 1, 1, NULL));
    assert(frames == before && !memcmp(saved, ram, sizeof(saved)) && !held);
    led_status_draw_done();
    led_status_show_animation();
    assert(!held);

    // The status pictures.
    frame_t face, check, f;
    draw_status(face, LED_STATE_BLE_ADVERTISING, 0);
    draw_status(check, LED_STATE_WS_CONNECTED, 0);
    assert(memcmp(face, check, sizeof(face)) != 0);
    draw_status(f, LED_STATE_PAIRING_CONFIRM_REQUIRED, 0);
    for (int y = 0; y < 16; y++) assert(!f[y][0] && !f[y][1]);   // "!" flashes
    draw_status(f, LED_STATE_PAIRING_CONFIRM_REQUIRED, 1);
    assert(f[3][0] && f[12][0]);

    assert(late_prompt);
    memset(px, 0xff, sizeof(px));
    assert(led_status_draw_rect(0, 0, 16, 16, (const uint16_t *)px) && count_lit() == 256);
    led_status_set_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
    armed = true;
    frame_step = prompt_frames;
    frame_end = 8;
    if (!setjmp(frames_done)) matrix_task(NULL);
    assert(frame_k == 8);

    assert(update_on_show);   /* the update's prompt is on show only once the matrix lights its "!" */
    presented = hidden = 0;
    led_status_set_state(LED_STATE_VM_OK);
    assert(led_status_draw_rect(0, 0, 16, 16, (const uint16_t *)px) && count_lit() == 256);
    prompting = true;
    static const uint8_t black_px[2] = {0x00, 0x00};
    assert(led_status_draw_rect(0, 0, 1, 1, (const uint16_t *)black_px) && count_lit() == 256);   /* kept for later */
    assert(led_status_draw_rect(0, 0, 1, 1, (const uint16_t *)white));
    frame_step = update_frames;
    frame_k = 0;
    frame_end = 9;
    if (!setjmp(frames_done)) matrix_task(NULL);
    assert(frame_k == 9);
    led_status_show_animation();
    update_showings = 0;
    frame_step = brief_frames;
    frame_k = 0;
    frame_end = 3;
    if (!setjmp(frames_done)) matrix_task(NULL);
    assert(frame_k == 3);
    presented = hidden = update_showings = 0;
    led_status_set_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
    armed = true;
    frame_step = owner_frames;
    frame_k = 0;
    frame_end = 6;
    if (!setjmp(frames_done)) matrix_task(NULL);
    assert(frame_k == 6);
    frame_step = NULL;
    for (unsigned phase = 0; phase < 16; phase++) {
        draw_status(f, LED_STATE_WIFI_CONNECTING, phase);
        int n = 0;
        for (int y = 0; y < 16; y++) n += __builtin_popcount(f[y][0]) + __builtin_popcount(f[y][1]);
        assert(n == 12);   // three 2x2 dots
    }
    return 0;
}
"""



class CoreMatrixTest(unittest.TestCase):
    def test_status_matrix_and_button(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            for name, text in FAKES.items():
                path = tmp / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text)
            (tmp / "harness.c").write_text(HARNESS)
            cc = shlex.split(os.environ.get("CC", "cc"))
            result = subprocess.run(
                [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", *sanitizer_flags(),
                 "-DCONFIG_HOMEHUB_LED_MATRIX=1", "-DCONFIG_HOMEHUB_LED_BACKEND_M5_COREMATRIX=1",
                 "-I", str(tmp), "-I", str(ROOT / "main"), "-I", str(BOARD), "-I", str(BOARD / "include"),
                 "-I", str(ROOT / "components/muse_restart/include"),
                 str(tmp / "harness.c"), str(BOARD / "m5stack_corematrix.c"), str(BOARD / "tm1680.c"),
                 "-o", str(tmp / "harness")],
                capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            for mode in ("ok", "no-matrix", "no-pm1"):
                run = subprocess.run([str(tmp / "harness"), mode], capture_output=True, text=True)
                self.assertEqual(run.returncode, 0, f"{mode}\n{run.stderr}")


if __name__ == "__main__":
    unittest.main()
