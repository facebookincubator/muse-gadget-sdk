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

#include "mg_face_matte.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "mg_face_core.h"
#include "muse_avatar_render.h"

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
/* PSRAM, as the face's other buffers (mg_face.c). */
#define MATTE_MALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#else
#define MATTE_MALLOC(n) malloc(n)
#endif

const char *mg_face_matte_render(uint16_t *panel, int panel_w, int panel_h, int image_w, int image_h, int scale,
                                 muse_avatar_matte_stats_t *stats)
{
    muse_avatar_matte_stats_t result = {0};
    if (stats) {
        *stats = result;
    }
    /* Only a picture drawn whole: a cut one has no border to judge. And only one whose size divides by its decoder
     * scale: otherwise the decoder may draw a pixel more than computed here, and its border isn't known exactly.
     * (x0 rounds toward 0, so a picture one pixel wider than the panel still starts at 0: the size checks catch
     * it.) */
    int placed, x0, y0;
    if (!panel || !face_place(image_w, image_h, panel_w, panel_h, &placed, &x0, &y0) || placed != scale ||
        image_w % scale || image_h % scale) {
        return NULL;
    }
    int w = image_w / scale, h = image_h / scale;
    if (x0 < 0 || y0 < 0 || w > panel_w - x0 || h > panel_h - y0 || w > MUSE_AVATAR_MAX_EDGE ||
        h > MUSE_AVATAR_MAX_EDGE) {
        return NULL;
    }
    /* Its border judged in place: a picture the matte leaves as it is takes none of its memory. */
    uint16_t *rect = panel + (size_t)y0 * panel_w + x0;
    if (!muse_avatar_white_candidate_strided(rect, w, h, panel_w)) {
        return NULL;
    }
    /* The copy the mask is made from, then the A8 plane and the flood's queue; the queue goes before
     * compositing. */
    size_t count = (size_t)w * h;
    uint16_t *raw = MATTE_MALLOC(count * sizeof(*raw));
    if (!raw) {
        return "out of memory";
    }
    for (int y = 0; y < h; y++) {
        memcpy(raw + (size_t)y * w, rect + (size_t)y * panel_w, (size_t)w * sizeof(*raw));
    }
    uint8_t *alpha = MATTE_MALLOC(count);
    uint32_t *queue = alpha ? MATTE_MALLOC(count * sizeof(*queue)) : NULL;
    bool masked = queue && muse_avatar_white_mask(raw, w, h, alpha, queue, count, &result);
    const char *why = queue ? NULL : "out of memory";
    free(queue);
    if (masked && result.applied) {
        /* The avatar renderer's own A8 compositing, one to one: the picture centered in a square canvas as wide as
         * its longer side, blitted over black onto its own rectangle; the panel around it stays as decoded. */
        muse_avatar_matte_decontaminate(raw, alpha, count);
        const muse_avatar_pixels_t image = { raw, w, h };
        const muse_avatar_transform_t one_to_one = { 1000, 1000, 0, MUSE_AVATAR_NEAREST };
        int edge = w > h ? w : h, left = (edge - w) / 2, top = (edge - h) / 2;
        if (!muse_avatar_blit_alpha_transform(&image, alpha, edge, &one_to_one, 0, rect, panel_w, left, left + w - 1,
                                              top, top + h - 1)) {
            result = (muse_avatar_matte_stats_t){0};   /* (refused before it drew: the panel as decoded) */
        }
    }
    free(alpha);
    free(raw);
    if (stats) {
        *stats = result;
    }
    return why;
}
