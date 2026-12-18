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

#include "mg_opus_bench.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "mg_codec.h"
#include "mg_opus.h"
#include "mg_play.h"
#include "mgcommands.h"

/* sin(2 pi p / 2^16) * a in integers (Bhaskara's approximation, as xplat/tests/signal.h). */
static int32_t isin(uint32_t p, int32_t a)
{
    int64_t u = p & 0x7fff, v = 0x8000 - u;
    int64_t s = (int64_t)a * 16 * u * v / (5 * (int64_t)0x8000 * 0x8000 - 4 * u * v);
    return (int32_t)(p & 0x8000 ? -s : s);
}

void mg_opus_bench_signal(int16_t *out, size_t n)
{
    /* 0.75 s cycles: 400 ms of a vowel (8 harmonics shaped like formants, the pitch gliding from 110 to
     * 190 Hz, faded in and out), 150 ms of noise (a fricative), 200 ms of silence. */
    static const int16_t AMP[8] = { 2600, 3400, 2200, 1200, 1500, 900, 500, 300 };
    uint32_t ph = 0, rng = 12345u;
    for (size_t i = 0; i < n; i++) {
        uint32_t t = (uint32_t)(i % 12000);
        int32_t v = 0;
        if (t < 6400) {
            uint32_t f0 = 110 + 80 * t / 6400;
            ph += f0 * 65536u / 16000u;
            for (uint32_t h = 0; h < 8; h++) {
                v += isin(ph * (h + 1), AMP[h]);
            }
            int32_t env = t < 800 ? (int32_t)t * 4096 / 800 : t > 5600 ? (int32_t)(6400 - t) * 4096 / 800 : 4096;
            v = v * env / 4096;
        } else if (t < 8800) {
            rng = rng * 1664525u + 1013904223u;
            v = ((int32_t)(rng >> 16) - 32768) / 6;
        }
        out[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
}

uint64_t mg_opus_bench_fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ b[i]) * 0x100000001b3ull;
    }
    return h;
}

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mg_voice.h"

#define SECS 5
#define FRAMES (SECS * 1000000 / MG_OPUS_FRAME_US)
#define SAMPLES (FRAMES * MG_OPUS_FRAME_SAMPLES)
/* Each half runs on a task with the stack of the one that runs it for real: encoding on the voice task's
 * (components/muse/muse_voice.c: 6144 + MG_VOICE_ENCODER_STACK), decoding on the player's (mg_ble.c,
 * PLAYER_STACK), so the line shows how much of each they use. */
#define ENC_STACK (6144 + MG_VOICE_ENCODER_STACK)
#define DEC_STACK (4096 + MG_OPUS_DECODE_STACK)

typedef struct {
    int64_t sum;
    int64_t max;
    uint32_t n;
} span_t;

/* What the encoding task hands the decoding one, and what comes back. */
typedef struct {
    const uint8_t *pk;
    mg_dec_t *d;
    span_t dec;
    int64_t conceal_us;
    uint32_t bad;
    uint64_t pcm_hash;
    uint32_t stack_used;
} dec_run_t;

static TaskHandle_t s_enc_task, s_dec_task;
static atomic_bool s_busy;
static bool s_dump;
static dec_run_t s_dec;

static void span_add(span_t *s, int64_t us)
{
    s->sum += us;
    s->max = us > s->max ? us : s->max;
    s->n++;
}

static void *psram(size_t n)
{
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_malloc(n, MALLOC_CAP_8BIT);
}

/* The playback half: every packet through mg_dec_t as the player decodes, then one lost packet. */
static void decode_all(dec_run_t *r)
{
    int16_t out[MG_OPUS_FRAME_SAMPLES];
    mg_play_params_t pp = { .codec = mg_data_type_audio_opus, .rate = MG_OPUS_RATE, .channels = 1,
                            .frame_bytes = MG_OPUS_FRAME_BYTES };
    r->pcm_hash = MG_OPUS_BENCH_FNV_INIT;
    if (mg_play_check(&pp) || !mg_dec_open(r->d, &pp)) {
        r->bad = FRAMES;
        return;
    }
    for (uint32_t i = 0; i < FRAMES; i++) {
        int64_t t0 = esp_timer_get_time();
        size_t o = mg_dec_run(r->d, r->pk + i * MG_OPUS_FRAME_BYTES, MG_OPUS_FRAME_BYTES, out, MG_OPUS_FRAME_SAMPLES);
        span_add(&r->dec, esp_timer_get_time() - t0);
        r->bad += o != MG_OPUS_FRAME_SAMPLES;
        r->pcm_hash = mg_opus_bench_fnv(r->pcm_hash, out, o * sizeof(int16_t));
        if (i % 10 == 9) {
            vTaskDelay(1);   /* the core's other tasks, and its idle task's watchdog */
        }
    }
    int64_t t0 = esp_timer_get_time();
    r->bad += mg_dec_conceal(r->d, out, MG_OPUS_FRAME_SAMPLES, MG_OPUS_FRAME_US) != MG_OPUS_FRAME_SAMPLES;
    r->conceal_us = esp_timer_get_time() - t0;
    mg_dec_close(r->d);
}

static void dec_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        decode_all(&s_dec);
        s_dec.stack_used = DEC_STACK - (uint32_t)uxTaskGetStackHighWaterMark(NULL);
        xTaskNotifyGive(s_enc_task);
    }
}

/* The capture half, then the playback half on the other task, then the line. */
static void bench(int16_t *pcm, uint8_t *pk, mg_encoder_t *e, mg_dec_t *d, bool dump)
{
    mg_opus_bench_signal(pcm, SAMPLES);
    if (!mg_encoder_open(e, mg_data_type_audio_opus)) {
        printf("@opus.bench the encoder didn't open (state %u B, room %u)\n", (unsigned)mg_opus_enc_state_size(),
               (unsigned)MG_OPUS_ENC_STATE_BYTES);
        return;
    }
    span_t enc = { 0 };
    uint32_t bad = 0;
    for (uint32_t i = 0; i < FRAMES; i++) {
        uint8_t *p = pk + i * MG_OPUS_FRAME_BYTES;
        int64_t t0 = esp_timer_get_time();
        size_t got = mg_encoder_feed(e, pcm + i * MG_OPUS_FRAME_SAMPLES, MG_OPUS_FRAME_SAMPLES, p, MG_OPUS_FRAME_BYTES);
        span_add(&enc, esp_timer_get_time() - t0);
        bad += got != MG_OPUS_FRAME_BYTES || p[0] != MG_OPUS_TOC;
        if (i % 10 == 9) {
            vTaskDelay(1);
        }
    }
    uint32_t enc_used = ENC_STACK - (uint32_t)uxTaskGetStackHighWaterMark(NULL);
    memset(&s_dec, 0, sizeof(s_dec));
    s_dec.pk = pk;
    s_dec.d = d;
    xTaskNotifyGive(s_dec_task);
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    bad += s_dec.bad;
    const span_t *dec = &s_dec.dec;
    /* Encode and decode's share of one core: their time per 20 ms of audio, in tenths of a percent. */
    uint32_t cpu_pm = (uint32_t)((enc.sum + dec->sum) * 1000 / ((int64_t)FRAMES * MG_OPUS_FRAME_US));
    uint64_t hp = mg_opus_bench_fnv(MG_OPUS_BENCH_FNV_INIT, pk, FRAMES * MG_OPUS_FRAME_BYTES);
    printf("@opus.bench {\"frames\":%u,\"bad\":%" PRIu32 ",\"bytes\":%u,\"toc\":\"%02x\","
           "\"enc_us\":{\"avg\":%" PRId64 ",\"max\":%" PRId64 "},\"dec_us\":{\"avg\":%" PRId64 ",\"max\":%" PRId64
           "},\"conceal_us\":%" PRId64 ",\"cpu_pct\":%" PRIu32 ".%" PRIu32 ",\"enc_stack\":{\"size\":%u,\"used\":%" PRIu32
           "},\"dec_stack\":{\"size\":%u,\"used\":%" PRIu32 "},\"enc_state\":%u,\"dec_state\":%u,"
           "\"packets\":\"%016" PRIx64 "\",\"pcm\":\"%016" PRIx64 "\"}\n",
           (unsigned)FRAMES, bad, (unsigned)MG_OPUS_FRAME_BYTES, MG_OPUS_TOC, enc.sum / enc.n, enc.max,
           dec->n ? dec->sum / dec->n : 0, dec->max, s_dec.conceal_us, cpu_pm / 10, cpu_pm % 10, (unsigned)ENC_STACK,
           enc_used, (unsigned)DEC_STACK, s_dec.stack_used, (unsigned)mg_opus_enc_state_size(),
           (unsigned)mg_opus_dec_state_size(), hp, s_dec.pcm_hash);
    if (dump) {
        char hex[2 * MG_OPUS_FRAME_BYTES + 1];
        for (uint32_t i = 0; i < FRAMES; i++) {
            for (size_t b = 0; b < MG_OPUS_FRAME_BYTES; b++) {
                snprintf(hex + 2 * b, 3, "%02x", pk[i * MG_OPUS_FRAME_BYTES + b]);
            }
            printf("@opus.pkt %" PRIu32 " %s\n", i, hex);
        }
    }
}

static void run(bool dump)
{
    int16_t *pcm = psram(SAMPLES * sizeof(int16_t));
    uint8_t *pk = psram(FRAMES * MG_OPUS_FRAME_BYTES);
    mg_encoder_t *e = psram(sizeof(*e));
    mg_dec_t *d = psram(sizeof(*d));
    if (pcm && pk && e && d) {
        bench(pcm, pk, e, d, dump);
    } else {
        printf("@opus.bench no memory\n");
    }
    fflush(stdout);
    heap_caps_free(pcm);
    heap_caps_free(pk);
    heap_caps_free(e);
    heap_caps_free(d);
}

static void enc_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        run(s_dump);
        atomic_store(&s_busy, false);
    }
}

bool mg_opus_bench_start(bool dump)
{
    if (atomic_exchange(&s_busy, true)) {
        return false;
    }
    s_dump = dump;
    /* Kept once made, waiting for the next run: a PSRAM-stack task never deletes itself (muse_stack.h). */
    if (!s_dec_task && xTaskCreatePinnedToCoreWithCaps(dec_task, "opus_dec_bench", DEC_STACK, NULL, 5, &s_dec_task,
                                                       tskNO_AFFINITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_dec_task = NULL;
    }
    if (s_dec_task && !s_enc_task &&
        xTaskCreatePinnedToCoreWithCaps(enc_task, "opus_bench", ENC_STACK, NULL, 5, &s_enc_task, tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_enc_task = NULL;
    }
    if (!s_enc_task || !s_dec_task) {
        atomic_store(&s_busy, false);
        return false;
    }
    xTaskNotifyGive(s_enc_task);
    return true;
}
#endif
