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

#include "daily_wake_core.h"

#include <string.h>

// The local time `minute_of_day` on the day `day_offset` days after `now`'s
// local date. mktime with tm_isdst = -1 picks the offset in force then.
static time_t local_at(time_t now, int minute_of_day, int day_offset) {
    struct tm tm;
    if (!localtime_r(&now, &tm)) return (time_t)-1;
    tm.tm_mday += day_offset;
    tm.tm_hour = minute_of_day / 60;
    tm.tm_min = minute_of_day % 60;
    tm.tm_sec = 0;
    tm.tm_isdst = -1;
    return mktime(&tm);
}

int64_t dw_seconds_until(time_t now, int minute_of_day) {
    if (minute_of_day < 0 || minute_of_day >= 24 * 60) return -1;
    time_t t = local_at(now, minute_of_day, 0);
    if (t == (time_t)-1) return -1;
    if (t <= now) t = local_at(now, minute_of_day, 1);
    if (t == (time_t)-1 || t <= now) return -1;
    return (int64_t)(t - now);
}

bool dw_in_window(time_t now, int start_min, int end_min) {
    struct tm tm;
    if (!localtime_r(&now, &tm)) return false;
    int m = tm.tm_hour * 60 + tm.tm_min;
    return m >= start_min && m < end_min;
}

bool dw_woke_early(time_t now, int start_min, int slack_s, int max_early_s) {
    int64_t until = dw_seconds_until(now, start_min);
    return until > slack_s && until <= max_early_s;
}

bool dw_woke_early_for(time_t now, const dw_policy_t *p, int slack_s) {
    // Inside today's window (a long one can end within early_max_s of
    // tomorrow's start): not early, the window is open.
    return !dw_in_window(now, p->window_start_min, p->window_end_min)
           && dw_woke_early(now, p->window_start_min, slack_s, p->early_max_s);
}

int64_t dw_sleep_seconds(time_t now, bool clock_known, int start_min, int drift_pct, int min_margin_s,
                         int min_sleep_s, int retry_s) {
    if (!clock_known) return retry_s;
    int64_t until = dw_seconds_until(now, start_min);
    if (until < 0) return retry_s;
    int64_t margin = until * drift_pct / 100;
    if (margin < min_margin_s) margin = min_margin_s;
    int64_t s = until - margin;
    // Too close to bother with a margin: sleep the whole gap (a wake a little
    // late is fine; the window is longer than the drift over a short sleep).
    if (s < min_sleep_s) s = until < min_sleep_s ? min_sleep_s : until;
    return s;
}

static int64_t max64(int64_t a, int64_t b) { return a > b ? a : b; }
static int64_t min64(int64_t a, int64_t b) { return a < b ? a : b; }

static void apply_clock(dw_awake_t *a, const dw_policy_t *p, int64_t now_ms, time_t wall);

// Whether the window that starts at `window_start` already has its image.
static bool window_has_image(const dw_awake_t *a, const dw_policy_t *p, time_t window_start) {
    if (!a->last_draw || window_start == (time_t)-1) return false;
    time_t window_end = local_at(window_start, p->window_end_min, 0);
    return a->last_draw >= window_start && (window_end == (time_t)-1 || a->last_draw < window_end);
}

void dw_awake_begin(dw_awake_t *a, const dw_policy_t *p, dw_wake_t why, int64_t now_ms, time_t wall,
                    bool clock_known, time_t last_draw) {
    memset(a, 0, sizeof(*a));
    a->why = why;
    a->last_draw = last_draw;
    if (why == DW_WAKE_SCHEDULE) {
        a->want_draw = true;
        a->deadline_ms = now_ms + (int64_t)p->schedule_fallback_s * 1000;
    } else {
        // A button wake or a restart: someone is at the board.
        a->deadline_ms = now_ms;
        a->user_until_ms = now_ms + (int64_t)p->button_awake_s * 1000;
    }
    if (clock_known) apply_clock(a, p, now_ms, wall);
}

void dw_awake_press(dw_awake_t *a, const dw_policy_t *p, int64_t now_ms) {
    a->user_until_ms = max64(a->user_until_ms, now_ms + (int64_t)p->button_awake_s * 1000);
}

void dw_awake_command(dw_awake_t *a, const dw_policy_t *p, int64_t now_ms) {
    a->command_until_ms = max64(a->command_until_ms, now_ms + (int64_t)p->after_command_s * 1000);
}

// The image the wake was waiting for came at uptime `drawn_ms`: up for
// after_draw_s more from then.
static void end_wait(dw_awake_t *a, const dw_policy_t *p, int64_t drawn_ms) {
    if (!a->want_draw) return;
    a->want_draw = false;
    a->deadline_ms = min64(a->deadline_ms, drawn_ms + (int64_t)p->after_draw_s * 1000);
}

// An image drawn at uptime `drawn_ms` in the window: if the wake was waiting
// for it, the wait ends a minute after; if no wait was set (a press or a
// clockless start carried the wake into the window) and it's the window's
// first image, the board still stays that minute.
static void drawn_in_window(dw_awake_t *a, const dw_policy_t *p, int64_t drawn_ms, bool first) {
    if (a->want_draw) {
        end_wait(a, p, drawn_ms);
    } else if (first) {
        a->deadline_ms = max64(a->deadline_ms, drawn_ms + (int64_t)p->after_draw_s * 1000);
    }
}

// Whether `at`, in the window, would be that window's first image.
static bool first_in_window(const dw_awake_t *a, const dw_policy_t *p, time_t at) {
    return !window_has_image(a, p, local_at(at, p->window_start_min, 0));
}

void dw_awake_drawn(dw_awake_t *a, const dw_policy_t *p, int64_t now_ms, time_t wall) {
    // Until the server's Date has confirmed the clock, a retained one can be minutes off:
    // the uptime is kept too, and dw_awake_clock_set() dates the draw again.
    if (!a->synced) a->draw_ms = now_ms;
    if (wall) {
        bool in_window = dw_in_window(wall, p->window_start_min, p->window_end_min);
        bool first = in_window && first_in_window(a, p, wall);
        a->last_draw = wall;
        // Not the window's image: keep waiting for it.
        if (!in_window) return;
        drawn_in_window(a, p, now_ms, first);
        return;
    }
    end_wait(a, p, now_ms);
}

// Seconds until the board should give up waiting for the morning image: the
// window's end if it's open now, or through the whole window if it opens
// within `reach_s`. NO_WINDOW: none open or that near. SERVED: there is one,
// but it already has its image.
#define NO_WINDOW (-1)
#define SERVED (-2)
static int64_t window_wait_s(const dw_awake_t *a, const dw_policy_t *p, time_t wall, int64_t reach_s) {
    int64_t to_start = dw_seconds_until(wall, p->window_start_min);
    if (to_start < 0) return NO_WINDOW;
    time_t start = (time_t)-1;
    if (dw_in_window(wall, p->window_start_min, p->window_end_min)) {
        start = local_at(wall, p->window_start_min, 0);
    } else if (to_start <= reach_s) {
        start = wall + to_start;
    }
    if (start == (time_t)-1) return NO_WINDOW;
    if (window_has_image(a, p, start)) return SERVED;
    time_t end = local_at(start, p->window_end_min, 0);
    return end == (time_t)-1 || end <= wall ? NO_WINDOW : (int64_t)(end - wall);
}

// The wall clock is `wall` now: the waits are worked out again from it alone.
static void apply_clock(dw_awake_t *a, const dw_policy_t *p, int64_t now_ms, time_t wall) {
    if (a->why == DW_WAKE_SCHEDULE) {
        // The clock is now right: the window's end replaces the guess (unless
        // the window already has its image), or, for a late wake past the
        // window that's still waiting, the fallback.
        int64_t wait_s = window_wait_s(a, p, wall, p->early_max_s);
        if (wait_s > 0) {
            a->want_draw = true;
            a->deadline_ms = now_ms + wait_s * 1000;
        } else if (wait_s == SERVED && a->want_draw) {
            // A wake in (or just before) a window whose image came already:
            // nothing to wait for.
            a->want_draw = false;
            a->deadline_ms = min64(a->deadline_ms, now_ms);
        } else if (a->want_draw && a->synced) {
            // The Date says the window has closed (a late wake): nothing more
            // will come, so no fallback wait.
            a->want_draw = false;
            a->deadline_ms = min64(a->deadline_ms, now_ms);
        } else if (a->want_draw) {
            // Only a retained clock says so: the fallback, until a Date comes.
            a->deadline_ms = now_ms + (int64_t)p->schedule_fallback_s * 1000;
        }
        return;
    }
    // Recomputed from this clock alone: a wait worked out from an earlier,
    // wrong clock doesn't stand. A button's or a command's time is the reach.
    int64_t reach_s = (max64(a->user_until_ms, a->command_until_ms) - now_ms) / 1000;
    int64_t wait_s = window_wait_s(a, p, wall, reach_s > 0 ? reach_s : 0);
    if (wait_s > 0) {
        a->want_draw = true;
        a->deadline_ms = now_ms + wait_s * 1000;
    } else if (a->want_draw) {
        a->want_draw = false;
        a->deadline_ms = now_ms;
    }
}

void dw_awake_clock_set(dw_awake_t *a, const dw_policy_t *p, int64_t now_ms, time_t wall) {
    // A draw made before the Date, with no clock or a retained one that may have
    // drifted, now dated on the right clock: this wake's draw is the latest,
    // so it replaces the guess. If that puts it in the window, it was the
    // image the wake was waiting for; if not, the wait goes on.
    if (a->draw_ms) {
        time_t at = wall - (time_t)((now_ms - a->draw_ms) / 1000);
        bool in_window = dw_in_window(at, p->window_start_min, p->window_end_min);
        bool first = in_window && first_in_window(a, p, at);
        a->last_draw = at;
        if (in_window) drawn_in_window(a, p, a->draw_ms, first);
        a->draw_ms = 0;
    }
    a->synced = true;
    apply_clock(a, p, now_ms, wall);
}

bool dw_awake_may_sleep(dw_awake_t *a, const dw_policy_t *p, int64_t now_ms, time_t wall, bool clock_known) {
    if (now_ms < a->deadline_ms || !dw_awake_quiet(a, now_ms)) return false;
    // The window opened while a press kept it up (a timer wake's too: a press
    // can carry one past midnight into the next day's window), or opens
    // sooner than a sleep could last, and nothing has come yet.
    if (clock_known) {
        int64_t wait_s = window_wait_s(a, p, wall, p->near_window_s);
        if (wait_s > 0) {
            a->want_draw = true;
            a->deadline_ms = now_ms + wait_s * 1000;
            return false;
        }
    }
    return true;
}

bool dw_debounce(dw_button_t *b, bool down, int64_t now_ms, int debounce_ms) {
    if (down == b->down) {
        b->since_ms = -1;   // a glitch that came back is forgotten
        return false;
    }
    if (b->since_ms < 0) {
        b->since_ms = now_ms;   // the first sample of the new level
        return false;
    }
    if (now_ms - b->since_ms < debounce_ms) return false;
    b->down = down;
    b->since_ms = -1;
    return down;
}

void dw_awake_image_gone(dw_awake_t *a, const dw_policy_t *p, int64_t now_ms, time_t wall, bool clock_known) {
    a->last_draw = 0;
    a->draw_ms = 0;
    // The window it served has no image again: its wait opens again, as at
    // the start of the wake (a timer wake's shortened deadline doesn't stand).
    if (clock_known) apply_clock(a, p, now_ms, wall);
}

bool dw_awake_quiet(const dw_awake_t *a, int64_t now_ms) {
    return now_ms >= a->user_until_ms && now_ms >= a->command_until_ms;
}

time_t dw_schedule_clock(time_t server, time_t slept_with, int64_t since_s) {
    if (server) return server;
    return slept_with ? slept_with + (time_t)since_s : 0;
}

bool dw_use_server_clock(bool synced, time_t clock, time_t server, int64_t wifi_ms, int64_t grace_ms,
                         int tolerance_s) {
    if (!server) return false;
    if (!synced) return wifi_ms >= grace_ms;
    int64_t off = (int64_t)clock - (int64_t)server;
    return off > tolerance_s || off < -tolerance_s;
}

void dw_draw_rows(dw_draw_t *d) {
    d->pending = true;
}

void dw_draw_replaced(dw_draw_t *d) {
    if (d->pending) d->spoiled = true;
}

int dw_draw_finish(dw_draw_t *d, bool refreshed, bool ok) {
    int shown = !refreshed || d->spoiled ? 0 : ok ? 1 : -1;
    d->pending = d->spoiled = false;
    return shown;
}
