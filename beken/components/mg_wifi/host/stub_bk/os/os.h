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

/* The SDK's OS layer as mg_wifi_bk.c uses it, on the host (test_bk.c): one task, no threads. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "components/event.h"

#define BEKEN_APPLICATION_PRIORITY 4
typedef void *beken_thread_arg_t;
typedef void (*beken_thread_function_t)(beken_thread_arg_t arg);
typedef struct host_mutex *beken_mutex_t;
typedef struct host_queue *beken_queue_t;
typedef struct host_thread *beken_thread_t;

bk_err_t rtos_init_mutex(beken_mutex_t *m);
bk_err_t rtos_lock_mutex(beken_mutex_t *m);
bk_err_t rtos_unlock_mutex(beken_mutex_t *m);
bk_err_t rtos_init_queue(beken_queue_t *q, const char *name, uint32_t size, int n);
bk_err_t rtos_push_to_queue(beken_queue_t *q, void *msg, uint32_t ms);
bk_err_t rtos_pop_from_queue(beken_queue_t *q, void *msg, uint32_t ms);
bk_err_t rtos_create_thread(beken_thread_t *t, uint8_t prio, const char *name, beken_thread_function_t fn,
			    uint32_t stack, beken_thread_arg_t arg);
void rtos_delay_milliseconds(uint32_t ms);
uint32_t rtos_get_time(void);
