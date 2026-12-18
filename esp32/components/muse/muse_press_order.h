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

/* What a key driver needs to order its presses against the pairing prompt (muse_link.h, muse_input.h), with no
 * other headers: it reads the prompt's showing before each read of its key, and for a press it reports, says where
 * the key was last seen up. */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The pairing prompt's showings, counted (muse_link.h). */
uint32_t muse_link_prompt_seq(void);
/* From poll_buttons(), for a press it reports in this call: the showing read before its key was last seen up (a
 * debounced key's last sample that read it up with its debounced state up, so the press starts at its debounced edge
 * and a sample down not yet debounced is no up evidence; a latched edge's last read before it). Without it a press counts as up at the previous poll, even one whose read failed, so a
 * source whose read can fail calls it. The input task takes the oldest of these for the poll's presses
 * (muse_input.h). */
void muse_input_press_seen_up(uint32_t seq);
/* From poll_buttons(), on a board whose presses come from more than one source, after each source's own read: the
 * presses it returned (events, as poll_buttons() returns them) count from what it reported (muse_input_press_seen_up),
 * never from another source's of the same poll, so one key's press from before the prompt never holds back another
 * key's fresh press. Returns events. Sequence each call on its own statement. */
unsigned muse_input_press_seen_for(unsigned events);
/* From muse_link.c, as a showing arms and before it takes a press: reads every key now, on the calling task
 * (poll_buttons() under the input task's poll lock, muse_input.c), and the touch where one reads as it arms
 * (muse_input_set_arm_touch_read), so a key up then counts as seen up after it and its first press confirms however
 * late the input task polls next. Edges this read returns reach the input task at its next poll. Each source arms on
 * its own, never on a timeout: the keys once they've been read under the showing (muse_link_prompt_read: now, or, if a
 * poll under way holds them past a short wait, at the input task's next poll), the touch once it's been read under
 * it (muse_link_prompt_touch_read: now, or at its own next real read: a read under way, a panel its own task polls),
 * which the keys never wait for and which never waits for them (with a poll under way holding the keys, the touch is
 * read first). */
void muse_input_prompt_armed(void);
/* From a board's touch read, on the same task, when the panel couldn't be read: the read reports no finger, but the
 * sample that follows it (muse_input_touch_sample) counts for nothing, neither a lift nor a touch. */
void muse_input_touch_unread(void);
/* From a board's touch read whose reader repeats its last sample between reads (esp_lvgl_adapter, on a panel it reads
 * only after the panel's interrupt), at each read: whether it failed. From a failed read until one that works, every
 * sample counts for nothing, as muse_input_touch_unread's one does, so the reader repeating the failed read's sample
 * is no lift either. */
void muse_input_touch_read_failed(bool failed);
/* From a board's touch read when failed reads end a held press outside LVGL's own read (lv_indev_active() == NULL,
 * e.g. the paused-LVGL call video poll in muse_call.c): notes the lost press so the direct poll cancels it
 * instead of treating the release as a tap (such as End call). Any task. */
void muse_input_touch_mark_lost(void);
bool muse_input_touch_take_lost(void);
/* From a board's LVGL touch read that returns a sample its own task took (muse_touch_cache.h): up_seq, the showing
 * read before that task's last read with no finger, and read_seq, the one read before its last read that worked. The
 * sample counts from up_seq (muse_input_touch_sample), never from the LVGL read's own showing, and is an arming's
 * touch read only if read_seq is that arming's showing or later. LVGL's task. */
void muse_input_touch_cached(uint32_t up_seq, uint32_t read_seq);

#ifdef __cplusplus
}
#endif
