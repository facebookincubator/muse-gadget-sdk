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

// Hands-free "Hey Muse" on the Link voice path (screenless HOMEHUB_VOICE
// boards such as the reSpeaker XVF3800). The detector is the muse_wakeword
// component's runner (models/hey_muse.pte through ExecuTorch's ESP-NN
// delegate), the same one the full UI uses; this file is the Link side's
// glue in place of components/muse/muse_wakeword_glue.c, and it also
// provides that header's opt-in API (muse_wakeword_set_enabled and friends)
// for wakeword.disable and the owner reset.
//
// The rules are the full UI's:
// - Listening is off until someone at the device turns it on: on these
//   boards, a double press of the talk button while muted, or Mute pressed
//   three times within 2 s (for a case that hides the talk button). The choice is
//   kept across restarts. Muse can only turn it off (wakeword.disable), and
//   forgetting the owner turns it off.
// - Nothing leaves the device for a wake that no speech follows: the voice
//   task waits up to CONFIG_MUSE_WAKEWORD_START_TIMEOUT_MS for speech
//   before it opens a turn, and the note then starts with up to 1 s of
//   the audio before that speech.
//
// The runner is only ever fed, reset and read on the voice task; init runs
// before that task starts. The opt-in may change on any task.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Create the runner and its pre-roll, and load the kept opt-in. Returns
// false (and logs) when the runner can't be created: voice then stays
// push-to-talk only.
bool wake_word_init(void);

// Init succeeded and the model runs.
bool wake_word_available(void);

// The opt-in: true while the device should listen.
bool wake_word_enabled(void);

// Voice task only. Load the model before listening and unload it once
// listening is off, so it holds no RAM while off (and none during pairing,
// which needs that internal RAM for TLS). start returns false if the model
// won't load; wake_word_available() is then false for good.
bool wake_word_start(void);
void wake_word_stop(void);

// Feed 16 kHz mono mic samples while listening (voice task). Every sample
// also goes into the 1 s pre-roll. Returns true when "Hey Muse" is heard.
bool wake_word_feed(const int16_t *pcm, size_t frames);

// Keep samples in the pre-roll without running the detector: the voice
// task's wait for speech after a wake.
void wake_word_note_audio(const int16_t *pcm, size_t frames);

// Whether this chunk counts as speech (the full UI's energy judgement).
bool wake_word_voiced(const int16_t *pcm, size_t frames);

// The pre-roll, oldest first, then cleared: the start of a hands-free
// note. *pcm points into this module's buffer, valid until the next call.
size_t wake_word_take_preroll(const int16_t **pcm);

// After a turn or an interrupted listen: clear the pre-roll and the
// model's streaming state, so nothing heard before carries over.
void wake_word_reset(void);

// The talk button's double press (any task). While the microphones are
// muted it toggles the opt-in, shows the new state on the ring and returns
// true; otherwise it does nothing and returns false.
bool wake_word_toggle_if_muted(void);

// The mute state, polled from one task about every 100 ms. Three changes
// (Mute pressed three times) within 2 s toggle the opt-in as above: the
// gesture when a case hides the talk button. The mute state changes only
// by the device's own button.
void wake_word_note_mute(bool muted, int64_t now_us);
