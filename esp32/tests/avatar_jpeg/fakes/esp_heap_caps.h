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
/* Host fake: counts live blocks so the harness can check every path frees
 * what it takes, and reports a settable amount of free PSRAM. */
#include <stddef.h>
#include <stdlib.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_INTERNAL 4
extern size_t fake_psram_free;
extern long fake_live_blocks;
static inline void *heap_caps_malloc(size_t n, unsigned caps) { (void)caps; void *p = malloc(n); if (p) fake_live_blocks++; return p; }
static inline void *heap_caps_realloc(void *p, size_t n, unsigned caps) { (void)caps; void *q = realloc(p, n); if (q && !p) fake_live_blocks++; return q; }
static inline void heap_caps_free(void *p) { if (p) fake_live_blocks--; free(p); }
static inline size_t heap_caps_get_free_size(unsigned caps) { (void)caps; return fake_psram_free; }
