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
#include "two_pad_gestures.h"
#include <stdlib.h>

enum {
    TAP_DEBOUNCE_US = 10000,
    LIFT_DEBOUNCE_US = 24000,
    SWIPE_WINDOW_US = 180000,
    HOLD_US = 180000,
};

static int compare_u32(const void *left, const void *right)
{
    uint32_t a = *(const uint32_t *)left, b = *(const uint32_t *)right;
    return (a > b) - (a < b);
}

static uint32_t midpoint(uint32_t a, uint32_t b) { return a + (b - a) / 2; }
static uint32_t difference(uint32_t a, uint32_t b) { return a > b ? a - b : b - a; }

/* Median and MAD in native raw-count units. Reject a window containing a
 * grip transition even if the majority of its samples are quiet. */
static void learn_baseline(two_pad_gestures_t *s, const two_pad_calibration_t *cal)
{
    s->samples = 0;
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t *v = s->window[i];
        qsort(v, 32, sizeof(*v), compare_u32);
        if (v[31] - v[0] > cal->press[i] / 4) return;
        uint32_t median = midpoint(v[15], v[16]);
        for (unsigned j = 0; j < 32; ++j) v[j] = difference(v[j], median);
        qsort(v, 32, sizeof(*v), compare_u32);
        s->noise[i] = 1 + 6 * midpoint(v[15], v[16]);
        if (s->benchmark_max[i] - s->benchmark_min[i] > cal->press[i] / 4) return;
    }
    s->calibrated = true;
}

static void button_edge(muse_capacitive_frame_t *out, unsigned pad, bool down)
{
    out->events[out->count++] = pad == 0
        ? (down ? MUSE_CAPACITIVE_PAD_A_PRESS : MUSE_CAPACITIVE_PAD_A_RELEASE)
        : (down ? MUSE_CAPACITIVE_PAD_B_PRESS : MUSE_CAPACITIVE_PAD_B_RELEASE);
}

void two_pad_update(two_pad_gestures_t *s, const two_pad_calibration_t *cal, const uint32_t raw[2],
                    const uint32_t benchmark[2], int64_t now, bool gap, muse_capacitive_frame_t *out)
{
    *out = (muse_capacitive_frame_t){ .at_us = now };
    if (!s->calibrated) {
        if (gap) s->samples = 0;
        for (unsigned i = 0; i < 2; ++i) {
            if (!benchmark[i] || difference(raw[i], benchmark[i]) > cal->press[i] / 4) {
                s->samples = 0;
                return;
            }
            if (!s->samples || benchmark[i] < s->benchmark_min[i]) s->benchmark_min[i] = benchmark[i];
            if (!s->samples || benchmark[i] > s->benchmark_max[i]) s->benchmark_max[i] = benchmark[i];
            s->window[i][s->samples] = raw[i];
            s->reference[i] = benchmark[i];
        }
        if (++s->samples == 32) learn_baseline(s, cal);
        return;
    }
    uint32_t rise[2], weight[2];
    bool strong = false, visible = false;
    for (unsigned i = 0; i < 2; ++i) {
        /* Retain the reference used at onset through the final lift scan. */
        if (s->phase == PAD_IDLE) s->reference[i] = benchmark[i];
        uint32_t base = s->reference[i];
        uint32_t delta = raw[i] > base ? raw[i] - base : 0;
        rise[i] = delta > s->noise[i] ? delta - s->noise[i] : 0;
        weight[i] = (uint64_t)rise[i] * 10000 / cal->gain[i];
        strong |= rise[i] >= cal->press[i] / 2;
        visible |= rise[i] >= cal->press[i] / 3;
    }
    if (gap && s->phase == PAD_BUTTON) s->last_seen_us = now;
    if (gap && s->phase != PAD_BUTTON) {
        s->phase = PAD_WAIT_LIFT;
        s->last_seen_us = now;
    }
    if (s->phase == PAD_WAIT_LIFT) {
        if (visible) s->last_seen_us = now;
        else if (now - s->last_seen_us >= LIFT_DEBOUNCE_US) s->phase = PAD_IDLE;
        return;
    }
    if (s->phase == PAD_IDLE && !strong) return;
    if (!visible) {
        if (now - s->last_seen_us < LIFT_DEBOUNCE_US) {
            out->slider_held = true;
            out->slider_position = s->display_pos;
            return;
        }
        if (s->phase == PAD_PENDING && s->firm) {
            button_edge(out, s->origin, true);
            button_edge(out, s->origin, false);
        } else if (s->phase == PAD_BUTTON) {
            button_edge(out, s->origin, false);
        }
        s->phase = PAD_IDLE;
        return;
    }

    uint32_t position = (uint64_t)weight[1] * 10000 / (weight[0] + weight[1]);
    if (s->phase == PAD_IDLE) {
        s->origin = weight[1] > weight[0];
        s->start_pos = s->anchor_pos = s->display_pos = position;
        s->origin_peak = rise[s->origin];
        s->other_start = rise[1 - s->origin];
        s->phase = PAD_PENDING;
        s->began_us = now;
        s->firm = false;
        s->firm_since_us = -1;
        out->began = true;
    }
    s->last_seen_us = now;
    s->display_pos = (s->display_pos + position + 1) / 2;
    out->slider_held = true;
    out->slider_position = s->display_pos;
    if (s->phase == PAD_BUTTON || s->phase == PAD_SWIPE) return;

    unsigned origin = s->origin, dest = 1 - origin;
    if (rise[origin] > s->origin_peak) s->origin_peak = rise[origin];
    int travel = origin ? (int)s->start_pos - (int)position : (int)position - (int)s->start_pos;
    bool transferred = rise[dest] >= s->other_start + cal->press[dest] / 3 &&
                       rise[origin] <= s->origin_peak * 3 / 4;
    bool crossed = origin ? position <= 4500 : position >= 5500;
    if (travel >= (int)(cal->swipe_travel_pct * 100) && crossed && transferred && now - s->began_us <= SWIPE_WINDOW_US) {
        out->events[out->count++] = origin ? MUSE_CAPACITIVE_SWIPE_B_TO_A : MUSE_CAPACITIVE_SWIPE_A_TO_B;
        s->phase = PAD_SWIPE;
        return;
    }
    if (s->phase != PAD_PENDING) return;
    if (difference(position, s->anchor_pos) >= 800) {
        s->anchor_pos = position;
        s->firm_since_us = -1;
    }
    if (travel >= 1500 && rise[dest] > s->other_start + cal->press[dest] / 4) {
        s->phase = PAD_DRAG;
        return;
    }
    bool dominant = origin ? position >= 5500 : position <= 4500;
    if (dominant && rise[origin] >= cal->press[origin]) {
        if (s->firm_since_us < 0) s->firm_since_us = now;
        if (now - s->firm_since_us >= TAP_DEBOUNCE_US) s->firm = true;
        if (now - s->firm_since_us >= HOLD_US) {
            button_edge(out, origin, true);
            s->phase = PAD_BUTTON;
        }
    } else {
        s->firm_since_us = -1;
    }
}
