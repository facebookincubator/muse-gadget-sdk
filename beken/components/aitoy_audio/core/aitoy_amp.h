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
 * When the speaker amp may rest (no RTOS).
 * - Nothing audible for AITOY_AMP_QUIET_TURN_MS once the turn is
 *   over, or AITOY_AMP_QUIET_REPLY_MS while a capture or a reply stream is
 *   still open (a reply's own gaps), turns it off. The write path turns it
 *   on before the first audible sample, so this board (amp up in 10 ms,
 *   inside the speaker's DMA depth) needs no warm-up at the press.
 * "Audible" is the player's state (mg_voice_audible) or the device's own
 * sound just written.
 */

#include <stdbool.h>
#include <stdint.h>

#define AITOY_AMP_QUIET_TURN_MS 200
#define AITOY_AMP_QUIET_REPLY_MS 3000

typedef enum { AITOY_AMP_KEEP, AITOY_AMP_ON, AITOY_AMP_OFF } aitoy_amp_act_t;

typedef struct {
    int64_t quiet_since_us;   /* 0: not quiet */
} aitoy_amp_policy_t;

static inline aitoy_amp_act_t aitoy_amp_step(aitoy_amp_policy_t *p, bool turn_open, bool audible, bool amp_on,
                                             int64_t now_us)
{
    if (audible) {
        p->quiet_since_us = 0;
        return AITOY_AMP_KEEP;
    }
    if (!p->quiet_since_us) {
        p->quiet_since_us = now_us ? now_us : 1;
    }
    int64_t limit = (int64_t)(turn_open ? AITOY_AMP_QUIET_REPLY_MS : AITOY_AMP_QUIET_TURN_MS) * 1000;
    return amp_on && now_us - p->quiet_since_us >= limit ? AITOY_AMP_OFF : AITOY_AMP_KEEP;
}
