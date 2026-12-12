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

/* The SDK's OS layer on the host, over POSIX threads (test_sd.c): mutexes, counting semaphores, threads and the
 * millisecond clock ait_sd.c uses. */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define BK_OK 0
#define BEKEN_WAIT_FOREVER 0xFFFFFFFFu

typedef int bk_err_t;
typedef void *beken_thread_arg_t;
typedef void (*beken_thread_function_t)(beken_thread_arg_t arg);
typedef struct host_mutex *beken_mutex_t;
typedef struct host_sem *beken_semaphore_t;
typedef struct host_thread *beken_thread_t;

bk_err_t rtos_init_mutex(beken_mutex_t *m);
bk_err_t rtos_lock_mutex(beken_mutex_t *m);
bk_err_t rtos_unlock_mutex(beken_mutex_t *m);
bk_err_t rtos_init_semaphore(beken_semaphore_t *s, int max);
bk_err_t rtos_get_semaphore(beken_semaphore_t *s, uint32_t ms);
bk_err_t rtos_set_semaphore(beken_semaphore_t *s);
bk_err_t rtos_create_thread(beken_thread_t *t, uint8_t prio, const char *name, beken_thread_function_t fn,
			    uint32_t stack, beken_thread_arg_t arg);
void rtos_delay_milliseconds(uint32_t ms);
uint32_t rtos_get_time(void);
