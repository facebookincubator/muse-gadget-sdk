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
 * The BLE core's port on a POSIX host (README.md, Porting): what the core
 * needs from a platform and nothing more. The host tests build the core
 * with it, and it's the smallest example of a port.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/* Build options: the CONFIG_MUSE_GADGET_BLE_* names of
 * esp32/components/muse_gadget_ble/Kconfig. None here: the defaults. */

#define MG_LOGE(tag, fmt, ...) fprintf(stderr, "E %s: " fmt "\n", tag, ##__VA_ARGS__)
#define MG_LOGW(tag, fmt, ...) fprintf(stderr, "W %s: " fmt "\n", tag, ##__VA_ARGS__)
#define MG_LOGI(tag, fmt, ...) fprintf(stderr, "I %s: " fmt "\n", tag, ##__VA_ARGS__)

static inline int64_t mg_port_time_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* One kind of RAM here: the external-RAM preference falls back at once. */
static inline void *mg_port_malloc_prefer_ext(size_t n) { return malloc(n); }
static inline void *mg_port_malloc_ext(size_t n) { (void)n; return NULL; }
static inline void *mg_port_malloc_int(size_t n) { return malloc(n); }
static inline size_t mg_port_int_largest_free(void) { return (size_t)1 << 20; }
