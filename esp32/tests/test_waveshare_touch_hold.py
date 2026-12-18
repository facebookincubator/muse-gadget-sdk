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

"""Compile the Waveshare round boards' hold-the-face talk (and the 1.46's PWR key) against LVGL fakes."""
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
BOARDS = ("board_waveshare_s3_146.c", "board_waveshare_s3_143c.c", "board_waveshare_s3_185c.c")
# The 1.85C has no scroll check of its own (its swipe check, case 9, takes a drag off the face).
SCROLL_CHECKED = ("board_waveshare_s3_146.c", "board_waveshare_s3_143c.c")


def function(source, name):
    match = re.search(r"static (?:unsigned|int|void) " + name + r"\([^)]*\)\n\{", source)
    start = match.start()
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
%(defines)s
typedef uint32_t TickType_t;
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define LV_INDEV_STATE_RELEASED 0
#define LV_INDEV_STATE_PRESSED 1
typedef struct { int unused; } lv_indev_t;
typedef struct { int unused; } lv_obj_t;
typedef struct { uint32_t up_seq; } muse_gpio_button_t;
static muse_gpio_button_t s_boot;
__attribute__((unused)) static muse_gpio_button_t s_pwr;   /* the 1.46's PWR key */
static unsigned pwr_edges;
static lv_indev_t indev, *s_touch_indev = &indev;
static lv_obj_t tileview;
static TickType_t now;
static bool pressed, scrolling, volume_swiping, swiping, face = true;
static TickType_t xTaskGetTickCount(void) { return now; }
static unsigned boot_edges;   /* BOOT's edges, each once */
static unsigned muse_gpio_button_poll(muse_gpio_button_t *b) {
    if (b == &s_pwr) return pwr_edges;
    unsigned e = boot_edges; boot_edges = 0; return e;
}
#define muse_input_press_seen_for(events) (events)   /* each key's evidence: not under test here */
static int boot_held_back;   /* BOOT's press reported a poll late, from its own last read up */
__attribute__((unused)) static void muse_input_press_seen_up(uint32_t seq) { (void)seq; boot_held_back++; }
static int lv_indev_get_state(lv_indev_t *i) { (void)i; return pressed; }
__attribute__((unused)) static lv_obj_t *lv_indev_get_scroll_obj(lv_indev_t *i) { (void)i; return scrolling ? &tileview : NULL; }
static bool muse_ui_face_active(void) { return face; }
__attribute__((unused)) static bool muse_ui_volume_swiping(void) { return volume_swiping; }
/* The touch is a swipe (muse_ui_swiping: past the slop, whether or not anything scrolls with it). */
__attribute__((unused)) static bool muse_ui_swiping(void) { return swiping; }
/* A card that asks for a press or a code is up (muse_ui_card_shown), on lv_layer_top over the face tile, which stays
 * the active tile under it. */
static bool card;
__attribute__((unused)) static bool muse_ui_card_shown(void) { return card; }
/* The panel's touch or an injected one (muse_touch.c), and whether an injected press may talk (a no-person image). */
static bool real = true, no_person;
static int talk_downs, talk_ups;
__attribute__((unused)) static bool muse_touch_real(void) { return real; }
__attribute__((unused)) static bool muse_input_talk_ok(bool r) { return no_person || r; }
__attribute__((unused)) static void muse_input_touch_talk(bool down) { down ? talk_downs++ : talk_ups++; }
__attribute__((unused)) static void muse_input_touch_down(void) {}   /* the prompt rule: test_pairing_fresh_press */
%(poll)s
static unsigned step(TickType_t ms) { now += ms; return poll_buttons(); }
static void hold_talks(void) {
    pressed = true;
    assert(step(10) == 0);
    assert(step(400) == 0);
    assert(step(100) == (MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_HELD));
    assert(step(10) == 0);
    pressed = false;
    assert(step(10) == MUSE_BTN_TALK_RELEASE);
}
static void slow_swipe_never_talks(void) {
    pressed = true;
    assert(step(10) == 0);
    scrolling = true;        /* LVGL took the drag before the threshold. */
    assert(step(200) == 0);
    face = false;            /* Settings tile now in view. */
    scrolling = false;       /* Finger rests on the new tile past 500 ms. */
    assert(step(600) == 0);
    face = true;             /* Even dragged back onto the face. */
    assert(step(600) == 0);
    pressed = false;
    assert(step(10) == 0);   /* No talk started, so no release either. */
    pressed = true;          /* The next press is a fresh hold. */
    assert(step(10) == 0);
    assert(step(500) == (MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_HELD));
    pressed = false;
    assert(step(10) == MUSE_BTN_TALK_RELEASE);
}
static void volume_drag_never_talks(void) {
    pressed = true;
    assert(step(10) == 0);
    volume_swiping = true;
    assert(step(100) == 0);
    assert(step(600) == 0);
    volume_swiping = false;  /* Remains cancelled for the rest of this touch. */
    assert(step(600) == 0);
    pressed = false;
    assert(step(10) == 0);
    hold_talks();
}
static void off_face_press_never_talks(void) {
    face = false;
    pressed = true;
    assert(step(10) == 0);
    face = true;
    assert(step(1000) == 0);
    pressed = false;
    assert(step(10) == 0);
}
static void pwr_is_power_never_talk(void) {
    pwr_edges = MUSE_BTN_TALK_PRESS;     /* the PWR key's own press edge */
    assert(step(10) == MUSE_BTN_POWER_PRESS);
    pwr_edges = 0;
    assert(step(1000) == 0);
    pwr_edges = MUSE_BTN_TALK_RELEASE;
    assert(step(10) == MUSE_BTN_POWER_RELEASE);
}
/* An injected touch (!IN press=) held on the face: never the gadget's own talk press (the mic gate's, a confirm's). */
static void injected_hold_never_own(void) {
    real = false;
    pressed = true;
    assert(step(10) == 0);
    assert(step(600) == 0);      /* past the threshold: nothing of the board's own */
    assert(talk_downs == 0);     /* a release image: no talk at all */
    pressed = false;
    assert(step(10) == 0 && talk_ups == 0);
    no_person = true;            /* a test or automation image: talks the UI's way, still not own */
    pressed = true;
    assert(step(10) == 0);
    assert(step(600) == 0 && talk_downs == 1);
    pressed = false;
    assert(step(10) == 0 && talk_ups == 1);
    real = true;                 /* a finger's hold is still the gadget's own */
    hold_talks();
    assert(talk_downs == 1 && talk_ups == 1);
}
/* A touch that turns injected before the threshold (a bench press over a finger) isn't own either. */
static void mixed_touch_never_own(void) {
    pressed = true;
    assert(step(10) == 0);
    real = false;
    assert(step(100) == 0);
    real = true;
    assert(step(600) == 0);
    pressed = false;
    assert(step(10) == 0);
}
/* BOOT and the face's hold share one turn: either's press hands it the turn, and only the one holding it ends it. */
static void handed_over_control_ends_nothing(void) {
    boot_edges = MUSE_BTN_TALK_PRESS;     /* BOOT talks */
    assert(step(10) == MUSE_BTN_TALK_PRESS);
    pressed = true;                       /* the face held: it takes the turn */
    assert(step(10) == 0);
    assert(step(500) == (MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_HELD));
    boot_edges = MUSE_BTN_TALK_RELEASE;   /* BOOT let go: the face's turn goes on */
    assert(step(10) == 0);
    pressed = false;                      /* the face's lift ends it */
    assert(step(10) == MUSE_BTN_TALK_RELEASE);

    pressed = true;                       /* the face talks */
    assert(step(10) == 0);
    assert(step(500) == (MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_HELD));
    boot_edges = MUSE_BTN_TALK_PRESS;     /* BOOT takes the turn */
    assert(step(10) == MUSE_BTN_TALK_PRESS);
    pressed = false;                      /* the face's lift: BOOT's turn goes on */
    assert(step(10) == 0);
    boot_edges = MUSE_BTN_TALK_RELEASE;
    assert(step(10) == MUSE_BTN_TALK_RELEASE);
}
/* BOOT pressed in the poll whose face hold matures: one talk press a poll, so the face's hold goes out, and BOOT's at
 * the next poll, from its own evidence, taking the turn; the face's lift then ends nothing, BOOT's release ends it. */
static void boot_and_face_in_one_poll(void) {
    pressed = true;
    assert(step(10) == 0);
    boot_edges = MUSE_BTN_TALK_PRESS;     /* BOOT pressed as the hold passes its threshold */
    assert(step(500) == (MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_HELD));
    assert(step(10) == MUSE_BTN_TALK_PRESS && boot_held_back == 1);
    pressed = false;                      /* the face's lift: BOOT's turn goes on */
    assert(step(10) == 0);
    boot_edges = MUSE_BTN_TALK_RELEASE;
    assert(step(10) == MUSE_BTN_TALK_RELEASE);
}
/* A slow swipe on the face, past the slop with nothing scrolling (the pairing card's back gesture, a drag the tiles
 * don't take), held past the threshold: no hold, so it never talks nor confirms a first setup; its lift is the
 * gesture's. The next touch holds and talks. */
static void slow_swipe_held_never_talks(void) {
    pressed = true;
    assert(step(10) == 0);
    swiping = true;          /* past the slop at 100 ms */
    assert(step(100) == 0);
    assert(step(600) == 0);  /* held well past the threshold */
    pressed = false;
    assert(step(10) == 0);   /* no talk started, so no release either */
    swiping = false;         /* the next touch-down */
    hold_talks();
}
/* A finger held still on a card over the face (the setup card, an update's, the passcode keypad) past the threshold:
 * no hold, so it never talks, nor confirms a first setup or dismisses a re-setup; neither does a touch that went down
 * on the face just before a card rose over it. Once the card is gone, a hold on the face talks. */
static void hold_on_a_card_never_talks(void) {
    card = true;
    pressed = true;
    assert(step(10) == 0);
    assert(step(600) == 0);  /* held still well past the threshold */
    pressed = false;
    assert(step(10) == 0);   /* no talk started, so no release either */
    card = false;
    pressed = true;          /* down on the face */
    assert(step(10) == 0);
    card = true;             /* a card rises over it */
    assert(step(100) == 0);
    assert(step(600) == 0);
    pressed = false;
    assert(step(10) == 0);
    card = false;
    hold_talks();
}
int main(int argc, char **argv) {
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: hold_talks(); break;
    case 1: slow_swipe_never_talks(); break;
    case 2: off_face_press_never_talks(); break;
    case 3: pwr_is_power_never_talk(); break;
    case 4: volume_drag_never_talks(); break;
    case 5: injected_hold_never_own(); break;
    case 6: mixed_touch_never_own(); break;
    case 7: handed_over_control_ends_nothing(); break;
    case 8: boot_and_face_in_one_poll(); break;
    case 9: slow_swipe_held_never_talks(); break;
    case 10: hold_on_a_card_never_talks(); break;
    default: return 2;
    }
    return 0;
}
'''


class WaveshareTouchHold(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or not shutil.which(cc[0]):
            raise unittest.SkipTest("C compiler unavailable")
        cls.tmp = tempfile.TemporaryDirectory()
        header = (ROOT / "components/muse/muse_board.h").read_text()
        btn = "\n".join(re.findall(r"^#define MUSE_BTN_.*", header, re.M))
        cls.binaries = {}
        for name in BOARDS:
            board = (ROOT / "components/muse/boards" / name).read_text()
            hold = re.search(r"^#define TOUCH_HOLD_MS .*", board, re.M)[0]
            c = Path(cls.tmp.name) / name
            c.write_text(HARNESS % {"defines": btn + "\n" + hold,
                                    "poll": function(board, "poll_buttons")})
            binary = c.with_suffix("")
            subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                            str(c), "-o", str(binary)], check=True, capture_output=True)
            cls.binaries[name] = binary

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, case, boards=BOARDS):
        for name, binary in self.binaries.items():
            if name not in boards:
                continue
            with self.subTest(board=name):
                subprocess.run([str(binary), case], check=True)

    def test_hold_on_face_talks_and_release_ends(self):
        self.run_case("0")

    def test_slow_swipe_off_face_never_talks(self):
        self.run_case("1", boards=SCROLL_CHECKED)

    def test_volume_drag_cancels_hold_until_next_touch(self):
        self.run_case("4")

    def test_injected_press_stays_injected(self):
        self.run_case("5")
        self.run_case("6")

    def test_boot_or_the_face_let_go_after_handing_over_the_turn_ends_nothing(self):
        self.run_case("7")

    def test_boot_pressed_in_the_poll_the_face_hold_talks_in_is_not_lost(self):
        self.run_case("8")

    def test_slow_swipe_held_on_the_face_never_talks(self):
        self.run_case("9")

    def test_hold_on_a_card_over_the_face_never_talks(self):
        self.run_case("10")

    def test_press_starting_off_face_never_talks(self):
        self.run_case("2")

    def test_146_pwr_key_is_the_power_button(self):
        self.run_case("3", boards=("board_waveshare_s3_146.c",))
