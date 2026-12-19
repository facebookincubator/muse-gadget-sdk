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
#include "muse_touch_cache.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define MUSE_BTN_TALK_PRESS 1u
#define MUSE_BTN_TALK_RELEASE 2u
#define MUSE_BTN_TALK_HELD (1u << 17)
#define MUSE_BTN_AUX_PRESS (1u << 2)
#define MUSE_BTN_AUX_RELEASE (1u << 3)
#define MUSE_BTN_ENTER (1u << 8)
#define MUSE_BTN_ESCAPE (1u << 9)
typedef int gpio_num_t;
typedef struct { gpio_num_t gpio; bool active_high; bool pressed; uint8_t stable; uint32_t up_seq; } muse_gpio_button_t;
static int64_t clock_us;
static int level;                       /* the button's pin */
static bool per_pin;                    /* a board with several keys: each pin its own level (pin_level) */
static int pin_level[8];
static int gpio_get_level(gpio_num_t gpio) { return per_pin ? pin_level[gpio & 7] : level; }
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
static int menu_keys;   /* keys the menu got */
static void muse_menu_key(int key) { (void)key; menu_keys++; }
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
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
/* before_lock: another task's step, run once just before this one next takes race_lock (until it holds the lock, the
 * other task can run at any point). */
static portMUX_TYPE *race_lock;
static void (*before_lock)(void);
static void enter_critical(portMUX_TYPE *m) {
    void (*race)(void) = m == race_lock ? before_lock : NULL;
    if (race) {
        before_lock = NULL;
        race();
    }
}
#define portENTER_CRITICAL(m) enter_critical(m)
#define portEXIT_CRITICAL(m) ((void)(m))
/* muse_input.c's input task and the lock its polls run under: a case can hold it (a poll under way on the input
 * task), so a showing's arming can't read the keys itself and asks the input task to poll at once (armed_poll). */
typedef int SemaphoreHandle_t;
typedef int TaskHandle_t;
typedef unsigned TickType_t;
#define portMAX_DELAY 0xffffffffu
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
static bool poll_busy;
static int xSemaphoreTakeRecursive(SemaphoreHandle_t lock, TickType_t wait) { (void)lock; (void)wait; return !poll_busy; }
static void xSemaphoreGiveRecursive(SemaphoreHandle_t lock) { (void)lock; }
static TaskHandle_t s_input = 1;
static void xTaskNotifyGive(TaskHandle_t task) { (void)task; }
static atomic_bool s_arm_poll;
void muse_input_prompt_armed(void);
void muse_link_prompt_hidden(void);
/* muse_touch.c's read on LVGL fakes (TOUCH_READ below): the panel's own reading, and a bench press's. */
#define LV_INDEV_STATE_RELEASED 0
#define LV_INDEV_STATE_PRESSED 1
typedef struct { int unused; } lv_indev_t;
typedef struct { int32_t x, y; } lv_point_t;
typedef struct { lv_point_t point; int state; bool continue_reading; } lv_indev_data_t;
typedef void (*lv_indev_read_cb_t)(lv_indev_t *, lv_indev_data_t *);
typedef struct { bool (*wanted)(void); void (*sample)(bool pressed, uint16_t x, uint16_t y); } muse_touch_sink_t;
static void muse_input_user_touch(void) {}
static bool muse_passcode_locked(void) { return false; }
#include "muse_touch_script.h"
#include "muse_touch_log.h"
'''

MUSE_CASES = r'''
static muse_gpio_button_t btn = { .gpio = 0, .active_high = false, .pressed = false };
static unsigned key_poll(void) { return muse_gpio_button_poll(&btn); }
/* A source with no up samples of its own (a latched edge, a queued event): its press, first seen at a poll. */
static unsigned latched;
static unsigned latched_poll(void) { unsigned e = latched; latched = 0; return e; }
/* One poll of the input task (poll_keys(), then the talk key's path). */
static void poll_once(void) {
    uint32_t up[PRESS_KEYS];
    unsigned ev = poll_keys(up);
    s_up_seq = up[PRESS_TALK]; s_aux_up_seq = up[PRESS_AUX]; s_enter_up_seq = up[PRESS_ENTER];
    s_escape_up_seq = up[PRESS_ESCAPE];
    s_up_touch = false;
    if (ev) talk_button(ev);
}
/* The poll a showing's arming asks for at once (muse_input_prompt_armed), if it asked. */
static void armed_poll(void) {
    if (atomic_exchange(&s_arm_poll, false)) {
        poll_once();
    }
}
/* The input task's 10 ms poll, from `from` to `to` ms. */
static void run(int64_t from, int64_t to) {
    for (int64_t ms = from; ms < to; ms += 10) {
        clock_us = ms * 1000;
        armed_poll();
        poll_once();
    }
}
/* Link arms its prompt (the state becomes MUSE_LINK_CONFIRM; a screen draws it), then its first frame on the
 * screen arms Muse's showing; another phone's takeover arms a new one under the prompt already up. */
static void prompt_up(void) { link_arms++; pending = armed = true; muse_link_set_state(MUSE_LINK_CONFIRM); }
static void prompt_shows(void) { muse_link_prompt_shown(); armed_poll(); }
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
    s_poll_lock = 1; poll_busy = false; s_armed_events = 0; latched = 0; before_lock = NULL;
    memset(&btn, 0, sizeof(btn)); level = 1; board.touch = false; board.poll_buttons = key_poll;
    s_talk_down = false;
    muse_link_set_prompt_ui();
    muse_link_set_state(MUSE_LINK_UNPAIRED);
    pending = armed = set_up = setup_mode = false; confirms = downs = ups = dismisses = 0;
    asleep = menu_open = passcode_cover = false; wakes = 0;
    run(0, 50); talk_button(MUSE_BTN_TALK_RELEASE);   /* clear talk_input's swallow */
}

/* A press starts at its debounced edge, and counts from the last sample that read its key up. Pressed just before the
 * prompt arms (one sample in, the arming's read down too), its edge lands after the prompt but it was last read up
 * before it: it confirms nothing and never talks; let go and pressed again, it confirms. One whose contacts bounce open
 * at the arming's read was read up under it: it confirms (the tolerance, its contact bounce). One whose edge landed
 * before the prompt (debounced down at the arm) confirms nothing, nor does a bounce up while it's held (no release);
 * the next press does. */
static void debouncing_when_the_prompt_arms(void) {
    reset();
    run(50, 1000);
    level = 0;                 /* the press starts */
    run(1000, 1010);           /* one sample in */
    prompt(1005);              /* the arming's read: down */
    run(1010, 1500);           /* its edge lands at 1020 ms, after the prompt's read */
    assert(!confirms && pending && !downs);
    level = 1; run(1500, 1600);
    assert(!ups && !s_talk_down);
    level = 0; run(1600, 1700);
    assert(confirms == 1 && !pending && !downs);

    reset();
    run(50, 1000);
    level = 0; run(1000, 1010);   /* one sample in */
    level = 1; prompt(1005);      /* a bounce open as the prompt arms */
    level = 0; run(1010, 1500);
    assert(confirms == 1 && !pending && !downs);

    reset();
    run(50, 1000);
    level = 0; run(1000, 1030);   /* debounced down at 1020 ms: a talk press */
    assert(downs == 1);
    prompt_up();
    level = 1;                    /* a bounce up just as the prompt arms... */
    muse_link_prompt_shown();
    level = 0;                    /* ...and down again */
    run(1030, 1500);
    assert(!confirms && pending);
    level = 1; run(1500, 1600);
    level = 0; run(1600, 1700);
    assert(confirms == 1 && !pending);
}

/* The input task stalls: a key held from before the prompt is first sampled by the arming's own read, down, while its
 * debounced state is still the stale up from before the stall: that read is no up evidence, so its press counts from
 * before the prompt and confirms nothing, and never talks; let go and pressed again, it confirms. A key let go during
 * the stall, still debounced down, is first read up by the arming's read: that read is no up evidence either, so its
 * key counts from under the prompt only once its release has debounced (the input task's next polls), then one press
 * confirms; pressed again before that, it confirms nothing, and let go and pressed once more, it confirms. A click a
 * latched source holds from before the prompt is first seen at the poll after it: it confirms nothing; the next click
 * does. */
static void stalled_input(void) {
    reset();
    run(50, 1000);
    level = 0;                 /* pressed at 1000 ms; no poll runs until 1500 ms */
    prompt(1100);
    run(1500, 1600);
    assert(!confirms && pending && !downs);
    level = 1; run(1600, 1700);
    assert(!ups && !s_talk_down);
    level = 0; run(1700, 1800);
    assert(confirms == 1 && !pending && !downs);

    reset();
    level = 0; run(50, 1000);  /* held: debounced down */
    assert(downs == 1);
    level = 1;                 /* let go at 1000 ms; no poll runs until 1500 ms */
    prompt(1100);              /* the arming's read: up, its debounced state still down */
    assert(pending && btn.pressed && btn.up_seq != muse_link_prompt_seq());
    run(1500, 1510);
    assert(btn.pressed && btn.up_seq != muse_link_prompt_seq());
    run(1510, 1520);           /* the release debounced: seen up under the prompt */
    assert(!btn.pressed && btn.up_seq == muse_link_prompt_seq());
    level = 0; run(1520, 1600);
    assert(confirms == 1 && !pending);

    reset();
    level = 0; run(50, 1000);
    level = 1;
    prompt(1100);
    level = 0; run(1500, 1600);   /* pressed again before the release debounced */
    assert(!confirms && pending);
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

/* Armed with the key up and no poll due before the press: the poll the arming asks for reads the key up under it, so
 * the press, made at once, confirms; so does a click a latched source reports at its next read (its arming's read
 * found nothing latched: the click began after it). */
static bool failing_touch_read(void) { muse_input_touch_unread(); touch_read(false); return true; }
static void no_lockout(void) {
    reset();
    run(50, 1000);
    prompt(1005);              /* between polls; the key read up at once */
    level = 0;                 /* pressed before the next poll is due */
    run(1010, 1100);
    assert(confirms == 1 && !pending && !downs);

    reset();
    board.poll_buttons = latched_poll;
    run(50, 1000);
    prompt(1005);
    latched = MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE;   /* a click before the next poll */
    run(1010, 1020);
    assert(confirms == 1 && !pending);

    /* A touch panel whose reads fail (asleep, unplugged): the keys never wait for it, so one key press confirms. A
     * failed read is no lift: a tap needs a read with no finger under the prompt first, then one tap confirms. */
    reset();
    board.touch = true;
    muse_input_set_arm_touch_read(failing_touch_read);
    run(50, 1000);
    prompt(1005);
    assert(muse_link_prompt_armed() && !muse_input_touch_now());
    level = 0; run(1010, 1100);
    assert(confirms == 1 && !pending && !downs);

    reset();
    board.touch = true;
    touch_read(false);         /* no finger, before the prompt */
    prompt(1005);
    touch_read(true);          /* the panel answers again with a finger on it: no lift read under the prompt */
    assert(!confirms && pending);
    touch_read(false); touch_read(true);
    assert(confirms == 1 && !pending && !downs);
    muse_input_set_arm_touch_read(NULL);
}

/* The input task is busy as the prompt arms, and doesn't poll again until after the press: the arming's own read of
 * the keys (muse_input_prompt_armed) found the key up under it, so the press confirms; so does a latched click. The
 * arming's read can be the sample that ends a press's debounce: its edge reaches the input task's next poll, still a
 * press from before. If a poll under way holds the keys, the prompt isn't armed until the input task's next poll (at
 * once) has read them under it: a click latched before that poll confirms nothing, the next one does. */
static bool arm_touch_up(void) { touch_read(false); return true; }
static void busy_when_armed(void) {
    reset();
    run(50, 1000);
    prompt_up(); muse_link_prompt_shown();   /* armed at 1005 ms; the input task's next poll is at 1100 ms */
    level = 0;                               /* pressed before it */
    run(1100, 1200);
    assert(confirms == 1 && !pending && !downs);

    reset();
    board.poll_buttons = latched_poll;
    run(50, 1000);
    prompt_up(); muse_link_prompt_shown();
    latched = MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE;
    run(1100, 1110);
    assert(confirms == 1 && !pending);

    reset();
    run(50, 1000);
    level = 0; run(1000, 1020);              /* two samples down: the arming's read is the third */
    prompt_up(); muse_link_prompt_shown();
    assert(s_armed_events == MUSE_BTN_TALK_PRESS);
    run(1100, 1200);
    assert(!confirms && pending && !downs && !s_armed_events);
    level = 1; run(1200, 1300);
    level = 0; run(1300, 1400);
    assert(confirms == 1 && !downs);

    reset();
    run(50, 1000);
    poll_busy = true;
    prompt_up(); muse_link_prompt_shown();
    poll_busy = false;
    assert(atomic_load(&s_arm_poll) && !muse_link_prompt_armed());   /* not armed: its keys aren't read yet */
    armed_poll();
    assert(muse_link_prompt_armed());
    level = 0; run(1010, 1100);
    assert(confirms == 1);

    reset();
    board.poll_buttons = latched_poll;
    run(50, 1000);
    poll_busy = true;
    prompt_up(); muse_link_prompt_shown();
    poll_busy = false;
    latched = MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE;   /* a click before the keys' read */
    bool confirmed = true;
    assert(muse_link_bench_confirm(&confirmed) && !confirmed && !confirms);   /* taken: nothing confirms before it */
    armed_poll();                                             /* that read: the click, from before it */
    assert(!confirms && pending && muse_link_prompt_armed());
    latched = MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE;
    run(1010, 1020);
    assert(confirms == 1 && !pending);

    /* A poll under way holds the keys as the prompt arms: the touch is read under it all the same, and one tap counts
     * from that read, never waiting for the keys' read: a tap on Confirm (muse_ui.c's), or a touch talk press. */
    for (int talk = 0; talk < 2; talk++) {
        reset();
        board.touch = true;
        muse_input_set_arm_touch_read(arm_touch_up);
        poll_busy = true;
        prompt_up(); muse_link_prompt_shown();
        assert(!muse_link_prompt_armed() && muse_input_touch_now() == muse_link_prompt_seq());
        if (talk) {
            touch_read(true);
        } else {
            muse_input_touch_sample(true, muse_link_prompt_seq());
            assert(muse_link_touch_press(false, muse_input_touch_press_seq()));
        }
        assert(confirms == 1 && !pending);
        poll_busy = false;
        muse_input_set_arm_touch_read(NULL);
    }
}
/* Two showings arm at once: the update prompt's on its own task (muse_link_showing_add, the e-paper UI's) while the
 * setup prompt's first frame arms it, with a poll under way holding the keys. However they interleave, the newer
 * showing's arming waits for the keys' read under it, never the older: the input task's next poll arms the setup
 * prompt, and one fresh press confirms it. */
static void shows_setup_prompt(void) { muse_link_prompt_shown(); }
static void armings_at_once(void) {
    reset();
    run(50, 1000);
    prompt_up();                          /* the setup prompt, not on show yet */
    poll_busy = true;
    race_lock = &s_arm_lock;
    before_lock = shows_setup_prompt;     /* its frame arms it as the update prompt's showing arms */
    (void)muse_link_showing_add();
    poll_busy = false;
    armed_poll();                         /* the keys' read, under the newest showing */
    run(1000, 1100);
    level = 0; run(1100, 1200);
    assert(confirms == 1 && !pending);
}

/* A panel polled on a task of its own, whose LVGL read returns the last poll (muse_touch_cache.h: S3 1.46, Watcher).
 * The arming's touch read gets the cached sample: the keys arm the prompt at once, but the touch isn't read under it
 * until that task has read the panel. The finger goes down just before the prompt arms, before that task polls again:
 * the cached lift counts only from the showing read before that poll, so the touch confirms nothing. A failed poll is
 * no read and no lift. Once the task reads the panel up under the prompt, a tap confirms. With no finger, the touch is
 * read under the prompt at that task's read and the first tap after confirms. */
static muse_touch_cache_t cache;
static void cache_poll(bool ok, bool finger, int64_t ms) {
    muse_touch_cache_poll(&cache, ok, finger, ms * 1000, 40, muse_link_prompt_seq());
}
static void lvgl_read(void) { muse_input_touch_cached(cache.up_seq, cache.read_seq); touch_read(cache.down); }
static bool arm_lvgl_read(void) { lvgl_read(); return true; }
/* From boot, nothing is known of the finger until lift_ms of empty polls lift it: done here, before 100 ms. */
static void cache_boot(void) {
    memset(&cache, 0, sizeof(cache));
    for (int64_t ms = 50; ms <= 90; ms += 10) cache_poll(true, false, ms);
}
/* One poll of an SPD2010 (the boards' poll_touch): a read only if it brought a report (muse_lcd_touch_fetch). */
static void spd_poll(int64_t ms) {
    adp_point_t pt;
    uint8_t n = 0;
    bool ok = muse_lcd_touch_fetch(&adp_panel, &pt, &n, 1) == MUSE_LCD_REPORT_NEW;
    cache_poll(ok, n, ms);
}
/* The panel read up, then polls that fail (the finger goes down meanwhile, before the prompt): nothing is known of the
 * finger after them, so the first empty poll that works (an SPD2010 poll with no report, the finger still down) is no
 * lift and no up evidence under the prompt, and the finger read again confirms nothing; lift_ms of empty polls lift
 * it, and then a tap confirms. */
static void cache_failed_idle(void) {
    reset();
    board.touch = true;
    muse_input_set_arm_touch_read(arm_lvgl_read);
    cache_boot();
    cache_poll(true, false, 100); lvgl_read();    /* up */
    for (int64_t ms = 110; ms <= 150; ms += 10) cache_poll(false, false, ms);   /* failing; the finger goes down */
    prompt_up(); muse_link_prompt_shown();
    cache_poll(true, false, 160); lvgl_read();    /* the first poll that works: no report, the finger still down */
    cache_poll(true, true, 170); lvgl_read();     /* the finger reported */
    assert(!confirms && pending);
    for (int64_t ms = 180; ms <= 230; ms += 10) cache_poll(true, false, ms);
    lvgl_read();
    assert(!cache.down && cache.up_seq == muse_link_prompt_seq() && !confirms);
    cache_poll(true, true, 240); lvgl_read();
    assert(confirms == 1 && !pending);
    muse_input_set_arm_touch_read(NULL);
}
/* The panel read up, then a stall: no poll for longer than a lift (the poller held up), the finger going down meanwhile,
 * before the prompt. Nothing is known of the finger after it, so the first poll after it (no report, the finger still
 * down) is no lift and no up evidence under the prompt, and the finger read again confirms nothing; lift_ms of empty
 * polls lift it, then a tap confirms. Idle polls lift_ms / 2 apart are no stall: the first tap after a prompt
 * confirms. */
static void cache_stall_idle(void) {
    reset();
    board.touch = true;
    muse_input_set_arm_touch_read(arm_lvgl_read);
    cache_boot();
    cache_poll(true, false, 100); lvgl_read();    /* up */
    prompt_up(); muse_link_prompt_shown();         /* nothing polls from 100 to 200 ms; the finger went down before */
    cache_poll(true, false, 200); lvgl_read();    /* the first poll after the stall: no report, the finger still down */
    cache_poll(true, true, 210); lvgl_read();     /* the finger reported */
    assert(!confirms && pending);
    for (int64_t ms = 220; ms <= 270; ms += 10) cache_poll(true, false, ms);
    lvgl_read();
    assert(!cache.down && cache.up_seq == muse_link_prompt_seq() && !confirms);
    cache_poll(true, true, 280); lvgl_read();
    assert(confirms == 1 && !pending);
    for (int64_t ms = 290; ms <= 330; ms += 10) cache_poll(true, false, ms);   /* lifted */
    lvgl_read();
    cache_poll(true, false, 350); cache_poll(true, false, 370); lvgl_read();   /* idle polls, 20 ms apart */
    prompt_up(); muse_link_prompt_shown();
    cache_poll(true, false, 390); lvgl_read();    /* 20 ms after the last: read up under the prompt */
    cache_poll(true, true, 400); lvgl_read();
    assert(confirms == 2 && !pending);
    muse_input_set_arm_touch_read(NULL);
}
static void cached_touch(void) {
    reset();
    board.touch = true;
    muse_input_set_arm_touch_read(arm_lvgl_read);
    cache_boot();
    cache_poll(true, false, 100); lvgl_read();    /* no finger, under the showing before the prompt */
    prompt_up(); muse_link_prompt_shown();         /* the finger is down already; the arming reads the cache */
    assert(muse_link_prompt_armed() && !muse_input_touch_now());   /* the keys read; the touch not under it yet */
    cache_poll(false, true, 110); lvgl_read();    /* a failed poll */
    assert(!muse_input_touch_now());
    cache_poll(true, true, 120); lvgl_read();     /* the poller sees it, under the prompt */
    assert(muse_input_touch_now() == muse_link_prompt_seq() && !confirms && pending);
    uint32_t up_before = cache.up_seq;
    cache_poll(false, false, 130); lvgl_read();   /* the panel stops answering: no lift yet */
    assert(cache.down && !cache.lost && !confirms);
    for (int64_t ms = 140; ms < 300; ms += 10) {  /* past lift_ms of failed polls: ended as lost, never a lift */
        cache_poll(false, false, ms);
        lvgl_read();
    }
    assert(!cache.down && cache.lost && cache.up_seq == up_before && !confirms);   /* a tap, not a talk hold */
    cache.lost = false;                            /* its LVGL read ended the press (no click) */
    cache_poll(true, true, 290); lvgl_read();     /* the finger read again: that lost press, no new one */
    assert(!cache.down && !confirms && pending);
    for (int64_t ms = 300; ms <= 340; ms += 10) cache_poll(true, false, ms);   /* lifted, read under the prompt */
    lvgl_read();
    assert(!cache.down && !confirms);
    cache_poll(true, true, 400); lvgl_read();
    assert(confirms == 1 && !pending);

    /* A failed poll counts toward no lift: after failed polls one empty poll that worked is no lift and no up
     * evidence, held or ended as lost, so the finger, read again, confirms nothing; lift_ms of empty polls that worked
     * lift it, and then a tap confirms. */
    for (int lose = 0; lose < 2; lose++) {
        reset();
        board.touch = true;
        cache_boot();
        cache_poll(true, false, 100); lvgl_read();
        cache_poll(true, true, 110); lvgl_read();     /* down before the prompt */
        up_before = cache.up_seq;
        prompt_up(); muse_link_prompt_shown();
        int64_t ms = 120;
        for (; ms < (lose ? 170 : 150); ms += 10) cache_poll(false, false, ms);   /* lift_ms of them: lost */
        assert(cache.down == !lose && cache.lost == lose);
        cache.lost = false;
        cache_poll(true, false, ms); lvgl_read();     /* one empty poll, lift_ms after the finger */
        assert(cache.up_seq == up_before && cache.down == !lose && !confirms && pending);
        cache_poll(true, true, ms + 10); lvgl_read(); /* read down again: never seen up under the prompt */
        assert(!confirms && pending);
        for (ms += 20; ms <= 260; ms += 10) cache_poll(true, false, ms);
        lvgl_read();
        assert(!cache.down && cache.up_seq == muse_link_prompt_seq() && !confirms);
        cache_poll(true, true, 270); lvgl_read();
        assert(confirms == 1 && !pending);
    }

    /* A gap in the polls counts toward no lift either: a finger, no poll for 100 ms, then one empty poll is no lift, so
     * the finger read again confirms nothing; empty polls spanning lift_ms from the first of them lift it. */
    reset();
    board.touch = true;
    cache_boot();
    cache_poll(true, false, 100); lvgl_read();
    cache_poll(true, true, 110); lvgl_read();     /* down before the prompt */
    up_before = cache.up_seq;
    prompt_up(); muse_link_prompt_shown();
    cache_poll(true, false, 210); lvgl_read();    /* the poller stalled: one empty poll */
    assert(cache.down && cache.up_seq == up_before && !confirms && pending);
    cache_poll(true, true, 220); lvgl_read();     /* read down again: never seen up under the prompt */
    assert(!confirms && pending);
    for (int64_t ms = 230; ms <= 270; ms += 10) cache_poll(true, false, ms);
    lvgl_read();
    assert(!cache.down && cache.up_seq == muse_link_prompt_seq() && !confirms);
    cache_poll(true, true, 280); lvgl_read();
    assert(confirms == 1 && !pending);

    /* So does a gap between empty polls: a finger, one empty poll, no poll for 100 ms, then one more empty poll is no
     * lift (the empty polls start again after the gap), so the finger read again confirms nothing; lift_ms of empty
     * polls close together lift it. */
    reset();
    board.touch = true;
    cache_boot();
    cache_poll(true, false, 100); lvgl_read();
    cache_poll(true, true, 110); lvgl_read();     /* down before the prompt */
    up_before = cache.up_seq;
    prompt_up(); muse_link_prompt_shown();
    cache_poll(true, false, 120); lvgl_read();    /* one empty poll */
    cache_poll(true, false, 220); lvgl_read();    /* the poller stalled, then one more */
    assert(cache.down && cache.up_seq == up_before && !confirms && pending);
    cache_poll(true, true, 230); lvgl_read();     /* read down again: never seen up under the prompt */
    assert(!confirms && pending);
    for (int64_t ms = 240; ms <= 280; ms += 10) cache_poll(true, false, ms);
    lvgl_read();
    assert(!cache.down && cache.up_seq == muse_link_prompt_seq() && !confirms);
    cache_poll(true, true, 290); lvgl_read();
    assert(confirms == 1 && !pending);

    reset();
    board.touch = true;
    cache_boot();
    cache_poll(true, false, 100); lvgl_read();
    prompt_up(); muse_link_prompt_shown();
    assert(!muse_input_touch_now());
    cache_poll(true, false, 110); lvgl_read();    /* its poller's read now (the LVGL read woke it): no finger */
    assert(muse_input_touch_now() == muse_link_prompt_seq());
    cache_poll(true, true, 120); lvgl_read();     /* the first tap */
    assert(confirms == 1 && !pending);

    /* After a pause (the screen off), and from boot, nothing is known of the finger: one resting through it, read once
     * with no finger as polls start again, is not seen up by that poll, so read down again it confirms nothing; lift_ms
     * of empty polls lift it, and then a tap confirms. */
    for (int boot = 0; boot < 2; boot++) {
        reset();
        board.touch = true;
        if (boot) {
            memset(&cache, 0, sizeof(cache));
        } else {
            cache_boot();
            cache_poll(true, true, 100); lvgl_read();   /* the finger down, then the screen off with it resting */
            muse_touch_cache_pause(&cache);
        }
        prompt_up(); muse_link_prompt_shown();
        up_before = cache.up_seq;
        cache_poll(true, false, 500); lvgl_read();     /* polled again: one poll with no finger */
        assert(cache.up_seq == up_before && muse_touch_cache_held(&cache) && !confirms);
        cache_poll(true, true, 510); lvgl_read();      /* the finger, still resting */
        assert(!confirms && pending);
        for (int64_t ms = 520; ms <= 560; ms += 10) cache_poll(true, false, ms);
        lvgl_read();
        assert(!muse_touch_cache_held(&cache) && cache.up_seq == muse_link_prompt_seq() && !confirms);
        cache_poll(true, true, 570); lvgl_read();
        assert(confirms == 1 && !pending);
    }

    /* The SPD2010 waking (the panel powered up again after the screen-off): its first statuses, its touch firmware not
     * yet running, are no read at all, so however many come they lift nothing and read nothing under the prompt; the
     * finger they missed confirms nothing. Running with nothing to report, it reads empty: those polls lift it. */
    reset();
    board.touch = true;
    tp_finger = tp_fail = tp_stale = tp_junk = tp_off = false;
    adp_kind = ADP_SPD2010;
    adp_points = 0;
    cache_boot();
    cache_poll(true, true, 100); lvgl_read();
    muse_touch_cache_pause(&cache);
    prompt_up(); muse_link_prompt_shown();
    up_before = cache.up_seq;
    tp_stale = true;                                   /* starting: no points in its status */
    for (int64_t ms = 500; ms <= 600; ms += 10) spd_poll(ms);
    lvgl_read();
    assert(cache.up_seq == up_before && muse_touch_cache_held(&cache) && !muse_input_touch_now());
    tp_stale = false;
    tp_finger = true; spd_poll(610); lvgl_read();      /* running: the finger */
    assert(!confirms && pending);
    tp_finger = false;
    for (int64_t ms = 620; ms <= 660; ms += 10) spd_poll(ms);
    lvgl_read();
    assert(cache.up_seq == muse_link_prompt_seq() && !confirms);
    tp_finger = true; spd_poll(670); lvgl_read();
    assert(confirms == 1 && !pending);
    muse_input_set_arm_touch_read(NULL);
}

/* A finger down on the glass since before the prompt, and a bench press made while it stays (muse_touch.c's read): the
 * script's lift is no lift of that finger, so the finger still counts from before the prompt; once it really lifts,
 * a touch counts from the prompt's showing. */
static bool finger_down;
static void panel_read(lv_indev_t *indev, lv_indev_data_t *data) {
    (void)indev;
    data->state = finger_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}
static void lvgl(int64_t ms) {
    static lv_indev_t indev;
    lv_indev_data_t d = { .state = LV_INDEV_STATE_RELEASED };
    clock_us = ms * 1000;
    read_cb(&indev, &d);
}
static void scripted_touch(void) {
    reset();
    s_board_read = panel_read;
    finger_down = false; lvgl(100);
    finger_down = true; lvgl(130);              /* down before the prompt */
    uint32_t before = muse_input_touch_press_seq();
    prompt_up(); muse_link_prompt_shown();
    muse_touch_script_arm(&s_press, 10, 10, 10, 10, 80, 200 * 1000);   /* a bench tap from 200 ms */
    for (int64_t ms = 200; ms < 600; ms += 30) lvgl(ms);
    assert(!s_press.armed && muse_touch_real());
    assert(muse_input_touch_press_seq() == before);   /* the finger, still down: from before the prompt */
    finger_down = false; lvgl(630);
    finger_down = true; lvgl(660);
    assert(muse_input_touch_press_seq() == muse_link_prompt_seq());
}

/* Another phone's prompt replaces the first while a press debounces (one sample in as the new one arms): its key was
 * last read up before the new prompt, so it confirms neither; let go and pressed again, it confirms the new one. */
static void replaced_prompt(void) {
    reset();
    prompt(1000);
    run(50, 1400);
    level = 0; run(1400, 1410);
    uint32_t first = link_arms;
    prompt(1415);              /* another phone, mid-debounce */
    run(1410, 1600);
    assert(!confirms && pending && link_arms == first + 1);
    level = 1; run(1600, 1700);
    level = 0; run(1700, 1800);
    assert(confirms == 1 && !pending && link_arms == first + 1);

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
    uint32_t up[PRESS_KEYS];
    unsigned ev = poll_keys(up);
    s_up_seq = up[PRESS_TALK]; s_aux_up_seq = up[PRESS_AUX]; s_enter_up_seq = up[PRESS_ENTER];
    if (ev & MUSE_BTN_AUX_PRESS) (void)muse_link_confirm_key_press(s_aux_up_seq);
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
    lv_process(d.state);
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
    lv_reset();
    gnd_lvgl();
}
static void opengnd_touch(void) {
    for (int frame = GND_FRAME_FAIL; frame <= GND_FRAME_JUNK; frame++) {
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
     * click) only after reads in a row with none; reported again before it lifts, it is that lost press, no new one. */
    for (int frame = GND_FRAME_FAIL; frame <= GND_FRAME_JUNK; frame++) {
        gnd_reset();
        gnd_finger = true;
        assert(gnd_lvgl() == LV_INDEV_STATE_PRESSED);
        gnd_frame = frame;
        int lost = presses_lost, presses = lv_presses, clicks = lv_clicks;
        assert(gnd_lvgl() == LV_INDEV_STATE_PRESSED && gnd_lvgl() == LV_INDEV_STATE_PRESSED);
        assert(gnd_lvgl() == LV_INDEV_STATE_RELEASED && presses_lost == lost + 1);
        gnd_frame = GND_FRAME_OK;
        assert(gnd_lvgl() == LV_INDEV_STATE_RELEASED && lv_presses == presses);
        gnd_finger = false; gnd_lvgl();
        gnd_finger = true;
        assert(gnd_lvgl() == LV_INDEV_STATE_PRESSED && lv_presses == presses + 1 && lv_clicks == clicks);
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
    lv_process(d.state);
    return d.state;
}
static bool tp_arm_read(void) { tp_lvgl(); return true; }
static void tp_reset(lv_indev_read_cb_t board_read) {
    reset();
    board.touch = true;
    s_board_read = board_read;
    muse_input_set_arm_touch_read(tp_arm_read);
    tp_finger = tp_off = tp_fail = tp_gesture = tp_stale = tp_junk = tp_quiet = tp_lifted = tp_overcount = false;
    xa8_sleepy = xa8_write_fail = xa9_second = false;
    adp_kind = ADP_FT5X06;
    adp_points = 0;
    adp_down = adp_gone = false;
    adp_reads = 0;
    lv_reset();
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
/* A finger held from before the prompt, its point then read off the panel read after read: no reading of it, as reads
 * that fail, so the press ends as lost (no click) once they have failed in a row, never left held; read on the panel
 * again it is that lost press (no new press, nothing confirmed); a real lift and a tap confirm. */
static void off_panel_ends_as_lost(lv_indev_read_cb_t board_read) {
    tp_reset(board_read);
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    prompt(1000);
    int lost = presses_lost, clicks = lv_clicks, presses = lv_presses;
    tp_off = true;
    int state = LV_INDEV_STATE_PRESSED;
    for (int i = 0; i < 4; i++) state = tp_lvgl();
    assert(state == LV_INDEV_STATE_RELEASED && presses_lost == lost + 1 && lv_clicks == clicks);
    tp_off = false;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && lv_presses == presses && !confirms && pending);
    tp_finger = false; tp_lvgl();
    tp_finger = true; tp_lvgl();
    assert(screen_confirm() && confirms == 1);
    muse_input_set_arm_touch_read(NULL);
}
static void xiao_touch(void) { off_panel_is_no_lift(xiao_touch_read); }
#if !CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
static void ostb_touch(void) { off_panel_is_no_lift(ostb_touch_read); }
#endif
/* The FNK0104B, XIAO S3 1.47 and WG1200: a held finger whose reads fail stays pressed (a failed read while Confirm is
 * held never clicks), and ends as lost (no click) only after reads in a row that fail. Read down again, it is that
 * lost press: released for LVGL (no new press, so its lift clicks nothing) and no read for pairing, until a read that
 * works shows it up; then a tap is a press of its own and confirms. */
static void lost_finger_read_again(void) {
    int presses = lv_presses, clicks = lv_clicks;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && tp_lvgl() == LV_INDEV_STATE_RELEASED);   /* still down */
    assert(lv_presses == presses && !confirms && pending);
    tp_finger = false;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && lv_clicks == clicks && !confirms);   /* its lift: no click */
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && lv_presses == presses + 1);
    assert(screen_confirm() && confirms == 1);
}
static void failed_reads_are_no_release(lv_indev_read_cb_t board_read) {
    tp_reset(board_read);
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    prompt(1000);
    tp_fail = true;
    int lost = presses_lost, clicks = lv_clicks;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && tp_lvgl() == LV_INDEV_STATE_PRESSED);
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && presses_lost == lost + 1 && lv_clicks == clicks);
    tp_fail = false;
    lost_finger_read_again();
    muse_input_set_arm_touch_read(NULL);
}
/* A frame with an impossible point count (more points than the controller has) is a read that failed, mixed in with
 * reads that fail or all on its own: no lift, no release, three in a row end a held press as lost (no click), and the
 * finger read again is that lost press. */
static void corrupt_frames_are_failed_reads(lv_indev_read_cb_t board_read) {
    for (int mixed = 0; mixed < 2; mixed++) {
        tp_reset(board_read);
        tp_finger = true;
        assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
        prompt(1000);
        int lost = presses_lost, clicks = lv_clicks;
        tp_fail = mixed; tp_junk = !mixed;
        assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
        tp_fail = false; tp_junk = true;
        assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
        tp_fail = mixed; tp_junk = !mixed;
        assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && presses_lost == lost + 1 && lv_clicks == clicks);
        tp_fail = tp_junk = false;
        lost_finger_read_again();
    }
    muse_input_set_arm_touch_read(NULL);
}
/* A panel read through esp_lvgl_adapter (muse_lcd_touch_read.h + cmake/esp_lvgl_adapter_fix.cmake): polled and
 * interrupt panels both use MUSE_LCD_TOUCH_LOST_READS (3 failed reads in a row), returning the last points with ESP_OK
 * meanwhile so the press stays and a no-interrupt lift is caught at the next working read. Once 3 failed reads end a
 * press as lost, forced reads stay active (error-bounded) while gone until a working 0-point lift clears it, then
 * return to interrupt-gated rest so a new tap is never swallowed. */
static void adapter_touch(void) {
    failed_reads_are_no_release(adapter_touch_read);
    adp_panel.config.int_gpio_num = 5;
    adp_irq = true;
    tp_reset(adapter_touch_read);
    tp_finger = true; adp_irq = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    prompt(1000);
    tp_fail = true;
    int lost = presses_lost, clicks = lv_clicks;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && tp_lvgl() == LV_INDEV_STATE_PRESSED);
    assert(presses_lost == lost && lv_clicks == clicks);
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && presses_lost == lost + 1 && lv_clicks == clicks && adp_gone);
    tp_fail = false;
    int presses = lv_presses;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && adp_gone);   /* forced read while gone: finger still held */
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && lv_presses == presses && !confirms && pending);
    tp_finger = false;                                          /* lift with NO interrupt */
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && !adp_gone && lv_clicks == clicks && !confirms);
    int r_rest = adp_reads;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && adp_reads == r_rest);   /* back at rest: no idle polling */
    tp_finger = true; adp_irq = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && lv_presses == presses + 1);
    assert(screen_confirm() && confirms == 1);
    muse_input_set_arm_touch_read(NULL);

    /* Error-bounded forced reads while gone: if the bus stays dead after losing a press, forced reads stop after
     * MUSE_LCD_TOUCH_LOST_READS more failures instead of polling indefinitely. */
    adp_irq = true;
    tp_reset(adapter_touch_read);
    tp_finger = true; adp_irq = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    tp_fail = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && tp_lvgl() == LV_INDEV_STATE_PRESSED);
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && adp_gone);
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && adp_gone);
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && adp_gone);
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && !adp_gone);
    int r_paused = adp_reads;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && adp_reads == r_paused);
    muse_input_set_arm_touch_read(NULL);

    /* A read with no new report (ESP_ERR_NOT_FINISHED, the CST9220's ACK-only frame after an interrupt) is no failed
     * read and no lift: the held press stays, polled or at an interrupt, however many come; the finger, read again,
     * confirms nothing, and a real lift and a tap confirm. */
    for (int irq = 0; irq < 2; irq++) {
        adp_panel.config.int_gpio_num = irq ? 5 : GPIO_NUM_NC;
        tp_reset(adapter_touch_read);
        adp_kind = ADP_CST9220;
        tp_finger = true; adp_irq = true;
        assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
        prompt(1000);
        tp_stale = true;
        int lost = presses_lost, presses = lv_presses;
        for (int i = 0; i < 5; i++) {
            adp_irq = true;
            assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
        }
        assert(presses_lost == lost && lv_presses == presses);
        tp_stale = false; adp_irq = true;
        assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && lv_presses == presses && !confirms && pending);
        tp_finger = false; adp_irq = true; tp_lvgl();
        tp_finger = true; adp_irq = true; tp_lvgl();
        assert(screen_confirm() && confirms == 1);
        muse_input_set_arm_touch_read(NULL);
    }
    adp_panel.config.int_gpio_num = GPIO_NUM_NC;
}
/* Interplay of forced interrupt-mode adapter reads with muse_lcd_touch_read(): press -> one failed read -> lift with
 * no interrupt -> new tap yields two presses and two clicks, none lost. */
static void adapter_touch_fail_then_no_irq_lift(void) {
    adp_panel.config.int_gpio_num = 5;
    adp_irq = true;
    tp_reset(adapter_touch_read);
    int p0 = lv_presses, c0 = lv_clicks, l0 = presses_lost;
    tp_finger = true; adp_irq = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    tp_fail = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);               /* 1 failed read: press stays */
    tp_fail = false; tp_finger = false;                        /* lift with NO interrupt */
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED);
    assert(lv_presses == p0 + 1 && lv_clicks == c0 + 1 && presses_lost == l0 && !adp_gone);
    int r_rest = adp_reads;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && adp_reads == r_rest);
    tp_finger = true; adp_irq = true;                          /* new tap */
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    tp_finger = false;                                         /* lift with NO interrupt */
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED);
    assert(lv_presses == p0 + 2 && lv_clicks == c0 + 2 && presses_lost == l0);
    muse_input_set_arm_touch_read(NULL);
    adp_panel.config.int_gpio_num = GPIO_NUM_NC;
}
/* Paused-LVGL direct poll (muse_call.c's poll_video_touch, lv_indev_active() == NULL): a finger held on End call
 * whose press ends from failed reads must cancel via muse_call_touch_lost(), never call press_up()/tap(), and after a
 * no-interrupt lift a genuine tap still hangs up (and a later LVGL tap is not swallowed by stale t->lost). */
static void call_video_poll_lost_press_cancels(void) {
    adp_panel.config.int_gpio_num = 5;
    adp_irq = true;
    tp_reset(adapter_touch_read);
    call_touch_in = (lv_indev_t *)&adp_panel;
    call_touch_cb = adapter_touch_read;
    call_video_on = true;
    call_active = true;
    call_press_downs = call_press_ups = call_cancels = call_end_taps = 0;
    call_press.down = false;
    call_touch_t.down = 0;
    /* Touch-down on End call while LVGL is paused (active_indev stays NULL). */
    tp_finger = true; adp_irq = true;
    call_poll_video_touch();
    assert(call_press_downs == 1 && call_press.down && call_end_taps == 0);
    /* Two failed reads keep the press held (no tap, no cancel). */
    tp_fail = true;
    call_poll_video_touch();
    call_poll_video_touch();
    assert(call_press.down && call_press_ups == 0 && call_cancels == 0 && call_end_taps == 0);
    /* Third failed read ends the press as lost: poll_video_touch cancels instead of tapping End call. */
    call_poll_video_touch();
    assert(!call_press.down && !call_touch_t.down && call_cancels == 1 && call_press_ups == 0 && call_end_taps == 0);
    assert(adp_gone);
    /* Bus recovers while finger is still resting on End call: swallowed by gone, no new press or tap. */
    tp_fail = false;
    call_poll_video_touch();
    assert(call_press_downs == 1 && call_press_ups == 0 && call_end_taps == 0 && adp_gone);
    /* Finger lifts with no interrupt: forced read clears gone and t->lost, still no tap. */
    tp_finger = false;
    call_poll_video_touch();
    assert(!adp_gone && call_press_ups == 0 && call_end_taps == 0);
    /* A genuine tap on End call now taps cleanly. */
    tp_finger = true; adp_irq = true;
    call_poll_video_touch();
    assert(call_press_downs == 2 && call_press.down);
    tp_finger = false;
    call_poll_video_touch();
    assert(call_press_ups == 1 && call_end_taps == 1 && call_cancels == 1);
    /* Video ends and LVGL resumes: no lingering t->lost swallows the next LVGL click. */
    call_video_on = false;
    call_poll_video_touch();
    int c0 = lv_clicks;
    tp_finger = true; adp_irq = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    tp_finger = false;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && lv_clicks == c0 + 1);
    muse_input_set_arm_touch_read(NULL);
    adp_panel.config.int_gpio_num = GPIO_NUM_NC;
}
/* Interleaving of poll_video_touch() and muse_touch_poll() during an active paused-LVGL call press:
 * press down -> fast failed call read (<100 ms) -> slow failed call read (>100 ms) -> muse_touch_poll()
 * takes the third failed read directly (setting the lost-press mark while poll_video_touch's press is still
 * active) -> valid zero-point read in poll_video_touch() must still cancel and never tap End call. */
static void call_video_poll_interleaved_touch_poll_cancels(void) {
    adp_panel.config.int_gpio_num = 5;
    adp_irq = true;
    tp_reset(adapter_touch_read);
    call_touch_in = (lv_indev_t *)&adp_panel;
    call_touch_cb = adapter_touch_read;
    call_video_on = true;
    call_active = true;
    call_press_downs = call_press_ups = call_cancels = call_end_taps = 0;
    call_press.down = false;
    call_touch_t.down = 0;
    /* Touch-down on End call via poll_video_touch (lv_indev_active() == NULL). */
    tp_finger = true; adp_irq = true;
    call_poll_video_touch();
    assert(call_press_downs == 1 && call_press.down && call_end_taps == 0);
    /* Fast failed call read #1 (<100 ms), then slow failed call read #2 (>100 ms) keeps press down. */
    tp_fail = true;
    call_poll_video_touch();
    call_poll_video_touch();
    assert(call_press.down && call_press_ups == 0 && call_cancels == 0 && call_end_taps == 0);
    /* >100 ms since last read_cb: muse_touch_poll() calls s_board_read() directly and takes failed read #3,
     * ending the press as lost and recording muse_input_touch_mark_lost() while poll_video_touch still has was_down. */
    lv_indev_data_t sink_d = { 0 };
    adapter_touch_read((lv_indev_t *)&adp_panel, &sink_d);
    assert(sink_d.state == LV_INDEV_STATE_RELEASED && adp_gone);
    /* Next poll_video_touch() gets a valid zero-point read (lift): must preserve the pending loss and cancel,
     * never tap End call. */
    tp_fail = false; tp_finger = false;
    call_poll_video_touch();
    assert(!call_press.down && !call_touch_t.down && call_cancels == 1 && call_press_ups == 0 && call_end_taps == 0);
    assert(!adp_gone);
    /* A genuine new tap on End call afterward still taps cleanly (no stale loss carried over). */
    tp_finger = true; adp_irq = true;
    call_poll_video_touch();
    assert(call_press_downs == 2 && call_press.down);
    tp_finger = false;
    call_poll_video_touch();
    assert(call_press_ups == 1 && call_end_taps == 1 && call_cancels == 1);
    call_video_on = false;
    call_poll_video_touch();
    muse_input_set_arm_touch_read(NULL);
    adp_panel.config.int_gpio_num = GPIO_NUM_NC;
}
/* A panel a BSP's input device reads through esp_lvgl_port, read by muse_lcd_indev_read (the M5Stack Core2, CoreS3,
 * Stack-chan and Waveshare C6 2.06; here the C6 2.06's read, which takes the panel's handle from the port's input
 * device): as the adapter's above. With the panel's interrupt the port reads only after it, and the first failed read
 * ends a held press as lost (no click, no lift); the finger read at its next interrupt confirms nothing. */
static void port_read_rows(lv_indev_read_cb_t board_read) {
    failed_reads_are_no_release(board_read);
    adp_panel.config.int_gpio_num = 5;
    tp_reset(board_read);
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    prompt(1000);
    tp_fail = true;
    int lost = presses_lost;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && presses_lost == lost + 1);
    tp_fail = false;
    lost_finger_read_again();   /* the finger's next interrupt: still held, the lost press */
    muse_input_set_arm_touch_read(NULL);
    adp_panel.config.int_gpio_num = GPIO_NUM_NC;
}
static void port_touch(void) { port_read_rows(c6_touch_read); }
/* What a read brought, by the frame its driver read (muse_lcd_touch_report.h), on the BOX-3's read (its TT21100 or
 * GT911, polled and on an interrupt) and the adapter's (the ESP-Mosaico's CST9220, the BSP boards' FT5x06, CST816S and
 * CST9217): a read with no new report (the GT911's and TT21100's empty reads, the CST9220's ACK-only frame), the
 * arming's included, changes nothing: a finger held from before the prompt stays held (no release, no lift: the
 * TT21100's driver leaves no points then), so read again it confirms nothing; a panel read up stays up, so the first
 * tap after the prompt confirms. A corrupt frame (an impossible point count, a bad header) is a failed read: no lift
 * and no release, three in a row (or one on an interrupt) end a held press as lost, and the finger read again is that
 * lost press. */
static void touch_report_rows(lv_indev_read_cb_t board_read) {
    static const int kinds[] = { ADP_FT5X06, ADP_GT911, ADP_TT21100, ADP_CST816S, ADP_CST9217, ADP_CST9220 };
    for (unsigned k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
        int kind = kinds[k];
        if (kind == ADP_GT911 || kind == ADP_TT21100 || kind == ADP_CST9220) {
            tp_reset(board_read);
            adp_kind = kind;
            tp_finger = true;
            assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
            tp_stale = true;
            prompt(1000);                              /* the arming's read: no new report */
            int lost = presses_lost, presses = lv_presses;
            for (int i = 0; i < 5; i++) assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
            assert(presses_lost == lost && lv_presses == presses && screen_confirm() && !confirms && pending);
            tp_stale = false;
            assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && lv_presses == presses && screen_confirm() && !confirms);
            tp_finger = false; tp_lvgl();
            tp_finger = true; tp_lvgl();
            assert(screen_confirm() && confirms == 1);

            tp_reset(board_read);
            adp_kind = kind;
            tp_lvgl();                                 /* read up */
            tp_stale = true;
            prompt(2000);                              /* the arming's read: nothing new since */
            assert(muse_input_touch_now() == muse_link_prompt_seq());
            tp_stale = false;
            tp_finger = true;
            assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && screen_confirm() && confirms == 1);
        }
        tp_reset(board_read);
        adp_kind = kind;
        tp_finger = true;
        assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
        prompt(3000);
        tp_junk = true;
        int lost = presses_lost, clicks = lv_clicks;
        if (adp_panel.config.int_gpio_num == GPIO_NUM_NC) {
            assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && tp_lvgl() == LV_INDEV_STATE_PRESSED);
        }
        assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && presses_lost == lost + 1 && lv_clicks == clicks);
        tp_junk = false;
        lost_finger_read_again();
    }
    muse_input_set_arm_touch_read(NULL);
}
/* A frame whose point count its controller can't have sent, which its driver reads as fingers, is a failed read, not a
 * finger: the Core2's FT6336U (through the FT5x06 driver) counting 3, a CST816S counting 2 (its driver reads 5 bytes),
 * a TT21100 report counting 3 records with room for one. A finger held from before the prompt stays held (no click),
 * three such frames end it as lost, and the finger read again is that lost press: it confirms nothing until lifted. */
static void impossible_count_rows(lv_indev_read_cb_t board_read, int kind) {
    tp_reset(board_read);
    adp_kind = kind;
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    prompt(1000);
    tp_finger = false; tp_overcount = true;
    int lost = presses_lost, clicks = lv_clicks;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && tp_lvgl() == LV_INDEV_STATE_PRESSED);
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && presses_lost == lost + 1 && lv_clicks == clicks);
    tp_overcount = false; tp_finger = true;
    lost_finger_read_again();
    muse_input_set_arm_touch_read(NULL);
}
/* The FT5x06 driver keeps a corrupt frame's points (a count of 3 to 5) and returns before touching them on its next
 * read with no finger. That read is no touch: on the Core2 and through the shared read (the S3 1.43's FT3168), a panel
 * idle under a prompt, a corrupt frame, then a read with no finger: no press, nothing confirmed. */
static void ft_dropped_points_rows(lv_indev_read_cb_t board_read) {
    tp_reset(board_read);
    prompt(1000);
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED);
    int presses = lv_presses;
    tp_overcount = true;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED);
    tp_overcount = false;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && lv_presses == presses && !confirms && pending);
    tp_finger = true;                              /* a real tap still confirms */
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && screen_confirm() && confirms == 1);
    muse_input_set_arm_touch_read(NULL);
}
static void ft_dropped_points(void) {
    ft_dropped_points_rows(c2_touch_read);
    ft_dropped_points_rows(adapter_touch_read);
}
static void impossible_counts(void) {
    impossible_count_rows(c2_touch_read, ADP_FT5X06);
    impossible_count_rows(adapter_touch_read, ADP_CST816S);
    box3_touch = &adp_panel;
    impossible_count_rows(box3_touch_read, ADP_TT21100);
}
/* The BOX-3's TT21100: its driver reads a report as it starts (esp_lcd_touch_new_i2c_tt21100's init read), before the
 * panel's first read here. A finger that report held is the panel's first report: the reads after it with no new report
 * keep it down, never a panel read up, so that finger reported again confirms nothing; with no finger in it, the panel
 * is up and the first tap confirms. Each run is the panel's first read. */
static void box3_init_read(bool finger_at_init) {
    reset();
    board.touch = true;
    box3_touch = &adp_panel;
    s_board_read = box3_touch_read;
    muse_input_set_arm_touch_read(tp_arm_read);
    lv_reset();
    adp_kind = ADP_TT21100;
    adp_points = finger_at_init;                  /* what the init read took */
    tp_finger = finger_at_init;
    tp_stale = true;                              /* nothing new since */
    assert(tp_lvgl() == (finger_at_init ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED));
    prompt(1000);
    for (int i = 0; i < 3; i++) assert(tp_lvgl() == (finger_at_init ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED));
    tp_stale = false;
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && screen_confirm());
    if (finger_at_init) {
        assert(!confirms && pending);             /* the finger from before the prompt */
        tp_finger = false; tp_lvgl();
        tp_finger = true; tp_lvgl();
        assert(screen_confirm());
    }
    assert(confirms == 1);
}
static void touch_reports(void) {
    touch_report_rows(adapter_touch_read);
    box3_touch = &adp_panel;
    touch_report_rows(box3_touch_read);
    adp_panel.config.int_gpio_num = 5;
    touch_report_rows(box3_touch_read);
    adp_panel.config.int_gpio_num = GPIO_NUM_NC;
}
/* The Core2's touch strip below the screen (its touch_read over the port's): a finger slid onto it ends the screen's
 * press as lost, so the Confirm it pressed clicks nothing, and is no lift, so slid back onto the screen it is still
 * that press (no new one, nothing confirmed); lifted from the strip it clicks nothing; a tap after a real lift
 * confirms. */
static void click_confirm(void) { (void)screen_confirm(); }
static void core2_touch(void) {
    failed_reads_are_no_release(c2_touch_read);
    tp_reset(c2_touch_read);
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    prompt(1000);
    tp_off = true;
    int lost = presses_lost, presses = lv_presses;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && presses_lost == lost + 1);
    tp_off = false;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && lv_presses == presses && !confirms && pending);
    tp_finger = false; tp_lvgl();
    tp_finger = true; tp_lvgl();
    assert(screen_confirm() && confirms == 1);

    /* Confirm pressed after the prompt, the finger dragged onto the strip and lifted there: no click, no confirm. */
    tp_reset(c2_touch_read);
    lv_on_click = click_confirm;
    prompt(2000);
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);   /* on Confirm */
    tp_off = true;
    int clicks = lv_clicks;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED);  /* onto the strip */
    tp_finger = tp_off = false;
    tp_lvgl();                                     /* lifted there */
    assert(lv_clicks == clicks && !confirms && pending);
    tp_finger = true; tp_lvgl();
    tp_finger = false; tp_lvgl();                  /* a tap on Confirm */
    assert(lv_clicks == clicks + 1 && confirms == 1);
    lv_on_click = NULL;
    muse_input_set_arm_touch_read(NULL);
}
/* The Guition JC3248W535's touch: a gesture frame with a finger keeps a held press where it was and is no lift, so the
 * finger read again confirms nothing; a real lift and a tap confirm. Its failed reads are as above. */
static void jc_touch(void) {
    failed_reads_are_no_release(jc_touch_read);
    tp_reset(jc_touch_read);
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    prompt(1000);
    tp_gesture = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    tp_gesture = false;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    assert(screen_confirm() && !confirms && pending);
    tp_finger = false; tp_lvgl();
    tp_finger = true; tp_lvgl();
    assert(screen_confirm() && confirms == 1);
    muse_input_set_arm_touch_read(NULL);
}
/* The Guition JC3248W535, a press ended as lost by failed reads, then a gesture frame: the finger is on the glass with no
 * point of it, so nothing new after it is no lift for that lost press either: quiet past the reports' gap is never
 * read up, and the finger reported again at its point confirms nothing; after its lift a tap confirms. */
static void jc_lost_gesture(void) {
    tp_reset(jc_touch_read);
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    prompt(1000);
    int lost = presses_lost;
    tp_fail = true;                                /* reads fail past the gap: the press ends as lost */
    for (int i = 0; i < 4; i++) tp_lvgl();
    assert(presses_lost == lost + 1);
    tp_fail = false; tp_gesture = true;            /* a gesture frame: the finger, no point */
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED);
    tp_quiet = true;                               /* nothing new, past the gap */
    for (int i = 0; i < 4; i++) assert(tp_lvgl() == LV_INDEV_STATE_RELEASED);
    tp_quiet = false; tp_gesture = false;          /* the finger reported again, at its point */
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && !confirms && pending);
    tp_finger = false; tp_lvgl();                  /* its lift */
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && screen_confirm() && confirms == 1);
    muse_input_set_arm_touch_read(NULL);
}
/* The Guition JC3248W535's AXS15231B reports while a finger is on the glass and answers 0xD3 in every byte when it has
 * nothing new: the last report stands until the reports' gap has passed with nothing new, then the finger is up. Idle
 * and quiet, the panel reads up under a new prompt, so the first tap confirms; held, the finger stays held through
 * quiet reads between its reports, and a lifted record is its lift (a click); a finger held from before the prompt
 * confirms nothing while it stays, and once its reports stop for the gap it is up, so the next tap confirms. */
static void jc_reports(void) {
    tp_reset(jc_touch_read);
    tp_quiet = true;
    for (int i = 0; i < 5; i++) assert(tp_lvgl() == LV_INDEV_STATE_RELEASED);   /* idle: nothing new */
    prompt(1000);                                  /* the arming's read: nothing new */
    assert(muse_input_touch_now() == muse_link_prompt_seq());
    int presses = lv_presses, clicks = lv_clicks;
    tp_quiet = false; tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && lv_presses == presses + 1);
    assert(screen_confirm() && confirms == 1);     /* the first tap */
    tp_quiet = true;                               /* held, between its reports */
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && tp_lvgl() == LV_INDEV_STATE_PRESSED);
    tp_quiet = false;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && lv_clicks == clicks);   /* its next report */
    tp_finger = false; tp_lifted = true;           /* its lifted record */
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && lv_clicks == clicks + 1);
    tp_lifted = false; tp_quiet = true;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && lv_presses == presses + 1);

    tp_reset(jc_touch_read);
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);   /* down before the prompt */
    prompt(1000);
    tp_quiet = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);   /* nothing new within the gap: still held */
    assert(screen_confirm() && !confirms && pending);
    int state = LV_INDEV_STATE_PRESSED;
    for (int i = 0; i < 3; i++) state = tp_lvgl();
    assert(state == LV_INDEV_STATE_RELEASED);      /* past the gap: up */
    tp_quiet = false;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);   /* a new tap */
    assert(screen_confirm() && confirms == 1);
    muse_input_set_arm_touch_read(NULL);
}
/* The S3 LCD-7's touch: failed reads keep a held press, three in a row end it as lost; read down again it was never
 * seen up, so the screen's Confirm doesn't take it; after a real lift one tap confirms. */
static void l7_touch(void) {
    tp_reset(l7_touch_read);
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    prompt(1000);
    tp_fail = true;
    int lost = presses_lost;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && tp_lvgl() == LV_INDEV_STATE_PRESSED);
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && presses_lost == lost + 1);
    tp_fail = false;
    int presses = lv_presses;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && lv_presses == presses);   /* read down again: the lost press */
    assert(!confirms && pending);
    tp_finger = false; tp_lvgl();
    tp_finger = true; tp_lvgl();
    assert(screen_confirm() && confirms == 1 && !pending);
    muse_input_set_arm_touch_read(NULL);
}
/* After a read that failed (one that may have taken the finger's report: the GT911 driver's clear of its buffer can
 * fail after the controller took it), a read with no new report is no reading for pairing's order until a new report:
 * a panel read up, then a failed read while a finger went down, then nothing new as the prompt arms, is not read up
 * under the prompt, so the finger's next report confirms nothing; after its lift a tap confirms: the reTerminal
 * Sticky's GT911, as the e-paper UI's touch_read_once samples it. */
static int sticky_read(void) {
    int16_t x = 0, y = 0;
    uint32_t seq = muse_link_prompt_seq();         /* touch_read_once's: before the read */
    clock_us += 15000;
    int got = sticky_touch_read(&x, &y);
    if (got >= 0) muse_input_touch_sample(got > 0, seq);
    return got;
}
static bool sticky_arm_read(void) { sticky_read(); return true; }
/* An LVGL-read GT911, a finger held, then a read that fails, which took its lift: nothing new after it is a read that
 * failed too, so the reads in a row that fail end the press as lost (no click); a new report is a read again. */
static void same_after_failure_rows(lv_indev_read_cb_t board_read) {
    tp_reset(board_read);
    adp_kind = ADP_GT911;
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    int lost = presses_lost, clicks = lv_clicks;
    tp_fail = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);   /* fails, taking the lift's report */
    tp_fail = false; tp_finger = false; tp_stale = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && presses_lost == lost + 1 && lv_clicks == clicks);
    tp_stale = false;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED);
    muse_input_set_arm_touch_read(NULL);
}
/* The reTerminal Sticky, a finger held (a mic hold), then a read that fails, which took its lift: nothing new after it
 * is no reading, not the held finger again, so the e-paper UI's reads in a row with no reading (TOUCH_LOST_READS) end
 * the press as lost and the mic closes; a new report is a reading again. The same on the LVGL-read GT911s. */
static void sticky_same_after_failure(void) {
    reset();
    board.touch = true;
    tp_finger = tp_off = tp_fail = tp_gesture = tp_stale = tp_junk = tp_quiet = tp_lifted = tp_overcount = false;
    adp_kind = ADP_GT911;
    assert(sticky_read() == 0);
    tp_finger = true;
    assert(sticky_read() == 1);                    /* held: the mic talks */
    tp_fail = true;
    assert(sticky_read() < 0);                     /* fails, taking the lift's report */
    tp_fail = false; tp_finger = false; tp_stale = true;
    for (int i = 0; i < EINK_LOST_READS; i++) assert(sticky_read() < 0);    /* nothing new: no reading */
    tp_stale = false;
    assert(sticky_read() == 0);                    /* a new report: up */
    tp_stale = true;
    assert(sticky_read() == 0);                    /* nothing new after a report: the last one */
    same_after_failure_rows(l7_touch_read);        /* the S3 LCD-7's GT911 */
    same_after_failure_rows(adapter_touch_read);   /* the shared read's: a GT911 polled */
}
static void sticky_unsure(void) {
    reset();
    board.touch = true;
    muse_input_set_arm_touch_read(sticky_arm_read);
    tp_finger = tp_off = tp_fail = tp_gesture = tp_stale = tp_junk = tp_quiet = tp_lifted = tp_overcount = false;
    adp_kind = ADP_GT911;
    assert(sticky_read() == 0);                    /* read up */
    tp_fail = true;
    assert(sticky_read() < 0);                     /* fails: the finger's report goes with it */
    tp_fail = false; tp_finger = true; tp_stale = true;
    prompt(1000);                                  /* the arming's read: nothing new since */
    assert(sticky_read() < 0);                     /* no reading */
    tp_stale = false;
    assert(sticky_read() == 1);                    /* the finger's next report */
    assert(screen_confirm() && !confirms && pending);
    tp_finger = false; sticky_read();
    tp_finger = true; sticky_read();
    assert(screen_confirm() && confirms == 1);

    reset();                                       /* with no failed read: nothing new is the last report, read up */
    board.touch = true;
    muse_input_set_arm_touch_read(sticky_arm_read);
    tp_finger = tp_fail = tp_stale = false;
    assert(sticky_read() == 0);                    /* read up */
    tp_fail = true; assert(sticky_read() < 0);
    tp_fail = false; assert(sticky_read() == 0);   /* a report since the failure: up */
    tp_stale = true;
    prompt(1000);
    assert(muse_input_touch_now() == muse_link_prompt_seq());
    tp_stale = false; tp_finger = true;
    assert(sticky_read() == 1 && screen_confirm() && confirms == 1);   /* the first tap */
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
    lv_process(d.state);
    return d.state;
}
static bool lcd_arm_read(void) { lcd_lvgl(); return true; }
static void lcd_reset(void) {
    reset();
    board.touch = true;
    s_board_read = lcd349_touch_read;
    muse_input_set_arm_touch_read(lcd_arm_read);
    lcd_finger = lcd_fail = lcd_quiet = tp_junk = false;
    lv_reset();
    lcd_lvgl();
}
/* The Guition's AXS15231B and the S3 LCD-3.49's controller report a finger only every so often, with nothing new
 * (0xD3) between: before the first report the panel is no more read up than after a read that failed. A finger held
 * from before the panel's first read, reported after the prompt, confirms nothing; quiet for the reports' gap, the
 * panel is up and the first tap confirms. Each run is the panel's first read. */
static void first_quiet(bool jc, bool held) {
    reset();
    board.touch = true;
    s_board_read = jc ? jc_touch_read : lcd349_touch_read;
    muse_input_set_arm_touch_read(jc ? tp_arm_read : lcd_arm_read);
    lv_reset();
    bool *quiet = jc ? &tp_quiet : &lcd_quiet, *finger = jc ? &tp_finger : &lcd_finger;
    *quiet = true;                                 /* the panel's first read: nothing new */
    *finger = held;
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED);
    for (int i = 0; !held && i < 3; i++) tp_lvgl();   /* quiet past the reports' gap */
    prompt(1000);
    *quiet = false;
    *finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && screen_confirm());
    if (held) {
        assert(!confirms && pending);             /* the finger from before the prompt */
        *finger = false; tp_lvgl();
        *finger = true; tp_lvgl();
        assert(screen_confirm());
    }
    assert(confirms == 1);
    muse_input_set_arm_touch_read(NULL);
}
/* The S3 LCD-3.49 with frames whose point count is impossible: reads that failed, never a lift; past the reports' gap
 * the held press ends as lost, and the finger reported again is that lost press. */
static void lcd349_corrupt(void) {
    lcd_reset();
    lcd_finger = true;
    assert(lcd_lvgl() == LV_INDEV_STATE_PRESSED);
    prompt(1000);
    tp_junk = true;
    int lost = presses_lost, clicks = lv_clicks, state = 0;
    assert(lcd_lvgl() == LV_INDEV_STATE_PRESSED);  /* within the gap: still held, no lift */
    for (int i = 0; i < 3; i++) state = lcd_lvgl();
    assert(state == LV_INDEV_STATE_RELEASED && presses_lost == lost + 1 && lv_clicks == clicks);
    tp_junk = false;
    int presses = lv_presses;
    assert(lcd_lvgl() == LV_INDEV_STATE_RELEASED && lv_presses == presses && !confirms && pending);
    lcd_finger = false; lcd_lvgl();
    lcd_finger = true;
    assert(lcd_lvgl() == LV_INDEV_STATE_PRESSED && lv_presses == presses + 1);
    assert(screen_confirm() && confirms == 1);
    muse_input_set_arm_touch_read(NULL);
}

static void corrupt_frames(void) {
    corrupt_frames_are_failed_reads(fnk_touch_read);
    corrupt_frames_are_failed_reads(l35_touch_read);
    corrupt_frames_are_failed_reads(wg_touch_read);
    corrupt_frames_are_failed_reads(sw_touch_read);
    corrupt_frames_are_failed_reads(c143_touch_read);
    corrupt_frames_are_failed_reads(xiao_touch_read);
    corrupt_frames_are_failed_reads(jc_touch_read);
#if !CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
    corrupt_frames_are_failed_reads(ostb_touch_read);
#endif
    lcd349_corrupt();
}

/* The Seeed XIAO AMOLED reads its touch itself (the 2.16's CST9220, the 1.75's and 2.05's CST820): a read that fails,
 * or a frame its controller can't send (more points than it has, the CST9220's frame without its ACK), is no lift and
 * no release; three in a row end a held press as lost (no click), and its finger read again is that lost press. */
static void xiao_amoled_touch(void) {
    failed_reads_are_no_release(xa9_touch_read);
    failed_reads_are_no_release(xa8_touch_read);
    corrupt_frames_are_failed_reads(xa9_touch_read);
    corrupt_frames_are_failed_reads(xa8_touch_read);
}
/* The CST9220 can send a lifted finger's record 0 ahead of a finger still down in record 1: the finger still down is
 * the touch, no lift. A press from before the prompt read so stays that press, so its real lift clicks Confirm and
 * confirms nothing; the next tap does. */
static void xiao_amoled_second_record(void) {
    tp_reset(xa9_touch_read);
    lv_on_click = click_confirm;
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);   /* down before the prompt */
    prompt(1000);
    tp_finger = false; xa9_second = true;          /* record 0 lifted, record 1 down */
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED);
    int clicks = lv_clicks;
    xa9_second = false;                            /* the real lift: a click on Confirm */
    assert(tp_lvgl() == LV_INDEV_STATE_RELEASED && lv_clicks == clicks + 1 && !confirms && pending);
    tp_finger = true; tp_lvgl();
    tp_finger = false; tp_lvgl();                  /* a tap on Confirm */
    assert(lv_clicks == clicks + 2 && confirms == 1);
    lv_on_click = NULL;
    muse_input_set_arm_touch_read(NULL);
}
/* The CST820 sleeps when idle unless told not to, and asleep doesn't answer until a finger wakes it: when the touch
 * reset's keep-awake write fails, it goes out after the next read that works (a tap's), so the panel answers while
 * idle again: the next prompt arms on its read, and its first tap confirms. */
static void xiao_amoled_keep_awake(void) {
    tp_reset(xa8_touch_read);
    xa8_write_fail = xa8_sleepy = true;
    xa8_reset();                    /* the board's touch reset (the screen on): its keep-awake write fails */
    xa8_write_fail = false;
    tp_lvgl();                      /* asleep: no answer */
    tp_finger = true; tp_lvgl();    /* a tap wakes it */
    tp_finger = false; tp_lvgl();
    prompt(1000);
    assert(muse_input_touch_now() == muse_link_prompt_seq());   /* read up under the prompt */
    tp_finger = true;
    assert(tp_lvgl() == LV_INDEV_STATE_PRESSED && screen_confirm() && confirms == 1);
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
        uint32_t up[PRESS_KEYS];
        clock_us += 10000;
        ev |= poll_keys(up);
    }
    return ev;
}
static void passport_keys(void) {
    passport_reset();
    ap_mv = 1000;                                  /* OK: talk, held */
    assert(passport_polls(3) & MUSE_BTN_TALK_PRESS);
    ap_mv = -1;                                    /* the ADC stops answering */
    assert(passport_polls(3) & MUSE_BTN_TALK_RELEASE);
    ap_mv = 1000;                                  /* back, OK still held: that lost press, no new one */
    assert(!(passport_polls(5) & (MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE)));
    ap_mv = 3300; passport_polls(3);               /* read up */
    ap_mv = 1000;
    assert(passport_polls(3) & MUSE_BTN_TALK_PRESS);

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

/* The AI Passport, OK held when the ADC stops answering (its press lost), back with DOWN pressed too (the ladder reads
 * DOWN), then a second outage (DOWN's press lost): each stays lost until read up, so DOWN let go meanwhile and OK read
 * again is still OK's lost press, no new talk press; once read up, OK's press is a new one. */
static void passport_second_outage(void) {
    passport_reset();
    ap_mv = 1000;                                  /* OK: talk, held */
    assert(passport_polls(3) & MUSE_BTN_TALK_PRESS);
    ap_mv = -1;                                    /* the ADC stops answering: the press ends as lost */
    assert(passport_polls(3) & MUSE_BTN_TALK_RELEASE);
    ap_mv = 300;                                   /* back, DOWN pressed too: the ladder reads DOWN */
    assert(passport_polls(3) & MUSE_BTN_AUX_PRESS);
    ap_mv = -1;                                    /* a second outage: DOWN's press ends as lost */
    assert(passport_polls(3) & MUSE_BTN_AUX_RELEASE);
    ap_mv = 1000;                                  /* back, DOWN let go: OK, held all along */
    assert(!(passport_polls(5) & (MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE)));
    ap_mv = 3300; passport_polls(3);               /* read up */
    ap_mv = 1000;
    assert(passport_polls(3) & MUSE_BTN_TALK_PRESS);
}

/* The AI Passport's ladder reads only the lowest button held: UP (0 ohm) hides DOWN and OK, DOWN hides OK. A key held
 * under one below it was never read up, so let out from under it after the prompt showed, it confirms nothing; a key
 * read up (no key read, or one above it) still confirms. DOWN is the aux key (aux_run's polls take its press); OK is
 * the talk key, so its cases poll as the input task does (run: the talk key's path). */
static void passport_masked(void) {
    passport_reset();
    ap_mv = 0; aux_run(50, 1000);                  /* UP and DOWN held from before: the ladder reads UP */
    prompt(1000);
    aux_run(1000, 1100);
    ap_mv = 300; aux_run(1100, 1200);              /* UP let go: DOWN reads, held all along */
    assert(!confirms && pending);
    ap_mv = 3300; aux_run(1200, 1300);             /* read up */
    ap_mv = 300; aux_run(1300, 1400);
    assert(confirms == 1 && !pending);

    passport_reset();
    ap_mv = 300; run(50, 1000);                    /* DOWN and OK held from before: the ladder reads DOWN */
    prompt(1000);
    run(1000, 1100);
    ap_mv = 595; run(1100, 1200);                  /* DOWN let go: OK (talk) reads, held all along */
    assert(!confirms && pending);
    ap_mv = 3300; run(1200, 1300);                 /* read up */
    ap_mv = 595; run(1300, 1400);                  /* OK pressed after the prompt */
    assert(confirms == 1 && !pending);

    passport_reset();
    ap_mv = 595; aux_run(50, 1000);                /* OK held from before: UP and DOWN read up above it */
    prompt(1000);
    aux_run(1000, 1100);
    ap_mv = 300; aux_run(1100, 1200);              /* DOWN pressed after the prompt, under OK */
    assert(confirms == 1 && !pending);
}

/* The S3 2.16's PWR (a talk key, seen only by the AXP2101's latch): a click whose press and release both latch between
 * two PMU reads (quicker than their 20 ms, or while wait_buttons slept on KEY3 and BOOT) is a tap, as a quick KEY3
 * tap is: after the prompt it confirms; on a dark screen it wakes it. One that latched before the prompt, read after
 * it, confirms nothing. */
static void s216_reset(void) {
    reset();
    board.poll_buttons = s216_poll;
    memset(&s216_key, 0, sizeof(s216_key)); memset(&s216_boot, 0, sizeof(s216_boot));
    s216_key.gpio = 1; s216_boot.gpio = 2;
    per_pin = true;
    for (int i = 0; i < 8; i++) pin_level[i] = 1;
    pmu_sts = 0; pmu_fail = false;
    run(0, 100);
}
static void s216_click(void) {
    s216_reset();
    prompt(1000);
    run(1000, 1100);
    pmu_sts = PKEY_NEG_EDGE | PKEY_POS_EDGE;      /* a PWR click between two reads, after the prompt */
    run(1100, 1200);
    assert(confirms == 1 && !pending && !downs);

    s216_reset();
    asleep = true;
    pmu_sts = PKEY_NEG_EDGE | PKEY_POS_EDGE;      /* a click on the dark screen */
    run(100, 200);
    assert(!asleep && wakes == 1);

    s216_reset();
    pmu_fail = true;
    pmu_sts = PKEY_NEG_EDGE | PKEY_POS_EDGE;      /* latched before the prompt, its reads failing as it arms */
    prompt(1000);
    run(1000, 1100);
    pmu_fail = false;
    run(1100, 1200);
    assert(!confirms && pending);
    pmu_sts = PKEY_NEG_EDGE | PKEY_POS_EDGE;      /* the next click */
    run(1200, 1300);
    assert(confirms == 1 && !pending);
    per_pin = false;
}

/* The S3 2.16, KEY3 and PWR edges in one poll. KEY3's turn ends and PWR clicks in one poll: PWR takes the turn and
 * lets it go, so nothing stays down. A fresh KEY3 press read in the poll that reads a PWR click from before the prompt
 * counts from KEY3's own evidence, not the click's: it confirms. */
static int64_t s216_ms;
static void s216_step(void) { clock_us = (s216_ms += 10) * 1000; armed_poll(); poll_once(); }
static void s216_one_poll(void) {
    s216_reset();
    pin_level[1] = 0; run(100, 200);              /* KEY3 held: a talk turn */
    assert(downs == 1 && s_talk_down);
    s216_ms = 200;
    int reads;
    do { reads = pmu_reads; s216_step(); } while (pmu_reads == reads);   /* a poll that read the PMU */
    s216_step();                                  /* one that didn't: the next one does */
    pin_level[1] = 1;                             /* KEY3 let go: debounced 3 polls on, at a PMU read */
    s216_step(); s216_step();
    assert(s216_key.pressed);
    pmu_sts = PKEY_NEG_EDGE | PKEY_POS_EDGE;      /* PWR clicked since the last read */
    reads = pmu_reads;
    s216_step();                                  /* KEY3's release and PWR's click in one poll */
    assert(!s216_key.pressed && pmu_reads == reads + 1 && !pmu_sts);
    for (int i = 0; i < 5; i++) s216_step();
    assert(!s_talk_down && downs == ups);

    s216_reset();
    pmu_sts = PKEY_NEG_EDGE | PKEY_POS_EDGE;      /* PWR clicked before the prompt */
    pmu_fail = true;                              /* the PMU's reads fail: the arming's too */
    prompt(1000);
    run(1000, 1100);
    assert(!confirms && pending);
    pin_level[1] = 0;                             /* KEY3 pressed after the prompt */
    s216_ms = 1100;
    while (s216_key.stable + 1 < DEBOUNCE_SAMPLES) s216_step();
    pmu_fail = false;                             /* the poll KEY3's press debounces in reads PWR's latch too */
    s216_step();
    assert(s216_key.pressed && !pmu_sts);
    for (int i = 0; i < 3; i++) s216_step();
    assert(confirms == 1 && !pending);
}

/* The S3 2.16, PWR holding a turn, then let go, pressed and let go again between two PMU reads: the read latches both
 * edges and a short press, so PWR counts as up after it: the turn ends (the click takes it and lets it go), never left
 * open with PWR up; a new PWR press talks again. Let go and pressed again, still held (no short press latched): the
 * release now and the press at the next read (muse_pmu_poll_key), so the new press talks till its release. */
static void s216_pwr_release_press_release(void) {
    s216_reset();
    pmu_sts = PKEY_NEG_EDGE;                      /* PWR pressed and held */
    run(100, 200);
    assert(downs == 1 && s_talk_down);
    pmu_sts = PKEY_POS_EDGE | PKEY_NEG_EDGE | PKEY_SHORT;   /* let go, pressed, let go: both edges, a short press */
    run(200, 300);
    assert(!s_talk_down && downs == ups);
    pmu_sts = PKEY_NEG_EDGE;                      /* pressed again */
    run(300, 400);
    assert(s_talk_down && downs == ups + 1);
    /* Let go and pressed again, still held: both edges in one read with no short press (the hold was long, and the new
     * press isn't let go). Its turn ends and the new press talks until its own release. */
    pmu_sts = PKEY_POS_EDGE | PKEY_NEG_EDGE;
    run(400, 600);
    assert(s_talk_down && downs == ups + 1);
    pmu_sts = PKEY_POS_EDGE;
    run(600, 700);
    assert(!s_talk_down && downs == ups);
    per_pin = false;
}

/* The S3 1.75 (BOOT talks, PWR is aux, seen only by the AXP2101's latch): a PWR press latched before the prompt, its
 * read failing as the prompt arms, is read in the same poll as a fresh BOOT press after the prompt. Each counts from
 * its own key's evidence: BOOT's press confirms; PWR's, from before, confirms nothing. */
static void s175_keys(void) {
    reset();
    board.poll_buttons = s175_poll;
    memset(&s175_boot, 0, sizeof(s175_boot));
    pmu_sts = 0; pmu_fail = false;
    run(0, 1000);
    pmu_sts = PKEY_NEG_EDGE | PKEY_POS_EDGE;   /* PWR pressed and let go before the prompt */
    pmu_fail = true;                            /* the PMU's reads fail: the arming's too */
    prompt(1000);
    run(1000, 1100);
    assert(!confirms && pending);
    level = 0;                                  /* BOOT pressed after the prompt */
    int64_t ms = 1100;
    while (s175_boot.stable + 1 < DEBOUNCE_SAMPLES) {
        clock_us = (ms += 10) * 1000;
        poll_once();
    }
    pmu_fail = false;                           /* the poll BOOT's press debounces in reads PWR's latch too */
    uint32_t up[PRESS_KEYS];
    clock_us = (ms += 10) * 1000;
    unsigned ev = poll_keys(up);
    assert((ev & MUSE_BTN_TALK_PRESS) && (ev & MUSE_BTN_AUX_PRESS) && !pmu_sts);
    assert(up[PRESS_TALK] == muse_link_prompt_seq() && up[PRESS_AUX] != muse_link_prompt_seq());
    s_up_seq = up[PRESS_TALK]; s_aux_up_seq = up[PRESS_AUX]; s_up_touch = false;
    assert(!muse_link_confirm_key_press(s_aux_up_seq) || (!confirms && pending));   /* PWR's: from before */
    talk_button(ev);
    assert(confirms == 1 && !pending);
}

/* A board with several GPIO keys (VN 1.83, StickS3, AIPI Lite, T-Embed CC1101, StickC Plus2): two keys whose debounced
 * press edges land in the same poll, one last seen up before the prompt, the other at it. Each press counts from its
 * own key's evidence: the fresh one is the prompt's showing, whichever key it is, never the other key's older one.
 * (The keys' states are set at the edge: with equal debouncers that order is rare, but a key that bounced, or one read
 * late, gives it.) */
static void same_poll(unsigned (*poll)(void), muse_gpio_button_t *fresh, unsigned fresh_key,
                      muse_gpio_button_t *stale) {
    reset();
    board.poll_buttons = poll;
    per_pin = true;
    for (int i = 0; i < 8; i++) pin_level[i] = 1;
    run(0, 100);
    prompt(1000);
    run(1000, 1100);
    uint32_t now = muse_link_prompt_seq();
    fresh->up_seq = now;
    stale->up_seq = now - 1;                       /* before the prompt */
    fresh->stable = stale->stable = DEBOUNCE_SAMPLES - 1;
    pin_level[fresh->gpio] = pin_level[stale->gpio] = 0;
    uint32_t up[PRESS_KEYS];
    clock_us = 1100 * 1000;
    unsigned ev = poll_keys(up);
    assert(fresh->pressed && stale->pressed && ev);
    assert(up[fresh_key] == now);
    per_pin = false;
}
static void multi_keys(void) {
    struct { unsigned (*poll)(void); muse_gpio_button_t *a, *b, *c; } boards[] = {
        { vn_poll_buttons, &vn_s_talk, &vn_s_menu, &vn_s_up },
        { sk3_poll_buttons, &sk3_s_talk, &sk3_s_aux, NULL },
        { aipi_poll_buttons, &aipi_s_talk, &aipi_s_aux, NULL },
        { temb_poll_buttons, &temb_s_talk, &temb_s_aux, NULL },
        { scp2_poll_buttons, &scp2_s_talk, &scp2_s_aux, &scp2_s_pwr },
    };
    for (unsigned i = 0; i < sizeof(boards) / sizeof(boards[0]); i++) {
        boards[i].a->gpio = 1; boards[i].b->gpio = 2;
        if (boards[i].c) boards[i].c->gpio = 3;
        for (int k = 0; k < 2; k++) {   /* talk fresh, the second key's press from before; then the other way */
            boards[i].a->pressed = boards[i].b->pressed = false;
            if (boards[i].c) boards[i].c->pressed = false;
            if (k == 0) same_poll(boards[i].poll, boards[i].a, PRESS_TALK, boards[i].b);
            else same_poll(boards[i].poll, boards[i].b, PRESS_AUX, boards[i].a);
        }
        if (boards[i].c) {   /* the third key (UP, or the StickC Plus2's PWR, awake: no event) pressed from before */
            boards[i].a->pressed = boards[i].c->pressed = false;
            same_poll(boards[i].poll, boards[i].a, PRESS_TALK, boards[i].c);
        }
    }
}

/* The input task's poll on a keyboard board: the talk key's path, then the keyboard's keys (Enter, Escape). */
static void kb_poll_once(void) {
    uint32_t up[PRESS_KEYS];
    unsigned ev = poll_keys(up);
    s_up_seq = up[PRESS_TALK]; s_aux_up_seq = up[PRESS_AUX]; s_enter_up_seq = up[PRESS_ENTER];
    s_escape_up_seq = up[PRESS_ESCAPE];
    s_up_touch = false;
    if (ev & (MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE)) talk_button(ev);
    keyboard_buttons(ev);
}
static void kb_run(int polls) {
    for (int i = 0; i < polls; i++) {
        clock_us += 10000;
        if (atomic_exchange(&s_arm_poll, false)) kb_poll_once();
        kb_poll_once();
    }
}
static void cp_reset(void) {
    reset();
    board.poll_buttons = cp_poll; board.keyboard = true;
    memset(&cp_talk, 0, sizeof(cp_talk)); cp_talk.gpio = 1;
    per_pin = true;
    for (int i = 0; i < 8; i++) pin_level[i] = 1;
    cp_space = cp_talk_down = false; cp_queued = 0; menu_keys = 0;
    kb_run(5);
}

/* The Cardputer ADV's Escape, the pairing prompt's back gesture: keys queued before the prompt (a letter, then
 * Escape) are read one per poll; Link has put the prompt up but its frame isn't on the screen yet. The Escape read
 * then was queued before the prompt showed: it dismisses nothing (nor reaches the menu); once the prompt is on show, a
 * fresh Escape dismisses it. On a dark screen an Escape only wakes it; the next one dismisses. */
static void escape_unseen(void) {
    cp_reset();
    cp_push(42 | 0x80); cp_push(42); cp_push(1 | 0x80); cp_push(1);   /* a letter, then Escape, before the prompt */
    prompt_up();                                                      /* not on the screen yet */
    kb_run(4);
    assert(!cp_queued && !dismisses && pending && !menu_keys);
    prompt_shows();
    kb_run(2);
    cp_push(1 | 0x80); kb_run(1);
    assert(dismisses == 1 && !pending);
    cp_push(1); kb_run(1);

    cp_reset();
    prompt(1000);
    kb_run(2);
    asleep = true;
    cp_push(1 | 0x80); kb_run(1);
    assert(!dismisses && pending);
    asleep = false;                               /* it woke the screen (muse_state_set_asleep, faked here) */
    cp_push(1); kb_run(1);
    cp_push(1 | 0x80); kb_run(1);
    assert(dismisses == 1 && !pending);
    per_pin = false;
}

/* The Cardputer ADV, GO pressed as the prompt arms (read down under it: a press from before) and debounced in the very
 * poll that reads a fresh Space press: one poll reports one talk press, each from its own key's evidence, so Space's
 * press confirms and GO's, from before, comes at the next poll and confirms nothing. */
static void cp_go_and_space_one_poll(void) {
    cp_reset();
    pin_level[1] = 0;                             /* GO pressed */
    prompt(1000);                                 /* the arming's read: GO down */
    kb_run(1);                                    /* the showing's draining poll */
    assert(!cp_talk.pressed);
    while (cp_talk.stable + 1 < DEBOUNCE_SAMPLES) kb_run(1);
    cp_push(68 | 0x80); kb_run(1);                /* Space pressed after the prompt, read in the poll GO debounces in */
    assert(cp_talk.pressed && cp_space);
    kb_run(3);
    assert(confirms == 1 && !pending);
    per_pin = false;
}

/* Two keys that both talk, the second pressed while the first holds the turn: it takes the turn, and its release ends
 * it though the first is still held; the first's release then ends nothing. The Cardputer ADV: GO held, Space pressed
 * and let go. The S3 2.16: KEY3 held, PWR pressed and let go (the PMU's latch). */
static void second_key_release(void) {
    cp_reset();
    pin_level[1] = 0; kb_run(5);                  /* GO held: a talk turn */
    assert(downs == 1 && cp_talk_down);
    cp_push(68 | 0x80); kb_run(2);                /* Space takes it */
    assert(downs == 2 && ups == 1 && cp_talk_down);
    cp_push(68); kb_run(2);                       /* Space let go, GO still held */
    assert(downs == 2 && ups == 2 && !cp_talk_down);
    pin_level[1] = 1; kb_run(5);                  /* GO let go: nothing */
    assert(downs == 2 && ups == 2);
    per_pin = false;

    s216_reset();
    pin_level[1] = 0; run(100, 300);              /* KEY3 held */
    assert(downs == 1 && s_talk_down);
    pmu_sts = PKEY_NEG_EDGE; run(300, 400);       /* PWR takes it */
    assert(downs == 2 && ups == 1 && s_talk_down);
    pmu_sts = PKEY_POS_EDGE; run(400, 500);       /* PWR let go, KEY3 still held */
    assert(downs == 2 && ups == 2 && !s_talk_down);
    pin_level[1] = 1; run(500, 700);              /* KEY3 let go: nothing */
    assert(downs == 2 && ups == 2);
    per_pin = false;
}

/* Two controls that both talk, one held from before the prompt (a talk turn): a fresh press of the other confirms it,
 * counted from its own key, and the held turn ends. The Cardputer ADV: GO held, then Space; Space held, then GO; and
 * a talk key held never hides a fresh Enter. The S3 2.16: KEY3 held, then PWR (the PMU's latch). A key held beside
 * the screen's microphone (a touch board): a fresh touch on it. */
static void talk_handoff(void) {
    cp_reset();
    pin_level[1] = 0; kb_run(5);                  /* GO held: a talk turn */
    assert(downs == 1);
    prompt(1000);
    kb_run(2);
    cp_push(68 | 0x80); kb_run(1);                /* Space, after the prompt */
    assert(confirms == 1 && !pending && ups == 1);

    cp_reset();
    cp_push(68 | 0x80); kb_run(2);                /* Space held: a talk turn */
    assert(downs == 1);
    prompt(1000);
    kb_run(2);
    pin_level[1] = 0; kb_run(4);                  /* GO, after the prompt */
    assert(confirms == 1 && !pending && ups == 1);

    cp_reset();
    pin_level[1] = 0; kb_run(5);
    prompt(1000);
    kb_run(2);
    cp_push(67 | 0x80); kb_run(1);                /* Enter, GO still held */
    assert(confirms == 1 && !pending);
    per_pin = false;

    reset();
    board.poll_buttons = s216_poll;
    memset(&s216_key, 0, sizeof(s216_key)); memset(&s216_boot, 0, sizeof(s216_boot));
    s216_key.gpio = 1; s216_boot.gpio = 2;
    per_pin = true;
    for (int i = 0; i < 8; i++) pin_level[i] = 1;
    pmu_sts = 0; pmu_fail = false;
    run(0, 100);
    pin_level[1] = 0; run(100, 200);              /* KEY3 held: a talk turn */
    assert(downs == 1);
    prompt(1000);
    run(1000, 1100);
    pmu_sts = PKEY_NEG_EDGE;                      /* PWR pressed after the prompt, still held */
    run(1100, 1200);
    assert(confirms == 1 && !pending && ups == 1);
    per_pin = false;

    reset();
    board.touch = true;
    level = 0; run(50, 200);                      /* the talk key held: a talk turn */
    assert(downs == 1);
    prompt(1000);
    muse_input_touch_sample(false, muse_link_prompt_seq());   /* no finger, read under the prompt */
    touch_read(true);                             /* a tap on the microphone */
    assert(confirms == 1 && !pending && ups == 1);
}

/* The LilyGO 1.75, S3 1.43 and S3 LCD-1.28 on a re-setup's prompt: a finger down on its Confirm is the screen's, never
 * the talk key's press (which dismisses a re-setup): the board's poll reports nothing for it, so it neither dismisses
 * nor confirms at its touch-down; its tap confirms, at its release on the control (muse_ui.c's Confirm). */
static void tap_confirm_rows(unsigned (*poll)(void)) {
    reset();
    board.touch = true; board.poll_buttons = poll; set_up = true;
    s_real = true;
    tc_state = LV_INDEV_STATE_RELEASED;
    run(50, 100);
    prompt(1000);
    muse_input_touch_sample(false, muse_link_prompt_seq());   /* the panel read up under the prompt */
    tc_state = LV_INDEV_STATE_PRESSED;            /* a finger down on Confirm, held */
    muse_input_touch_sample(true, muse_link_prompt_seq());
    run(1000, 1100);
    assert(!dismisses && !confirms && pending && !downs);
    tc_state = LV_INDEV_STATE_RELEASED;           /* lifted on it: its tap */
    run(1100, 1200);
    assert(screen_confirm() && confirms == 1 && !dismisses);
    muse_input_touch_sample(false, muse_link_prompt_seq());
    s_real = false;
}
static void tap_confirm_boards(void) {
    l175_boot.gpio = 0; a143_boot.gpio = 0;
    tap_confirm_rows(l175_poll);
    tap_confirm_rows(a143_poll);
    tap_confirm_rows(l128_poll);
}

/* The AIPI Lite's two keys (talk and aux, equal GPIO debouncers): talk's press began just before the prompt and is
 * let go right after it, while aux is pressed once the prompt shows. Aux's debounced edge lands while talk's release is
 * still debouncing: its own key was seen up under the prompt, so it confirms; talk's settling holds back no other
 * key's press. Talk's own press, from before, confirms nothing and never talks. */
static void ab_poll_once(void) {
    uint32_t up[PRESS_KEYS];
    unsigned ev = poll_keys(up);
    s_up_seq = up[PRESS_TALK]; s_aux_up_seq = up[PRESS_AUX]; s_enter_up_seq = up[PRESS_ENTER];
    s_up_touch = false;
    if (ev & (MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE)) talk_button(ev);
    if (ev & MUSE_BTN_AUX_PRESS) (void)muse_link_confirm_key_press(s_aux_up_seq);
}
static void settling_key(void) {
    reset();
    board.poll_buttons = aipi_poll_buttons;
    memset(&aipi_s_talk, 0, sizeof(aipi_s_talk)); memset(&aipi_s_aux, 0, sizeof(aipi_s_aux));
    aipi_s_talk.gpio = 1; aipi_s_aux.gpio = 2;
    per_pin = true;
    for (int i = 0; i < 8; i++) pin_level[i] = 1;
    for (int i = 0; i < 5; i++) ab_poll_once();
    pin_level[1] = 0;                             /* talk pressed just before the prompt */
    prompt(1000);                                 /* the arming's read: talk down, not debounced yet; aux up */
    pin_level[2] = 0;                             /* aux pressed */
    ab_poll_once();
    ab_poll_once();                               /* talk's press debounces: from before the prompt */
    assert(!confirms && pending && !downs);
    pin_level[1] = 1;                             /* talk let go */
    ab_poll_once();                               /* aux's press debounces, talk's release still debouncing */
    assert(confirms == 1 && !pending && !downs);
    per_pin = false;
}

/* The Seeed XIAO AMOLED's ENTER and BACK, read through its expander and debounced together: each press counts from its
 * own key's last sample read up with its debounced state up. ENTER pressed just before the prompt (down at the
 * arming's read, its edge three polls later) confirms nothing and never talks; let go and pressed again, it confirms. */
static void xa_reset(void) {
    reset();
    board.poll_buttons = xa_poll;
    xa_in = 0xffff; xa_fail = false; xa_keys = 0; xa_key_stable = 0; xa_enter_up_seq = xa_back_up_seq = 0;
    for (int i = 0; i < 5; i++) ab_poll_once();
}
static void xiao_keys(void) {
    xa_reset();
    xa_in &= ~EXP_KEY_ENTER;                      /* ENTER pressed just before the prompt */
    prompt(1000);                                 /* the arming's read: ENTER down, not debounced yet */
    for (int i = 0; i < 3; i++) ab_poll_once();   /* its edge lands after the arming */
    assert(!confirms && pending && !downs);
    xa_in |= EXP_KEY_ENTER;                       /* let go */
    for (int i = 0; i < 4; i++) ab_poll_once();
    assert(!confirms && pending && !downs);
    xa_in &= ~EXP_KEY_ENTER;                      /* pressed again, after the prompt */
    for (int i = 0; i < 3; i++) ab_poll_once();
    assert(confirms == 1 && !pending && !downs);
}
/* A failed expander read keeps each key's evidence: BACK last read up before the prompt, the arming's read and the
 * next fail, and BACK is pressed meanwhile: its press counts from before the prompt and confirms nothing; let go and
 * pressed again once reads work, it confirms. */
static void xiao_key_failed_read(void) {
    xa_reset();
    xa_fail = true;
    prompt(1000);                                 /* the arming's read fails */
    xa_in &= ~EXP_KEY_BACK;                       /* BACK pressed */
    ab_poll_once();                               /* fails too */
    xa_fail = false;
    for (int i = 0; i < 3; i++) ab_poll_once();   /* BACK's edge */
    assert(!confirms && pending);
    xa_in |= EXP_KEY_BACK;
    for (int i = 0; i < 4; i++) ab_poll_once();
    xa_in &= ~EXP_KEY_BACK;
    for (int i = 0; i < 3; i++) ab_poll_once();
    assert(confirms == 1 && !pending);
}

#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
/* The ESP-VoCat's CST816S touch, read after its interrupt (board_echoear.c through muse_touch.c's read). Lifted at
 * start (display_start's read) with no interrupt since, the prompt's arming read needs no bus read and the first tap
 * confirms; a finger down from before confirms nothing until lifted; an interrupt whose reads fail is no lift, so the
 * finger it marked confirms nothing once read; reads given up claim no lift, and the next showing's arming reads once
 * (once only, if that fails too) so a tap then confirms. */
static int vocat_lvgl(void) {
    static lv_indev_t indev;
    lv_indev_data_t d = { .state = LV_INDEV_STATE_RELEASED };
    clock_us += 30000;
    read_cb(&indev, &d);
    return d.state;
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
/* The ESP-VoCat, a finger held from before the prompt, its point then read off the panel read after read: no reading of
 * it, so its reads give up and the press ends as lost (never left held); read on the panel again it is that lost
 * press; a real lift and a tap confirm. */
static void vocat_off_panel(void) {
    vocat_reset();
    vocat_tap();                                   /* down before the prompt */
    assert(vocat_lvgl() == LV_INDEV_STATE_PRESSED);
    prompt(1000);
    vt_off = true;
    int state = LV_INDEV_STATE_PRESSED;
    for (int i = 0; i < 6; i++) state = vocat_lvgl();
    assert(state == LV_INDEV_STATE_RELEASED);
    vt_off = false; vocat_tap();                   /* on the panel again: that lost press */
    assert(vocat_lvgl() == LV_INDEV_STATE_RELEASED && screen_confirm() && !confirms && pending);
    vt_finger = false; vocat_lvgl();
    vocat_tap();
    assert(screen_confirm() && confirms == 1);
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

    /* A press its reads gave up on, the finger read again at its next interrupt before it lifts: that lost press, no
     * new one, read on with no interrupt until it lifts. */
    vocat_reset();
    vocat_tap();                                   /* down before the prompt */
    prompt(1000);
    vt_fail = true;
    for (int i = 0; i < 4; i++) vocat_lvgl();
    assert(vocat_lvgl() == LV_INDEV_STATE_RELEASED);   /* given up: lost */
    vt_fail = false;
    vocat_tap();                                   /* the finger's next interrupt: still down */
    assert(vocat_lvgl() == LV_INDEV_STATE_RELEASED && vocat_lvgl() == LV_INDEV_STATE_RELEASED);
    assert(!confirms && pending);
    reads = vt_reads;
    vt_finger = false; vocat_lvgl();               /* lifted, read with no interrupt */
    assert(vt_reads == reads + 1);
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
    else if (!strcmp(argv[1], "no_lockout")) no_lockout();
    else if (!strcmp(argv[1], "busy")) busy_when_armed();
    else if (!strcmp(argv[1], "armings_at_once")) armings_at_once();
    else if (!strcmp(argv[1], "cached_touch")) cached_touch();
    else if (!strcmp(argv[1], "scripted_touch")) scripted_touch();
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
    else if (!strcmp(argv[1], "off_panel_lost")) vocat_off_panel();
#else
    else if (!strcmp(argv[1], "off_panel_lost")) { off_panel_ends_as_lost(xiao_touch_read); off_panel_ends_as_lost(ostb_touch_read); }
#endif
    else if (!strcmp(argv[1], "wio_wake")) wio_wake_key();
    else if (!strcmp(argv[1], "xiao_touch")) xiao_touch();
    else if (!strcmp(argv[1], "xiao_amoled_touch")) xiao_amoled_touch();
    else if (!strcmp(argv[1], "xiao_amoled_second_record")) xiao_amoled_second_record();
    else if (!strcmp(argv[1], "xiao_amoled_keep_awake")) xiao_amoled_keep_awake();
    else if (!strcmp(argv[1], "adapter_touch")) adapter_touch();
    else if (!strcmp(argv[1], "adapter_touch_fail_no_irq_lift")) adapter_touch_fail_then_no_irq_lift();
    else if (!strcmp(argv[1], "call_video_poll_lost")) call_video_poll_lost_press_cancels();
    else if (!strcmp(argv[1], "call_video_poll_interleaved")) call_video_poll_interleaved_touch_poll_cancels();
    else if (!strcmp(argv[1], "port_touch")) port_touch();
    else if (!strcmp(argv[1], "core2_touch")) core2_touch();
    else if (!strcmp(argv[1], "touch_reports")) touch_reports();
    else if (!strcmp(argv[1], "box3_init_finger")) box3_init_read(true);
    else if (!strcmp(argv[1], "jc_first_held")) first_quiet(true, true);
    else if (!strcmp(argv[1], "jc_first_up")) first_quiet(true, false);
    else if (!strcmp(argv[1], "lcd349_first_held")) first_quiet(false, true);
    else if (!strcmp(argv[1], "lcd349_first_up")) first_quiet(false, false);
    else if (!strcmp(argv[1], "box3_init_up")) box3_init_read(false);
    else if (!strcmp(argv[1], "corrupt_frames")) corrupt_frames();
    else if (!strcmp(argv[1], "s175_keys")) s175_keys();
    else if (!strcmp(argv[1], "multi_keys")) multi_keys();
    else if (!strcmp(argv[1], "escape_unseen")) escape_unseen();
    else if (!strcmp(argv[1], "talk_handoff")) talk_handoff();
    else if (!strcmp(argv[1], "cp_go_space")) cp_go_and_space_one_poll();
    else if (!strcmp(argv[1], "settling_key")) settling_key();
    else if (!strcmp(argv[1], "xiao_keys")) xiao_keys();
    else if (!strcmp(argv[1], "xiao_key_failed_read")) xiao_key_failed_read();
    else if (!strcmp(argv[1], "tap_confirm_boards")) tap_confirm_boards();
    else if (!strcmp(argv[1], "jc_touch")) jc_touch();
    else if (!strcmp(argv[1], "jc_reports")) jc_reports();
    else if (!strcmp(argv[1], "impossible_counts")) impossible_counts();
    else if (!strcmp(argv[1], "cache_failed_idle")) cache_failed_idle();
    else if (!strcmp(argv[1], "cache_stall_idle")) cache_stall_idle();
    else if (!strcmp(argv[1], "jc_lost_gesture")) jc_lost_gesture();
    else if (!strcmp(argv[1], "ft_dropped_points")) ft_dropped_points();
    else if (!strcmp(argv[1], "s216_click")) s216_click();
    else if (!strcmp(argv[1], "s216_one_poll")) s216_one_poll();
    else if (!strcmp(argv[1], "s216_pwr_rpr")) s216_pwr_release_press_release();
    else if (!strcmp(argv[1], "second_key_release")) second_key_release();
    else if (!strcmp(argv[1], "sticky_unsure")) sticky_unsure();
    else if (!strcmp(argv[1], "sticky_same_after_failure")) sticky_same_after_failure();
    else if (!strcmp(argv[1], "l7_touch")) l7_touch();
#if !CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
    else if (!strcmp(argv[1], "ostb_touch")) ostb_touch();
#endif
    else if (!strcmp(argv[1], "opengnd_touch")) opengnd_touch();
    else if (!strcmp(argv[1], "passport_keys")) passport_keys();
    else if (!strcmp(argv[1], "passport_masked")) passport_masked();
    else if (!strcmp(argv[1], "passport_second_outage")) passport_second_outage();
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
enum { GND_FRAME_OK, GND_FRAME_FAIL, GND_FRAME_UNSYNCED, GND_FRAME_JUNK };   /* junk: more points than it has */
static int gnd_frame;
/* The FNK0104B's FT6336U, the XIAO S3 1.47's AXS5106L and the EchoEar-2ST's CST816: a finger, its point off the panel,
 * or a read that fails. */
typedef int esp_err_t;
#ifndef ESP_FAIL
#define ESP_FAIL (-1)
#endif
static const i2c_master_dev_handle_t s_fnk_dev = 4, s_xiao_touch = 5, s_ostb_touch = 6, s_wg_tp = 7, s_c143_touch = 8;
static const i2c_master_dev_handle_t s_l35_dev = 9;   /* the S3 LCD-3.5's FT6336 */
static const i2c_master_dev_handle_t s_jc_tp = 10;    /* the Guition's AXS15231B */
/* The Seeed XIAO AMOLED's own reads: the 2.16's CST9220 (a status nibble, 6 while down, then the point, the count in
 * byte 5 and the ACK in byte 6) and the 1.75's and 2.05's CST820 (the count, then one point), which sleeps when idle
 * unless told not to: asleep (xa8_sleepy), it doesn't answer until a finger wakes it. */
static const i2c_master_dev_handle_t s_xa9_tp = 11, s_xa8_tp = 12;
static bool xa8_sleepy, xa8_write_fail;
static bool xa9_second;   /* the CST9220's frame of two: record 0 a lifted finger's, record 1 (after the ACK) one down */
static bool wg1200_i2c_lock(int ms) { (void)ms; return true; }
static void wg1200_i2c_unlock(void) {}
static bool tp_finger, tp_off, tp_fail, tp_gesture;
static bool tp_junk;   /* a corrupt frame: an impossible point count (0x0F: more than any of these panels has), a bad header */
static bool tp_quiet, tp_lifted;   /* the Guition's AXS15231B: nothing new (0xD3 in every byte); a finger's lifted record */
/* A frame with a point count its controller can't send that its driver still reads as fingers: 3 on an FT6336U or
 * FT3168 (FT5x06), 2 on a CST816S, a TT21100 report counting more records than its length holds. */
static bool tp_overcount;
/* The StopWatch's CST820: the finger count, then one point. */
static const i2c_master_dev_handle_t s_sw_tp = 8;
static bool s_tp_awake_due;
static int sw_reg_read(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t *b, size_t n) {
    (void)dev; (void)reg;
    if (tp_fail) return -1;
    memset(b, 0, n);
    b[0] = tp_junk ? 0x0F : tp_finger; b[2] = 10; b[4] = 10;
    return ESP_OK;
}
static int sw_reg_write(i2c_master_dev_handle_t dev, uint8_t reg, const uint8_t *v, size_t n) {
    (void)dev; (void)reg; (void)v; (void)n;
    return ESP_OK;
}
/* An esp_lcd_touch panel read through esp_lvgl_adapter: polled, or read after its interrupt (int_gpio_num set). Its
 * driver (adp_kind) reads its frame through the panel's IO as each pinned driver does (muse_lcd_touch_report.h), and
 * keeps its points as they do (adp_points; the drivers whose get_xy clears them once taken do that too). */
#define GPIO_NUM_NC (-1)
#define CONFIG_ESP_LCD_TOUCH_MAX_POINTS 5
#define ESP_ERR_NOT_FINISHED 0x10C
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_RESPONSE 0x108
typedef struct { uint16_t x, y; } adp_point_t;
typedef struct adp_io adp_io_t;
struct adp_io { int (*rx_param)(adp_io_t *io, int lcd_cmd, void *param, size_t param_size); };
typedef struct { struct { int int_gpio_num; } config; adp_io_t *io; } adp_touch_t;
typedef adp_touch_t *adp_handle_t;
static bool tp_stale;   /* no new report since the last: the GT911's and TT21100's empty reads, the CST9220's ACK-only frame,
                         * the SPD2010's touch firmware not yet running */
enum { ADP_FT5X06, ADP_GT911, ADP_TT21100, ADP_CST816S, ADP_CST9217, ADP_CST9220, ADP_SPD2010 };
static int adp_kind, adp_points;
static uint8_t adp_wire[16];   /* what the panel answers */
static int adp_bus_rx(adp_io_t *io, int cmd, void *param, size_t n) {
    (void)io; (void)cmd;
    if (tp_fail) return -1;
    memcpy(param, adp_wire, n < sizeof(adp_wire) ? n : sizeof(adp_wire));
    return ESP_OK;
}
static adp_io_t adp_io = { adp_bus_rx };
static adp_touch_t adp_panel = { { GPIO_NUM_NC }, &adp_io };
static int adp_read_data(adp_handle_t tp) {
    uint8_t f[16] = { 0 };
    int finger = tp_finger;
    memset(adp_wire, 0, sizeof(adp_wire));
    switch (adp_kind) {
    case ADP_GT911:   /* 0x814E: bit 7 a new report, the low nibble its count; not ready: its points kept */
        adp_wire[0] = tp_stale ? 0 : tp_junk ? 0x8F : 0x80 | finger;
        if (tp->io->rx_param(tp->io, 0x814E, f, 1) != ESP_OK) return -1;
        if (!(f[0] & 0x80)) return ESP_OK;
        adp_points = (f[0] & 0x0F) > 5 ? 0 : f[0] & 0x0F;
        return ESP_OK;
    case ADP_TT21100:   /* the report's length, then the report (its read's error ignored); its points move only then */
        adp_wire[0] = tp_stale ? 0 : tp_junk ? 3 : finger || tp_overcount ? 17 : 7;
        if (tp->io->rx_param(tp->io, -1, f, 2) != ESP_OK) return -1;
        if (f[0] >= 7 && f[0] != 14 && f[0] < 7 + 10 * CONFIG_ESP_LCD_TOUCH_MAX_POINTS) {
            adp_wire[5] = tp_overcount ? 3 : finger;   /* the record count: 3 in a report with room for one */
            (void)tp->io->rx_param(tp->io, -1, f, f[0] < 16 ? f[0] : 16);
            adp_points = f[5] & 0x1F;
        }
        return ESP_OK;
    case ADP_CST816S:   /* 0x02, its 5-byte data_t: the count first, clamped to one */
        adp_wire[0] = tp_junk ? 5 : tp_overcount ? 2 : finger;
        if (tp->io->rx_param(tp->io, 0x02, f, 5) != ESP_OK) return -1;
        adp_points = f[0] > 1 ? 1 : f[0];
        return ESP_OK;
    case ADP_CST9217:   /* byte 5 the count (clamped to one), byte 6 its ACK */
        adp_wire[5] = tp_junk ? 3 : finger; adp_wire[6] = 0xAB;
        if (tp->io->rx_param(tp->io, -1, f, 10) != ESP_OK) return -1;
        if (f[6] != 0xAB) return ESP_ERR_INVALID_RESPONSE;
        adp_points = (f[5] & 0x7F) > 1 ? 1 : f[5] & 0x7F;
        return ESP_OK;
    case ADP_CST9220:   /* ACK-only, a malformed header or a bad count: ESP_ERR_NOT_FINISHED, its points kept */
        adp_wire[0] = tp_stale ? 0xAB : finger ? 0x06 : 0;
        adp_wire[5] = finger; adp_wire[6] = tp_junk ? 0 : 0xAB;
        if (tp->io->rx_param(tp->io, -1, f, 15) != ESP_OK) { adp_points = 0; return -1; }
        if (f[0] == 0xAB || f[6] != 0xAB || (f[5] & 0x7F) > 2) return ESP_ERR_NOT_FINISHED;
        adp_points = f[5] & 0x7F;
        return ESP_OK;
    case ADP_SPD2010:   /* the status: not running yet (bit 6), or running, a point packet or nothing to report */
        adp_wire[0] = finger; adp_wire[1] = tp_stale ? 0x40 : 0x08;
        if (tp->io->rx_param(tp->io, -1, f, 4) != ESP_OK) return -1;
        adp_points = (f[1] & 0x60) ? 0 : f[0] & 1;
        return ESP_OK;
    default:   /* FT5x06, 0x02: the count, current; 0 or over 5: its points left as they are */
        adp_wire[0] = tp_junk ? 0xFF : tp_overcount ? 3 : finger;
        if (tp->io->rx_param(tp->io, 0x02, f, 1) != ESP_OK) return -1;
        if (f[0] && f[0] <= 5) adp_points = f[0];
        return ESP_OK;
    }
}
static int adp_get_data(adp_handle_t tp, adp_point_t *p, uint8_t *count, uint8_t max) {
    (void)tp;
    *count = adp_points < max ? adp_points : max;
    p[0] = (adp_point_t){ tp_off ? 400 : 10, 10 };   /* 400: past the Core2's screen, on its touch strip */
    if (adp_kind != ADP_GT911 && adp_kind != ADP_CST9217 && adp_kind != ADP_CST9220) adp_points = 0;   /* get_xy's */
    return ESP_OK;
}
/* LVGL's processing of a read (lv_indev_active), and the presses it was told to end as lost (no click). */
static lv_indev_t *s_active_indev;
static int presses_lost;
static lv_indev_t *lv_indev_active(void) { return s_active_indev; }
/* LVGL 9.6's pointer, as far as its presses and clicks go (lv_indev.c, indev_proc_press/indev_proc_release): a read
 * pressed after one released starts a press; a released read ends it with a click, unless lv_indev_wait_release()
 * came first: then reads pressed are ignored and the next released one ends it with no click. */
static bool lv_down, lv_wait;
static int lv_presses, lv_clicks;
static void (*lv_on_click)(void);   /* what a click does: the object under it (a Confirm control) */
static void lv_indev_wait_release(lv_indev_t *indev) {
    presses_lost += indev == s_active_indev;
    lv_wait = lv_wait || indev == s_active_indev;
}
static void lv_process(int state) {
    if (lv_wait) {
        if (state == LV_INDEV_STATE_RELEASED) lv_wait = lv_down = false;
    } else if (state == LV_INDEV_STATE_PRESSED && !lv_down) {
        lv_down = true;
        lv_presses++;
    } else if (state == LV_INDEV_STATE_RELEASED && lv_down) {
        lv_down = false;
        lv_clicks++;
        if (lv_on_click) lv_on_click();
    }
}
static void lv_reset(void) { lv_down = lv_wait = false; }
static int i2c_master_receive(i2c_master_dev_handle_t dev, uint8_t *r, size_t rn, int ms) {
    (void)dev; (void)ms;
    if (tp_fail) return -1;
    if (dev == s_xa9_tp) {   /* the XIAO AMOLED 2.16's CST9220: a corrupt frame counts 3 points and has no ACK */
        memset(r, 0, rn);
        r[0] = tp_finger ? 0x06 : 0; r[1] = 1; r[2] = 1;
        r[5] = tp_junk ? 3 : xa9_second ? 2 : tp_finger; r[6] = tp_junk ? 0 : 0xAB;
        if (xa9_second && rn >= 12) { r[7] = 0x16; r[8] = 1; r[9] = 1; }   /* record 1: finger 1, down */
        return ESP_OK;
    }
    if (dev == s_jc_tp && tp_quiet) {   /* the Guition's AXS15231B with nothing new since its last report */
        memset(r, 0xD3, rn);
        return ESP_OK;
    }
    memset(r, 0, rn);
    if (dev == s_jc_tp) r[0] = tp_gesture;   /* the Guition's gesture byte */
    r[1] = tp_junk ? 0x0F : tp_finger || tp_lifted;
    if (tp_lifted) r[2] = 0x40;   /* the record's event: lifted */
    r[3] = tp_off ? 200 : 10; r[5] = 10;
    return ESP_OK;
}
static int i2c_master_transmit_receive(i2c_master_dev_handle_t dev, const uint8_t *w, size_t wn, uint8_t *r, size_t rn,
                                       int ms) {
    (void)w; (void)wn; (void)ms;
    if (dev == s_xa8_tp) {   /* the XIAO AMOLED's CST820: the count, then one point; asleep, no answer */
        if (tp_fail || (xa8_sleepy && !tp_finger)) return -1;
        memset(r, 0, rn);
        r[0] = tp_junk ? 0x0F : tp_finger; r[2] = 10; r[4] = 10;
        return ESP_OK;
    }
    if (dev == s_wg_tp) {   /* the WG1200's FT6336U: the point count, then one point */
        if (tp_fail) return -1;
        memset(r, 0, rn);
        r[0] = tp_junk ? 0x0F : tp_finger; r[2] = 10; r[4] = 10;
        return ESP_OK;
    }
    if (dev == s_c143_touch) {   /* the S3 1.43C's CST820: 0x02 the count and event, 0x03 the point */
        if (tp_fail) return -1;
        memset(r, 0, rn);
        if (w[0] == 0x02) r[0] = tp_junk ? 0x0F : tp_finger;
        else { r[1] = 10; r[3] = 10; }
        return ESP_OK;
    }
    if (dev == s_fnk_dev || dev == s_ostb_touch || dev == s_l35_dev) {
        if (tp_fail) return -1;
        memset(r, 0, rn);
        if (dev == s_ostb_touch) {
            r[0] = tp_junk ? 0x0F : tp_finger; r[1] = tp_off; r[2] = tp_off ? 104 : 10; r[4] = 10;   /* 360 and up is off the panel */
        } else if (w[0] == 0x02) {
            r[0] = tp_junk ? 0x0F : tp_finger;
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
        if (lcd_finger) { r[1] = tp_junk ? 0x0F : 1; r[3] = 10; r[5] = 10; }
        return ESP_OK;
    }
    if (gnd_frame == GND_FRAME_FAIL) return -1;
    memset(r, 0, rn);
    r[0] = gnd_finger ? 0x06 : 0xAB;   /* a finger's report, or the cleared header */
    r[1] = 10; r[2] = 10; r[5] = gnd_frame == GND_FRAME_JUNK ? 9 : gnd_finger ? 1 : 0;
    r[6] = gnd_frame == GND_FRAME_UNSYNCED ? 0 : 0xAB;
    return ESP_OK;
}
static int i2c_master_transmit(i2c_master_dev_handle_t dev, const uint8_t *w, size_t wn, int ms) {
    (void)dev; (void)w; (void)wn; (void)ms;
    if (dev == s_xa8_tp) {   /* the CST820's register writes: asleep, no answer; 0xFE 01 keeps it awake */
        if (xa8_write_fail || (xa8_sleepy && !tp_finger)) return -1;
        if (wn == 2 && w[0] == 0xFE && w[1] == 0x01) xa8_sleepy = false;
    }
    return ESP_OK;
}
'''

ADAPTER_READ = r'''
/* The adapter's fixed read (esp_lv_adapter_input_touch.c + cmake/esp_lvgl_adapter_fix.cmake, single pointer):
 * in IRQ mode reads when adp_irq fired, while pressed, or while a lost press is waiting for a 0-point lift
 * (ESP_ERR_INVALID_STATE with count == 0), and stays interrupt-gated at rest. */
static bool adp_irq, adp_down, adp_gone;
static int adp_reads;
static void adapter_touch_read(lv_indev_t *indev, lv_indev_data_t *data) {
    (void)indev;
    static lv_point_t point;
    if (adp_panel.config.int_gpio_num == GPIO_NUM_NC || adp_irq || adp_down || adp_gone) {
        adp_irq = false;
        adp_reads++;
        adp_point_t p[5];
        uint8_t count = 0;
        int ret = muse_lcd_touch_read(&adp_panel, p, &count, 5, NULL);
        if (ret == ESP_ERR_INVALID_STATE && count == 0) {
            adp_gone = true;
            adp_down = false;
        } else {
            adp_gone = false;
            adp_down = ret == ESP_OK && count > 0;
            if (adp_down) point = (lv_point_t){ p[0].x, p[0].y };
        }
    }
    data->point = point;
    data->state = adp_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}
/* esp_lvgl_port's input device context: the panel's handle first (lvgl_port_touch_ctx_t). */
static struct { adp_handle_t handle; lv_indev_t *indev; } port_ctx = { &adp_panel, NULL };
static void *lv_indev_get_driver_data(lv_indev_t *indev) { (void)indev; return &port_ctx; }
'''

# The confirm keys' event bits (muse_board.h), for a harness that compiles muse_input.c's evidence with no board.
PRESS_BITS = r'''
#ifndef MUSE_BTN_TALK_PRESS
#define MUSE_BTN_TALK_PRESS 1u
#endif
#ifndef MUSE_BTN_TALK_RELEASE
#define MUSE_BTN_TALK_RELEASE (1u << 1)
#endif
#ifndef MUSE_BTN_AUX_PRESS
#define MUSE_BTN_AUX_PRESS (1u << 2)
#endif
#ifndef MUSE_BTN_ENTER
#define MUSE_BTN_ENTER (1u << 8)
#endif
#ifndef MUSE_BTN_ESCAPE
#define MUSE_BTN_ESCAPE (1u << 9)
#endif
'''

MULTI_KEY_FAKES = r'''
/* The boards whose keys are plain GPIO buttons (muse_board.c's debouncer, above). */
#ifndef MUSE_BTN_UP
#define MUSE_BTN_UP (1u << 4)
#endif
#ifndef MUSE_BTN_DOWN
#define MUSE_BTN_DOWN (1u << 5)
#endif
static TickType_t key_ticks;
static TickType_t xTaskGetTickCount(void) { return key_ticks; }
static int power_offs;
static void muse_input_request_power_off(void) { power_offs++; }
'''

S175_FAKES = r'''
/* The S3 1.75's AXP2101 key latch (muse_pmu.c's read of it): its latched edges, and whether its reads fail. */
#define MUSE_PMU_KEY_PRESS   (1u << 0)
#define MUSE_PMU_KEY_RELEASE (1u << 1)
#define MUSE_PMU_KEY_CLICK   (1u << 2)
#define MUSE_PMU_KEY_LONG    (1u << 3)
static i2c_master_dev_handle_t pmu_dev = 1;
static uint8_t pmu_sts;
static bool pmu_fail;
static int pmu_reads;
static int pmu_rd(uint8_t reg, uint8_t *val) { (void)reg; pmu_reads++; if (pmu_fail) return -1; *val = pmu_sts; return ESP_OK; }
static int pmu_wr(uint8_t reg, uint8_t val) { (void)reg; if (pmu_fail) return -1; pmu_sts &= ~val; return ESP_OK; }
static muse_gpio_button_t s175_boot;
'''

KEYBOARD_FAKES = r'''
/* muse_input.c's keyboard keys (Enter, Escape and the arrows): the menu's keys, and a voice note never toggled here. */
#ifndef MUSE_BTN_UP
#define MUSE_BTN_UP (1u << 4)
#endif
#ifndef MUSE_BTN_DOWN
#define MUSE_BTN_DOWN (1u << 5)
#endif
#define MUSE_BTN_LEFT (1u << 6)
#define MUSE_BTN_RIGHT (1u << 7)
enum { MUSE_MENU_BACK = 100, MUSE_MENU_UP, MUSE_MENU_DOWN, MUSE_MENU_LEFT, MUSE_MENU_RIGHT };
#define NOTE_TOGGLED() false
'''

TAP_CONFIRM_FAKES = r'''
/* The touch boards whose prompt is confirmed by a tap (the LilyGO 1.75, S3 1.43, S3 LCD-1.28): their LVGL touch's
 * state, as a poll reads it. */
static int tc_state;
static lv_indev_t tc_panel, *tc_indev __attribute__((unused)) = &tc_panel;
static int lv_indev_get_state(lv_indev_t *indev) { (void)indev; return tc_state; }
static bool muse_input_talk_ok(bool real) { return real; }
'''

CARDPUTER_FAKES = r'''
/* The Cardputer ADV: GO (a GPIO key) and its keyboard, a TCA8418 whose key event FIFO is read one event at a time
 * (its IRQ line low while anything is queued). */
#define CP_KEY_IRQ 11
static muse_gpio_button_t cp_talk;
static bool cp_space, cp_talk_down, s_talk_by_space;
static uint8_t cp_fifo[16];
static int cp_queued;
static int cp_level(int pin) { (void)pin; return cp_queued ? 0 : 1; }
static int cp_key_read(uint8_t reg, uint8_t *v) {
    if (reg == 2) { *v = 0; return ESP_OK; }   /* no overflow */
    *v = cp_queued ? cp_fifo[0] : 0;
    if (cp_queued) memmove(cp_fifo, cp_fifo + 1, (size_t)--cp_queued);
    return ESP_OK;
}
static int cp_key_write(uint8_t reg, uint8_t v) { (void)reg; (void)v; return ESP_OK; }
static void cp_push(uint8_t ev) { cp_fifo[cp_queued++] = ev; }
'''

S216_FAKES = r'''
/* The S3 2.16: KEY3 and BOOT on GPIO, PWR on the AXP2101's latch (muse_pmu.c's read above); both KEY3 and PWR talk. */
static muse_gpio_button_t s216_key, s216_boot;
static int muse_pmu_set_key_shutdown(bool on) { (void)on; return ESP_OK; }
'''

XIAO_KEY_FAKES = r'''
/* The Seeed XIAO AMOLED: ENTER (talk) and BACK (aux) on its PCA9535 expander, active low, read in one transfer and
 * debounced together (board_seeed_xiao_amoled.c's poll_buttons, below). */
#ifndef BIT
#define BIT(n) (1u << (n))
#endif
static uint16_t xa_in = 0xffff;   /* the expander's inputs: a key down reads 0 */
static bool xa_fail;              /* its read fails */
static uint16_t xa_keys;
static uint8_t xa_key_stable;
static uint32_t xa_enter_up_seq, xa_back_up_seq;
static int xa_exp_read(uint16_t *v) {
    if (xa_fail) return -1;
    *v = xa_in;
    return ESP_OK;
}
'''

XIAO_TOUCH_FAKES = r'''
/* The Seeed XIAO AMOLED's touch reset and register reads (board_seeed_xiao_amoled.c, below): its expander's touch reset
 * line, and the CST9220's two-transfer register read with its pause. */
#define XA_EXP_TP_RST BIT(1)
static int xa_exp_set(uint16_t mask, bool on) { (void)mask; (void)on; return ESP_OK; }
#ifndef ESP_RETURN_ON_ERROR
#define ESP_RETURN_ON_ERROR(x, tag, msg) do { esp_err_t rc_ = (x); if (rc_ != ESP_OK) return rc_; } while (0)
#endif
#ifndef ESP_LOGW
#define ESP_LOGW(tag, ...) ((void)(tag))
#endif
static void vTaskDelay(TickType_t ticks) { (void)ticks; }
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
}/* muse_lcd_touch_report.h's read over these (touch_reports runs the real one's frames). */
#define muse_lcd_touch_fetch vocat_touch_fetch
static muse_lcd_report_t muse_lcd_touch_fetch(int tp, esp_lcd_touch_point_data_t *p, uint8_t *count, int max) {
    *count = 0;
    if (esp_lcd_touch_read_data(tp) != ESP_OK) return MUSE_LCD_REPORT_FAILED;
    esp_lcd_touch_get_data(tp, p, count, max);
    return MUSE_LCD_REPORT_NEW;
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
static int dismisses;
static bool link_dismiss(uint32_t confirm_seq) {
    dismisses += confirm_seq == link_arms;
    return confirm_seq == link_arms;
}
typedef struct {
    bool (*talk_press)(uint32_t confirm_seq, bool talk_key);
    bool (*confirm_dismiss)(uint32_t confirm_seq);
    uint32_t (*confirm_seq)(void);
    bool (*session_confirmed)(void);
} muse_link_ops_t;
static const muse_link_ops_t ops = { .talk_press = link_press, .confirm_dismiss = link_dismiss,
                                     .confirm_seq = link_confirm_seq }, *s_ops = &ops;
static volatile muse_link_state_t s_state = MUSE_LINK_BOOT;
bool muse_link_bench_confirm(bool *confirmed);
bool muse_link_confirm_dismiss_touch(uint32_t up_seq, bool *dismissed);
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
/* The lock's sections: a case can run another task's step inside one (racing). */
static void (*racing)(void);
static int race_after;
static void race_point(void) {
    if (racing && --race_after == 0) {
        void (*r)(void) = racing;
        racing = NULL;
        r();
    }
}
#define portENTER_CRITICAL(m) ((void)(m))
#define portEXIT_CRITICAL(m) ((void)(m), race_point())
/* muse_input.c's read as a showing arms (modelled): no keys here, so the keys' part arms it at once; the UI's touch
 * read, if it set one, is the touch's own part (muse_input_touch_sample's real read), which the keys never wait for. */
void muse_input_prompt_armed(void);
void muse_link_prompt_hidden(void);
void muse_link_prompt_read(uint32_t seq);
void muse_link_prompt_touch_read(uint32_t seq);
uint32_t muse_link_prompt_seq(void);
void muse_input_set_arm_touch_read(bool (*read)(void));
static bool (*arm_touch_read_cb)(void);
void muse_input_set_arm_touch_read(bool (*read)(void)) { arm_touch_read_cb = read; }
#define ARM_KEYS 1u
#define ARM_TOUCH 2u
static unsigned arm_wait;
static uint32_t arm_seq;
static void arm_source_read(unsigned src, uint32_t seq) {
    if ((arm_wait & src) && (int32_t)(seq - arm_seq) >= 0) {
        arm_wait &= ~src;
        muse_link_prompt_touch_read(arm_seq);   /* the touch's read */
    }
}
void muse_input_prompt_armed(void) {
    arm_seq = muse_link_prompt_seq();
    arm_wait = ARM_TOUCH;
    muse_link_prompt_read(arm_seq);   /* the keys' read */
    if (!arm_touch_read_cb || !arm_touch_read_cb()) arm_source_read(ARM_TOUCH, arm_seq);
}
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

/* Another phone's takeover lands between a press's check of the showing and its use of Link's arming (it arms Link
 * anew and its showing goes up): the press checked the old showing and passes that showing's arming, which Link no
 * longer has, so it confirms nothing; the next press confirms the takeover. */
static void takeover(void) {
    link_arms++;
    muse_link_set_state(MUSE_LINK_CONFIRM);
    muse_link_prompt_shown();
}
static void racing_takeover(void) {
    muse_link_set_state(MUSE_LINK_UNPAIRED);
    confirms = 0;
    muse_link_set_prompt_ui();
    muse_link_set_state(MUSE_LINK_CONFIRM);
    muse_link_prompt_shown();
    uint32_t up = muse_link_prompt_seq();
    racing = takeover;
    race_after = 2;   /* after the press's own snapshot (its lock's second section) */
    assert(muse_link_confirm_key_press(up) && !confirms && !racing);
    assert(muse_link_prompt_armed() && muse_link_prompt_seq() != up);
    assert(muse_link_confirm_key_press(muse_link_prompt_seq()) && confirms == 1);
}

/* Muse's state left its prompt (a status came in) while Link still waits: no showing orders a press then, so even one
 * seen up under the last showing passes no arming Link has, and confirms nothing. */
static void off_the_prompt(void) {
    muse_link_set_state(MUSE_LINK_UNPAIRED);
    confirms = 0;
    muse_link_set_prompt_ui();
    muse_link_set_state(MUSE_LINK_CONFIRM);
    muse_link_prompt_shown();
    uint32_t up = muse_link_prompt_seq();
    muse_link_set_state(MUSE_LINK_PAIRING);
    assert(muse_link_confirm_key_press(up) && !confirms);
    assert(muse_link_talk_press(up) && !confirms);
    muse_link_set_state(MUSE_LINK_CONFIRM);   /* back on its prompt: armed again at its next showing */
    muse_link_prompt_shown();
    assert(muse_link_confirm_key_press(muse_link_prompt_seq()) && confirms == 1);
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "racing")) racing_takeover();
    else if (!strcmp(argv[1], "off_the_prompt")) off_the_prompt();
    else if (!strcmp(argv[1], "screen")) covered_on_a_screen();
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
int link_dismisses(void);
int link_dismisses(void) { return dismisses; }
"""

EPAPER_HARNESS = r"""
#include <assert.h>
#include <atomic>
#include <cstdlib>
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
bool muse_link_touch_press(bool talk_key, uint32_t up_seq);
bool muse_link_confirm_dismiss_touch(uint32_t up_seq, bool *dismissed);
uint32_t muse_link_prompt_seq(void);
bool muse_link_prompt_armed(void);
bool muse_link_prompt_current(void);
void muse_input_touch_sample(bool down, uint32_t seq);
uint32_t muse_input_touch_press_seq(void);
void muse_input_set_arm_touch_read(bool (*read)(void));
int link_confirms(void);
int link_dismisses(void);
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
using SemaphoreHandle_t = Mutex *;
static Mutex the_mutex, *s_image_mutex = &the_mutex;
static bool touch_busy;   /* touch_task's read holds the panel */
static int xSemaphoreTake(Mutex *, TickType_t) { return !touch_busy; }
static void xSemaphoreGive(Mutex *) {}
static int g_w = 480, g_h = 800;
static TaskHandle_t s_task = 1, s_touch_task = 2;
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
typedef enum { MUSE_CHAT_NOT_SET, MUSE_CHAT_READY } muse_chat_state_t;
typedef struct { muse_chat_state_t state; } muse_chat_status_t;
typedef struct { int battery_pct; bool usb, charging; } muse_power_t;
enum FontId { FONT_UNSCII16 };
static uint32_t passkey;   /* the phone's pairing passkey, while it's on show */
static void muse_wifi_status(muse_wifi_status_t *w) { w->state = MUSE_WIFI_CONNECTED; }
static void muse_ble_status(muse_ble_status_t *b) {
    *b = {MUSE_BLE_CONNECTED, passkey, {}};
    strcpy(b->name, "MuseGadget-STICKY-ABC123");
}
static void muse_chat_status(muse_chat_status_t *h) { h->state = MUSE_CHAT_NOT_SET; }   /* a first setup */
static int text_width(FontId, const char *t, int = 0) { return 8 * (int)strlen(t); }
static int fake_mic(void) { return 0; }
static bool finger, read_fails;   /* on the panel, for the board's touch read; the read fails */
static int16_t finger_x = 240, finger_y = 400;
static int fake_touch_read(int16_t *x, int16_t *y) {
    if (read_fails) return -1;
    *x = finger_x; *y = finger_y;
    return finger;
}
static struct { int (*audio_init)(void), (*mic_init)(void); bool touch_talk, touch; const char *talk_button; int frame_ms;
                int (*touch_read)(int16_t *, int16_t *); }
    board = {nullptr, fake_mic, true, true, "talk", 250, fake_touch_read}, *muse_board = &board;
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
static int captions;
static void muse_state_set_caption(const char *, ...) { captions++; }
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
#include "eink_whole_refresh.inc"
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
/* touch_task's read of the panel (touch_read_once: muse_input.c's sample, real, then the UI's). */
static void read(bool down) { finger = down; touch_read_once(); }
/* A tap, after the touch task's idle read with no finger. */
static void tap(void) { read(false); read(true); read(false); }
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
    s_touch_lock = &the_mutex;
    muse_input_set_arm_touch_read(arm_touch_read);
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
    } else if (!strcmp(argv[1], "pressed_before")) {
        steps = {
            [] { muse_link_set_state(MUSE_LINK_CONFIRM); read(false); finger = true; },   /* down, unread, before the frame */
            [] {
                assert(s_drawn.confirm);
                read(true);                               /* touch_task's first read of it, after the prompt armed */
                assert(!link_confirms());
                read(false);
            },
            [] { tap(); assert(link_confirms() == 1); },
        };
    } else if (!strcmp(argv[1], "at_release")) {
        /* The whole screen is the prompt's Confirm: a tap confirms at its release, never at its touch-down (held, it
         * has confirmed nothing yet). */
        steps = {
            [] { muse_link_set_state(MUSE_LINK_CONFIRM); },
            [] {
                assert(s_drawn.confirm);
                read(false); read(true); read(true);      /* down on the prompt, held */
                assert(!link_confirms());
                read(false);                              /* its release */
                assert(link_confirms() == 1);
            },
        };
    } else if (!strcmp(argv[1], "prompt_gestures")) {
        /* A press on the prompt is what the e-paper UI makes of any touch at its release: a back swipe dismisses the
         * prompt (no confirm), a press the panel lost (reads that fail, then its lift) does nothing, and a tap
         * confirms. */
        steps = {
            [] { muse_link_set_state(MUSE_LINK_CONFIRM); },
            [] {
                assert(s_drawn.confirm);
                read(false); read(true);                  /* down on the prompt */
                finger_x = 360; read(true);               /* the back swipe, 120 px across */
                read(false);
                assert(!link_confirms() && link_dismisses() == 1 && captions == 1);
                muse_link_set_state(MUSE_LINK_UNPAIRED);
                finger_x = 240;
                muse_link_set_state(MUSE_LINK_CONFIRM);   /* the phone asks again */
            },
            [] {
                assert(s_drawn.confirm);
                read(false); read(true);                  /* down on the new prompt */
                read_fails = true;
                read(true); read(true); read(true);       /* three reads in a row fail: the press is lost */
                read_fails = false;
                read(true);                               /* the same finger, read again */
                read(false);                              /* its lift */
                assert(!link_confirms() && link_dismisses() == 1);
                tap();
                assert(link_confirms() == 1 && link_dismisses() == 1);
            },
        };
    } else if (!strcmp(argv[1], "no_read_till_the_tap")) {
        /* No read of touch_task's between the prompt's frame and the tap (it's held up): the read as the prompt arms
         * saw no finger under it, so the tap confirms; a finger already on the panel then doesn't. */
        steps = {
            [] { read(false); muse_link_set_state(MUSE_LINK_CONFIRM); },
            [] { assert(s_drawn.confirm); read(true); read(false); assert(link_confirms() == 1); },
        };
    } else if (!strcmp(argv[1], "read_under_way")) {
        /* touch_task's read holds the panel as the prompt arms: the prompt arms for the keys at once, and a touch counts
         * only from touch_task's next read under it: a finger that read finds down confirms nothing, and the first tap
         * after a read with no finger confirms. */
        steps = {
            [] { read(false); touch_busy = true; muse_link_set_state(MUSE_LINK_CONFIRM); },
            [] {
                assert(s_drawn.confirm && muse_link_prompt_armed());
                touch_busy = false;
                read(true); read(false);                  /* touch_task's first read, under the prompt, finds a finger */
                assert(!link_confirms());
                read(true); read(false);
                assert(link_confirms() == 1);
            },
        };
    } else if (!strcmp(argv[1], "settling") || !strcmp(argv[1], "settled")) {
        /* A board that drives changed pixels over several presents: while the face's animation keeps it pending,
         * the prompt arms at its settle depth; with nothing pending, at its first frame. */
        static bool animating;
        static const BoardRendering settling = {nullptr, [](bool, void (*)(void)) { presents++; }, nullptr, [] { return animating; }, 5};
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
/* The wait between reads, its poll period: Link may arm in it, on its own task, and its arming reads the button then
 * (link_pairing_set_arm_hook: button_read_now), while the button task sleeps on. */
bool button_read_now(void);
static int64_t read_at_us = -1;
uint32_t ulTaskNotifyTake(int clear, int ticks) {
    (void)clear;
    int64_t to = clock_us + (int64_t)ticks * 1000;
    if (armed_at_us > clock_us && armed_at_us <= to && read_at_us != armed_at_us) {
        clock_us = read_at_us = armed_at_us;
        (void)button_read_now();
    }
    clock_us = to;
    if (clock_us >= end_us) longjmp(done, 1);
    return 0;
}
void link_pairing_set_arm_hook(bool (*hook)(void)) { (void)hook; }
void link_pairing_button_read(uint32_t seq) { (void)seq; }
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
    static int lock;
    s_task = &lock; s_read_lock = &lock;   /* button_init's */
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
    /* Armed with the button up, the press made at once, before the button task's next read: the arming's own read
     * saw it up after the arming. */
    shorts = 0; clock_us = 0; read_at_us = -1; armed_at_us = 1230 * 1000;
    press_from_us[0] = 1235 * 1000; press_to_us[0] = 1420 * 1000;
    press_from_us[1] = 2210 * 1000; press_to_us[1] = 2420 * 1000;
    if (!setjmp(done)) button_task(NULL);
    assert(shorts == 2 && up_seqs[0] == 1 && up_seqs[1] == 1);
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
void link_pairing_button_read(uint32_t seq);
uint32_t ulTaskNotifyTake(int clear, int ticks);
typedef void *TaskHandle_t;
typedef void *SemaphoreHandle_t;
typedef int StaticSemaphore_t;
#define pdTRUE 1
#define portMAX_DELAY 0xffffffffu
static inline SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *b) { return b; }
static inline int xSemaphoreTake(SemaphoreHandle_t s, unsigned ticks) { (void)s; (void)ticks; return pdTRUE; }
static inline void xSemaphoreGive(SemaphoreHandle_t s) { (void)s; }
static inline void xTaskNotifyGive(TaskHandle_t t) { (void)t; }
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
static inline bool muse_local_press_note(const char *what, uint32_t up_seq) { (void)what; (void)up_seq; return false; }
static inline bool muse_local_press_on_show(void) { return false; }
static inline uint32_t muse_local_press_seq(void) { return 0; }
static inline void muse_local_press_set_sampler(void (*sample_now)(void)) { (void)sample_now; }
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
        code += KEYBOARD_FAKES + block(source, "/* Keyboard menus", "\n/* \"@pair.pending\"")
        code += block((MUSE / "muse_touch.c").read_text(), "static const muse_touch_sink_t *volatile s_sink;",
                      "\nbool muse_touch_real(void)")
        code += "static bool muse_touch_real(void) { (void)s_indev; (void)s_press_wireless; return s_real; }\n"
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
        code += "\n".join(re.findall(r"^#define TOUCH_LOST_READS\b.*", xiao, re.M)).replace(
            "TOUCH_LOST_READS", "XIAO_LOST_READS") + "\n"
        code += re.sub(r"\b(s_touch|TOUCH_LOST_READS)\b",
                       lambda m: {"s_touch": "s_xiao_touch", "TOUCH_LOST_READS": "XIAO_LOST_READS"}[m[1]],
                       block(xiao, "static void touch_read(lv_indev_t", "\nstatic esp_err_t panel_configure(")).replace(
            "static void touch_read(", "static void xiao_touch_read(", 1)
        wg = (MUSE / "boards/board_wxm_wg1200.c").read_text()
        code += "\n".join(re.findall(r"^#define (?:LCD_W|LCD_H|TOUCH_LOST_READS)\b.*", wg, re.M)).replace(
            "LCD_W", "WG_LCD_W").replace("LCD_H", "WG_LCD_H").replace("TOUCH_LOST_READS", "WG_LOST_READS") + "\n"
        code += re.sub(r"\b(s_tp_dev|LCD_W|LCD_H|TOUCH_LOST_READS)\b",
                       lambda m: {"s_tp_dev": "s_wg_tp", "LCD_W": "WG_LCD_W", "LCD_H": "WG_LCD_H",
                                  "TOUCH_LOST_READS": "WG_LOST_READS"}[m[1]],
                       block(wg, "static void touch_read(lv_indev_t", "\nstatic esp_err_t display_init(")).replace(
            "static void touch_read(", "static void wg_touch_read(", 1)
        c143 = (MUSE / "boards/board_waveshare_s3_143c.c").read_text()
        c143_names = {"s_touch": "s_c143_touch", "LCD_RES": "C143_LCD_RES", "TOUCH_LOST_READS": "C143_LOST_READS",
                      "TOUCH_I2C_TIMEOUT_MS": "C143_I2C_MS", "TOUCH_REG_NO_AUTO_SLEEP": "C143_NO_AUTO_SLEEP",
                      "s_touch_awake_due": "s_c143_awake_due", "touch_keep_awake": "c143_keep_awake",
                      "get_coords": "c143_get_coords", "mirror_axis": "c143_mirror_axis", "touch_read": "c143_touch_read"}
        code += "\n" + re.sub(r"\b(" + "|".join(c143_names) + r")\b", lambda m: c143_names[m[1]], "\n".join(
            re.findall(r"^#define (?:LCD_RES|TOUCH_I2C_TIMEOUT_MS|TOUCH_REG_NO_AUTO_SLEEP)\b.*", c143, re.M))
            + "\nstatic bool s_touch_awake_due;\n"
            + block(c143, "static void touch_keep_awake(void)", "\n/* Waveshare's SH8601")
            + block(c143, "/* Vendor touch protocol", "\nstatic bool display_lock("))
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
        sw = (MUSE / "boards/board_m5stack_stopwatch.c").read_text()
        code += "\n".join(re.findall(r"^#define (?:LCD_RES|TP_REG_POINTS|TP_REG_NO_AUTO_SLEEP)\b.*", sw, re.M)).replace(
            "LCD_RES", "SW_LCD_RES") + "\n"
        code += "static int s_geom;\n"
        code += re.sub(r"\b(reg_read|reg_write|s_tp|LCD_RES)\b",
                       lambda m: {"reg_read": "sw_reg_read", "reg_write": "sw_reg_write", "s_tp": "s_sw_tp",
                                  "LCD_RES": "SW_LCD_RES"}[m[1]],
                       block(sw, "#define TP_LOST_READS", "\n/* The CO5300 turns its own addressing")).replace(
            "static void tp_read(", "static void sw_touch_read(", 1)
        report = (MUSE / "boards/muse_lcd_touch_report.h").read_text()
        code += "\n" + re.sub(r"\b(esp_lcd_touch_read_data|esp_lcd_touch_get_data|esp_lcd_touch_point_data_t|"
                              r"esp_lcd_touch_handle_t|esp_lcd_panel_io_handle_t|esp_lcd_panel_io_t|esp_err_t)\b",
                              lambda m: {"esp_lcd_touch_read_data": "adp_read_data", "esp_lcd_touch_get_data": "adp_get_data",
                                         "esp_lcd_touch_point_data_t": "adp_point_t", "esp_lcd_touch_handle_t": "adp_handle_t",
                                         "esp_lcd_panel_io_handle_t": "adp_io_t *", "esp_lcd_panel_io_t": "adp_io_t",
                                         "esp_err_t": "int"}[m[1]],
                              report[report.index("typedef enum {"):])
        adapter = (MUSE / "boards/muse_lcd_touch_read.h").read_text()
        code += re.sub(r"\b(esp_lcd_touch_read_data|esp_lcd_touch_get_data|esp_lcd_touch_point_data_t|"
                       r"esp_lcd_touch_handle_t|esp_err_t)\b",
                       lambda m: {"esp_lcd_touch_read_data": "adp_read_data", "esp_lcd_touch_get_data": "adp_get_data",
                                  "esp_lcd_touch_point_data_t": "adp_point_t", "esp_lcd_touch_handle_t": "adp_handle_t",
                                  "esp_err_t": "int"}[m[1]],
                       block(adapter, "#define MUSE_LCD_TOUCH_LOST_READS", "\n/* LVGL's read of a panel read through esp_lcd_touch on a board"))
        code += ADAPTER_READ
        call_src = (MUSE / "muse_call.c").read_text()
        poll_src = block(call_src, "static void poll_video_touch(void)\n{", "\n#endif\n}\n") + "\n#endif\n}\n"
        poll_src = re.sub(
            r"\b(poll_video_touch|s_touch|s_press|s_touch_t|call_phase|muse_video_drawing|lv_indev_get_read_cb|"
            r"press_down|press_move|press_up|muse_call_touch_lost|muse_state_poke|MUSE_CALL_NONE)\b",
            lambda m: {
                "poll_video_touch": "call_poll_video_touch",
                "s_touch": "call_touch_in",
                "s_press": "call_press",
                "s_touch_t": "call_touch_t",
                "call_phase": "call_video_phase",
                "muse_video_drawing": "call_video_drawing",
                "lv_indev_get_read_cb": "call_indev_get_read_cb",
                "press_down": "call_press_down",
                "press_move": "call_press_move",
                "press_up": "call_press_up",
                "muse_call_touch_lost": "call_touch_lost",
                "muse_state_poke": "call_state_poke",
                "MUSE_CALL_NONE": "0",
            }[m[1]],
            poll_src,
        )
        code += (
            "\n#ifndef CONFIG_MUSE_VIDEO\n#define CONFIG_MUSE_VIDEO 1\n#endif\n"
            "static lv_indev_t *call_touch_in;\n"
            "static lv_indev_read_cb_t call_touch_cb;\n"
            "static bool call_video_on, call_active;\n"
            "static struct { bool down; } call_press;\n"
            "static struct { int down; } call_touch_t;\n"
            "static int call_press_downs, call_press_ups, call_cancels, call_end_taps;\n"
            "static int call_video_phase(void) { return call_active ? 1 : 0; }\n"
            "static bool call_video_drawing(void) { return call_video_on; }\n"
            "static lv_indev_read_cb_t call_indev_get_read_cb(lv_indev_t *i) { (void)i; return call_touch_cb; }\n"
            "static void call_press_down(int x, int y, bool talk, bool lvgl) { (void)x; (void)y; (void)talk; (void)lvgl; call_press.down = true; call_touch_t.down = 1; call_press_downs++; }\n"
            "static void call_press_move(int x, int y) { (void)x; (void)y; }\n"
            "static void call_press_up(int x, int y) { (void)x; (void)y; if (call_press.down) { call_press.down = false; call_touch_t.down = 0; call_press_ups++; call_end_taps++; } }\n"
            "static void call_touch_lost(void) { call_press.down = false; call_touch_t.down = 0; call_cancels++; }\n"
            "static void call_state_poke(void) {}\n"
            + poll_src
        )
        code += "\n" + re.sub(r"\b(esp_lcd_touch_handle_t|esp_lcd_touch_point_data_t)\b",
                              lambda m: {"esp_lcd_touch_handle_t": "adp_handle_t",
                                         "esp_lcd_touch_point_data_t": "adp_point_t"}[m[1]],
                              adapter[adapter.index("/* LVGL's read of a panel read through esp_lcd_touch on a board"):])
        c6 = (MUSE / "boards/board_waveshare_c6_206.c").read_text()
        code += "\n" + re.sub(r"\b(esp_lcd_touch_handle_t|touch_read)\b",
                              lambda m: {"esp_lcd_touch_handle_t": "adp_handle_t", "touch_read": "c6_touch_read"}[m[1]],
                              block(c6, "/* LVGL's read of the BSP's touch panel",
                                    "\nstatic lv_display_t *display_start("))
        c2 = (MUSE / "boards/board_m5stack_core2.c").read_text()
        code += "\n#define C2_LCD_H_RES 320\n#define C2_LCD_V_RES 240\n"
        code += "static adp_handle_t c2_touch = &adp_panel;\n" + re.sub(
            r"\b(s_touch|s_touch_point|BSP_LCD_H_RES|BSP_LCD_V_RES|touch_read)\b",
            lambda m: {"s_touch": "c2_touch", "s_touch_point": "c2_point", "BSP_LCD_H_RES": "C2_LCD_H_RES",
                       "BSP_LCD_V_RES": "C2_LCD_V_RES", "touch_read": "c2_touch_read"}[m[1]],
            block(c2, "static lv_point_t s_touch_point;", "\nstatic lv_display_t *display_start("))
        box3 = (MUSE / "boards/board_espressif_box_3.c").read_text()
        code += "\n" + re.sub(r"\b(esp_lcd_touch_handle_t|s_touch|touch_read)\b",
                              lambda m: {"esp_lcd_touch_handle_t": "adp_handle_t", "s_touch": "box3_touch",
                                         "touch_read": "box3_touch_read"}[m[1]],
                              block(box3, "static esp_lcd_touch_handle_t s_touch;", "\n/* The steps of the BSP's"))
        pmu = (MUSE / "muse_pmu.c").read_text()
        s175 = (MUSE / "boards/board_waveshare_s3_175c.c").read_text()
        code += S175_FAKES + "\n".join(re.findall(r"^#define (?:REG_INTSTS2|PKEY_\w+)\b.*", pmu, re.M)) + "\n"
        code += re.sub(r"\b(rd|wr|s_dev)\b", lambda m: {"rd": "pmu_rd", "wr": "pmu_wr", "s_dev": "pmu_dev"}[m[1]],
                       block(pmu, "/* The pairing prompt's showing read before the last key read that left nothing",
                             "\nesp_err_t muse_pmu_read_power("))
        code += "\n#define PMU_KEY_EVERY 2\n" + re.sub(
            r"\b(s_boot|poll_buttons)\b", lambda m: {"s_boot": "s175_boot", "poll_buttons": "s175_poll"}[m[1]],
            block(s175, "#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175\nstatic unsigned poll_buttons(void)", "\n#else")
            .replace("#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175\n", "", 1))
        code += MULTI_KEY_FAKES
        for name, prefix, extra in (("board_vn_s3_183.c", "vn", ()), ("board_m5stack_sticks3.c", "sk3", ()),
                                    ("board_aipi.c", "aipi", ()), ("board_lilygo_t_embed_cc1101.c", "temb", ()),
                                    ("board_m5stack_stickc_plus2.c", "scp2", ("poll_power_button",))):
            b = (MUSE / "boards" / name).read_text()
            fns = "".join(block(b, "static unsigned %s(void)\n{" % f, "\n}\n") + "\n}\n" for f in extra + ("poll_buttons",))
            fns = re.sub(r"\b(s_\w+|poll_buttons|poll_power_button|PWR_HOLD_MS)\b", lambda m: prefix + "_" + m[1], fns)
            code += "\n".join("static muse_gpio_button_t %s_%s;" % (prefix, k)
                               for k in sorted(set(re.findall(r"muse_gpio_button_poll\(&%s_(s_\w+)\)" % prefix, fns)))) + "\n"
            if prefix == "temb":
                code += "static atomic_int temb_s_enc_steps;\n"
            if prefix == "scp2":
                code += "#define scp2_PWR_HOLD_MS 2000\nstatic bool scp2_s_pwr_waking;\nstatic TickType_t scp2_s_pwr_down_at;\n"
            code += fns
        code += TAP_CONFIRM_FAKES
        for name, prefix in (("board_lilygo_s3_amoled_175.c", "l175"), ("board_waveshare_s3_143.c", "a143"),
                             ("board_waveshare_s3_lcd128.c", "l128")):
            b = (MUSE / "boards" / name).read_text()
            fn = re.sub(r"\b(s_boot|s_touch_indev|poll_buttons)\b",
                        lambda m: {"s_boot": prefix + "_boot", "s_touch_indev": "tc_indev",
                                   "poll_buttons": prefix + "_poll"}[m[1]],
                        block(b, "static unsigned poll_buttons(void)", "\n}\n") + "\n}\n")
            if prefix + "_boot" in fn:
                code += "static muse_gpio_button_t %s_boot;\n" % prefix
            code += fn
        cp = (MUSE / "boards/board_m5stack_cardputer_adv.c").read_text()
        code += CARDPUTER_FAKES + re.sub(
            r"\b(s_talk|s_space|s_talk_down|key_read|key_write|gpio_get_level|KEY_IRQ|poll_buttons)\b",
            lambda m: {"s_talk": "cp_talk", "s_space": "cp_space", "s_talk_down": "cp_talk_down",
                       "key_read": "cp_key_read", "key_write": "cp_key_write", "gpio_get_level": "cp_level",
                       "KEY_IRQ": "CP_KEY_IRQ", "poll_buttons": "cp_poll"}[m[1]],
            block(cp, "/* The TCA8418's key event queue holds 10", "\nstatic esp_err_t power_off("))
        s216 = (MUSE / "boards/board_waveshare_s3_216.c").read_text()
        s216_names = {"s_key": "s216_key", "s_boot": "s216_boot", "poll_buttons": "s216_poll"}
        code += S216_FAKES + re.sub(r"\b(s_key|s_boot|poll_buttons)\b", lambda m: s216_names[m[1]],
                                    block(s216, "static unsigned poll_buttons(void)", "\nstatic void wait_buttons("))
        xiao = (MUSE / "boards/board_seeed_xiao_amoled.c").read_text()
        xiao_names = {"s_keys": "xa_keys", "s_key_stable": "xa_key_stable", "s_enter_up_seq": "xa_enter_up_seq",
                      "s_back_up_seq": "xa_back_up_seq", "exp_read": "xa_exp_read", "poll_buttons": "xa_poll",
                      "DEBOUNCE_SAMPLES": "XA_DEBOUNCE_SAMPLES"}
        code += XIAO_KEY_FAKES + "\n".join(
            re.findall(r"^#define (?:EXP_KEY_ENTER|EXP_KEY_BACK|EXP_KEYS|DEBOUNCE_SAMPLES)\b.*", xiao, re.M)).replace(
            "DEBOUNCE_SAMPLES", "XA_DEBOUNCE_SAMPLES") + "\n"
        code += re.sub(r"\b(" + "|".join(xiao_names) + r")\b", lambda m: xiao_names[m[1]],
                       block(xiao, "static unsigned poll_buttons(void)", "\n/*\n * Display paused"))
        # Its touch, read by the board itself: the 2.16's CST9220 (xa9, turned 90 degrees) and the 2.05's CST820
        # (xa8, turned 180), each its own copy of the board's reads.
        code += XIAO_TOUCH_FAKES
        xa_touch = (block(xiao, "#if TP_CST9220\n#define TP_ADDR", "\n/* PCA9535") + "\n"
                    + block(xiao, "static esp_err_t tp_write(", "\n/* The expander's INT") + "\n"
                    + block(xiao, "/* Reads in a row that fail", "\nstatic lv_display_t *display_start("))
        for v, cst9220, res, rotation in (("xa9", 1, (480, 480), 90), ("xa8", 0, (368, 448), 180)):
            names = {"s_tp": "s_%s_tp" % v, "tp_write": v + "_write", "tp_read_reg": v + "_read_reg",
                     "tp_reset": v + "_reset", "tp_sleep": v + "_sleep", "tp_point": v + "_point",
                     "tp_read": v + "_touch_read", "s_tp_awake_due": "s_%s_awake_due" % v, "exp_set": "xa_exp_set",
                     "EXP_TP_RST": "XA_EXP_TP_RST"}
            text = re.sub(r"\b(" + "|".join(names) + r")\b", lambda m: names[m[1]], xa_touch)
            p = v.upper() + "_"
            text = re.sub(r"\b(TP_\w+|LCD_H_RES|LCD_V_RES|LCD_ROTATION)\b", lambda m: p + m[1], text)
            code += ("\n#define %sTP_CST9220 %d\n#define %sLCD_H_RES %d\n#define %sLCD_V_RES %d\n"
                     "#define %sLCD_ROTATION %d\n" % (p, cst9220, p, res[0], p, res[1], p, rotation)) + text + "\n"
        jc = (MUSE / "boards/board_guition_jc3248w535.c").read_text()
        jc_names = {"s_tp": "s_jc_tp", "LCD_W": "JC_LCD_W", "LCD_H": "JC_LCD_H", "TOUCH_GAP_US": "JC_GAP_US",
                    "touch_read": "jc_touch_read"}
        code += "\n" + re.sub(r"\b(" + "|".join(jc_names) + r")\b", lambda m: jc_names[m[1]], "\n".join(
            re.findall(r"^#define (?:LCD_W|LCD_H)\b.*", jc, re.M)) + "\n" + block(
            jc, "#define TOUCH_GAP_US", "\nstatic uint32_t tick_ms("))
        l35 = (MUSE / "boards/board_waveshare_s3_lcd_35.c").read_text()
        l35_names = {"s_touch_dev": "s_l35_dev", "LCD_H_RES": "L35_H_RES", "LCD_V_RES": "L35_V_RES",
                     "TOUCH_REG_TD_STATUS": "L35_REG_TD_STATUS", "TOUCH_REG_P1": "L35_REG_P1",
                     "TOUCH_LOST_READS": "L35_LOST_READS", "touch_read_regs": "l35_read_regs",
                     "touch_read_cb": "l35_touch_read"}
        code += "\n" + re.sub(r"\b(" + "|".join(l35_names) + r")\b", lambda m: l35_names[m[1]], "\n".join(
            re.findall(r"^#define (?:LCD_H_RES|LCD_V_RES|TOUCH_REG_TD_STATUS|TOUCH_REG_P1)\b.*", l35, re.M)) + "\n"
            + block(l35, "static esp_err_t touch_read_regs(", "\nstatic lv_display_t *display_start("))
        l7 = (MUSE / "boards/board_waveshare_s3_lcd7.c").read_text()
        l7_names = {"s_touch": "s_l7_touch", "LCD_W": "L7_LCD_W", "LCD_H": "L7_LCD_H", "TOUCH_LOST_READS": "L7_LOST_READS",
                    "touch_read": "l7_touch_read",
                    "esp_lcd_touch_read_data": "adp_read_data", "esp_lcd_touch_get_data": "adp_get_data",
                    "esp_lcd_touch_point_data_t": "adp_point_t"}
        code += "\n" + re.sub(r"\b(" + "|".join(l7_names) + r")\b", lambda m: l7_names[m[1]], "\n".join(
            re.findall(r"^#define (?:LCD_W|LCD_H)\b.*", l7, re.M))
            + '\nstatic adp_handle_t s_touch = &adp_panel;\n'
            + block(l7, "/* Reads in a row that fail before a held press ends", "\nstatic esp_err_t display_init("))
        sticky = (MUSE / "boards/board_reterminal_sticky.c").read_text()
        eink = (MUSE / "eink/muse_eink_ui.cpp").read_text()   # its reads in a row with no reading that end a press
        code += "\n".join(re.findall(r"^#define TOUCH_LOST_READS\b.*", eink, re.M)).replace(
            "TOUCH_LOST_READS", "EINK_LOST_READS") + "\n"
        sticky_names = {"s_touch": "s_sticky_touch", "SCREEN_W": "STICKY_W", "SCREEN_H": "STICKY_H",
                        "touch_read": "sticky_touch_read", "esp_lcd_touch_point_data_t": "adp_point_t"}
        code += "\n" + re.sub(r"\b(" + "|".join(sticky_names) + r")\b", lambda m: sticky_names[m[1]], "\n".join(
            re.findall(r"^#define (?:SCREEN_W|SCREEN_H)\b.*", sticky, re.M))
            + "\nstatic adp_handle_t s_touch = &adp_panel;\n"
            + block(sticky, "/* The digitizer counts rows from the bottom. */", "\n#if CONFIG_MUSE_STICKY_SD"))
        passport = (MUSE / "boards/board_ai_passport.c").read_text()
        code += AI_PASSPORT_FAKES
        code += "\n".join(re.findall(r"^#define BTN_(?:UP_MAX_MV|DOWN_MAX_MV|OK_MAX_MV|STABLE)\b.*", passport, re.M))
        code += "\n" + block(passport, "typedef enum { KEY_NONE", "\n")
        code += "\nstatic btn_key_t s_key, s_key_seen;\nstatic uint8_t s_key_count;\nstatic uint8_t s_keys_lost;\n"
        code += block(passport, "static btn_key_t key_at(int mv)", "\nstatic btn_key_t read_key(void)")
        code += block(passport, "static unsigned key_edges(", "\nstatic esp_err_t gauge_read(").replace(
            "static unsigned poll_buttons(void)", "static unsigned passport_poll(void)", 1)
        code += "\n#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2\n" + VOCAT_TOUCH_FAKES
        code += block(echoear, "/* A read that works with no finger", "#else\n#define TOUCH_REG_NO_AUTO_SLEEP")
        code += block(echoear, "static void touch_read(lv_indev_t", "static unsigned poll_buttons(").replace(
            "static void touch_read(", "static void vocat_touch_read(", 1) + "\n#endif\n#undef muse_lcd_touch_fetch\n"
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
        (out / "epaper_link.c").write_text(
            cover[:cover.index(COVER_CASES)] + PRESS_BITS
            + block(source, "static atomic_uint s_touch_talk_events;", "\n/* The console's key=:")
            + EPAPER_LINK)
        (out / "eink_face.inc").write_text(block(eink, "static const char *const MODE_NAMES", "/* ─── The face ─"))
        (out / "eink_touch.inc").write_text("\n".join(re.findall(r"^#define SWIPE_PX\b.*", eink, re.M)) + "\n"
                                            + block(eink, "struct TouchEvent {", "static void touch_task("))
        (out / "eink_whole_refresh.inc").write_text(
            block(eink, "/* A refresh that redraws the whole panel", "/* An image in four grays"))
        (out / "eink_loop.inc").write_text(block(eink, "static void ui_task(void *arg)", "/* The read layout's page"))
        (out / "epaper.cpp").write_text(EPAPER_HARNESS)
        cls.ui_start = block(eink, 'extern "C" esp_err_t muse_ui_start(void)', "\n}\n")
        subprocess.run([*cls.cc, *flags, "-Wno-unused-variable", "-c", str(out / "epaper_link.c"),
                        "-o", str(out / "epaper_link.o")], check=True)
        cxx = shlex.split(os.environ.get("CXX", "c++"))
        subprocess.run([*cxx, "-std=c++20", *flags[1:], "-I", str(out), "-I", str(MUSE / "eink"),
                        str(out / "epaper.cpp"), str(out / "epaper_link.o"), "-o", str(out / "epaper")], check=True)
        (out / "inc").mkdir()
        for name in ("driver/gpio.h", "freertos/FreeRTOS.h", "freertos/semphr.h", "freertos/task.h", "esp_log.h",
                     "esp_timer.h",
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

    def test_a_press_counts_from_its_debounced_edge(self):
        self.run_case("debouncing")

    def test_a_press_before_the_prompt_reported_after_a_stall(self):
        self.run_case("stalled")

    def test_a_note_held_through_the_prompt_then_a_press_confirms(self):
        self.run_case("quick")

    def test_press_after_the_prompt_confirms(self):
        self.run_case("after")

    def test_a_press_under_way_when_another_prompt_replaces_it_confirms_only_the_new_one(self):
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

    def test_a_takeover_between_a_press_check_and_link_confirms_nothing(self):
        self.run_case("racing", "cover")

    def test_a_press_while_muse_is_off_its_prompt_confirms_nothing(self):
        self.run_case("off_the_prompt", "cover")

    def test_armed_with_the_key_up_one_press_confirms(self):
        self.run_case("no_lockout")

    def test_armed_while_the_input_task_is_busy_one_press_confirms(self):
        self.run_case("busy")

    def test_two_showings_arming_at_once_still_take_one_fresh_press(self):
        self.run_case("armings_at_once")

    def test_xiao_amoled_failed_reads_and_corrupt_frames_are_no_lift(self):
        self.run_case("xiao_amoled_touch")

    def test_xiao_amoled_cst9220_finger_down_in_its_second_record_is_no_lift(self):
        self.run_case("xiao_amoled_second_record")

    def test_xiao_amoled_cst820_keep_awake_goes_out_after_a_read_that_works(self):
        self.run_case("xiao_amoled_keep_awake")

    def test_a_cached_lift_counts_only_from_the_poll_that_read_it(self):
        self.run_case("cached_touch")

    def test_a_bench_press_never_resets_a_held_fingers_order(self):
        self.run_case("scripted_touch")

    def test_epaper_arms_the_prompt_once_its_frame_is_presented(self):
        # Before its first frame, or during the refresh that shows it, a tap confirms nothing; so does one while the
        # passkey has replaced it on the card. The e-paper UI registers as the screen that draws it.
        self.run_case("first_frame", "epaper")
        self.run_case("passkey", "epaper")
        # A finger down as the prompt arms (the read then sees it), first read by touch_task after, confirms nothing;
        # the next tap does.
        self.run_case("pressed_before", "epaper")
        # The panel read as the prompt arms: with no other read before the tap, one tap confirms.
        self.run_case("no_read_till_the_tap", "epaper")
        # A read under way as it arms: armed at touch_task's next read, and the first tap after confirms.
        self.run_case("read_under_way", "epaper")
        # A board that settles its pixels over several presents arms it once they're drawn.
        self.run_case("settling", "epaper")
        self.run_case("settled", "epaper")
        self.assertIn("muse_link_set_prompt_ui();", self.ui_start)

    def test_epaper_tap_confirms_at_its_release_not_its_touch_down(self):
        self.run_case("at_release", "epaper")

    def test_epaper_prompt_a_back_swipe_dismisses_and_a_lost_press_does_nothing(self):
        self.run_case("prompt_gestures", "epaper")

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

    def test_echoear_and_xiao_a_finger_held_off_the_panel_ends_as_lost(self):
        self.run_case("off_panel_lost")
        self.run_case("off_panel_lost", "vocat")

    def test_adapter_touch_not_read_is_no_lift_and_no_release(self):
        self.run_case("adapter_touch")

    def test_adapter_touch_failed_read_then_no_irq_lift_keeps_both_clicks(self):
        self.run_case("adapter_touch_fail_no_irq_lift")

    def test_paused_lvgl_call_poll_cancels_lost_press_without_tapping(self):
        self.run_case("call_video_poll_lost")

    def test_paused_lvgl_call_poll_preserves_loss_from_interleaved_touch_poll(self):
        self.run_case("call_video_poll_interleaved")

    def test_esp_lvgl_port_touch_not_read_is_no_lift_and_no_release(self):
        self.run_case("port_touch")

    def test_core2_touch_strip_is_no_lift(self):
        self.run_case("core2_touch")

    def test_guition_and_lcd349_nothing_new_before_the_first_report_is_no_panel_read_up(self):
        for case in ("jc_first_held", "jc_first_up", "lcd349_first_held", "lcd349_first_up"):
            with self.subTest(case):
                self.run_case(case)

    def test_box3_a_finger_its_tt21100_reported_at_init_is_no_panel_read_up(self):
        self.run_case("box3_init_finger")
        self.run_case("box3_init_up")

    def test_a_touch_read_with_no_new_report_changes_nothing_and_a_corrupt_frame_is_a_failed_read(self):
        self.run_case("touch_reports")

    def test_a_touch_frame_with_an_impossible_point_count_is_a_failed_read(self):
        self.run_case("corrupt_frames")

    def test_s3_175_boot_press_counts_from_boot_not_from_pwr_read_in_the_same_poll(self):
        self.run_case("s175_keys")

    def test_gpio_key_boards_count_each_press_from_its_own_key(self):
        self.run_case("multi_keys")

    def test_an_escape_queued_before_the_prompt_showed_dismisses_nothing(self):
        self.run_case("escape_unseen")

    def test_a_fresh_press_of_a_second_talk_control_confirms_past_a_held_one(self):
        self.run_case("talk_handoff")

    def test_cardputer_go_and_space_pressed_in_one_poll_count_from_their_own_keys(self):
        self.run_case("cp_go_space")

    def test_a_key_still_debouncing_holds_back_no_other_keys_press(self):
        self.run_case("settling_key")

    def test_xiao_amoled_keys_count_from_their_own_last_debounced_up_read(self):
        self.run_case("xiao_keys")
        self.run_case("xiao_key_failed_read")

    def test_lilygo_175_s3_143_and_lcd128_a_touch_on_confirm_is_never_a_talk_press(self):
        self.run_case("tap_confirm_boards")

    def test_guition_gesture_frame_is_no_lift_and_a_failed_read_no_release(self):
        self.run_case("jc_touch")

    def test_guition_nothing_new_keeps_the_last_report_until_the_gap_and_a_lifted_record_is_the_lift(self):
        self.run_case("jc_reports")

    def test_a_point_count_the_controller_cant_send_is_a_failed_read_not_a_finger(self):
        self.run_case("impossible_counts")

    def test_spd2010_cache_after_failed_polls_the_first_empty_poll_is_no_lift(self):
        self.run_case("cache_failed_idle")

    def test_spd2010_cache_after_a_stall_the_first_empty_poll_is_no_lift(self):
        self.run_case("cache_stall_idle")

    def test_guition_a_gesture_frame_after_a_lost_press_is_no_lift(self):
        self.run_case("jc_lost_gesture")

    def test_a_corrupt_frames_points_left_in_the_ft5x06_driver_are_no_touch_on_the_next_read(self):
        self.run_case("ft_dropped_points")

    def test_sticky_nothing_new_since_a_failed_read_is_not_read_up_under_the_prompt(self):
        self.run_case("sticky_unsure")

    def test_gt911_nothing_new_after_a_failed_read_is_no_reading_so_a_held_press_ends(self):
        self.run_case("sticky_same_after_failure")

    def test_s3_216_pwr_click_between_pmu_reads_is_a_tap(self):
        self.run_case("s216_click")

    def test_s3_216_key3_and_pwr_edges_in_one_poll_leave_no_turn_down_and_count_from_their_own_keys(self):
        self.run_case("s216_one_poll")

    def test_s3_216_pwr_release_press_release_between_reads_leaves_no_turn_open(self):
        self.run_case("s216_pwr_rpr")

    def test_cardputer_and_s3_216_the_second_keys_release_ends_the_turn_it_took(self):
        self.run_case("second_key_release")

    def test_s3_lcd7_touch_not_read_is_no_release_and_a_dead_bus_ends_it_as_lost(self):
        self.run_case("l7_touch")

    def test_opengnd_touch_report_not_read_is_no_lift(self):
        self.run_case("opengnd_touch")

    def test_ai_passport_ladder_not_read_is_no_key_up_yet_a_dead_adc_ends_the_press(self):
        self.run_case("passport_keys")

    def test_ai_passport_key_hidden_under_a_lower_one_is_not_read_up(self):
        self.run_case("passport_masked")

    def test_ai_passport_a_second_adc_outage_keeps_the_first_lost_press(self):
        self.run_case("passport_second_outage")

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


BLE_CLICK_HARNESS = r'''
#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "fakes.h"
#include "stack_monitor.h"
static int64_t clock_us, end_us, down_from_us, down_to_us, armed_at_us, read_at_us = -1;
static jmp_buf done;
int64_t esp_timer_get_time(void) { return clock_us; }
int gpio_get_level(int gpio) { (void)gpio; return clock_us >= down_from_us && clock_us < down_to_us ? 0 : 1; }
/* Link's prompt armings, counted (link_pairing.c s_confirm_seq): 0, then 1 once it arms. */
uint32_t link_pairing_confirm_seq(void) { return clock_us >= armed_at_us; }
void link_pairing_button_read(uint32_t seq) { (void)seq; }
void link_pairing_set_arm_hook(bool (*hook)(void)) { (void)hook; }
void stack_monitor_poll(stack_monitor_t *s) { (void)s; }
void mg_ble_press(uint8_t src) { (void)src; }
bool button_read_now(void);
/* The wait between reads: Link arms in it, on its own task, and its arming reads the button (button_read_now). */
uint32_t ulTaskNotifyTake(int clear, int ticks) {
    (void)clear;
    int64_t to = clock_us + (int64_t)ticks * 1000;
    if (armed_at_us > clock_us && armed_at_us <= to && read_at_us != armed_at_us) {
        clock_us = read_at_us = armed_at_us;
        (void)button_read_now();
    }
    clock_us = to;
    if (clock_us >= end_us) longjmp(done, 1);
    return 0;
}
#include "button.c"
/* link_pairing_confirm_active_session(): confirms only a press seen up under the arming now in force. */
static bool link_confirms(uint32_t up_seq) { return clock_us >= armed_at_us && up_seq == link_pairing_confirm_seq(); }
static int claims, shorts, confirms;
static int64_t short_at_us;
/* app.c on_button_confirm(): no prompt shows yet -> false (the press goes on as a click); one shows -> it takes the
 * press at its down edge and confirms by its up evidence. */
static bool on_claim(uint32_t up_seq) {
    claims++;
    if (clock_us < armed_at_us) return false;
    confirms += link_confirms(up_seq);
    return true;
}
/* app.c on_button_short_press(): link_pairing_confirm_active_session(button_press_up_seq()). */
static void on_short(void) { shorts++; short_at_us = clock_us; confirms += link_confirms(button_press_up_seq()); }
static void on_other(void) { assert(0); }
static void run(int64_t from, int64_t to, int64_t armed, int64_t end) {
    claims = shorts = confirms = 0; short_at_us = -1; read_at_us = -1; s_press_up_seq = 0; s_up_seq = 0;
    down_from_us = from * 1000; down_to_us = to * 1000; armed_at_us = armed * 1000; clock_us = 0; end_us = end * 1000;
    if (!setjmp(done)) button_task(NULL);
}
int main(void) {
    static int lock;
    s_task = &lock; s_read_lock = &lock;   /* button_init's */
    s_short_press_cb = on_short; s_double_press_cb = on_other; s_long_press_cb = on_other;
    button_set_confirm(on_claim);
    /* #644: a click made and released before the prompt arms at 300 ms; its short press is reported ~400 ms after
     * the release, after the arming: Link refuses it. */
    run(100, 200, 300, 1500);
    assert(claims == 1 && shorts == 1 && short_at_us > 300 * 1000);
    assert(button_press_up_seq() == 0 && confirms == 0);
    /* Released just before the arming (the last poll before it reads the button up). */
    run(110, 260, 290, 1500);
    assert(claims == 1 && shorts == 1 && short_at_us > 290 * 1000 && confirms == 0);
    /* Armed while the click is down (press before, release after): neither the down-edge claim nor the click. */
    run(210, 380, 300, 1500);
    assert(claims == 1 && shorts == 1 && confirms == 0);
    /* Control: a click made after the arming is the prompt's at its down edge, and confirms. */
    run(1010, 1150, 300, 2500);
    assert(claims == 1 && shorts == 0 && confirms == 1);
    puts("ok");
    return 0;
}
'''


class AClickBeforeThePromptConfirmsNothingOnAScreenlessGadget(unittest.TestCase):
    """A screenless BLE gadget reports a single click DOUBLE_CLICK_MS after its release, so a click made before Link's
    prompt arms reaches on_button_short_press() after the arming (the down-edge claim declined it: no prompt showed
    then). It carries where the button was last seen up, before the arming, so it confirms nothing."""

    def test_a_click_reported_after_the_arming(self):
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
            (out / "h.c").write_text(BLE_CLICK_HARNESS)
            r = subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                                "-Wno-unused-parameter", "-g", *sanitizer_flags(),
                                "-I", str(inc), "-I", str(ROOT / "main"),
                                "-I", str(ROOT / "components/muse_gadget_ble/include"), str(out / "h.c"),
                                "-o", str(out / "h")], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = subprocess.run([str(out / "h")], capture_output=True, text=True, timeout=60)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertEqual(r.stdout.strip(), "ok")


if __name__ == "__main__":
    unittest.main()
