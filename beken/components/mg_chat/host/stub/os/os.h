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

/* The SDK's OS layer as mg_chat_bk.c uses it (test_chat_bk.c answers it: the chat task isn't started). */
#pragma once

#include <stdint.h>

#define BK_OK 0
#define BEKEN_APPLICATION_PRIORITY 7

typedef int bk_err_t;
typedef void *beken_thread_arg_t;
typedef void (*beken_thread_function_t)(beken_thread_arg_t arg);
typedef void *beken_thread_t;

bk_err_t rtos_create_thread(beken_thread_t *t, uint8_t prio, const char *name, beken_thread_function_t fn,
			    uint32_t stack, beken_thread_arg_t arg);
void rtos_delay_milliseconds(uint32_t ms);
uint32_t rtos_get_time(void);
