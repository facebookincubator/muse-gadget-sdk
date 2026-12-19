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

/* The SDK's OS layer as lc_bk.c and lc_ble_bk.c use it on the host. */
#pragma once

#include <stdint.h>

#define BK_OK 0
#define BEKEN_APPLICATION_PRIORITY 4
typedef int bk_err_t;
typedef void *beken_thread_t;
typedef void *beken_queue_t;
typedef void *beken_mutex_t;
typedef void *beken_semaphore_t;
typedef void *beken_thread_arg_t;
typedef void (*beken_thread_function_t)(beken_thread_arg_t arg);
uint32_t rtos_get_time(void);
void rtos_delay_milliseconds(uint32_t ms);
bk_err_t rtos_init_mutex(beken_mutex_t *m);
bk_err_t rtos_lock_mutex(beken_mutex_t *m);
bk_err_t rtos_unlock_mutex(beken_mutex_t *m);
bk_err_t rtos_init_semaphore(beken_semaphore_t *s, int max);
bk_err_t rtos_get_semaphore(beken_semaphore_t *s, uint32_t ms);
bk_err_t rtos_set_semaphore(beken_semaphore_t *s);
bk_err_t rtos_init_queue(beken_queue_t *q, const char *name, uint32_t size, int count);
bk_err_t rtos_push_to_queue(beken_queue_t *q, void *item, uint32_t ms);
bk_err_t rtos_pop_from_queue(beken_queue_t *q, void *item, uint32_t ms);
bk_err_t rtos_create_thread(beken_thread_t *t, uint8_t prio, const char *name, beken_thread_function_t fn,
			    uint32_t stack, beken_thread_arg_t arg);
