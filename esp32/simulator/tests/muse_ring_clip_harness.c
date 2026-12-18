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
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "muse_ring_clip.h"

static void fail(const char *why)
{
    fprintf(stderr, "%s\n", why);
    exit(1);
}

int main(void)
{
    /* Exact sqrt bounds over the complete practical geometry range. The C6
     * table and the fallback must agree with the old float clipping. */
    for (int radius = 1; radius <= 1024; radius++) {
        for (int distance = 0; distance <= radius + 1; distance++) {
            uint32_t n = distance < radius ? (uint32_t)(radius * radius - distance * distance) : 0;
            int outer = (int)ceilf(sqrtf((float)n)), inner = (int)sqrtf((float)n);
            if (muse_ring_outer_width(radius, distance) != outer ||
                muse_ring_inner_width(radius, distance) != inner) fail("integer width mismatch");
        }
    }
    const uint32_t edge[] = {0, 1, 2, 3, 4, 15, 16, UINT32_MAX, UINT32_MAX - 1, UINT32_C(1) << 31};
    for (unsigned i = 0; i < sizeof(edge) / sizeof(edge[0]); i++) {
        uint64_t r = muse_ring_isqrt(edge[i]);
        if (r * r > edge[i] || (r + 1) * (r + 1) <= edge[i]) fail("square root bound failed");
    }
    puts("ring widths: table and integer fallback match the float bounds");
    return 0;
}
