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
 * once polls that worked have come back empty for lift_ms, from the first of them, none more than lift_ms / 2 after the
 * one before (a gap in the polls, or a poll that failed, is no empty time: the empty polls start again). Before the
 * first poll, after a pause, after a poll that failed and after a stall (no poll for longer than lift_ms) nothing is
 * known of the finger: it is lifted only that way too, never by the first empty poll (a finger resting through a
 * screen-off, or put down while polls failed or while nothing polled, is not seen up by the poll after it). up_seq: the pairing prompt's showing (muse_link_prompt_seq) read before the last poll that had the finger lifted; read_seq, the
 * one read before the last poll that worked. The LVGL read passes both on (muse_input_touch_cached), so a cached lift
 * never counts as one seen after a later showing, and a showing's arming takes the touch as read only once a poll under
 * it has worked. Plain data: the board keeps it under its own lock. */

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool down;
    bool lost;         /* the finger ended by failed polls: its LVGL read ends the press as lost (no click) */
    bool gone;         /* that finger, not yet lifted: polls that report it again are no new press */
    bool known;        /* the finger is known (not at boot or after a pause): a poll found it, or polls lifted it */
    int64_t last_us;   /* the last poll that reported the finger; 0: lifted, or not known (known) */
    int64_t empty_us;  /* the first empty poll that worked since then, since the last that failed and since a gap */
    int64_t poll_us;   /* the last poll */
    uint32_t up_seq, read_seq;
} muse_touch_cache_t;

/* One poll, made at now_us after reading seq: ok, the panel answered; finger, it reported one. A failed read is
 * neither a finger nor a lift, and counts toward no lift: the empty polls a lift needs start again after it, as they
 * do at a poll more than lift_ms / 2 after the one before (the poller stalled: nothing read the panel in between). A
 * finger lifted before a failed poll, or before a poll more than lift_ms after the one before (a stall longer than a
 * lift: the idle polls come lift_ms / 2 apart), is no longer known to be up: it is lifted again only by lift_ms of
 * empty polls that worked, never by the first empty poll after it.
 * The poller polls a finger not yet lifted at its fast period, well inside that, so a lift spans several polls. A
 * finger held while polls fail for lift_ms ends as lost: down clears and lost is set, with no up evidence (up_seq and
 * read_seq stay), so a dead panel can't hold a tap into a talk hold; it is lifted only by lift_ms of empty polls that
 * worked, as any finger. Until then polls that report it again keep it lost (gone): no finger for LVGL, no new press. */
static inline void muse_touch_cache_poll(muse_touch_cache_t *c, bool ok, bool finger, int64_t now_us, int lift_ms,
                                         uint32_t seq)
{
    bool gap = c->poll_us && now_us - c->poll_us > (int64_t)lift_ms * 500;
    bool stall = c->poll_us && now_us - c->poll_us > (int64_t)lift_ms * 1000;
    c->poll_us = now_us;
    if (stall && !c->last_us) {
        c->known = false;   /* lifted till the stall: a finger may have gone down since, unseen */
    }
    if (!ok) {
        c->empty_us = 0;
        if (!c->last_us) {
            c->known = false;   /* lifted till now: a finger may have gone down since */
        }
        if (c->down && c->last_us && now_us - c->last_us >= (int64_t)lift_ms * 1000) {
            c->down = false;
            c->lost = c->gone = true;
        }
        return;
    }
    c->read_seq = seq;
    if (finger) {
        c->last_us = now_us;
        c->empty_us = 0;
        c->down = !c->gone;
        c->known = true;
    } else if (c->last_us || !c->known) {
        if (!c->empty_us || gap) {
            c->empty_us = now_us;
        }
        if (now_us - c->empty_us >= (int64_t)lift_ms * 1000) {
            c->last_us = 0;
            c->empty_us = 0;
            c->down = c->gone = false;
            c->known = true;
        }
    }
    if (c->known && !c->last_us) {
        c->up_seq = seq;
    }
}

/* A finger down, not yet lifted, or not known to be up: its lift needs polls close together (the poller's fast
 * period). */
static inline bool muse_touch_cache_held(const muse_touch_cache_t *c)
{
    return c->last_us || !c->known;
}

/* The panel stops being polled (the screen off): no finger from here, and no new lift either, since nothing read
 * the panel: once polled again the finger is unknown until a poll finds it or polls lift it (muse_touch_cache_poll). */
static inline void muse_touch_cache_pause(muse_touch_cache_t *c)
{
    c->down = false;
    c->lost = c->gone = false;
    c->known = false;
    c->last_us = 0;
    c->empty_us = 0;
    c->poll_us = 0;
}
