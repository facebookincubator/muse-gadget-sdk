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
 * A call's own video counts (muse_call.c's end-of-call line): the panel's running totals taken when the call
 * leaves no call, and what they grew by when it is back at no call. Taken at any start - an asked call included -
 * so a call that never gets its video, unanswered or failed, reports none, never the call before's. No IDF here:
 * tests/test_muse_call_video_met.py drives it.
 */
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t at0[4];   /* frames, frames that met the scan, window groups, groups that met it */
} muse_call_video_met_t;

/* A phase change, was_none -> now_none, with the panel's totals now: true when a call ends with video, its own
 * counts in out. */
static inline bool muse_call_video_met_edge(muse_call_video_met_t *v, bool was_none, bool now_none,
                                            const uint32_t now[4], uint32_t out[4])
{
    if (was_none && !now_none) {
        for (int i = 0; i < 4; i++) v->at0[i] = now[i];
        return false;
    }
    if (!was_none && now_none) {
        for (int i = 0; i < 4; i++) out[i] = now[i] - v->at0[i];
        return out[0] || out[2];
    }
    return false;
}
