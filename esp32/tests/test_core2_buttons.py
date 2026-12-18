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

"""Compile production Core2 input handlers against touch and PMU fakes."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def function(source, name):
    match = re.search(r"static (?:unsigned|int|void|esp_err_t|lv_display_t \*) ?" + name + r"\([^)]*\)\n\{", source)
    start = match.start()
    brace = source.index("{", start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


# Core2's display_start() and touch_read() compiled against the real muse_lcd_touch_read.h and
# muse_lcd_touch_report.h with a fake FT6336U (INT on GPIO39, no falling-edge interrupt on lift)
# and a fake esp_lvgl_port that runs LV_INDEV_MODE_EVENT when int_gpio_num != GPIO_NUM_NC.
TOUCH_HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "muse_lcd_touch_read.h"

#define BSP_LCD_H_RES 320
#define BSP_LCD_V_RES 240
#define BSP_LCD_DRAW_BUFF_SIZE (320 * 10)
#define BSP_LCD_BIGENDIAN 1
#define DRAW_BUF_LINES 10
#define MUSE_UI_CORE 1
#define MUSE_UI_PRIORITY 5
#define CORE2_TOUCH_INT 39

typedef struct { int task_affinity, task_priority; } lvgl_port_cfg_t;
#define ESP_LVGL_PORT_INIT_CONFIG() { 0, 0 }
typedef struct { size_t max_transfer_sz; } bsp_display_config_t;
typedef void *esp_lcd_panel_handle_t;
typedef struct {
    esp_lcd_panel_io_handle_t io_handle;
    esp_lcd_panel_handle_t panel_handle;
    uint32_t buffer_size;
    bool double_buffer;
    uint32_t hres, vres;
    struct { bool buff_dma, buff_spiram, swap_bytes; } flags;
} lvgl_port_display_cfg_t;
typedef struct { lv_display_t *disp; esp_lcd_touch_handle_t handle; } lvgl_port_touch_cfg_t;

static lv_display_t fake_disp;
static lv_indev_t fake_indev;
static lv_indev_t *active_indev;
static lv_indev_read_cb_t indev_read_cb;
static bool event_mode;   /* esp_lvgl_port_touch.c: LV_INDEV_MODE_EVENT when int_gpio_num != GPIO_NUM_NC */
static int lock_depth;
static bool locked_during_add;
static int wait_releases, unreads, read_failures;

static bool hw_down;
static uint16_t hw_x, hw_y;
static bool hw_irq;       /* FT6336U pulls INT low on touch-down; no lift interrupt */
static uint8_t drv_count;
static esp_lcd_touch_point_data_t drv_pt;

static esp_err_t fake_io_rx(esp_lcd_panel_io_t *io, int cmd, void *param, size_t len) {
    (void)io;
    assert(cmd == 0x02 && len == 1);
    *(uint8_t *)param = hw_down ? 1 : 0;
    return ESP_OK;
}
static esp_lcd_panel_io_t fake_io = { .rx_param = fake_io_rx };
static esp_lcd_touch_t fake_tp;

esp_err_t esp_lcd_touch_read_data(esp_lcd_touch_handle_t tp) {
    uint8_t n = 0;
    esp_err_t err = tp->io->rx_param(tp->io, 0x02, &n, 1);
    if (err != ESP_OK) return err;
    drv_count = n;
    drv_pt = (esp_lcd_touch_point_data_t){ .x = hw_x, .y = hw_y };
    return ESP_OK;
}
esp_err_t esp_lcd_touch_get_data(esp_lcd_touch_handle_t tp, esp_lcd_touch_point_data_t *pts,
                                 uint8_t *cnt, uint8_t max) {
    (void)tp;
    *cnt = drv_count < max ? drv_count : max;
    if (*cnt) pts[0] = drv_pt;
    drv_count = 0;
    return ESP_OK;
}
lv_indev_t *lv_indev_active(void) { return active_indev; }
void lv_indev_wait_release(lv_indev_t *indev) { (void)indev; wait_releases++; }
void lv_indev_set_read_cb(lv_indev_t *indev, lv_indev_read_cb_t cb) { (void)indev; indev_read_cb = cb; }
void muse_input_touch_read_failed(bool failed) { if (failed) read_failures++; }
void muse_input_touch_mark_lost(void) {}
void muse_input_touch_unread(void) { unreads++; }

static esp_err_t lvgl_port_init(const lvgl_port_cfg_t *c) { (void)c; return ESP_OK; }
static esp_err_t bsp_display_brightness_init(void) { return ESP_OK; }
static esp_err_t bsp_display_new(const bsp_display_config_t *c, esp_lcd_panel_handle_t *p,
                                 esp_lcd_panel_io_handle_t *io) {
    (void)c; *p = (void *)1; *io = &fake_io; return ESP_OK;
}
static esp_err_t esp_lcd_panel_disp_on_off(esp_lcd_panel_handle_t p, bool on) { (void)p; (void)on; return ESP_OK; }
static lv_display_t *lvgl_port_add_disp(const lvgl_port_display_cfg_t *c) { (void)c; return &fake_disp; }
static esp_err_t bsp_touch_new(const void *cfg, esp_lcd_touch_handle_t *out) {
    (void)cfg;
    fake_tp = (esp_lcd_touch_t){ .config = { .int_gpio_num = CORE2_TOUCH_INT }, .io = &fake_io };
    *out = &fake_tp;
    return ESP_OK;
}
static bool lvgl_port_lock(uint32_t ms) { (void)ms; lock_depth++; return true; }
static void lvgl_port_unlock(void) { assert(lock_depth > 0); lock_depth--; }
static void default_port_read(lv_indev_t *i, lv_indev_data_t *d) { (void)i; d->state = LV_INDEV_STATE_RELEASED; }
static lv_indev_t *lvgl_port_add_touch(const lvgl_port_touch_cfg_t *cfg) {
    locked_during_add = lock_depth > 0;
    event_mode = cfg->handle->config.int_gpio_num != GPIO_NUM_NC;
    indev_read_cb = default_port_read;
    return &fake_indev;
}

static esp_lcd_touch_handle_t s_touch;
static lv_point_t s_touch_point;
%(board)s

static int last_state = LV_INDEV_STATE_RELEASED;
static lv_indev_data_t last_data;

static void hw_touch(bool down, uint16_t x, uint16_t y) {
    if (down && !hw_down) hw_irq = true;   /* FT6336U: falling edge on touch-down, none on lift */
    hw_down = down;
    hw_x = x;
    hw_y = y;
}

/* One LVGL input step: in LV_INDEV_MODE_EVENT, reads only on IRQ or while pressed (pauses on release). */
static bool lvgl_step(lv_indev_data_t *out) {
    if (!event_mode || hw_irq || last_state == LV_INDEV_STATE_PRESSED) {
        hw_irq = false;
        lv_indev_data_t d = { .point = last_data.point, .state = LV_INDEV_STATE_RELEASED };
        active_indev = &fake_indev;
        indev_read_cb(&fake_indev, &d);
        active_indev = NULL;
        last_state = d.state;
        last_data = d;
        *out = d;
        return true;
    }
    *out = last_data;
    return false;
}

static void init_board(void) {
    lv_indev_t *indev = NULL;
    assert(display_start(&indev) == &fake_disp && indev == &fake_indev);
    assert(locked_during_add && indev_read_cb == touch_read && lock_depth == 0);
}

/* BtnB press on the bottom strip, lift (no FT6336U lift interrupt), then a screen tap must press and release. */
static void tap_after_btnb(void) {
    init_board();
    lv_indev_data_t out;
    hw_touch(true, 160, 277);
    assert(lvgl_step(&out) && out.state == LV_INDEV_STATE_RELEASED);
    assert(unreads == 1 && wait_releases == 1 && s_muse_lcd_touch.gone);
    hw_touch(false, 0, 0);
    lvgl_step(&out);
    assert(out.state == LV_INDEV_STATE_RELEASED);
    hw_touch(true, 160, 120);
    assert(lvgl_step(&out));
    assert(out.state == LV_INDEV_STATE_PRESSED && out.point.x == 160 && out.point.y == 120);
    hw_touch(false, 0, 0);
    assert(lvgl_step(&out) && out.state == LV_INDEV_STATE_RELEASED && read_failures == 0);
}

/* Strip coordinates stay out of LVGL, and dragging onto the strip ends a held screen press as lost (no click) until lifted. */
static void screen_and_strip(void) {
    init_board();
    lv_indev_data_t out;
    hw_touch(true, 319, 239);
    assert(lvgl_step(&out) && out.state == LV_INDEV_STATE_PRESSED && out.point.x == 319 && out.point.y == 239);
    hw_touch(true, 160, 277);
    assert(lvgl_step(&out) && out.state == LV_INDEV_STATE_RELEASED && out.point.x == 319 && out.point.y == 239);
    assert(unreads == 1 && wait_releases == 1);
    hw_touch(true, 100, 120);   /* dragged back onto the screen without lifting: still the lost press */
    assert(lvgl_step(&out) && out.state == LV_INDEV_STATE_RELEASED && read_failures == 1);
    hw_touch(false, 0, 0);
    lvgl_step(&out);
    assert(out.state == LV_INDEV_STATE_RELEASED && out.point.y == 239 && unreads == 1);
    hw_touch(true, 100, 120);   /* fresh tap after lift */
    assert(lvgl_step(&out) && out.state == LV_INDEV_STATE_PRESSED && out.point.x == 100 && out.point.y == 120);
    hw_touch(true, 320, 120);   /* off the right edge */
    assert(lvgl_step(&out) && out.state == LV_INDEV_STATE_RELEASED && out.point.x == 100);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: tap_after_btnb(); break;
    case 1: screen_and_strip(); break;
    default: return 2;
    }
    return 0;
}
"""


# BtnB as the board reads it (tp_zone, poll_buttons) over a fake FT6336: up to two points, each with its touch ID.
BTNB_HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define ESP_OK 0
typedef int esp_err_t;
%(defines)s
static bool s_talk_pressed;
static int s_axp_dev, s_tp_dev;
static void *s_axp = &s_axp_dev, *s_tp = &s_tp_dev;
/* The panel's points: n of them (n > 2: a corrupt frame), each its ID and where it is. */
static struct { int id, x, y; } pts[2];
static int n_pts;
static int i2c_master_transmit_receive(void *dev, const uint8_t *w, size_t wn, uint8_t *out, size_t len, int timeout) {
    (void)wn; (void)timeout;
    memset(out, 0, len);
    if (dev == s_axp) return ESP_OK;   /* no PEK event */
    assert(w[0] == 0x02 && len >= 5);
    out[0] = n_pts;
    for (int i = 0; i < 2 && i < n_pts && 1 + 6 * (size_t)i + 3 < len; i++) {
        uint8_t *p = &out[1 + 6 * i];
        p[0] = pts[i].x >> 8; p[1] = pts[i].x & 0xff;
        p[2] = (pts[i].id << 4) | (pts[i].y >> 8); p[3] = pts[i].y & 0xff;
    }
    return ESP_OK;
}
static int i2c_master_transmit(void *dev, const uint8_t *data, size_t len, int timeout) {
    (void)dev; (void)data; (void)len; (void)timeout;
    return ESP_OK;
}
static void muse_input_request_power_off(void) {}
static uint32_t prompt_seq, seen_up = UINT32_MAX;
static uint32_t muse_link_prompt_seq(void) { return prompt_seq; }
static void muse_input_press_seen_up(uint32_t seq) { seen_up = seq; }
static unsigned muse_input_press_seen_for(unsigned events) { return events; }
%(board)s
static void finger(int i, int id, int x, int y) { pts[i].id = id; pts[i].x = x; pts[i].y = y; }
/* A finger held on the screen from before the prompt, dragged down onto BtnB: no press (no talk turn), there or back
 * on the screen; lifted, a tap on BtnB presses it, seen up after the prompt. A finger held on the screen while another
 * taps BtnB: that tap presses it and lets it go. A corrupt frame (three points) is no read: BtnB stays as it was. */
int main(void) {
    prompt_seq = 3;
    n_pts = 1; finger(0, 0, 160, 120);                   /* on the screen */
    assert(poll_buttons() == 0);
    prompt_seq = 4;                                      /* the prompt shows */
    assert(poll_buttons() == 0);
    finger(0, 0, 160, 260);                              /* dragged onto BtnB */
    assert(poll_buttons() == 0 && !s_talk_pressed);
    assert(poll_buttons() == 0);
    finger(0, 0, 160, 120);                              /* and back */
    assert(poll_buttons() == 0);
    finger(0, 0, 160, 260);
    assert(poll_buttons() == 0);
    n_pts = 0;                                           /* lifted */
    assert(poll_buttons() == 0);
    n_pts = 1; finger(0, 1, 160, 260);                   /* a tap on BtnB */
    assert(poll_buttons() == MUSE_BTN_TALK_PRESS && seen_up == 4);
    n_pts = 0;
    assert(poll_buttons() == MUSE_BTN_TALK_RELEASE);
    n_pts = 1; finger(0, 0, 100, 100);                   /* held on the screen */
    assert(poll_buttons() == 0);
    n_pts = 2; finger(1, 1, 160, 260);                   /* another finger taps BtnB */
    seen_up = UINT32_MAX;
    assert(poll_buttons() == MUSE_BTN_TALK_PRESS && seen_up == 4);
    n_pts = 3;                                           /* a corrupt frame */
    assert(poll_buttons() == 0 && s_talk_pressed);
    n_pts = 1;                                           /* the tap lifted; the screen's finger stays */
    assert(poll_buttons() == MUSE_BTN_TALK_RELEASE);
    return 0;
}
"""


class Core2Buttons(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        board = (ROOT / "components/muse/boards/board_m5stack_core2.c").read_text()
        header = (ROOT / "components/muse/muse_board.h").read_text()
        defines = "\n".join(re.findall(r"^#define MUSE_BTN_.*", header, re.M))
        pek_define = re.search(r"^#define AXP_PEK_STATUS .*", board, re.M)[0]
        timeout_define = re.search(r"^#define AXP_TIMEOUT_MS .*", board, re.M)[0]
        source = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#define ESP_OK 0
typedef int esp_err_t;
''' + defines + "\n" + pek_define + "\n" + timeout_define + r'''
static bool s_talk_pressed;
static void *s_axp;
static int zone, read_error, clear_error, shutdowns, clears;
static uint8_t latched;
/* The input task's time, and a BtnB tap held over [tap_from, tap_to) (none while tap_from < 0). A PMU that doesn't
 * answer (pmu_hang) takes each transfer's whole timeout. */
static long clock_ms, tap_from = -1, tap_to;
static bool pmu_hang;
static int tp_zone(void) { return tap_from >= 0 ? clock_ms >= tap_from && clock_ms < tap_to : zone; }
static int i2c_master_transmit_receive(void *dev, const uint8_t *w, size_t wn, uint8_t *out, size_t len, int timeout) {
    (void)dev;
    assert(wn == 1 && w[0] == AXP_PEK_STATUS && len == 1);
    if (pmu_hang) { clock_ms += timeout; return -1; }
    *out = latched;
    return read_error;
}
static int i2c_master_transmit(void *dev, const uint8_t *data, size_t len, int timeout) {
    (void)dev;
    if (pmu_hang) { clock_ms += timeout; return -1; }
    assert(len == 2 && data[0] == AXP_PEK_STATUS);
    assert((data[1] & ~0x03) == 0); /* Leave other IRQ sources alone. */
    if (clear_error) return clear_error;
    latched &= ~data[1];
    ++clears;
    return ESP_OK;
}
static void muse_input_request_power_off(void) { ++shutdowns; }
/* The pairing prompt's showings (muse_link.c's), and where this poll's press was last seen up (muse_input.c's). */
static uint32_t prompt_seq, seen_up = UINT32_MAX;
static uint32_t muse_link_prompt_seq(void) { return prompt_seq; }
static void muse_input_press_seen_up(uint32_t seq) { seen_up = seq; }
static unsigned muse_input_press_seen_for(unsigned events) { return events; }
''' + "\n".join(function(board, name) for name in ("axp_read", "pek_read", "poll_buttons")) + r'''
static void key_events(void) {
    latched = 2; /* AXP192 short-press event, not a held level. */
    assert(poll_buttons() == (MUSE_BTN_AUX_PRESS | MUSE_BTN_AUX_RELEASE));
    assert(clears == 1 && shutdowns == 0);
    assert(poll_buttons() == 0);
    latched = 1; /* PMU long-press event requests clean shutdown. */
    assert(poll_buttons() == 0 && shutdowns == 1);
    assert(poll_buttons() == 0 && shutdowns == 1);
    latched = 3; /* Long press takes priority over a stale short event. */
    assert(poll_buttons() == 0 && shutdowns == 2);
    latched = 0x80; /* Unrelated IRQ bit is neither cleared nor a key. */
    assert(poll_buttons() == 0 && latched == 0x80 && shutdowns == 2);
}
static void touch_edges(void) {
    zone = 1;
    assert(poll_buttons() == MUSE_BTN_TALK_PRESS);
    assert(poll_buttons() == 0); /* Holding BtnB doesn't repeat presses. */
    zone = -1;
    assert(poll_buttons() == 0); /* I2C failure doesn't end a recording. */
    zone = 0;
    assert(poll_buttons() == MUSE_BTN_TALK_RELEASE);
    assert(poll_buttons() == 0);
    zone = 1; latched = 2;
    assert(poll_buttons() == (MUSE_BTN_TALK_PRESS | MUSE_BTN_AUX_PRESS | MUSE_BTN_AUX_RELEASE));
}
static void pmu_errors(void) {
    latched = 1; read_error = -1;
    assert(poll_buttons() == 0 && shutdowns == 0 && clears == 0);
    read_error = 0; clear_error = -1;
    assert(poll_buttons() == 0 && shutdowns == 0 && clears == 0);
    clear_error = 0;
    assert(poll_buttons() == 0 && shutdowns == 1 && clears == 1);
    assert(poll_buttons() == 0 && shutdowns == 1);
}
/* Where each press was last seen up: BtnB at its last read out of the zone; a PEK click, reported only at its
 * release, after the key's last event ended (that event latched after the read before its report), and with no
 * event since boot, at no showing a prompt has. */
static void last_seen_up(void) {
    prompt_seq = 3;
    assert(poll_buttons() == 0);                         /* BtnB out of the zone under showing 3 */
    prompt_seq = 4;                                      /* the prompt shows */
    zone = 1;
    assert(poll_buttons() == MUSE_BTN_TALK_PRESS && seen_up == 3);
    zone = 0;
    assert(poll_buttons() == MUSE_BTN_TALK_RELEASE);     /* out again under 4 */
    zone = 1;
    assert(poll_buttons() == MUSE_BTN_TALK_PRESS && seen_up == 4);
    zone = 0; poll_buttons();
    latched = 2;                                         /* the first click since boot: no showing counts */
    seen_up = UINT32_MAX;
    assert(poll_buttons() == (MUSE_BTN_AUX_PRESS | MUSE_BTN_AUX_RELEASE) && seen_up == 0);
    prompt_seq = 5;
    assert(poll_buttons() == 0);
    latched = 2;                                         /* began after the last click: the read before its report */
    assert(poll_buttons() == (MUSE_BTN_AUX_PRESS | MUSE_BTN_AUX_RELEASE) && seen_up == 4);
    prompt_seq = 6;
    latched = 1;                                         /* a long press is an event too */
    assert(poll_buttons() == 0 && shutdowns == 1);
    prompt_seq = 7;
    read_error = -1;
    assert(poll_buttons() == 0);                         /* a failed read is no read */
    read_error = 0;
    latched = 2;
    assert(poll_buttons() == (MUSE_BTN_AUX_PRESS | MUSE_BTN_AUX_RELEASE) && seen_up == 5);
}
/* A BtnB tap (80 ms) while the PMU isn't answering: the key's read gives up soon enough that the polls around it
 * still see the tap's press and release. */
static void tap_while_pmu_hangs(void) {
    pmu_hang = true;
    tap_from = 30; tap_to = 110;
    unsigned seen = 0;
    while (clock_ms < 400) {
        clock_ms += 10;   /* the poll period */
        seen |= poll_buttons();
    }
    assert(seen == (MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE) && shutdowns == 0);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: key_events(); break;
    case 1: touch_edges(); break;
    case 2: pmu_errors(); break;
    case 4: last_seen_up(); break;
    case 5: tap_while_pmu_hangs(); break;
    default: return 2;
    }
    return 0;
}
'''
        cc = shlex.split(os.environ.get("CC", "cc"))
        c = Path(cls.tmp.name) / "core2_buttons.c"
        c.write_text(source)
        cls.binary = c.with_suffix("")
        subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", str(c), "-o", str(cls.binary)],
                       check=True, capture_output=True)
        inc = Path(cls.tmp.name) / "fake_inc"
        inc.mkdir()
        (inc / "esp_err.h").write_text(
            "#pragma once\ntypedef int esp_err_t;\n#define ESP_OK 0\n"
            "#define ESP_FAIL -1\n#define ESP_ERR_INVALID_STATE 0x103\n#define ESP_ERR_NOT_FINISHED 0x109\n")
        (inc / "esp_lcd_panel_io.h").write_text(
            "#pragma once\n#include <stddef.h>\n#include \"esp_err.h\"\n"
            "typedef struct esp_lcd_panel_io_t esp_lcd_panel_io_t;\n"
            "typedef esp_lcd_panel_io_t *esp_lcd_panel_io_handle_t;\n")
        (inc / "esp_lcd_panel_io_interface.h").write_text(
            "#pragma once\n#include \"esp_lcd_panel_io.h\"\n"
            "struct esp_lcd_panel_io_t {\n"
            "    esp_err_t (*rx_param)(esp_lcd_panel_io_t *io, int lcd_cmd, void *param, size_t param_size);\n};\n")
        (inc / "esp_lcd_touch.h").write_text(
            "#pragma once\n#include <stdint.h>\n#include \"esp_err.h\"\n#include \"esp_lcd_panel_io.h\"\n"
            "#define GPIO_NUM_NC (-1)\n#define CONFIG_ESP_LCD_TOUCH_MAX_POINTS 5\n"
            "typedef struct { uint16_t x, y, strength; uint8_t track_id; } esp_lcd_touch_point_data_t;\n"
            "typedef struct { int int_gpio_num; } esp_lcd_touch_config_t;\n"
            "typedef struct { esp_lcd_touch_config_t config; esp_lcd_panel_io_handle_t io; } esp_lcd_touch_t;\n"
            "typedef esp_lcd_touch_t *esp_lcd_touch_handle_t;\n"
            "esp_err_t esp_lcd_touch_read_data(esp_lcd_touch_handle_t tp);\n"
            "esp_err_t esp_lcd_touch_get_data(esp_lcd_touch_handle_t tp, esp_lcd_touch_point_data_t *data, uint8_t *cnt, uint8_t max);\n")
        (inc / "lvgl.h").write_text(
            "#pragma once\n#include <stdint.h>\n"
            "#define LV_INDEV_STATE_RELEASED 0\n#define LV_INDEV_STATE_PRESSED 1\n"
            "typedef struct { int32_t x, y; } lv_point_t;\n"
            "typedef struct { int unused; } lv_display_t;\n"
            "typedef struct { int unused; } lv_indev_t;\n"
            "typedef struct { lv_point_t point; int state; } lv_indev_data_t;\n"
            "typedef void (*lv_indev_read_cb_t)(lv_indev_t *indev, lv_indev_data_t *data);\n"
            "lv_indev_t *lv_indev_active(void);\n"
            "void lv_indev_wait_release(lv_indev_t *indev);\n"
            "void lv_indev_set_read_cb(lv_indev_t *indev, lv_indev_read_cb_t cb);\n")
        (inc / "muse_input.h").write_text(
            "#pragma once\n#include <stdbool.h>\n"
            "void muse_input_touch_read_failed(bool failed);\n"
            "void muse_input_touch_mark_lost(void);\n"
            "void muse_input_touch_unread(void);\n")
        t = Path(cls.tmp.name) / "core2_touch.c"
        t.write_text(TOUCH_HARNESS % {
            "board": "\n".join(function(board, name) for name in ("touch_read", "display_start")),
        })
        cls.touch = t.with_suffix("")
        subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                        f"-I{inc}", f"-I{ROOT / 'components/muse/boards'}",
                        str(t), "-o", str(cls.touch)],
                       check=True, capture_output=True)
        zones = "\n".join(re.findall(r"^#define TP_(?:Y_ZONE|X_THIRD) .*", board, re.M))
        z = Path(cls.tmp.name) / "core2_btnb.c"
        z.write_text(BTNB_HARNESS % {"defines": defines + "\n" + pek_define + "\n" + timeout_define + "\n" + zones,
                                     "board": "\n".join(function(board, name) for name in
                                                        ("axp_read", "pek_read", "tp_zone", "poll_buttons"))})
        cls.btnb = z.with_suffix("")
        subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall",
                        "-Wextra", "-Werror", str(z), "-o", str(cls.btnb)],
                       check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_latched_short_and_long_power_events(self):
        subprocess.run([str(self.binary), "0"], check=True)

    def test_touch_hold_release_and_read_failure(self):
        subprocess.run([str(self.binary), "1"], check=True)

    def test_pmu_errors_never_trigger_unacknowledged_shutdown(self):
        subprocess.run([str(self.binary), "2"], check=True)

    def test_touch_strip_is_excluded_from_lvgl(self):
        subprocess.run([str(self.touch), "1"], check=True)

    def test_screen_tap_works_after_btnb_press(self):
        subprocess.run([str(self.touch), "0"], check=True)

    def test_each_press_reports_where_it_was_last_seen_up(self):
        subprocess.run([str(self.binary), "4"], check=True)

    def test_a_tap_while_the_pmu_isnt_answering_is_seen(self):
        subprocess.run([str(self.binary), "5"], check=True)

    def test_btnb_is_pressed_only_by_a_finger_that_went_down_on_it(self):
        subprocess.run([str(self.btnb)], check=True)
