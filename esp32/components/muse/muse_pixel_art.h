/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Data-only v1 and v2 packs; see protocols/PIXEL_AVATAR.md. No executable assets. */
enum { MUSE_PIXEL_PACK_MAX = 65536, MUSE_PIXEL_EDGE_MAX = 128,
       MUSE_PIXEL_PALETTE_MAX = 64, MUSE_PIXEL_CAPABILITIES = 15,
       MUSE_PIXEL_ACTIONS_MAX = 10, MUSE_PIXEL_ACTION_FRAMES_MAX = 30,
       MUSE_PIXEL_FRAMES_MAX = 120, MUSE_PIXEL_FRAME_MIN_MS = 20,
       MUSE_PIXEL_FRAME_MAX_MS = 5000, MUSE_PIXEL_ACTION_MAX_MS = 30000 };
typedef enum {
    MUSE_PIXEL_ACTION_IDLE = 0,
    MUSE_PIXEL_ACTION_LISTENING,
    MUSE_PIXEL_ACTION_THINKING,
    MUSE_PIXEL_ACTION_WORKING,
    MUSE_PIXEL_ACTION_SPEAKING,
    MUSE_PIXEL_ACTION_HAPPY,
    MUSE_PIXEL_ACTION_TAP,
    MUSE_PIXEL_ACTION_BOOT,
    MUSE_PIXEL_ACTION_ERROR,
    MUSE_PIXEL_ACTION_OFF,
    MUSE_PIXEL_ACTION_COUNT,
} muse_pixel_action_id_t;
typedef struct {
    uint32_t offset;
    uint16_t duration_ms, colors;
} muse_pixel_frame_t;
typedef struct {
    uint32_t duration_ms;
    uint16_t first_frame, frame_count;
    bool loop;
} muse_pixel_action_t;
typedef struct {
    const uint8_t *data, *source_key, *palette, *indices, *alpha;
    size_t size;
    uint16_t width, height, colors;
    uint8_t format;
    uint16_t action_count, coverage, frame_count;
    muse_pixel_action_t action[MUSE_PIXEL_ACTIONS_MAX];
    muse_pixel_frame_t frame[MUSE_PIXEL_FRAMES_MAX];
} muse_pixel_pack_t;
typedef struct {
    const uint8_t *palette, *indices, *alpha;
    uint16_t colors, duration_ms;
} muse_pixel_frame_view_t;
uint32_t muse_pixel_pack_crc(const void *data, size_t size);
/* zlib-style incremental CRC for an RGB565 span followed by optional A8. */
uint32_t muse_pixel_crc_append(uint32_t previous,const void *data,size_t size);
/* Fills *out in place: it holds the pack only when this returns true. */
bool muse_pixel_pack_parse(const uint8_t *data, size_t size, muse_pixel_pack_t *out);
bool muse_pixel_pack_frame(const muse_pixel_pack_t *pack, unsigned action, unsigned frame,
                           muse_pixel_frame_view_t *out);

/* Modes match Muse's BOOT/IDLE/LISTENING/THINKING/SPEAKING/ERROR/OFF.
 * reply_has_audio=false keeps a text reply from pretending to be speech.
 * Effects are anatomy-neutral: whole-sprite breathing/bob/tap and a subtle
 * state tint. There are no synthesized eyes, mouths, limbs or face rigs. */
typedef struct {
    uint32_t time_ms;
    uint16_t happy, level; /* 0..1000 */
    uint8_t mode;
    bool working, reply_has_audio;
    bool tap;
    uint32_t mode_ms, reaction_ms, reaction_seq;
    uint8_t action, frame;
} muse_pixel_pose_t;
typedef struct {
    uint32_t revision, started_ms, reaction_seq;
    uint8_t action, mode, frame;
    bool initialized;
} muse_pixel_playback_t;
/* Selects the action by mode priority, then advances its bounded frame timeline. */
bool muse_pixel_playback_update(const muse_pixel_pack_t *pack, uint32_t revision,
                                const muse_pixel_pose_t *pose, uint32_t now_ms,
                                muse_pixel_playback_t *playback);
typedef struct {
    int width, height, left, top;
    uint16_t tint;
    uint8_t tint_amount;
} muse_pixel_geometry_t;
bool muse_pixel_geometry(const muse_pixel_pack_t *pack, int canvas_px,
                         const muse_pixel_pose_t *pose, muse_pixel_geometry_t *out);
/* Pure strip rendering. Immutable packed input, no allocation, I/O or mutex.
 * Alpha is real A8, so black details never become transparent. */
bool muse_pixel_art_blit(const muse_pixel_pack_t *pack, int canvas_px,
                         const muse_pixel_pose_t *pose, uint16_t background,
                         uint16_t *dst, int stride_px, int x0, int x1, int y0, int y1);
