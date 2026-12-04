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
 * host tests run it (tests/test_video_admit.py). From the stream's own
 * sequence parameter sets, one per band: its reference frames, and the
 * memory both bands' decoders take for them (muse_vdec_sps_needs), checked
 * once, before either decoder takes its pictures. VP8 isn't checked: its
 * frame buffers are libvpx's.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "muse_vdec.h"

typedef enum {
    MUSE_VADMIT_WAIT,    /* no sequence parameter set in the top band's access unit: decide at the next one */
    MUSE_VADMIT_OK,
    MUSE_VADMIT_REFS,    /* more reference frames than max_refs */
    MUSE_VADMIT_MEMORY,  /* the decoders' memory and the reserve don't fit in free_bytes */
} muse_vadmit_t;

typedef struct {
    unsigned refs;   /* the most either band asks for */
    size_t need;     /* both bands' decoders, bytes */
} muse_vadmit_info_t;

/* au1: the bottom band's access unit, or NULL for one band. A bottom band
 * without its own sequence parameter set is counted as the top band's (it
 * never has more rows). memory: also check free_bytes (once a stream). */
static inline muse_vadmit_t muse_video_admit(const uint8_t *au0, uint32_t len0, const uint8_t *au1, uint32_t len1,
                                             unsigned max_refs, bool memory, size_t free_bytes, size_t reserve,
                                             muse_vadmit_info_t *info)
{
    muse_vdec_needs_t top, bottom;
    *info = (muse_vadmit_info_t){ 0, 0 };
    if (!muse_vdec_sps_needs(au0, len0, &top)) {
        return MUSE_VADMIT_WAIT;
    }
    if (au1 && !muse_vdec_sps_needs(au1, len1, &bottom)) {
        bottom = top;
    }
    info->refs = au1 && bottom.refs > top.refs ? bottom.refs : top.refs;
    info->need = top.bytes + (au1 ? bottom.bytes : 0);
    if (info->refs > max_refs) {
        return MUSE_VADMIT_REFS;
    }
    if (memory && (free_bytes < info->need || free_bytes - info->need < reserve)) {
        return MUSE_VADMIT_MEMORY;
    }
    return MUSE_VADMIT_OK;
}
