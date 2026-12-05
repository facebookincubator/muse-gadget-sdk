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

/* muse_apps_ui.c's image_scale_floor(), against what LVGL's software
 * transform does with the scale it is given: it walks a row with
 * `(step * x) >> 8` in int32_t, where step is 65536 * 256 / scale and x
 * reaches the source's own extent in pixels. Prints one line per case:
 * "<extent> <asked> <used> <ok|OVERFLOW>". */

#include <stdint.h>
#include <stdio.h>

uint32_t image_scale_floor(uint32_t extent_px);

/* The largest product LVGL's row walk forms for this source and scale. */
static int64_t worst_step_product(uint32_t extent_px, uint32_t scale)
{
    int64_t step = (int64_t)65536 * 256 / (scale ? scale : 1);
    return step * extent_px;
}

int main(void)
{
    static const uint32_t extents[] = {16, 64, 128, 129, 240, 256, 320, 480, 512, 768, 1024, 1536, 2048, 4096};
    static const uint32_t asked[] = {1, 2, 3, 4, 8, 16, 26, 64, 128, 256, 512, 2560, 25600};
    for (unsigned e = 0; e < sizeof extents / sizeof *extents; e++) {
        for (unsigned a = 0; a < sizeof asked / sizeof *asked; a++) {
            uint32_t floor = image_scale_floor(extents[e]);
            uint32_t used = asked[a] > floor ? asked[a] : floor;
            int64_t product = worst_step_product(extents[e], used);
            printf("%u %u %u %s\n", extents[e], asked[a], used, product <= INT32_MAX ? "ok" : "OVERFLOW");
        }
    }
    return 0;
}
