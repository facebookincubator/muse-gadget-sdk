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

/*
 * Opus for musegadgets BLE audio (mgcommands.h, audio_opus): CELT-only
 * packets (RFC 6716). A thin layer over the CELT encoder and decoder of
 * xiph.org's libopus 1.6.1 (the release, fetched at build time and checked
 * against its SHA-256; only its CELT files are built: esp32/components/libopus).
 *
 * Capture: 16 kHz mono, 20 ms frames, 16 kb/s CBR at complexity 5, so every
 * packet is MG_OPUS_FRAME_BYTES (40): the TOC byte MG_OPUS_TOC (config 23:
 * CELT-only, wideband, 20 ms; mono; one frame) and 39 bytes of CELT. Any Opus
 * decoder plays them (opus_decode at 16 kHz returns 320 samples a packet).
 *
 * Playback: CELT-only mono packets of one frame (TOC configs 16 to 31, any
 * bandwidth, 2.5 to 20 ms), decoded straight to 16 kHz: code 0, or code 3
 * with a frame count of 1, padded or not (how a CBR encoder fills a short
 * packet: libopus's opus_packet_pad). SILK and hybrid packets, stereo and
 * multi-frame packets are refused: they need the rest of libopus.
 *
 * No libopus header is needed to use this one: the states are opaque, sized
 * here, and the library's own sizes are checked at init. Encode and decode run
 * the codec's scratch arrays on the caller's stack (esp32/components/libopus builds
 * it with VAR_ARRAYS): a task that calls them adds MG_OPUS_ENCODE_STACK or
 * MG_OPUS_DECODE_STACK to its stack.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MG_OPUS_RATE 16000
#define MG_OPUS_FRAME_US 20000
#define MG_OPUS_FRAME_SAMPLES 320       /* 20 ms at 16 kHz */
#define MG_OPUS_KBPS 16                 /* CBR */
#define MG_OPUS_FRAME_BYTES 40          /* 16 kb/s x 20 ms: the TOC and 39 bytes of CELT */
#define MG_OPUS_COMPLEXITY 5
#define MG_OPUS_TOC 0xB8                /* config 23 (CELT-only, wideband, 20 ms) << 3, mono, code 0 (one frame) */
#define MG_OPUS_MAX_SAMPLES 320         /* the longest CELT-only frame at 16 kHz (20 ms) */

/* Room for the library's states (celt_encoder_get_size(1), celt_decoder_get_size(1): about 5 KB and
 * 9.5 KB in this build); init refuses a library that needs more. */
#define MG_OPUS_ENC_STATE_BYTES 5632
#define MG_OPUS_DEC_STATE_BYTES 10240
/* Stack one call takes, scratch arrays included: >opus.bench measured about 18.5 KB (encode) and 10 KB
 * (decode, concealment included) on the ESP32-S3; these leave 2 KB over. */
#define MG_OPUS_ENCODE_STACK 20480
#define MG_OPUS_DECODE_STACK 12288

typedef struct {
    union {
        uint64_t align;
        uint8_t bytes[MG_OPUS_ENC_STATE_BYTES];
    } st;
} mg_opus_enc_t;

typedef struct {
    union {
        uint64_t align;
        uint8_t bytes[MG_OPUS_DEC_STATE_BYTES];
    } st;
    uint16_t last_samples;          /* the last packet's length: what a lost one conceals */
} mg_opus_dec_t;

/* An encoder for capture (16 kHz mono, 16 kb/s CBR, complexity 5). False if the library's state doesn't fit. */
bool mg_opus_enc_init(mg_opus_enc_t *e);
/* One 20 ms frame (MG_OPUS_FRAME_SAMPLES) into one packet: returns MG_OPUS_FRAME_BYTES, or 0 on an error. */
size_t mg_opus_encode(mg_opus_enc_t *e, const int16_t *pcm, uint8_t out[MG_OPUS_FRAME_BYTES]);

bool mg_opus_dec_init(mg_opus_dec_t *d);
/*
 * One packet to 16 kHz mono PCM: returns the samples written (40 to 320), or
 * -1 for a packet this decoder doesn't take (see above) or a damaged one, or
 * if `cap` is short. `pkt` NULL (or a packet of the TOC alone) is a lost
 * packet: the decoder's concealment, as long as the last packet was (20 ms
 * before any) or as `cap` takes if that is shorter, in a whole CELT frame
 * (2.5, 5, 10 or 20 ms), as opus_decode conceals what it is asked for.
 */
int mg_opus_decode(mg_opus_dec_t *d, const uint8_t *pkt, size_t len, int16_t *pcm, size_t cap);

/* A CELT-only mono one-frame packet's duration (2500 to 20000 us, from its TOC); 0 for any other packet, or one
 * whose code 3 header doesn't fit its length. */
uint32_t mg_opus_packet_us(const uint8_t *pkt, size_t len);
/* The frame duration a CELT-only mono TOC byte names (2500 to 20000 us), whatever its frame count code; 0 for
 * SILK, hybrid or stereo. For a packet mg_opus_packet_us already took. */
uint32_t mg_opus_toc_us(uint8_t toc);

/* The library's own state sizes (the tests check MG_OPUS_*_STATE_BYTES against them). */
size_t mg_opus_enc_state_size(void);
size_t mg_opus_dec_state_size(void);

#ifdef __cplusplus
}
#endif
