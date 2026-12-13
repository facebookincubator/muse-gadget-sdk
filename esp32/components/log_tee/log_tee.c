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

#include "log_tee.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_heap_caps.h"
#include "esp_log_write.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define SINKS 4
static atomic_int s_state;   /* 0 not started, 1 starting, 2 running */
static SemaphoreHandle_t s_lock;
static char *s_buf;          /* the line, under s_lock */
static size_t s_buf_bytes;
static const log_tee_sink_t *s_sinks[SINKS];
static atomic_int s_count;   /* sinks published; a slot is filled before the count covers it */
static _Atomic(vprintf_like_t) s_console = ATOMIC_VAR_INIT(vprintf);
static atomic_uint_fast32_t s_missed;

/* Formats the line once into s_buf and hands it to the sinks that want it. */
static void hand_out(const char *format, va_list args)
{
    int n = atomic_load_explicit(&s_count, memory_order_acquire);
    unsigned wanted = 0;
    uint32_t token[SINKS] = {0};
    for (int i = 0; i < n; i++) {
        if (!s_sinks[i]->wanted || s_sinks[i]->wanted(&token[i])) {
            wanted |= 1u << i;
        }
    }
    if (!wanted) {
        return;
    }
    /* No waiting in an interrupt, a critical section or with the scheduler stopped; and a line logged from
     * inside a sink (this task holds the lock) would overwrite the line being handed out. */
    if (!xPortCanYield() || xTaskGetSchedulerState() != taskSCHEDULER_RUNNING
        || xSemaphoreGetMutexHolder(s_lock) == xTaskGetCurrentTaskHandle()) {
        atomic_fetch_add_explicit(&s_missed, 1, memory_order_relaxed);
        return;
    }
    /* Like the stdout lock every console line already takes, wait while another task has its line: the tee holds
     * its lock only to format a line and copy it, never across I/O, so no line is lost to another task's. (A wait
     * cut short, xTaskAbortDelay, owns nothing: the console only.) */
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        atomic_fetch_add_explicit(&s_missed, 1, memory_order_relaxed);
        return;
    }
    int full = vsnprintf(s_buf, s_buf_bytes, format, args);
    if (full > 0) {
        size_t len = (size_t)full < s_buf_bytes ? (size_t)full : s_buf_bytes - 1;
        for (int i = 0; i < n; i++) {
            if (wanted & (1u << i)) {
                s_sinks[i]->line(s_buf, len, (size_t)full, token[i]);
            }
        }
    }
    xSemaphoreGive(s_lock);
}

/* The hook: the sinks get the line, then the console prints it as it always did. */
static int tee_vprintf(const char *format, va_list args)
{
    va_list copy;
    va_copy(copy, args);
    hand_out(format, copy);
    va_end(copy);
    vprintf_like_t console = atomic_load_explicit(&s_console, memory_order_acquire);
    return console(format, args);
}

/* The lock, and the hook (passing every line to the console while there are no sinks), before any add returns. */
static bool start(void)
{
    int expected = 0;
    if (atomic_compare_exchange_strong(&s_state, &expected, 1)) {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock) {
            atomic_store(&s_state, 0);
            return false;
        }
        /* The console stays the default until the swap returns what was installed before. */
        vprintf_like_t previous = esp_log_set_vprintf(tee_vprintf);
        if (previous && previous != tee_vprintf) {
            atomic_store_explicit(&s_console, previous, memory_order_release);
        }
        atomic_store(&s_state, 2);
        return true;
    }
    while (atomic_load(&s_state) == 1) {
        vTaskDelay(1);
    }
    return atomic_load(&s_state) == 2;
}

bool log_tee_add(const log_tee_sink_t *sink)
{
    if (!sink || !sink->line || !sink->line_bytes || !start() || xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        return false;
    }
    int n = atomic_load_explicit(&s_count, memory_order_relaxed);
    bool ok = n < SINKS;
    for (int i = 0; i < n; i++) {
        if (s_sinks[i] == sink) {
            xSemaphoreGive(s_lock);
            return true;
        }
    }
    if (ok && sink->line_bytes > s_buf_bytes) {
        /* Under the lock, so no line is being formatted into the old one. */
        char *buf = heap_caps_malloc_prefer(sink->line_bytes, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
        ok = buf != NULL;
        if (ok) {
            free(s_buf);
            s_buf = buf;
            s_buf_bytes = sink->line_bytes;
        }
    }
    if (ok) {
        s_sinks[n] = sink;
        atomic_store_explicit(&s_count, n + 1, memory_order_release);
    }
    xSemaphoreGive(s_lock);
    return ok;
}

uint32_t log_tee_missed(void)
{
    return (uint32_t)atomic_load_explicit(&s_missed, memory_order_relaxed);
}

vprintf_like_t log_tee_set_console(vprintf_like_t console)
{
    if (!console || !start()) {
        return NULL;
    }
    return atomic_exchange_explicit(&s_console, console, memory_order_acq_rel);
}
