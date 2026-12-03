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

"""Only a press that began after the pairing prompt showed confirms it.

Compiles the real debounced GPIO button, the input task's record of where a
press began, the touch reads', the talk-button input, Muse's prompt and its
confirm press, and the Link button task. Link is modelled as
link_pairing_confirm_active_session() checks a press (its own prompt's arm
time; test_link_pairing_handshake runs the real one). A press already down or
debouncing when the prompt showed, or reported late by a stalled input task,
confirms nothing and does nothing else; the next press confirms.
"""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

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
typedef struct { gpio_num_t gpio; bool active_high; bool pressed; uint8_t stable; } muse_gpio_button_t;
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m) ((void)(m))
#define portEXIT_CRITICAL(m) ((void)(m))
static int64_t clock_us;
static int level;                       /* the button's pin */
static int gpio_get_level(gpio_num_t gpio) { (void)gpio; return level; }
static int64_t esp_timer_get_time(void) { return clock_us; }
static bool asleep;
static bool muse_state_asleep(void) { return asleep; }
static void muse_state_set_asleep(bool on) { asleep = on; }
static void muse_state_poke(void) {}
static bool muse_menu_is_open(void) { return false; }
static void muse_menu_key(int key) { (void)key; }
static void set_asleep(bool on, const char *why) { (void)on; (void)why; }
enum { MUSE_MENU_SELECT, MUSE_PTT_DOWN, MUSE_PTT_UP };
static int downs, ups;
static void post(int type, bool wake) { (void)wake; downs += type == MUSE_PTT_DOWN; ups += type == MUSE_PTT_UP; }
static int fake_mic(void) { return 0; }
static struct {
    int (*audio_init)(void), (*mic_init)(void); bool keyboard, touch; const char *talk_button; uint8_t press_polls;
} board = { .mic_init = fake_mic, .talk_button = "boot" }, *muse_board = &board;
static bool s_talk_down;
#define MUSE_PASS_WHY_TALK 2
static bool muse_passcode_locked_at_press(void) { return false; }   /* test_muse_passcode covers the lock */
static void muse_passcode_request_keypad(int why) { (void)why; }

/* Link: a pairing waiting for its press (confirm_required), its prompt armed at link_armed_us: one press that began
 * after then confirms (app_confirm_pairing_press(), link_pairing_confirm_active_session()). On a set-up gadget
 * outside setup mode the talk key's press only dismisses it (test_link_gadget_setup runs app.c's). */
static bool pending, set_up, setup_mode;
static int64_t link_armed_us;
static int confirms, dismisses;
static bool link_press(int64_t pressed_after_us, bool talk_key) {
    if (!pending) return false;
    if (talk_key && set_up && !setup_mode) { dismisses++; pending = false; return true; }
    if (pressed_after_us >= link_armed_us) { confirms++; pending = false; }
    return true;
}
static void link_dismiss(void) { dismisses++; pending = false; }   /* Not now */
static void muse_state_set_caption(const char *fmt, ...) { (void)fmt; }
typedef struct {
    bool (*talk_press)(int64_t pressed_after_us, bool talk_key);
    void (*confirm_dismiss)(void);
} muse_link_ops_t;
static const muse_link_ops_t ops = { .talk_press = link_press, .confirm_dismiss = link_dismiss }, *s_ops = &ops;
typedef enum { MUSE_LINK_ONLINE = 1, MUSE_LINK_CONFIRM = 3 } muse_link_state_t;
static volatile muse_link_state_t s_state = MUSE_LINK_ONLINE;
static muse_link_state_t muse_link_state(void) { return s_state; }
static const char *TAG = "muse_link";
#define ESP_LOGI(tag, ...) ((void)(tag))
static void talk_button(unsigned ev);
bool muse_link_confirm_press(int64_t from_us);
bool muse_link_confirm_key_press(int64_t from_us);
bool muse_link_bench_confirm(void);
bool muse_link_confirm_dismiss(void);
void muse_link_set_state(muse_link_state_t state);
void muse_link_set_prompt_ui(void);
void muse_link_prompt_shown(void);
bool muse_link_prompt_armed(void);
void muse_input_touch_read(bool down, int64_t read_us);
void muse_input_pointer_read(bool down, int64_t read_us);
int64_t muse_input_touch_from_us(void);
void muse_input_touch_down(void);
void muse_input_press_from(int64_t from_us);
'''

MUSE_CASES = r'''
static muse_gpio_button_t btn = { .gpio = 0, .active_high = false, .pressed = false };
/* Link's prompt comes: Muse's state becomes MUSE_LINK_CONFIRM (Link armed its own just before), and the screen's
 * first frame of it arms Muse's. */
static void prompt_up(void) {
    pending = true; link_armed_us = clock_us;
    muse_link_set_state(MUSE_LINK_ONLINE); muse_link_set_state(MUSE_LINK_CONFIRM);
}
static void prompt_shows(void) { muse_link_prompt_shown(); }
static void prompt(int64_t ms) { clock_us = ms * 1000; prompt_up(); prompt_shows(); }
/* Another phone's prompt replaces it on the screen: Link arms its new one; Muse's stays up. */
static void link_rearms(int64_t ms) { clock_us = ms * 1000; pending = true; link_armed_us = clock_us; }
/* The input task's poll every 10 ms, from `from` to `to` ms: each stamped as it starts (input_task). */
static void run(int64_t from, int64_t to) {
    for (int64_t ms = from; ms < to; ms += 10) {
        clock_us = ms * 1000;
        press_poll_begin(clock_us);
        unsigned ev = muse_gpio_button_poll(&btn);
        press_poll_end();
        s_down_from_us = s_key_from_us;   /* a key's press (input_task) */
        if (ev) talk_button(ev);
    }
}
/* The touch panel read by LVGL (muse_touch.c), at `ms`. */
static void touch_read(int64_t ms, bool down) {
    clock_us = ms * 1000;
    if (down) muse_input_touch_down();   /* as LVGL's PRESSED, or a face's touch-down, sees it */
    muse_input_touch_read(down, clock_us);
}
/* A touch's talk press or release, reported now as `ev` (muse_input_touch_talk, drained by the input task). */
static void touch(unsigned ev) { s_down_from_us = touch_down_from(); talk_button(ev); }
static void reset(void) {
    muse_link_set_prompt_ui();   /* a screen draws the prompt: it arms at its first frame (prompt_shows) */
    memset(&btn, 0, sizeof(btn)); level = 1; board.touch = false; asleep = false;
    s_talk_down = false; s_state = MUSE_LINK_ONLINE;
    pending = set_up = setup_mode = false; confirms = downs = ups = dismisses = 0;
    run(0, 50); talk_button(MUSE_BTN_TALK_RELEASE);   /* clear talk_input's swallow */
}

/* Pressed just before the prompt: debouncing reports the press after the prompt showed. It began before: it confirms
 * nothing and never talks; let go and pressed again, it confirms. */
static void pressed_before_the_prompt(void) {
    reset();
    run(50, 1000);
    level = 0;                 /* the press starts */
    run(1000, 1010);           /* one sample in */
    prompt(1005);
    run(1010, 1500);           /* its edge lands at 1020 ms, after the prompt */
    assert(!confirms && pending && !downs);
    level = 1; run(1500, 1600);
    assert(!ups && !s_talk_down && pending);
    level = 0; run(1600, 1700);
    assert(confirms == 1 && !pending && !downs);
    level = 1; run(1700, 1800);
    assert(!ups);
}

/* The input task stalls for seconds (a long call on it): the press went down during the stall, before the prompt
 * showed, and is reported well after it. It confirms nothing; the next press does. */
static void stalled_input(void) {
    reset();
    run(50, 1000);             /* the last poll before the stall saw the key up */
    level = 0;                 /* pressed at ~1500 ms, held */
    prompt(2000);
    run(4000, 4200);           /* polling again: debounced, it's reported at 4020 ms */
    assert(!confirms && pending && !downs);
    level = 1; run(4200, 4300);
    level = 0; run(4300, 4400);
    assert(confirms == 1 && !pending && !downs);
}

/* Held from before the prompt (a voice note): no press edge while the prompt is up, so nothing confirms until the
 * next press, which does. */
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

/* The usual case: the prompt, then a press. */
static void press_after_the_prompt(void) {
    reset();
    run(50, 1000);
    prompt(1000);
    run(1000, 1400);
    level = 0; run(1400, 1500);
    assert(confirms == 1 && !downs);
    level = 1; run(1500, 1600);
    assert(!ups && !s_talk_down);
}

/* A press under way when another phone's prompt replaces the first (mid-debounce) began before the prompt it would
 * land on: it confirms nothing; the next press confirms the one up. */
static void replaced_prompt(void) {
    reset();
    run(50, 1000);
    prompt(1000);
    run(1000, 1400);
    level = 0; run(1400, 1410);
    link_rearms(1415);         /* another phone, mid-debounce */
    run(1410, 1600);
    assert(!confirms && pending && !downs);
    level = 1; run(1600, 1700);
    level = 0; run(1700, 1800);
    assert(confirms == 1 && !pending && !downs);
}

/* A finger held on the face, reported once the hold passes 500 ms (MUSE_BTN_TALK_HELD): down before the prompt
 * showed, it confirms nothing and never talks; down after, it's one press and confirms. */
static void held_face(void) {
    reset();
    touch_read(990, false);
    touch_read(1000, true);    /* the finger goes down */
    prompt(1100);
    clock_us = 1500 * 1000; touch(MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_HELD);
    assert(!confirms && pending && !downs);
    touch_read(2000, false);
    clock_us = 2000 * 1000; touch(MUSE_BTN_TALK_RELEASE);
    assert(!ups && pending);
    touch_read(2100, true);    /* down again, the prompt up */
    clock_us = 2600 * 1000; touch(MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_HELD);
    assert(confirms == 1 && !pending && !downs);
    touch_read(3000, false);
    clock_us = 3000 * 1000; touch(MUSE_BTN_TALK_RELEASE);
    assert(!ups);
}

/* A touch that went down while the panel wasn't read (the UI stalled), before the prompt showed, first read down
 * after it: it began before the prompt, so it confirms nothing and never talks; a touch read up and then down once
 * the prompt is up confirms. */
static void stalled_touch(void) {
    reset();
    touch_read(990, false);    /* the last read before the stall: no touch */
    prompt(1500);
    touch_read(3000, true);
    clock_us = 3010 * 1000; touch(MUSE_BTN_TALK_PRESS);
    assert(!confirms && pending && !downs);
    touch_read(3200, false);
    clock_us = 3200 * 1000; touch(MUSE_BTN_TALK_RELEASE);
    assert(!ups && pending);
    touch_read(3300, true);
    clock_us = 3310 * 1000; touch(MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE);
    assert(confirms == 1 && !pending && !downs && !ups);
    /* The prompt's Confirm disc and a confirm key take the same rule (muse_ui.c's from where the touch began). */
    reset();
    touch_read(990, false);
    prompt(1500);
    touch_read(3000, true);
    clock_us = 3100 * 1000; assert(muse_link_confirm_key_press(muse_input_touch_from_us()) && !confirms && pending);
    touch_read(3200, false);
    touch_read(3300, true);
    clock_us = 3400 * 1000; assert(muse_link_confirm_key_press(muse_input_touch_from_us()) && confirms == 1);
}

/* The cable mirror's pointer is its own touch source: on a board with no panel (the virtual display) its tap on
 * Confirm confirms; with a panel too, a finger held on the panel from before the prompt still confirms nothing while
 * the pointer reads no touch. */
static void mirror_pointer(void) {
    reset();
    clock_us = 990 * 1000; muse_input_pointer_read(false, clock_us);
    prompt(1000);
    clock_us = 1200 * 1000; muse_input_pointer_read(false, clock_us);
    clock_us = 1230 * 1000; muse_input_pointer_read(true, clock_us);
    assert(muse_link_confirm_key_press(muse_input_touch_from_us()) && confirms == 1);

    reset();
    touch_read(990, false);
    touch_read(995, true);     /* the finger goes down on the panel */
    prompt(1000);
    for (int64_t ms = 1010; ms < 1300; ms += 30) {
        touch_read(ms, true);
        clock_us = ms * 1000; muse_input_pointer_read(false, clock_us);
    }
    clock_us = 1300 * 1000;
    assert(muse_link_confirm_key_press(muse_input_touch_from_us()) && !confirms && pending);
    touch_read(1330, false);
    touch_read(1360, true);
    assert(muse_link_confirm_key_press(muse_input_touch_from_us()) && confirms == 1);
}

/* Before the prompt's first frame (it isn't armed yet): a key's edge, a touch's down and a confirm key's press
 * confirm nothing and never talk, held on into the prompt and let go there; the next press, once it shows,
 * confirms. */
static void before_the_first_frame(void) {
    reset();
    clock_us = 50 * 1000; prompt_up();
    level = 0; run(50, 150);         /* the edge lands before the first frame */
    assert(!confirms && pending && !downs);
    clock_us = 150 * 1000; prompt_shows();
    run(150, 300);
    level = 1; run(300, 400);
    assert(!confirms && pending && !ups && !s_talk_down);
    level = 0; run(400, 500);
    assert(confirms == 1 && !pending && !downs);
    level = 1; run(500, 600);
    assert(!ups);

    reset();
    touch_read(990, false);
    clock_us = 1000 * 1000; prompt_up();
    touch_read(1005, true);          /* a touch down before the first frame */
    clock_us = 1008 * 1000; prompt_shows();
    clock_us = 1010 * 1000; touch(MUSE_BTN_TALK_PRESS);
    touch_read(1200, false);
    clock_us = 1200 * 1000; touch(MUSE_BTN_TALK_RELEASE);
    assert(!confirms && pending && !downs && !ups);
    touch_read(1300, true);
    clock_us = 1300 * 1000; touch(MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE);
    assert(confirms == 1 && !pending && !downs && !ups);

    reset();
    set_up = true;                   /* a re-setup's confirm key (the second key, the Confirm disc) */
    clock_us = 1000 * 1000; prompt_up();
    clock_us = 1010 * 1000; assert(muse_link_confirm_key_press(clock_us) && !confirms && pending);
    clock_us = 1020 * 1000; prompt_shows();
    clock_us = 1300 * 1000; assert(muse_link_confirm_key_press(1100 * 1000) && confirms == 1 && !dismisses);
}

/* Screen confirmation: touch taps report press and release together (muse_input_touch_talk()), and the prompt's
 * Confirm calls muse_link_confirm_key_press(). One tap confirms, however soon after the prompt, a first setup or a
 * re-setup. */
static void screen_taps(void) {
    reset();
    touch_read(990, false);
    prompt(1000);
    touch_read(1005, false);
    touch_read(1010, true);
    clock_us = 1010 * 1000; touch(MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE);
    assert(confirms == 1 && !downs && !ups);

    reset();
    set_up = true;   /* a re-setup: the Confirm tap (a confirm key) confirms it */
    prompt(1000);
    clock_us = 1010 * 1000; assert(muse_link_confirm_key_press(1005 * 1000) && confirms == 1 && !dismisses);
    assert(!muse_link_confirm_key_press(1005 * 1000));   /* nothing waits: the press is the board's */
}

/* A stranger raised a re-setup prompt on a set-up gadget: the owner's talk press only dismisses it, never confirms,
 * and is never a turn; the second key (a confirm key) confirms it. */
static void resetup_talk_dismisses(void) {
    reset();
    set_up = true;
    run(50, 1000);
    prompt(1000);
    run(1000, 1400);
    level = 0; run(1400, 1500);
    level = 1; run(1500, 1600);
    assert(dismisses == 1 && !confirms && !pending && !downs && !ups);

    reset();
    set_up = true;
    prompt(1000);
    clock_us = 1300 * 1000;
    assert(muse_link_confirm_key_press(1200 * 1000) && confirms == 1 && !dismisses);
}

/* In setup mode (a board whose only key is its talk key, pressed at power-on) the talk key confirms a re-setup as a
 * first setup is: one short press confirms (and doesn't talk); so does one long one. */
static void resetup_one_press(void) {
    reset();
    set_up = setup_mode = true;
    run(50, 1000);
    prompt(1000);
    run(1000, 1400);
    level = 0; run(1400, 1500);
    level = 1; run(1500, 1600);
    assert(confirms == 1 && !dismisses && !pending && !downs && !ups);

    reset();
    set_up = setup_mode = true;
    run(50, 1000);
    prompt(1000);
    run(1000, 1400);
    level = 0; run(1400, 6000);    /* held 4.6 s: still one press */
    assert(confirms == 1 && !pending && !downs);
    level = 1; run(6000, 6100);
    assert(!ups && !s_talk_down);
}

/* A touch board, first setup: the talk key's press confirms too; the back gesture (muse_ui.c's swipe, Escape) ends
 * the prompt: Not now. */
static void dismiss_on_a_touch_board(void) {
    reset();
    board.touch = true;
    prompt(1000);
    clock_us = 1300 * 1000;
    assert(muse_link_confirm_dismiss() && dismisses == 1 && !pending && !confirms);
    run(1300, 2000);
    prompt(2000);
    run(2000, 2400);
    level = 0; run(2400, 2500);
    assert(confirms == 1 && dismisses == 1);
}

/* A press from a dark screen that began before the prompt wakes the screen to show it and confirms nothing. */
static void dark_screen_wakes(void) {
    reset();
    run(50, 1000);
    level = 0;
    run(1000, 1010);
    prompt(1005);
    asleep = true;
    run(1010, 1100);
    assert(!confirms && pending && !asleep && !downs);
}

/* The bench (>pair.confirm, the auto-confirm) presses now, as the key does, in any build, a re-setup included. */
static void bench(void) {
    reset();
    clock_us = 1000 * 1000; prompt_up();   /* on its way to the screen */
    clock_us = 1100 * 1000;
    assert(!muse_link_bench_confirm() && !confirms && pending);   /* not shown yet: none */
    prompt_shows();
    clock_us = 1300 * 1000;
    assert(muse_link_bench_confirm() && confirms == 1);
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "before")) pressed_before_the_prompt();
    else if (!strcmp(argv[1], "stalled")) stalled_input();
    else if (!strcmp(argv[1], "quick")) quick_release_and_press();
    else if (!strcmp(argv[1], "after")) press_after_the_prompt();
    else if (!strcmp(argv[1], "replaced")) replaced_prompt();
    else if (!strcmp(argv[1], "screen")) screen_taps();
    else if (!strcmp(argv[1], "held")) held_face();
    else if (!strcmp(argv[1], "stalled_touch")) stalled_touch();
    else if (!strcmp(argv[1], "mirror")) mirror_pointer();
    else if (!strcmp(argv[1], "first_frame")) before_the_first_frame();
    else if (!strcmp(argv[1], "resetup")) resetup_one_press();
    else if (!strcmp(argv[1], "resetup_talk")) resetup_talk_dismisses();
    else if (!strcmp(argv[1], "dismiss")) dismiss_on_a_touch_board();
    else if (!strcmp(argv[1], "dark")) dark_screen_wakes();
    else if (!strcmp(argv[1], "bench")) bench();
    else return 2;
    return 0;
}
'''

# The Link button (boards without the Muse UI): its short press is reported after the release, with when the button
# was last seen up before the press; a gadget's prompt takes the press at its down edge with the same time.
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
static jmp_buf done;
int64_t esp_timer_get_time(void) { return clock_us; }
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
static int64_t after_us[2], claim_at_us, claim_after_us;
static void on_short(void) { after_us[shorts++] = button_pressed_after_us(); }
static void on_other(void) { assert(0); }
static bool on_claim(int64_t pressed_after_us) {
    claims++; claim_at_us = clock_us; claim_after_us = pressed_after_us; return claim;
}
static void on_long(void) { longs++; }
int main(void) {
    s_short_press_cb = on_short; s_double_press_cb = on_other; s_long_press_cb = on_other;
    clock_us = 0; end_us = 3000 * 1000;
    press_from_us[0] = 210 * 1000; press_to_us[0] = 520 * 1000;    /* across a prompt armed at 300 ms */
    press_from_us[1] = 1210 * 1000; press_to_us[1] = 1420 * 1000;
    if (!setjmp(done)) button_task(NULL);
    assert(shorts == 2);
    /* The first press began before 300 ms: Link refuses it. The second began after. */
    assert(after_us[0] < 300 * 1000 && after_us[0] >= 150 * 1000);
    assert(after_us[1] >= 1150 * 1000 && after_us[1] < 1210 * 1000);
    /* A gadget's setup prompt takes the press at its down edge (button_set_confirm), with when the button was last
     * seen up: it confirms there if that's after the prompt, and held on past 5 s it's still no long press (setup
     * reset) and no tap. */
    s_short_press_cb = on_other; s_double_press_cb = on_other; s_long_press_cb = on_long;
    button_set_confirm(on_claim);
    claim = true;
    clock_us = 0; end_us = 8000 * 1000;
    press_from_us[0] = 1010 * 1000; press_to_us[0] = 7010 * 1000;
    press_from_us[1] = press_to_us[1] = 0;
    if (!setjmp(done)) button_task(NULL);
    assert(claims == 1 && longs == 0);
    assert(claim_at_us >= 1010 * 1000 && claim_at_us < 1100 * 1000);   /* at the down edge */
    assert(claim_after_us >= 950 * 1000 && claim_after_us < 1010 * 1000);   /* last seen up before it began */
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
    puts("ok");
    return 0;
}
'''

BUTTON_FAKES = r'''
#pragma once
#include <stdint.h>
#define CONFIG_HOMEHUB_BUTTON_GPIO 0
#define CONFIG_HOMEHUB_VOICE 0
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
        board_h = (MUSE / "muse_board.h").read_text()
        board = (MUSE / "muse_board.c").read_text()
        source = (MUSE / "muse_input.c").read_text()
        link = (MUSE / "muse_link.c").read_text()
        code = MUSE_HARNESS
        code += block(board_h, "/* muse_gpio_button_poll() reports a press", "\n/* Debounced GPIO button")
        code += block(board, "#define DEBOUNCE_SAMPLES", "#define DEBOUNCE_POLL_MS")
        code += block(board, "static bool raw_pressed(", "\nvoid muse_gpio_buttons_wait(")
        code += block(source, "/* Where presses began, for the pairing prompt", "/* The console's key=")
        code += block(source, "static void touch_source_read(", "void muse_input_touch_talk(")
        code += block(source, "/* Talk button: push-to-talk", "\n/* Keyboard menus")
        code += block(link, "/* The prompt now up: whether it's armed", "muse_link_state_t muse_link_state(void)")
        code += block(link, "static bool press(int64_t from_us", "\nvoid muse_link_reset_setup(")
        code += MUSE_CASES
        (out / "muse.c").write_text(code)
        flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-g",
                 "-fsanitize=address,undefined"]
        subprocess.run([*cls.cc, *flags, str(out / "muse.c"), "-o", str(out / "muse")], check=True)
        subprocess.run([*cls.cc, *flags, "-DRELEASE_BUILD", str(out / "muse.c"), "-o", str(out / "muse_rel")],
                       check=True)
        (out / "inc").mkdir()
        for name in ("driver/gpio.h", "freertos/FreeRTOS.h", "freertos/task.h", "esp_log.h", "esp_timer.h",
                     "muse_bootguard.h", "muse_local_press.h", "sdkconfig.h"):   # sdkconfig: no BLE gadget here
            path = out / "inc" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('#include "fakes.h"\n')
        (out / "inc/fakes.h").write_text(BUTTON_FAKES)
        (out / "button_harness.c").write_text(BUTTON_HARNESS)
        subprocess.run([*cls.cc, *flags, "-Wno-unused-parameter", "-I", str(out / "inc"), "-I", str(ROOT / "main"),
                        str(out / "button_harness.c"), "-o", str(out / "button")], check=True)
        cls.out = out

    def run_case(self, case, exe="muse"):
        result = subprocess.run([str(self.out / exe), case], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_a_press_still_debouncing_when_the_prompt_shows_confirms_nothing(self):
        self.run_case("before")

    def test_a_press_from_before_the_prompt_reported_after_an_input_stall_confirms_nothing(self):
        self.run_case("stalled")

    def test_a_note_held_through_the_prompt_then_a_press_confirms(self):
        self.run_case("quick")

    def test_press_after_the_prompt_confirms(self):
        self.run_case("after")

    def test_a_press_under_way_when_another_prompt_replaces_it_confirms_nothing(self):
        self.run_case("replaced")

    def test_a_face_held_from_before_the_prompt_confirms_nothing_and_never_talks(self):
        self.run_case("held")

    def test_a_touch_from_before_the_prompt_read_after_a_ui_stall_confirms_nothing(self):
        self.run_case("stalled_touch")

    def test_the_mirror_pointer_is_its_own_touch_source(self):
        self.run_case("mirror")

    def test_a_press_before_the_prompts_first_frame_confirms_nothing(self):
        self.run_case("first_frame")

    def test_one_screen_tap_confirms(self):
        self.run_case("screen")

    def test_setting_up_again_in_setup_mode_takes_one_press(self):
        self.run_case("resetup")

    def test_a_talk_press_on_a_resetup_prompt_dismisses_and_the_second_key_confirms(self):
        self.run_case("resetup_talk")

    def test_the_back_gesture_dismisses(self):
        self.run_case("dismiss")

    def test_an_early_press_on_a_dark_screen_wakes_it(self):
        self.run_case("dark")

    def test_the_bench_confirms_a_prompt_on_show_and_says_none_before_in_a_release_build_too(self):
        self.run_case("bench", "muse_rel")

    def test_link_button_reports_when_its_press_began_and_a_prompt_takes_its_press(self):
        result = subprocess.run([str(self.out / "button")], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
