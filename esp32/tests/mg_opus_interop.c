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
 * mg_opus.c against stock libopus (the whole 1.6.1 release, its public API):
 * opus_decode plays the firmware's packets exactly as mg_opus_decode does, and
 * mg_opus_decode plays what opus_encode makes for the same stream (CELT only,
 * 16 kHz mono, 16 kb/s CBR, complexity 5, wideband), sample for sample; also
 * at 2.5, 5 and 10 ms a packet, padded as a CBR encoder pads them
 * (opus_packet_pad: code 3, one frame), and concealed 10 ms at a time after
 * 20 ms packets, as the player asks.
 */

#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "mg_opus.h"
#include "opus.h"

#define RATE 16000
#define FRAMES 200
#define N (FRAMES * MG_OPUS_FRAME_SAMPLES)

static int failures, checks;
#define CHECK(c)                                                                  \
    do {                                                                          \
        checks++;                                                                 \
        if (!(c)) {                                                               \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            failures++;                                                           \
        }                                                                         \
    } while (0)

static int16_t pcm[N];

static void make_signal(void)
{
    /* A vowel with a pitch glide, then noise, then quiet, in turn. */
    double phase = 0;
    unsigned seed = 7;
    for (int i = 0; i < N; i++) {
        double t = (double)i / RATE, v = 0;
        int part = (i / 4000) % 3;
        if (part == 0) {
            phase += 2 * M_PI * (120 + 60 * t) / RATE;
            for (int h = 1; h <= 12; h++) {
                v += sin(h * phase) / h * (h < 4 ? 1.0 : 0.4);
            }
            v *= 6000;
        } else if (part == 1) {
            seed = seed * 1103515245u + 12345u;
            v = ((int)(seed >> 16 & 0x7fff) - 16384) / 4.0;
        } else {
            v = 300 * sin(2 * M_PI * 440 * t);
        }
        pcm[i] = (int16_t)v;
    }
}

int main(void)
{
    make_signal();
    static mg_opus_enc_t me;
    static mg_opus_dec_t md, md2;
    CHECK(mg_opus_enc_init(&me) && mg_opus_dec_init(&md) && mg_opus_dec_init(&md2));
    int err = 0;
    OpusDecoder *od = opus_decoder_create(RATE, 1, &err);
    OpusDecoder *od2 = opus_decoder_create(RATE, 1, &err);
    OpusEncoder *oe = opus_encoder_create(RATE, 1, OPUS_APPLICATION_RESTRICTED_CELT, &err);
    CHECK(od && od2 && oe);
    if (!od || !od2 || !oe) {
        return 1;
    }
    opus_encoder_ctl(oe, OPUS_SET_BITRATE(MG_OPUS_KBPS * 1000));
    opus_encoder_ctl(oe, OPUS_SET_VBR(0));
    opus_encoder_ctl(oe, OPUS_SET_COMPLEXITY(MG_OPUS_COMPLEXITY));
    opus_encoder_ctl(oe, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND));
    int ours_same = 0, theirs_same = 0, identical = 0;
    for (int i = 0; i < FRAMES; i++) {
        const int16_t *in = pcm + i * MG_OPUS_FRAME_SAMPLES;
        int16_t a[MG_OPUS_FRAME_SAMPLES], b[MG_OPUS_FRAME_SAMPLES];
        /* The firmware's packet, both decoders. */
        uint8_t p[MG_OPUS_FRAME_BYTES];
        CHECK(mg_opus_encode(&me, in, p) == MG_OPUS_FRAME_BYTES);
        CHECK(opus_packet_get_nb_frames(p, sizeof(p)) == 1 && opus_packet_get_samples_per_frame(p, RATE) == 320 &&
              opus_packet_get_bandwidth(p) == OPUS_BANDWIDTH_WIDEBAND && opus_packet_get_nb_channels(p) == 1);
        int na = mg_opus_decode(&md, p, sizeof(p), a, MG_OPUS_FRAME_SAMPLES);
        int nb = opus_decode(od, p, sizeof(p), b, MG_OPUS_FRAME_SAMPLES, 0);
        CHECK(na == 320 && nb == 320);
        ours_same += na == nb && !memcmp(a, b, sizeof(a));
        /* The stock encoder's packet for the same audio, both decoders. */
        uint8_t q[256];
        int nq = opus_encode(oe, in, MG_OPUS_FRAME_SAMPLES, q, sizeof(q));
        CHECK(nq == MG_OPUS_FRAME_BYTES && q[0] == MG_OPUS_TOC);
        na = mg_opus_decode(&md2, q, (size_t)(nq > 0 ? nq : 0), a, MG_OPUS_FRAME_SAMPLES);
        nb = opus_decode(od2, q, nq, b, MG_OPUS_FRAME_SAMPLES, 0);
        CHECK(na == 320 && nb == 320);
        theirs_same += na == nb && !memcmp(a, b, sizeof(a));
        identical += nq == MG_OPUS_FRAME_BYTES && !memcmp(p, q, sizeof(p));
    }
    CHECK(ours_same == FRAMES && theirs_same == FRAMES);
    /* Both decoders conceal a lost packet alike. */
    int16_t a[MG_OPUS_FRAME_SAMPLES], b[MG_OPUS_FRAME_SAMPLES];
    CHECK(mg_opus_decode(&md, NULL, 0, a, MG_OPUS_FRAME_SAMPLES) == 320 &&
          opus_decode(od, NULL, 0, b, MG_OPUS_FRAME_SAMPLES, 0) == 320 && !memcmp(a, b, sizeof(a)));
    printf("opus interop: %d/%d of the firmware's packets decode alike, %d/%d of opus_encode's; %d/%d identical packets\n",
           ours_same, FRAMES, theirs_same, FRAMES, identical, FRAMES);

    /* Concealment as the player asks for it, 10 ms at a time after 20 ms packets: what opus_decode gives for
     * 10 ms asked, both halves, and the next packet follows on both decoders alike. */
    {
        int16_t c[2][160], e[2][160], na2[320], nb2[320];
        bool same = true;
        for (int i = 0; i < 2; i++) {
            same &= mg_opus_decode(&md, NULL, 0, c[i], 160) == 160 && opus_decode(od, NULL, 0, e[i], 160, 0) == 160 &&
                    !memcmp(c[i], e[i], sizeof(c[i]));
        }
        uint8_t p[MG_OPUS_FRAME_BYTES];
        CHECK(mg_opus_encode(&me, pcm, p) == MG_OPUS_FRAME_BYTES);
        same &= mg_opus_decode(&md, p, sizeof(p), na2, 320) == 320 && opus_decode(od, p, sizeof(p), nb2, 320, 0) == 320 &&
                !memcmp(na2, nb2, sizeof(na2));
        printf("opus interop: a lost 20 ms packet concealed 10 ms at a time, and the packet after it, decode alike: %s\n",
               same ? "yes" : "no");
        CHECK(same);
    }

    /* Every CELT packet length (2.5, 5, 10 ms) as opus_encode makes it (16 kb/s CBR), and each one padded as
     * opus_packet_pad pads a CBR packet (code 3, one frame, the padding at the end): mg_opus_decode takes all of
     * them, plays them as opus_decode does, and a padded packet as the packet it holds. */
    static const int LENS[] = { 40, 80, 160 };
    for (size_t li = 0; li < sizeof(LENS) / sizeof(LENS[0]); li++) {
        int n = LENS[li];
        static mg_opus_dec_t m1, m2;
        CHECK(mg_opus_dec_init(&m1) && mg_opus_dec_init(&m2));
        OpusDecoder *o1 = opus_decoder_create(RATE, 1, &err), *o2 = opus_decoder_create(RATE, 1, &err);
        OpusEncoder *e = opus_encoder_create(RATE, 1, OPUS_APPLICATION_RESTRICTED_CELT, &err);
        CHECK(o1 && o2 && e);
        if (!o1 || !o2 || !e) {
            return 1;
        }
        opus_encoder_ctl(e, OPUS_SET_BITRATE(MG_OPUS_KBPS * 1000));
        opus_encoder_ctl(e, OPUS_SET_VBR(0));
        opus_encoder_ctl(e, OPUS_SET_COMPLEXITY(MG_OPUS_COMPLEXITY));
        opus_encoder_ctl(e, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND));
        int alike = 0, padded_alike = 0, packets = N / n, bytes = 0;
        for (int i = 0; i < packets; i++) {
            uint8_t q[64];
            int nq = opus_encode(e, pcm + i * n, n, q, sizeof(q) - 8);
            bytes = nq;
            int16_t a[160], b[160], pa[160], pb[160];
            int ka = nq > 0 && mg_opus_packet_us(q, (size_t)nq) == (uint32_t)n * 1000000u / RATE
                         ? mg_opus_decode(&m1, q, (size_t)nq, a, 160)
                         : -1;
            int kb = opus_decode(o1, q, nq, b, 160, 0);
            alike += ka == n && kb == n && !memcmp(a, b, (size_t)n * sizeof(int16_t));
            CHECK(opus_packet_pad(q, nq, nq + 7) == OPUS_OK && (q[0] & 3) == 3 && q[1] == 0x41);
            int kpa = mg_opus_packet_us(q, (size_t)nq + 7) ? mg_opus_decode(&m2, q, (size_t)nq + 7, pa, 160) : -1;
            int kpb = opus_decode(o2, q, nq + 7, pb, 160, 0);
            padded_alike += kpa == n && kpb == n && !memcmp(pa, pb, (size_t)n * sizeof(int16_t)) &&
                            !memcmp(pa, a, (size_t)n * sizeof(int16_t));
        }
        printf("opus interop %.1f ms: %d B packets, %d/%d decode alike, %d/%d padded ones too\n", n * 1000.0 / RATE,
               bytes, alike, packets, padded_alike, packets);
        CHECK(alike == packets && padded_alike == packets);
        opus_decoder_destroy(o1);
        opus_decoder_destroy(o2);
        opus_encoder_destroy(e);
    }
    opus_decoder_destroy(od);
    opus_decoder_destroy(od2);
    opus_encoder_destroy(oe);
    if (failures) {
        fprintf(stderr, "FAIL: %d checks\n", failures);
        return 1;
    }
    printf("PASS mg_opus interop (%d checks)\n", checks);
    return 0;
}
