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
// and muse_settings.h's wake word setting.
//
// The rules are the full UI's:
// - Listening is off until someone at the device turns it on: "wake.on" on
//   the USB console (the web flasher's Device settings sends it). The choice
//   is the full UI's own setting (NVS "muse"/"ww_on", default off), kept
//   across restarts. Muse can only turn it off (wakeword.disable), and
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

// Load the kept opt-in and make the pre-roll (the model loads only once
// listening starts: wake_word_start). Returns false (and logs) when the
// pre-roll can't be made: voice then stays push-to-talk only.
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

// Voice task. A listen starts (wake_word_arm), and while the model hears
// the mic it says so (wake_word_listening: the ring's faint blue, and the
// status's "listening"). A wake's note goes on only while the listen that
// heard it is still wanted: listening on and not turned off since it began,
// even if turned on again after.
void wake_word_arm(void);
bool wake_word_turn_wanted(void);
void wake_word_listening(bool on);

// The USB console's "wake", "wake.on" and "wake.off" (answered "@wake
// {json}", as on the full UI) and "status" (answered "@status {json}" with
// "wake_word"). False for any other line.
// Turns listening off at once (wakeword.disable); false if that couldn't be
// saved, so it would come back on at the next restart.
bool wake_word_disable(void);

bool wake_word_console(const char *line);
