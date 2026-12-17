/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// Host checks for daily_wake_core.c (tests/test_daily_wake.py).

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "daily_wake_core.h"

static int s_failures;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond); \
            s_failures++;                                               \
        }                                                               \
    } while (0)

// A local wall time in the current TZ.
static time_t local(int y, int mo, int d, int h, int mi, int s) {
    struct tm tm = {.tm_year = y - 1900, .tm_mon = mo - 1, .tm_mday = d, .tm_hour = h, .tm_min = mi,
                    .tm_sec = s, .tm_isdst = -1};
    return mktime(&tm);
}

static const int START = 6 * 60 + 45;   // 06:45
static const int END = 7 * 60 + 20;     // 07:20

static void test_seconds_until(void) {
    // Same day, later.
    CHECK(dw_seconds_until(local(2026, 12, 1, 6, 0, 0), START) == 45 * 60);
    // Passed today: tomorrow.
    CHECK(dw_seconds_until(local(2026, 12, 1, 7, 0, 0), START) == 23 * 3600 + 45 * 60);
    // Exactly now: tomorrow, never 0.
    CHECK(dw_seconds_until(local(2026, 12, 1, 6, 45, 0), START) == 24 * 3600);
    // Spring forward (US, 2027-03-14 at 02:00): 18:00 Saturday to 06:45
    // Sunday is an hour shorter than on the clock.
    CHECK(dw_seconds_until(local(2027, 3, 13, 18, 0, 0), START) == 11 * 3600 + 45 * 60);
    // Fall back (2026-11-01): an hour longer.
    CHECK(dw_seconds_until(local(2026, 10, 31, 18, 0, 0), START) == 13 * 3600 + 45 * 60);
    CHECK(dw_seconds_until(local(2026, 12, 1, 6, 0, 0), -1) == -1);
    CHECK(dw_seconds_until(local(2026, 12, 1, 6, 0, 0), 1440) == -1);
}

static void test_window(void) {
    CHECK(!dw_in_window(local(2026, 12, 1, 6, 44, 59), START, END));
    CHECK(dw_in_window(local(2026, 12, 1, 6, 45, 0), START, END));
    CHECK(dw_in_window(local(2026, 12, 1, 7, 19, 59), START, END));
    CHECK(!dw_in_window(local(2026, 12, 1, 7, 20, 0), START, END));
}

static void test_early(void) {
    // 40 minutes early: back to sleep.
    CHECK(dw_woke_early(local(2026, 12, 1, 6, 5, 0), START, 120, 3 * 3600));
    // Within the slack: stay.
    CHECK(!dw_woke_early(local(2026, 12, 1, 6, 44, 0), START, 120, 3 * 3600));
    // Inside or past the window: not early (tomorrow's start is ~23 h off).
    CHECK(!dw_woke_early(local(2026, 12, 1, 6, 50, 0), START, 120, 3 * 3600));
    CHECK(!dw_woke_early(local(2026, 12, 1, 9, 0, 0), START, 120, 3 * 3600));
}

static void test_sleep_seconds(void) {
    // From 07:00 to tomorrow 06:45 (85500 s), less 3 % (2565 s).
    CHECK(dw_sleep_seconds(local(2026, 12, 1, 7, 0, 0), true, START, 3, 300, 60, 3600) == 85500 - 2565);
    // A short gap: the minimum margin applies (40 min - 5 min).
    CHECK(dw_sleep_seconds(local(2026, 12, 1, 6, 5, 0), true, START, 3, 300, 60, 3600) == 40 * 60 - 300);
    // Closer than the margin: the whole gap.
    CHECK(dw_sleep_seconds(local(2026, 12, 1, 6, 42, 0), true, START, 3, 300, 60, 3600) == 180);
    // Closer than the minimum sleep: the minimum.
    CHECK(dw_sleep_seconds(local(2026, 12, 1, 6, 44, 30), true, START, 3, 300, 60, 3600) == 60);
    // No clock: retry.
    CHECK(dw_sleep_seconds(local(2026, 12, 1, 7, 0, 0), false, START, 3, 300, 60, 3600) == 3600);
}

static const dw_policy_t POLICY = {
    .window_start_min = 6 * 60 + 45,
    .window_end_min = 7 * 60 + 20,
    .early_max_s = 3 * 3600,
    .button_awake_s = 300,
    .after_draw_s = 60,
    .after_command_s = 60,
    .schedule_fallback_s = 2400,
    .near_window_s = 60,
};

// may_sleep at uptime `ms`, local wall time `wall`.
static bool may_sleep(dw_awake_t *a, const dw_policy_t *p, int64_t ms, time_t wall) {
    return dw_awake_may_sleep(a, p, ms, wall, true);
}

static void test_awake_schedule(void) {
    dw_awake_t a;
    time_t t0646 = local(2026, 12, 1, 6, 46, 0);
    // A scheduled wake at 06:46 with the clock: until 07:20.
    dw_awake_begin(&a, &POLICY, DW_WAKE_SCHEDULE, 0, t0646, true, 0);
    CHECK(a.want_draw);
    CHECK(a.deadline_ms == 34 * 60 * 1000);
    CHECK(!may_sleep(&a, &POLICY, 34 * 60 * 1000 - 1, t0646 + 34 * 60 - 1));
    CHECK(may_sleep(&a, &POLICY, 34 * 60 * 1000, t0646 + 34 * 60));
    // The morning image at 06:51: a minute later it sleeps.
    dw_awake_begin(&a, &POLICY, DW_WAKE_SCHEDULE, 0, t0646, true, 0);
    dw_awake_drawn(&a, &POLICY, 300000, t0646 + 300);
    CHECK(!a.want_draw);
    CHECK(a.deadline_ms == 360000);
    CHECK(a.last_draw == t0646 + 300);
    // A second draw doesn't push it out, and doesn't shorten it further.
    dw_awake_drawn(&a, &POLICY, 310000, t0646 + 310);
    CHECK(a.deadline_ms == 360000);
    CHECK(may_sleep(&a, &POLICY, 360000, t0646 + 360));
    // A command keeps it a minute past the command.
    dw_awake_command(&a, &POLICY, 350000);
    CHECK(!may_sleep(&a, &POLICY, 409999, t0646 + 409));
    CHECK(may_sleep(&a, &POLICY, 410000, t0646 + 410));
    // A clock correction after the draw doesn't reopen the wait.
    dw_awake_clock_set(&a, &POLICY, 360000, local(2026, 12, 1, 6, 52, 0));
    CHECK(a.deadline_ms == 360000);

    // Without a clock: the fallback, then the window's end once SNTP answers.
    dw_awake_begin(&a, &POLICY, DW_WAKE_SCHEDULE, 0, 0, false, 0);
    CHECK(a.deadline_ms == 2400 * 1000);
    dw_awake_clock_set(&a, &POLICY, 5000, local(2026, 12, 1, 7, 10, 0));
    CHECK(a.deadline_ms == 5000 + 10 * 60 * 1000);
    // A late wake (past the window) on the retained clock: the fallback, not
    // a negative budget. Once SNTP confirms it's late: no wait at all.
    dw_awake_begin(&a, &POLICY, DW_WAKE_SCHEDULE, 0, local(2026, 12, 1, 8, 0, 0), true, 0);
    CHECK(a.deadline_ms == 2400 * 1000);
    dw_awake_clock_set(&a, &POLICY, 4000, local(2026, 12, 1, 7, 21, 0));
    CHECK(!a.want_draw);
    CHECK(a.deadline_ms == 4000);
    CHECK(may_sleep(&a, &POLICY, 4000, local(2026, 12, 1, 7, 21, 0)));
    // Inside the early slack (06:44): through the whole window.
    dw_awake_begin(&a, &POLICY, DW_WAKE_SCHEDULE, 0, local(2026, 12, 1, 6, 44, 0), true, 0);
    CHECK(a.deadline_ms == 36 * 60 * 1000);

    // A button press during the morning wait, then the draw: the button's
    // five minutes still hold, though the window's wait ends a minute later.
    time_t t0650 = local(2026, 12, 1, 6, 50, 0);
    dw_awake_begin(&a, &POLICY, DW_WAKE_SCHEDULE, 0, t0650, true, 0);
    dw_awake_press(&a, &POLICY, 100000);
    dw_awake_drawn(&a, &POLICY, 110000, t0650 + 110);
    CHECK(a.deadline_ms == 170000);
    CHECK(!may_sleep(&a, &POLICY, 170000, t0650 + 170));
    CHECK(!dw_awake_quiet(&a, 399999));
    CHECK(may_sleep(&a, &POLICY, 400000, t0650 + 400));
    // A clock correction doesn't cut the button's time either.
    dw_awake_clock_set(&a, &POLICY, 120000, local(2026, 12, 1, 7, 19, 0));
    CHECK(!may_sleep(&a, &POLICY, 399999, t0650 + 399));

    // A command just before SNTP corrects an early wake: not quiet, so the
    // early wake doesn't go straight back to sleep.
    dw_awake_begin(&a, &POLICY, DW_WAKE_SCHEDULE, 0, 0, false, 0);
    dw_awake_command(&a, &POLICY, 1000);
    CHECK(!dw_awake_quiet(&a, 2000));
    CHECK(dw_awake_quiet(&a, 61000));

    // A device.discover sent a minute after the morning image, that runs past
    // its command's minute: discover_task() restarts the minute when the scan
    // ends, so the board is still up to send the reply.
    dw_awake_begin(&a, &POLICY, DW_WAKE_SCHEDULE, 0, t0646, true, 0);
    dw_awake_drawn(&a, &POLICY, 300000, t0646 + 300);
    dw_awake_command(&a, &POLICY, 330000);          // device.discover arrives
    CHECK(may_sleep(&a, &POLICY, 390000, t0646 + 390)); // (held by the scan slot)
    dw_awake_command(&a, &POLICY, 400000);          // the scan ends at 70 s
    CHECK(!may_sleep(&a, &POLICY, 459999, t0646 + 459));
    CHECK(may_sleep(&a, &POLICY, 460000, t0646 + 460));
}

static void test_awake_button(void) {
    dw_awake_t a;
    time_t noon = local(2026, 12, 1, 12, 0, 0);
    // A button wake outside the window: five minutes, and a draw doesn't end it.
    dw_awake_begin(&a, &POLICY, DW_WAKE_BUTTON, 0, noon, true, 0);
    CHECK(!a.want_draw);
    CHECK(a.user_until_ms == 300000);
    dw_awake_drawn(&a, &POLICY, 10000, noon + 10);
    CHECK(!may_sleep(&a, &POLICY, 299999, noon + 299));
    CHECK(may_sleep(&a, &POLICY, 300000, noon + 300));
    // A press keeps it five minutes past the press, never shorter.
    dw_awake_press(&a, &POLICY, 100000);
    CHECK(a.user_until_ms == 400000);
    dw_awake_press(&a, &POLICY, 50000);
    CHECK(a.user_until_ms == 400000);

    // A button at 06:44: the window opens before its five minutes are up, so
    // it waits for the morning image (until 07:20), then sleeps a minute
    // after the draw.
    time_t t0644 = local(2026, 12, 1, 6, 44, 0);
    dw_awake_begin(&a, &POLICY, DW_WAKE_BUTTON, 0, t0644, true, 0);
    CHECK(a.want_draw);
    CHECK(a.deadline_ms == 36 * 60 * 1000);
    dw_awake_drawn(&a, &POLICY, 17 * 60 * 1000, t0644 + 17 * 60);
    CHECK(a.deadline_ms == 18 * 60 * 1000);
    CHECK(may_sleep(&a, &POLICY, 18 * 60 * 1000, t0644 + 18 * 60));
    // At 06:39 the window is too far: five minutes...
    time_t t0639 = local(2026, 12, 1, 6, 39, 0);
    dw_awake_begin(&a, &POLICY, DW_WAKE_BUTTON, 0, t0639, true, 0);
    CHECK(!a.want_draw);
    // ...but a press at 06:43 carries it to 06:48, into the window: it waits
    // there for the image instead of sleeping until tomorrow.
    dw_awake_press(&a, &POLICY, 4 * 60 * 1000);
    CHECK(!may_sleep(&a, &POLICY, 9 * 60 * 1000, t0639 + 9 * 60));
    CHECK(a.want_draw);
    CHECK(a.deadline_ms == 9 * 60 * 1000 + 32 * 60 * 1000);
    CHECK(may_sleep(&a, &POLICY, 41 * 60 * 1000, t0639 + 41 * 60));

    // A restart inside the window without a clock: five minutes, then the
    // window's end once SNTP sets the clock.
    dw_awake_begin(&a, &POLICY, DW_WAKE_POWER_ON, 0, 0, false, 0);
    CHECK(a.user_until_ms == 300000);
    dw_awake_clock_set(&a, &POLICY, 20000, local(2026, 12, 1, 7, 0, 0));
    CHECK(a.want_draw);
    CHECK(a.deadline_ms == 20000 + 20 * 60 * 1000);

    // A button at 07:05 after the morning image came at 07:01 (kept through
    // the sleep): no waiting for another, five minutes.
    time_t t0705 = local(2026, 12, 1, 7, 5, 0);
    dw_awake_begin(&a, &POLICY, DW_WAKE_BUTTON, 0, t0705, true, local(2026, 12, 1, 7, 1, 0));
    CHECK(!a.want_draw);
    CHECK(may_sleep(&a, &POLICY, 300000, t0705 + 300));
    // SNTP corrects a button wake's clock from 06:46 back to 06:20: the
    // window is now too far for its five minutes, so no wait.
    dw_awake_begin(&a, &POLICY, DW_WAKE_BUTTON, 0, local(2026, 12, 1, 6, 46, 0), true, 0);
    CHECK(a.want_draw);
    dw_awake_clock_set(&a, &POLICY, 10000, local(2026, 12, 1, 6, 20, 0));
    CHECK(!a.want_draw);
    CHECK(!may_sleep(&a, &POLICY, 299999, local(2026, 12, 1, 6, 24, 0)));
    CHECK(may_sleep(&a, &POLICY, 300000, local(2026, 12, 1, 6, 25, 0)));
    // ...or forward past the window: no wait either.
    dw_awake_begin(&a, &POLICY, DW_WAKE_BUTTON, 0, local(2026, 12, 1, 6, 46, 0), true, 0);
    dw_awake_clock_set(&a, &POLICY, 10000, local(2026, 12, 1, 7, 30, 0));
    CHECK(!a.want_draw);
    CHECK(a.deadline_ms == 10000);
    // A draw before the clock was known still ends the wait for this wake.
    dw_awake_begin(&a, &POLICY, DW_WAKE_POWER_ON, 0, 0, false, 0);
    dw_awake_drawn(&a, &POLICY, 5000, 0);
    dw_awake_clock_set(&a, &POLICY, 10000, local(2026, 12, 1, 7, 0, 0));
    CHECK(!a.want_draw);
    // A button at 06:42, and an image drawn at 06:43, before the window: not
    // the morning's, so at 06:47 it still waits for the window's image.
    time_t t0642 = local(2026, 12, 1, 6, 42, 0);
    dw_awake_begin(&a, &POLICY, DW_WAKE_BUTTON, 0, t0642, true, 0);
    CHECK(a.want_draw);
    dw_awake_drawn(&a, &POLICY, 60000, t0642 + 60);
    CHECK(a.want_draw);
    CHECK(!may_sleep(&a, &POLICY, 5 * 60 * 1000, t0642 + 5 * 60));
    CHECK(a.deadline_ms == 38 * 60 * 1000);
    // ...and the window's own image then ends it a minute later.
    dw_awake_drawn(&a, &POLICY, 19 * 60 * 1000, t0642 + 19 * 60);
    CHECK(!a.want_draw);
    CHECK(may_sleep(&a, &POLICY, 20 * 60 * 1000, t0642 + 20 * 60));
    // A clockless draw that SNTP then places before the window: still waiting.
    dw_awake_begin(&a, &POLICY, DW_WAKE_POWER_ON, 0, 0, false, 0);
    dw_awake_drawn(&a, &POLICY, 5000, 0);
    dw_awake_clock_set(&a, &POLICY, 65000, local(2026, 12, 1, 6, 44, 0));
    CHECK(a.want_draw);
    // Yesterday's image doesn't count for today's window.
    dw_awake_begin(&a, &POLICY, DW_WAKE_BUTTON, 0, t0705, true, local(2026, 11, 30, 7, 1, 0));
    CHECK(a.want_draw);
}

// A press carries a button wake into the window, and Muse's image comes
// just before the press's time is up: a minute after the draw still.
static void test_awake_press_into_window(void) {
    dw_awake_t a;
    time_t t0639 = local(2026, 12, 1, 6, 39, 0);
    dw_awake_begin(&a, &POLICY, DW_WAKE_BUTTON, 0, t0639, true, 0);
    CHECK(!a.want_draw);
    dw_awake_press(&a, &POLICY, 240000);                 // 06:43, up until 06:48
    dw_awake_drawn(&a, &POLICY, 535000, t0639 + 535);    // 06:47:55
    CHECK(a.deadline_ms == 595000);
    CHECK(!may_sleep(&a, &POLICY, 540000, t0639 + 540));
    CHECK(may_sleep(&a, &POLICY, 595000, t0639 + 595));
    // A second image in the same window doesn't add another minute.
    dw_awake_drawn(&a, &POLICY, 590000, t0639 + 590);
    CHECK(a.deadline_ms == 595000);
}

// A button wake with no clock: the image comes at 4:55 of its five
// minutes, and SNTP at 4:58 places it in the window. Its minute still holds.
static void test_awake_clockless_draw(void) {
    dw_awake_t a;
    dw_awake_begin(&a, &POLICY, DW_WAKE_BUTTON, 0, 0, false, 0);
    CHECK(!a.want_draw);
    dw_awake_drawn(&a, &POLICY, 295000, 0);
    dw_awake_clock_set(&a, &POLICY, 298000, local(2026, 12, 1, 6, 50, 3));
    CHECK(a.last_draw == local(2026, 12, 1, 6, 50, 0));
    CHECK(a.deadline_ms == 355000);
    CHECK(!may_sleep(&a, &POLICY, 300000, local(2026, 12, 1, 6, 50, 5)));
    CHECK(may_sleep(&a, &POLICY, 355000, local(2026, 12, 1, 6, 51, 0)));
}

// Buttons: a press needs the new level on two samples at least the debounce
// apart; one glitched sample never counts.
static void test_debounce(void) {
    dw_button_t b = {true, -1};   // held at the boot (the wake's press)
    CHECK(!dw_debounce(&b, true, 0, 30));
    CHECK(!dw_debounce(&b, false, 50, 30));    // released: first sample
    CHECK(!dw_debounce(&b, false, 100, 30));   // a release isn't a press
    CHECK(!b.down);
    // A lone low sample between highs: no press.
    CHECK(!dw_debounce(&b, true, 150, 30));
    CHECK(!dw_debounce(&b, false, 200, 30));
    CHECK(!b.down);
    // Pressed for two samples: one press, once.
    CHECK(!dw_debounce(&b, true, 250, 30));
    CHECK(dw_debounce(&b, true, 300, 30));
    CHECK(!dw_debounce(&b, true, 350, 30));
    // Samples closer together than the debounce wait for it.
    dw_button_t c = {false, -1};
    CHECK(!dw_debounce(&c, true, 0, 30));
    CHECK(!dw_debounce(&c, true, 20, 30));
    CHECK(dw_debounce(&c, true, 30, 30));
}

// The image, then the status screen over it: a button wake later in the
// window waits for the image again.
static void test_awake_image_gone(void) {
    dw_awake_t a;
    time_t t0650 = local(2026, 12, 1, 6, 50, 0);
    dw_awake_begin(&a, &POLICY, DW_WAKE_SCHEDULE, 0, t0650, true, 0);
    dw_awake_drawn(&a, &POLICY, 60000, t0650 + 60);
    dw_awake_image_gone(&a, &POLICY, 60000, t0650 + 60, false);
    time_t kept = a.last_draw;
    CHECK(kept == 0);
    dw_awake_begin(&a, &POLICY, DW_WAKE_BUTTON, 0, local(2026, 12, 1, 7, 0, 0), true, kept);
    CHECK(a.want_draw);
    CHECK(a.deadline_ms == 20 * 60 * 1000);
}

// A 00:00-23:59 window: a timer wake at 23:55 that a press keeps up past
// midnight waits for the new day's image instead of sleeping a day.
static void test_awake_timer_past_midnight(void) {
    dw_policy_t p = POLICY;
    p.window_start_min = 0;
    p.window_end_min = 23 * 60 + 59;
    dw_awake_t a;
    time_t t2355 = local(2026, 12, 1, 23, 55, 0);
    dw_awake_begin(&a, &p, DW_WAKE_SCHEDULE, 0, t2355, true, 0);
    dw_awake_clock_set(&a, &p, 0, t2355);
    dw_awake_press(&a, &p, 2 * 60 * 1000);   // 23:57: up until 00:02
    int64_t at = 7 * 60 * 1000;               // 00:02
    CHECK(!dw_awake_may_sleep(&a, &p, at, t2355 + 7 * 60, true));
    CHECK(a.want_draw);
    CHECK(a.deadline_ms == at + (int64_t)(local(2026, 12, 2, 23, 59, 0) - (t2355 + 7 * 60)) * 1000);
}

static void test_awake_long_window(void) {
    // A 06:00-10:00 window: a scheduled wake at 06:00 waits the full four hours.
    dw_policy_t p = POLICY;
    p.window_start_min = 6 * 60;
    p.window_end_min = 10 * 60;
    dw_awake_t a;
    dw_awake_begin(&a, &p, DW_WAKE_SCHEDULE, 0, local(2026, 12, 1, 6, 0, 0), true, 0);
    CHECK(a.deadline_ms == 4LL * 3600 * 1000);
    dw_awake_begin(&a, &p, DW_WAKE_SCHEDULE, 0, local(2026, 12, 1, 9, 0, 0), true, 0);
    CHECK(a.deadline_ms == 3600LL * 1000);

    // A 00:00-23:00 window: at 21:00 tomorrow's start is three hours off, but
    // today's window is open, so the wake isn't an early one.
    p.window_start_min = 0;
    p.window_end_min = 23 * 60;
    CHECK(!dw_woke_early_for(local(2026, 12, 1, 21, 0, 0), &p, 120));
    CHECK(dw_woke_early_for(local(2026, 12, 1, 23, 30, 0), &p, 120));
    // The default window: early before it, not inside it.
    CHECK(dw_woke_early_for(local(2026, 12, 1, 6, 0, 0), &POLICY, 120));
    CHECK(!dw_woke_early_for(local(2026, 12, 1, 6, 50, 0), &POLICY, 120));
}

// A retained RTC that drifted across the window's start: a draw made before
// SNTP is dated again on the corrected clock.
static void test_awake_drift(void) {
    dw_awake_t a;
    // The RTC says 06:43 at the draw, really 06:48: the morning's image after all.
    dw_awake_begin(&a, &POLICY, DW_WAKE_SCHEDULE, 0, local(2026, 12, 1, 6, 41, 0), true, 0);
    dw_awake_drawn(&a, &POLICY, 120000, local(2026, 12, 1, 6, 43, 0));
    CHECK(a.want_draw);
    dw_awake_clock_set(&a, &POLICY, 130000, local(2026, 12, 1, 6, 48, 10));
    CHECK(a.last_draw == local(2026, 12, 1, 6, 48, 0));
    CHECK(!a.want_draw);
    CHECK(a.deadline_ms == 180000);
    CHECK(may_sleep(&a, &POLICY, 180000, local(2026, 12, 1, 6, 49, 0)));

    // The RTC says 06:47 at the draw, really 06:42: not the morning's image,
    // so the wait for it goes on to the window's end.
    dw_awake_begin(&a, &POLICY, DW_WAKE_SCHEDULE, 0, local(2026, 12, 1, 6, 45, 0), true, 0);
    dw_awake_drawn(&a, &POLICY, 120000, local(2026, 12, 1, 6, 47, 0));
    CHECK(!a.want_draw);
    dw_awake_clock_set(&a, &POLICY, 130000, local(2026, 12, 1, 6, 42, 10));
    CHECK(a.last_draw == local(2026, 12, 1, 6, 42, 0));
    CHECK(a.want_draw);
    CHECK(a.deadline_ms == 130000 + (int64_t)(37 * 60 + 50) * 1000);
    // Once SNTP has set the clock, a draw is dated on it alone.
    dw_awake_drawn(&a, &POLICY, 400000, local(2026, 12, 1, 6, 46, 40));
    CHECK(a.draw_ms == 0);
    CHECK(!a.want_draw);
    CHECK(a.deadline_ms == 460000);

    // A button wake on a drifted RTC: the draw is placed on the corrected clock too.
    dw_awake_begin(&a, &POLICY, DW_WAKE_BUTTON, 0, local(2026, 12, 1, 12, 0, 0), true, 0);
    dw_awake_drawn(&a, &POLICY, 10000, local(2026, 12, 1, 12, 0, 10));
    dw_awake_clock_set(&a, &POLICY, 20000, local(2026, 12, 1, 12, 5, 20));
    CHECK(a.last_draw == local(2026, 12, 1, 12, 5, 10));
}

// A retained draw time across a sleep, and a timer wake in a window that
// already has its image.
static void test_awake_retained(void) {
    dw_awake_t a;
    // A button wake on an RTC that says 06:47 when it's 06:40: SNTP dates the
    // draw back to 06:40, and that time is what the sleep keeps.
    dw_awake_begin(&a, &POLICY, DW_WAKE_BUTTON, 0, local(2026, 12, 1, 6, 46, 0), true, 0);
    dw_awake_drawn(&a, &POLICY, 60000, local(2026, 12, 1, 6, 47, 0));
    dw_awake_clock_set(&a, &POLICY, 70000, local(2026, 12, 1, 6, 40, 10));
    time_t kept = a.last_draw;
    CHECK(kept == local(2026, 12, 1, 6, 40, 0));
    // The wake at the window's start: that picture isn't today's.
    dw_awake_begin(&a, &POLICY, DW_WAKE_SCHEDULE, 0, local(2026, 12, 1, 6, 45, 0), true, kept);
    CHECK(a.want_draw);
    CHECK(a.deadline_ms == 35 * 60 * 1000);

    // A timer wake at 06:50 when the window's image came at 06:48: it
    // doesn't wait (nor take the fallback).
    time_t served = local(2026, 12, 1, 6, 48, 0);
    dw_awake_begin(&a, &POLICY, DW_WAKE_SCHEDULE, 0, local(2026, 12, 1, 6, 50, 0), true, served);
    CHECK(!a.want_draw);
    CHECK(a.deadline_ms == 0);
    CHECK(may_sleep(&a, &POLICY, 0, local(2026, 12, 1, 6, 50, 0)));
    // The same, with the clock known only once SNTP answers.
    dw_awake_begin(&a, &POLICY, DW_WAKE_SCHEDULE, 0, 0, false, served);
    CHECK(a.deadline_ms == 2400 * 1000);
    dw_awake_clock_set(&a, &POLICY, 5000, local(2026, 12, 1, 6, 50, 0));
    CHECK(!a.want_draw);
    CHECK(a.deadline_ms == 5000);
    // A command still keeps it its minute.
    dw_awake_command(&a, &POLICY, 6000);
    CHECK(!may_sleep(&a, &POLICY, 65999, local(2026, 12, 1, 6, 51, 0)));
    CHECK(may_sleep(&a, &POLICY, 66000, local(2026, 12, 1, 6, 51, 1)));
}

// A button's time that runs out just before the window: the board stays up
// into it rather than set a sleep the window's start would cut short.
static void test_awake_near_window(void) {
    dw_awake_t a;
    // A button at 06:39:15: its five minutes end at 06:44:15, 45 s before
    // the window. It stays up into the window, and through it.
    time_t t = local(2026, 12, 1, 6, 39, 15);
    dw_awake_begin(&a, &POLICY, DW_WAKE_BUTTON, 0, t, true, 0);
    CHECK(!a.want_draw);
    CHECK(!may_sleep(&a, &POLICY, 300000, t + 300));
    CHECK(a.want_draw);
    CHECK(a.deadline_ms == 300000 + (int64_t)(35 * 60 + 45) * 1000);
    // At 06:38 its time ends two minutes before the window: it sleeps.
    t = local(2026, 12, 1, 6, 38, 0);
    dw_awake_begin(&a, &POLICY, DW_WAKE_BUTTON, 0, t, true, 0);
    CHECK(may_sleep(&a, &POLICY, 300000, t + 300));
}

// Only an image whose rows and refresh the status screen left alone counts.
static void test_draw_track(void) {
    dw_draw_t d = {0};
    dw_draw_rows(&d);
    CHECK(dw_draw_finish(&d, true, true) == 1);
    dw_draw_rows(&d);
    CHECK(dw_draw_finish(&d, true, false) == -1);
    // The status screen mid-download: later rows don't bring it back.
    dw_draw_rows(&d);
    dw_draw_replaced(&d);
    dw_draw_rows(&d);
    CHECK(dw_draw_finish(&d, true, true) == 0);
    // Mid-refresh (rows done, the refresh not yet): still not counted.
    dw_draw_rows(&d);
    dw_draw_replaced(&d);
    CHECK(dw_draw_finish(&d, true, true) == 0);
    // The status screen between two images doesn't count against the next.
    dw_draw_replaced(&d);
    dw_draw_rows(&d);
    CHECK(dw_draw_finish(&d, true, true) == 1);
    // No refresh at all: nothing to count, and the next starts clean.
    dw_draw_rows(&d);
    CHECK(dw_draw_finish(&d, false, false) == 0);
    CHECK(!d.pending && !d.spoiled);
}

// The server's Date: a fallback for SNTP, and a check on it.
static void test_server_clock(void) {
    time_t srv = local(2026, 12, 1, 6, 50, 0);
    // None came: never.
    CHECK(!dw_use_server_clock(false, 0, 0, 120000, 60000, 600));
    // No SNTP yet: only once Wi-Fi has been up the grace.
    CHECK(!dw_use_server_clock(false, 0, srv, -1, 60000, 600));
    CHECK(!dw_use_server_clock(false, 0, srv, 59999, 60000, 600));
    CHECK(dw_use_server_clock(false, 0, srv, 60000, 60000, 600));
    // SNTP's clock within the tolerance stands; further either way, not.
    CHECK(!dw_use_server_clock(true, srv + 600, srv, 0, 60000, 600));
    CHECK(!dw_use_server_clock(true, srv - 600, srv, 0, 60000, 600));
    CHECK(dw_use_server_clock(true, srv + 601, srv, 0, 60000, 600));
    CHECK(dw_use_server_clock(true, srv - 3600, srv, 0, 60000, 600));
}

// The schedule's clock is the server's Date, else the clock slept with (when
// a Date had set it) and the time since; nothing else, so SNTP never decides.
static void test_schedule_clock(void) {
    time_t srv = local(2026, 12, 1, 6, 50, 0), slept = local(2026, 12, 1, 6, 44, 0);
    CHECK(dw_schedule_clock(0, 0, 90) == 0);           // neither: no clock (the no-clock budget)
    CHECK(dw_schedule_clock(0, slept, 90) == slept + 90);
    CHECK(dw_schedule_clock(srv, slept, 90) == srv);    // a Date wins over the clock slept with
    CHECK(dw_schedule_clock(srv, 0, 0) == srv);
}

// A timer wake's image, then a broken download's rows over it: the window
// waits for an image again until its end, not the minute after the first.
static void test_awake_image_gone_reopens(void) {
    dw_awake_t a;
    time_t t0650 = local(2026, 12, 1, 6, 50, 0);
    dw_awake_begin(&a, &POLICY, DW_WAKE_SCHEDULE, 0, t0650, true, 0);
    dw_awake_clock_set(&a, &POLICY, 0, t0650);
    dw_awake_drawn(&a, &POLICY, 1000, t0650 + 1);
    CHECK(!a.want_draw && a.deadline_ms <= 1000 + POLICY.after_draw_s * 1000);
    dw_awake_image_gone(&a, &POLICY, 5000, t0650 + 5, true);
    CHECK(a.want_draw && a.last_draw == 0);
    CHECK(a.deadline_ms == 5000 + (int64_t)(local(2026, 12, 1, 7, 20, 0) - (t0650 + 5)) * 1000);
    // Without a clock, only the marks go.
    dw_awake_t b;
    dw_awake_begin(&b, &POLICY, DW_WAKE_SCHEDULE, 0, t0650, true, 0);
    dw_awake_clock_set(&b, &POLICY, 0, t0650);
    dw_awake_drawn(&b, &POLICY, 1000, t0650 + 1);
    int64_t deadline = b.deadline_ms;
    dw_awake_image_gone(&b, &POLICY, 5000, 0, false);
    CHECK(!b.want_draw && b.deadline_ms == deadline && b.last_draw == 0);
}

int main(void) {
    setenv("TZ", "PST8PDT,M3.2.0,M11.1.0", 1);
    tzset();
    test_seconds_until();
    test_window();
    test_early();
    test_sleep_seconds();
    test_awake_schedule();
    test_awake_button();
    test_awake_long_window();
    test_awake_timer_past_midnight();
    test_awake_press_into_window();
    test_awake_clockless_draw();
    test_debounce();
    test_awake_image_gone();
    test_awake_near_window();
    test_draw_track();
    test_server_clock();
    test_schedule_clock();
    test_awake_image_gone_reopens();
    test_awake_drift();
    test_awake_retained();
    if (s_failures) {
        fprintf(stderr, "%d failure(s)\n", s_failures);
        return 1;
    }
    printf("ok\n");
    return 0;
}
