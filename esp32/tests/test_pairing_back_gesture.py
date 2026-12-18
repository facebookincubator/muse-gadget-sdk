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

"""The pairing prompt's back gesture on a touch board (muse_ui.c's swipe tracker and its indev callbacks): a swipe
dismisses the prompt at its lift, never while its finger is still down (a slow swipe held past LVGL's long press); a
tap does nothing, and a swipe whose finger went down before the prompt was on show dismisses nothing."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include "muse_swipe.h"
typedef int lv_event_t;
typedef struct { int unused; } lv_indev_t;
typedef struct { int32_t x, y; } lv_point_t;
typedef struct { int unused; } lv_timer_t;
#define LV_INDEV_STATE_PRESSED 1
#define MUSE_LINK_CONFIRM 3
#define TAG "muse_ui"
#define ESP_LOGI(tag, ...) ((void)(tag))
static lv_indev_t panel, mirror, *s_indev = &panel;
static lv_point_t finger, pointer;   /* on the panel; the cable mirror's pointer */
static int stops, dismisses, captions, link_state;
static uint32_t showing = 1, press_seq = 1;
static void lv_indev_get_point(lv_indev_t *i, lv_point_t *p) { *p = i == &mirror ? pointer : finger; }
static int lv_indev_get_state(lv_indev_t *i) { (void)i; return LV_INDEV_STATE_PRESSED; }
static void *lv_indev_get_scroll_obj(lv_indev_t *i) { (void)i; return 0; }
static void lv_indev_stop_processing(lv_indev_t *i) { (void)i; stops++; }
static bool touch_real(void);   /* the panel's finger, never the mirror's (muse_ui.c): below */
static uint32_t muse_input_touch_press_seq(void) { return press_seq; }
static uint32_t muse_input_touch_now(void) { return showing; }
static int muse_link_state(void) { return link_state; }
/* As muse_link.c's: only a touch whose finger went down under the showing now dismisses it. */
static bool muse_link_confirm_dismiss_touch(uint32_t up_seq, bool *dismissed) {
    *dismissed = link_state == MUSE_LINK_CONFIRM && up_seq == showing;
    if (*dismissed) { dismisses++; link_state = 0; }
    return link_state == MUSE_LINK_CONFIRM || *dismissed;
}
static void muse_state_set_caption(const char *fmt, ...) { (void)fmt; captions++; }
bool muse_ui_touch_swiped(void);
static int64_t s_press_us;
/* The update card (on_any_press with Bluetooth audio): its Confirm's area, a press on it goes on to the control. */
#define CONFIG_MUSE_GADGET_BLE_AUDIO 1
#define ESP_LOGW(tag, ...) ((void)(tag))
#define LV_OBJ_FLAG_HIDDEN 1
#include <stdatomic.h>
typedef struct { int32_t x1, y1, x2, y2; } lv_area_t;
typedef struct { int unused; } lv_obj_t;
enum { PAIR_OK_NONE, PAIR_OK_SETUP, PAIR_OK_UPDATE };
static int s_pair_ok;
static atomic_bool s_ask_shown;
static lv_obj_t pair_card, pair_code, *s_pair = &pair_card, *s_pair_code = &pair_code;
static bool updating;
static int cancels;
static int64_t esp_timer_get_time(void) { return 0; }
static lv_indev_t *event_indev = &panel;   /* the pointer an indev event came from (its callback's user data) */
static void *lv_event_get_user_data(lv_event_t *e) { (void)e; return event_indev; }
static bool touch_real(void) { return event_indev != &mirror; }   /* lv_indev_active() is the mirror's: injected */
static void lv_obj_get_coords(const lv_obj_t *o, lv_area_t *a) { (void)o; *a = (lv_area_t){ 0, 0, 100, 100 }; }
static bool lv_area_is_point_on(const lv_area_t *a, const lv_point_t *p, int r) {
    (void)r; return p->x >= a->x1 && p->x <= a->x2 && p->y >= a->y1 && p->y <= a->y2;
}
static bool lv_obj_has_flag(const lv_obj_t *o, int f) { (void)o; (void)f; return false; }
static bool touch_confirms(void) { return true; }
static void muse_state_poke(void) {}
static bool muse_local_press_prompting(void) { return updating; }
static void muse_local_press_cancel(const char *why, uint32_t seq) { (void)why; (void)seq; cancels++; }
static void lv_indev_wait_release(lv_indev_t *i) { (void)i; }
'''

CASES = r'''
static lv_event_t long_pressed = 5;
static void down(int x, int y) { finger = (lv_point_t){ x, y }; swipe_down(s_indev); }
static void move(int x, int y) { finger = (lv_point_t){ x, y }; swipe_sample(); }
int main(void) {
    link_state = MUSE_LINK_CONFIRM;
    /* A slow swipe on the prompt, held past LVGL's long press before it lifts: nothing until its lift. */
    down(100, 100);
    move(100, 140);
    move(100, 180);
    on_swipe_click(&long_pressed);                 /* LVGL's long press, the finger still down */
    assert(stops == 1 && !dismisses && link_state == MUSE_LINK_CONFIRM);
    on_any_release(0);                             /* its lift */
    assert(dismisses == 1 && captions == 1 && link_state != MUSE_LINK_CONFIRM);

    /* A tap on the prompt: no swipe, nothing dismissed. */
    link_state = MUSE_LINK_CONFIRM; showing = press_seq = 2;
    down(50, 50);
    move(52, 51);
    on_any_release(0);
    assert(dismisses == 1 && link_state == MUSE_LINK_CONFIRM);

    /* A swipe whose finger went down before the prompt now on show: dismisses nothing at its lift. */
    showing = 3;
    down(50, 50);
    move(50, 120);
    on_any_release(0);
    assert(dismisses == 1 && link_state == MUSE_LINK_CONFIRM);

    /* A swipe on the face, then the update's card: a tap on its Confirm is a tap (its click goes on to the control),
     * never the swipe before the card; a swipe that starts on Confirm is a swipe (no tap). */
    link_state = 0;
    stops = 0;
    down(50, 50);
    move(50, 200);
    on_any_release(0);                             /* a swipe before the card */
    updating = true; s_pair_ok = PAIR_OK_UPDATE; atomic_store(&s_ask_shown, true);
    finger = (lv_point_t){ 50, 50 };
    on_any_press(0);                               /* down on the card's Confirm */
    move(51, 50);
    on_any_release(0);
    static lv_event_t clicked = 7;
    on_swipe_click(&clicked);                      /* its CLICKED: on to Confirm */
    assert(!stops && !cancels);
    on_any_press(0);
    move(50, 120);                                 /* a swipe from Confirm */
    on_any_release(0);
    on_swipe_click(&clicked);
    assert(stops == 1 && !cancels);

    /* The cable mirror's pointer on the setup prompt: a drag is the back gesture too, at its lift (never a tap), and
     * counts from its own seq (made now: an injected touch), never the panel's last press (under an older showing). */
    updating = false; s_pair_ok = PAIR_OK_SETUP;
    link_state = MUSE_LINK_CONFIRM; showing = 4; press_seq = 3; stops = 0;
    event_indev = &mirror;
    finger = (lv_point_t){ 0, 0 };                 /* the panel's last point stays where it was */
    pointer = (lv_point_t){ 50, 50 };
    on_any_press(0);                               /* the mirror's touch-down */
    pointer = (lv_point_t){ 150, 50 };
    swipe_tick(0);                                 /* a sample while it's down */
    on_swipe_click(&clicked);
    assert(stops == 1 && dismisses == 1 && link_state == MUSE_LINK_CONFIRM);
    on_any_release(0);
    assert(dismisses == 2 && link_state != MUSE_LINK_CONFIRM);
    return 0;
}
'''


def block(source, start, end):
    i = source.index(start)
    return source[i:source.index(end, i)]


class BackGesture(unittest.TestCase):
    def test_a_swipe_on_the_prompt_dismisses_at_its_lift_never_while_held(self):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or not shutil.which(cc[0]):
            self.skipTest("C compiler unavailable")
        ui = (MUSE / "muse_ui.c").read_text()
        code = (HARNESS + block(ui, "static void swipe_sample(void);", "/* Every pointer that's down,")
                + block(ui, "/* ---- a swipe that starts on a control", "/* How long the UI has been idle")
                + block(ui, "static void on_any_press(lv_event_t *e)", "#if CONFIG_MUSE_BOARD_WXM_WG1200\n/* A swipe down")
                + CASES)
        with tempfile.TemporaryDirectory() as d:
            path = Path(d)
            (path / "check.c").write_text(code)
            subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-I", str(MUSE),
                            str(path / "check.c"), "-o", str(path / "check")], check=True)
            result = subprocess.run([str(path / "check")], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
