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

/* The Armino OS calls mg_bk_ble.c makes, on the host (test_ble.c): its queue is the test's own. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef void *beken_mutex_t;
typedef void *beken_queue_t;
typedef void *beken_thread_t;
typedef void *beken_semaphore_t;
typedef void (*beken_thread_function_t)(void *arg);
#define BK_OK 0
#define GLOBAL_INT_DECLARATION() int host_int_state
#define GLOBAL_INT_DISABLE() (host_int_state = 0)
#define GLOBAL_INT_RESTORE() ((void)host_int_state)

int rtos_push_to_queue(beken_queue_t *q, void *msg, uint32_t timeout_ms);
int rtos_pop_from_queue(beken_queue_t *q, void *msg, uint32_t timeout_ms);
int rtos_init_queue(beken_queue_t *q, const char *name, uint32_t size, uint32_t count);
int rtos_init_recursive_mutex(beken_mutex_t *m);
int rtos_lock_recursive_mutex(beken_mutex_t *m);
int rtos_unlock_recursive_mutex(beken_mutex_t *m);
int rtos_init_semaphore(beken_semaphore_t *s, int max);
int rtos_set_semaphore(beken_semaphore_t *s);
int rtos_get_semaphore(beken_semaphore_t *s, uint32_t timeout_ms);
int rtos_create_thread(beken_thread_t *t, uint8_t prio, const char *name, beken_thread_function_t fn, uint32_t stack,
		       void *arg);
void rtos_delay_milliseconds(uint32_t ms);
