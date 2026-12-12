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

/* Signal helpers for the audio path (aitoy_dsp.h). */
#include "aitoy_dsp.h"

#include <math.h>
#include <stdbool.h>

#define RATE 16000
#define PI_F 3.14159265f

float aitoy_dbfs(const int16_t *pcm, size_t n)
{
    if (!n) {
        return -120.0f;
    }
    int64_t acc = 0;
    for (size_t i = 0; i < n; i++) {
        acc += (int32_t)pcm[i] * pcm[i];
    }
    if (!acc) {
        return -120.0f;
    }
    float ms = (float)acc / (float)n;
    return 10.0f * log10f(ms / (32768.0f * 32768.0f));
}

float aitoy_peak_dbfs(const int16_t *pcm, size_t n)
{
    int32_t peak = 0;
    for (size_t i = 0; i < n; i++) {
        int32_t v = pcm[i] < 0 ? -(int32_t)pcm[i] : pcm[i];
        peak = v > peak ? v : peak;
    }
    return peak ? 20.0f * log10f((float)peak / 32768.0f) : -120.0f;
}

uint8_t aitoy_meter_value(const aitoy_meter_t *m)
{
    float v = m->rise * 100.0f / (AITOY_METER_TOP_DB - AITOY_METER_FLOOR_DB);
    return v <= 0.0f ? 0 : v >= 100.0f ? 100 : (uint8_t)(v + 0.5f);
}

uint8_t aitoy_meter_feed(aitoy_meter_t *m, const int16_t *pcm, size_t n)
{
    float rise = aitoy_dbfs(pcm, n) - AITOY_METER_FLOOR_DB;
    float fall = 3.0f * (float)n / 160.0f;   /* 3 dB per 10 ms */
    if (rise < 0.0f) {
        rise = 0.0f;
    }
    m->rise = rise >= m->rise ? rise : (m->rise - fall > rise ? m->rise - fall : rise);
    return aitoy_meter_value(m);
}

int aitoy_volume_db(uint8_t volume)
{
    if (!volume) {
        return -99;
    }
    if (volume > 100) {
        volume = 100;
    }
    /* round(-(100 - v) * range / 99), in integers */
    return -(((100 - volume) * AITOY_VOLUME_RANGE_DB * 2 + 99) / 198);
}

int aitoy_volume_to_dac(uint8_t volume)
{
    if (!volume) {
        return -1;
    }
    int g = AITOY_DAC_DIG_MAX + aitoy_volume_db(volume);
    return g < 0 ? 0 : g > 0x3f ? 0x3f : g;
}

static int lerp_db(int lo, int hi, int num, int den)
{
    int x = lo * 2 * den + (hi - lo) * num * 2;
    return x >= 0 ? (x + den) / (2 * den) : -((-x + den) / (2 * den));
}

int aitoy_mic_level_db(uint8_t level)
{
    if (!level) {
        return AITOY_MIC_TUNED_DB;
    }
    if (level > 100) {
        level = 100;
    }
    if (level <= 50) {
        return lerp_db(AITOY_MIC_FLOOR_DB, AITOY_MIC_TUNED_DB, level - 1, 49);
    }
    return lerp_db(AITOY_MIC_TUNED_DB, AITOY_MIC_CEIL_DB, level - 50, 50);
}

int aitoy_mic_db_to_adc(int db)
{
    int g = AITOY_ADC_DIG_0DB + db;
    return g < 0 ? 0 : g > 0x3f ? 0x3f : g;
}

void aitoy_tone_init(aitoy_tone_t *t, uint32_t freq_hz, float peak_dbfs, uint32_t total_n)
{
    t->phase = 0;
    t->step = (uint32_t)((double)freq_hz * 4294967296.0 / RATE);
    t->amp = (int32_t)(32767.0f * powf(10.0f, peak_dbfs / 20.0f));
    t->pos = 0;
    t->total = total_n;
}

size_t aitoy_tone_fill(aitoy_tone_t *t, int16_t *out, size_t n)
{
    const uint32_t fade = RATE / 200;   /* 5 ms */
    size_t tone = 0;
    for (size_t i = 0; i < n; i++, t->pos++) {
        if (t->pos >= t->total) {
            out[i] = 0;
            continue;
        }
        float s = sinf((float)t->phase * (2.0f * PI_F / 4294967296.0f));
        t->phase += t->step;
        int32_t a = t->amp;
        uint32_t left = t->total - t->pos;
        if (t->pos < fade) {
            a = a * (int32_t)t->pos / (int32_t)fade;
        } else if (left < fade) {
            a = a * (int32_t)left / (int32_t)fade;
        }
        out[i] = (int16_t)(s * (float)a);
        tone++;
    }
    return tone;
}

float aitoy_tone_dbfs(const int16_t *pcm, size_t n, uint32_t freq_hz)
{
    if (!n) {
        return -120.0f;
    }
    float w = 2.0f * PI_F * (float)freq_hz / RATE, c = 2.0f * cosf(w);
    float s1 = 0.0f, s2 = 0.0f;
    for (size_t i = 0; i < n; i++) {
        float s = (float)pcm[i] / 32768.0f + c * s1 - s2;
        s2 = s1;
        s1 = s;
    }
    float power = s1 * s1 + s2 * s2 - c * s1 * s2;
    /* A full-scale sine over n samples gives (n / 2)^2. */
    float ref = (float)n * (float)n / 4.0f;
    return power > 0.0f ? 10.0f * log10f(power / ref) : -120.0f;
}

void aitoy_dcblock_run(aitoy_dcblock_t *d, int16_t *pcm, size_t n)
{
    const int32_t r = 32604;   /* 0.995 in Q15 */
    int32_t x1 = d->x1, y1 = d->y1;
    for (size_t i = 0; i < n; i++) {
        int32_t x = pcm[i];
        y1 = (x - x1) * 256 + (int32_t)(((int64_t)y1 * r) >> 15);   /* a multiply: x - x1 is often negative */
        x1 = x;
        int32_t y = (y1 + (y1 >= 0 ? 128 : -128)) / 256;
        pcm[i] = (int16_t)(y > 32767 ? 32767 : y < -32768 ? -32768 : y);
    }
    d->x1 = x1;
    d->y1 = y1;
}

float aitoy_mean(const int16_t *pcm, size_t n)
{
    int64_t acc = 0;
    for (size_t i = 0; i < n; i++) {
        acc += pcm[i];
    }
    return n ? (float)acc / (float)n : 0.0f;
}

float aitoy_ac_dbfs(const int16_t *pcm, size_t n)
{
    if (!n) {
        return -120.0f;
    }
    float m = aitoy_mean(pcm, n);
    double acc = 0.0;
    for (size_t i = 0; i < n; i++) {
        double d = (double)pcm[i] - m;
        acc += d * d;
    }
    double ms = acc / (double)n / (32768.0 * 32768.0);
    return ms > 1e-14 ? (float)(10.0 * log10(ms)) : -120.0f;
}
