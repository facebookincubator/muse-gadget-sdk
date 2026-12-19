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

/* An AVI's MJPEG frame, checked before the SDK's hardware decode takes it (ait_eyes.c). Plain C, host-tested. */
#ifndef AIT_JPEG_H
#define AIT_JPEG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * The SDK sizes the decode's output from the AVI header and checks it against the frame's first SOF0, while its
 * decoder takes the size from the last SOF0 before SOS: a frame with a second, larger one writes past the output.
 * A frame passes only if both read the same header: SOI at 0, then marker segments one after another, each whole
 * inside the frame (no fill bytes, no second SOI, every length over 2), and exactly one SOF0 before the first SOS:
 * three components, w x h, each naming quantization table 0 or 1. The decoder also writes the frame's tables into
 * fixed register windows and reads quantization tables 0 and 1 whatever the components name, so before the SOS the
 * frame defines the four Huffman tables (DC and AC, ids 0 and 1, at most 12 DC and 162 AC codes each, as a baseline
 * JPEG has) and quantization tables 0 and 1 (8-bit), and none other. The scan's data isn't read.
 */
bool ait_jpeg_frame_ok(const uint8_t *p, size_t n, uint32_t w, uint32_t h);

/* The bytes a DQT segment for one table takes: marker, length, id, 64 entries. */
#define AIT_JPEG_DQT1_LEN 69

/*
 * The frame in p (n bytes of a buffer of cap) as the hardware may decode it: n when it passes ait_jpeg_frame_ok as it
 * is. A frame that defines quantization table 0 alone, with every component on it (ffmpeg's MJPEG writes one table
 * unless told otherwise), and passes every other check, gets table 1 as a copy of table 0: a DQT segment inserted
 * right after the one that defined it, the frame's new length returned, as decoders that take one table for all
 * three components read it. 0: refused, the buffer as it was (another frame, or no room for the segment in cap).
 */
size_t ait_jpeg_frame_fix(uint8_t *p, size_t n, size_t cap, uint32_t w, uint32_t h);

#endif
