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

#include "mg_opus.h"

#include <string.h>

/* libopus's CELT layer (celt/celt.h of the 1.6.1 release esp32/components/libopus fetches), built as that
 * component builds the library (opus_config.cmake: FIXED_POINT, DISABLE_FLOAT_API, VAR_ARRAYS). */
#include "celt.h"
#include "opus_defines.h"

_Static_assert(sizeof(opus_res) == sizeof(int16_t), "fixed point without ENABLE_RES24: 16-bit PCM in and out");

/* What opus_encode gives the CELT layer for a CELT-only wideband stream (src/opus_encoder.c): bands up to
 * 8 kHz, 16-bit input. */
#define WB_END_BAND 17
#define LSB_DEPTH 16
/* The last CELT band of each bandwidth a CELT-only TOC names (src/opus_decoder.c): NB, WB, SWB, FB. */
static const uint8_t END_BAND[4] = { 13, 17, 19, 21 };

static CELTEncoder *enc_of(mg_opus_enc_t *e)
{
    return (CELTEncoder *)(void *)e->st.bytes;
}

static CELTDecoder *dec_of(mg_opus_dec_t *d)
{
    return (CELTDecoder *)(void *)d->st.bytes;
}

size_t mg_opus_enc_state_size(void)
{
    return (size_t)celt_encoder_get_size(1);
}

size_t mg_opus_dec_state_size(void)
{
    return (size_t)celt_decoder_get_size(1);
}

bool mg_opus_enc_init(mg_opus_enc_t *e)
{
    memset(e, 0, sizeof(*e));
    if (mg_opus_enc_state_size() > sizeof(e->st.bytes)) {
        return false;
    }
    CELTEncoder *st = enc_of(e);
    if (celt_encoder_init(st, MG_OPUS_RATE, 1, 0) != OPUS_OK) {
        return false;
    }
    /* Set up as opus_encode sets it for a CELT-only CBR stream: Opus framing (the TOC is ours, no CELT
     * custom-mode header), the byte budget fixing the size of every packet. */
    celt_encoder_ctl(st, CELT_SET_SIGNALLING(0));
    celt_encoder_ctl(st, OPUS_SET_COMPLEXITY(MG_OPUS_COMPLEXITY));
    celt_encoder_ctl(st, OPUS_SET_VBR(0));
    celt_encoder_ctl(st, OPUS_SET_BITRATE(OPUS_BITRATE_MAX));
    celt_encoder_ctl(st, OPUS_SET_LSB_DEPTH(LSB_DEPTH));
    celt_encoder_ctl(st, CELT_SET_CHANNELS(1));
    celt_encoder_ctl(st, CELT_SET_START_BAND(0));
    celt_encoder_ctl(st, CELT_SET_END_BAND(WB_END_BAND));
    celt_encoder_ctl(st, CELT_SET_PREDICTION(2));
    return true;
}

size_t mg_opus_encode(mg_opus_enc_t *e, const int16_t *pcm, uint8_t out[MG_OPUS_FRAME_BYTES])
{
    out[0] = MG_OPUS_TOC;
    int n = celt_encode_with_ec(enc_of(e), (const opus_res *)pcm, MG_OPUS_FRAME_SAMPLES, out + 1,
                                MG_OPUS_FRAME_BYTES - 1, NULL);
    return n == MG_OPUS_FRAME_BYTES - 1 ? MG_OPUS_FRAME_BYTES : 0;
}

bool mg_opus_dec_init(mg_opus_dec_t *d)
{
    memset(d, 0, sizeof(*d));
    if (mg_opus_dec_state_size() > sizeof(d->st.bytes)) {
        return false;
    }
    CELTDecoder *st = dec_of(d);
    if (celt_decoder_init(st, MG_OPUS_RATE, 1) != OPUS_OK) {
        return false;
    }
    celt_decoder_ctl(st, CELT_SET_SIGNALLING(0));
    d->last_samples = MG_OPUS_FRAME_SAMPLES;
    return true;
}

uint32_t mg_opus_toc_us(uint8_t toc)
{
    unsigned config = toc >> 3;
    if (config < 16 || (toc & 0x04)) {
        return 0;   /* SILK or hybrid; or stereo */
    }
    return 2500u << (config & 3);
}

/* Where a one-frame packet's frame is (RFC 6716, 3.2): after the TOC (code 0), or after code 3's frame count
 * (1) and its padding length, with the padding at the end. False for two frames (codes 1 and 2), code 3 with
 * another count, or a header longer than the packet. */
static bool one_frame(const uint8_t *pkt, size_t len, size_t *off, size_t *flen)
{
    if (!len) {
        return false;
    }
    if ((pkt[0] & 0x03) == 0) {
        *off = 1;
        *flen = len - 1;
        return true;
    }
    if ((pkt[0] & 0x03) != 3 || len < 2 || (pkt[1] & 0x3f) != 1) {
        return false;
    }
    size_t at = 2, pad = 0;
    if (pkt[1] & 0x40) {
        /* The padding length: each 255 is 254 bytes and another length byte; the last byte adds its value. */
        uint8_t b;
        do {
            if (at >= len) {
                return false;
            }
            b = pkt[at++];
            pad += b == 255 ? 254 : b;
        } while (b == 255);
    }
    if (pad > len - at) {
        return false;
    }
    *off = at;
    *flen = len - at - pad;
    return true;
}

uint32_t mg_opus_packet_us(const uint8_t *pkt, size_t len)
{
    size_t off, flen;
    if (!pkt || !one_frame(pkt, len, &off, &flen) || flen > 1275) {
        return 0;   /* 1275: the longest Opus frame (RFC 6716, 3.2.1) */
    }
    return mg_opus_toc_us(pkt[0]);
}

int mg_opus_decode(mg_opus_dec_t *d, const uint8_t *pkt, size_t len, int16_t *pcm, size_t cap)
{
    CELTDecoder *st = dec_of(d);
    if (!pkt || len <= 1) {
        /* Lost (a TOC alone is too, as opus_decode reads it): the decoder's concealment, in the longest CELT
         * frame that is no longer than the last packet or than `cap` (opus_decode_frame: 20, 10, 5, 2.5 ms). */
        int n = d->last_samples;
        while ((size_t)n > cap && n > MG_OPUS_RATE / 400) {
            n >>= 1;
        }
        if ((size_t)n > cap) {
            return -1;
        }
        return celt_decode_with_ec(st, NULL, 0, (opus_res *)pcm, n, NULL, 0) == n ? n : -1;
    }
    size_t off = 0, flen = 0;
    uint32_t us = one_frame(pkt, len, &off, &flen) && flen <= 1275 ? mg_opus_toc_us(pkt[0]) : 0;
    int n = (int)(us * (MG_OPUS_RATE / 1000) / 1000);   /* 40, 80, 160 or 320 */
    if (!us || (size_t)n > cap) {
        return -1;
    }
    if (flen > 1) {
        /* An empty frame (padding only) is concealed by the decoder, as opus_decode does, with no band change. */
        celt_decoder_ctl(st, CELT_SET_END_BAND(END_BAND[((pkt[0] >> 3) - 16) >> 2]));
    }
    if (celt_decode_with_ec(st, pkt + off, (int)flen, (opus_res *)pcm, n, NULL, 0) != n) {
        return -1;
    }
    d->last_samples = (uint16_t)n;
    return n;
}
