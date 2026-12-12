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
 * The camera's portable pieces: the sizes, the JPEG size target, base64, the camera.capture payload, the
 * upload and the mean luma. Plain C (the host checks build it: host/run.sh).
 */
#ifndef CAM_CORE_H
#define CAM_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CAM_DEFAULT_W 640
#define CAM_DEFAULT_H 480
#define CAM_DEFAULT_QUALITY 50
#define CAM_INLINE_MAX (12 * 1024)    /* a JPEG sent inline in the result (when the upload can't go), at most */
#define CAM_UPLOAD_DIR "workspace/devices/camera/"
#define CAM_BOUNDARY "muse-gadget-camera-7d41c9"

typedef struct {
	uint16_t w, h;
} cam_size_t;

/* The GC2145's sizes in the SDK's sensor table (bk_peripheral dvp_gc2145.c ppi_cap), smallest first. */
extern const cam_size_t cam_sizes[];
extern const int cam_nsizes;

/* The size to capture for a request (0 = not given): an exact match, else the smallest that covers both,
 * else the largest. Only one of w/h given: the smallest with at least that side. */
cam_size_t cam_size_pick(int w, int h);

/* The JPEG encoder's size window for quality 1-100 (bytes): about 0.02-0.2 bytes a pixel, under max. */
void cam_target(uint16_t w, uint16_t h, int quality, uint32_t max, uint32_t *up, uint32_t *low);
/* The frame buffer for a size: room for the largest JPEG cam_target allows, plus margin. */
uint32_t cam_frame_bytes(uint16_t w, uint16_t h);

size_t cam_b64_len(size_t n);
/* Standard base64 with = padding; out holds cam_b64_len(n) + 1 (NUL-terminated). Returns the length. */
size_t cam_b64(const uint8_t *in, size_t n, char *out);

/* Where a picture goes in Muse's files: CAM_UPLOAD_DIR<name>-<UTC yyyymmdd-hhmmss>.jpg, or -boot<ms> with no clock
 * (unix_ms 0). Its length, 0 if cap is too small. */
size_t cam_upload_path(char *out, size_t cap, const char *name, int64_t unix_ms, uint32_t boot_ms);
/* POST /fs/upload's multipart body for the picture (path, overwrite true, then the file as image/jpeg; esp32
 * AGENTS.md "Requests to Muse's VM"), and its Content-Type. out NULL: the bytes it needs. */
size_t cam_upload_body(char *ctype, size_t ctype_cap, uint8_t *out, size_t cap, const char *path, const uint8_t *jpeg,
		       size_t n);
/* camera.capture's payload once the picture is in Muse's files:
 * {"format":"jpeg","path":"...","width":W,"height":H,"bytes":N,"luma":L} (luma < 0: left out), the path escaped
 * for JSON (a control character takes 6 bytes). Its length, 0 if cap is too small. */
size_t cam_path_payload(char *out, size_t cap, const char *path, uint16_t w, uint16_t h, size_t n, int luma);
/* The inline fallback's settings, step i (0..): the size and quality to try next for a JPEG under CAM_INLINE_MAX;
 * false past the last. */
bool cam_inline_step(int i, uint16_t *w, uint16_t *h, uint8_t *quality);

/* camera.capture's inline payload (the upload couldn't go), the ESP32 Watcher's shape plus the size:
 * {"format":"jpeg-base64","width":W,"height":H,"bytes":N,"data_base64":"..."}. Its length, or the bytes
 * out must hold (out NULL). */
size_t cam_payload(char *out, size_t cap, const uint8_t *jpeg, size_t n, uint16_t w, uint16_t h);

/* A JPEG's frame size from its SOF0/SOF2 marker (0 if none found). */
bool cam_jpeg_size(const uint8_t *j, size_t n, uint16_t *w, uint16_t *h);
/* A baseline JPEG's mean luma, 0-255: the luma blocks' DC coefficients (each block's mean), the rest of the
 * entropy data only skipped. -1 if it isn't a baseline Huffman JPEG this reads (progressive, 12-bit, cut). */
int cam_jpeg_luma(const uint8_t *j, size_t n);
/* Whether auto exposure has settled: this frame's luma within CAM_SETTLE_DELTA of the previous one's
 * (prev < 0: none yet). */
#define CAM_SETTLE_DELTA 3
bool cam_settled(int prev, int luma);

#ifdef __cplusplus
}
#endif

#endif
