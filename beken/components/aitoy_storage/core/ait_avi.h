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
 * An AVI's RIFF chunks, checked before the SDK's player parses them. Its prebuilt libavi.a (AVI_open_input_file,
 * transcode's avilib) walks them with their lengths unchecked: a length that wraps its 32-bit offset (0xfffffff8
 * inside hdrl) loops for good, and one past the end (0x7ffffff8) reads past its copy of hdrl. It also steps by each
 * chunk's raw length, never padding an odd one to even as RIFF does, so for an odd length its walk and RIFF's part
 * ways (a header RIFF skips is one libavi reads). ait_avi_riff_ok accepts only files where the two walks are one:
 * every length even, every step checked.
 */
#ifndef AIT_AVI_H
#define AIT_AVI_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AIT_AVI_HDRL_MAX 65536u   /* libavi copies hdrl whole: a few hundred bytes in a face's AVI */
/* libavi reads idx1 whole and sizes its segment table as 40 bytes per segment in 32 bits (at most one segment per
 * frame, so 40 bytes per 16-byte entry): an idx1 up to this can't wrap that size or outgrow the player's PSRAM; a
 * longer one is refused. 16384 entries: 18 minutes at 15 fps, far past any face. */
#define AIT_AVI_IDX1_MAX (16384u * 16u)

/* Reads n bytes at off into buf: 0, or < 0 (an error or a short read). */
typedef int (*ait_avi_read_fn)(void *ctx, uint32_t off, void *buf, uint32_t n);

/*
 * Whether the size-byte file read through read is an AVI whose chunks libavi walks safely:
 *   - "RIFF" with the form "AVI " at its start;
 *   - after it, chunk after chunk to the file's end (fewer than 8 bytes may be left over, as libavi stops there),
 *     each header and body within the file (the sums in 64 bits, so nothing wraps), each length even (libavi steps
 *     by the raw length, RIFF by the length padded to even: equal only when it is even);
 *   - a LIST at least 4 bytes long; one LIST hdrl, before the movi, at most AIT_AVI_HDRL_MAX, and inside it, walked
 *     as libavi walks it (a LIST's 12-byte header stepped over, into its contents, any other chunk skipped whole),
 *     each chunk within hdrl and within any LIST around it, avih, strh and strf at least as long as libavi reads
 *     them (56, 56, and 40 for a video stream's strf or 16 for another's), ending exactly at hdrl's end;
 *   - one LIST movi, and an idx1 only after it, at most AIT_AVI_IDX1_MAX long.
 */
bool ait_avi_riff_ok(ait_avi_read_fn read, void *ctx, uint64_t size);

#ifdef __cplusplus
}
#endif

#endif
