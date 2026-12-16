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

/* The SDK OS layer as mg_bk_store.c uses it: its two mutexes. */
#pragma once
#define BK_OK 0
typedef int bk_err_t;
typedef void *beken_mutex_t;
static inline bk_err_t rtos_init_mutex(beken_mutex_t *m)
{
	static int token;
	*m = &token;
	return BK_OK;
}
static inline bk_err_t rtos_lock_mutex(beken_mutex_t *m)
{
	(void)m;
	return BK_OK;
}
static inline bk_err_t rtos_unlock_mutex(beken_mutex_t *m)
{
	(void)m;
	return BK_OK;
}
