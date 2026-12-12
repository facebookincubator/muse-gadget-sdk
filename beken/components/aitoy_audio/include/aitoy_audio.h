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

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The AI Toy's audio path on the BK7258: the analog mic (MIC1) and the DAC's
 * own output looped back on MIC2 (the AEC reference) through the audio ADC,
 * and the DAC into the HT6873 amp (enable on GPIO 50). 16 kHz mono 16-bit,
 * 10 ms frames. The ADC and DAC run while the path is started; the amp is
 * off and the DAC muted whenever nothing is audible (core/aitoy_amp.h).
 *
 * The speaker functions are mg_ble_platform_t's speaker_write,
 * speaker_depth_us, speaker_clear and speaker_rest; the volume ones its
 * speaker_volume and set_speaker_volume (0-100, 0 off; persisting it is the
 * caller's); set_mic_level its mic_gain.
 */

#define AITOY_AUDIO_RATE 16000
#define AITOY_AUDIO_FRAME 160                 /* samples per 10 ms frame */
#define AITOY_AUDIO_OUT_US 30000              /* the speaker path after a write returns (queue + DMA), nominal */

/*
 * The board's audio, from mg_app_start (not in SAFE mode): the path, the
 * reply's playback task on mg_play, and push-to-talk on mg_voice, at the
 * stored speaker volume. This component also defines the audio hooks mg_bk.h
 * names (mg_bk_audio_play_kick, _capture_request, _set_volume, _mic_gain ...).
 */
void aitoy_audio_start(void);

/* One 10 ms frame of mic PCM (echo-cancelled while AEC runs), on the capture task. end_us: its last sample's time. */
typedef void (*aitoy_audio_capture_cb_t)(const int16_t *pcm, size_t n, uint64_t end_us, void *arg);

typedef enum {
    AITOY_AEC_OFF,
    AITOY_AEC_ON,
    AITOY_AEC_AUTO,    /* on while a reply stream is open or the device's sound plays (and 500 ms after); never off in a capture */
} aitoy_aec_mode_t;

typedef struct {
    uint32_t mic_frames, mic_overruns, mic_gaps;   /* gaps: flash writes stopped the ADC */
    uint32_t spk_frames, spk_underruns;            /* underruns: the DAC took a frame while audio was due */
    uint32_t spk_dry_ms, spk_longest_dry_ms;
    uint32_t amp_ons, amp_offs;
    uint32_t aec_frames, aec_us_max, aec_us_avg;   /* per AEC frame (20 ms) */
    uint32_t aec_changes;                          /* on/off switches since boot */
    uint32_t cap_us_max;                           /* the capture callback's longest */
    uint32_t queued_us;                            /* speaker audio held now (queue + DMA) */
    bool amp_on, aec_on, mic_single, dc_on;
    uint8_t volume, mic_level, spk_level, mic_meter, mic_ana;
    int mic_gain_db, dac_dig, dac_ana;
} aitoy_audio_stats_t;

/* Starts the ADC, the DAC (muted, playing silence) and the capture task; idempotent. 0 or a negative error. */
int aitoy_audio_path_start(void);
void aitoy_audio_stop(void);
bool aitoy_audio_running(void);

/* The mic's one consumer (the voice task); NULL clears it. */
void aitoy_audio_set_capture_cb(aitoy_audio_capture_cb_t cb, void *arg);

/* Plays n samples, blocking at the speaker's pace (about 20 ms queued ahead). False when the path is down. */
bool aitoy_audio_speaker_write(const int16_t *pcm, size_t n);
/* The audio held after speaker_write returns (queue + DMA), us. */
uint32_t aitoy_audio_speaker_depth_us(void);
/*
 * The barge-in echo rule: silences what the speaker still holds at once
 * (faded over 5 ms, no click) and copies the unplayed samples into keep,
 * oldest first (at most max); returns how many.
 */
size_t aitoy_audio_speaker_clear(int16_t *keep, size_t max);
/* The player stops writing on purpose: the silence until its next write isn't an underrun. */
void aitoy_audio_speaker_rest(void);

/* Speaker volume 0-100 (0: amp off); changes ramp at 1 dB per 10 ms. */
void aitoy_audio_set_volume(uint8_t volume);
uint8_t aitoy_audio_volume(void);
/* set_mic_gain's level 1-100 (50: the board's tuned gain), 0 back to the board's own. */
void aitoy_audio_set_mic_level(uint8_t level);

/* Live levels 0-100 for the eyes: the mic, and what the speaker plays. */
uint8_t aitoy_audio_mic_meter(void);
uint8_t aitoy_audio_speaker_meter(void);

void aitoy_audio_set_aec(aitoy_aec_mode_t mode);
aitoy_aec_mode_t aitoy_audio_aec_mode(void);

void aitoy_audio_get_stats(aitoy_audio_stats_t *out);

/* The console words (aud ...); called by aitoy_audio_path_start. */
void aitoy_audio_cli_init(void);

#ifdef __cplusplus
}
#endif
