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
 * The toy's JPEG decoder (lc_img.c), no third-party code: baseline and progressive JPEGs (spectral selection and
 * successive approximation), Huffman-coded, any sampling, 1 or 3 components (YCbCr; RGB under Adobe's transform 0 or
 * R/G/B component ids), restart intervals. It reads the stream once, front to back, and decodes at full size or at
 * 1/2, 1/4 or 1/8: of each 8x8 block it keeps the 8x8, 4x4, 2x2 or 1x1 lowest frequencies and computes that many
 * samples from them (a scaled IDCT, which is also the right low-pass for the shrink). Memory is the kept
 * coefficients per block and the output, never the file: a 3000x2000 progressive photo at 1/8 takes about 0.6 MB, a
 * 1200x800 one at 1/4 about 0.5 MB (22500 blocks at 16 bytes, and its 300x200 output), a 320x160 one at full size
 * about 0.3 MB.
 */
#ifndef LC_JPEG_H
#define LC_JPEG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lc_img.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Scans (SOS segments) taken in one picture: far more than any encoder writes (libjpeg's progressive script has 10);
 * more is refused, as each one costs a pass over the picture's blocks. */
#define LC_JPEG_MAX_SCANS 64
/* The blocks a picture's scans decode in all, in passes over every block of it: libjpeg's progressive script makes
 * at most 6 (each scan decodes every block of its components); more is refused. */
#define LC_JPEG_MAX_PASSES 16

/* A frame header, as lc_img.c reads it before choosing a decoder. */
typedef struct {
	uint8_t sof;          /* the SOF marker: 0xC0 baseline, 0xC1 extended, 0xC2 progressive */
	uint8_t precision;
	int width, height, comps;
	uint8_t id[3], samp[3], tq[3];   /* each component's id, H<<4|V, quantization table */
	uint32_t blocks;      /* 8x8 blocks over all components, padded to whole MCUs */
} lc_jpeg_info_t;

typedef struct {
	uint8_t *rgb;         /* w x h RGB888 (mem), the caller frees it */
	int w, h;
	int shift;            /* as decoded: 0, 1, 2 or 3 (full size, 1/2, 1/4, 1/8) */
	const char *why;      /* when it failed */
	bool transport;       /* the stream failed (the caller knows why) */
	bool oom;             /* no memory even at 1/8 */
} lc_jpeg_out_t;

/* The memory a decode at 1/2^shift takes (shift 0-3), from the frame header. */
size_t lc_jpeg_need(const lc_jpeg_info_t *info, bool progressive, int shift);

/* Decodes the stream (from its SOI) at 1/2^shift, or smaller when that scale's memory isn't there: all of it is
 * taken at the frame header, before the image data. Every 4096 blocks it asks rd whether to go on (a zero-length
 * read: < 0 ends it as a failed stream). 0, or < 0 with out->why. */
int lc_jpeg_decode(lc_img_read_fn rd, void *ctx, const lc_img_mem_t *mem, int shift, lc_jpeg_out_t *out);

#ifdef __cplusplus
}
#endif

#endif
