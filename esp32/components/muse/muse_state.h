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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(__has_include) && __has_include("sdkconfig.h")
#include "sdkconfig.h"   /* the board picks MUSE_CAPTION_MAX; host tests build without one */
#endif

/*
 * Shared state between the voice pipeline (writer) and the UI (reader).
 * Scalars are plain word-sized stores; the caption is guarded by a spinlock.
 */

typedef enum {
    MUSE_MODE_BOOT = 0,
    MUSE_MODE_IDLE,
    MUSE_MODE_LISTENING,
    MUSE_MODE_THINKING,
    MUSE_MODE_SPEAKING,
    MUSE_MODE_ERROR,
    MUSE_MODE_OFF,       /* powering down */
    MUSE_MODE_COUNT,
} muse_mode_t;

typedef struct {
    int battery_pct;   /* -1 when no battery is connected, or when battery_pct_unknown */
    int battery_mv;    /* 0 when the board can't measure it */
    bool charging;
    bool usb;
    /* The charger reports charge done (its done or termination status), on
     * boards whose muse_board_t.charged is MUSE_CHARGED_DONE
     * (muse_charged.h). Never derived from the percentage. */
    bool charge_done;
    /* What a fuel gauge adds (the ESP-Mosaico's BQ27220); 0 / false where the
     * board can't measure it. For report_battery_status. */
    bool has_current;
    int current_100ua;    /* negative discharging */
    bool has_temp;
    int temp_c;
    int remaining_mah, full_mah;
    /* A battery is connected but this reading has no percentage for it
     * (battery_pct -1): the gauge off, or a read that failed. Set only by a
     * reader that can tell the two apart (muse_pmu_read_power_gauged); false
     * elsewhere. Last, so a board's positional reading keeps its meaning. */
    bool battery_pct_unknown;
} muse_power_t;

void muse_state_init(void);

void muse_state_set_mode(muse_mode_t mode);
muse_mode_t muse_state_mode(float *secs_in_mode);

/* The turn on now is the gadget's own: its talk press started it
 * (the panel stays lit through its thinking and responding until it's done;
 * a phone's turn alone never wakes or holds the panel). The voice task sets
 * it as a press's turn starts and clears it for a client's start_mic; a
 * mode back to idle, boot or off clears it. */
void muse_state_set_own_turn(bool own);
bool muse_state_own_turn(void);

/* Live audio level (mic while listening, playback while speaking), 0..1. */
void muse_state_set_level(float level);
float muse_state_level(void);

/* Progress of the current phase (recording length or playback), 0..1. */
void muse_state_set_progress(float progress);
float muse_state_progress(void);

/* Room for a page of reply text; longer captions are cut short. A static
 * that holds one takes MUSE_CAPTION_BSS. */
#if CONFIG_MUSE_BOARD_WXM_WG1200
#include "esp_attr.h"
#define MUSE_CAPTION_MAX 1600               /* its 480 px screen reads replies in a small font */
#define MUSE_CAPTION_BSS EXT_RAM_BSS_ATTR   /* and pages that size stay out of internal RAM */
#else
#define MUSE_CAPTION_MAX 400
#define MUSE_CAPTION_BSS
#endif

void muse_state_set_caption(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* The same, as a new write even of the text already shown, and returns its
 * token (never 0): muse_state_replace_caption() takes it. */
uint32_t muse_state_set_caption_owned(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Replaces the caption with text (translated as a caption is; "" clears it)
 * only while the write token names is still the one shown, checked and
 * replaced in one step under the caption's lock. Returns whether it did. */
bool muse_state_replace_caption(uint32_t token, const char *text);
/* Copies the caption if it changed since *version; returns true on change. */
bool muse_state_caption(char *out, size_t out_len, uint32_t *version);

/* A transient hint caption: cleared once MUSE_HINT_MS passes, counted from
 * when a display first has it on show (muse_state_caption_shown), so a hint
 * set while something covers the caption line still shows whole. Plain
 * captions (replies, status) never expire; a hint set replaces any
 * caption, and any later plain caption cancels the pending expiry. */
#define MUSE_HINT_MS 5000
void muse_state_set_hint(const char *text);
/* Like a hint, with a caller-selected lifetime. A new caption cancels it. */
void muse_state_set_hint_for(const char *text, uint32_t duration_ms);
/* Whether the caption is a hint that hasn't expired yet (or hasn't shown). */
bool muse_state_hint_pending(void);
/* A display with the caption on show this frame: starts a pending hint's
 * stay. Idempotent; any task. */
void muse_state_caption_shown(void);
/* Whether the line's caption is an owner's (set_caption_owned): one that
 * must stay on show, which research activity never covers. */
bool muse_state_caption_is_owned(void);
/* How many times a caption has been written, the same text included. */
uint32_t muse_state_caption_writes(void);

/*
 * What Muse itself is doing, from the chat stream's agent.status: the face
 * shows it in place of Ready while no turn is running, so a request from the
 * phone or a scheduled task shows on the gadget too.
 */
typedef enum {
    MUSE_PRESENCE_UNKNOWN,      /* not connected, or no status yet: Ready */
    MUSE_PRESENCE_IDLE,         /* online: Ready */
    MUSE_PRESENCE_BUSY,         /* responding, working, making something, ... */
    MUSE_PRESENCE_APPROVAL,     /* an action waits for the owner's OK */
    MUSE_PRESENCE_NO_CREDITS,
} muse_presence_t;

/* The server's label, already in the owner's language, kept to whole
 * characters ("Searching weather"; "" when it sent none). */
#define MUSE_PRESENCE_TEXT_MAX 64

/* An agent.status activity_code. Codes the firmware doesn't know are busy, as
 * the API asks; no code at all is unknown. */
static inline muse_presence_t muse_presence_from_code(const char *code)
{
    if (!code || !code[0]) return MUSE_PRESENCE_UNKNOWN;
    if (!strcmp(code, "online") || !strcmp(code, "idle")) return MUSE_PRESENCE_IDLE;
    if (!strcmp(code, "needs_approval")) return MUSE_PRESENCE_APPROVAL;
    if (!strcmp(code, "out_of_credits")) return MUSE_PRESENCE_NO_CREDITS;
    return MUSE_PRESENCE_BUSY;
}

/* Sets Muse's status. An approval wakes the screen, once, on a face that
 * shows the status: not again for a reconnect that finds one still pending. */
void muse_state_set_presence(muse_presence_t presence, const char *text);
/* Set by the UI: whether its face shows the status. A face that doesn't (the
 * v1.0 home, the e-paper UI) never wakes for an approval it can't show. */
void muse_state_show_presence(bool shown);
/* Copies the status and its label if either changed since *version; returns
 * true on change. */
bool muse_state_presence(muse_presence_t *presence, char *text, size_t text_len, uint32_t *version);

/* How much reply text the screen shows at once, set by the UI: lines of up to
 * `cols` characters. The replies are wrapped and paged to fit. A screen that
 * draws CJK larger than its other caption text sets a page for replies with CJK
 * in them too, and one with its accented letters' font (muse_text_has_latin)
 * for replies with those; without one they get the usual page. */
void muse_state_set_page(int cols, int lines);
void muse_state_set_cjk_page(int cols, int lines);
void muse_state_set_latin_page(int cols, int lines);
/* The page for `text`. */
void muse_state_page(const char *text, int *cols, int *lines);

void muse_state_set_power(const muse_power_t *power);
/* A power reading that failed: no USB known until the next good one
 * (muse_state_usb_hold); the last good reading stays muse_state_power(). */
void muse_state_set_power_unknown(void);
muse_power_t muse_state_power(void);
/* A battery and no USB power (charger or computer), or a bench nap's as-if
 * battery (below). Power saving asleep (the voice task resting, the display
 * paused, the Wi-Fi nap) is only for then; a change nudges
 * (muse_state_wait_awake). Never for cutting power: muse_state_on_battery_real. */
bool muse_state_on_battery(void);
/* Really on battery: a battery and no USB power, whatever a bench nap says.
 * Everything that cuts power (a power-off a board only allows on battery, the
 * low-battery shutdown) goes by this, so a nap on USB makes the gadget
 * behave as on battery but never power itself off. */
bool muse_state_on_battery_real(void);
/* Bench tests over USB (">nap"): count as on battery until turned off, or
 * for MUSE_AS_IF_BATTERY_US at most (logged), so a bench that lost the
 * device gets it back. */
void muse_state_set_as_if_battery(bool on);
/* USB keeps the screen on (muse_board_t.screen_on_external_power): the
 * latest reading succeeded and showed USB, and no bench nap says battery;
 * one state, under one lock. */
bool muse_state_usb_hold(void);

/* ---- the pieces above as plain C (host tests) ---- */

#define MUSE_AS_IF_BATTERY_US (10LL * 60 * 1000000)   /* a bench nap's as-if battery ends by itself */

typedef struct {
    bool on;
    int64_t until_us;
} muse_as_if_t;

static inline void muse_as_if_set(muse_as_if_t *a, bool on, int64_t now_us)
{
    a->on = on;
    if (on) {
        a->until_us = now_us + MUSE_AS_IF_BATTERY_US;
    }
}

/* Still on at now_us. Its time run out, it goes off; *expired says it did just now. */
static inline bool muse_as_if_on(muse_as_if_t *a, int64_t now_us, bool *expired)
{
    *expired = a->on && now_us >= a->until_us;
    if (*expired) {
        a->on = false;
    }
    return a->on;
}

static inline bool muse_power_real_battery(const muse_power_t *p)
{
    return !p->usb && (p->battery_pct >= 0 || p->battery_pct_unknown);
}

/* A software power-off may go ahead: not on a board whose latch USB holds on
 * (power_off_battery_only, the ESP-Mosaico) unless it's really on battery. */
static inline bool muse_power_off_ok(bool battery_only, const muse_power_t *p)
{
    return !battery_only || muse_power_real_battery(p);
}

/* Any user interaction: keeps Muse awake. */
void muse_state_poke(void);
/* Called on every poke (a touch, a key, a wake, a call): the BLE link
 * policy's actions. Any task; keep it cheap. */
void muse_state_set_poke_listener(void (*fn)(void));
float muse_state_idle_secs(void);

/* Screen sleep (display dark, rendering paused). Waking also pokes. */
void muse_state_set_asleep(bool asleep);
/* Display > Sleep now on a board USB keeps on: asleep, unless
 * muse_state_usb_hold(), checked and set in one step against the USB
 * readings. Returns whether it went to sleep. */
bool muse_state_sleep_unless_usb(void);
bool muse_state_asleep(void);
/* For a task with nothing to do asleep: returns once awake, nudged
 * (muse_state_nudge, which doesn't wake the screen) or timeout_ms passes. */
void muse_state_wait_awake(uint32_t timeout_ms);
void muse_state_nudge(void);

/* A reply from Muse arrived: wakes the screen and flashes it twice
 * (muse_state_flash_level, read by the UI each frame). */
void muse_state_flash(void);
float muse_state_flash_level(void);   /* 0..1, 0 when no flash is running */

/* Touch/pet reaction. */
void muse_state_make_happy(void);
float muse_state_happiness(void);
/* Counts muse_state_make_happy calls: each one restarts the avatar's bounce,
 * whichever control took the tap. */
uint32_t muse_state_happy_seq(void);
