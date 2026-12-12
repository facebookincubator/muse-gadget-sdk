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
    match = re.search(r"static (?:unsigned|int|void|esp_err_t) " + name + r"\([^)]*\)\n\{", source)
    start = match.start()
    brace = source.index("{", start)
    depth = 1
    end = brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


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
#define BSP_LCD_H_RES 320
#define BSP_LCD_V_RES 240
#define LV_INDEV_STATE_RELEASED 0
#define LV_INDEV_STATE_PRESSED 1
typedef struct { int x, y; } lv_point_t;
typedef struct { int unused; } lv_indev_t;
typedef struct { lv_point_t point; int state; } lv_indev_data_t;
static lv_point_t s_touch_point;
static lv_indev_data_t touch_data;
static void *s_touch;
static void muse_lcd_indev_read(void *tp, lv_indev_data_t *data) {
    (void)tp;
    *data = touch_data;
}
static int unreads;   /* reads that are no lift for pairing (muse_input_touch_unread) */
static void muse_input_touch_unread(void) { unreads++; }
static int loses;     /* screen presses the strip ended as lost (muse_lcd_touch_lose) */
static void muse_lcd_touch_lose(void) { loses++; }
''' + "\n".join(function(board, name) for name in ("axp_read", "pek_read", "poll_buttons", "touch_read")) + r'''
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
static void screen_and_strip(void) {
    lv_indev_t indev = {0};
    lv_indev_data_t out;
    touch_data = (lv_indev_data_t){{319, 239}, LV_INDEV_STATE_PRESSED};
    touch_read(&indev, &out);
    assert(out.state == LV_INDEV_STATE_PRESSED && out.point.x == 319 && out.point.y == 239);
    touch_data = (lv_indev_data_t){{160, 277}, LV_INDEV_STATE_PRESSED};
    touch_read(&indev, &out);
    assert(out.state == LV_INDEV_STATE_RELEASED && out.point.x == 319 && out.point.y == 239);
    assert(unreads == 1 && loses == 1); /* a finger on the strip is no lift of the screen's, and ends its press */
    touch_data.state = LV_INDEV_STATE_RELEASED; /* BSP retains the strip point. */
    touch_read(&indev, &out);
    assert(out.state == LV_INDEV_STATE_RELEASED && out.point.y == 239 && unreads == 1);
    touch_data = (lv_indev_data_t){{100, 120}, LV_INDEV_STATE_PRESSED};
    touch_read(&indev, &out);
    assert(out.state == LV_INDEV_STATE_PRESSED && out.point.x == 100 && out.point.y == 120);
    touch_data = (lv_indev_data_t){{320, 120}, LV_INDEV_STATE_PRESSED};
    touch_read(&indev, &out);
    assert(out.state == LV_INDEV_STATE_RELEASED && out.point.x == 100);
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
    case 3: screen_and_strip(); break;
    case 4: last_seen_up(); break;
    case 5: tap_while_pmu_hangs(); break;
    default: return 2;
    }
    return 0;
}
'''
        c = Path(cls.tmp.name) / "core2_buttons.c"
        c.write_text(source)
        cls.binary = c.with_suffix("")
        subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall",
                        "-Wextra", "-Werror", str(c), "-o", str(cls.binary)],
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
        subprocess.run([str(self.binary), "3"], check=True)

    def test_each_press_reports_where_it_was_last_seen_up(self):
        subprocess.run([str(self.binary), "4"], check=True)

    def test_a_tap_while_the_pmu_isnt_answering_is_seen(self):
        subprocess.run([str(self.binary), "5"], check=True)

    def test_btnb_is_pressed_only_by_a_finger_that_went_down_on_it(self):
        subprocess.run([str(self.btnb)], check=True)
