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

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The firmware's log mirrors (the support log, the Nordic UART log mirror) share one ESP log hook. It formats
 * each line once, into a buffer of its own under a lock, hands it to every mirror that wants it, and then lets
 * the console print the line as before. The task that logged carries no line buffer on its stack. (Each mirror
 * used to format the line again into a buffer on that stack, nested: about 1.6 KB per log line on a BLE build,
 * enough to overflow a small-stack task.) A new mirror adds a sink here; it never installs a hook of its own.
 */
typedef struct {
    size_t line_bytes;   /* the longest line it takes, NUL included: the shared buffer is the largest asked for */
    /* A cheap check on the logging task before the line is formatted (NULL: every line). */
    bool (*wanted)(void);
    /* One line: text, NUL-terminated, len characters; full is the whole line's length (full > len: cut).
     * Runs on the logging task with the tee's lock held: copy what it keeps, never block, never log. */
    void (*line)(const char *text, size_t len, size_t full);
} log_tee_sink_t;

/* Adds a sink (at most four; the same one again is a no-op) and installs the hook with the first. False when
 * full or out of memory: that sink gets nothing. Task context. */
bool log_tee_add(const log_tee_sink_t *sink);

/* Holds every sink off until log_tee_unlock(): once it returns no line is being handed out, and none is until
 * the unlock (a reset that must not keep a line logged before it). False if the tee isn't running (nothing to
 * unlock). Task context, never from a sink. */
bool log_tee_lock(void);
void log_tee_unlock(void);

/* Lines a sink wanted but never got: logged from an interrupt, a critical section or with the scheduler
 * stopped, from inside a sink, or after waiting a second for the lock. The console printed them all. */
uint32_t log_tee_missed(void);

#ifdef __cplusplus
}
#endif
