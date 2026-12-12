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

/* Forced into the CP's lwIP sources (CMakeLists.txt): mem.c's mem_clib_malloc(n) becomes cp_lwip_malloc(n, type)
 * (cp_rx_psram.c), so received frames get PSRAM buffers. mem_malloc_trx(size, type) is its one caller; type is
 * its argument there. */
#pragma once
#include <stddef.h>
#include <stdint.h>
void *cp_lwip_malloc(size_t n, uint8_t type);
#define mem_clib_malloc(n) cp_lwip_malloc((n), type)
