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
 * Chat and voice notes over the gadget's own VM session (docs/wifi.md; core/mgch_core.h has the rules): the
 * talk key's turn goes to the agent's chat as a voice note when no Muse app takes push-to-talk over Bluetooth and
 * the Wi-Fi session is up (mg_voice's Wi-Fi route); the reply is text, on the eyes. From the voice task (begin,
 * audio, end) and any task.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void mg_chat_start(void);
/* The Wi-Fi route can take a turn now (the gadget's own VM session is up over Wi-Fi). */
bool mg_chat_ready(void);
bool mg_chat_note_begin(void);
bool mg_chat_note_audio(const int16_t *pcm, size_t n);
void mg_chat_note_end(bool keep);

#ifdef __cplusplus
}
#endif
