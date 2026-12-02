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

#pragma once

#include <stdint.h>
#include "ink_table.h"

enum { INK_BLACK = 0, INK_WHITE = 1, INK_YELLOW = 2, INK_RED = 3 };

// Void-and-cluster ranks on a 16x16 wraparound tile. The large, isotropic
// pattern avoids the visible diagonal grids of a small ordered mask and
// needs no frame buffer or per-row error state.
static inline unsigned epd420_ink_rgb(int r, int g, int b, unsigned x, unsigned y) {
    static const uint8_t noise[256] = {
        235, 106, 206,  13, 114, 200,  83,  11, 205,  46, 194, 140, 157, 250,  67, 192,
        136,  50, 163,  64, 232, 101, 174,  70, 165, 104, 238,   2, 204,  89,  27, 167,
         75,  24, 254, 184,  20, 132,  38, 242, 146,  31,  81, 175,  56, 112, 124, 226,
        208, 119,  94, 144,  79, 217, 193,  60, 210, 116, 227, 150,  22, 244, 186,  12,
        156, 179,  54, 223,  39, 160,   7, 126,  95,  16, 190,  72, 216, 135,  48,  97,
         33, 245,   1, 198, 107, 249,  87, 182,  49, 253, 129,  35, 102, 170,  76, 219,
        115,  91, 137, 166,  63, 131,  29, 224, 139, 171,  62, 159, 199,   8, 233, 145,
        195,  44,  69, 230,  18, 189, 155,  73, 203,   4, 220,  85, 243, 113,  66,  19,
        154, 237, 178,  99, 213,  52, 236, 110,  37,  98, 122,  45,  25, 133, 173, 209,
         32, 125,   9, 152, 120,  90,  10, 143, 168, 231, 191, 147, 183, 222,  53,  88,
        109, 218,  80, 255,  40, 207, 185, 247,  58,  78,  15, 251,  71, 103,   3, 248,
        181,  55, 196,  23, 169,  61, 128,  21, 214, 117, 161,  51, 121, 164, 201, 141,
         17, 158, 100, 138, 229, 105, 162,  84,  42, 197,  93, 212,  28, 239,  41,  74,
        118, 246,  30, 211,  77,   0, 240, 180, 149, 228,   6, 134, 187,  82, 151, 225,
        202,  65, 176,  47, 127, 188,  57, 108,  26,  68, 172, 234, 111,  14, 177,  96,
          5, 148,  86, 241, 153,  34, 221, 142, 252, 123,  92,  36,  59, 215, 130,  43,
    };
    const int rank = noise[(y & 15U) * 16 + (x & 15U)];
    if (r >= 100 && r-g >= 65 && r-b >= 62 && g <= 54 && b <= 65) return INK_RED;
    if (r >= 195 && g >= 185 && b <= 45 && r-g <= 60) return INK_YELLOW;
    int low = r < g ? r : g;
    if (b < low) low = b;
    int high = r > g ? r : g;
    if (b > high) high = b;
    const int chroma = high - low;
    const int limit = rank * 12 * 16;
    const int luma = (54 * r + 183 * g + 19 * b + 128) >> 8;
    const int neutral = epd420_neutral[luma] * 12 * 16;
    if (chroma <= 8) return limit < neutral ? INK_WHITE : INK_BLACK;

    // Interpolate cumulative ink coverages on the RGB888 grid. Keeping the
    // coverages cumulative preserves their order through interpolation.
    int i = ((r >> 4) * 17 + (g >> 4)) * 17 + (b >> 4);
    const int rw[] = {16 - (r & 15), r & 15};
    const int gw[] = {16 - (g & 15), g & 15};
    const int bw[] = {16 - (b & 15), b & 15};
    int red = 0, yellow = 0, white = 0;
    for (int dr = 0; dr <= 1; ++dr) {
        for (int dg = 0; dg <= 1; ++dg) {
            for (int db = 0; db <= 1; ++db) {
                int w = rw[dr] * gw[dg] * bw[db];
                uint16_t mixture = epd420_mix[i + dr * 289 + dg * 17 + db];
                red += w * (mixture >> 8);
                yellow += w * ((mixture >> 4) & 15);
                white += w * (mixture & 15);
            }
        }
    }
    // Ease the neutral-to-color transition in skin, clouds and shadows.
    if (chroma < 32) {
        int tint = chroma - 8;
        red = red * tint / 24;
        yellow = yellow * tint / 24;
        white = (white * tint + neutral * (24 - tint)) / 24;
    }
    if (limit < red) return INK_RED;
    if (limit < yellow) return INK_YELLOW;
    return limit < white ? INK_WHITE : INK_BLACK;
}

static inline unsigned epd420_ink(uint16_t rgb, unsigned x, unsigned y) {
    return epd420_ink_rgb(((rgb >> 11) & 31) * 255 / 31,
                         ((rgb >> 5) & 63) * 255 / 63,
                         (rgb & 31) * 255 / 31, x, y);
}

static inline void epd420_set_ink(uint8_t *row, unsigned x, unsigned ink) {
    const unsigned shift = 6U - 2U * (x % 4U);
    row[x / 4U] = (uint8_t)((row[x / 4U] & ~(3U << shift)) | (ink << shift));
}
