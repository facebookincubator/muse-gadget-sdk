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

"""What the panel's touches may reach, checked in the source:

- A phone's app (the BLE touch sink) gets only the touches on what it may see: a UI stream's picture, or the face
  with nothing over it. Settings, its keyboard, the passcode and the menu never reach it, and the log never says
  where a touch was.
- One tap on the card's Confirm pairs (a first setup or a re-setup, any tap); a tap elsewhere ends the prompt. The
  update card's Confirm takes a finger only, in a release build.
"""

import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"


def body(text: str, head: str) -> str:
    i = text.index(head)
    return text[i:text.index("\n}\n", i)]


class ThePhoneGetsOnlyTheFacesTouches(unittest.TestCase):
    def test_the_sink_asks_first(self) -> None:
        touch = (MUSE / "muse_touch.c").read_text()
        feed = body(touch, "static void feed(const lv_indev_data_t *d)\n{")
        self.assertLess(feed.index("if (!ui_stream() && shareable && !shareable()) {"), feed.index("sink->sample("))
        ui = (MUSE / "muse_ui.c").read_text()
        self.assertIn("muse_touch_set_shareable(touch_shareable);", ui)
        share = body(ui, "static bool touch_shareable(void)\n{")
        for part in ("muse_ui_face_active()", "!muse_menu_is_open()", "!muse_passcode_ui_covering()",
                     "!muse_passcode_ui_locked_face()"):
            self.assertIn(part, share)

    def test_no_coordinates_in_the_log(self) -> None:
        ble = (ROOT / "components" / "muse_gadget_ble" / "mg_ble.c").read_text()
        self.assertNotIn('"touch %s at %u,%u"', ble)


class OneTapOnConfirmPairsAndATapElsewhereDoesNothing(unittest.TestCase):
    """A setup or a re-setup is confirmed by one tap on the card's Confirm (a generous hit area), however long: a press
    and its release on the control (a press that slides off confirms nothing); a tap anywhere else does nothing, and the back gesture (a swipe) ends the prompt ("Not now"). In a release build the
    tap is a finger's, never a bench press (over any link), on the setup card's Confirm as on the update card's."""

    def test_the_confirm_paths(self) -> None:
        ui = (MUSE / "muse_ui.c").read_text()
        pair = body(ui, "static void on_pair_ok(lv_event_t *e)\n{")
        self.assertIn("s_ok_down = s_pair_ok != PAIR_OK_NONE && touch_confirms();", pair)   # down on it, real
        self.assertIn("if (code != LV_EVENT_CLICKED || !down || !touch_confirms()) {", pair)   # its release, real
        self.assertLess(pair.index("if (!lv_obj_hit_test(s_pair_code, &pt)) {"),           # lifted on it
                        pair.index("(void)muse_link_touch_press(false, s_ok_seq);"))
        self.assertIn("lv_obj_add_event_cb(s_pair_code, on_pair_ok, LV_EVENT_PRESS_LOST, NULL);", ui)
        # A tap elsewhere does nothing; the back gesture (a swipe) dismisses.
        anyp = body(ui, "static void on_any_press(lv_event_t *e)\n{")
        self.assertNotIn("muse_link_confirm_dismiss", anyp)
        swipe = body(ui, "static void swipe_lift(void)\n{")   # at the swipe's lift (test_pairing_back_gesture)
        self.assertIn("muse_link_confirm_dismiss_touch(s_swipe_seq, &dismissed)", swipe)
        # Every card's Confirm: a finger only, in a release build.
        ok = body(ui, "static bool touch_confirms(void)\n{")
        self.assertIn("#if MUSE_NO_PERSON\n    return true;\n#else\n    return touch_real();", ok)
        self.assertIn("if (!touch_confirms()) {\n            ESP_LOGW(TAG, \"update prompt: a real press is needed\");", anyp)

    def test_the_cable_mirrors_confirm_is_an_injected_touch(self) -> None:
        # The cable mirror's pointer (CONFIG_MUSE_MIRROR) is an indev of its own: a tap on Confirm through it is
        # injected whatever the panel read last (a finger's idle reads). In a release build it confirms nothing; with
        # no person in the loop it counts from its own touch, made now (muse_input_touch_now), never from where the
        # panel's finger was last seen up. The real touch_real, touch_confirms and on_pair_ok, on fake LVGL.
        ui = (MUSE / "muse_ui.c").read_text()
        parts = [ui[ui.index("typedef enum {\n    PAIR_OK_NONE = 0,"):ui.index("static pair_ok_t s_pair_ok;") +
                    len("static pair_ok_t s_pair_ok;")],
                 ui[ui.index("#if CONFIG_MUSE_MIRROR\nstatic lv_indev_t *s_mirror_pointer;"):
                    ui.index("static atomic_bool s_card_shown;")],
                 ui[ui.index("static bool s_ok_down;\nstatic uint32_t s_ok_seq;"):
                    ui.index("/* A card that asks for a press")],
                 ui[ui.index("static void on_pair_ok(lv_event_t *e)"):ui.index("static void set_pair_ok(")]]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define CONFIG_MUSE_MIRROR 1
#define TAG "muse_ui"
#define ESP_LOGW(tag, ...) ((void)(tag))
typedef struct lv_indev { int id; } lv_indev_t;
typedef struct lv_obj { int id; } lv_obj_t;
typedef struct { int x, y; } lv_point_t;
typedef enum { LV_EVENT_PRESSED = 1, LV_EVENT_CLICKED, LV_EVENT_PRESS_LOST } lv_event_code_t;
typedef struct { lv_event_code_t code; } lv_event_t;
static lv_event_code_t lv_event_get_code(lv_event_t *e) { return e->code; }
static lv_indev_t panel, mirror, *active;
static lv_obj_t confirm_disc, *s_pair_code = &confirm_disc;
static lv_indev_t *lv_indev_active(void) { return active; }
static void lv_indev_get_point(lv_indev_t *i, lv_point_t *p) { (void)i; p->x = p->y = 1; }
static bool lv_obj_hit_test(lv_obj_t *o, const lv_point_t *p) { (void)o; (void)p; return true; }
/* The panel: its last read a finger's (no bench press), its finger last seen up under the showing now (5). The
 * mirror's touch is made now: it counts from showing 5 only once the touch has been read under it (now_seq). */
static uint32_t showing = 5, now_seq;
static bool muse_touch_real(void) { return true; }
static uint32_t muse_input_touch_press_seq(void) { return showing; }
static uint32_t muse_input_touch_now(void) { return now_seq; }
static uint32_t muse_link_prompt_seq(void) { return showing; }
static int confirms;
static bool muse_link_touch_press(bool talk_key, uint32_t up_seq) { (void)talk_key; (void)up_seq; confirms++; return true; }
@PARTS@
static void tap(lv_indev_t *via)
{
    active = via;
    lv_event_t e = { LV_EVENT_PRESSED };
    on_pair_ok(&e);
    e.code = LV_EVENT_CLICKED;
    on_pair_ok(&e);
    active = NULL;
}
int main(void)
{
    s_mirror_pointer = &mirror;
    s_pair_ok = PAIR_OK_SETUP;
    tap(&mirror);
    assert(confirms == 0);   /* release: injected; no person: not read under the showing yet */
    now_seq = showing;
    tap(&mirror);
    assert(confirms == (MUSE_NO_PERSON ? 1 : 0));
    tap(&panel);   /* a finger on the panel confirms either way */
    assert(confirms == (MUSE_NO_PERSON ? 2 : 1));
    printf("PASS mirror\n");
    return 0;
}
"""
        import os, shlex, shutil, subprocess, tempfile
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        for no_person in (0, 1):
            with self.subTest(no_person=no_person), tempfile.TemporaryDirectory(prefix="mirror-ok-") as d:
                src = Path(d) / "h.c"
                src.write_text(f"#define MUSE_NO_PERSON {no_person}\n" + harness.replace("@PARTS@", "\n".join(parts)))
                exe = Path(d) / "h"
                r = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", str(src),
                                    "-o", str(exe)], capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                r = subprocess.run([str(exe)], capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertIn("PASS mirror", r.stdout)


if __name__ == "__main__":
    unittest.main()
