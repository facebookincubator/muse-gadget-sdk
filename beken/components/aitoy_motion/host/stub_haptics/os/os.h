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

/* The SDK's OS layer as aitoy_haptics.c uses it (test_haptics.c answers it; ahead of stub/ on its include path). */
#pragma once

#include <stdint.h>

#define BK_OK 0
typedef int bk_err_t;
typedef void *beken_mutex_t;
typedef void (*timer_2handler_t)(void *left, void *right);
typedef struct {
	timer_2handler_t function;
	void *left_arg, *right_arg;
} beken2_timer_t;
bk_err_t rtos_init_mutex(beken_mutex_t *m);
bk_err_t rtos_lock_mutex(beken_mutex_t *m);
bk_err_t rtos_unlock_mutex(beken_mutex_t *m);
bk_err_t rtos_init_oneshot_timer(beken2_timer_t *t, uint32_t ms, timer_2handler_t fn, void *left, void *right);
bk_err_t rtos_oneshot_reload_timer(beken2_timer_t *t);
bk_err_t rtos_stop_oneshot_timer(beken2_timer_t *t);
