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

/*
 * sound.play (CONFIG_MUSE_SOUND_PLAY): an MP3 Muse saved on its VM, read over
 * this session in Range requests, decoded to 16 kHz mono and queued to play.
 */
#pragma once

#include "cJSON.h"
#include "noise_control.h"

#ifdef __cplusplus
extern "C" {
#endif

/* From on_ws_command() (the session task): {"_async": true} once the download
 * starts, or an error result. The result follows once the sound is queued to
 * play, not once it has played. */
cJSON *sound_play_command(cJSON *params, const char *request_id,
                          noise_ctrl_session_generation_t session_generation);

#ifdef __cplusplus
}
#endif
