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

/*
 * When the AEC runs (no RTOS, host-tested). On while a reply stream is open
 * (its start to its end, the space between a reply's parts included), or
 * while the device's own sound is audible; off only after
 * AITOY_AEC_TAIL_MS with none of them (the speaker's queue and DMA drain in
 * 40 ms of it). Never off during a capture (it may come on in one: echo
 * matters more than the 10 ms it adds). At most one change per tail.
 *
 * Times are the AON clock in ms, 32 bits, compared as signed differences: a
 * write stamped on the other core after this round's clock reading counts as
 * now, not as 49 days ago.
 */

#include <stdbool.h>
#include <stdint.h>

#define AITOY_AEC_TAIL_MS 500
#define AITOY_SOUND_HOLD_MS 50      /* the device's own sound: audible this long after its last write */

/* t at or after now - hold_ms (a t after now counts). */
static inline bool aitoy_recent_ms(uint32_t now_ms, uint32_t t_ms, uint32_t hold_ms)
{
    return (int32_t)(now_ms - t_ms) < (int32_t)hold_ms;
}

typedef enum {
    AITOY_AEC_WHY_NONE,
    AITOY_AEC_WHY_REPLY,     /* on: a reply stream is open */
    AITOY_AEC_WHY_SOUND,     /* on: the device's own sound */
    AITOY_AEC_WHY_FORCED,    /* on or off: aud aec on|off */
    AITOY_AEC_WHY_QUIET,     /* off: AITOY_AEC_TAIL_MS with nothing playing */
} aitoy_aec_why_t;

typedef struct {
    uint8_t mode;        /* aitoy_aec_mode_t: 0 off, 1 on, 2 auto */
    bool volume;         /* the speaker isn't off */
    bool reply_open, sound;
    bool capture;        /* a capture runs: never off now */
} aitoy_aec_in_t;

typedef struct {
    bool on;
    bool quiet;              /* nothing active since quiet_since_ms */
    uint32_t quiet_since_ms;
    uint32_t changes;
    aitoy_aec_why_t why;     /* the latest change's */
} aitoy_aec_gate_t;

/* Each capture round: true when the decision changed (g->on, g->why). */
static inline bool aitoy_aec_gate_step(aitoy_aec_gate_t *g, const aitoy_aec_in_t *in, uint32_t now_ms)
{
    bool want;
    aitoy_aec_why_t why = AITOY_AEC_WHY_FORCED;
    if (in->mode == 0) {
        want = false;
    } else if (in->mode == 1) {
        want = true;
    } else if (in->volume && (in->reply_open || in->sound)) {
        g->quiet = false;
        want = true;
        why = in->reply_open ? AITOY_AEC_WHY_REPLY : AITOY_AEC_WHY_SOUND;
    } else if (!g->on) {
        want = false;
    } else if (in->capture) {
        want = true;   /* held through the capture; its quiet still counts */
        if (!g->quiet) {
            g->quiet = true;
            g->quiet_since_ms = now_ms;
        }
    } else {
        if (!g->quiet) {
            g->quiet = true;
            g->quiet_since_ms = now_ms;
        }
        want = aitoy_recent_ms(now_ms, g->quiet_since_ms, AITOY_AEC_TAIL_MS);
        why = AITOY_AEC_WHY_QUIET;
    }
    if (want == g->on) {
        return false;
    }
    g->on = want;
    g->quiet = false;
    g->changes++;
    g->why = why;
    return true;
}

static inline const char *aitoy_aec_why_name(aitoy_aec_why_t why)
{
    switch (why) {
    case AITOY_AEC_WHY_REPLY: return "a reply is playing";
    case AITOY_AEC_WHY_SOUND: return "the device's sound";
    case AITOY_AEC_WHY_FORCED: return "aud aec";
    case AITOY_AEC_WHY_QUIET: return "500 ms with nothing playing";
    default: return "";
    }
}
