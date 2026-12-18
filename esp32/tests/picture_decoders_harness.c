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
 * Pictures against the firmware's pinned LVGL, with its lodepng (tests/test_picture_decoders.py):
 *
 *   png FILE MAX_PIXELS   an app's PNG through decode_png() and image_new() (components/muse_apps/muse_apps_ui.c),
 *                         once the UI has taken LVGL's file decoders out: its result, the most LVGL's heap held
 *                         while it ran, and its pixels
 *   decoders              LVGL's decoders after lv_init() and after lvgl_file_decoders_out()
 *                         (components/muse/muse_ui.c), and which takes a picture whose pixels start with a PNG
 *                         signature
 *
 * The test extracts them into decode_png.inc and decoders_out.inc beside lv_conf.h.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl.h"
#include "src/image/lv_image_decoder_private.h"
#include "src/libs/lodepng/lodepng.h"

#define ESP_LOGI(tag, fmt, ...) printf("I %s: " fmt "\n", tag, ##__VA_ARGS__)
static const char *TAG __attribute__((unused)) = "muse_ui";   /* lvgl_file_decoders_out() logs with it */

/* ---- LVGL's heap (LV_STDLIB_CUSTOM): what it holds now, and the most it held -------------------------------- */

typedef union {
    size_t n;
    max_align_t align;
} block_t;

static size_t s_now, s_peak;

static void *held(block_t *b, size_t n)
{
    if (!b) {
        return NULL;
    }
    b->n = n;
    s_now += n;
    if (s_now > s_peak) {
        s_peak = s_now;
    }
    return b + 1;
}

void lv_mem_init(void) {}
void lv_mem_deinit(void) {}
lv_mem_pool_t lv_mem_add_pool(void *mem, size_t bytes) { (void)mem; (void)bytes; return NULL; }
void lv_mem_remove_pool(lv_mem_pool_t pool) { (void)pool; }
void *lv_malloc_core(size_t size) { return held(malloc(sizeof(block_t) + size), size); }

void lv_free_core(void *p)
{
    if (p) {
        block_t *b = (block_t *)p - 1;
        s_now -= b->n;
        free(b);
    }
}

void *lv_realloc_core(void *p, size_t size)
{
    if (!p) {
        return lv_malloc_core(size);
    }
    block_t *b = (block_t *)p - 1;
    size_t was = b->n;
    block_t *moved = realloc(b, sizeof(block_t) + size);
    if (!moved) {
        return NULL;
    }
    s_now -= was;
    return held(moved, size);
}

void lv_mem_monitor_core(lv_mem_monitor_t *mon) { memset(mon, 0, sizeof(*mon)); }
lv_result_t lv_mem_test_core(void) { return LV_RESULT_OK; }

/* ---- decode_png() and what it needs from muse_apps_ui.c ---------------------------------------------------- */

#include "gadget_errors.inc"   /* GADGET_ERR_*, from muse_apps_api.h */

/* image_new()'s PSRAM block, from the C library here. */
#define MALLOC_CAP_SPIRAM 0
#define MALLOC_CAP_8BIT 0
#define heap_caps_aligned_alloc(align, size, caps) aligned_alloc((align), ((size) + (align) - 1) / (align) * (align))

#include "decode_png.inc"
#include "decoders_out.inc"

static int run_png(const char *path, uint32_t max_pixels)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        return 2;
    }
    static uint8_t data[1 << 21];
    size_t len = fread(data, 1, sizeof(data), f);
    fclose(f);
    lv_init();
    lvgl_file_decoders_out();   /* as the UI starts, before any app runs */
    size_t base = s_now;
    s_peak = s_now;
    image_t *img = NULL;
    int32_t rc = decode_png(data, len, max_pixels, &img);
    printf("rc %d\npeak %zu\n", (int)rc, s_peak - base);
    if (img) {
        uint32_t w = img->dsc.header.w, h = img->dsc.header.h;
        bool alpha = img->dsc.header.cf == LV_COLOR_FORMAT_RGB565A8;
        const uint16_t *px = (const uint16_t *)img->dsc.data;
        const uint8_t *a = (const uint8_t *)(px + (size_t)w * h);
        printf("size %u %u %d\n", (unsigned)w, (unsigned)h, alpha);
        for (size_t i = 0; i < (size_t)w * h; i++) {
            printf(alpha ? "%04x:%02x\n" : "%04x\n", px[i], alpha ? a[i] : 0);
        }
        free(img);
    }
    return 0;
}

static void list(const char *when)
{
    printf("%s", when);
    for (lv_image_decoder_t *d = lv_image_decoder_get_next(NULL); d; d = lv_image_decoder_get_next(d)) {
        printf(" %s", d->name ? d->name : "?");
    }
    printf("\n");
}

/* An RGB565 picture whose first pixels spell a PNG's signature and header: 8 by 4 pixels of a 1x1 PNG's bytes. */
static const uint8_t s_pixels[8 * 4 * 2] = {
    0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 0, 1, 0, 0, 0, 1, 8, 6,
};

static uint32_t taken_as(const lv_image_dsc_t *dsc)
{
    lv_image_header_t header;
    if (lv_image_decoder_get_info(dsc, &header) != LV_RESULT_OK) {
        return 0xFFFF;
    }
    return header.cf;
}

static int run_decoders(void)
{
    lv_init();
    /* One descriptor per check: LVGL keeps a source's header once it has read it. */
    static lv_image_dsc_t before, after;
    lv_image_dsc_t *dscs[] = { &before, &after };
    for (int i = 0; i < 2; i++) {
        dscs[i]->header.magic = LV_IMAGE_HEADER_MAGIC;
        dscs[i]->header.cf = LV_COLOR_FORMAT_RGB565;
        dscs[i]->header.w = 8;
        dscs[i]->header.h = 4;
        dscs[i]->header.stride = 8 * 2;
        dscs[i]->data_size = sizeof(s_pixels);
        dscs[i]->data = s_pixels;
    }
    list("registered");
    printf("taken_as %u\n", (unsigned)taken_as(&before));
    lvgl_file_decoders_out();
    list("after");
    printf("taken_as %u\n", (unsigned)taken_as(&after));
    printf("rgb565 %u argb8888 %u\n", (unsigned)LV_COLOR_FORMAT_RGB565, (unsigned)LV_COLOR_FORMAT_ARGB8888);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "png")) {
        return run_png(argv[2], (uint32_t)strtoul(argv[3], NULL, 10));
    }
    if (argc == 2 && !strcmp(argv[1], "decoders")) {
        return run_decoders();
    }
    fprintf(stderr, "usage: %s png FILE MAX_PIXELS | decoders\n", argv[0]);
    return 2;
}
