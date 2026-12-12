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
 * The stored-clip mic source for bench builds: a 16 kHz mono 16-bit clip,
 * loaded over a console in base64 lines, feeds the next armed talk presses
 * instead of MIC1, so a test run sends known audio. No RTOS, host-tested;
 * the caller serializes every call (the voice task's lock).
 *
 * Words (argv[0] "clip", or "clip?"), answered "@clip ..." through reply:
 *   clip load BYTES CRC32      start a load: BYTES of s16le PCM, CRC32 (IEEE, hex) of them
 *   clip d OFFSET BASE64       a chunk at OFFSET: "@clip ok FILL", a repeat "@clip ok FILL" again,
 *                              a gap "@clip resend FILL" (nothing taken)
 *   clip end                   check the length and CRC: "@clip stored ..." or "@clip error ..."
 *   clip arm N [hold]          the next N presses feed the clip (1-99); hold: silence after it until
 *                              the release, else the clip's end is the release
 *   clip off                   disarm (the clip stays stored)
 *   clip clear                 disarm and free the clip
 *   clip? / clip status        armed, stored, CRC, the last turn's source and frames fed
 *
 * At a press: armed with no clip stored, the press is refused (fail closed:
 * no gesture, no audio); armed with one, the clip feeds the press from its
 * first sample. The arm is taken at the hold threshold (a tap takes none).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AITOY_CLIP_RATE 16000
#define AITOY_CLIP_FRAME 160
#define AITOY_CLIP_MIN_BYTES (AITOY_CLIP_RATE)          /* 0.5 s: longer than the hold threshold */
#define AITOY_CLIP_MAX_BYTES (AITOY_CLIP_RATE * 2 * 5)  /* 5 s */
#define AITOY_CLIP_ARM_MAX 99

typedef enum {
    AITOY_CLIP_END_NONE,
    AITOY_CLIP_END_CLIP,      /* the clip ran out: its end was the release */
    AITOY_CLIP_END_RELEASE,   /* the key's lift */
    AITOY_CLIP_END_DEVICE,    /* the cap, the client, the mic */
} aitoy_clip_end_t;

typedef void (*aitoy_clip_reply_t)(void *ctx, const char *line);

typedef struct {
    void *(*alloc)(size_t bytes);
    void (*release)(void *p);
    /* the store */
    int16_t *pcm;
    uint32_t bytes, fill, crc_want, crc;
    bool loading, stored;
    /* the arm */
    uint32_t armed;
    bool hold;
    /* the press feeding now */
    bool in_use;
    uint32_t pos;            /* samples fed */
    /* the last turn */
    bool last_valid, last_clip;
    uint32_t last_frames;
    aitoy_clip_end_t last_end;
    uint32_t turns, refused;
} aitoy_clip_t;

void aitoy_clip_init(aitoy_clip_t *c, void *(*alloc)(size_t), void (*release)(void *));
/* A "clip ..." word; false if argv isn't one. */
bool aitoy_clip_word(aitoy_clip_t *c, int argc, char **argv, aitoy_clip_reply_t reply, void *ctx);

/* At a touch-down: 0 the mic feeds the press, 1 the clip does (from its first sample), -1 refuse it. */
int aitoy_clip_press(aitoy_clip_t *c);
/* At the hold threshold: the arm is taken. */
void aitoy_clip_take(aitoy_clip_t *c);
/* The press's next frame (AITOY_CLIP_FRAME samples, silence past the end). */
void aitoy_clip_fill(aitoy_clip_t *c, int16_t *frame);
bool aitoy_clip_done(const aitoy_clip_t *c);
/* A tap or a refused press: the clip goes back unused. */
void aitoy_clip_drop(aitoy_clip_t *c);
/* A turn ended: its source and how. */
void aitoy_clip_turn_end(aitoy_clip_t *c, bool clip, uint32_t frames, aitoy_clip_end_t how);

uint32_t aitoy_crc32(const void *data, size_t n);
/* Standard base64 into out; returns the bytes, or -1 (bad input or no room). */
int aitoy_base64_decode(const char *s, uint8_t *out, size_t cap);
