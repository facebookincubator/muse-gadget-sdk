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

#include "diagnostic_log.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "log_tee.h"

#define DIAGNOSTIC_LOG_RECORD_BYTES 512
#define DIAGNOSTIC_LOG_TRUNCATION_MARKER " [line truncated]"

static char *s_ring = NULL;
static size_t s_head = 0;
static size_t s_len = 0;
static uint32_t s_overwritten_lines = 0;
static uint32_t s_truncated_lines = 0;
static uint32_t s_missed_base = 0;   // log_tee_missed() at the last clear
static SemaphoreHandle_t s_lock = NULL;
static atomic_bool s_installed = ATOMIC_VAR_INIT(false);
static atomic_flag s_initializing = ATOMIC_FLAG_INIT;
static atomic_uint_fast32_t s_dropped_lines = ATOMIC_VAR_INIT(0);
static atomic_uint_fast32_t s_generation = ATOMIC_VAR_INIT(0);

static bool should_capture_record(const char *record) {
    const char *tag = record ? strchr(record, ')') : NULL;
    if (!tag) return false;
    tag++;
    if (*tag == ' ') tag++;
    if (strncmp(tag, "link.", 5) == 0) {
        return strncmp(tag, "link.heartbeat:", 15) != 0;
    }
    // These shared device-auth components used link.* tags before the SDK
    // split. Keep their operational failures in support reports without
    // admitting arbitrary library logs (which may contain credentials/URLs).
    return strncmp(tag, "device_key.time:", sizeof("device_key.time:") - 1) == 0
           || strncmp(tag, "device_key.auth:", sizeof("device_key.auth:") - 1) == 0
           || strncmp(tag, "device_key.attest:", sizeof("device_key.attest:") - 1) == 0;
}

// How much of the line a record keeps: what a DIAGNOSTIC_LOG_RECORD_BYTES
// buffer holds, less trailing line ends, and room for the truncation marker
// and the record's own newline when the line was cut.
static size_t record_length(const char *text, size_t len, size_t full,
                            bool *truncated) {
    size_t n = len < DIAGNOSTIC_LOG_RECORD_BYTES - 1
                   ? len : DIAGNOSTIC_LOG_RECORD_BYTES - 1;
    bool cut = full > n;
    while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == '\r')) n--;
    if (n > DIAGNOSTIC_LOG_RECORD_BYTES - 2) {
        n = DIAGNOSTIC_LOG_RECORD_BYTES - 2;
        cut = true;
    }
    if (cut) {
        const size_t max_prefix = DIAGNOSTIC_LOG_RECORD_BYTES
                                  - (sizeof(DIAGNOSTIC_LOG_TRUNCATION_MARKER) - 1) - 2;
        if (n > max_prefix) n = max_prefix;
    }
    *truncated = cut;
    return n;
}

static void evict_oldest_record_locked(void) {
    if (s_len == 0) return;
    char c;
    do {
        c = s_ring[s_head];
        s_head = (s_head + 1) % DIAGNOSTIC_LOG_CAPACITY_BYTES;
        s_len--;
    } while (s_len > 0 && c != '\n');
    s_overwritten_lines++;
}

// Writes n bytes at the ring's tail; with clean, line ends become spaces and
// other control bytes dots, so a record is one printable line.
static void put_locked(const char *src, size_t n, bool clean) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)src[i];
        if (clean && (c == '\r' || c == '\n')) {
            c = ' ';
        } else if (clean && ((c < 0x20 && c != '\t') || c == 0x7f)) {
            c = '.';
        }
        s_ring[(s_head + s_len) % DIAGNOSTIC_LOG_CAPACITY_BYTES] = (char)c;
        s_len++;
    }
}

static void append_record_locked(const char *text, size_t n, bool truncated) {
    static const char marker[] = DIAGNOSTIC_LOG_TRUNCATION_MARKER;
    size_t total = n + (truncated ? sizeof(marker) - 1 : 0) + 1;
    while (DIAGNOSTIC_LOG_CAPACITY_BYTES - s_len < total) {
        evict_oldest_record_locked();
    }
    put_locked(text, n, true);
    if (truncated) put_locked(marker, sizeof(marker) - 1, false);
    put_locked("\n", 1, false);
}

// The line's capture generation, taken as the line comes in (before it waits
// for the log tee's lock): a setup reset can clear the ring while it waits.
static bool line_wanted(uint32_t *token) {
    *token = (uint32_t)atomic_load_explicit(&s_generation, memory_order_acquire);
    return true;
}

// A log line from the log tee (log_tee.h): formatted once, off the logging
// task's stack. Only a line that began in the current capture generation is
// kept, so nothing logged before a reset lands after it.
static void capture_line(const char *text, size_t len, size_t full,
                         uint32_t generation) {
    if (!should_capture_record(text)) return;
    bool truncated = false;
    size_t n = record_length(text, len, full, &truncated);
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
        atomic_fetch_add_explicit(
            &s_dropped_lines, 1, memory_order_relaxed);
        return;
    }
    if (generation == (uint32_t)atomic_load_explicit(&s_generation, memory_order_relaxed)) {
        if (truncated) s_truncated_lines++;
        append_record_locked(text, n, truncated);
    }
    xSemaphoreGive(s_lock);
}

static const log_tee_sink_t s_sink = {
    .line_bytes = DIAGNOSTIC_LOG_RECORD_BYTES,
    .wanted = line_wanted,
    .line = capture_line,
};

bool diagnostic_log_init(void) {
    if (atomic_load_explicit(&s_installed, memory_order_acquire)) return true;
    if (atomic_flag_test_and_set_explicit(
            &s_initializing, memory_order_acquire)) {
        return false;
    }

    char *ring = heap_caps_malloc(DIAGNOSTIC_LOG_CAPACITY_BYTES,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ring) {
        atomic_flag_clear_explicit(&s_initializing, memory_order_release);
        return false;
    }
    SemaphoreHandle_t lock = xSemaphoreCreateMutex();
    if (!lock) {
        free(ring);
        atomic_flag_clear_explicit(&s_initializing, memory_order_release);
        return false;
    }

    s_ring = ring;
    s_head = 0;
    s_len = 0;
    s_overwritten_lines = 0;
    s_truncated_lines = 0;
    s_missed_base = log_tee_missed();
    s_lock = lock;
    atomic_store_explicit(&s_dropped_lines, 0, memory_order_relaxed);

    if (!log_tee_add(&s_sink)) {
        s_ring = NULL;
        s_lock = NULL;
        vSemaphoreDelete(lock);
        free(ring);
        atomic_flag_clear_explicit(&s_initializing, memory_order_release);
        return false;
    }
    atomic_store_explicit(&s_installed, true, memory_order_release);
    atomic_flag_clear_explicit(&s_initializing, memory_order_release);
    return true;
}

void diagnostic_log_clear(void) {
    if (!atomic_load_explicit(&s_installed, memory_order_acquire)) return;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return;

    atomic_fetch_add_explicit(&s_generation, 1, memory_order_release);
    memset(s_ring, 0, DIAGNOSTIC_LOG_CAPACITY_BYTES);
    s_head = 0;
    s_len = 0;
    s_overwritten_lines = 0;
    s_truncated_lines = 0;
    s_missed_base = log_tee_missed();
    atomic_store_explicit(&s_dropped_lines, 0, memory_order_relaxed);
    xSemaphoreGive(s_lock);
}

bool diagnostic_log_snapshot(diagnostic_log_snapshot_t *snapshot) {
    if (!snapshot) return false;
    memset(snapshot, 0, sizeof(*snapshot));
    if (!atomic_load_explicit(&s_installed, memory_order_acquire)
        || !s_ring || !s_lock) {
        return false;
    }

    // Allocate before taking the writer lock: allocators may themselves log,
    // and the capture callback must never recursively wait on this mutex.
    char *copy = heap_caps_malloc(DIAGNOSTIC_LOG_CAPACITY_BYTES + 1,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!copy) return false;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        free(copy);
        return false;
    }

    size_t first = DIAGNOSTIC_LOG_CAPACITY_BYTES - s_head;
    if (first > s_len) first = s_len;
    memcpy(copy, s_ring + s_head, first);
    if (first < s_len) memcpy(copy + first, s_ring, s_len - first);
    copy[s_len] = '\0';

    snapshot->data = copy;
    snapshot->len = s_len;
    snapshot->overwritten_lines = s_overwritten_lines;
    // Lines the tee couldn't hand out (log_tee_missed) count too: some were
    // probably not support-log lines, but none can be ruled out.
    snapshot->dropped_lines = (uint32_t)atomic_load_explicit(
        &s_dropped_lines, memory_order_relaxed)
                              + (log_tee_missed() - s_missed_base);
    snapshot->truncated_lines = s_truncated_lines;
    snapshot->truncated = snapshot->overwritten_lines > 0
                          || snapshot->dropped_lines > 0
                          || snapshot->truncated_lines > 0;
    xSemaphoreGive(s_lock);
    return true;
}

void diagnostic_log_snapshot_free(diagnostic_log_snapshot_t *snapshot) {
    if (!snapshot) return;
    free(snapshot->data);
    memset(snapshot, 0, sizeof(*snapshot));
}
