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

const two_pad_policy_t two_pad_default_policy = {
    .freeze = 125, .contact = 250, .button = 500, .steady_tolerance = 150,
    .dominance = 600, .motion_travel = 150, .crossing_travel = 250,
    .button_scans = 2, .hold_us = 350000, .tap_max_us = 500000,
    .flick_us = 300000, .lift_us = 40000,
    .settle_us = 15000000, /* past the longest hold any control uses (a voice note's 15 s) */
};

enum { PAD_A, PAD_B, NO_PAD, SCALE = 1000 };
enum { BOTH_PADS = (1u << PAD_A) | (1u << PAD_B) };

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
        if (v[31] - v[0] > cal->active_threshold[i] / 4) return;
        uint32_t median = midpoint(v[15], v[16]);
        for (unsigned j = 0; j < 32; ++j) v[j] = difference(v[j], median);
        qsort(v, 32, sizeof(*v), compare_u32);
        s->noise[i] = 1 + 6 * midpoint(v[15], v[16]);
        if (s->benchmark_max[i] - s->benchmark_min[i] > cal->active_threshold[i] / 4) return;
    }
    s->calibrated = true;
}

static void collect_quiet_scan(two_pad_gestures_t *s, const two_pad_calibration_t *cal,
                               const uint32_t raw[2], const uint32_t benchmark[2], bool gap)
{
    if (gap) s->samples = 0;
    for (unsigned i = 0; i < 2; ++i) {
        if (difference(raw[i], benchmark[i]) > cal->active_threshold[i] / 4) {
            s->samples = 0;
            return;
        }
        if (!s->samples || benchmark[i] < s->benchmark_min[i]) s->benchmark_min[i] = benchmark[i];
        if (!s->samples || benchmark[i] > s->benchmark_max[i]) s->benchmark_max[i] = benchmark[i];
        s->window[i][s->samples] = raw[i];
        s->reference[i] = benchmark[i];
    }
    if (++s->samples == 32) learn_baseline(s, cal);
}

typedef struct {
    unsigned strength[2], strongest, position, side;
} pad_signal_t;

/* Measure against the last quiet reference. The filter may follow a finger during contact. */
static pad_signal_t measure(const two_pad_gestures_t *s, const two_pad_calibration_t *cal,
                            const two_pad_policy_t *p, const uint32_t raw[2])
{
    pad_signal_t m = { .side = NO_PAD };
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t rise = raw[i] > s->reference[i] ? raw[i] - s->reference[i] : 0;
        if (rise > s->noise[i]) {
            uint64_t normalized = (uint64_t)(rise - s->noise[i]) * SCALE / cal->gain[i];
            m.strength[i] = normalized > UINT16_MAX ? UINT16_MAX : (unsigned)normalized;
        }
        if (m.strength[i] > m.strongest) m.strongest = m.strength[i];
    }
    if (m.strongest >= p->contact) {
        unsigned total = m.strength[PAD_A] + m.strength[PAD_B];
        m.position = SCALE * m.strength[PAD_B] / total;
        if (m.position >= p->dominance) m.side = PAD_B;
        if (SCALE - m.position >= p->dominance) m.side = PAD_A;
    }
    return m;
}

static void follow_quiet_benchmark(two_pad_gestures_t *s, const uint32_t raw[2],
                                  const uint32_t benchmark[2], const two_pad_calibration_t *cal,
                                  const two_pad_policy_t *p)
{
    for (unsigned i = 0; i < 2; ++i) {
        unsigned pad = 1u << i;
        if (benchmark[i] > s->reference[i] && benchmark[i] > raw[i]) {
            uint32_t lag = benchmark[i] - raw[i];
            /* After a button gesture even a small residual rise can mask the next tap. */
            if ((s->benchmark_lag_pads & pad) ? lag > s->noise[i]
                    : (uint64_t)lag * SCALE >= (uint64_t)cal->gain[i] * p->freeze) continue;
        }
        s->reference[i] = benchmark[i];
        s->benchmark_lag_pads &= ~pad;
    }
}

static void begin_contact(two_pad_gestures_t *s, const pad_signal_t *m, int64_t now)
{
    /* A centered onset can establish a later direction, but never a button. */
    s->phase = m->side == NO_PAD ? PAD_DRAG : PAD_PENDING;
    s->origin = NO_PAD;
    s->first_qualified_us = now;
    s->firm_scans = 0;
    s->tap_qualified = false;
    s->absorbed_since_us = -1;
    s->display_pos = m->position * (MUSE_CAPACITIVE_POSITION_MAX / SCALE);
}

/* Express travel toward the opposite pad, identically in both directions.
 * A changing ratio alone can be produced by lifting one stationary finger.
 * Require the receiving pad to gain signal as well. */
static void track_motion(two_pad_gestures_t *s, const two_pad_policy_t *p, const pad_signal_t *m)
{
    if (s->phase == PAD_REVERSED) return;
    if (s->origin == NO_PAD) {
        if (m->side == NO_PAD) return;
        s->origin = m->side;
        s->start_position = m->position;
        s->destination_at_start = m->strength[1 - s->origin];
        s->furthest_position = s->origin == PAD_A ? m->position : SCALE - m->position;
        s->origin_at_furthest = m->strength[s->origin];
        return;
    }
    unsigned dest = 1 - s->origin;
    unsigned pos = dest == PAD_B ? m->position : SCALE - m->position;
    unsigned start = dest == PAD_B ? s->start_position : SCALE - s->start_position;
    if (pos > s->furthest_position) {
        s->furthest_position = pos;
        s->origin_at_furthest = m->strength[s->origin];
    }
    if (s->furthest_position >= pos + p->motion_travel &&
        m->strength[s->origin] >= s->origin_at_furthest + p->freeze &&
        s->phase != PAD_PENDING) {
        s->phase = PAD_REVERSED;
        return;
    }
    if (pos < start + p->motion_travel ||
        m->strength[dest] < s->destination_at_start + p->freeze) return;
    if (s->phase == PAD_PENDING) s->phase = PAD_DRAG;
    if (m->side == dest && m->strength[dest] >= p->contact && pos >= start + p->crossing_travel)
        s->phase = PAD_CROSSED;
}

static void button_edge(muse_capacitive_frame_t *out, unsigned pad, bool down)
{
    out->events[out->count++] = pad == 0
        ? (down ? MUSE_CAPACITIVE_PAD_A_PRESS : MUSE_CAPACITIVE_PAD_A_RELEASE)
        : (down ? MUSE_CAPACITIVE_PAD_B_PRESS : MUSE_CAPACITIVE_PAD_B_RELEASE);
}

/* A tap needs consecutive firm scans. A live press additionally needs a plateau:
 * a finger still loading an electrode during a slow pass can look like a hold. */
static void track_button(two_pad_gestures_t *s, const two_pad_policy_t *p, const pad_signal_t *m,
                         int64_t now, muse_capacitive_frame_t *out)
{
    if (s->origin == NO_PAD || m->side != s->origin || m->strength[s->origin] < p->button) {
        s->firm_scans = 0;
        return;
    }
    unsigned strength = m->strength[s->origin];
    if (!s->firm_scans || difference(s->steady_strength, strength) >= p->steady_tolerance) {
        s->steady_strength = strength;
        s->steady_since_us = now;
    }
    if (s->firm_scans < p->button_scans) ++s->firm_scans;
    if (s->firm_scans < p->button_scans) return;
    s->tap_qualified = true;
    if (now - s->steady_since_us >= p->hold_us) {
        button_edge(out, s->origin, true);
        out->press_at_us = s->first_qualified_us;
        s->phase = PAD_BUTTON;
    }
}

static void report_lift(two_pad_gestures_t *s, const two_pad_policy_t *p,
                        muse_capacitive_frame_t *out)
{
    int64_t duration = s->last_qualified_us - s->first_qualified_us;
    if (s->phase == PAD_BUTTON) {
        s->benchmark_lag_pads = BOTH_PADS;
        button_edge(out, s->origin, false);
    } else if (s->phase == PAD_PENDING && s->tap_qualified && duration < p->tap_max_us) {
        s->benchmark_lag_pads |= 1u << s->origin;
        button_edge(out, s->origin, true);
        button_edge(out, s->origin, false);
    } else if (s->phase == PAD_CROSSED && duration <= p->flick_us) {
        out->events[out->count++] = s->origin == PAD_A ? MUSE_CAPACITIVE_SWIPE_A_TO_B
                                                       : MUSE_CAPACITIVE_SWIPE_B_TO_A;
    }
}

static bool public_contact(two_pad_phase_t phase)
{
    return phase != PAD_IDLE && phase != PAD_APPROACH && phase != PAD_WAIT_LIFT;
}

void two_pad_update(two_pad_gestures_t *s, const two_pad_calibration_t *cal,
                    const two_pad_policy_t *p, const uint32_t raw[2], const uint32_t benchmark[2],
                    int64_t now, bool gap, muse_capacitive_frame_t *out)
{
    *out = (muse_capacitive_frame_t){ .at_us = now };
    bool valid = raw[0] && raw[1] && benchmark[0] && benchmark[1];
    if (!s->calibrated) {
        if (valid) collect_quiet_scan(s, cal, raw, benchmark, gap);
        else s->samples = 0;
        return;
    }
    if (gap || !valid) {
        s->quiet_since_us = -1;
        s->absorbed_since_us = -1;
        /* Cancel reported gestures that have not committed a button hold. */
        if (public_contact(s->phase) && s->phase != PAD_BUTTON) s->phase = PAD_WAIT_LIFT;
    }
    out->slider_held = public_contact(s->phase);
    if (out->slider_held) out->slider_position = s->display_pos;
    if (!valid) return;

    pad_signal_t m = measure(s, cal, p, raw);
    if (s->phase == PAD_IDLE && m.strongest < p->freeze) {
        follow_quiet_benchmark(s, raw, benchmark, cal, p);
        return;
    }
    if (s->phase == PAD_IDLE) {
        s->phase = PAD_APPROACH;
        s->quiet_since_us = -1;
    }
    /* The benchmark follows anything under the controller's threshold: a moved
     * idle level, or a finger resting lightly. Agreement clears an approach
     * or a cancelled gesture at once. A reported contact otherwise lifts
     * against the frozen reference, and ends once agreement outlasts any hold. */
    bool absorbed = difference(raw[0], benchmark[0]) <= s->noise[0] &&
        difference(raw[1], benchmark[1]) <= s->noise[1];
    if (!absorbed || !public_contact(s->phase)) s->absorbed_since_us = -1;
    else if (s->absorbed_since_us < 0) s->absorbed_since_us = now;
    bool settled = absorbed &&
        (s->phase == PAD_APPROACH ? m.strongest < p->contact
         : s->phase == PAD_WAIT_LIFT || now - s->absorbed_since_us >= p->settle_us);
    bool quiet = m.strongest < p->freeze || settled;
    /* A button belongs to its own pad and needed a button-strength press:
     * it lets go once that pad falls below contact strength, above both a
     * touched neighbour's pickup and a small idle shift. What remains on
     * the pads then ends unreported. */
    bool button_lifted = s->phase == PAD_BUTTON && m.strength[s->origin] < p->contact;
    if (quiet || button_lifted) {
        s->firm_scans = 0;
        if (s->quiet_since_us < 0) s->quiet_since_us = now;
        if (now - s->quiet_since_us >= p->lift_us) {
            report_lift(s, p, out);
            if (quiet) follow_quiet_benchmark(s, raw, benchmark, cal, p);
            s->phase = quiet ? PAD_IDLE : PAD_WAIT_LIFT;
            out->slider_held = false;
            out->slider_position = 0;
        }
        return;
    }
    s->quiet_since_us = -1;
    if (s->phase == PAD_WAIT_LIFT) return;
    if (m.strongest < p->contact) {
        s->firm_scans = 0;
        return;
    }
    if (s->phase == PAD_APPROACH) {
        begin_contact(s, &m, now);
        out->began = true;
    }
    s->last_qualified_us = now;
    uint32_t position = m.position * (MUSE_CAPACITIVE_POSITION_MAX / SCALE);
    s->display_pos = (s->display_pos + position + 1) / 2;
    out->slider_held = true;
    out->slider_position = s->display_pos;
    if (s->phase == PAD_BUTTON) return;
    track_motion(s, p, &m);
    if (s->phase == PAD_PENDING) track_button(s, p, &m, now, out);
}
