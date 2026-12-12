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

#include <string.h>

#include "ait_jpeg.h"

#define M_SOF0 0xC0
#define M_DHT 0xC4
#define M_SOI 0xD8
#define M_SOS 0xDA
#define M_DQT 0xDB
#define SOF0_LEN 17   /* 3 components: 8 + 3 x 3 */
#define DC_CODES_MAX 12    /* what a baseline DC table needs; the decoder's register window takes no more */
#define AC_CODES_MAX 162   /* and an AC table */

/* A DHT segment's tables: class DC or AC, id 0 or 1, at most DC_CODES_MAX / AC_CODES_MAX codes, each whole. Sets bit
 * (id * 2 + class) in *have. */
static bool dht_ok(const uint8_t *s, size_t n, unsigned *have)
{
	while (n) {
		if (n < 17 || (s[0] & 0xEE)) {
			return false;
		}
		unsigned cls = s[0] >> 4, codes = 0;
		for (int i = 1; i <= 16; i++) {
			codes += s[i];
		}
		if (codes > (cls ? AC_CODES_MAX : DC_CODES_MAX) || n - 17 < codes) {
			return false;
		}
		*have |= 1u << ((s[0] & 1) * 2 + cls);
		s += 17 + codes;
		n -= 17 + codes;
	}
	return true;
}

/* A DQT segment's tables: 8-bit, id 0 or 1, 64 entries each. Sets bit id in *have; *q0: where the last table 0's 64
 * entries start, if this segment has one. */
static bool dqt_ok(const uint8_t *s, size_t n, unsigned *have, const uint8_t **q0)
{
	if (n % 65) {
		return false;
	}
	for (; n; s += 65, n -= 65) {
		if (s[0] > 1) {
			return false;
		}
		*have |= 1u << s[0];
		if (!s[0]) {
			*q0 = s + 1;
		}
	}
	return true;
}

typedef struct {
	unsigned huff, quant;   /* the Huffman tables (bit id * 2 + class) and quantization tables (bit id) defined */
	unsigned uses;          /* the quantization tables SOF0's components name (bit id) */
	const uint8_t *q0;      /* the last table 0's entries */
	size_t q0_end;          /* the end of the segment that defined it */
} jinfo_t;

/* The header's walk: SOI, whole segments one after another with no fill byte or second SOI, exactly one SOF0 of
 * w x h with three components on tables 0 or 1, bounded Huffman tables and 8-bit quantization tables 0 or 1, up to
 * the first SOS. false: none of that, or no SOS. */
static bool walk(const uint8_t *p, size_t n, uint32_t w, uint32_t h, jinfo_t *j)
{
	memset(j, 0, sizeof(*j));
	if (!p || n < 2 || p[0] != 0xFF || p[1] != M_SOI) {
		return false;
	}
	int sof = 0;
	for (size_t i = 2; n - i >= 4;) {
		uint8_t m = p[i + 1];
		/* the SDK's two readers walk fill bytes and a second SOI differently: neither may appear */
		if (p[i] != 0xFF || m == 0xFF || m == M_SOI) {
			return false;
		}
		size_t len = (size_t)p[i + 2] << 8 | p[i + 3];
		if (len <= 2 || len > n - i - 2) {
			return false;
		}
		const uint8_t *s = p + i + 4;
		if (m == M_SOF0) {
			if (++sof > 1 || len != SOF0_LEN || s[5] != 3 || ((uint32_t)s[1] << 8 | s[2]) != h ||
			    ((uint32_t)s[3] << 8 | s[4]) != w || s[8] > 1 || s[11] > 1 || s[14] > 1) {
				return false;
			}
			j->uses = 1u << s[8] | 1u << s[11] | 1u << s[14];
		} else if (m == M_DHT && !dht_ok(s, len - 2, &j->huff)) {
			return false;
		} else if (m == M_DQT) {
			const uint8_t *q0 = NULL;
			if (!dqt_ok(s, len - 2, &j->quant, &q0)) {
				return false;
			}
			if (q0) {
				j->q0 = q0;
				j->q0_end = i + 2 + len;
			}
		} else if (m == M_SOS) {
			return sof == 1;
		}
		i += 2 + len;
	}
	return false;
}

bool ait_jpeg_frame_ok(const uint8_t *p, size_t n, uint32_t w, uint32_t h)
{
	jinfo_t j;
	/* the decoder loads all four Huffman tables and both quantization tables, whatever the components name */
	return walk(p, n, w, h, &j) && j.huff == 0xF && j.quant == 0x3;
}

size_t ait_jpeg_frame_fix(uint8_t *p, size_t n, size_t cap, uint32_t w, uint32_t h)
{
	jinfo_t j;
	if (!walk(p, n, w, h, &j) || j.huff != 0xF) {
		return 0;
	}
	if (j.quant == 0x3) {
		return n;
	}
	/* table 0 alone, every component on it (ffmpeg's MJPEG): table 1 as its copy, right after the segment that
	 * defined it, all inside cap; nothing is written otherwise */
	if (j.quant != 0x1 || j.uses != 0x1 || cap < AIT_JPEG_DQT1_LEN || n > cap - AIT_JPEG_DQT1_LEN) {
		return 0;
	}
	size_t at = j.q0_end;
	uint8_t seg[AIT_JPEG_DQT1_LEN] = {0xFF, M_DQT, 0, AIT_JPEG_DQT1_LEN - 2, 1};
	memcpy(seg + 5, j.q0, 64);
	memmove(p + at + sizeof(seg), p + at, n - at);
	memcpy(p + at, seg, sizeof(seg));
	n += sizeof(seg);
	return ait_jpeg_frame_ok(p, n, w, h) ? n : 0;
}
