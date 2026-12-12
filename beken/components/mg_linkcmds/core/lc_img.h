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
 * Pictures on the AI Toy's two round 160x160 eyes (display.draw_url, display.show_image, display.draw_file): a JPEG
 * or raw RGB565 from a stream, fit into the eyes, in the panels' byte order (high byte first).
 *
 * Where a picture goes (docs/linkcmds.md): one at least 1.5 times as wide as it is tall spans both eyes as one
 * 320x160 screen (its left half on the left eye, as aitoy_storage lays out its pictures); any other is fit into 160x160
 * and shown on both eyes. It is resampled to fit (box filter down, nearest up), keeping its shape on black; centered
 * unless `row` puts its top lower. Raw RGB565: 51200 bytes = 160x160 on both eyes, else whole rows 320 px wide (640
 * bytes each) from `row` (default 0).
 *
 * JPEGs are decoded as they stream in, never held whole (lc_jpeg.c: baseline or progressive, any sampling), shrunk
 * 1/2, 1/4 or 1/8 while decoding, the most that still leaves the eyes' pixels; the decoder steps to a smaller scale
 * when the memory budget asks, and never takes more than it.
 */
#ifndef LC_IMG_H
#define LC_IMG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LC_EYE_W 160
#define LC_EYE_H 160
#define LC_EYE_PIXELS (LC_EYE_W * LC_EYE_H)
#define LC_IMG_CENTER (-1)
/* The kept part of a JPEG's header (everything to the first scan but APPn and comments). */
#define LC_IMG_HEAD_MAX (64u * 1024u)
/* Big tables come from mem, never the stack (host/run.sh bounds the decoder's ARM frames at 2 KB). */

/* The stream: up to len bytes, waiting for all of them unless it ends (a short count, then 0); < 0 failed. len 0
 * reads nothing and asks whether to go on: < 0 stops the decode (the caller's deadline passed, or a dismissal), as a
 * failed stream; the decoder asks every few thousand blocks, so decoding what was read already stops too. */
typedef int (*lc_img_read_fn)(void *ctx, uint8_t *buf, size_t len);

typedef struct {
	bool ok;
	const char *code;      /* when !ok: invalid_image, out_of_memory, invalid_params, download_failed */
	const char *message;
	bool transport;        /* the stream failed: the caller has the reason (and may try again) */
	const char *format;    /* "jpeg" or "rgb565" */
	int width, height;     /* drawn, after any scaling */
	int scale;             /* the decode's shrink: 1, 2, 4 or 8 */
	int src_w, src_h;      /* the picture as it came */
	bool across;           /* spans both eyes (else the same on each) */
	bool progressive;
	size_t bytes;          /* read from the stream */
} lc_img_result_t;

typedef struct {
	void *(*alloc)(void *ctx, size_t n);   /* zeroed or not: everything is written */
	void (*release)(void *ctx, void *p);
	void *ctx;
} lc_img_mem_t;

/* Decodes the stream into left and right (LC_EYE_PIXELS each, filled: black around the picture; left as they were
 * when it fails). row: LC_IMG_CENTER or the top row 0-159. budget: the most memory the decode takes from mem at any
 * time, every allocation counted (the decoder goes to a smaller scale to stay in it; a picture that doesn't fit even
 * at 1/8 fails out_of_memory). */
void lc_img_decode(lc_img_read_fn rd, void *ctx, int row, const lc_img_mem_t *mem, size_t budget, uint16_t *left,
		   uint16_t *right, lc_img_result_t *res);

#ifdef __cplusplus
}
#endif

#endif
