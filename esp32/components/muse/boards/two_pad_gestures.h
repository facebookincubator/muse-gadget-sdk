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
#include "muse_capacitive_touch.h"

/* Per-electrode calibration in S3 raw counts. Both gains must be positive. */
typedef struct {
    uint32_t active_threshold[2]; /* Controller filter threshold; also bounds boot noise. */
    uint32_t gain[2];             /* Typical rise from direct finger contact. */
} two_pad_calibration_t;

/* Strengths are thousandths of pad gain; shares and travel are thousandths of the axis. */
typedef struct {
    unsigned freeze, contact, button, steady_tolerance;
    unsigned dominance, motion_travel, crossing_travel;
    unsigned button_scans;
    int64_t hold_us, tap_max_us, flick_us, lift_us;
    int64_t settle_us; /* A reported contact the hardware benchmark has absorbed this long has ended. */
} two_pad_policy_t;

extern const two_pad_policy_t two_pad_default_policy;

typedef enum {
    PAD_IDLE, PAD_PENDING, PAD_DRAG, PAD_CROSSED, PAD_BUTTON, PAD_WAIT_LIFT,
    PAD_APPROACH, PAD_REVERSED
} two_pad_phase_t;

typedef struct {
    uint32_t window[2][32], benchmark_min[2], benchmark_max[2];
    unsigned samples;
    bool calibrated;
    uint32_t reference[2], noise[2];
    unsigned benchmark_lag_pads;
    two_pad_phase_t phase;
    int64_t first_qualified_us, last_qualified_us, quiet_since_us, steady_since_us, absorbed_since_us;
    unsigned origin, start_position, destination_at_start;
    unsigned furthest_position, origin_at_furthest;
    unsigned firm_scans, steady_strength;
    bool tap_qualified;
    uint32_t display_pos;
} two_pad_gestures_t;

void two_pad_update(two_pad_gestures_t *s, const two_pad_calibration_t *cal,
                    const two_pad_policy_t *policy, const uint32_t raw[2],
                    const uint32_t benchmark[2], int64_t now, bool gap, muse_capacitive_frame_t *out);
