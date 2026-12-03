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

"""One press confirms a Muse Gadget's pairing prompt, a first setup or a re-setup, if it went down after the prompt showed.

Compiles the real debounced GPIO button, talk-button input, Muse's confirm
press and the Link button task, with a gadget build's Link (one press while
the prompt is armed confirms: no hold, no press time, any press) modelled as
link_pairing_confirm_active_session() makes it. A press that went down before
the prompt showed (muse_link_prompt_seq: ordering, not time) confirms
nothing and does nothing else. The Link
button's short press still reports when the button was last seen up (Home
Link's own check, link_pairing.c).
"""
import os
import re
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"


def block(source, start, end):
    i = source.index(start)
    return source[i:source.index(end, i)]


MUSE_HARNESS = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define MUSE_BTN_TALK_PRESS 1u
#define MUSE_BTN_TALK_RELEASE 2u
#define MUSE_BTN_TALK_HELD (1u << 17)
typedef int gpio_num_t;
typedef struct { gpio_num_t gpio; bool active_high; bool pressed; uint8_t stable; uint32_t up_seq; } muse_gpio_button_t;
static int64_t clock_us;
static int level;                       /* the button's pin */
static int gpio_get_level(gpio_num_t gpio) { (void)gpio; return level; }
static int64_t esp_timer_get_time(void) { return clock_us; }
static bool asleep, menu_open, passcode_cover;
static int wakes;
/* after_check: another task's step, run once at the next asleep check (a press's or a dismiss's, just after its
 * order check under the prompt's lock, before it acts). */
static void (*after_check)(void);
static bool muse_state_asleep(void) {
    void (*race)(void) = after_check;
    after_check = NULL;
    if (race) race();
    return asleep;
}
static void muse_state_set_asleep(bool on) { (void)on; }
static int pokes;
static void muse_state_poke(void) { pokes++; }
static bool muse_menu_is_open(void) { return menu_open; }
static void muse_menu_key(int key) { (void)key; }
static void set_asleep(bool on, const char *why) {
    (void)why;
    if (asleep && !on) wakes++;
    asleep = on;
}
static bool muse_passcode_ui_covering(void) { return passcode_cover; }
enum { MUSE_MENU_SELECT, MUSE_PTT_DOWN, MUSE_PTT_UP };
static int downs, ups;
static void post(int type, bool wake) { (void)wake; downs += type == MUSE_PTT_DOWN; ups += type == MUSE_PTT_UP; }
static int fake_mic(void) { return 0; }
#include "muse_capacitive_touch.h"
static struct {
    bool (*poll_capacitive_touch)(muse_capacitive_frame_t *);
    int (*audio_init)(void), (*mic_init)(void);
    bool keyboard, touch;
    const char *talk_button;
    unsigned (*poll_buttons)(void);
    bool pairing_on_screen, app_touch_exit;
} board = {
    .mic_init = fake_mic, .talk_button = "boot" }, *muse_board = &board;
static bool s_talk_down;
#define MUSE_PASS_WHY_TALK 2
static bool muse_passcode_locked_at_press(void) { return false; }   /* test_muse_passcode covers the lock */
static void muse_passcode_request_keypad(int why) { (void)why; }

/* Link (link_pairing.c, modelled): a pairing waiting for its press (confirm_required), its prompt armed, and its
 * armings counted (link_pairing_confirm_seq): a press confirms only if Muse passes the arming it was seen up under,
 * the current one (test_link_pairing_handshake runs the real rule). On a set-up gadget outside setup mode the talk
 * key's press only dismisses it (test_link_gadget_setup runs app.c's). */
typedef enum { MUSE_LINK_BOOT, MUSE_LINK_UNPAIRED, MUSE_LINK_PAIRING, MUSE_LINK_CONFIRM } muse_link_state_t;
static volatile muse_link_state_t s_state = MUSE_LINK_BOOT;
void muse_link_set_state(muse_link_state_t state);
static bool pending, armed, set_up, setup_mode;
static uint32_t link_arms;
static int confirms, dismisses;
static void link_ends(void) { pending = armed = false; muse_link_set_state(MUSE_LINK_PAIRING); }
static bool link_press(uint32_t confirm_seq, bool talk_key) {
    if (!pending) return false;
    if (talk_key && set_up && !setup_mode) { dismisses++; link_ends(); return true; }
    if (armed && confirm_seq == link_arms) { confirms++; link_ends(); }
    return true;
}
static uint32_t link_confirm_seq(void) { return link_arms; }
static bool link_session_confirmed(void) { return confirms > 0; }
/* Not now: only the prompt of the arming the back gesture was checked against (confirm_seq), as a press confirms. */
static bool link_dismiss(uint32_t confirm_seq) {
    if (!pending || confirm_seq != link_arms) return false;
    dismisses++;
    link_ends();
    return true;
}
static void muse_state_set_caption(const char *fmt, ...) { (void)fmt; }
typedef struct {
    bool (*talk_press)(uint32_t confirm_seq, bool talk_key);
    bool (*confirm_dismiss)(uint32_t confirm_seq);
    uint32_t (*confirm_seq)(void);
    bool (*session_confirmed)(void);
} muse_link_ops_t;
static const muse_link_ops_t ops = { .talk_press = link_press, .confirm_dismiss = link_dismiss,
                                     .confirm_seq = link_confirm_seq, .session_confirmed = link_session_confirmed },
                             *s_ops = &ops;
static const char *TAG = "muse_link";
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGD(tag, ...) ((void)(tag))
'''

MUSE_CASES = r'''
static muse_gpio_button_t btn = { .gpio = 0, .active_high = false, .pressed = false };
static unsigned key_poll(void) { return muse_gpio_button_poll(&btn); }
/* A source with no up samples of its own (a latched edge, a queued event): its press, first seen at a poll. */
static unsigned latched;
static unsigned latched_poll(void) { unsigned e = latched; latched = 0; return e; }
/* One poll of the input task (poll_keys(), then the talk key's path). */
static void poll_once(void) {
    uint32_t up;
    unsigned ev = poll_keys(&up);
    s_up_seq = s_key_up_seq = up;
    s_up_touch = false;
    if (ev) talk_button(ev);
}
/* The input task's 10 ms poll, from `from` to `to` ms. */
static void run(int64_t from, int64_t to) {
    for (int64_t ms = from; ms < to; ms += 10) {
        clock_us = ms * 1000;
        poll_once();
    }
}
/* Link arms its prompt (the state becomes MUSE_LINK_CONFIRM; a screen draws it), then its first frame on the
 * screen arms Muse's showing; another phone's takeover arms a new one under the prompt already up. */
static void prompt_up(void) { link_arms++; pending = armed = true; muse_link_set_state(MUSE_LINK_CONFIRM); }
static void prompt_shows(void) { muse_link_prompt_shown(); }
static void prompt(int64_t ms) { (void)ms; prompt_up(); prompt_shows(); }
/* A touch talk press last seen up at `up`, reported now as `ev`. */
static void touch(unsigned ev, uint32_t up) { s_up_seq = up; s_up_touch = true; talk_button(ev); }
/* A touch read (muse_touch.c's), then what the input task does with the touch's talk events. */
static void touch_read(bool down) {
    muse_input_touch_sample(down, muse_link_prompt_seq());
    muse_input_touch_talk(down);
    unsigned ev = atomic_exchange(&s_touch_talk_events, 0);
    if (ev & MUSE_BTN_TALK_PRESS) {
        s_up_seq = atomic_load(&s_touch_down_seq);
        s_up_touch = true;
    }
    talk_button(ev);
}
static void reset(void) {
    memset(&btn, 0, sizeof(btn)); level = 1; board.touch = false; board.poll_buttons = key_poll;
    s_talk_down = false;
    muse_link_set_prompt_ui();
    muse_link_set_state(MUSE_LINK_UNPAIRED);
    pending = armed = set_up = setup_mode = false; confirms = downs = ups = dismisses = 0;
    asleep = menu_open = passcode_cover = false; wakes = 0;
    run(0, 50); talk_button(MUSE_BTN_TALK_RELEASE);   /* clear talk_input's swallow */
}

/* Pressed just before the prompt: the press is still debouncing when the prompt arms and is reported after it, but
 * its key was last seen up before the prompt showed: it confirms nothing and never talks; the next press does. */
static void debouncing_when_the_prompt_arms(void) {
    reset();
    run(50, 1000);
    level = 0;                 /* the press starts */
    run(1000, 1010);           /* one sample in */
    prompt(1005);
    run(1010, 1500);           /* its edge lands at 1020 ms, after the prompt */
    assert(!confirms && pending && !downs);
    level = 1; run(1500, 1600);
    assert(!ups && !s_talk_down);
    level = 0; run(1600, 1700);
    assert(confirms == 1 && !pending && !downs);
}

/* The input task stalls: a press made before the prompt is reported after it (a debounced key, and a source with
 * no up samples whose press is first seen at the next poll): neither confirms; the next press does. */
static void stalled_input(void) {
    reset();
    run(50, 1000);
    level = 0;                 /* pressed at 1000 ms; no poll runs until 1500 ms */
    prompt(1100);
    run(1500, 1600);
    assert(!confirms && pending && !downs);
    level = 1; run(1600, 1700);
    level = 0; run(1700, 1800);
    assert(confirms == 1 && !pending);

    reset();
    board.poll_buttons = latched_poll;
    run(50, 1000);             /* polls with nothing pending */
    latched = MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE;   /* a click latched at 1000 ms */
    prompt(1100);
    run(1500, 1510);           /* the poll after the stall sees it */
    assert(!confirms && pending && !downs && !ups);
    latched = MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE;   /* the next click, after a poll that saw nothing */
    run(1510, 1520);
    assert(confirms == 1 && !pending);
}

/* Held from before the prompt (a voice note): no press edge while the prompt
 * is up, so nothing confirms until the next press, which does. */
static void quick_release_and_press(void) {
    reset();
    level = 0; run(50, 1000);  /* pressed and held: a voice note */
    assert(downs == 1);
    prompt(1000);
    run(1000, 1050);
    assert(!confirms && pending);
    level = 1; run(1050, 1100);
    assert(ups == 1);
    level = 0; run(1100, 1150);
    assert(confirms == 1 && downs == 1);
}

/* The usual case: the prompt, then a press; and one made in the first poll after it shows. */
static void press_after_the_prompt(void) {
    reset();
    prompt(1000);
    run(50, 1400);
    level = 0; run(1400, 1500);
    assert(confirms == 1 && !downs);
    level = 1; run(1500, 1600);
    assert(!ups && !s_talk_down);

    reset();
    run(50, 1000);
    prompt(1005);
    run(1010, 1020);              /* the first poll after it reads the key up */
    level = 0; run(1020, 1100);   /* pressed at once */
    assert(confirms == 1 && !downs);
}

/* The app view's Close control alone (app_touch_exit) leaves pairing to the
 * press, as on any board. */
static void close_control_only(void) {
    reset();
    board.app_touch_exit = true;
    prompt(1000);
    run(50, 1400);
    level = 0; run(1400, 1500);
    assert(confirms == 1 && !downs);
}

/* A board that confirms on its screen (pairing_on_screen): a press confirms
 * nothing and doesn't talk, and the prompt waits for its Confirm. */
static void screen_confirm_only(void) {
    reset();
    board.pairing_on_screen = true;
    prompt(1000);
    run(50, 1400);
    level = 0; run(1400, 1500);
    assert(!confirms && pending && !downs);
    level = 1; run(1500, 1600);
    assert(!ups && pending);
}

/* Another phone's prompt replaces the first while a press debounces: that press confirms neither (it was seen up
 * under the first); a press after the new prompt shows confirms the new one. */
static void replaced_prompt(void) {
    reset();
    prompt(1000);
    run(50, 1400);
    level = 0; run(1400, 1410);
    prompt(1415);              /* another phone, mid-debounce */
    run(1410, 1600);
    assert(!confirms && pending);
    level = 1; run(1600, 1700);
    level = 0; run(1700, 1800);
    assert(confirms == 1 && !pending);

    /* Link's takeover under a prompt still on show (no new frame yet): disarmed until it shows again. */
    reset();
    prompt(1000);
    run(50, 1400);
    prompt_up();               /* Link arms the new one; Muse's showing is the old one's */
    level = 0; run(1400, 1500);
    assert(!confirms && pending);
    prompt_shows();
    level = 1; run(1500, 1600);
    level = 0; run(1600, 1700);
    assert(confirms == 1 && !pending);
}

/* A finger held on the face, reported once the hold passes 500 ms
 * (MUSE_BTN_TALK_HELD): down before the prompt showed, it confirms nothing
 * and never talks; down after, it's one press and confirms. */
static void held_face(void) {
    reset();
    uint32_t up = muse_link_prompt_seq();   /* the finger went down at 1000 ms */
    prompt(1100);
    clock_us = 1500 * 1000; touch(MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_HELD, up);
    assert(!confirms && pending && !downs);
    clock_us = 2000 * 1000; touch(MUSE_BTN_TALK_RELEASE, up);
    assert(!ups && pending);
    up = muse_link_prompt_seq();            /* up again until 2100 ms, the prompt up */
    clock_us = 2600 * 1000; touch(MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_HELD, up);
    assert(confirms == 1 && !pending && !downs);
    clock_us = 3000 * 1000; touch(MUSE_BTN_TALK_RELEASE, up);
    assert(!ups);
}

/* A touch's talk press that went down before the prompt showed but reaches
 * the input task after it (its events are drained a poll later): it confirms
 * nothing and never talks; a key pressed once the prompt is up still does. */
static void drained_touch(void) {
    reset();
    uint32_t up = muse_link_prompt_seq();
    prompt(1000);
    clock_us = 1010 * 1000; touch(MUSE_BTN_TALK_PRESS, up);
    assert(!confirms && pending && !downs);
    clock_us = 1200 * 1000; touch(MUSE_BTN_TALK_RELEASE, up);
    assert(!ups && pending);
    run(1200, 1400);
    level = 0; run(1400, 1500);
    assert(confirms == 1 && !pending && !downs);
}

/* The touch reads: a touch whose last read with no finger came before the prompt showed confirms nothing, even when
 * the read that sees it down comes after; the next touch, seen up after it, confirms. */
static void touch_reads(void) {
    reset();
    touch_read(false);         /* a read with no finger, before the prompt */
    prompt(1000);
    touch_read(true);          /* the next read sees it down */
    touch_read(true);
    assert(!confirms && pending && !downs);
    touch_read(false);
    assert(!ups && pending);
    touch_read(true);
    assert(confirms == 1 && !pending && !downs);
    touch_read(false);
    assert(!ups);
}

/* Before the prompt's first frame (it isn't armed yet): a key's edge, a touch's down and a confirm key's press
 * confirm nothing and never talk, held on into the prompt and let go there; the next press, once it shows,
 * confirms. */
static void before_the_first_frame(void) {
    reset();
    prompt_up();
    level = 0; run(50, 150);         /* the edge lands before the first frame */
    assert(!confirms && pending && !downs);
    prompt_shows();
    run(150, 300);
    level = 1; run(300, 400);
    assert(!confirms && pending && !ups && !s_talk_down);
    level = 0; run(400, 500);
    assert(confirms == 1 && !pending && !downs);
    level = 1; run(500, 600);
    assert(!ups);

    reset();
    prompt_up();
    uint32_t up = muse_link_prompt_seq();   /* a touch down before the first frame */
    prompt_shows();
    clock_us = 1010 * 1000; touch(MUSE_BTN_TALK_PRESS, up);
    clock_us = 1200 * 1000; touch(MUSE_BTN_TALK_RELEASE, up);
    assert(!confirms && pending && !downs && !ups);
    clock_us = 1300 * 1000; touch(MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE, muse_link_prompt_seq());
    assert(confirms == 1 && !pending && !downs && !ups);

    reset();
    set_up = true;                   /* a re-setup's confirm key (the second key, the Confirm disc) */
    prompt_up();
    clock_us = 1010 * 1000; assert(muse_link_confirm_key_press(muse_link_prompt_seq()) && !confirms && pending);
    up = muse_link_prompt_seq();
    prompt_shows();
    assert(muse_link_confirm_key_press(up) && !confirms && pending);   /* seen up before it showed */
    clock_us = 1300 * 1000; assert(muse_link_confirm_key_press(muse_link_prompt_seq()) && confirms == 1 && !dismisses);
}

/* Screen confirmation: touch taps report press and release together
 * (muse_input_touch_talk()), and the prompt's Confirm calls
 * muse_link_confirm_key_press(). One tap confirms, however soon after the
 * prompt, a first setup or a re-setup. */
static void screen_taps(void) {
    reset();
    prompt(1000);
    clock_us = 1010 * 1000; touch(MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE, muse_link_prompt_seq());
    assert(confirms == 1 && !downs && !ups);

    reset();
    set_up = true;   /* a re-setup: the Confirm tap (a confirm key) confirms it */
    prompt(1000);
    clock_us = 1010 * 1000;
    assert(muse_link_confirm_key_press(muse_link_prompt_seq()) && confirms == 1 && !dismisses);
    assert(!muse_link_confirm_key_press(muse_link_prompt_seq()));   /* nothing waits: the press is the board's */
}

/* A stranger raised a re-setup prompt on a set-up gadget: the owner's talk
 * press only dismisses it, never confirms, and is never a turn; the second
 * key (a confirm key) confirms it. */
static void resetup_talk_dismisses(void) {
    reset();
    set_up = true;
    prompt(1000);
    run(50, 1400);
    level = 0; run(1400, 1500);
    level = 1; run(1500, 1600);
    assert(dismisses == 1 && !confirms && !pending && !downs && !ups);

    reset();
    set_up = true;
    prompt(1000);
    clock_us = 1300 * 1000;
    assert(muse_link_confirm_key_press(muse_link_prompt_seq()) && confirms == 1 && !dismisses);
}

/* In setup mode (a board whose only key is its talk key, pressed at power-on)
 * the talk key confirms a re-setup as a first setup is: one short press
 * confirms (and doesn't talk); so does one long one. */
static void resetup_one_press(void) {
    reset();
    set_up = setup_mode = true;
    prompt(1000);
    run(50, 1400);
    level = 0; run(1400, 1500);
    level = 1; run(1500, 1600);
    assert(confirms == 1 && !dismisses && !pending && !downs && !ups);

    reset();
    set_up = setup_mode = true;
    prompt(1000);
    run(50, 1400);
    level = 0; run(1400, 6000);    /* held 4.6 s: still one press */
    assert(confirms == 1 && !pending && !downs);
    level = 1; run(6000, 6100);
    assert(!ups && !s_talk_down);
}

/* A touch board, first setup: the talk key's press confirms too; the back gesture (muse_ui.c's swipe) ends the prompt:
 * Not now, only if its finger went down after the prompt was on show (where the touch was last read lifted, as a tap's
 * order): a swipe whose finger was down from before is the prompt's and dismisses nothing, nor does one on a dark
 * screen (it wakes it). */
static void dismiss_on_a_touch_board(void) {
    reset();
    board.touch = true;
    bool dismissed;
    muse_input_touch_sample(false, muse_link_prompt_seq());
    muse_input_touch_sample(true, muse_link_prompt_seq());   /* the finger down before the prompt */
    prompt(1000);
    assert(muse_link_confirm_dismiss_touch(muse_input_touch_press_seq(), &dismissed) && !dismissed);
    assert(!dismisses && pending);
    muse_input_touch_sample(false, muse_link_prompt_seq());  /* lifted under the prompt */
    asleep = true;
    muse_input_touch_sample(true, muse_link_prompt_seq());
    assert(muse_link_confirm_dismiss_touch(muse_input_touch_press_seq(), &dismissed) && !dismissed);
    assert(!dismisses && pending);                           /* woken only (muse_state_set_asleep(false)) */
    asleep = false;
    muse_input_touch_sample(false, muse_link_prompt_seq());
    muse_input_touch_sample(true, muse_link_prompt_seq());   /* a swipe begun after the prompt was on show */
    clock_us = 1300 * 1000;
    assert(muse_link_confirm_dismiss_touch(muse_input_touch_press_seq(), &dismissed) && dismissed);
    assert(dismisses == 1 && !pending && !confirms);
    assert(!muse_link_confirm_dismiss_touch(muse_input_touch_press_seq(), &dismissed) && !dismissed);   /* none up */
    muse_input_touch_sample(false, muse_link_prompt_seq());
    prompt(2000);
    run(50, 1400);
    level = 0; run(1400, 1500);
    assert(confirms == 1 && dismisses == 1);
}

/* Another phone's takeover arms a new prompt under the one on show (Link's next arming) just after the back gesture
 * was checked against the prompt it saw, before it reaches Link: it ends only that prompt, so the takeover's stays up
 * and waits for its own press; the next swipe, begun under it, dismisses it. */
static void takeover_arms(void) { link_arms++; pending = armed = true; }
static void dismiss_bound_to_the_prompt_it_checked(void) {
    reset();
    board.touch = true;
    bool dismissed;
    muse_input_touch_sample(false, muse_link_prompt_seq());
    prompt(1000);
    muse_input_touch_sample(false, muse_link_prompt_seq());   /* lifted under the prompt */
    muse_input_touch_sample(true, muse_link_prompt_seq());    /* a swipe begun under it */
    after_check = takeover_arms;
    assert(muse_link_confirm_dismiss_touch(muse_input_touch_press_seq(), &dismissed) && !dismissed);
    assert(!after_check && !dismisses && pending && armed && !confirms);
    muse_link_set_state(MUSE_LINK_CONFIRM);   /* the takeover's prompt: Muse's showing follows its arming */
    muse_link_prompt_shown();
    armed_poll();
    muse_input_touch_sample(false, muse_link_prompt_seq());
    muse_input_touch_sample(true, muse_link_prompt_seq());
    assert(muse_link_confirm_dismiss_touch(muse_input_touch_press_seq(), &dismissed) && dismissed);
    assert(dismisses == 1 && !pending && !confirms);
}

#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
static two_pad_gestures_t gesture;
#include "boards/vocat_touch_profile.h"

static uint32_t pad_benchmark[2];
static unsigned scan(int ms, unsigned a, unsigned b, bool gap) {
    clock_us += (int64_t)ms * 1000;
    const uint32_t raw[] = {40000 + a, 50000 + b};
    two_pad_update(&gesture, &vocat_pad_calibration, &two_pad_default_policy, raw, pad_benchmark, clock_us, gap, &next_frame);
    frame_ready = true;
    return poll_capacitive_input();
}

static void cap_reset(void) {
    reset();
    board.pairing_on_screen = board.app_touch_exit = true;
    board.poll_capacitive_touch = fake_capacitive_touch;
    gesture = (two_pad_gestures_t){0};
    pad_benchmark[0] = 40000; pad_benchmark[1] = 50000;
    s_capacitive_talk_edges = 0;
    s_capacitive_talk_down = false;
    capacitive_stop(NULL);
    cap_event_count = volume_changes = call_volume_changes = 0;
    owner_call = card_shown = false;
    speaker_on = true;
    volume = call_volume = 50;
    volume_hint = -1;
    for (unsigned i = 0; i < 32; ++i) scan(6, i%3, i%5, false);
    assert(gesture.calibrated);
}
static unsigned lift(void) { scan(20,0,0,false); return scan(40,0,0,false); }

static unsigned sample_boot(int pin_level) {
    level = pin_level;
    unsigned events = 0;
    for (int i = 0; i < DEBOUNCE_SAMPLES; i++) events |= poll_buttons();
    return events;
}

static void vocat_pads(void) {
    cap_reset();
    prompt(1000);
    scan(10,4900,2000,false);
    unsigned down = scan(500,4900,2000,false);
    assert(down == MUSE_BTN_TALK_PRESS);
    talk_button(down);
    /* Lifting the front pad sends, though the touched rear still couples
     * into it. */
    assert(scan(20,4900,14000,false) == 0);
    assert(scan(20,700,14000,false) == 0);
    unsigned up = scan(40,700,14000,false);
    assert(up == MUSE_BTN_TALK_RELEASE);
    talk_button(up);
    assert(lift() == 0 && !next_frame.slider_held);
    assert(pending && !confirms && !downs && !volume_changes);
    assert(sample_boot(0) == 0 && pending && !confirms); /* recessed BOOT */
    assert(muse_link_confirm_key_press(muse_link_prompt_seq()) && confirms == 1);
    assert(sample_boot(1) == 0);
}

static void flick(bool reverse) {
    scan(20,reverse ? 200 : 2100,reverse ? 7800 : 600,false);
    scan(12,1300,3200,false);
    scan(12,reverse ? 2100 : 200,reverse ? 600 : 7800,false);
    lift();
}

static void vocat_cap_swipes(void) {
    cap_reset();
    flick(false);
    assert(volume == 56 && volume_changes == 1 && !s_capacitive_talk_edges);
    owner_call = true;
    flick(true);
    assert(call_volume == 44 && call_volume_changes == 1);
}

static void vocat_cap_app_events(void) {
    cap_reset();
    assert(capacitive_start(NULL,0) == 0);
    scan(10,4500,1000,false);
    scan(15,4500,1000,false);
    lift();
    assert(cap_event_count == 2 && !strcmp(cap_events[0],"pad_a_press") &&
           !strcmp(cap_events[1],"pad_a_release"));
    scan(15,4500,1000,false);
    capacitive_stop(NULL);
    capacitive_start(NULL,0);
    scan(500,4500,1000,false);
    lift();
    assert(cap_event_count == 2 && volume_changes == 0);
    capacitive_stop(NULL);
    scan(15,4500,1000,false);
    assert(scan(500,4500,1000,false) == MUSE_BTN_TALK_PRESS);
    capacitive_start(NULL,0);
    assert(lift() == MUSE_BTN_TALK_RELEASE && cap_event_count == 2);
}

static void vocat_pad_controls(void) {
    cap_reset();
    capacitive_start(NULL, 25);
    for (int i = 0; i < 100; ++i) scan(6, 450, 1300, false);
    assert(!cap_event_count && !next_frame.slider_held);
    scan(10, 300, 14000, false);
    scan(30, 300, 14000, false);
    lift();
    assert(cap_event_count == 2 && !strcmp(cap_events[0], "pad_b_press") &&
           !strcmp(cap_events[1], "pad_b_release"));
    scan(10, 4900, 5500, false);
    scan(500, 4900, 5500, false);
    assert(cap_event_count == 3 && !strcmp(cap_events[2], "pad_a_press"));
    scan(50, 300, 14000, false);
    scan(60, 4900, 5500, false);
    lift();
    assert(cap_event_count == 4 && !strcmp(cap_events[3], "pad_a_release"));
    capacitive_stop(NULL);
    scan(6, 4500, 500, false);
    scan(20, 4500, 500, false);
    assert(lift() == MUSE_BTN_TALK_PRESS);
    assert(poll_capacitive_input() == MUSE_BTN_TALK_RELEASE);
    assert(pad_and_screen_talk(0, MUSE_BTN_TALK_PRESS) == MUSE_BTN_TALK_PRESS);
    assert(pad_and_screen_talk(MUSE_BTN_TALK_PRESS, MUSE_BTN_TALK_RELEASE) == 0);
    assert(pad_and_screen_talk(MUSE_BTN_TALK_RELEASE, 0) == MUSE_BTN_TALK_RELEASE);
}

static void vocat_cap_guards(void) {
    cap_reset();
    asleep = true;
    flick(false);
    assert(!volume_changes && !wakes);
    asleep = false;
    menu_open = true;
    flick(false);
    menu_open = false;
    card_shown = true; /* a pairing code or an update prompt on screen */
    flick(false);
    card_shown = false;
    passcode_cover = true;
    flick(false);
    passcode_cover = false;
    prompt(1000);
    flick(false);
    assert(!volume_changes && !confirms && volume_hint < 0);
}

/* A flick is the face's volume swipe: heard and shown at once, a step up
 * unmutes, reaching 0 mutes, and the screen stays awake. */
static void vocat_flick_volume(void) {
    cap_reset();
    speaker_on = false;
    pokes = 0;
    flick(false);
    assert(volume > 50 && speaker_on && volume_hint == volume && pokes);
    volume = muse_call_volume_step(0, 1);
    flick(true);
    assert(volume == 0 && !speaker_on && volume_hint == 0);
    flick(true);
    assert(volume == 0 && !speaker_on);
}

static void vocat_cap_drag(void) {
    cap_reset();
    capacitive_start(NULL,25);
    for (int i=0; i<=20; ++i) scan(20, 2700-i*130, 1000+i*390,false);
    assert(next_frame.slider_held && next_frame.slider_position > 8000);
    lift();
    assert(!cap_event_count && !volume_changes);
}

static void vocat_cap_fast(void) {
    cap_reset();
    capacitive_start(NULL,25);
    scan(10,2200,300,false);
    scan(5,0,0,false); /* brief loss between electrodes */
    scan(8,200,7500,false);
    assert(cap_event_count == 0); /* flick commits at lift */
    lift();
    assert(cap_event_count == 1 && !strcmp(cap_events[0],"swipe_a_to_b"));
    scan(10,2200,300,false);
    scan(15,200,7500,false);
    scan(15,3200,500,false); /* return without lifting: position only */
    lift();
    assert(cap_event_count == 1);
    flick(true);
    assert(cap_event_count == 2 && !strcmp(cap_events[1],"swipe_b_to_a"));
    scan(10,2200,300,false);
    scan(10,200,7500,true); /* missing observations */
    lift();
    assert(cap_event_count == 2);
}

/* A short, off-center traverse may only span 30%-70% of the estimated axis. */
static void vocat_partial_axis(void) {
    cap_reset();
    capacitive_start(NULL,25);
    scan(20, 3430, 4770, false);
    scan(20, 2450, 7950, false);
    scan(20, 1470, 11130, false);
    assert(next_frame.slider_held && !cap_event_count);
    lift();
    assert(cap_event_count == 1 && !strcmp(cap_events[0], "swipe_a_to_b"));

    scan(20, 2450, 7950, false); /* centered throughout a pressure increase */
    scan(60, 4900, 15900, false);
    scan(550, 4900, 15900, false);
    lift();
    assert(cap_event_count == 1);
}

static void vocat_flick_duration(void) {
    cap_reset();
    capacitive_start(NULL,25);
    for (int duration = 300; duration <= 301; ++duration) {
        scan(20, 4000, 20, false);
        for (int elapsed = 20; elapsed < 300; elapsed += 20) {
            scan(20, 4000 - elapsed * 10, 20 + elapsed * 36, false);
        }
        scan(duration - 280, 50, 12000, false);
        assert(cap_event_count == (unsigned)(duration - 300));
        lift();
        assert(cap_event_count == 1 && !strcmp(cap_events[0], "swipe_a_to_b"));
    }
}

static void vocat_button_timing(void) {
    cap_reset();
    capacitive_start(NULL,0);
    scan(20, 3600, 1800, false);
    scan(100, 5200, 2200, false); /* increasing stationary pressure */
    scan(349, 5210, 2250, false);
    assert(!cap_event_count);
    scan(1, 5205, 2240, false);
    assert(cap_event_count == 1 && !strcmp(cap_events[0], "pad_a_press"));
    scan(20,0,0,false);
    scan(39,0,0,false);
    assert(next_frame.slider_held && cap_event_count == 1);
    scan(1,0,0,false);
    assert(!next_frame.slider_held && cap_event_count == 2 && !strcmp(cap_events[1], "pad_a_release"));

    scan(20,3600,1800,false); /* a single firm sample cannot generate a tap */
    lift();
    assert(cap_event_count == 2);

    scan(20, 3600, 1800, false);
    scan(200, 5200, 2200, false); /* reset the plateau timer */
    scan(250, 5210, 2250, false);
    assert(cap_event_count == 2);
    lift(); /* A 450 ms contact with no steady hold is still a tap. */
    assert(cap_event_count == 4 && !strcmp(cap_events[2], "pad_a_press") &&
           !strcmp(cap_events[3], "pad_a_release"));
}

/* A held press is reported once its hold is decided: it carries when the
 * contact began, so voice doesn't time the hold again. A tap is reported
 * at its lift, as now. */
static void vocat_held_press_time(void) {
    cap_reset();
    scan(22, 4900, 0, false);
    int64_t touched = clock_us;
    assert(scan(350, 4900, 0, false) == MUSE_BTN_TALK_PRESS);
    assert(s_capacitive_press_at_us == touched);
    assert(lift() == MUSE_BTN_TALK_RELEASE && !s_capacitive_press_at_us);
    scan(22, 4900, 0, false);
    scan(22, 4900, 0, false);
    assert(lift() == MUSE_BTN_TALK_PRESS && !s_capacitive_press_at_us);
    assert(poll_capacitive_input() == MUSE_BTN_TALK_RELEASE);
}

static void vocat_approach_and_gap(void) {
    cap_reset();
    capacitive_start(NULL,25);
    scan(20, 900, 0, false); /* internal reference freezes below public contact */
    assert(gesture.phase == PAD_APPROACH && !next_frame.slider_held);
    pad_benchmark[0] += 900;
    scan(20, 900, 0, false);
    scan(40, 900, 0, false);
    assert(gesture.phase == PAD_IDLE && gesture.reference[0] == pad_benchmark[0]);

    scan(20, 4900, 0, false);
    scan(20, 4900, 0, false);
    uint32_t invalid[] = {0,50000};
    two_pad_update(&gesture, &vocat_pad_calibration, &two_pad_default_policy,
                   invalid, pad_benchmark, clock_us, false, &next_frame);
    scan(600, 4900, 0, false);
    lift();
    assert(!cap_event_count && gesture.phase == PAD_IDLE);

    cap_reset();
    capacitive_start(NULL, 25);
    scan(22, 900, 0, false);
    assert(gesture.phase == PAD_APPROACH && !next_frame.slider_held);
    pad_benchmark[0] += 900;
    scan(22, 900, 0, true);
    scan(22, 900, 0, false);
    scan(22, 900, 0, false);
    assert(gesture.phase == PAD_IDLE && gesture.reference[0] == pad_benchmark[0]);
    scan(22, 900, 11000, false);
    scan(22, 900, 11000, false);
    scan(22, 900, 0, false);
    scan(44, 900, 0, false);
    assert(cap_event_count == 2 && !strcmp(cap_events[0], "pad_b_press") &&
           !strcmp(cap_events[1], "pad_b_release"));
}

static void vocat_idle_gap_then_tap(void) {
    cap_reset();
    capacitive_start(NULL, 25);

    scan(22, 0, 0, true);
    assert(gesture.phase == PAD_IDLE);
    scan(22, 0, 11000, false); /* the tap starts within the lift debounce window */
    assert(next_frame.began && next_frame.slider_held);
    scan(22, 0, 11000, false);
    lift();
    assert(cap_event_count == 2 && !strcmp(cap_events[0], "pad_b_press") &&
           !strcmp(cap_events[1], "pad_b_release"));

    scan(22, 0, 11000, true); /* the first valid scan after a gap sees the tap */
    assert(next_frame.began && next_frame.slider_held);
    scan(22, 0, 11000, false);
    lift();
    assert(cap_event_count == 4 && !strcmp(cap_events[2], "pad_b_press") &&
           !strcmp(cap_events[3], "pad_b_release"));

    const uint32_t invalid[] = {0, 50000};
    clock_us += 22000;
    two_pad_update(&gesture, &vocat_pad_calibration, &two_pad_default_policy,
                   invalid, pad_benchmark, clock_us, false, &next_frame);
    assert(gesture.phase == PAD_IDLE && !next_frame.slider_held);
    scan(22, 0, 11000, false);
    scan(22, 0, 11000, false);
    lift();
    assert(cap_event_count == 6 && !strcmp(cap_events[4], "pad_b_press") &&
           !strcmp(cap_events[5], "pad_b_release"));
}

static void vocat_baseline(void) {
    cap_reset();
    gesture = (two_pad_gestures_t){0};
    for (unsigned i=0; i<31; ++i) scan(6,0,0,false);
    scan(6,5000,8000,false);
    assert(!gesture.calibrated);
    pad_benchmark[0] += 45; pad_benchmark[1] += 600;
    for (unsigned i=0; i<31; ++i) scan(6,45,600,false);
    scan(6,45,600,true);
    assert(!gesture.calibrated);
    for (unsigned i=0; i<31; ++i) scan(6,45,600,false);
    assert(gesture.calibrated && gesture.reference[1] == 50600);
    pad_benchmark[1] += 300;
    scan(6,60,900,false);
    assert(gesture.phase == PAD_IDLE && gesture.reference[1] == 50900);
    scan(6,5000,900,false);
    pad_benchmark[0] += 4500;
    assert(scan(500,5000,900,false) == MUSE_BTN_TALK_PRESS);
    assert(gesture.phase == PAD_BUTTON && gesture.reference[0] == 40045);
    pad_benchmark[0] = 45000;
    assert(scan(20,5000,900,true) == 0);
    assert(scan(550,5000,900,false) == 0);
    assert(gesture.phase == PAD_BUTTON && gesture.reference[0] == 40045);
    assert(lift() == MUSE_BTN_TALK_RELEASE);
    pad_benchmark[0] = 40000;
    assert(scan(6,0,900,false) == 0);
    assert(gesture.phase == PAD_IDLE && gesture.reference[0] == 40000);
}

static void vocat_benchmark_follows_contact(void) {
    cap_reset();
    capacitive_start(NULL,25);
    scan(22,0,6500,false);
    assert(next_frame.slider_held && !cap_event_count);

    for (unsigned i = 1; i <= 25; ++i) {
        pad_benchmark[1] = 50000 + 260 * i;
        scan(22,0,6500,false);
    }
    /* A stationary contact still owns the slider after the benchmark catches up. */
    for (unsigned i = 0; i < 40; ++i) {
        scan(22,0,6500,false);
        assert(next_frame.slider_held && gesture.reference[1] == 50000 && !cap_event_count);
    }
    lift();
    assert(gesture.phase == PAD_IDLE && !next_frame.slider_held && !cap_event_count);
}

static void vocat_check_benchmark_lag(unsigned rise, unsigned lag) {
    cap_reset();
    capacitive_start(NULL, 25);
    scan(22, 0, rise, false);
    scan(350, 0, rise, false);
    assert(cap_event_count == 1 && !strcmp(cap_events[0], "pad_b_press"));
    pad_benchmark[1] = 50000 + rise;
    scan(22, 0, rise, false);
    pad_benchmark[1] = 50000 + lag;
    lift();
    assert(gesture.reference[1] == 50000);
    assert(cap_event_count == 2 && !strcmp(cap_events[1], "pad_b_release"));

    scan(22, 0, rise, false);
    scan(22, 0, rise, false);
    lift();
    assert(cap_event_count == 4 && !strcmp(cap_events[2], "pad_b_press") &&
           !strcmp(cap_events[3], "pad_b_release"));
    pad_benchmark[1] = 50100;
    scan(22, 0, 100, false);
    assert(gesture.reference[1] == 50100 && !next_frame.slider_held);
}

static void vocat_benchmark_lags_after_lift(void) {
    vocat_check_benchmark_lag(11000, 11000);
    vocat_check_benchmark_lag(8100, 1500);

    cap_reset();
    capacitive_start(NULL, 25);
    scan(22, 4900, 1950, false);
    scan(350, 4900, 1950, false);
    assert(cap_event_count == 1 && !strcmp(cap_events[0], "pad_a_press"));
    /* A front hold can also raise the rear benchmark. */
    pad_benchmark[1] += 1950;
    scan(22, 4900, 1950, false);
    lift();
    assert(cap_event_count == 2 && !strcmp(cap_events[1], "pad_a_release"));

    scan(22, 0, 8500, false);
    scan(22, 0, 8500, false);
    lift();
    assert(cap_event_count == 4 && !strcmp(cap_events[2], "pad_b_press") &&
           !strcmp(cap_events[3], "pad_b_release"));

    cap_reset();
    capacitive_start(NULL, 25);
    scan(22, 0, 8500, false);
    scan(22, 0, 8500, false);
    pad_benchmark[1] += 768;
    lift();
    assert(cap_event_count == 2 && !strcmp(cap_events[0], "pad_b_press") &&
           !strcmp(cap_events[1], "pad_b_release"));
    scan(22, 0, 8200, false);
    scan(22, 0, 8200, false);
    lift();
    assert(cap_event_count == 4 && !strcmp(cap_events[2], "pad_b_press") &&
           !strcmp(cap_events[3], "pad_b_release"));
}

/* Runs until the controller has held the new idle level for longer than any
 * hold, plus the lift's debounce. */
static unsigned settle(unsigned a, unsigned b) {
    unsigned edges = 0;
    int64_t until = clock_us + two_pad_default_policy.settle_us + two_pad_default_policy.lift_us;
    while (clock_us <= until) edges |= scan(20, a, b, false);
    return edges;
}

static void tap_b(unsigned a) {
    unsigned before = cap_event_count;
    scan(22, a, 11000, false);
    scan(22, a, 11000, false);
    scan(22, a, 0, false);
    scan(44, a, 0, false);
    assert(cap_event_count == before + 2 && !strcmp(cap_events[before], "pad_b_press") &&
           !strcmp(cap_events[before + 1], "pad_b_release"));
}

/* Pad A's idle level rises under a contact and the controller takes it up:
 * the slider lets go by itself, and the pads work again without a restart. */
static void vocat_absorbed_contact_ends(void) {
    cap_reset();
    capacitive_start(NULL, 25);
    scan(22, 1600, 0, false);
    pad_benchmark[0] = 41600;
    scan(600, 1600, 0, false);
    assert(next_frame.slider_held && !cap_event_count);
    settle(1600, 0);
    assert(!next_frame.slider_held && !cap_event_count && gesture.phase == PAD_IDLE);
    tap_b(1600);
}

/* A talk hold whose pad settles at a higher idle level after the finger
 * lifts: talk ends at the lift, and the next hold talks. */
static void vocat_held_talk_ends_at_new_idle(void) {
    cap_reset();
    scan(22, 4900, 0, false);
    assert(scan(350, 4900, 0, false) == MUSE_BTN_TALK_PRESS);
    pad_benchmark[0] = 40900;
    assert(scan(20, 900, 0, false) == 0);
    assert(scan(40, 900, 0, false) == MUSE_BTN_TALK_RELEASE && !next_frame.slider_held);
    scan(44, 900, 0, false);
    scan(22, 900 + 4900, 0, false);
    assert(scan(350, 900 + 4900, 0, false) == MUSE_BTN_TALK_PRESS);
}

/* A gap cancels a contact; the finger lifts and pad A settles higher. The
 * cancelled gesture holds nothing, so the next tap works at once. */
static void vocat_cancelled_contact_new_idle(void) {
    cap_reset();
    capacitive_start(NULL, 25);
    scan(22, 4900, 0, false);
    scan(22, 4900, 0, true);
    assert(gesture.phase == PAD_WAIT_LIFT && !next_frame.slider_held);
    pad_benchmark[0] = 40900;
    scan(22, 900, 0, false);
    scan(44, 900, 0, false);
    assert(gesture.phase == PAD_IDLE && !cap_event_count);
    tap_b(900);
}

static void vocat_cap_position(void) {
    cap_reset();
    cap_sample_count = 0;
    assert(capacitive_start(NULL, 0) == 0);
    unsigned owner = board_capabilities_capacitive_session();
    board_capabilities_capacitive_sample(owner, true, 2500, 10000);
    float values[2];
    assert(capacitive_read(NULL, values) == 2 && values[0] == 1 && values[1] == 25);
    assert(cap_sample_count == 0);
    assert(capacitive_start(NULL, 25) == 0);
    board_capabilities_capacitive_sample(owner, true, 6000, 20000);
    assert(cap_sample_count == 1 && cap_sample_values[0] == 1 && cap_sample_values[1] == 60);
    board_capabilities_capacitive_sample(owner, true, 9000, 30000);
    assert(cap_sample_count == 1);
    board_capabilities_capacitive_sample(owner, false, 9000, 40000);
    assert(cap_sample_count == 2 && cap_sample_values[0] == 0 && cap_sample_values[1] == 0);
    board_capabilities_capacitive_sample(owner, false, 0, 100000);
    assert(cap_sample_count == 2 && cap_event_count == 0 && volume_changes == 0);
    capacitive_stop(NULL);
}

static void vocat_cap_position_handoff(void) {
    cap_reset();
    cap_sample_count = 0;
    scan(22,4900,0,false);
    assert(scan(350,4900,0,false) == MUSE_BTN_TALK_PRESS);
    capacitive_start(NULL,25);
    scan(50,4900,0,false);
    float values[2];
    assert(capacitive_read(NULL, values) == 2 && values[0] == 0 && values[1] == 0);
    assert(lift() == MUSE_BTN_TALK_RELEASE && cap_sample_count == 0 && cap_event_count == 0);

    scan(22,0,11000,false);
    assert(cap_sample_count == 1 && cap_sample_values[0] == 1 && cap_sample_values[1] == 100);
    capacitive_stop(NULL);
    capacitive_start(NULL,25);
    assert(capacitive_read(NULL, values) == 2 && values[0] == 0 && values[1] == 0);
    scan(50,0,11000,false);
    assert(lift() == 0 && cap_sample_count == 1 && cap_event_count == 0);

    scan(22,0,11000,false);
    assert(cap_sample_count == 2 && cap_sample_values[0] == 1);
    scan(22,0,11000,false);
    assert(lift() == 0 && cap_sample_count > 2 && cap_sample_values[0] == 0);
    assert(cap_event_count == 2 && !strcmp(cap_events[0], "pad_b_press") &&
           !strcmp(cap_events[1], "pad_b_release"));
}


#endif

/* The bench (>pair.confirm, the auto-confirm) presses as the key does, in
 * any build, a re-setup included. */
static void bench(void) {
    reset();
    prompt(1000);
    clock_us = 1300 * 1000;
    bool confirmed = false;
    assert(muse_link_bench_confirm(&confirmed) && confirmed && confirms == 1);
    assert(!muse_link_bench_confirm(&confirmed) && !confirmed);   /* nothing waits any more */
}


/* The Seeed Wio Tracker L2's WAKE key (a PCA9555 input, its own debouncer; the second key, which confirms a setup):
 * armed with it up, one press confirms; held from before the prompt, it confirms nothing until let go and pressed
 * again; pressed while the expander's reads fail (no up evidence), it confirms nothing, and once reads work with it
 * up, one press does. */
static void aux_poll_once(void) {
    uint32_t up;
    unsigned ev = poll_keys(&up);
    s_up_seq = s_key_up_seq = up;
    if (ev & MUSE_BTN_AUX_PRESS) (void)muse_link_confirm_key_press(s_key_up_seq);
}
static void aux_run(int64_t from, int64_t to) {
    for (int64_t ms = from; ms < to; ms += 10) {
        clock_us = ms * 1000;
        if (atomic_exchange(&s_arm_poll, false)) aux_poll_once();
        aux_poll_once();
    }
}
static void wio_reset(void) {
    reset();
    board.poll_buttons = wio_poll;
    memset(&s_talk, 0, sizeof(s_talk));
    s_aux_down = wio_fail = false; wio_inputs = 0xff;
    aux_run(0, 50);
}
static void wio_wake_key(void) {
    wio_reset();
    prompt(1000);
    wio_inputs = 0xfe; aux_run(1000, 1100);   /* pressed after the prompt */
    assert(confirms == 1 && !pending);

    wio_reset();
    wio_inputs = 0xfe; aux_run(50, 1000);     /* held from before */
    prompt(1000);
    aux_run(1000, 1100);
    assert(!confirms && pending);
    wio_inputs = 0xff; aux_run(1100, 1200);
    wio_inputs = 0xfe; aux_run(1200, 1300);
    assert(confirms == 1 && !pending);

    wio_reset();
    wio_fail = true;
    prompt(1000);
    wio_inputs = 0xfe; aux_run(1000, 1100);   /* pressed while no read works */
    wio_fail = false; aux_run(1100, 1200);    /* read down: no up seen under the prompt */
    assert(!confirms && pending);
    wio_inputs = 0xff; aux_run(1200, 1300);
    wio_inputs = 0xfe; aux_run(1300, 1400);
    assert(confirms == 1 && !pending);

    wio_reset();
    wio_fail = true;
    prompt(1000);
    aux_run(1000, 1100);
    wio_fail = false; aux_run(1100, 1200);    /* reads work again, the key up */
    wio_inputs = 0xfe; aux_run(1200, 1300);
    assert(confirms == 1 && !pending);
}

/* The OpenGND S1's CST226SE touch, through muse_touch.c's read: a read that fails, or a frame without its sync byte,
 * is no lift. A finger down from before the prompt, its reads failing as it arms, confirms nothing once read down,
 * and after a real lift one tap confirms; with the panel answering, the first tap after the prompt confirms. */
static int gnd_lvgl(void) {
    static lv_indev_t indev;
    lv_indev_data_t d = { .state = LV_INDEV_STATE_RELEASED };
    clock_us += 30000;
    s_active_indev = &indev;
    read_cb(&indev, &d);
    s_active_indev = NULL;
    return d.state;
}
static bool gnd_arm_read(void) { gnd_lvgl(); return true; }
static bool screen_confirm(void) { return muse_link_touch_press(false, muse_input_touch_press_seq()); }
static void gnd_reset(void) {
    reset();
    board.touch = true;
    s_board_read = touch_read_cb;
    muse_input_set_arm_touch_read(gnd_arm_read);
    gnd_finger = false; gnd_frame = GND_FRAME_OK;
    gnd_lvgl();
}
static void opengnd_touch(void) {
    for (int frame = GND_FRAME_FAIL; frame <= GND_FRAME_UNSYNCED; frame++) {
        gnd_reset();
        gnd_finger = true; gnd_lvgl();            /* down before the prompt */
        gnd_frame = frame;
        prompt(1000);                             /* the arming's read gets no report */
        assert(!muse_input_touch_now());
        gnd_lvgl();
        gnd_frame = GND_FRAME_OK; gnd_lvgl();     /* read down: from before */
        assert(screen_confirm() && !confirms && pending);
        gnd_finger = false; gnd_lvgl();
        gnd_finger = true; gnd_lvgl();
        assert(screen_confirm() && confirms == 1);
    }
    gnd_reset();
    prompt(1000);
    assert(muse_input_touch_now() == muse_link_prompt_seq());
    gnd_finger = true; gnd_lvgl();
    assert(screen_confirm() && confirms == 1);
    /* A held finger whose reads fail or come without a report stays pressed (no release), and ends as lost (no
     * click) only after reads in a row with none. */
    for (int frame = GND_FRAME_FAIL; frame <= GND_FRAME_UNSYNCED; frame++) {
        gnd_reset();
        gnd_finger = true;
        assert(gnd_lvgl() == LV_INDEV_STATE_PRESSED);
        gnd_frame = frame;
        int lost = presses_lost;
        assert(gnd_lvgl() == LV_INDEV_STATE_PRESSED && gnd_lvgl() == LV_INDEV_STATE_PRESSED);
        assert(gnd_lvgl() == LV_INDEV_STATE_RELEASED && presses_lost == lost + 1);
    }
    muse_input_set_arm_touch_read(NULL);
}

/* Touch reads that fail, or report a point off the panel, are neither a lift nor a release (through muse_touch.c's
 * read, with LVGL processing it). */
static int tp_lvgl(void) {
    static lv_indev_t indev;
    lv_indev_data_t d = { .state = LV_INDEV_STATE_RELEASED };
    clock_us += 30000;
    s_active_indev = &indev;
    read_cb(&indev, &d);
    s_active_indev = NULL;
    return d.state;
}
static bool tp_arm_read(void) { tp_lvgl(); return true; }
static void tp_reset(lv_indev_read_cb_t board_read) {
    reset();
    board.touch = true;
    s_board_read = board_read;
    muse_input_set_arm_touch_read(tp_arm_read);
    tp_finger = tp_off = tp_fail = false;
    tp_lvgl();
}
/* A finger down from before the prompt, then a read with its point off the panel: the press stays and no lift is
 * seen, so read on the panel again it confirms nothing; a real lift and a tap confirm. */
static void off_panel_is_no_lift(lv_indev_read_cb_t board_read) {
    tp_reset(board_read);
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    prompt(1000);
    tp_off = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    tp_off = false;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    assert(screen_confirm() && !confirms && pending);
    tp_finger = false; tp_lvgl();
    tp_finger = true; tp_lvgl();
    assert(screen_confirm() && confirms == 1);
    muse_input_set_arm_touch_read(NULL);
}
static void xiao_touch(void) { off_panel_is_no_lift(xiao_touch_read); }
#if !CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
static void ostb_touch(void) { off_panel_is_no_lift(ostb_touch_read); }
#endif
/* The FNK0104B: a held finger whose reads fail stays pressed, and ends as lost (no click) only after reads in a row
 * that fail; read down again, it was never seen up, so it confirms nothing. */
static void fnk_touch(void) {
    tp_reset(fnk_touch_read);
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    prompt(1000);
    tp_fail = true;
    int lost = presses_lost;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && tp_lvgl() == LV_INDEV_STATE_PRESSED);
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && presses_lost == lost + 1);
    tp_fail = false;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    assert(screen_confirm() && !confirms && pending);
    tp_finger = false; tp_lvgl();
    tp_finger = true; tp_lvgl();
    assert(screen_confirm() && confirms == 1);
    muse_input_set_arm_touch_read(NULL);
}

/* The S3 LCD-3.49's touch (its own read, through muse_touch.c's): a read that fails is no lift, but a press it can't
 * read any more still ends once the panel's reports stop for longer than their gap, as with no report. */
static int lcd_lvgl(void) {
    static lv_indev_t indev;
    lv_indev_data_t d = { .state = LV_INDEV_STATE_RELEASED };
    clock_us += 30000;
    s_active_indev = &indev;
    read_cb(&indev, &d);
    s_active_indev = NULL;
    return d.state;
}
static bool lcd_arm_read(void) { lcd_lvgl(); return true; }
static void lcd_reset(void) {
    reset();
    board.touch = true;
    s_board_read = lcd349_touch_read;
    muse_input_set_arm_touch_read(lcd_arm_read);
    lcd_finger = lcd_fail = lcd_quiet = false;
    lcd_lvgl();
}
static void lcd349_touch(void) {
    lcd_reset();
    lcd_finger = true;
    assert(lcd_lvgl() == LV_INDEV_STATE_PRESSED);  /* a face hold */
    lcd_fail = true;                               /* the touch bus dies */
    assert(lcd_lvgl() == LV_INDEV_STATE_PRESSED);  /* within the reports' gap */
    int state = LV_INDEV_STATE_PRESSED;
    for (int i = 0; i < 3; i++) state = lcd_lvgl();
    assert(state == LV_INDEV_STATE_RELEASED);      /* past it: the hold ends */
    prompt(1000);                                  /* the arming's read fails */
    assert(!muse_input_touch_now());
    lcd_fail = false; lcd_lvgl();                  /* read down: no lift seen since before the prompt */
    assert(screen_confirm() && !confirms && pending);
    lcd_finger = false; lcd_lvgl();
    lcd_finger = true; lcd_lvgl();
    assert(screen_confirm() && confirms == 1);

    /* Held on Confirm while reads fail: past the gap the press ends as lost (no click), and reads that work with nothing
     * new are no lift until they've lasted the gap since the failure, so read held again it confirms nothing. */
    lcd_reset();
    lcd_finger = true;
    assert(lcd_lvgl() == LV_INDEV_STATE_PRESSED);
    prompt(1000);
    lcd_fail = true;
    int lost = presses_lost;
    for (int i = 0; i < 3; i++) state = lcd_lvgl();
    assert(state == LV_INDEV_STATE_RELEASED && presses_lost == lost + 1);
    lcd_fail = false; lcd_quiet = true;
    assert(lcd_lvgl() == LV_INDEV_STATE_RELEASED);
    lcd_quiet = false;
    assert(lcd_lvgl() == LV_INDEV_STATE_PRESSED);  /* its next report: still held */
    assert(screen_confirm() && !confirms && pending);
    lcd_finger = false; lcd_lvgl();
    lcd_finger = true; lcd_lvgl();
    assert(screen_confirm() && confirms == 1);

    lcd_reset();                                   /* the panel answering: the first tap confirms */
    prompt(1000);
    assert(muse_input_touch_now() == muse_link_prompt_seq());
    lcd_finger = true; lcd_lvgl();
    assert(screen_confirm() && confirms == 1);
    muse_input_set_arm_touch_read(NULL);
}

/* The AI Passport's button ladder (one ADC): a read that fails is no key up, but counts as no key for the debounce, so
 * a dead ADC still ends a held talk press. Armed with DOWN (aux) up, one press confirms; pressed while no read works,
 * or held from before the prompt through failed reads that end its press, it confirms nothing until let go and
 * pressed again. */
static void passport_reset(void) {
    reset();
    board.poll_buttons = passport_poll;
    s_aux_down = false; ap_mv = 3300;
    aux_run(0, 50);
}
static unsigned passport_polls(int n) {
    unsigned ev = 0;
    for (int i = 0; i < n; i++) {
        uint32_t up;
        clock_us += 10000;
        ev |= poll_keys(&up);
    }
    return ev;
}
static void passport_keys(void) {
    passport_reset();
    ap_mv = 1000;                                  /* OK: talk, held */
    assert(passport_polls(3) & MUSE_BTN_TALK_PRESS);
    ap_mv = -1;                                    /* the ADC stops answering */
    assert(passport_polls(3) & MUSE_BTN_TALK_RELEASE);

    passport_reset();
    prompt(1000);
    ap_mv = 300; aux_run(1000, 1100);              /* DOWN pressed after the prompt */
    assert(confirms == 1 && !pending);

    passport_reset();
    ap_mv = -1;
    prompt(1000);
    aux_run(1000, 1100);                           /* pressed while no read works */
    ap_mv = 300; aux_run(1100, 1200);              /* read down: no up seen under the prompt */
    assert(!confirms && pending);
    ap_mv = 3300; aux_run(1200, 1300);
    ap_mv = 300; aux_run(1300, 1400);
    assert(confirms == 1 && !pending);

    passport_reset();
    ap_mv = 300; aux_run(50, 1000);                /* held from before */
    prompt(1000);
    ap_mv = -1; aux_run(1000, 1100);               /* failed reads end the press */
    ap_mv = 300; aux_run(1100, 1200);              /* read down again: still no up seen under the prompt */
    assert(!confirms && pending);
    ap_mv = 3300; aux_run(1200, 1300);
    ap_mv = 300; aux_run(1300, 1400);
    assert(confirms == 1 && !pending);
}

#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
/* The ESP-VoCat's CST816S touch, read after its interrupt (board_echoear.c through muse_touch.c's read). Lifted at
 * start (display_start's read) with no interrupt since, the prompt's arming read needs no bus read and the first tap
 * confirms; a finger down from before confirms nothing until lifted; an interrupt whose reads fail is no lift, so the
 * finger it marked confirms nothing once read; reads given up claim no lift, and the next showing's arming reads once
 * (once only, if that fails too) so a tap then confirms. */
static void vocat_lvgl(void) {
    static lv_indev_t indev;
    lv_indev_data_t d = { .state = LV_INDEV_STATE_RELEASED };
    clock_us += 30000;
    read_cb(&indev, &d);
}
static bool vocat_arm_read(void) { vocat_lvgl(); return true; }
static void vocat_tap(void) { s_touch_irq = true; vt_finger = true; vocat_lvgl(); }
static void vocat_reset(void) {
    reset();
    board.touch = true; board.pairing_on_screen = board.app_touch_exit = true;
    s_board_read = vocat_touch_read;
    muse_input_set_arm_touch_read(vocat_arm_read);
    vt_finger = vt_fail = false; s_touch_irq = false;
    s_touch_lifted = touch_reads_lifted();
    assert(s_touch_lifted);
    vocat_lvgl();
}
static void vocat_touch(void) {
    vocat_reset();
    int reads = vt_reads;
    prompt(1000);
    assert(muse_input_touch_now() == muse_link_prompt_seq() && vt_reads == reads);
    vocat_tap();
    assert(screen_confirm() && confirms == 1);

    vocat_reset();
    vocat_tap();                                   /* down before the prompt */
    prompt(1000);
    assert(screen_confirm() && !confirms && pending);
    vt_finger = false; vocat_lvgl();
    vocat_tap();
    assert(screen_confirm() && confirms == 1);

    vocat_reset();
    vt_fail = true; vocat_tap();                   /* the finger's interrupt, its read failing */
    prompt(1000);                                  /* the arming's read fails too */
    assert(!muse_input_touch_now());
    vt_fail = false; vocat_lvgl();                 /* read down: from before */
    assert(screen_confirm() && !confirms && pending);
    vt_finger = false; vocat_lvgl();
    vocat_tap();
    assert(screen_confirm() && confirms == 1);

    vocat_reset();
    vocat_tap();                                   /* down before the prompt */
    prompt(1000);
    vt_off = true; vocat_tap();                    /* its point off the panel: no lift, the press stays */
    vt_off = false; vocat_tap();
    assert(screen_confirm() && !confirms && pending);
    vt_finger = false; vocat_lvgl();
    vocat_tap();
    assert(screen_confirm() && confirms == 1);

    vocat_reset();
    vt_fail = true; vocat_tap();
    for (int i = 0; i < 6; i++) vocat_lvgl();      /* reads given up */
    vt_finger = false;
    reads = vt_reads;
    vocat_lvgl();
    assert(vt_reads == reads);                     /* no interrupt: nothing read */
    prompt(1000);                                  /* its arming reads once: it fails */
    assert(vt_reads == reads + 1 && !muse_input_touch_now());
    vocat_lvgl();
    assert(vt_reads == reads + 1 && !muse_input_touch_now());
    vt_fail = false;
    link_ends(); prompt(2000);                     /* the next showing reads once: no finger */
    assert(vt_reads == reads + 2 && muse_input_touch_now() == muse_link_prompt_seq());
    vocat_tap();
    assert(screen_confirm() && confirms == 1);
    muse_input_set_arm_touch_read(NULL);
}
#endif

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "debouncing")) debouncing_when_the_prompt_arms();
    else if (!strcmp(argv[1], "stalled")) stalled_input();
    else if (!strcmp(argv[1], "quick")) quick_release_and_press();
    else if (!strcmp(argv[1], "after")) press_after_the_prompt();
    else if (!strcmp(argv[1], "replaced")) replaced_prompt();
    else if (!strcmp(argv[1], "close_only")) close_control_only();
    else if (!strcmp(argv[1], "screen_only")) screen_confirm_only();
    else if (!strcmp(argv[1], "screen")) screen_taps();
    else if (!strcmp(argv[1], "held")) held_face();
    else if (!strcmp(argv[1], "drained")) drained_touch();
    else if (!strcmp(argv[1], "touch_reads")) touch_reads();
    else if (!strcmp(argv[1], "first_frame")) before_the_first_frame();
    else if (!strcmp(argv[1], "resetup")) resetup_one_press();
    else if (!strcmp(argv[1], "resetup_talk")) resetup_talk_dismisses();
    else if (!strcmp(argv[1], "dismiss")) dismiss_on_a_touch_board();
    else if (!strcmp(argv[1], "dismiss_bound")) dismiss_bound_to_the_prompt_it_checked();
    else if (!strcmp(argv[1], "bench")) bench();
#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
    else if (!strcmp(argv[1], "vocat_pads")) vocat_pads();
    else if (!strcmp(argv[1], "vocat_cap_swipes")) vocat_cap_swipes();
    else if (!strcmp(argv[1], "vocat_cap_app_events")) vocat_cap_app_events();
    else if (!strcmp(argv[1], "vocat_cap_position")) vocat_cap_position();
    else if (!strcmp(argv[1], "vocat_cap_position_handoff")) vocat_cap_position_handoff();
    else if (!strcmp(argv[1], "vocat_partial_axis")) vocat_partial_axis();
    else if (!strcmp(argv[1], "vocat_flick_duration")) vocat_flick_duration();
    else if (!strcmp(argv[1], "vocat_button_timing")) vocat_button_timing();
    else if (!strcmp(argv[1], "vocat_approach_and_gap")) vocat_approach_and_gap();
    else if (!strcmp(argv[1], "vocat_idle_gap_then_tap")) vocat_idle_gap_then_tap();
    else if (!strcmp(argv[1], "vocat_baseline")) vocat_baseline();
    else if (!strcmp(argv[1], "vocat_benchmark_follows_contact")) vocat_benchmark_follows_contact();
    else if (!strcmp(argv[1], "vocat_benchmark_lags_after_lift")) vocat_benchmark_lags_after_lift();
    else if (!strcmp(argv[1], "vocat_absorbed_contact_ends")) vocat_absorbed_contact_ends();
    else if (!strcmp(argv[1], "vocat_held_talk_ends_at_new_idle")) vocat_held_talk_ends_at_new_idle();
    else if (!strcmp(argv[1], "vocat_cancelled_contact_new_idle")) vocat_cancelled_contact_new_idle();
    else if (!strcmp(argv[1], "vocat_held_press_time")) vocat_held_press_time();
    else if (!strcmp(argv[1], "vocat_flick_volume")) vocat_flick_volume();
    else if (!strcmp(argv[1], "vocat_pad_controls")) vocat_pad_controls();
    else if (!strcmp(argv[1], "vocat_cap_guards")) vocat_cap_guards();
    else if (!strcmp(argv[1], "vocat_cap_drag")) vocat_cap_drag();
    else if (!strcmp(argv[1], "vocat_cap_fast")) vocat_cap_fast();
    else if (!strcmp(argv[1], "vocat_touch")) vocat_touch();
#endif
    else if (!strcmp(argv[1], "wio_wake")) wio_wake_key();
    else if (!strcmp(argv[1], "xiao_touch")) xiao_touch();
    else if (!strcmp(argv[1], "fnk_touch")) fnk_touch();
#if !CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
    else if (!strcmp(argv[1], "ostb_touch")) ostb_touch();
#endif
    else if (!strcmp(argv[1], "opengnd_touch")) opengnd_touch();
    else if (!strcmp(argv[1], "lcd349_touch")) lcd349_touch();
    else if (!strcmp(argv[1], "passport_keys")) passport_keys();
    else return 2;
    return 0;
}
'''

NEW_BOARD_FAKES = r'''
/* The Wio Tracker L2's PCA9555, the OpenGND S1's CST226SE and the S3 LCD-3.49's touch on one fake I2C bus. */
#include <stddef.h>
#ifndef ESP_OK
#define ESP_OK 0
#endif
#define MUSE_BTN_AUX_PRESS (1u << 2)
#define MUSE_BTN_AUX_RELEASE (1u << 3)
#define BIT(n) (1u << (n))
#define WAKE_KEY BIT(0)
typedef int i2c_master_dev_handle_t;
static muse_gpio_button_t s_talk;
static bool s_aux_down;
static const i2c_master_dev_handle_t s_expander = 1, s_touch_dev = 2, s_tp = 3;
static uint8_t wio_inputs = 0xff;
static bool wio_fail, gnd_finger;
static bool lcd_finger, lcd_fail, lcd_quiet;
enum { GND_FRAME_OK, GND_FRAME_FAIL, GND_FRAME_UNSYNCED };
static int gnd_frame;
/* The FNK0104B's FT6336U, the XIAO S3 1.47's AXS5106L and the EchoEar-2ST's CST816: a finger, its point off the panel,
 * or a read that fails. */
typedef int esp_err_t;
static const i2c_master_dev_handle_t s_fnk_dev = 4, s_xiao_touch = 5, s_ostb_touch = 6;
static bool tp_finger, tp_off, tp_fail;
/* LVGL's processing of a read (lv_indev_active), and the presses it was told to end as lost (no click). */
static lv_indev_t *s_active_indev;
static int presses_lost;
static lv_indev_t *lv_indev_active(void) { return s_active_indev; }
static void lv_indev_wait_release(lv_indev_t *indev) { presses_lost += indev == s_active_indev; }
static int i2c_master_receive(i2c_master_dev_handle_t dev, uint8_t *r, size_t rn, int ms) {
    (void)dev; (void)ms;
    if (tp_fail) return -1;
    memset(r, 0, rn);
    r[1] = tp_finger;
    r[3] = tp_off ? 200 : 10; r[5] = 10;
    return ESP_OK;
}
static int i2c_master_transmit_receive(i2c_master_dev_handle_t dev, const uint8_t *w, size_t wn, uint8_t *r, size_t rn,
                                       int ms) {
    (void)w; (void)wn; (void)ms;
    if (dev == s_fnk_dev || dev == s_ostb_touch) {
        if (tp_fail) return -1;
        memset(r, 0, rn);
        if (dev == s_ostb_touch) {
            r[0] = tp_finger; r[1] = tp_off; r[2] = tp_off ? 104 : 10; r[4] = 10;   /* 360 and up is off the panel */
        } else if (w[0] == 0x02) {
            r[0] = tp_finger;
        } else {
            r[1] = 10; r[3] = 10;
        }
        return ESP_OK;
    }
    if (dev == s_expander) {
        if (wio_fail) return -1;
        r[0] = wio_inputs;
        return ESP_OK;
    }
    if (dev == s_tp) {   /* the S3 LCD-3.49's touch: a finger's record, none, or nothing new (0xD3) */
        if (lcd_fail) return -1;
        memset(r, lcd_quiet ? 0xD3 : 0, rn);
        if (lcd_quiet) return ESP_OK;
        if (lcd_finger) { r[1] = 1; r[3] = 10; r[5] = 10; }
        return ESP_OK;
    }
    if (gnd_frame == GND_FRAME_FAIL) return -1;
    memset(r, 0, rn);
    r[0] = gnd_finger ? 0x06 : 0xAB;   /* a finger's report, or the cleared header */
    r[1] = 10; r[2] = 10; r[5] = gnd_finger ? 1 : 0;
    r[6] = gnd_frame == GND_FRAME_UNSYNCED ? 0 : 0xAB;
    return ESP_OK;
}
static int i2c_master_transmit(i2c_master_dev_handle_t dev, const uint8_t *w, size_t wn, int ms) {
    (void)dev; (void)w; (void)wn; (void)ms;
    return ESP_OK;
}
'''

AI_PASSPORT_FAKES = r'''
/* The AI Passport's button ladder: the millivolts read, -1 when the ADC read fails. */
#ifndef MUSE_BTN_UP
#define MUSE_BTN_UP (1u << 4)
#endif
static int ap_mv = 3300;
static int button_mv(void) { return ap_mv; }
'''

VOCAT_TOUCH_FAKES = r'''
#define LCD_RES 360
typedef struct { uint16_t x, y; } esp_lcd_touch_point_data_t;
static int s_touch;
static atomic_bool s_touch_irq;
static bool s_touch_lifted, vt_finger, vt_fail, vt_off;
static int vt_reads;
static int esp_lcd_touch_read_data(int touch) { (void)touch; vt_reads++; return vt_fail ? -1 : ESP_OK; }
static int esp_lcd_touch_get_data(int touch, esp_lcd_touch_point_data_t *point, uint8_t *count, int max) {
    (void)touch; (void)max;
    *count = vt_finger ? 1 : 0;
    *point = (esp_lcd_touch_point_data_t){ vt_off ? 400 : 100, 170 };
    return ESP_OK;
}
'''

VOCAT_CAPACITIVE_FAKES = r'''
#include <stdatomic.h>
#include "muse_call_controls.h"
#define MUSE_BTN_ENTER (1u << 8)
#define GPIO_NUM_0 0
static const char *cap_events[8];
static unsigned cap_event_count;
static unsigned volume_changes, call_volume_changes;
static int volume, call_volume;
static bool owner_call;
static float cap_sample_values[2];
static unsigned cap_sample_count;
static muse_capacitive_frame_t next_frame;

static bool speaker_on, card_shown;
static int volume_hint;
static int muse_settings_volume(void) { return volume; }
static void muse_settings_set_volume(int next) { volume = next; volume_changes++; }
static bool muse_settings_speaker_on(void) { return speaker_on; }
static void muse_settings_set_speaker_on(bool on) { speaker_on = on; }
static void muse_ui_show_volume_hint(int level) { volume_hint = level; }
static bool muse_ui_card_shown(void) { return card_shown; }
static bool muse_call_owner_active(void) { return owner_call; }
static int muse_call_volume(void) { return call_volume; }
static void muse_call_volume_key(int steps) {
    call_volume = muse_call_volume_step(call_volume, steps);
    call_volume_changes++;
}
static bool frame_ready;
static bool fake_capacitive_touch(muse_capacitive_frame_t *out) {
    if (!frame_ready) return false;
    frame_ready = false;
    *out = next_frame;
    return true;
}

typedef struct {
    const char *name, *unit;
    float min, max;
} capability_field_t;
typedef struct capability capability_t;
struct capability {
    const char *name, *desc;
    const capability_field_t *fields;
    unsigned n_fields, rate;
    int (*read)(const capability_t *, float *);
    const char *const *events;
    unsigned n_events;
    int (*start)(const capability_t *dev, int rate_hz);
    void (*stop)(const capability_t *dev);
};
static void capabilities_registry_register(const capability_t *dev) { (void)dev; }
static void capabilities_registry_push(const capability_t *dev, const float *values, int count) {
    assert(!strcmp(dev->name, "capacitive_touch") && count == 2);
    cap_sample_count++;
    memcpy(cap_sample_values, values, sizeof cap_sample_values);
}
static void capabilities_registry_event(const capability_t *dev, int event) {
    assert(!strcmp(dev->name, "capacitive_touch"));
    assert(event >= 0 && (unsigned)event < dev->n_events);
    assert(cap_event_count < sizeof(cap_events) / sizeof(cap_events[0]));
    cap_events[cap_event_count++] = dev->events[event];
}
'''

# muse_link.c's own prompt arming, with its press: a prompt covered or replaced while it's up (the passkey on its
# card, the video over it, a dark screen) is disarmed; a press while it's hidden confirms nothing, and nor does a
# press that went down then, once it shows again (that showing arms it anew). A press on a sleeping screen only
# wakes it.
COVER_HARNESS = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef enum { MUSE_LINK_BOOT, MUSE_LINK_UNPAIRED, MUSE_LINK_PAIRING, MUSE_LINK_CONFIRM } muse_link_state_t;
static int64_t esp_timer_get_time(void) { return 5000000; }
static bool asleep;
static bool muse_state_asleep(void) { return asleep; }
static void muse_state_set_asleep(bool on) { asleep = on; }
static void muse_state_poke(void) {}
#define ESP_LOGI(tag, ...) ((void)(tag))
static const char *TAG = "muse_link";
/* Link's armings (link_pairing_confirm_seq), and the press: it confirms only under the current one. */
static uint32_t link_arms = 1;
static int confirms;
static bool link_press(uint32_t confirm_seq, bool talk_key) {
    (void)talk_key;
    confirms += confirm_seq == link_arms;
    return true;
}
static uint32_t link_confirm_seq(void) { return link_arms; }
typedef struct {
    bool (*talk_press)(uint32_t confirm_seq, bool talk_key);
    bool (*confirm_dismiss)(uint32_t confirm_seq);
    uint32_t (*confirm_seq)(void);
    bool (*session_confirmed)(void);
} muse_link_ops_t;
static const muse_link_ops_t ops = { .talk_press = link_press, .confirm_seq = link_confirm_seq }, *s_ops = &ops;
static volatile muse_link_state_t s_state = MUSE_LINK_BOOT;
bool muse_link_bench_confirm(bool *confirmed);
bool muse_link_confirm_dismiss(void);
'''

COVER_CASES = r'''
/* A screen draws the prompt (muse_ui.c): it arms at its first showing. */
static void covered_on_a_screen(void) {
    muse_link_set_prompt_ui();
    muse_link_set_state(MUSE_LINK_CONFIRM);
    muse_link_prompt_shown();
    assert(muse_link_prompt_armed());
    uint32_t up = muse_link_prompt_seq();     /* a key seen up with the prompt on show... */
    muse_link_prompt_hidden();                /* ...then the passkey replaces it on the card */
    assert(muse_link_confirm_press(up) && !confirms);
    assert(muse_link_confirm_key_press(muse_link_prompt_seq()) && !confirms);   /* a fresh press while hidden */
    muse_link_prompt_hidden();
    assert(!muse_link_prompt_armed());
    muse_link_prompt_shown();                 /* back on show */
    assert(muse_link_prompt_armed() && muse_link_prompt_seq() != up);
    assert(muse_link_confirm_press(up) && !confirms);   /* seen up only while it was hidden */
    assert(muse_link_confirm_key_press(muse_link_prompt_seq()) && confirms == 1);   /* a press now confirms */
}

/* With no screen that draws it (muse_link_set_prompt_ui never called) it arms as it comes: its covers disarm it the
 * same way. */
static void covered_without_a_screen_that_arms_it(void) {
    muse_link_set_state(MUSE_LINK_UNPAIRED);
    confirms = 0;
    muse_link_set_state(MUSE_LINK_CONFIRM);
    assert(muse_link_prompt_armed());
    muse_link_prompt_shown();
    uint32_t seq = muse_link_prompt_seq();
    muse_link_prompt_hidden();
    assert(muse_link_talk_press(muse_link_prompt_seq()) && !confirms);
    muse_link_prompt_shown();
    assert(muse_link_prompt_seq() != seq && muse_link_talk_press(muse_link_prompt_seq()) && confirms == 1);
}

/* A press on a sleeping screen only wakes it, even before the UI has seen the sleep and disarmed the prompt. */
static void a_waking_press_confirms_nothing(void) {
    muse_link_set_state(MUSE_LINK_UNPAIRED);
    confirms = 0;
    muse_link_set_state(MUSE_LINK_CONFIRM);
    assert(muse_link_prompt_armed());
    uint32_t up = muse_link_prompt_seq();
    asleep = true;
    assert(muse_link_confirm_press(up) && !confirms && !asleep);
    asleep = true;
    assert(muse_link_confirm_key_press(up) && !confirms && !asleep);
    asleep = true;
    assert(muse_link_talk_press(up) && !confirms && !asleep);
    assert(muse_link_confirm_key_press(up) && confirms == 1);   /* awake, a press confirms */
}

/* Another phone takes the prompt over (Link arms a new one under it: a new arming, the state still
 * MUSE_LINK_CONFIRM): a key seen up under the old showing confirms nothing, with or without a screen; the new
 * showing's press confirms the new arming. */
static void taken_over(void) {
    muse_link_set_state(MUSE_LINK_CONFIRM);   /* no screen: armed as it comes */
    uint32_t up = muse_link_prompt_seq();
    link_arms++;
    muse_link_set_state(MUSE_LINK_CONFIRM);
    assert(muse_link_prompt_armed() && muse_link_prompt_seq() != up);
    assert(muse_link_confirm_key_press(up) && !confirms);
    assert(muse_link_confirm_key_press(muse_link_prompt_seq()) && confirms == 1);

    confirms = 0;
    muse_link_set_state(MUSE_LINK_UNPAIRED);
    muse_link_set_prompt_ui();                /* a screen draws it */
    muse_link_set_state(MUSE_LINK_CONFIRM);
    muse_link_prompt_shown();
    up = muse_link_prompt_seq();
    link_arms++;                              /* Link's new arming, before the state is told */
    assert(muse_link_confirm_key_press(up) && !confirms);   /* the press sees it: disarmed */
    assert(!muse_link_prompt_armed());
    muse_link_prompt_shown();
    assert(muse_link_confirm_key_press(up) && !confirms);
    assert(muse_link_confirm_key_press(muse_link_prompt_seq()) && confirms == 1);
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "screen")) covered_on_a_screen();
    else if (!strcmp(argv[1], "no_screen")) covered_without_a_screen_that_arms_it();
    else if (!strcmp(argv[1], "asleep")) a_waking_press_confirms_nothing();
    else if (!strcmp(argv[1], "taken_over")) taken_over();
    else return 2;
    return 0;
}
'''

# The e-paper UI's own arming (muse_eink_ui.cpp: its frame loop, the face it reads and its touch sampling) over
# muse_link.c's: the setup prompt arms only once the panel refresh that shows it is done, so a tap before its first
# frame or during that refresh confirms nothing; nor does one while the passkey has replaced it on the card.
EPAPER_LINK = r"""
int link_confirms(void);
int link_confirms(void) { return confirms; }
"""

EPAPER_HARNESS = r"""
#include <assert.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <math.h>
#include <vector>
#include "muse_eink_board.h"
using namespace muse_eink;
extern "C" {
typedef enum { MUSE_LINK_BOOT, MUSE_LINK_UNPAIRED, MUSE_LINK_PAIRING, MUSE_LINK_CONFIRM } muse_link_state_t;
void muse_link_set_prompt_ui(void);
void muse_link_set_state(muse_link_state_t state);
void muse_link_prompt_shown(void);
void muse_link_prompt_hidden(void);
muse_link_state_t muse_link_state(void);
bool muse_link_confirm_key_press(uint32_t up_seq);
uint32_t muse_link_prompt_seq(void);
int link_confirms(void);
}
typedef uint32_t TickType_t;
#define pdTRUE 1
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define MIC_PX 26
#define MIC_HIT_PAD 12
#define METER_SEGS 14
#define MUSE_CAPTION_MAX 64
#define strlcpy test_strlcpy
static size_t test_strlcpy(char *d, const char *s, size_t n) {
    size_t l = strlen(s), c = n && l >= n ? n - 1 : l;
    if (n) { memcpy(d, s, c); d[c] = 0; }
    return l;
}
using QueueHandle_t = int;
using TaskHandle_t = int;
struct Mutex {};
static Mutex the_mutex, *s_image_mutex = &the_mutex;
static void xSemaphoreTake(Mutex *, TickType_t) {}
static void xSemaphoreGive(Mutex *) {}
static int g_w = 480, g_h = 800;
static TaskHandle_t s_task = 1;
static std::atomic<bool> s_paused{}, s_dark{}, s_draw_now{}, s_want_face{}, s_face_active{true}, s_image_shown{};
static std::atomic<bool> s_need_clean{};
static std::atomic<uint32_t> s_navigation_epoch{}, s_presented_epoch{};
static bool s_image_new, s_settings;
static uint8_t *s_image_bits;
static const BoardRendering *s_board_rendering;
struct ReplyBox { int px; };
static ReplyBox s_read;
static int s_canvas_px;
typedef enum { MUSE_MODE_BOOT, MUSE_MODE_IDLE, MUSE_MODE_LISTENING, MUSE_MODE_THINKING, MUSE_MODE_SPEAKING,
               MUSE_MODE_ERROR, MUSE_MODE_OFF, MUSE_MODE_COUNT } muse_mode_t;
typedef struct { muse_mode_t mode; float t, mode_t, level, happy, working; } muse_pose_t;
typedef enum { MUSE_WIFI_OFF, MUSE_WIFI_NO_NETWORK, MUSE_WIFI_NOT_NEARBY, MUSE_WIFI_CONNECTING, MUSE_WIFI_CONNECTED,
               MUSE_WIFI_FAILED } muse_wifi_state_t;
typedef struct { muse_wifi_state_t state; } muse_wifi_status_t;
typedef enum { MUSE_BLE_OFF, MUSE_BLE_ADVERTISING, MUSE_BLE_CONNECTED } muse_ble_state_t;
typedef struct { muse_ble_state_t state; uint32_t passkey; char name[32]; } muse_ble_status_t;
typedef enum { MUSE_HATCH_NOT_SET, MUSE_HATCH_READY } muse_hatch_state_t;
typedef struct { muse_hatch_state_t state; } muse_hatch_status_t;
typedef struct { int battery_pct; bool usb, charging; } muse_power_t;
enum FontId { FONT_UNSCII16 };
static uint32_t passkey;   /* the phone's pairing passkey, while it's on show */
static void muse_wifi_status(muse_wifi_status_t *w) { w->state = MUSE_WIFI_CONNECTED; }
static void muse_ble_status(muse_ble_status_t *b) {
    *b = {MUSE_BLE_CONNECTED, passkey, {}};
    strcpy(b->name, "MuseGadget-STICKY-ABC123");
}
static void muse_hatch_status(muse_hatch_status_t *h) { h->state = MUSE_HATCH_NOT_SET; }   /* a first setup */
static int text_width(FontId, const char *t, int = 0) { return 8 * (int)strlen(t); }
static int fake_mic(void) { return 0; }
static struct { int (*audio_init)(void), (*mic_init)(void); bool touch_talk, touch; const char *talk_button; int frame_ms; }
    board = {nullptr, fake_mic, true, true, "talk", 250}, *muse_board = &board;
static muse_power_t muse_state_power(void) { return {-1, true, false}; }
static muse_mode_t muse_state_mode(float *t) { if (t) *t = 0; return MUSE_MODE_IDLE; }
static float muse_state_progress(void) { return 0; }
static float muse_state_level(void) { return 0; }
static float muse_state_happiness(void) { return 0; }
static bool muse_voice_reply_waiting(void) { return false; }
static void muse_state_caption(char *out, size_t n, uint32_t *version) { (void)n, (void)version; out[0] = 0; }
static void muse_pixel_render(const muse_pose_t *) {}
static void render_art(int) {}
static bool muse_state_asleep(void) { return false; }
static void muse_state_set_asleep(bool) {}
static void muse_state_poke(void) {}
static void muse_input_touch_talk(bool) {}
static void xTaskNotifyGive(TaskHandle_t) {}
static int64_t esp_timer_get_time(void) { return 0; }
struct TouchEvent;
static int xQueueSend(QueueHandle_t, const TouchEvent *, int) { return pdTRUE; }
struct InputSnapshot {};
struct App { bool invalidated() { return false; } };
static App app, *g_app = &app;
static void navigation_changed(void) {}
static void set_page(bool) {}
static void handle_touch(void) {}
static void image_hide(void) {}
static bool settings_tick(void) { return false; }
static void draw(const InputSnapshot &);
static TickType_t xTaskGetTickCount(void);
static uint32_t ulTaskNotifyTake(int clear, TickType_t wait);
#include "eink_face.inc"
#include "eink_touch.inc"
#include "eink_loop.inc"

/* The loop's frames: each wait runs the next step, then a frame is due; after the last step the loop ends. */
struct Done {};
static std::vector<std::function<void()>> steps;
static size_t step;
static TickType_t ticks;
static TickType_t xTaskGetTickCount(void) { return ticks; }
static uint32_t ulTaskNotifyTake(int, TickType_t) {
    if (step == steps.size()) throw Done{};
    steps[step++]();
    ticks += 1000;
    return 1;
}
static void tap(void) { touch_sample(true, 240, 400); touch_sample(false, 240, 400); }
/* The panel's refresh: a tap may land while it runs (before the frame it brings is on show). */
static std::function<void()> during_refresh;
static int presents;
static void draw(const InputSnapshot &) {
    if (during_refresh) {
        auto tap_now = during_refresh;
        during_refresh = nullptr;
        tap_now();
    }
    presents++;
}
static void run(void) {
    try { ui_task(nullptr); } catch (const Done &) {}
    assert(step == steps.size());
}

int main(int argc, char **argv) {
    assert(argc == 2);
    muse_link_set_prompt_ui();   /* the e-paper UI's muse_ui_start */
    muse_link_set_state(MUSE_LINK_UNPAIRED);
    if (!strcmp(argv[1], "first_frame")) {
        steps = {
            [] {
                muse_link_set_state(MUSE_LINK_CONFIRM);   /* a phone's first setup asks for the press */
                tap();                                    /* before the frame that shows it */
                assert(!link_confirms());
                during_refresh = tap;                     /* and while that frame's refresh runs */
            },
            [] {
                assert(presents && s_drawn.confirm && !link_confirms());
                tap();                                    /* on show now */
                assert(link_confirms() == 1);
            },
        };
    } else if (!strcmp(argv[1], "passkey")) {
        steps = {
            [] { passkey = 123456; muse_link_set_state(MUSE_LINK_CONFIRM); },
            [] {
                assert(presents && !s_drawn.confirm);     /* the passkey on the card, not the prompt */
                tap();
                assert(!link_confirms());
                passkey = 0;                              /* entered: the prompt comes back */
                during_refresh = tap;
            },
            [] {
                assert(s_drawn.confirm && !link_confirms());
                tap();
                assert(link_confirms() == 1);
            },
        };
    } else if (!strcmp(argv[1], "settling") || !strcmp(argv[1], "settled")) {
        /* A board that drives changed pixels over several presents: while the face's animation keeps it pending,
         * the prompt arms at its settle depth; with nothing pending, at its first frame. */
        static bool animating;
        static const BoardRendering settling = {nullptr, [](bool) { presents++; }, nullptr, [] { return animating; }, 5};
        animating = !strcmp(argv[1], "settling");
        s_board_rendering = &settling;
        steps = {[] { muse_link_set_state(MUSE_LINK_CONFIRM); }};
        for (int i = 1; animating && i < 5; ++i) {
            steps.push_back([] { assert(s_drawn.confirm); tap(); assert(!link_confirms()); });
        }
        steps.push_back([] { tap(); assert(link_confirms() == 1); });
    } else {
        return 2;
    }
    run();
    return 0;
}
"""

# The Link button (boards without the Muse UI): its short press is reported
# after the release, with where the button was last seen up before the press
# (Link's prompt armings, link_pairing_confirm_seq).
BUTTON_HARNESS = r'''
#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "fakes.h"
#include "stack_monitor.h"
static int64_t clock_us, end_us;
static int64_t press_from_us[2], press_to_us[2];
static int64_t armed_at_us;   /* Link arms its prompt then (link_pairing_confirm_seq: 0, then 1) */
static jmp_buf done;
int64_t esp_timer_get_time(void) { return clock_us; }
uint32_t link_pairing_confirm_seq(void) { return clock_us >= armed_at_us; }
int gpio_get_level(int gpio) {
    (void)gpio;
    for (int i = 0; i < 2; i++)
        if (clock_us >= press_from_us[i] && clock_us < press_to_us[i]) return 0;
    return 1;
}
void vTaskDelay(int ticks) { clock_us += (int64_t)ticks * 1000; if (clock_us >= end_us) longjmp(done, 1); }
void stack_monitor_poll(stack_monitor_t *s) { (void)s; }
#include "button.c"
static int shorts, longs, claims;
static bool claim;
static int64_t claim_at_us;
static uint32_t up_seqs[2], claim_up_seq;
static void on_short(void) { up_seqs[shorts++] = button_press_up_seq(); }
static void on_other(void) { assert(0); }
static int doubles;
static void on_double(void) { doubles++; }
static bool on_claim(uint32_t up_seq) { claims++; claim_at_us = clock_us; claim_up_seq = up_seq; return claim; }
static void on_long(void) { longs++; }
int main(void) {
    s_short_press_cb = on_short; s_double_press_cb = on_other; s_long_press_cb = on_other;
    clock_us = 0; end_us = 3000 * 1000; armed_at_us = 300 * 1000;
    press_from_us[0] = 210 * 1000; press_to_us[0] = 520 * 1000;    /* across a prompt armed at 300 ms */
    press_from_us[1] = 1210 * 1000; press_to_us[1] = 1420 * 1000;
    if (!setjmp(done)) button_task(NULL);
    assert(shorts == 2);
    /* The first press began before 300 ms (last seen up before the arming): Link refuses it. The second began
     * after. */
    assert(up_seqs[0] == 0 && up_seqs[1] == 1);
    /* Armed between the last up poll and the press's first: still seen up only before it. */
    shorts = 0; clock_us = 0; armed_at_us = 1230 * 1000;
    press_from_us[0] = 1210 * 1000; press_to_us[0] = 1420 * 1000;
    press_from_us[1] = 2210 * 1000; press_to_us[1] = 2420 * 1000;
    if (!setjmp(done)) button_task(NULL);
    assert(shorts == 2 && up_seqs[0] == 0 && up_seqs[1] == 1);
    /* A gadget's setup prompt takes the press at its down edge (button_set_confirm): it confirms there, and
     * held on past 5 s it's still no long press (setup reset) and no tap. */
    s_short_press_cb = on_other; s_double_press_cb = on_other; s_long_press_cb = on_long;
    button_set_confirm(on_claim);
    claim = true;
    clock_us = 0; end_us = 8000 * 1000; armed_at_us = 300 * 1000;
    press_from_us[0] = 1010 * 1000; press_to_us[0] = 7010 * 1000;
    press_from_us[1] = press_to_us[1] = 0;
    if (!setjmp(done)) button_task(NULL);
    assert(claims == 1 && longs == 0);
    assert(claim_at_us >= 1010 * 1000 && claim_at_us < 1100 * 1000);   /* at the down edge */
    assert(claim_up_seq == 1);   /* seen up after the arming */
    /* A short one too: one press. */
    clock_us = 0; end_us = 3000 * 1000;
    press_from_us[0] = 1010 * 1000; press_to_us[0] = 1100 * 1000;
    if (!setjmp(done)) button_task(NULL);
    assert(claims == 2 && longs == 0);
    /* Not claimed (no prompt waits): the 5 s hold is the long press, as before. */
    claim = false;
    clock_us = 0; end_us = 8000 * 1000;
    press_from_us[0] = 1010 * 1000; press_to_us[0] = 7010 * 1000;
    if (!setjmp(done)) button_task(NULL);
    assert(claims == 3 && longs == 1);
    /* Held from before the prompt, let go just before it arms and pressed again before the task's next read: the
     * arming's read saw the release, so the task's next read is that release and then the new press, which the
     * prompt takes as seen up after it armed. */
    claim = true; claims = 0;
    clock_us = 0; end_us = 3000 * 1000; read_at_us = -1; armed_at_us = 1230 * 1000;
    press_from_us[0] = 1010 * 1000; press_to_us[0] = 1225 * 1000;
    press_from_us[1] = 1240 * 1000; press_to_us[1] = 1400 * 1000;
    if (!setjmp(done)) button_task(NULL);
    assert(claims == 2 && claim_up_seq == 1 && claim_at_us == 1250 * 1000 && longs == 1);
    /* Home Link (no setup prompt takes the press at its edge): a tap just before the prompt arms and a tap after it,
     * within one double-press window. The first was the prompt's and counts toward nothing, so the second is a single
     * press, seen up after the arming (it confirms). */
    button_set_confirm(NULL);
    s_short_press_cb = on_short; s_double_press_cb = on_double; s_long_press_cb = on_other;
    shorts = 0; clock_us = 0; end_us = 3000 * 1000; read_at_us = -1; armed_at_us = 1300 * 1000;
    press_from_us[0] = 1110 * 1000; press_to_us[0] = 1220 * 1000;
    press_from_us[1] = 1410 * 1000; press_to_us[1] = 1520 * 1000;
    if (!setjmp(done)) button_task(NULL);
    assert(doubles == 0 && shorts == 1 && up_seqs[0] == 1);
    puts("ok");
    return 0;
}
'''

BUTTON_FAKES = r'''
#pragma once
#include <stdint.h>
#define CONFIG_HOMEHUB_BUTTON_GPIO 0
#ifndef CONFIG_HOMEHUB_VOICE
#define CONFIG_HOMEHUB_VOICE 0
#endif
typedef int esp_err_t;
#define ESP_OK 0
typedef struct { uint64_t pin_bit_mask; int mode, pull_up_en, pull_down_en, intr_type; } gpio_config_t;
#define GPIO_MODE_INPUT 1
#define GPIO_PULLUP_ENABLE 1
#define GPIO_PULLDOWN_DISABLE 0
#define GPIO_INTR_DISABLE 0
static inline esp_err_t gpio_config(const gpio_config_t *c) { (void)c; return ESP_OK; }
static inline const char *esp_err_to_name(esp_err_t e) { (void)e; return "err"; }
int gpio_get_level(int gpio);
int64_t esp_timer_get_time(void);
uint32_t link_pairing_confirm_seq(void);
void vTaskDelay(int ticks);
#define pdMS_TO_TICKS(ms) (ms)
static inline int xTaskCreate(void (*fn)(void *), const char *name, int stack, void *arg, int prio, void *handle)
{
    (void)fn; (void)name; (void)stack; (void)arg; (void)prio; (void)handle;
    return 1;
}
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
/* muse_local_press.h: the update's confirm press (not under test here: no prompt shows). */
#include <stdbool.h>
static inline bool muse_local_press_prompting(void) { return false; }
static inline bool muse_local_press_note(const char *what) { (void)what; return false; }
/* muse_bootguard.h: the way into SAFE stays closed here (no press counts as one). */
#include <stdbool.h>
static inline bool muse_bootguard_entry_open(void) { return false; }
static inline void muse_bootguard_entry_watch(bool (*key_down)(void)) { (void)key_down; }
'''


class PairingFreshPress(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.cc = shlex.split(os.environ.get("CC", "cc"))
        if not cls.cc or not shutil.which(cls.cc[0]):
            raise unittest.SkipTest("C compiler unavailable")
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        board = (MUSE / "muse_board.c").read_text()
        source = (MUSE / "muse_input.c").read_text()
        link = (MUSE / "muse_link.c").read_text()
        echoear = (MUSE / "boards/board_echoear.c").read_text()
        capabilities = (MUSE / "board_capabilities.c").read_text()
        code = MUSE_HARNESS
        code += block(link, "/* The prompt's showings", "\nconst char *muse_link_state_name(")
        code += block(link, "/* up_seq: the showing read before", "\nvoid muse_link_reset_setup(")
        code += block(source, "static atomic_uint s_touch_talk_events;", "\n/* The console's key=:")
        code += block(source, "void muse_input_touch_down(void)", "\nstatic atomic_bool s_touch_tap;")
        code += block(board, "#define DEBOUNCE_SAMPLES", "#define DEBOUNCE_POLL_MS")
        code += block(board, "static bool raw_pressed(", "\nvoid muse_gpio_buttons_wait(")
        code += block(source, "/* The board's keys, polled,", "\nstatic void input_task(")
        code += block(source, "/* Talk button: push-to-talk", "\n/* Keyboard menus")
        code += "\n#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2\n" + VOCAT_CAPACITIVE_FAKES
        code += block(echoear, "static unsigned poll_buttons(", "/* Both variants")
        code += block(capabilities, "static const char *const s_capacitive_events[]", "void board_capabilities_init(")
        code += "#define CONFIG_MUSE_GADGET_BLE_LIVE_CALL 1\n"
        code += (MUSE / "boards/two_pad_gestures.c").read_text().replace('#include "two_pad_gestures.h"', '#include "boards/two_pad_gestures.h"')
        code += block(source, "/* Capacitive gesture routing.", "\n#endif\n\n/* Talk button: push-to-talk") + "\n#endif\n"
        code += NEW_BOARD_FAKES
        wio = (MUSE / "boards/board_seeed_wio_tracker_l2.c").read_text()
        code += block(wio, "static unsigned poll_buttons(void)", "\nstatic const muse_board_t s_board").replace(
            "static unsigned poll_buttons(void)", "static unsigned wio_poll(void)", 1)
        fnk = (MUSE / "boards/board_fnk0104b.c").read_text()
        code += "\n".join(re.findall(r"^#define TOUCH_REG_(?:TD_STATUS|P1)\b.*", fnk, re.M))
        code += "\n" + re.sub(r"\b(touch_read_regs|touch_read_cb|s_touch_dev|TOUCH_LOST_READS)\b",
                              lambda m: {"touch_read_regs": "fnk_read_regs", "touch_read_cb": "fnk_touch_read",
                                         "s_touch_dev": "s_fnk_dev", "TOUCH_LOST_READS": "FNK_LOST_READS"}[m[1]],
                              block(fnk, "static esp_err_t touch_read_regs(", "\nstatic lv_display_t *display_start("))
        xiao = (MUSE / "boards/board_seeed_xiao_s3_147.c").read_text()
        code += '\n#include "boards/xiao_147_touch.h"\nstatic lv_point_t s_touch_point;\n'
        code += re.sub(r"\bs_touch\b", "s_xiao_touch", block(xiao, "static void touch_read(lv_indev_t",
                                                             "\nstatic esp_err_t panel_configure(")).replace(
            "static void touch_read(", "static void xiao_touch_read(", 1)
        code += '\n#if !CONFIG_MUSE_BOARD_ESP_VOCAT_1_2\n#include "boards/ostb_echoear_touch.h"\n'
        code += re.sub(r"\bs_touch\b", "s_ostb_touch", block(echoear, "#define TOUCH_REG_NO_AUTO_SLEEP",
                                                             "static i2c_master_dev_handle_t s_touch;"))
        code += "static bool s_touch_awake_due;\n" + re.sub(r"\bs_touch\b", "s_ostb_touch", block(
            echoear, "static void touch_keep_awake(void)", "#endif\n\nstatic esp_err_t init("))
        code += re.sub(r"\bs_touch\b", "s_ostb_touch", block(echoear, "static void touch_read(lv_indev_t",
                                                             "static unsigned poll_buttons(")).replace(
            "static void touch_read(", "static void ostb_touch_read(", 1) + "\n#endif\n"
        gnd = (MUSE / "boards/board_opengnd_sku01.c").read_text()
        code += "\n".join(re.findall(r"^#define (?:TOUCH_REG_DATA|TOUCH_CMD_CLEAR|TOUCH_LOST_READS|LCD_H_RES|LCD_V_RES)\b.*",
                                     gnd, re.M))
        code += "\n" + block(gnd, "static void touch_read_cb(", "\nstatic lv_display_t *display_start(")
        lcd = (MUSE / "boards/board_waveshare_s3_lcd349.c").read_text()
        code += "\n".join(re.findall(r"^#define (?:LCD_W|LCD_H)\b.*", lcd, re.M))
        code += "\n" + block(lcd, "#define TOUCH_GAP_US", "\nstatic uint32_t tick_ms(").replace(
            "static void touch_read(", "static void lcd349_touch_read(", 1)
        passport = (MUSE / "boards/board_ai_passport.c").read_text()
        code += AI_PASSPORT_FAKES
        code += "\n".join(re.findall(r"^#define BTN_(?:UP_MAX_MV|DOWN_MAX_MV|OK_MAX_MV|STABLE)\b.*", passport, re.M))
        code += "\n" + block(passport, "typedef enum { KEY_NONE", "\n")
        code += "\nstatic btn_key_t s_key, s_key_seen;\nstatic uint8_t s_key_count;\n"
        code += block(passport, "static btn_key_t key_at(int mv)", "\nstatic btn_key_t read_key(void)")
        code += block(passport, "static unsigned key_edges(", "\nstatic esp_err_t gauge_read(").replace(
            "static unsigned poll_buttons(void)", "static unsigned passport_poll(void)", 1)
        code += "\n#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2\n" + VOCAT_TOUCH_FAKES
        code += block(echoear, "/* A read that works with no finger", "#else\n#define TOUCH_REG_NO_AUTO_SLEEP")
        code += block(echoear, "static void touch_read(lv_indev_t", "static unsigned poll_buttons(").replace(
            "static void touch_read(", "static void vocat_touch_read(", 1) + "\n#endif\n"
        code += MUSE_CASES
        (out / "muse.c").write_text(code)
        flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-g", "-I", str(MUSE),
                 *sanitizer_flags()]
        subprocess.run([*cls.cc, *flags, str(out / "muse.c"), "-o", str(out / "muse")], check=True)
        subprocess.run([*cls.cc, *flags, "-DRELEASE_BUILD", str(out / "muse.c"), "-o", str(out / "muse_rel")],
                       check=True)
        subprocess.run([*cls.cc, *flags, "-DRELEASE_BUILD", "-DCONFIG_MUSE_BOARD_ESP_VOCAT_1_2=1", "-DCONFIG_MUSE_APP_VIEW=1",
                        str(out / "muse.c"), "-o", str(out / "vocat")], check=True)
        cover = COVER_HARNESS
        cover += block(link, "/* The prompt's showings", "\nconst char *muse_link_state_name(")
        cover += block(link, "/* up_seq: the showing read before", "\nvoid muse_link_reset_setup(")
        cover += COVER_CASES
        (out / "cover.c").write_text(cover)
        subprocess.run([*cls.cc, *flags, str(out / "cover.c"), "-o", str(out / "cover")], check=True)
        eink = (MUSE / "eink/muse_eink_ui.cpp").read_text()
        (out / "epaper_link.c").write_text(cover[:cover.index(COVER_CASES)] + EPAPER_LINK)
        (out / "eink_face.inc").write_text(block(eink, "static const char *const MODE_NAMES", "/* ─── The face ─"))
        (out / "eink_touch.inc").write_text(block(eink, "struct TouchEvent {", "static void touch_task("))
        (out / "eink_loop.inc").write_text(block(eink, "static void ui_task(void *arg)", "/* The read layout's page"))
        (out / "epaper.cpp").write_text(EPAPER_HARNESS)
        cls.ui_start = block(eink, 'extern "C" esp_err_t muse_ui_start(void)', "\n}\n")
        subprocess.run([*cls.cc, *flags, "-c", str(out / "epaper_link.c"), "-o", str(out / "epaper_link.o")], check=True)
        cxx = shlex.split(os.environ.get("CXX", "c++"))
        subprocess.run([*cxx, "-std=c++20", *flags[1:], "-I", str(out), "-I", str(MUSE / "eink"),
                        str(out / "epaper.cpp"), str(out / "epaper_link.o"), "-o", str(out / "epaper")], check=True)
        (out / "inc").mkdir()
        for name in ("driver/gpio.h", "freertos/FreeRTOS.h", "freertos/task.h", "esp_log.h", "esp_timer.h",
                     "muse_bootguard.h", "muse_local_press.h", "sdkconfig.h"):   # sdkconfig: no BLE gadget here
            path = out / "inc" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('#include "fakes.h"\n')
        (out / "inc/fakes.h").write_text(BUTTON_FAKES)
        (out / "inc/cJSON.h").write_text("typedef struct cJSON cJSON;\n")   # link_pairing.h's, unused here
        (out / "button_harness.c").write_text(BUTTON_HARNESS)
        subprocess.run([*cls.cc, *flags, "-Wno-unused-parameter", "-I", str(out / "inc"), "-I", str(ROOT / "main"),
                        str(out / "button_harness.c"), "-o", str(out / "button")], check=True)
        cls.out = out

    def run_case(self, case, exe="muse", timeout=None):
        result = subprocess.run([str(self.out / exe), case], capture_output=True, text=True, timeout=timeout)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_a_press_debouncing_when_the_prompt_arms_confirms_nothing(self):
        self.run_case("debouncing")

    def test_a_press_before_the_prompt_reported_after_a_stall_confirms_nothing(self):
        self.run_case("stalled")

    def test_a_note_held_through_the_prompt_then_a_press_confirms(self):
        self.run_case("quick")

    def test_press_after_the_prompt_confirms(self):
        self.run_case("after")

    def test_a_press_under_way_when_another_prompt_replaces_it_confirms_neither(self):
        self.run_case("replaced")

    def test_an_app_close_control_alone_keeps_pairing_by_press(self):
        self.run_case("close_only")

    def test_a_board_that_confirms_on_screen_takes_no_press(self):
        self.run_case("screen_only")

    def test_a_face_held_from_before_the_prompt_confirms_nothing_and_never_talks(self):
        self.run_case("held")

    def test_a_touch_down_before_the_prompt_drained_after_it_confirms_nothing(self):
        self.run_case("drained")

    def test_a_touch_seen_up_only_before_the_prompt_confirms_nothing(self):
        self.run_case("touch_reads")

    def test_a_press_before_the_prompts_first_frame_confirms_nothing(self):
        self.run_case("first_frame")

    def test_a_press_while_the_prompt_is_covered_confirms_nothing(self):
        self.run_case("screen", "cover")
        self.run_case("no_screen", "cover")
        self.run_case("asleep", "cover")
        self.run_case("taken_over", "cover")

    def test_epaper_arms_the_prompt_once_its_frame_is_presented(self):
        # Before its first frame, or during the refresh that shows it, a tap confirms nothing; so does one while the
        # passkey has replaced it on the card. The e-paper UI registers as the screen that draws it.
        self.run_case("first_frame", "epaper")
        self.run_case("passkey", "epaper")
        # A board that settles its pixels over several presents arms it once they're drawn.
        self.run_case("settling", "epaper")
        self.run_case("settled", "epaper")
        self.assertIn("muse_link_set_prompt_ui();", self.ui_start)

    def test_one_screen_tap_confirms(self):
        self.run_case("screen")

    def test_setting_up_again_in_setup_mode_takes_one_press(self):
        self.run_case("resetup")

    def test_a_talk_press_on_a_resetup_prompt_dismisses_and_the_second_key_confirms(self):
        self.run_case("resetup_talk")

    def test_the_back_gesture_dismisses_only_if_its_finger_went_down_after_the_prompt_showed(self):
        self.run_case("dismiss")

    def test_the_back_gesture_never_dismisses_a_takeovers_prompt_armed_after_its_check(self):
        self.run_case("dismiss_bound")

    def test_vocat_hold_releases_on_lift_and_cannot_approve_pairing(self):
        self.run_case("vocat_pads", "vocat")

    def test_unclaimed_swipes_route_to_volume(self):
        self.run_case("vocat_cap_swipes", "vocat")

    def test_claimed_cap_distinguishes_swipes_and_button_edges(self):
        self.run_case("vocat_cap_app_events", "vocat")

    def test_cap_position_stream_is_separate_from_gesture_events(self):
        self.run_case("vocat_cap_position", "vocat")

    def test_slider_position_stays_with_the_contact_owner(self):
        self.run_case("vocat_cap_position_handoff", "vocat")

    def test_partial_axis_flick_and_centered_squeeze(self):
        self.run_case("vocat_partial_axis", "vocat")

    def test_flick_duration_excludes_the_release_debounce(self):
        self.run_case("vocat_flick_duration", "vocat")

    def test_firm_scan_count_hold_plateau_and_release_debounce(self):
        self.run_case("vocat_button_timing", "vocat")

    def test_weak_approach_rearms_and_invalid_scan_cancels_pending(self):
        self.run_case("vocat_approach_and_gap", "vocat")

    def test_idle_scan_gaps_do_not_consume_the_next_tap(self):
        self.run_case("vocat_idle_gap_then_tap", "vocat")

    def test_baseline_rejects_unstable_and_incomplete_windows(self):
        self.run_case("vocat_baseline", "vocat")

    def test_slider_stays_held_when_the_benchmark_follows_a_finger(self):
        self.run_case("vocat_benchmark_follows_contact", "vocat")

    def test_lagging_benchmark_does_not_hide_the_tap_after_a_hold(self):
        self.run_case("vocat_benchmark_lags_after_lift", "vocat")

    def test_a_contact_the_pads_absorb_ends_without_a_restart(self):
        self.run_case("vocat_absorbed_contact_ends", "vocat")

    def test_a_talk_hold_ends_at_lift_when_the_pad_settles_higher(self):
        self.run_case("vocat_held_talk_ends_at_new_idle", "vocat")

    def test_a_gap_cancelled_contact_frees_the_pads_at_a_new_level(self):
        self.run_case("vocat_cancelled_contact_new_idle", "vocat")

    def test_a_held_pad_press_carries_its_contact_start(self):
        self.run_case("vocat_held_press_time", "vocat")

    def test_a_flick_steps_volume_like_the_face_swipe(self):
        self.run_case("vocat_flick_volume", "vocat")

    def test_hover_taps_hold_through_movement_and_screen_handoff(self):
        self.run_case("vocat_pad_controls", "vocat")

    def test_swipes_do_nothing_asleep_in_the_menu_or_under_a_card(self):
        self.run_case("vocat_cap_guards", "vocat")

    def test_a_slow_drag_emits_no_button_events(self):
        self.run_case("vocat_cap_drag", "vocat")

    def test_flick_crosses_below_press_threshold_once_and_rejects_gaps(self):
        self.run_case("vocat_cap_fast", "vocat")

    def test_vocat_touch_counts_only_from_a_lift_read_or_no_touch_since(self):
        self.run_case("vocat_touch", "vocat")

    def test_wio_tracker_wake_key_counts_from_its_last_debounced_up_read(self):
        self.run_case("wio_wake")

    def test_a_touch_point_off_the_panel_is_no_lift(self):
        self.run_case("xiao_touch")
        self.run_case("ostb_touch")

    def test_fnk_touch_not_read_is_no_lift_and_no_release(self):
        self.run_case("fnk_touch")

    def test_opengnd_touch_report_not_read_is_no_lift(self):
        self.run_case("opengnd_touch")

    def test_lcd349_touch_not_read_is_no_lift_yet_a_dead_bus_ends_the_hold(self):
        self.run_case("lcd349_touch")

    def test_ai_passport_ladder_not_read_is_no_key_up_yet_a_dead_adc_ends_the_press(self):
        self.run_case("passport_keys")

    def test_the_bench_confirms_in_a_release_build_too(self):
        self.run_case("bench", "muse_rel")

    def test_link_button_reports_where_its_press_was_last_seen_up_and_a_prompt_takes_its_press(self):
        result = subprocess.run([str(self.out / "button")], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


# A screenless BLE audio board's button (CONFIG_MUSE_GADGET_BLE_AUDIO without the Muse UI, a voice board's talk
# key): the GPIO's own down edge is the gadget's key press that opens a client's start_mic (mg_ble_press).
BLE_BUTTON_HARNESS = r'''
#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "fakes.h"
#include "stack_monitor.h"
static int64_t clock_us, end_us, down_from_us, down_to_us;
static jmp_buf done;
int64_t esp_timer_get_time(void) { return clock_us; }
int gpio_get_level(int gpio) { (void)gpio; return clock_us >= down_from_us && clock_us < down_to_us ? 0 : 1; }
/* The wait between reads, its poll period; no prompt arms here (link_pairing_confirm_seq stays 0). */
uint32_t ulTaskNotifyTake(int clear, int ticks) {
    (void)clear;
    clock_us += (int64_t)ticks * 1000;
    if (clock_us >= end_us) longjmp(done, 1);
    return 0;
}
uint32_t link_pairing_confirm_seq(void) { return 0; }
void link_pairing_button_read(uint32_t seq) { (void)seq; }
void link_pairing_set_arm_hook(bool (*hook)(void)) { (void)hook; }
void stack_monitor_poll(stack_monitor_t *s) { (void)s; }
/* mg_ble.h: each press it's told of */
static int presses, talks, longs;
static uint8_t press_src;
static int64_t press_at_us;
void mg_ble_press(uint8_t src) { presses++; press_src = src; press_at_us = clock_us; }
#include "button.c"
static bool on_talk(bool down) { talks += down; return true; }
static void on_long(void) { longs++; }
static void on_tap(void) {}
/* The button down from `from` to `to` (ms; equal: never), polled until `end`. */
static void run(int64_t from, int64_t to, int64_t end) {
    presses = talks = longs = 0;
    press_src = MG_PRESS_SRC_NONE;
    press_at_us = -1;
    down_from_us = from * 1000; down_to_us = to * 1000; clock_us = 0; end_us = end * 1000;
    if (!setjmp(done)) button_task(NULL);
}
static bool at_edge(int64_t from) { return press_at_us >= from * 1000 && press_at_us < (from + POLL_MS) * 1000; }
int main(void) {
    s_short_press_cb = on_tap; s_double_press_cb = on_tap; s_long_press_cb = on_long;
    /* Never pressed: no press. */
    run(0, 0, 3000);
    assert(presses == 0);
    /* A tap: one press, at its down edge, the gadget's own key (a physical source start_mic counts). */
    run(1010, 1150, 3000);
    assert(presses == 1 && at_edge(1010));
    assert(press_src == MG_PRESS_SRC_KEY && mg_press_src_physical(press_src));
    /* Held past 5 s (the setup reset): the one press, at its edge; none while held or at the release. */
    run(1010, 7010, 8000);
    assert(presses == 1 && at_edge(1010) && longs == 1);
    /* The talk key (the voice's press callback takes it, no tap or hold): still the gadget's press. */
    button_set_press_cb(on_talk);
    run(1010, 2010, 3000);
    assert(presses == 1 && at_edge(1010) && talks == 1);
    puts("ok");
    return 0;
}
'''


class AScreenlessBoardsKeyOpensStartMic(unittest.TestCase):
    """On a screenless BLE audio board nothing else tells mg_ble of a press, so a proven start_mic was answered
    press_required forever on a release image: main/button.c's real GPIO edge is that press (as muse_glue's press hook
    is on Muse boards), once per press, and only an edge of the button itself."""

    def test_the_buttons_own_press_edge(self):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or not shutil.which(cc[0]):
            self.skipTest("C compiler unavailable")
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            inc = out / "inc"
            for name in ("driver/gpio.h", "freertos/FreeRTOS.h", "freertos/semphr.h", "freertos/task.h", "esp_log.h",
                         "esp_timer.h", "muse_bootguard.h", "muse_local_press.h"):
                (inc / name).parent.mkdir(parents=True, exist_ok=True)
                (inc / name).write_text('#include "fakes.h"\n')
            (inc / "cJSON.h").write_text("typedef struct cJSON cJSON;\n")   # link_pairing.h's, unused here
            (inc / "sdkconfig.h").write_text("#pragma once\n#define CONFIG_MUSE_GADGET_BLE_AUDIO 1\n"
                                             "#define CONFIG_MUSE_ENABLED 0\n#include \"fakes.h\"\n")
            (inc / "mg_ble.h").write_text("#pragma once\n#include <stdint.h>\nvoid mg_ble_press(uint8_t src);\n")
            (inc / "fakes.h").write_text(BUTTON_FAKES)
            (out / "h.c").write_text(BLE_BUTTON_HARNESS)
            # The fakes first (mg_ble.h), then button.c's own directory and the real mg_press_src.h.
            r = subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                                "-Wno-unused-parameter", "-g", *sanitizer_flags(),
                                "-DCONFIG_HOMEHUB_VOICE=1", "-I", str(inc), "-I", str(ROOT / "main"),
                                "-I", str(ROOT / "components/muse_gadget_ble/include"), str(out / "h.c"),
                                "-o", str(out / "h")], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = subprocess.run([str(out / "h")], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertEqual(r.stdout.strip(), "ok")


if __name__ == "__main__":
    unittest.main()
