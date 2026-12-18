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

#include "esp_log_write.h"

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
    /* As the line comes in, before it waits for the lock or is formatted, in whatever context logged it (an
     * interrupt included: lock-free reads only): false, it doesn't want this line. *token goes back to line() with
     * the line: what the sink must still find when it arrives (a reset or a new connection can come in between,
     * while the line waits). NULL: every line, token 0. */
    bool (*wanted)(uint32_t *token);
    /* One line: text, NUL-terminated, len characters, where len is bounded by the shared buffer (the largest
     * line_bytes added), not this sink's own; full is the whole line's length (full > len: cut). Runs on the
     * logging task with the tee's lock held: copy what it keeps, never block, never log. */
    void (*line)(const char *text, size_t len, size_t full, uint32_t token);
} log_tee_sink_t;

/* Adds a sink (at most four; the same one again is a no-op). The hook is in place before the first add returns.
 * The tee keeps the pointer: the descriptor must live for good (a static). False when full or out of memory: that
 * sink gets nothing. Task context. */
bool log_tee_add(const log_tee_sink_t *sink);

/* Lines a sink wanted but never got: logged from an interrupt, a critical section or with the scheduler stopped
 * (the tee takes no lock there; the console path is ESP-IDF's, as before), or from inside a sink. The console got
 * them all. */
uint32_t log_tee_missed(void);

/* Where the console's part of every line goes for a while (the cable mirror frames log lines between its own
 * messages); the sinks still get each line first. Returns the console it replaces, to put back the same way. NULL,
 * changing nothing, for a NULL console or when the tee can't start. Whatever takes the console over calls this; it
 * never installs a hook of its own. Task context. */
vprintf_like_t log_tee_set_console(vprintf_like_t console);

#ifdef __cplusplus
}
#endif
