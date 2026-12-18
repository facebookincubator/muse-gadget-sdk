/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once
#include "muse_avatar.h"
#include "muse_pixel.h"
#include "muse_avatar_pack.h"
/* UI asks for a clip each visible home frame. Missing rigs keep the personal
 * frame; pet/speech feedback is applied to it by the UI, never another avatar. */
void muse_avatar_motion_tick(const muse_pose_t *pose);
const muse_avatar_image_t *muse_avatar_motion_acquire(void);
void muse_avatar_motion_bind(const uint8_t source[32],const uint8_t binding[32]);
void muse_avatar_motion_enable(bool enabled);
/* Avatar sync asks the clip worker to release the decoder, pack and scratch
 * (one RGB frame stays published) so its own 1 MiB-reserve allocations are not
 * starved by playback holding PSRAM down to the clips' 512 KiB floor. True
 * waits, bounded, for the worker to stop and blocks restarts until every
 * true is paired with a false. */
bool muse_avatar_motion_yield(bool yield);
/* Whether a clip yielding, and then letting its kept frame go, would leave
 * need bytes of PSRAM free that aren't free now: a caller that can't fit
 * otherwise yields only then, so a clip isn't stopped for what still
 * wouldn't fit. */
bool muse_avatar_motion_frees(size_t need);
/* Whether the clip worker is running: holding its stack and the decoder's
 * small blocks in main SRAM, which a yield gives back. */
bool muse_avatar_motion_playing(void);
/* While a yield holds playback off: let go of the frame it kept on screen
 * (the still shows until playback resumes), for a caller whose attempt that
 * frame leaves short of room. True if there was one. */
bool muse_avatar_motion_drop_frame(void);
void muse_avatar_motion_status(void);
void muse_avatar_motion_seen(uint32_t revision);
bool muse_avatar_motion_preview(unsigned clip);
/* Console install is serialized by the console owner. At most 1 MiB staging
 * in PSRAM; storage admission and atomic rename preserve the previous pack. */
bool muse_avatar_motion_install_begin(size_t size);
bool muse_avatar_motion_install_chunk(size_t offset,const uint8_t *data,size_t size);
bool muse_avatar_motion_install_commit(void);
void muse_avatar_motion_install_abort(void);
void muse_avatar_motion_clear(void);
