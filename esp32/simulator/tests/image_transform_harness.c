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

/* An image scaled far down must be read inside itself.
 *
 * LVGL 9.6.0 walks a transformed image's source row with
 * `base + ((step * x_abs) >> 8)` in int32_t, where step is 2^24/scale and
 * x_abs is the destination pixel in the image's own space, after deciding in
 * int64_t which part of the row is inside the source. A large image at a
 * small scale overflows that product and the walk lands outside the image:
 * unpatched, this harness faults in the first case below, about 120 KB before
 * the pixels. cmake/lvgl_transform_fix.cmake computes the walk exactly; the simulator
 * compiles the same fixed file as the firmware.
 *
 * Each image sits between two unreadable pages, so a read or write outside it
 * faults wherever it lands, whether or not LVGL itself was built with
 * sanitizers (the simulator's MUSE_SIM_SANITIZERS instruments this harness,
 * not the library). The guards are wide enough for the reads the overflow
 * produced: about 120 KB before the pixels. The scales are the ones a gadget
 * app can ask for: 1% through 100%, and LVGL's own scale for a stretched
 * image. */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "lvgl.h"

#define GUARD_BYTES (4 * 1024 * 1024)   /* either side; far past the overflow's reach */

#define DISP_W 480
#define DISP_H 480

static uint8_t s_draw[DISP_W * 64 * 2];
static unsigned s_rendered;

static void flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    (void)area;
    (void)px;
    lv_display_flush_ready(disp);
}

typedef struct {
    const char *what;
    lv_color_format_t cf;
    int32_t w, h;
    uint32_t scale;      /* LVGL's: 256 is 1:1. 0 means "stretch into the widget" */
    int32_t rotation;    /* 0.1 degree */
} shot_t;

static const shot_t SHOTS[] = {
    {"1024x8 RGB565A8 at 1%", LV_COLOR_FORMAT_RGB565A8, 1024, 8, 2, 0},
    {"1024x8 RGB565 at 1%", LV_COLOR_FORMAT_RGB565, 1024, 8, 2, 0},
    {"1024x8 ARGB8888 at 1%", LV_COLOR_FORMAT_ARGB8888, 1024, 8, 2, 0},
    {"4096x4 RGB565A8 at 1%", LV_COLOR_FORMAT_RGB565A8, 4096, 4, 2, 0},
    {"2048x8 RGB565A8 at 3%, turned", LV_COLOR_FORMAT_RGB565A8, 2048, 8, 8, 450},
    {"1024x8 RGB565A8 stretched into 200 px", LV_COLOR_FORMAT_RGB565A8, 1024, 8, 0, 0},
    {"480x480 RGB565A8 at 1%", LV_COLOR_FORMAT_RGB565A8, 480, 480, 2, 0},
    {"240x240 RGB565A8 at 100%", LV_COLOR_FORMAT_RGB565A8, 240, 240, 256, 0},
};

/* `bytes` readable and writable, with an unreadable page either side. */
static uint8_t *guarded_alloc(size_t bytes, void **whole, size_t *whole_bytes)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t guard = (GUARD_BYTES + page - 1) / page * page;
    size_t body = (bytes + page - 1) / page * page;
    *whole_bytes = guard + body + guard;
    uint8_t *base = mmap(NULL, *whole_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        return NULL;
    }
    if (mprotect(base + guard, body, PROT_READ | PROT_WRITE) != 0) {
        munmap(base, *whole_bytes);
        return NULL;
    }
    *whole = base;
    /* At the end of its pages, so a read past the image hits the guard at once (one before it
     * crosses less than a page of slack first). */
    return base + guard + body - bytes;
}

static size_t image_bytes(lv_color_format_t cf, int32_t w, int32_t h)
{
    size_t px = (size_t)w * h;
    if (cf == LV_COLOR_FORMAT_ARGB8888) {
        return px * 4;
    }
    return cf == LV_COLOR_FORMAT_RGB565A8 ? px * 3 : px * 2;   /* RGB565A8: colour plane, then alpha */
}

static void shot(lv_display_t *disp, const shot_t *s)
{
    size_t bytes = image_bytes(s->cf, s->w, s->h);
    void *whole = NULL;
    size_t whole_bytes = 0;
    uint8_t *data = guarded_alloc(bytes, &whole, &whole_bytes);
    if (!data) {
        fprintf(stderr, "no room for %s\n", s->what);
        exit(1);
    }
    memset(data, 0x5a, bytes);

    lv_image_dsc_t dsc;
    memset(&dsc, 0, sizeof dsc);
    dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc.header.cf = s->cf;
    dsc.header.w = s->w;
    dsc.header.h = s->h;
    dsc.header.stride = (uint32_t)s->w * (s->cf == LV_COLOR_FORMAT_ARGB8888 ? 4 : 2);
    dsc.data = data;
    dsc.data_size = bytes;

    lv_obj_t *img = lv_image_create(lv_screen_active());
    lv_image_set_src(img, &dsc);
    if (s->scale) {
        lv_image_set_scale(img, s->scale);
    } else {
        lv_obj_set_size(img, 200, 200);
        lv_image_set_inner_align(img, LV_IMAGE_ALIGN_STRETCH);
    }
    if (s->rotation) {
        lv_image_set_rotation(img, s->rotation);
    }
    lv_obj_center(img);
    lv_refr_now(disp);

    lv_obj_delete(img);
    lv_refr_now(disp);
    munmap(whole, whole_bytes);
    s_rendered++;
    printf("ok  %s\n", s->what);
}

int main(void)
{
    lv_init();
    lv_display_t *disp = lv_display_create(DISP_W, DISP_H);
    lv_display_set_buffers(disp, s_draw, NULL, sizeof s_draw, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush);

    for (unsigned i = 0; i < sizeof SHOTS / sizeof *SHOTS; i++) {
        shot(disp, &SHOTS[i]);
    }

    if (s_rendered != sizeof SHOTS / sizeof *SHOTS) {
        fprintf(stderr, "rendered %u of %zu\n", s_rendered, sizeof SHOTS / sizeof *SHOTS);
        return 1;
    }
    printf("%u images read inside themselves\n", s_rendered);
    return 0;
}
