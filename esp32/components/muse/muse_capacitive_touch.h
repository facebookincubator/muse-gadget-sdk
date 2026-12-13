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
#include <stdint.h>

typedef enum {
    MUSE_CAPACITIVE_PAD_A_PRESS,
    MUSE_CAPACITIVE_PAD_A_RELEASE,
    MUSE_CAPACITIVE_PAD_B_PRESS,
    MUSE_CAPACITIVE_PAD_B_RELEASE,
    MUSE_CAPACITIVE_SWIPE_A_TO_B,
    MUSE_CAPACITIVE_SWIPE_B_TO_A,
} muse_capacitive_event_t;

#define MUSE_CAPACITIVE_POSITION_MAX 10000u

/* One classified scan. A tap produces a matched pair on the release frame. */
typedef struct {
    int64_t at_us;
    int64_t press_at_us; /* A held press decided after its contact began: that start. Else 0. */
    bool began;
    bool slider_held;
    uint32_t slider_position;
    unsigned count;
    muse_capacitive_event_t events[2];
} muse_capacitive_frame_t;
