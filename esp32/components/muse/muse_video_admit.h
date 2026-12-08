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
 * Whether an H.264 stream fits (muse_video.c's decode task), plain C so the
 * host tests run it (tests/test_video_admit.py). On every access unit with a
 * sequence parameter set, before the decoders see it: each band's sets give
 * their reference frames and what that band's decoder then allocates
 * (muse_vdec_sps_needs, every set read as tinyh264 reads it). A band's
 * decoder may come to use any set it was given, whichever one its pictures
 * name, so the stream is counted at the most any of them asks for. When that
 * goes up, what it asks beyond what the decoders hold now (muse_vdec_held)
 * must fit in free PSRAM with the reserve to spare: the first keyframe admits
 * the stream and a later set asking for more is counted too, whichever band
 * it's in. A set that can't be read is never decoded: its cost is unknown.
 * VP8 isn't checked: its frame buffers are libvpx's.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "muse_vdec.h"

typedef enum {
    MUSE_VADMIT_NONE,    /* no sequence parameter set in it: nothing changes */
    MUSE_VADMIT_OK,
    MUSE_VADMIT_REFS,    /* more reference frames than max_refs */
    MUSE_VADMIT_MEMORY,  /* what it asks beyond held[] and the reserve don't fit in free_bytes */
    MUSE_VADMIT_UNREAD,  /* a set it can't read: dropped before the decoders see it */
} muse_vadmit_t;

typedef struct {
    unsigned refs;   /* the most any of its sets asks for */
    size_t need;     /* both bands' decoders at the most any set they were given asks for, bytes */
    size_t grow;     /* beyond what they hold now, when that most went up (0 otherwise) */
} muse_vadmit_info_t;

/* au1: the bottom band's access unit, or NULL for one band. admitted: the
 * most any set each band was given asks for (0 at a stream's start), raised
 * when it's OK. held: what each band's decoder holds now (muse_vdec_held). */
static inline muse_vadmit_t muse_video_admit(const uint8_t *au0, uint32_t len0, const uint8_t *au1, uint32_t len1,
                                             unsigned max_refs, size_t admitted[2], const size_t held[2],
                                             size_t free_bytes, size_t reserve, muse_vadmit_info_t *info)
{
    muse_vdec_needs_t n[2];
    muse_vdec_sps_t has[2] = { muse_vdec_sps_needs(au0, len0, &n[0]),
                               au1 ? muse_vdec_sps_needs(au1, len1, &n[1]) : MUSE_VDEC_SPS_NONE };
    size_t want[2] = { admitted[0], admitted[1] };
    bool more = false;
    *info = (muse_vadmit_info_t){ 0, 0, 0 };
    if (has[0] == MUSE_VDEC_SPS_UNREAD || has[1] == MUSE_VDEC_SPS_UNREAD) {
        return MUSE_VADMIT_UNREAD;
    }
    for (int b = 0; b < 2; b++) {
        if (has[b] == MUSE_VDEC_SPS_READ) {
            info->refs = n[b].refs > info->refs ? n[b].refs : info->refs;
            if (n[b].bytes > want[b]) {
                want[b] = n[b].bytes;
                more = true;
            }
        }
    }
    info->need = want[0] + want[1];
    if (has[0] == MUSE_VDEC_SPS_NONE && has[1] == MUSE_VDEC_SPS_NONE) {
        return MUSE_VADMIT_NONE;
    }
    if (info->refs > max_refs) {
        return MUSE_VADMIT_REFS;
    }
    for (int b = 0; more && b < 2; b++) {
        info->grow += want[b] > held[b] ? want[b] - held[b] : 0;
    }
    if (info->grow && (free_bytes < info->grow || free_bytes - info->grow < reserve)) {
        return MUSE_VADMIT_MEMORY;
    }
    admitted[0] = want[0];
    admitted[1] = want[1];
    return MUSE_VADMIT_OK;
}
