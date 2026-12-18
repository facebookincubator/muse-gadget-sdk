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

"""Hint captions: production muse_state.c against host fakes, and which captions are hints. Also the
caption a writer owns (muse_state_set_caption_owned), the screen's awake bit, and the USB hold the Stack-Chan's
screen goes by, which live in the same state."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"
CC = shlex.split(os.environ.get("CC", "cc"))

FAKES = {
    "sdkconfig.h": "#define CONFIG_MUSE_UI_FREEINK 1\n",
    "esp_timer.h": "#include <stdint.h>\nint64_t esp_timer_get_time(void);\n",
    "freertos/FreeRTOS.h": r'''
#include <stdint.h>
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m) ((void)(m))
#define portEXIT_CRITICAL(m) ((void)(m))
#define portMAX_DELAY 0xffffffffu
#define pdFALSE 0
#define pdMS_TO_TICKS(n) (n)
#define BIT0 1u
#define BIT1 2u
typedef void *SemaphoreHandle_t;
typedef void *EventGroupHandle_t;
typedef int StaticSemaphore_t;
typedef int StaticEventGroup_t;
SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *s);
int xSemaphoreTake(SemaphoreHandle_t s, uint32_t t);
int xSemaphoreGive(SemaphoreHandle_t s);
EventGroupHandle_t xEventGroupCreateStatic(StaticEventGroup_t *g);
unsigned xEventGroupSetBits(EventGroupHandle_t g, unsigned b);
unsigned xEventGroupClearBits(EventGroupHandle_t g, unsigned b);
unsigned xEventGroupWaitBits(EventGroupHandle_t g, unsigned b, int c, int a, uint32_t t);
''',
    # muse_state.c logs the bench nap (ESP_LOGI): a no-op here.
    "esp_log.h": "#define ESP_LOGI(tag, ...) ((void)(tag))\n#define ESP_LOGW(tag, ...) ((void)(tag))\n",
    "freertos/event_groups.h": "",
    "freertos/semphr.h": "",
}

HARNESS = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "muse_lang.h"
#include "muse_state.h"
#include "muse_text.h"

static int64_t now_us = 1000000;
int64_t esp_timer_get_time(void) { return now_us; }
static bool translated;
const char *muse_lang_message(const char *en) {
    if (translated) {
        if (!strcmp(en, "HOLD LONGER TO TALK")) return "Giữ nút lâu hơn để nói";
        if (!strcmp(en, "LISTENING %.1fs")) return "Đang nghe %.1fs";
    }
    return en;
}
static int dummy;
SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *s) { (void)s; return &dummy; }
int xSemaphoreTake(SemaphoreHandle_t s, uint32_t t) { (void)s; (void)t; return 1; }
/* Another task's caption, landing the moment the format lock is free. */
static const char *preempt;
int xSemaphoreGive(SemaphoreHandle_t s) {
    (void)s;
    if (preempt) {
        const char *p = preempt;
        preempt = NULL;
        muse_state_set_caption("%s", p);
    }
    return 1;
}
EventGroupHandle_t xEventGroupCreateStatic(StaticEventGroup_t *g) { (void)g; return &dummy; }
/* The event group's bits, kept; on_clear, on_set: another task's step, landing just before a clear or a set. */
static unsigned bits;
static void (*on_clear)(void), (*on_set)(void);
static void (*after_set)(void);   /* another task's step, landing just after a set */
unsigned xEventGroupSetBits(EventGroupHandle_t g, unsigned b) {
    (void)g;
    if (on_set) {
        void (*f)(void) = on_set;
        on_set = NULL;
        f();
    }
    bits |= b;
    if (after_set) {
        void (*f)(void) = after_set;
        after_set = NULL;
        f();
    }
    return bits;
}
unsigned xEventGroupClearBits(EventGroupHandle_t g, unsigned b) {
    (void)g;
    if (on_clear) {
        void (*f)(void) = on_clear;
        on_clear = NULL;
        f();
    }
    unsigned was = bits;
    bits &= ~b;
    return was;
}
unsigned xEventGroupWaitBits(EventGroupHandle_t g, unsigned b, int c, int a, uint32_t t) {
    (void)g; (void)b; (void)c; (void)a; (void)t; return bits;   /* never blocks: the bits as they are */
}

static uint32_t version;
static char shown[MUSE_CAPTION_MAX];
static void wake(void) { muse_state_set_asleep(false); }   /* a wake, whole */
static void sleep_now(void) { assert(muse_state_sleep_unless_usb()); }   /* Display > Sleep now, whole */
static void sleep_whole(void) { muse_state_set_asleep(true); }   /* a sleep, whole */
static int waiter_saw_clear = -1;
/* A waiter of higher priority, running the moment a stale awake bit is set: its wait returns, and once it's done the
 * bit must be clear already (the publisher that set it hasn't run its recheck yet). */
static void waiter(void) { muse_state_wait_awake(0); waiter_saw_clear = !(bits & BIT0); }

/* What the UI shows now (a live face: the pull, then the line on show); true if it changed since the last look. */
static int look(void) {
    int changed = muse_state_caption(shown, sizeof(shown), &version);
    muse_state_caption_shown();
    return changed;
}
static void later(int ms) { now_us += (int64_t)ms * 1000; }

int main(int argc, char **argv) {
    muse_state_init();
    int test = argc > 1 ? atoi(argv[1]) : -1;
    if (test == 0) {   /* a hint clears itself, once */
        muse_state_set_hint("HOLD LONGER TO TALK");
        assert(look() && strcmp(shown, "HOLD LONGER TO TALK") == 0);
        later(MUSE_HINT_MS - 1);
        assert(!look());
        later(2);
        assert(look() && shown[0] == 0);
        later(MUSE_HINT_MS * 2);
        assert(!look());   /* no further redraws */
    } else if (test == 1) {   /* a later plain caption keeps its place */
        muse_state_set_hint("SPEAKER ON");
        later(1000);
        muse_state_set_caption("REPLY INCOMPLETE");
        later(MUSE_HINT_MS * 3);
        assert(look() && strcmp(shown, "REPLY INCOMPLETE") == 0);
        assert(!look());
    } else if (test == 2) {   /* a plain caption set while the hint is being set wins */
        preempt = "NO REPLY FROM MUSE";
        muse_state_set_hint("HOLD LONGER TO TALK");
        assert(preempt == NULL);
        later(MUSE_HINT_MS * 3);
        assert(look() && strcmp(shown, "NO REPLY FROM MUSE") == 0);
    } else if (test == 3) {   /* a new hint restarts the clock (it runs from the first look) */
        muse_state_set_hint("SPEAKER ON");
        later(MUSE_HINT_MS - 1000);
        muse_state_set_hint("SPEAKER OFF");
        later(2000);
        assert(look() && strcmp(shown, "SPEAKER OFF") == 0);
        later(MUSE_HINT_MS + 1);
        assert(look() && shown[0] == 0);
    } else if (test == 4) {   /* expiry while nothing looks (asleep) shows up at the next look */
        muse_state_set_hint("PHONE SETUP OFF");
        assert(look());
        muse_state_set_asleep(true);
        later(MUSE_HINT_MS * 10);
        muse_state_set_asleep(false);
        assert(look() && shown[0] == 0);
    } else if (test == 5) {   /* whether a hint is still up (or still owed to a display) */
        assert(!muse_state_hint_pending());
        muse_state_set_hint("HOLD TO MUTE");
        assert(muse_state_hint_pending());
        later(MUSE_HINT_MS + 1);
        assert(muse_state_hint_pending());   /* never pulled: still owed, however long ago it was set */
        assert(look());
        later(MUSE_HINT_MS + 1);
        assert(!muse_state_hint_pending());
        muse_state_set_hint("HOLD TO MUTE");
        muse_state_set_caption("HOLD TO POWER OFF");
        assert(!muse_state_hint_pending());
    } else if (test == 6) {   /* hints translate before keeping their accented letters */
        translated = true;
        muse_text_keep_latin();
        muse_state_set_hint("HOLD LONGER TO TALK");
        assert(look() && strcmp(shown, "Giữ nút lâu hơn để nói") == 0);
        later(MUSE_HINT_MS + 1);
        assert(look() && shown[0] == 0);
    } else if (test == 7) {   /* formatted translations remain persistent */
        translated = true;
        muse_text_keep_latin();
        muse_state_set_hint("HOLD LONGER TO TALK");
        muse_state_set_caption("LISTENING %.1fs", 1.5);
        later(MUSE_HINT_MS + 1);
        assert(look() && strcmp(shown, "Đang nghe 1.5s") == 0);
        assert(!muse_state_hint_pending());
    } else if (test == 8) {   /* captions keep accents and still normalize punctuation */
        muse_text_keep_latin();
        muse_state_set_caption("%s", "\u201cXin chào\u201d");
        assert(look() && strcmp(shown, "\"Xin chào\"") == 0);
    } else if (test == 9) {   /* Muse's status: the server's label kept whole, an approval wakes once */
        assert(muse_presence_from_code(NULL) == MUSE_PRESENCE_UNKNOWN);
        assert(muse_presence_from_code("") == MUSE_PRESENCE_UNKNOWN);
        assert(muse_presence_from_code("online") == MUSE_PRESENCE_IDLE);
        assert(muse_presence_from_code("needs_approval") == MUSE_PRESENCE_APPROVAL);
        assert(muse_presence_from_code("out_of_credits") == MUSE_PRESENCE_NO_CREDITS);
        assert(muse_presence_from_code("working") == MUSE_PRESENCE_BUSY);
        assert(muse_presence_from_code("waiting_for_subagents") == MUSE_PRESENCE_BUSY);
        assert(muse_presence_from_code("something_new") == MUSE_PRESENCE_BUSY);
        uint32_t v = 0;
        muse_presence_t p = MUSE_PRESENCE_IDLE;
        char text[MUSE_PRESENCE_TEXT_MAX];
        assert(!muse_state_presence(&p, text, sizeof(text), &v));   /* nothing set yet */
        muse_state_set_presence(MUSE_PRESENCE_BUSY, "Searching weather");
        assert(muse_state_presence(&p, text, sizeof(text), &v));
        assert(p == MUSE_PRESENCE_BUSY && strcmp(text, "Searching weather") == 0);
        muse_state_set_presence(MUSE_PRESENCE_BUSY, "Searching weather");
        assert(!muse_state_presence(&p, text, sizeof(text), &v));   /* the same again: no redraw */
        muse_state_set_presence(MUSE_PRESENCE_BUSY, "\u201cBooking\u201d");
        assert(muse_state_presence(&p, text, sizeof(text), &v) && strcmp(text, "\"Booking\"") == 0);
        char longer[MUSE_PRESENCE_TEXT_MAX + 8];   /* a 2-byte letter across the cut */
        memset(longer, 'a', sizeof(longer));
        longer[MUSE_PRESENCE_TEXT_MAX - 2] = (char)0xc3;
        longer[MUSE_PRESENCE_TEXT_MAX - 1] = (char)0xa9;
        longer[sizeof(longer) - 1] = 0;
        muse_state_set_presence(MUSE_PRESENCE_BUSY, longer);
        assert(muse_state_presence(&p, text, sizeof(text), &v));
        assert(strlen(text) == MUSE_PRESENCE_TEXT_MAX - 2);   /* cut before the letter, not inside it */
        muse_state_set_presence(MUSE_PRESENCE_BUSY, NULL);
        assert(muse_state_presence(&p, text, sizeof(text), &v) && text[0] == 0);
        muse_state_set_asleep(true);
        muse_state_set_presence(MUSE_PRESENCE_APPROVAL, "Needs approval");
        assert(muse_state_asleep());   /* a face that can't show it stays dark */
        muse_state_set_presence(MUSE_PRESENCE_BUSY, NULL);
        muse_state_show_presence(true);
        muse_state_set_presence(MUSE_PRESENCE_APPROVAL, "Needs approval");
        assert(!muse_state_asleep());   /* woken to say so */
        muse_state_set_asleep(true);
        muse_state_set_presence(MUSE_PRESENCE_APPROVAL, "Needs approval");
        assert(muse_state_asleep());   /* only when it starts */
        muse_state_set_presence(MUSE_PRESENCE_UNKNOWN, NULL);   /* a reconnect */
        muse_state_set_presence(MUSE_PRESENCE_APPROVAL, "Needs approval");
        assert(muse_state_asleep());   /* the same one still pending: no second wake */
        muse_state_set_presence(MUSE_PRESENCE_BUSY, "Sending");
        muse_state_set_presence(MUSE_PRESENCE_APPROVAL, "Needs approval");
        assert(!muse_state_asleep());   /* a new approval wakes it again */
        muse_state_set_presence(MUSE_PRESENCE_UNKNOWN, NULL);
        assert(muse_state_presence(&p, text, sizeof(text), &v) && p == MUSE_PRESENCE_UNKNOWN);
    } else if (test == 10) {   /* an owned caption: replaced only while its own write is the one shown */
        uint32_t a = muse_state_set_caption_owned("%s", "Battery empty, turning off");
        assert(a && look() && strcmp(shown, "Battery empty, turning off") == 0);
        uint32_t b = muse_state_set_caption_owned("%s", "Battery empty, turning off");
        assert(b && b != a);   /* the same text again: a write of its own */
        assert(!muse_state_replace_caption(a, ""));   /* not a's any more */
        assert(muse_state_replace_caption(b, "") && look() && shown[0] == 0);
        assert(!muse_state_replace_caption(b, "Couldn't power off"));   /* once: its own write is gone */
        assert(!muse_state_replace_caption(0, ""));
        /* Another task's caption landing the moment the owned write lets the format lock go: the token is
         * the owned write's, so it no longer replaces anything. */
        preempt = "LISTENING";
        uint32_t c = muse_state_set_caption_owned("Goodbye!");
        assert(preempt == NULL && look() && strcmp(shown, "LISTENING") == 0);
        assert(!muse_state_replace_caption(c, "") && !look());
        /* One landing while the replace is being made (it holds the format lock): it waits, then shows. */
        uint32_t d = muse_state_set_caption_owned("Goodbye!");
        preempt = "LISTENING";
        assert(muse_state_replace_caption(d, "Couldn't power off") && look() && strcmp(shown, "LISTENING") == 0);
        /* An ordinary caption, or a hint's expiry, retires a token too; a replace translates as a caption. */
        uint32_t e = muse_state_set_caption_owned("Goodbye!");
        muse_state_set_hint("HOLD LONGER TO TALK");
        assert(!muse_state_replace_caption(e, ""));
        translated = true;
        muse_text_keep_latin();
        uint32_t f = muse_state_set_caption_owned("Goodbye!");
        assert(muse_state_replace_caption(f, "HOLD LONGER TO TALK") && look());
        assert(strcmp(shown, "Giữ nút lâu hơn để nói") == 0 && !muse_state_hint_pending());
        uint32_t g = muse_state_set_caption_owned("Goodbye!");
        muse_state_set_hint("HOLD LONGER TO TALK");
        assert(look());   /* the hint shows, and its clock starts here */
        later(MUSE_HINT_MS + 1);
        assert(look() && shown[0] == 0 && !muse_state_replace_caption(g, "x"));
    } else if (test == 11) {   /* any other caption ends an owner's claim, the same text or a hint too; redraws
                                * still go by the text */
        uint32_t a = muse_state_set_caption_owned("Goodbye!");
        assert(look() && strcmp(shown, "Goodbye!") == 0);
        muse_state_set_caption("Goodbye!");   /* another producer, the same bytes */
        assert(!look() && !muse_state_replace_caption(a, ""));
        assert(!look() && strcmp(shown, "Goodbye!") == 0);
        uint32_t b = muse_state_set_caption_owned("Goodbye!");
        assert(!look());   /* owned, the same text: nothing to redraw either */
        muse_state_set_hint("Goodbye!");   /* a hint of the same text */
        assert(!muse_state_replace_caption(b, "Couldn't power off") && muse_state_hint_pending());
        assert(!look());   /* the same bytes: no redraw, but the pull starts the hint's clock */
        later(MUSE_HINT_MS + 1);
        assert(look() && shown[0] == 0);   /* the hint's own expiry */
        /* An owned caption set over a pending hint keeps none of its expiry, nor does its replacement. */
        muse_state_set_hint("HOLD LONGER TO TALK");
        uint32_t c = muse_state_set_caption_owned("Goodbye!");
        assert(!muse_state_hint_pending());
        later(MUSE_HINT_MS + 1);
        assert(look() && strcmp(shown, "Goodbye!") == 0);
        assert(muse_state_replace_caption(c, "Couldn't power off") && !muse_state_hint_pending());
        later(MUSE_HINT_MS * 2);
        assert(look() && strcmp(shown, "Couldn't power off") == 0 && !look());
        /* A replace that leaves the text as it was: no redraw, and the claim ends all the same. */
        uint32_t d = muse_state_set_caption_owned("Couldn't power off");
        assert(muse_state_replace_caption(d, "Couldn't power off") && !look());
        assert(!muse_state_replace_caption(d, ""));
    } else if (test == 12) {   /* the USB hold: the latest reading's USB and a bench nap's as-if battery, one
                                * state; Display > Sleep now decided and done against it */
        muse_power_t usb = { .usb = true, .battery_pct = 80 }, battery = { .battery_pct = 80 };
        assert(!muse_state_usb_hold());   /* no reading yet */
        muse_state_set_power(&battery);
        assert(!muse_state_usb_hold());   /* Sleep now on show */
        muse_state_set_power(&usb);   /* USB read before the click lands */
        assert(!muse_state_sleep_unless_usb() && !muse_state_asleep() && muse_state_usb_hold());
        assert(!muse_state_on_battery());
        muse_state_set_as_if_battery(true);   /* a bench nap: as if on battery */
        assert(!muse_state_usb_hold() && muse_state_sleep_unless_usb() && muse_state_asleep());
        muse_state_set_asleep(false);
        later(MUSE_AS_IF_BATTERY_US / 1000 + 1);   /* the nap ends by itself */
        assert(muse_state_usb_hold() && !muse_state_sleep_unless_usb() && !muse_state_asleep());
        muse_state_set_power_unknown();   /* a failed read: no USB known; the last good reading stays */
        assert(!muse_state_usb_hold() && muse_state_power().usb);
        muse_state_set_power(&usb);
        assert(muse_state_usb_hold());
        muse_state_set_power(&battery);   /* unplugged */
        assert(!muse_state_usb_hold() && muse_state_sleep_unless_usb() && muse_state_asleep());
    } else if (test == 13) {   /* the awake bit ends as the screen is, a wake landing as a sleep publishes */
        muse_power_t battery = { .battery_pct = 80 };
        muse_state_set_power(&battery);
        muse_state_set_asleep(false);
        assert(bits & BIT0);
        on_clear = wake;   /* between Sleep now's commit and its clear of the bit */
        assert(muse_state_sleep_unless_usb());
        assert(!on_clear && !muse_state_asleep() && (bits & BIT0));
        on_clear = wake;   /* the same for any sleep */
        muse_state_set_asleep(true);
        assert(!on_clear && !muse_state_asleep() && (bits & BIT0));
        muse_state_set_asleep(true);
        assert(muse_state_asleep() && !(bits & BIT0));
        muse_state_set_asleep(false);
        assert(!muse_state_asleep() && (bits & BIT0));
        /* Sleep now landing as a wake publishes its bit: asleep, the bit clear. */
        muse_state_set_asleep(true);
        on_set = sleep_now;
        muse_state_set_asleep(false);
        assert(!on_set && muse_state_asleep() && !(bits & BIT0));
    } else if (test == 14) {   /* a waiter that wakes on a stale awake bit puts it right itself */
        muse_state_set_asleep(true);
        assert(!(bits & BIT0));
        on_set = sleep_whole;   /* a sleep commits and clears the bit between a wake's look and its set */
        after_set = waiter;     /* ...and a waiter runs before the wake's publisher rechecks */
        muse_state_set_asleep(false);
        assert(!on_set && !after_set && waiter_saw_clear == 1);
        assert(muse_state_asleep() && !(bits & BIT0));
    } else if (test == 15) {   /* a ten-second hint expires on time and a newer caption keeps its place */
        muse_state_set_hint_for("CALL ENDED", 10000);
        assert(look() && strcmp(shown, "CALL ENDED") == 0);
        later(9999);
        assert(!look() && muse_state_hint_pending());
        later(2);
        assert(look() && !shown[0] && !muse_state_hint_pending());
        muse_state_set_hint_for("Call ended", 10000);
        later(3000);
        muse_state_set_caption("New reply");
        later(8000);
        assert(look() && !strcmp(shown, "New reply"));
    } else if (test == 16) {   /* a hint set while something covers the caption line shows for its whole stay,
                                * however many frames pull the caption meanwhile (review, the menu's tick) */
        muse_state_set_hint("Set by phone: 40%");
        for (int i = 0; i < 3; i++) {
            char out[64];
            uint32_t v = 0;
            muse_state_caption(out, sizeof(out), &v);   /* pulled, but never on show */
            later(MUSE_HINT_MS);
        }
        assert(muse_state_hint_pending());
        assert(look() && strcmp(shown, "Set by phone: 40%") == 0);   /* the cover lifts: still whole */
        later(MUSE_HINT_MS - 1);
        assert(!look() && muse_state_hint_pending());
        later(2);
        assert(look() && shown[0] == 0 && !muse_state_hint_pending());
    } else {
        return 2;
    }
    printf("ok %d\n", test);
    return 0;
}
'''


class CaptionHint(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="muse-caption-hint-")
        root = Path(cls.tmp.name)
        for name, text in FAKES.items():
            path = root / "inc" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        (root / "harness.c").write_text(HARNESS)
        cls.exe = root / "hint"
        subprocess.run(
            [*CC, "-std=gnu11", "-Wall", "-Werror", *sanitizer_flags(), "-include", str(ROOT / "tests/host_compat.h"),
             "-I", str(root / "inc"), "-I", str(MUSE),
             str(root / "harness.c"), str(MUSE / "muse_state.c"),
             str(MUSE / "muse_text.c"), "-o", str(cls.exe), "-lm"],
            check=True, capture_output=True, text=True, timeout=120,
        )

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, n):
        out = subprocess.run([str(self.exe), str(n)], capture_output=True, text=True, timeout=30)
        self.assertEqual(out.returncode, 0, out.stderr)
        self.assertEqual(out.stdout.strip(), f"ok {n}")

    def test_muse_status_keeps_whole_characters_and_wakes_once_for_approval(self):
        self.run_case(9)

    def test_call_hint_expires_after_ten_seconds_and_preserves_new_reply(self):
        self.run_case(15)

    def test_hint_expires_once(self):
        self.run_case(0)

    def test_plain_caption_cancels_expiry(self):
        self.run_case(1)

    def test_caption_racing_the_hint_wins(self):
        self.run_case(2)

    def test_new_hint_restarts_clock(self):
        self.run_case(3)

    def test_expiry_while_asleep_seen_on_wake(self):
        self.run_case(4)

    def test_hint_pending(self):
        self.run_case(5)

    def test_translated_hint_expires(self):
        self.run_case(6)

    def test_translated_format_stays_persistent(self):
        self.run_case(7)

    def test_accents_and_punctuation_are_preserved(self):
        self.run_case(8)

    def test_an_owned_caption_is_replaced_only_while_its_own_write_shows(self):
        self.run_case(10)

    def test_any_other_caption_ends_an_owners_claim_and_redraws_go_by_the_text(self):
        self.run_case(11)

    def test_usb_hold_and_sleep_now_go_by_one_state(self):
        self.run_case(12)

    def test_the_awake_bit_ends_as_the_screen_is(self):
        self.run_case(13)

    def test_a_waiter_woken_by_a_stale_awake_bit_puts_it_right(self):
        self.run_case(14)

    def test_a_hint_set_under_a_cover_shows_for_its_whole_stay(self):
        self.run_case(16)


if __name__ == "__main__":
    unittest.main()
