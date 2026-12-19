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
 * The turn's face after the capture (mgcommands.h, Assistant state), the part
 * the eyes' own state machine can't time: no RTOS.
 * - A turn too short to keep (held under AITOY_KEEP_MS) goes idle at once.
 * - Thinking or responding with no assistant_state for AITOY_FACE_TURN_MS goes
 *   idle; every assistant_state re-arms it, and reply audio playing holds it.
 * - A client that has sent no assistant_state on this connection ends the turn
 *   when the reply's playback ends (done: the finished animation, then idle),
 *   and after AITOY_FACE_TURN_MS if no reply came.
 */

#include <stdbool.h>
#include <stdint.h>

#include "mgcommands.h"

#define AITOY_FACE_TURN_MS 120000

typedef enum { AITOY_FACE_NONE, AITOY_FACE_IDLE, AITOY_FACE_DONE } aitoy_face_act_t;

typedef struct {
    bool armed;          /* thinking or responding, waiting */
    bool playing;        /* reply audio was playing at the last tick */
    int64_t deadline_us;
} aitoy_face_t;

/* A turn's capture ended. Returns what to show now. */
static inline aitoy_face_act_t aitoy_face_turn_end(aitoy_face_t *f, bool kept, int64_t now_us)
{
    if (!kept) {
        f->armed = false;
        return AITOY_FACE_IDLE;
    }
    f->armed = true;   /* thinking, by the device itself */
    f->deadline_us = now_us + (int64_t)AITOY_FACE_TURN_MS * 1000;
    return AITOY_FACE_NONE;
}

/* The client's assistant_state (mg_assistant_state_t). */
static inline void aitoy_face_state(aitoy_face_t *f, uint8_t state, int64_t now_us)
{
    f->armed = state == mg_assistant_state_thinking || state == mg_assistant_state_responding;
    f->deadline_us = now_us + (int64_t)AITOY_FACE_TURN_MS * 1000;
}

/* Each tick: playing = the reply's audio is audible; reports = the client has sent assistant_state. */
static inline aitoy_face_act_t aitoy_face_tick(aitoy_face_t *f, bool playing, bool reports, int64_t now_us)
{
    bool ended = f->playing && !playing;
    f->playing = playing;
    if (playing) {
        f->deadline_us = now_us + (int64_t)AITOY_FACE_TURN_MS * 1000;
        return AITOY_FACE_NONE;
    }
    if (ended) {
        if (!reports) {
            f->armed = false;
            return AITOY_FACE_DONE;   /* an older client's turn ends with its playback */
        }
        f->deadline_us = now_us + (int64_t)AITOY_FACE_TURN_MS * 1000;
    }
    if (f->armed && now_us >= f->deadline_us) {
        f->armed = false;
        return AITOY_FACE_IDLE;
    }
    return AITOY_FACE_NONE;
}
