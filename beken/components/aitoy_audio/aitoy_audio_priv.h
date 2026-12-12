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

/* Inside the aitoy_audio component: the console words' and the voice task's access to the driver. */

#include "aitoy_audio.h"

/* Both ADC channels of each 10 ms frame, before AEC (mic = MIC1, ref = MIC2: the DAC's own output). */
typedef void (*aitoy_audio_raw_cb_t)(const int16_t *mic, const int16_t *ref, size_t n, void *arg);
void aitoy_audio_set_raw_tap(aitoy_audio_raw_cb_t cb, void *arg);

/* Tuning knobs, RAM only: MIC1's analog gain code (0-15), the ADC's digital gain in dB, single-ended MIC1, the DC
 * blocker. */
void aitoy_audio_set_mic_analog(uint8_t code);
void aitoy_audio_set_mic_db(int db);
void aitoy_audio_set_mic_single(bool single);
void aitoy_audio_set_dcblock(bool on);

/* The speaker plays with the amp held off (the silent self-test: the DAC still drives MIC2's reference). */
void aitoy_audio_amp_inhibit(bool on);

/* A capture is running (a press or a client's start_mic): the AEC choice holds, and the amp allows 3 s gaps. */
void aitoy_audio_capture_hold(bool on);


uint64_t aitoy_audio_now_us(void);

/* The reply's playback task (aitoy_player.c). */
int aitoy_player_start(void);
void aitoy_player_kick(void);
bool aitoy_player_playing(void);
/* The player writes nothing now: it waits between streams or holds one (a turn, the device's own sound). */
bool aitoy_player_quiet(void);
/* The player wrote decoded reply audio now: audible, for the amp and the AEC. */
void aitoy_audio_note_audio(void);

/* The voice task's console hooks (aitoy_voice.c). */
void aitoy_voice_print_status(void);
/* aud clip ... (argv[0] "clip" or "clip?"), under the voice task's lock: the stored-clip mic source (bench builds). */
bool aitoy_voice_clip_word(int argc, char **argv);
/* An "aud ..." line from another console (the Nordic UART): true if it was one. */
bool aitoy_audio_console_line(const char *line);
