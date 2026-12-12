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

/* The SDK's OS layer as mg_bk_console.c uses it (test_console.c answers it). */
#pragma once

#include <stdint.h>

#define BK_OK 0
typedef void *beken_thread_t;
beken_thread_t *rtos_get_current_thread(void);
void rtos_delay_milliseconds(uint32_t ms);
