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
 * (muse_vdec_sps_needs). What a band asks beyond what it was admitted for
 * must fit in free PSRAM with the reserve to spare, so the first keyframe
 * admits the stream and a later set asking for more is counted too, whichever
 * band it's in. VP8 isn't checked: its frame buffers are libvpx's.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "muse_vdec.h"

typedef enum {
    MUSE_VADMIT_NONE,    /* no sequence parameter set in it: nothing changes */
    MUSE_VADMIT_OK,
    MUSE_VADMIT_REFS,    /* more reference frames than max_refs */
    MUSE_VADMIT_MEMORY,  /* what it asks beyond admitted[] and the reserve don't fit in free_bytes */
} muse_vadmit_t;

typedef struct {
    unsigned refs;   /* the most any of its sets asks for */
    size_t need;     /* both bands' decoders once it decodes, bytes */
    size_t grow;     /* beyond what they were admitted for */
} muse_vadmit_info_t;

/* au1: the bottom band's access unit, or NULL for one band. admitted: each
 * band's bytes so far (0 at a stream's start), updated when it's OK. */
static inline muse_vadmit_t muse_video_admit(const uint8_t *au0, uint32_t len0, const uint8_t *au1, uint32_t len1,
                                             unsigned max_refs, size_t admitted[2], size_t free_bytes, size_t reserve,
                                             muse_vadmit_info_t *info)
{
    muse_vdec_needs_t n[2];
    bool has[2] = { muse_vdec_sps_needs(au0, len0, &n[0]), au1 && muse_vdec_sps_needs(au1, len1, &n[1]) };
    size_t want[2] = { admitted[0], admitted[1] };
    *info = (muse_vadmit_info_t){ 0, 0, 0 };
    for (int b = 0; b < 2; b++) {
        if (has[b]) {
            info->refs = n[b].refs > info->refs ? n[b].refs : info->refs;
            want[b] = n[b].bytes;
            info->grow += want[b] > admitted[b] ? want[b] - admitted[b] : 0;
        }
    }
    info->need = want[0] + want[1];
    if (!has[0] && !has[1]) {
        return MUSE_VADMIT_NONE;
    }
    if (info->refs > max_refs) {
        return MUSE_VADMIT_REFS;
    }
    if (info->grow && (free_bytes < info->grow || free_bytes - info->grow < reserve)) {
        return MUSE_VADMIT_MEMORY;
    }
    admitted[0] = want[0];
    admitted[1] = want[1];
    return MUSE_VADMIT_OK;
}
