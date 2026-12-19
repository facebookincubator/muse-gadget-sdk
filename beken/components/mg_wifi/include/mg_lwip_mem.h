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

/* Forced into lwIP's own sources under CONFIG_AIT1_LWIP_RX_PSRAM (components/mg_wifi/CMakeLists.txt): mem.c's
 * mem_clib_malloc(n) and mem_clib_free(p) go to mg_wifi_lwip.c. */
#pragma once
#include <stddef.h>
#include <stdint.h>
void *mg_lwip_malloc(size_t n, uint8_t type);
void mg_lwip_free(void *p);
/* mem.c: mem_malloc_trx(size, type) is the one caller; `type` is its argument */
#define mem_clib_malloc(n) mg_lwip_malloc((n), type)
#define mem_clib_free(p) mg_lwip_free(p)
