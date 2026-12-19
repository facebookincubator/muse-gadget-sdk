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

/* heap_caps_* on Armino: SPIRAM requests go to PSRAM, the rest to the SRAM heap. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <os/mem.h>
#define MALLOC_CAP_8BIT     (1u << 2)
#define MALLOC_CAP_DMA      (1u << 3)
#define MALLOC_CAP_INTERNAL (1u << 11)
#define MALLOC_CAP_SPIRAM   (1u << 10)
#define MALLOC_CAP_DEFAULT  (1u << 12)
static inline void *heap_caps_malloc(size_t n, unsigned caps)
{
	return (caps & MALLOC_CAP_SPIRAM) ? psram_malloc(n) : os_malloc(n);
}
static inline void *heap_caps_calloc(size_t c, size_t n, unsigned caps)
{
	if (n && c > SIZE_MAX / n) {
		return NULL;
	}
	void *p = heap_caps_malloc(c * n, caps);
	if (p) memset(p, 0, c * n);
	return p;
}
static inline void heap_caps_free(void *p) { os_free(p); }
#include <os/os.h>
/* No largest-block query on Armino: half the free heap is the conservative stand-in. */
static inline size_t heap_caps_get_largest_free_block(unsigned caps)
{
	return ((caps & MALLOC_CAP_SPIRAM) ? rtos_get_psram_free_heap_size() : rtos_get_free_heap_size()) / 2;
}
static inline size_t heap_caps_get_free_size(unsigned caps)
{
	return (caps & MALLOC_CAP_SPIRAM) ? rtos_get_psram_free_heap_size() : rtos_get_free_heap_size();
}
