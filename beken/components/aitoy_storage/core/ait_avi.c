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

/* An AVI's RIFF chunks, checked before the SDK's player parses them (ait_avi.h). */
#include <string.h>

#include "ait_avi.h"

#define LIST_DEPTH 8   /* LISTs inside hdrl, one inside another (a face's has one: strl) */

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Where a chunk of this length at off ends, as both walks step it, or 0 for an odd length: libavi steps by the raw
 * length and RIFF pads it to even, so the walks agree only on an even one. 64 bits: nothing wraps. */
static uint64_t chunk_end(uint64_t off, uint32_t len)
{
	return len & 1u ? 0 : off + 8 + len;
}

/* The least a chunk inside hdrl must hold for what libavi reads of it (video: the last strh named "vids"). */
static uint32_t least(const uint8_t *id, bool video)
{
	if (!memcmp(id, "avih", 4) || !memcmp(id, "strh", 4)) {
		return 56;
	}
	if (!memcmp(id, "strf", 4)) {
		return video ? 40 : 16;
	}
	return 0;
}

/* hdrl's contents, hlen bytes at off: walked as libavi walks them (a LIST's 12-byte header stepped over, any other
 * chunk by its length), each step within hdrl and the LISTs around it. */
static bool hdrl_ok(ait_avi_read_fn read, void *ctx, uint32_t off, uint32_t hlen)
{
	uint64_t ends[LIST_DEPTH];
	int depth = 0;
	bool video = false;
	uint64_t i = 0;
	while (i < hlen) {
		while (depth && i == ends[depth - 1]) {
			depth--;   /* a LIST's contents are over */
		}
		uint64_t end = depth ? ends[depth - 1] : hlen;
		uint8_t h[12];
		if (i + 8 > end || read(ctx, off + (uint32_t)i, h, 8) != 0) {
			return false;
		}
		uint32_t len = le32(h + 4);
		if (!memcmp(h, "LIST", 4)) {
			/* libavi steps over the 12-byte header into its contents */
			uint64_t list_end = chunk_end(i, len);
			if (len < 4 || !list_end || i + 12 > end || list_end > end || depth == LIST_DEPTH) {
				return false;
			}
			ends[depth++] = list_end;
			i += 12;
			continue;
		}
		uint64_t next = chunk_end(i, len);
		if (!next || next > end || len < least(h, video)) {
			return false;
		}
		if (!memcmp(h, "strh", 4)) {
			if (read(ctx, off + (uint32_t)i + 8, h + 8, 4) != 0) {
				return false;
			}
			video = !memcmp(h + 8, "vids", 4);
		}
		i = next;
	}
	while (depth && i == ends[depth - 1]) {
		depth--;
	}
	return i == hlen && depth == 0;
}

bool ait_avi_riff_ok(ait_avi_read_fn read, void *ctx, uint64_t size)
{
	uint8_t h[12];
	if (size < 12 || size > UINT32_MAX || read(ctx, 0, h, 12) != 0 || memcmp(h, "RIFF", 4) ||
	    memcmp(h + 8, "AVI ", 4)) {
		return false;
	}
	bool hdrl = false, movi = false, idx1 = false;
	uint64_t off = 12;
	while (off + 8 <= size) {
		if (read(ctx, (uint32_t)off, h, 8) != 0) {
			return false;
		}
		uint32_t len = le32(h + 4);
		uint64_t next = chunk_end(off, len);
		if (!next || next > size) {
			/* odd, or past the file's end: libavi's skip would go there, its copy read past it */
			return false;
		}
		if (!memcmp(h, "LIST", 4)) {
			if (len < 4 || read(ctx, (uint32_t)off + 8, h + 8, 4) != 0) {
				return false;
			}
			if (!memcmp(h + 8, "hdrl", 4)) {
				uint64_t hlen = (uint64_t)len - 4;   /* libavi copies len - 4 bytes of it */
				if (hdrl || movi || hlen > AIT_AVI_HDRL_MAX || !hdrl_ok(read, ctx, (uint32_t)off + 12, (uint32_t)hlen)) {
					return false;
				}
				hdrl = true;
			} else if (!memcmp(h + 8, "movi", 4)) {
				if (!hdrl || movi) {
					return false;
				}
				movi = true;
			}
		} else if (!memcmp(h, "idx1", 4)) {
			if (!movi || idx1 || len > AIT_AVI_IDX1_MAX) {
				return false;   /* a longer index would wrap libavi's segment table size */
			}
			idx1 = true;
		}
		off = next;
	}
	return hdrl && movi;
}
