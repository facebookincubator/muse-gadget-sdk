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

#pragma once
#include <stdlib.h>
typedef void *SemaphoreHandle_t;
static inline SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (void *)1; }
/* Another task holds the mutex (a hello's crypto): a take that would wait for it aborts the harness, one that
 * doesn't wait fails. */
static int fake_lock_elsewhere;
static inline int xSemaphoreTake(SemaphoreHandle_t h,int t) {
    (void)h;
    if (fake_lock_elsewhere) {
        if (t) abort();
        return 0;
    }
    return 1;
}
static inline int xSemaphoreGive(SemaphoreHandle_t h) { (void)h; return 1; }
