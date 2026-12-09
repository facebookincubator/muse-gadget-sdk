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
 * host tests run it (tests/test_video_admit.py). On every access unit that
 * may make a decoder allocate (muse_vdec_may_realloc), before the decoders
 * see it: each band's decoder may come to hold what any set it may then use
 * asks for, one in the access unit (every set read as tinyh264 reads it,
 * muse_vdec_sps_needs) or one it stored earlier (muse_vdec_memory). Which
 * one a picture names isn't resolved: the most demanding counts. A band
 * whose decoder isn't open yet (the bottom one, opened for its first access
 * unit) asks at least for opening it, sets or not. What that is beyond what
 * the decoders hold now, and what storing the access unit's parameter sets
 * adds (tinyh264 keeps up to 32 sequence and 256 picture parameter sets, up
 * to about 90 KB a decoder), must fit in free PSRAM with the reserve to
 * spare, so the first keyframe admits the stream, and a set asking for more
 * is counted when it may be used, against what's free then, whichever band
 * it's in. So must what's there for a moment, at its most: the sets as they
 * are read (each parse beside the set it replaces), or after them the
 * pictures and a keyframe's copy of its sets beside the kept one. A set that
 * can't be read is never decoded: its cost is unknown. VP8 isn't checked: its
 * frame buffers are libvpx's.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "muse_vdec.h"

typedef enum {
    MUSE_VADMIT_NONE,    /* nothing in it may take more memory */
    MUSE_VADMIT_OK,
    MUSE_VADMIT_REFS,    /* more reference frames than max_refs */
    MUSE_VADMIT_MEMORY,  /* what it may take beyond what the decoders hold, and the reserve, don't fit in free_bytes */
    MUSE_VADMIT_UNREAD,  /* a set it can't read: dropped before the decoders see it */
} muse_vadmit_t;

typedef struct {
    unsigned refs;   /* the most any of its own sets asks for */
    size_t need;     /* both bands' decoders at the most they may come to hold, bytes */
    size_t grow;     /* beyond what they hold now, at its most (what's there for a moment too) */
} muse_vadmit_info_t;

/* au1: the bottom band's access unit, or NULL for one band. mem: each band's
 * decoder before it (muse_vdec_memory; not open for none). */
static inline muse_vadmit_t muse_video_admit(const uint8_t *au0, uint32_t len0, const uint8_t *au1, uint32_t len1,
                                             unsigned max_refs, const muse_vdec_mem_t mem[2], size_t free_bytes,
                                             size_t reserve, muse_vadmit_info_t *info)
{
    muse_vdec_needs_t n[2] = { { 0 }, { 0 } };
    muse_vdec_sps_t has[2] = { muse_vdec_sps_needs(au0, len0, &mem[0], &n[0]),
                               au1 ? muse_vdec_sps_needs(au1, len1, &mem[1], &n[1]) : MUSE_VDEC_SPS_NONE };
    *info = (muse_vadmit_info_t){ 0, 0, 0 };
    if (has[0] == MUSE_VDEC_SPS_UNREAD || has[1] == MUSE_VDEC_SPS_UNREAD) {
        return MUSE_VADMIT_UNREAD;
    }
    for (int b = 0; b < 2; b++) {
        size_t want = mem[b].most;
        if (has[b] == MUSE_VDEC_SPS_READ) {
            info->refs = n[b].refs > info->refs ? n[b].refs : info->refs;
            want = n[b].bytes > want ? n[b].bytes : want;
        }
        if (!mem[b].open && (b == 0 || au1)) {
            size_t open = muse_vdec_open_bytes();   /* this access unit opens its decoder */
            want = open > want ? open : want;
        }
        /* The sets are read first, then the pictures come, then a keyframe's copy (one band's decoder: in
         * turn; the two bands' decode at once). */
        size_t after = (want > mem[b].held ? want - mem[b].held : 0) + n[b].sets + n[b].copy;
        info->need += want + n[b].sets;
        info->grow += n[b].at_once > after ? n[b].at_once : after;
    }
    if (has[0] == MUSE_VDEC_SPS_NONE && has[1] == MUSE_VDEC_SPS_NONE && !info->grow) {
        return MUSE_VADMIT_NONE;
    }
    if (info->refs > max_refs) {
        return MUSE_VADMIT_REFS;
    }
    if (info->grow && (free_bytes < info->grow || free_bytes - info->grow < reserve)) {
        return MUSE_VADMIT_MEMORY;
    }
    return MUSE_VADMIT_OK;
}
