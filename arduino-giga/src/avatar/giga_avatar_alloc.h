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

/* The GIGA avatar module's memory: one injected allocator (the parent's
 * SDRAM arena) behind
 *   - the SDK WebP allocator (esp32/main/avatar_webp.c's muse_webp_malloc,
 *     whose backing malloc/free are mapped here by
 *     src/avatar/shared/giga_avatar_webp.c), which keeps its own live/peak
 *     accounting and budget, and
 *   - the client's own blocks (the encoded download, image records).
 * Like the ESP32's PSRAM path, an allocation that would leave less than
 * `reserve` bytes free in the arena is refused, and one that leaves less
 * after the fact is given back, so the avatar never takes the reserve the
 * display, Wi-Fi and TLS need. With no free_size function the reserve is
 * not checked (the parent's allocator must then bound itself).
 *
 * Not thread-safe by itself: call from one worker (as the rest of the GIGA
 * modules). */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void *ctx;
    void *(*alloc)(void *ctx, size_t size);   /* required */
    void (*free)(void *ctx, void *ptr);       /* required */
    size_t (*free_size)(void *ctx);           /* optional: bytes free in the arena */
    size_t reserve;                           /* bytes that must stay free */
} giga_avatar_allocator_t;

/* Installs the allocator (copied). False, and nothing changed, if alloc or
 * free is missing, or if blocks from the previous allocator are still live. */
bool giga_avatar_set_allocator(const giga_avatar_allocator_t *allocator);

/* Raw blocks through the installed allocator, reserve enforced. NULL when no
 * allocator is installed, size is 0, or the reserve would be taken. */
void *giga_avatar_backing_alloc(size_t size);
void giga_avatar_backing_free(void *ptr);

/* Blocks currently held through the installed allocator, and their bytes
 * (allocation sizes as requested). */
size_t giga_avatar_backing_live_blocks(void);
size_t giga_avatar_backing_live_bytes(void);

/* Bytes the arena could still give the avatar above the reserve; SIZE_MAX
 * when free_size is not provided; 0 without an allocator. */
size_t giga_avatar_backing_available(void);

#ifdef __cplusplus
}
#endif
