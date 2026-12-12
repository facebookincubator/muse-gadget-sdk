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

/* Small signal helpers for the audio path (no RTOS). */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* RMS of n samples in dBFS (a full-scale square wave is 0); -120 for silence. */
float aitoy_dbfs(const int16_t *pcm, size_t n);
float aitoy_peak_dbfs(const int16_t *pcm, size_t n);

/*
 * The eyes' level meter, 0-100: -60 dBFS and below is 0, -10 dBFS and
 * above is 100, linear in dB between. It rises at once and falls about
 * 30 dB per 100 ms of 10 ms frames.
 */
typedef struct {
    float rise;   /* dB over AITOY_METER_FLOOR_DB (zeroed: silent) */
} aitoy_meter_t;
#define AITOY_METER_FLOOR_DB (-60.0f)
#define AITOY_METER_TOP_DB (-10.0f)
uint8_t aitoy_meter_feed(aitoy_meter_t *m, const int16_t *pcm, size_t n);
uint8_t aitoy_meter_value(const aitoy_meter_t *m);

/*
 * Speaker volume 0-100 onto the DAC's digital gain (0x00-0x3f: -45 to +18 dB,
 * 0x2d is 0 dB, 1 dB a step). 100 is AITOY_DAC_DIG_MAX, Beken's loudest
 * setting for this amp; 1 is AITOY_VOLUME_RANGE_DB under it, linear in dB.
 * 0 is off (the amp cut): -1.
 */
#define AITOY_DAC_DIG_MAX 0x20
#define AITOY_DAC_DIG_0DB 0x2d
#define AITOY_DAC_ANA 0x0a           /* analog -5 dB, Beken's for this board */
#define AITOY_VOLUME_RANGE_DB 32
int aitoy_volume_to_dac(uint8_t volume);
/* The speaker's gain at a volume, dB relative to volume 100 (0 for 100; -99 for off). */
int aitoy_volume_db(uint8_t volume);

/*
 * set_mic_gain's level (1-100, 50 the board's tuned gain; 0: no client level)
 * onto the ADC's digital gain (0x00-0x3f: -45 to +18 dB, 0x2d 0 dB): 1-50 from
 * AITOY_MIC_FLOOR_DB up to AITOY_MIC_TUNED_DB, 50-100 up to AITOY_MIC_CEIL_DB,
 * linear in dB, 1 dB steps.
 */
#define AITOY_ADC_DIG_0DB 0x2d
#define AITOY_MIC_TUNED_DB 3          /* Beken's 0x30 */
#define AITOY_MIC_FLOOR_DB (-12)
#define AITOY_MIC_CEIL_DB 15
#define AITOY_MIC_ANA 0x08            /* Beken's analog mic gain */
int aitoy_mic_level_db(uint8_t level);
int aitoy_mic_db_to_adc(int db);

/* A sine for tests: freq Hz at 16 kHz, peak amplitude in dBFS, 5 ms fades at both ends of total_n samples. */
typedef struct {
    uint32_t phase, step;
    int32_t amp;
    uint32_t pos, total;
} aitoy_tone_t;
void aitoy_tone_init(aitoy_tone_t *t, uint32_t freq_hz, float peak_dbfs, uint32_t total_n);
/* Fills n samples (silence past the end); returns how many were tone. */
size_t aitoy_tone_fill(aitoy_tone_t *t, int16_t *out, size_t n);

/* Goertzel power at freq Hz over n samples at 16 kHz, in dBFS of a full-scale sine. */
float aitoy_tone_dbfs(const int16_t *pcm, size_t n, uint32_t freq_hz);

/*
 * DC blocker for the mic (the ADC's own high-pass filters are bypassed by the
 * driver, so its offset reaches the samples): y = x - x[-1] + R y[-1], R =
 * 0.995 (-3 dB at 13 Hz at 16 kHz), in place, saturating.
 */
typedef struct {
    int32_t x1, y1;   /* y1 in Q8 */
} aitoy_dcblock_t;
void aitoy_dcblock_run(aitoy_dcblock_t *d, int16_t *pcm, size_t n);

/* Mean (DC) of n samples. */
float aitoy_mean(const int16_t *pcm, size_t n);
/* RMS of n samples with the mean removed, dBFS. */
float aitoy_ac_dbfs(const int16_t *pcm, size_t n);
