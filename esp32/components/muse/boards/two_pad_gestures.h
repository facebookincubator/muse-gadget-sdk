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

typedef struct {
    uint32_t press[2];          /* Rise above rest needed for a button. */
    uint32_t gain[2];           /* Typical direct contact rise on each pad. */
    unsigned swipe_travel_pct;  /* Required movement along the normalized axis. */
} two_pad_calibration_t;

typedef enum { PAD_IDLE, PAD_PENDING, PAD_DRAG, PAD_SWIPE, PAD_BUTTON, PAD_WAIT_LIFT } two_pad_phase_t;

typedef struct {
    uint32_t window[2][32];
    unsigned samples;
    bool calibrated;
    uint32_t reference[2], benchmark_min[2], benchmark_max[2];
    uint32_t noise[2];
    two_pad_phase_t phase;
    unsigned origin;
    int64_t began_us, last_seen_us, firm_since_us;
    bool firm;
    uint32_t start_pos, anchor_pos, display_pos, origin_peak, other_start;
} two_pad_gestures_t;

void two_pad_update(two_pad_gestures_t *s, const two_pad_calibration_t *cal, const uint32_t raw[2],
                    const uint32_t benchmark[2], int64_t now, bool gap, muse_capacitive_frame_t *out);
