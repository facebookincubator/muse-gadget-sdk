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

/* A touch panel polled on a task of its own, whose LVGL read returns the last poll (the SPD2010 boards: S3 1.46,
 * SenseCAP Watcher). Some polls find no report though the finger is still down, so the finger counts as lifted only
 * once polls have come back empty for lift_ms. up_seq: the pairing prompt's showing (muse_link_prompt_seq) read
 * before the last poll that had the finger lifted; read_seq, the one read before the last poll that worked. The LVGL
 * read passes both on (muse_input_touch_cached), so a cached lift never counts as one seen after a later showing, and
 * a showing's arming takes the touch as read only once a poll under it has worked. Plain data: the board keeps it
 * under its own lock. */

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool down;
    int64_t last_us;   /* the last poll that reported the finger; 0: lifted */
    uint32_t up_seq, read_seq;
} muse_touch_cache_t;

/* One poll, made at now_us after reading seq: ok, the panel answered; finger, it reported one. A failed read is
 * neither a finger nor a lift: nothing changes. */
static inline void muse_touch_cache_poll(muse_touch_cache_t *c, bool ok, bool finger, int64_t now_us, int lift_ms,
                                         uint32_t seq)
{
    if (!ok) {
        return;
    }
    c->read_seq = seq;
    if (finger) {
        c->last_us = now_us;
    } else if (c->last_us && now_us - c->last_us >= (int64_t)lift_ms * 1000) {
        c->last_us = 0;
    }
    c->down = c->last_us != 0;
    if (!c->down) {
        c->up_seq = seq;
    }
}

/* The panel stops being polled (the screen off): no finger from here, and no new lift either, since nothing read
 * the panel. */
static inline void muse_touch_cache_pause(muse_touch_cache_t *c)
{
    c->down = false;
    c->last_us = 0;
}
