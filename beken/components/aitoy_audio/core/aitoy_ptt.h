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
 * The push-to-talk state machine behind aitoy_voice (no RTOS, host-tested).
 * The voice task feeds it key edges and 10 ms mic frames in arrival order;
 * it calls the mg_voice hooks.
 */

#include <stdbool.h>
#include <stdint.h>

#include "aitoy_clip.h"
#include "aitoy_dsp.h"
#include "aitoy_voice.h"

/* The stored-clip mic source (aitoy_clip.h): bench builds only (the build defines AITOY_CLIP=1 there). */
#ifndef AITOY_CLIP
#define AITOY_CLIP 0
#endif

#define AITOY_PTT_FRAME 160                         /* 10 ms at 16 kHz */
#define AITOY_PTT_FRAME_US 10000
#define AITOY_PTT_RING (AITOY_PREROLL_MS / 10)      /* frames the backlog holds */
#define AITOY_PTT_LOOKBACK (AITOY_LOOKBACK_MS / 10)
#define AITOY_PTT_STALL_US 300000                   /* no mic frame this long in a turn: the mic failed */

typedef struct {
    const aitoy_voice_ops_t *ops;
    const aitoy_voice_ui_t *ui;
    aitoy_voice_state_t state;
    int route;
    bool refused;          /* LATCHED by a press nowhere could take: its lift sends gesture up */
    bool gesture_down;     /* button_down went out: button_up is owed */
    bool barge_owed;       /* the touch-down paused a reply: ours to resume unless a turn claims it */
    bool mic, listening;
    bool held;             /* the key layer says this press is still down past the threshold (aitoy_ptt_held) */
    int64_t down_us, up_us, last_frame_us;
    int64_t client_from_us;  /* a client's capture sends only frames begun from here on: the mic dot on the panel */
    /* Frames kept: the backlog while PREROLL, else only the lookback. */
    int16_t (*ring)[AITOY_PTT_FRAME];
    int64_t ring_end[AITOY_PTT_RING];
    unsigned head, count;
    aitoy_voice_turn_t turn;
    uint32_t sent_frames;
#if AITOY_CLIP
    /* The stored clip, or NULL: it feeds an armed press instead of the mic. */
    aitoy_clip_t *clip;
    bool clip_on, clip_ended;
    aitoy_meter_t clip_meter;
    int16_t clip_frame[AITOY_PTT_FRAME];
#endif
    /* Totals, for the status word. */
    uint32_t taps, turns, kept, refusals, device_ends, client_turns, unseen, clip_refusals;
} aitoy_ptt_t;

/* ring: AITOY_PTT_RING frames of storage, owned by the caller. */
void aitoy_ptt_init(aitoy_ptt_t *p, const aitoy_voice_ops_t *ops, const aitoy_voice_ui_t *ui,
                    int16_t (*ring)[AITOY_PTT_FRAME]);
void aitoy_ptt_key(aitoy_ptt_t *p, bool down, int64_t at_us);
/* The key is still down at its hold mark (the threshold): until then, or until its lift, a press opens no turn, so
 * a tap whose lift is reported after the threshold's frames sends nothing. */
void aitoy_ptt_held(aitoy_ptt_t *p);
/* Key edges were lost (the caller's queue overflowed): what the key does now isn't known, and the press fails closed.
 * One not yet a turn is dropped as a tap is (nothing sent, the mic and its restart hold off, the paused reply plays
 * on); a turn ends as the device ends one (button_up, its end, latched until a lift); a refused press's gesture comes
 * up. The next press starts afresh. */
void aitoy_ptt_keys_lost(aitoy_ptt_t *p, int64_t now_us);
/* One 10 ms frame; end_us: when its last sample was captured. */
void aitoy_ptt_frame(aitoy_ptt_t *p, const int16_t *pcm, int64_t end_us);
/* Time passing without frames (a stalled mic): the threshold, the post-roll's end, the stall. */
void aitoy_ptt_tick(aitoy_ptt_t *p, int64_t now_us);
