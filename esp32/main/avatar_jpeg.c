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
#include "avatar_jpeg.h"

#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"

/* All of stb_image's memory in PSRAM: a progressive JPEG keeps every
 * coefficient until the end (2 bytes per sample), several MiB for 1024 px. */
#define STBI_MALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define STBI_REALLOC(p, n) heap_caps_realloc((p), (n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define STBI_FREE(p) heap_caps_free(p)
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_THREAD_LOCALS
#define STBI_MAX_DIMENSIONS 4096
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wtype-limits"
#pragma GCC diagnostic ignored "-Wmisleading-indentation"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#include "stb_image.h"
#pragma GCC diagnostic pop
/* STB_IMAGE_STATIC leaves the formats compiled out (GIF, PNG, zlib) as
 * static declarations without bodies, which GCC reports at the end of the
 * file, after the pop above: this file only wraps stb_image, so keep that
 * one warning off for all of it. */
#pragma GCC diagnostic ignored "-Wunused-function"

bool avatar_jpeg_decode(const uint8_t *bytes, size_t len, int max_edge, avatar_webp_result_t *out)
{
    *out = (avatar_webp_result_t){.error = "invalid_jpeg"};
    if (!bytes || len < 4 || len > 512 * 1024 || max_edge < 1 || max_edge > 466) return false;
    int sw = 0, sh = 0, n = 0;
    if (!stbi_info_from_memory(bytes, (int)len, &sw, &sh, &n)) {
        out->error = stbi_failure_reason() ? stbi_failure_reason() : "jpeg_header";
        return false;
    }
    /* stb_image has no scaled decode. A progressive JPEG holds every DCT
     * coefficient (2 bytes a sample, 1.5 samples a pixel at 4:2:0) until the
     * last scan, beside the RGB888 output: about 6 bytes a source pixel at
     * the peak, ~15 MiB for the stock 1600x1600 still. Refuse up front
     * rather than fail deep in the decoder. */
    size_t peak = (size_t)sw * sh * 6;
    if (peak > heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) {
        out->error = "no_memory";
        return false;
    }
    uint8_t *rgb = stbi_load_from_memory(bytes, (int)len, &sw, &sh, &n, 3);
    if (!rgb) {
        out->error = stbi_failure_reason() ? stbi_failure_reason() : "jpeg_decode";
        return false;
    }
    int longest = sw > sh ? sw : sh;
    int edge = longest < max_edge ? longest : max_edge;
    int w = sw * edge / longest, h = sh * edge / longest;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    uint16_t *px = muse_webp_malloc((size_t)w * h * 2);
    if (!px) {
        stbi_image_free(rgb);
        out->error = "no_memory";
        return false;
    }
    /* Area average over each output pixel's footprint: a 2-4x shrink without
     * the aliasing a bilinear sample would give. */
    for (int y = 0; y < h; y++) {
        int y0 = (int)((int64_t)y * sh / h), y1 = (int)((int64_t)(y + 1) * sh / h);
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < w; x++) {
            int x0 = (int)((int64_t)x * sw / w), x1 = (int)((int64_t)(x + 1) * sw / w);
            if (x1 <= x0) x1 = x0 + 1;
            uint32_t r = 0, g = 0, b = 0, k = 0;
            for (int yy = y0; yy < y1; yy++) {
                const uint8_t *p = rgb + ((size_t)yy * sw + x0) * 3;
                for (int xx = x0; xx < x1; xx++, p += 3, k++) { r += p[0]; g += p[1]; b += p[2]; }
            }
            r /= k; g /= k; b /= k;
            px[(size_t)y * w + x] = (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
        }
    }
    stbi_image_free(rgb);
    *out = (avatar_webp_result_t){px, w, h, peak + (size_t)w * h * 2, NULL};
    ESP_LOGI("link.avatar", "jpeg %dx%d (%d ch), shown %dx%d", sw, sh, n, w, h);
    return true;
}
