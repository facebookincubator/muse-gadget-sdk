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

#include "giga_avatar_alloc.h"

#include <stdint.h>
#include <string.h>

/* Each block carries its size so live bytes stay exact. */
typedef union {
    max_align_t alignment;
    size_t bytes;
} giga_block_t;

static giga_avatar_allocator_t s_alloc;
static bool s_installed;
static size_t s_live_blocks, s_live_bytes;

bool giga_avatar_set_allocator(const giga_avatar_allocator_t *allocator) {
    if (!allocator || !allocator->alloc || !allocator->free || s_live_blocks != 0) return false;
    s_alloc = *allocator;
    s_installed = true;
    return true;
}

size_t giga_avatar_backing_available(void) {
    if (!s_installed) return 0;
    if (!s_alloc.free_size) return SIZE_MAX;
    size_t free_bytes = s_alloc.free_size(s_alloc.ctx);
    return free_bytes > s_alloc.reserve ? free_bytes - s_alloc.reserve : 0;
}

void *giga_avatar_backing_alloc(size_t size) {
    if (!s_installed || size == 0 || size > SIZE_MAX - sizeof(giga_block_t)) return NULL;
    size_t need = size + sizeof(giga_block_t);
    if (s_alloc.free_size && need > giga_avatar_backing_available()) return NULL;
    giga_block_t *b = (giga_block_t *)s_alloc.alloc(s_alloc.ctx, need);
    if (!b) return NULL;
    /* Something else may have taken arena memory meanwhile: give the block
     * back rather than eat into the reserve. */
    if (s_alloc.free_size && s_alloc.free_size(s_alloc.ctx) < s_alloc.reserve) {
        s_alloc.free(s_alloc.ctx, b);
        return NULL;
    }
    b->bytes = size;
    s_live_blocks++;
    s_live_bytes += size;
    return b + 1;
}

void giga_avatar_backing_free(void *ptr) {
    if (!ptr || !s_installed) return;
    giga_block_t *b = (giga_block_t *)ptr - 1;
    s_live_blocks--;
    s_live_bytes -= b->bytes;
    s_alloc.free(s_alloc.ctx, b);
}

size_t giga_avatar_backing_live_blocks(void) { return s_live_blocks; }
size_t giga_avatar_backing_live_bytes(void) { return s_live_bytes; }
