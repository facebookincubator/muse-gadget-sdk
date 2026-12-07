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
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define MUSE_BTN_TALK_PRESS 1u
#define MUSE_BTN_TALK_RELEASE 2u
#define MUSE_BTN_TALK_HELD (1u << 17)
typedef int gpio_num_t;
typedef struct { gpio_num_t gpio; bool active_high; bool pressed; uint8_t stable; } muse_gpio_button_t;
static int64_t clock_us;
static int level;                       /* the button's pin */
static int gpio_get_level(gpio_num_t gpio) { (void)gpio; return level; }
static int64_t esp_timer_get_time(void) { return clock_us; }
static bool muse_state_asleep(void) { return false; }
static void muse_state_set_asleep(bool on) { (void)on; }
static void muse_state_poke(void) {}
static bool muse_menu_is_open(void) { return false; }
static void muse_menu_key(int key) { (void)key; }
static void set_asleep(bool on, const char *why) { (void)on; (void)why; }
enum { MUSE_MENU_SELECT, MUSE_PTT_DOWN, MUSE_PTT_UP };
static int downs, ups;
static void post(int type, bool wake) { (void)wake; downs += type == MUSE_PTT_DOWN; ups += type == MUSE_PTT_UP; }
static int fake_mic(void) { return 0; }
static struct {
    int (*audio_init)(void), (*mic_init)(void);
    bool keyboard, touch;
    const char *talk_button;
    bool pairing_on_screen, app_touch_exit;
} board = {
    .mic_init = fake_mic, .talk_button = "boot" }, *muse_board = &board;
static bool s_talk_down;
static int64_t s_talk_released_us;
#define MUSE_PASS_WHY_TALK 2
static bool muse_passcode_locked_at_press(void) { return false; }   /* test_muse_passcode covers the lock */
static void muse_passcode_request_keypad(int why) { (void)why; }

/* Link on a gadget build: a pairing waiting for its press (confirm_required), its prompt armed: one press
 * confirms, whenever it began (app_confirm_pairing_press(), link_pairing_confirm_active_session()). On a set-up
 * gadget outside setup mode the talk key's press only dismisses it (test_link_gadget_setup runs app.c's). */
static bool pending, armed, set_up, setup_mode;
static int confirms, dismisses;
static bool link_press(int64_t pressed_after_us, bool talk_key) {
    (void)pressed_after_us;
    if (!pending) return false;
    if (talk_key && set_up && !setup_mode) { dismisses++; pending = armed = false; return true; }
    if (armed) { confirms++; pending = armed = false; }
    return true;
}
static void link_dismiss(void) { dismisses++; pending = armed = false; }   /* Not now */
static void muse_state_set_caption(const char *fmt, ...) { (void)fmt; }
typedef struct {
    bool (*talk_press)(int64_t pressed_after_us, bool talk_key);
    void (*confirm_dismiss)(void);
} muse_link_ops_t;
static const muse_link_ops_t ops = { .talk_press = link_press, .confirm_dismiss = link_dismiss }, *s_ops = &ops;
enum { MUSE_LINK_CONFIRM = 3 };
static int muse_link_state(void) { return pending ? MUSE_LINK_CONFIRM : 0; }
/* The prompt's showings (muse_link.c's, bumped as each prompt arms: at its first showing on a screen), whether the
 * one up is armed, and where the talk press being handled went down (muse_input.c's input task: a key's at its
 * edge, a touch's at its touch-down). */
static unsigned prompt_seq;
static bool prompt_armed;
uint32_t muse_link_prompt_seq(void);
uint32_t muse_link_prompt_seq(void) { return prompt_seq; }
bool muse_link_prompt_armed(void);
bool muse_link_prompt_armed(void) { return prompt_armed; }
static uint32_t s_down_seq;
static const char *TAG = "muse_link";
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGD(tag, ...) ((void)(tag))
/* Link's prompt comes (the state becomes MUSE_LINK_CONFIRM), then its first frame on the screen arms it. */
static void prompt_up(void) { pending = armed = true; prompt_armed = false; }
static void prompt_shows(void) { prompt_seq++; prompt_armed = true; }
static void prompt(int64_t ms) { (void)ms; prompt_up(); prompt_shows(); }
/* A touch whose down was seen at `seq`, reported now as `ev`. */
static void talk_button(unsigned ev);
static void touch(unsigned ev, unsigned seq) { s_down_seq = seq; talk_button(ev); }
bool muse_link_confirm_press(int64_t released_us, uint32_t down_seq);
bool muse_link_talk_press(void);
bool muse_link_confirm_key_press(void);
bool muse_link_bench_confirm(void);
bool muse_link_confirm_dismiss(void);
'''

MUSE_CASES = r'''
static muse_gpio_button_t btn = { .gpio = 0, .active_high = false, .pressed = false };
/* The input task's 10 ms poll, from `from` to `to` ms. */
static void run(int64_t from, int64_t to) {
    for (int64_t ms = from; ms < to; ms += 10) {
        clock_us = ms * 1000;
        unsigned ev = muse_gpio_button_poll(&btn);
        s_down_seq = muse_link_prompt_seq();   /* a key's press went down at its (debounced) edge */
        if (ev) talk_button(ev);
    }
}
static void reset(void) {
    memset(&btn, 0, sizeof(btn)); level = 1; board.touch = false;
    s_talk_down = false; s_talk_released_us = 0;
    pending = armed = set_up = setup_mode = false; confirms = downs = ups = dismisses = 0;
    run(0, 50); talk_button(MUSE_BTN_TALK_RELEASE);   /* clear talk_input's swallow */
    s_talk_released_us = 0;
}

/* Pressed just before the prompt: debouncing reports the press after the
 * prompt was armed, and that one press confirms (no edge check). */
static void pressed_before_the_prompt(void) {
    reset();
    run(50, 1000);
    level = 0;                 /* the press starts */
    run(1000, 1010);           /* one sample in */
    prompt(1005);
    run(1010, 1500);           /* its edge lands at 1020 ms, after the prompt */
    assert(confirms == 1 && !pending && !downs);
    level = 1; run(1500, 1600);
    assert(!ups && !s_talk_down);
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

/* The usual case: the prompt, then a press. */
static void press_after_the_prompt(void) {
    reset();
    prompt(1000);
    run(50, 1400);
    level = 0; run(1400, 1500);
    assert(confirms == 1 && !downs);
    level = 1; run(1500, 1600);
    assert(!ups && !s_talk_down);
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

/* A press under way when another phone's prompt replaces the first confirms
 * the one that's up when it lands. */
static void replaced_prompt(void) {
    reset();
    prompt(1000);
    run(50, 1400);
    level = 0; run(1400, 1410);
    prompt(1415);              /* another phone, mid-debounce */
    run(1410, 1600);
    assert(confirms == 1 && !pending);
}

/* A finger held on the face, reported once the hold passes 500 ms
 * (MUSE_BTN_TALK_HELD): down before the prompt showed, it confirms nothing
 * and never talks; down after, it's one press and confirms. */
static void held_face(void) {
    reset();
    unsigned down = prompt_seq;   /* the finger went down at 1000 ms */
    prompt(1100);
    clock_us = 1500 * 1000; touch(MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_HELD, down);
    assert(!confirms && pending && !downs);
    clock_us = 2000 * 1000; touch(MUSE_BTN_TALK_RELEASE, down);
    assert(!ups && pending);
    down = prompt_seq;            /* down again at 2100 ms, the prompt up */
    clock_us = 2600 * 1000; touch(MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_HELD, down);
    assert(confirms == 1 && !pending && !downs);
    clock_us = 3000 * 1000; touch(MUSE_BTN_TALK_RELEASE, down);
    assert(!ups);
}

/* A touch's talk press that went down before the prompt showed but reaches
 * the input task after it (its events are drained a poll later): it confirms
 * nothing and never talks; a key pressed once the prompt is up still does. */
static void drained_touch(void) {
    reset();
    unsigned down = prompt_seq;
    prompt(1000);
    clock_us = 1010 * 1000; touch(MUSE_BTN_TALK_PRESS, down);
    assert(!confirms && pending && !downs);
    clock_us = 1200 * 1000; touch(MUSE_BTN_TALK_RELEASE, down);
    assert(!ups && pending);
    run(1200, 1400);
    level = 0; run(1400, 1500);
    assert(confirms == 1 && !pending && !downs);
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
    unsigned down = prompt_seq;      /* a touch down before the first frame */
    prompt_shows();
    clock_us = 1010 * 1000; touch(MUSE_BTN_TALK_PRESS, down);
    clock_us = 1200 * 1000; touch(MUSE_BTN_TALK_RELEASE, down);
    assert(!confirms && pending && !downs && !ups);
    clock_us = 1300 * 1000; touch(MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE, prompt_seq);
    assert(confirms == 1 && !pending && !downs && !ups);

    reset();
    set_up = true;                   /* a re-setup's confirm key (the second key, the Confirm disc) */
    prompt_up();
    clock_us = 1010 * 1000; assert(muse_link_confirm_key_press() && !confirms && pending);
    prompt_shows();
    clock_us = 1300 * 1000; assert(muse_link_confirm_key_press() && confirms == 1 && !dismisses);
}

/* Screen confirmation: touch taps report press and release together
 * (muse_input_touch_talk()), and the prompt's Confirm calls
 * muse_link_confirm_key_press(). One tap confirms, however soon after the
 * prompt, a first setup or a re-setup. */
static void screen_taps(void) {
    reset();
    prompt(1000);
    clock_us = 1010 * 1000; touch(MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE, prompt_seq);
    assert(confirms == 1 && !downs && !ups);

    reset();
    set_up = true;   /* a re-setup: the Confirm tap (a confirm key) confirms it */
    prompt(1000);
    clock_us = 1010 * 1000; assert(muse_link_confirm_key_press() && confirms == 1 && !dismisses);
    assert(!muse_link_confirm_key_press());   /* nothing waits: the press is the board's */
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
    assert(muse_link_confirm_key_press() && confirms == 1 && !dismisses);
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

/* A touch board, first setup: the talk key's press confirms too; the back
 * gesture (muse_ui.c's swipe, Escape) ends the prompt: Not now. */
static void dismiss_on_a_touch_board(void) {
    reset();
    board.touch = true;
    prompt(1000);
    clock_us = 1300 * 1000;
    assert(muse_link_confirm_dismiss() && dismisses == 1 && !pending && !confirms);
    assert(!muse_link_confirm_dismiss());   /* no prompt up: nothing */
    prompt(2000);
    run(50, 1400);
    level = 0; run(1400, 1500);
    assert(confirms == 1 && dismisses == 1);
}

#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
static unsigned sample_pads(bool front, bool rear) {
    s_controller_down = (front ? MUSE_PAD_FRONT : 0) | (rear ? MUSE_PAD_REAR : 0);
    poll_head_pads();
    clock_us += 60000;
    poll_head_pads();
    return poll_head_pads();
}

static unsigned sample_boot(int pin_level) {
    level = pin_level;
    unsigned events = 0;
    for (int i = 0; i < DEBOUNCE_SAMPLES; i++) events |= poll_buttons();
    return events;
}

static void vocat_pads(void) {
    reset();
    board.pairing_on_screen = board.app_touch_exit = true;

    /* Hold the front pad to talk, and release it to send. The rear pad does neither. */
    unsigned talk = head_pads_input(sample_pads(true, false));
    assert(talk == MUSE_BTN_TALK_PRESS);
    talk_button(talk);
    assert(downs == 1 && s_talk_down && !ups);
    talk = head_pads_input(sample_pads(true, true));
    assert(talk == 0 && downs == 1 && s_talk_down);
    talk = head_pads_input(sample_pads(false, true));
    assert(talk == MUSE_BTN_TALK_RELEASE);
    talk_button(talk);
    assert(ups == 1 && !s_talk_down);
    talk = head_pads_input(sample_pads(false, false));
    assert(talk == 0 && ups == 1 && downs == 1 && !s_talk_down);

    /* A pad press during pairing is the screen microphone: it does not confirm. */
    reset();
    prompt(1000);
    talk = head_pads_input(sample_pads(true, false));
    assert(talk == MUSE_BTN_TALK_PRESS);
    talk_button(talk);
    talk = head_pads_input(sample_pads(false, true));
    talk_button(talk);
    talk = head_pads_input(sample_pads(false, false));
    talk_button(talk);
    assert(pending && !confirms && !downs && !ups);
    assert(sample_boot(0) == 0 && pending && !confirms); /* recessed BOOT */
    assert(muse_link_confirm_key_press() && confirms == 1);
    assert(sample_boot(1) == 0);
}

/* With no head_pads subscriber the default input route delivers both PTT edges. */
static void vocat_pad_default_talk(void) {
    reset();
    board.app_touch_exit = true;
    unsigned talk = head_pads_input(sample_pads(true, false));
    assert(talk == MUSE_BTN_TALK_PRESS && pad_event_count == 0 && !downs && !ups);
    talk_button(talk);
    assert(downs == 1);
    talk_button(head_pads_input(sample_pads(false, false)));
    assert(ups == 1);
}

/* Edges closer than the debounce window, forever: one poll still returns. */
static void vocat_pad_chatter(void) {
    reset();
    chatter_on = 1;
    chatter_sample = (pad_sample_t){clock_us, MUSE_PAD_FRONT};
    (void)poll_head_pads();
    chatter_on = 0;
}

static void vocat_pad_app_events(void) {
    reset();
    board.app_touch_exit = true;
    assert(head_pads_start(NULL, 0) == 0);
    assert(head_pads_input(sample_pads(true, false)) == 0);
    assert(head_pads_input(sample_pads(true, true)) == 0);
    assert(head_pads_input(sample_pads(false, true)) == 0);
    assert(head_pads_input(sample_pads(false, false)) == 0);
    assert(pad_event_count == 4 && !downs && !ups);
    assert(!strcmp(pad_events[0], "front_press"));
    assert(!strcmp(pad_events[1], "rear_press"));
    assert(!strcmp(pad_events[2], "front_release"));
    assert(!strcmp(pad_events[3], "rear_release"));

    head_pads_stop(NULL);
    unsigned press = MUSE_BTN_TALK_PRESS, release = MUSE_BTN_TALK_RELEASE;
    assert(pad_and_screen_talk(0, press) == press);
    assert(pad_and_screen_talk(press, release) == 0);
    assert(pad_and_screen_talk(release, 0) == release);
    assert(head_pads_input(sample_pads(true, false)) == press);
    assert(head_pads_start(NULL, 0) == 0);
    assert(head_pads_input(sample_pads(false, false)) == release);
    assert(pad_event_count == 4);

    /* A complete tap during an input-task delay still produces both edges. */
    samples[0] = (pad_sample_t){clock_us, MUSE_PAD_FRONT};
    samples[1] = (pad_sample_t){clock_us + 20000, 0};
    n_samples = 2;
    clock_us += 100000;
    assert(poll_head_pads() == MUSE_PAD_FRONT);
    assert(poll_head_pads() == 0);

    /* A delayed interrupt can name the next scanned channel. Its snapshot
     * still describes both pads. Duplicate callbacks add no change. */
    next_sample = n_samples = 0;
    touch_active_event_data_t event = {.chan_id = GPIO_NUM_6, .status_mask = 1u << GPIO_NUM_7};
    pad_changed(NULL, &event, NULL);
    pad_changed(NULL, &event, NULL);
    assert(n_samples == 1 && samples[0].down == MUSE_PAD_FRONT);
    clock_us += 20000;
    event.status_mask = 1u << GPIO_NUM_6;
    event.chan_id = GPIO_NUM_7;
    pad_changed(NULL, &event, NULL);
    assert(n_samples == 2 && samples[1].down == MUSE_PAD_REAR);
    clock_us += 20000;
    event.status_mask = 0;
    pad_changed(NULL, &event, NULL);
    assert(n_samples == 3 && samples[2].down == 0 && !s_controller_down);
}
#endif

/* The bench (>pair.confirm, the auto-confirm) presses as the key does, in
 * any build, a re-setup included. */
static void bench(void) {
    reset();
    prompt(1000);
    clock_us = 1300 * 1000;
    assert(muse_link_bench_confirm() && confirms == 1);
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "before")) pressed_before_the_prompt();
    else if (!strcmp(argv[1], "quick")) quick_release_and_press();
    else if (!strcmp(argv[1], "after")) press_after_the_prompt();
    else if (!strcmp(argv[1], "replaced")) replaced_prompt();
    else if (!strcmp(argv[1], "close_only")) close_control_only();
    else if (!strcmp(argv[1], "screen_only")) screen_confirm_only();
    else if (!strcmp(argv[1], "screen")) screen_taps();
    else if (!strcmp(argv[1], "held")) held_face();
    else if (!strcmp(argv[1], "drained")) drained_touch();
    else if (!strcmp(argv[1], "first_frame")) before_the_first_frame();
    else if (!strcmp(argv[1], "resetup")) resetup_one_press();
    else if (!strcmp(argv[1], "resetup_talk")) resetup_talk_dismisses();
    else if (!strcmp(argv[1], "dismiss")) dismiss_on_a_touch_board();
    else if (!strcmp(argv[1], "bench")) bench();
#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
    else if (!strcmp(argv[1], "vocat_pads")) vocat_pads();
    else if (!strcmp(argv[1], "vocat_pad_talk")) vocat_pad_default_talk();
    else if (!strcmp(argv[1], "vocat_pad_chatter")) vocat_pad_chatter();
    else if (!strcmp(argv[1], "vocat_pad_app_events")) vocat_pad_app_events();
#endif
    else return 2;
    return 0;
}
'''

VOCAT_PAD_FAKES = r'''
#define MUSE_BTN_ENTER (1u << 8)
#define MUSE_PAD_FRONT (1u << 0)
#define MUSE_PAD_REAR (1u << 1)
static const char *pad_events[4];
static unsigned pad_event_count;
typedef struct capability capability_t;
struct capability {
    const char *name, *desc;
    const char *const *events;
    unsigned n_events;
    int (*start)(const capability_t *dev, int rate_hz);
    void (*stop)(const capability_t *dev);
};
static void capabilities_registry_register(const capability_t *dev) { (void)dev; }
static void capabilities_registry_event(const capability_t *dev, int event) {
    assert(event >= 0 && (unsigned)event < dev->n_events);
    assert(pad_event_count < sizeof(pad_events) / sizeof(pad_events[0]));
    pad_events[pad_event_count++] = dev->events[event];
}
#include <stdatomic.h>
#define IRAM_ATTR
#define pdFALSE 0
#define pdTRUE 1
#define GPIO_NUM_6 6
#define GPIO_NUM_7 7
typedef int BaseType_t;
typedef void *touch_sensor_handle_t;
typedef struct { int chan_id; unsigned status_mask; } touch_active_event_data_t;

static bool s_pads_ready = true;
static atomic_uint s_controller_down;
typedef struct { int64_t at_us; unsigned down; } pad_sample_t;
static pad_sample_t samples[4];
static unsigned next_sample, n_samples;
/* When set, the queue never empties: each take is another edge 1 ms later. */
static int chatter_on;
static pad_sample_t chatter_sample;
#define s_pad_queue samples
static BaseType_t xQueueSendFromISR(pad_sample_t *q, const pad_sample_t *sample, BaseType_t *wake) {
    (void)wake;
    assert(n_samples < sizeof samples / sizeof samples[0]);
    q[n_samples++] = *sample;
    return pdTRUE;
}
static int uxQueueMessagesWaiting(pad_sample_t *q) {
    (void)q;
    return chatter_on ? 1 : (int)(n_samples - next_sample);
}
static int xQueuePeek(pad_sample_t *q, pad_sample_t *out, int timeout) {
    (void)timeout;
    if (chatter_on) { *out = chatter_sample; return 1; }
    if (next_sample == n_samples) return 0;
    *out = q[next_sample];
    return 1;
}
static void xQueueReceive(pad_sample_t *q, pad_sample_t *out, int timeout) {
    assert(xQueuePeek(q, out, timeout));
    if (chatter_on) {
        chatter_sample.at_us += 1000;
        chatter_sample.down ^= MUSE_PAD_FRONT;
        return;
    }
    next_sample++;
}
'''

# The Link button (boards without the Muse UI): its short press is reported
# after the release, with when the button was last seen up before the press.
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
static int64_t after_us[2], claim_at_us;
static void on_short(void) { after_us[shorts++] = button_pressed_after_us(); }
static void on_other(void) { assert(0); }
static bool on_claim(void) { claims++; claim_at_us = clock_us; return claim; }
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
    /* A gadget's setup prompt takes the press at its down edge (button_set_confirm): it confirms there, and
     * held on past 5 s it's still no long press (setup reset) and no tap. */
    s_short_press_cb = on_other; s_double_press_cb = on_other; s_long_press_cb = on_long;
    button_set_confirm(on_claim);
    claim = true;
    clock_us = 0; end_us = 8000 * 1000;
    press_from_us[0] = 1010 * 1000; press_to_us[0] = 7010 * 1000;
    press_from_us[1] = press_to_us[1] = 0;
    if (!setjmp(done)) button_task(NULL);
    assert(claims == 1 && longs == 0);
    assert(claim_at_us >= 1010 * 1000 && claim_at_us < 1100 * 1000);   /* at the down edge */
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
        code += block(board, "#define DEBOUNCE_SAMPLES", "#define DEBOUNCE_POLL_MS")
        code += block(board, "static bool raw_pressed(", "\nvoid muse_gpio_buttons_wait(")
        code += block(source, "/* Talk button: push-to-talk", "\n/* Keyboard menus")
        code += block(link, "/* Longer than a press takes", "\nvoid muse_link_reset_setup(")
        code += "\n#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2\n" + VOCAT_PAD_FAKES
        code += block(echoear, "static bool IRAM_ATTR pad_changed(", "static esp_err_t output_pin(")
        code += block(echoear, "static unsigned poll_head_pads(", "static esp_err_t read_power")
        code += block(echoear, "static unsigned poll_buttons(", "/* Both variants")
        code += block(capabilities, "static const char *const s_head_pad_events[]", "void board_capabilities_init(")
        code += block(source, "static unsigned head_pads_input(", "\n#endif\n\n/* Talk button: push-to-talk") + "\n#endif\n"
        code += MUSE_CASES
        (out / "muse.c").write_text(code)
        flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-g", *sanitizer_flags()]
        subprocess.run([*cls.cc, *flags, str(out / "muse.c"), "-o", str(out / "muse")], check=True)
        subprocess.run([*cls.cc, *flags, "-DRELEASE_BUILD", str(out / "muse.c"), "-o", str(out / "muse_rel")],
                       check=True)
        subprocess.run([*cls.cc, *flags, "-DRELEASE_BUILD", "-DCONFIG_MUSE_BOARD_ESP_VOCAT_1_2=1", "-DCONFIG_MUSE_APP_VIEW=1",
                        str(out / "muse.c"), "-o", str(out / "vocat")], check=True)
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

    def run_case(self, case, exe="muse", timeout=None):
        result = subprocess.run([str(self.out / exe), case], capture_output=True, text=True, timeout=timeout)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_a_press_begun_just_before_the_prompt_confirms(self):
        self.run_case("before")

    def test_a_note_held_through_the_prompt_then_a_press_confirms(self):
        self.run_case("quick")

    def test_press_after_the_prompt_confirms(self):
        self.run_case("after")

    def test_a_press_landing_after_a_replaced_prompt_confirms_it(self):
        self.run_case("replaced")

    def test_an_app_close_control_alone_keeps_pairing_by_press(self):
        self.run_case("close_only")

    def test_a_board_that_confirms_on_screen_takes_no_press(self):
        self.run_case("screen_only")

    def test_a_face_held_from_before_the_prompt_confirms_nothing_and_never_talks(self):
        self.run_case("held")

    def test_a_touch_down_before_the_prompt_drained_after_it_confirms_nothing(self):
        self.run_case("drained")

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

    def test_vocat_pads_are_independent_and_cannot_approve_pairing(self):
        self.run_case("vocat_pads", "vocat")

    def test_unclaimed_front_pad_sends_both_talk_edges(self):
        self.run_case("vocat_pad_talk", "vocat")

    def test_vocat_pad_chatter_returns(self):
        self.run_case("vocat_pad_chatter", "vocat", timeout=2)

    def test_vocat_apps_receive_independent_pad_edges(self):
        self.run_case("vocat_pad_app_events", "vocat")

    def test_the_bench_confirms_in_a_release_build_too(self):
        self.run_case("bench", "muse_rel")

    def test_link_button_reports_when_its_short_press_began_and_a_prompt_takes_its_press(self):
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
void vTaskDelay(int ticks) { clock_us += (int64_t)ticks * 1000; if (clock_us >= end_us) longjmp(done, 1); }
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
            for name in ("driver/gpio.h", "freertos/FreeRTOS.h", "freertos/task.h", "esp_log.h", "esp_timer.h",
                         "muse_bootguard.h", "muse_local_press.h"):
                (inc / name).parent.mkdir(parents=True, exist_ok=True)
                (inc / name).write_text('#include "fakes.h"\n')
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
