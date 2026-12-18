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

/* A draw buffer is never smaller than its header says.
 *
 * LVGL 9.6.0 computes a draw buffer's size in 32 bits and keeps its width,
 * height and stride in 16-bit header fields unchecked, so a large enough shape
 * gets an allocation far smaller than the shape. cmake/lvgl_draw_buf_fix.cmake
 * sizes it in 64 bits and refuses what the header can't hold, a stride shorter
 * than a row, an odd RGB565A8 stride, and sizes past 2 GB; the simulator
 * compiles the same fixed file as the firmware.
 *
 * First the buffers themselves: unpatched, LVGL hands back buffers whose
 * header was cut short, whose size wrapped, whose rows overrun their stride or
 * whose alpha plane is smaller than LVGL reads, with or without sanitizers.
 * A draw buffer over the caller's memory gets the same checks: unpatched,
 * lv_draw_buf_init() takes such shapes, lv_draw_buf_from_image() takes an
 * image whose data stops before its alpha plane or leaves no room for its
 * palette (drawing an RGB565A8 one reads past the data: here into an
 * unreadable page), and lv_draw_buf_adjust_stride() moves an RGB565A8 image's
 * colour rows and leaves its alpha plane behind. An RGB565A8 canvas given a
 * buffer from lv_draw_buf_create() still draws, and so do the two callers that
 * hand lv_draw_buf_init() more than the header can hold and reshape it after:
 * a snapshot into a buffer past 64 KB, and partial display buffers with room
 * for 65536 rows or more or a stride the header can't take (LVGL draws their
 * areas with an automatic one), and a rotated display's buffers laid out for
 * it, and a buffer's own stride when it's drawn in DIRECT mode. A display
 * refused new buffers keeps its own.
 * Then the way the UI meets it: an object much larger than the screen inside a
 * scaled-down parent gets a transform layer as large as itself. Unpatched,
 * clearing that layer writes far past its buffer (AddressSanitizer stops it,
 * MUSE_SIM_SANITIZERS); fixed, the layer is refused and skipped, and the rest
 * of the screen still draws. */

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "lvgl.h"

#define DISP_W 320
#define DISP_H 240

static uint8_t s_draw[DISP_W * 40 * 2];
static uint16_t s_frame[DISP_W * DISP_H];
static unsigned s_failed;

static void flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    int32_t w = lv_area_get_width(area);
    for (int32_t y = area->y1; y <= area->y2; y++) {
        memcpy(&s_frame[y * DISP_W + area->x1], px + (size_t)(y - area->y1) * w * 2, (size_t)w * 2);
    }
    lv_display_flush_ready(disp);
}

static void check(int ok, const char *what)
{
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    fflush(stdout);   /* before a sanitizer stops the run */
    if (!ok) {
        s_failed++;
    }
}

/* A shape LVGL can't describe or address: refused, not allocated. */
static void refused(const char *what, uint32_t w, uint32_t h, lv_color_format_t cf, uint32_t stride)
{
    lv_draw_buf_t *buf = lv_draw_buf_create(w, h, cf, stride);
    if (buf) {
        printf("      got %ux%u stride %u, %u bytes\n", (unsigned)buf->header.w, (unsigned)buf->header.h,
               (unsigned)buf->header.stride, (unsigned)buf->data_size);
        lv_draw_buf_destroy(buf);
    }
    check(buf == NULL, what);
}

static void buffers(void)
{
    refused("a width past the header's 16 bits", 65600, 16, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    refused("a stride past the header's 16 bits", 16384, 4, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    refused("an RGB565A8 size that wraps 32 bits", 21846, 65535, LV_COLOR_FORMAT_RGB565A8, LV_STRIDE_AUTO);
    refused("a stride shorter than a row", 100, 1, LV_COLOR_FORMAT_RGB565, 100);
    /* RGB565A8's alpha rows are half the stride: LVGL sizes the alpha plane at 100 bytes a row,
     * but its rounded-corner image draw reads row y at y * 201 / 2, past the buffer's end. */
    refused("an odd RGB565A8 stride", 100, 50, LV_COLOR_FORMAT_RGB565A8, 201);
    /* Unpatched, allocated whole: past what a signed 32-bit offset into it reaches. */
    refused("a size past 2 GB", 16383, 65535, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);

    /* A shape that fits is unchanged: its header and both RGB565A8 planes. */
    lv_draw_buf_t *buf = lv_draw_buf_create(100, 50, LV_COLOR_FORMAT_RGB565A8, LV_STRIDE_AUTO);
    check(buf && buf->header.w == 100 && buf->header.h == 50 && buf->header.stride == 200 &&
          buf->data_size == LV_ROUND_UP(200 * 50 + 100 * 50, LV_DRAW_BUF_ALIGN),
          "a 100x50 RGB565A8 buffer holds both planes");
    lv_draw_buf_destroy(buf);

    /* Reshaping into a wider shape than the header holds is refused too, even when its
     * bytes would fit the allocation; the buffer keeps its shape. */
    buf = lv_draw_buf_create(300, 300, LV_COLOR_FORMAT_RGB565, LV_STRIDE_AUTO);
    check(buf != NULL, "a 300x300 RGB565 buffer");
    if (buf) {
        check(lv_draw_buf_reshape(buf, LV_COLOR_FORMAT_RGB565, 65600, 1, LV_STRIDE_AUTO) == NULL &&
              buf->header.w == 300 && buf->header.h == 300 && buf->header.stride == 600,
              "reshaping it past the header is refused");
        check(lv_draw_buf_reshape(buf, LV_COLOR_FORMAT_RGB565, 300, 300, 400) == NULL &&
              buf->header.w == 300 && buf->header.h == 300 && buf->header.stride == 600,
              "reshaping it to a stride shorter than a row is refused");
        check(lv_draw_buf_reshape(buf, LV_COLOR_FORMAT_RGB565A8, 100, 50, 201) == NULL &&
              buf->header.cf == LV_COLOR_FORMAT_RGB565 && buf->header.stride == 600,
              "reshaping it to an odd RGB565A8 stride is refused");
        check(lv_draw_buf_reshape(buf, LV_COLOR_FORMAT_RGB565, 200, 100, LV_STRIDE_AUTO) == buf &&
              buf->header.w == 200 && buf->header.h == 100 && buf->header.stride == 400,
              "reshaping it smaller still works");
        lv_draw_buf_destroy(buf);
    }

    /* Widening the stride past the header is refused too, even when the rows would fit. */
    buf = lv_draw_buf_create(100, 1000, LV_COLOR_FORMAT_RGB565, LV_STRIDE_AUTO);
    check(buf && lv_draw_buf_reshape(buf, LV_COLOR_FORMAT_RGB565, 100, 2, LV_STRIDE_AUTO) == buf,
          "a 100x2 RGB565 buffer with room to spare");
    if (buf) {
        check(lv_draw_buf_adjust_stride(buf, 70000) == LV_RESULT_INVALID && buf->header.stride == 200,
              "a stride past the header's 16 bits is refused");
        lv_draw_buf_destroy(buf);
    }

    /* And making an RGB565A8 stride odd, even when both planes would fit. */
    buf = lv_draw_buf_create(100, 50, LV_COLOR_FORMAT_RGB565A8, LV_STRIDE_AUTO);
    check(buf && lv_draw_buf_reshape(buf, LV_COLOR_FORMAT_RGB565A8, 100, 2, LV_STRIDE_AUTO) == buf,
          "a 100x2 RGB565A8 buffer with room to spare");
    if (buf) {
        check(lv_draw_buf_adjust_stride(buf, 201) == LV_RESULT_INVALID && buf->header.stride == 200,
              "adjusting an RGB565A8 stride to an odd one is refused");
        lv_draw_buf_destroy(buf);
    }
}

/* Over the caller's memory: refused shapes, and an exact (unrounded) size still taken. */
static void caller_memory(void)
{
    static uint8_t mem[65600];
    lv_draw_buf_t buf;
    check(lv_draw_buf_init(&buf, 65537, 1, LV_COLOR_FORMAT_A8, LV_STRIDE_AUTO, mem, sizeof mem) == LV_RESULT_INVALID,
          "lv_draw_buf_init: a width past the header's 16 bits is refused");
    check(lv_draw_buf_init(&buf, 2, 65537, LV_COLOR_FORMAT_A8, 65536, mem, 65536) == LV_RESULT_INVALID,
          "lv_draw_buf_init: a shape whose size wraps 32 bits is refused");
    check(lv_draw_buf_init(&buf, 100, 2, LV_COLOR_FORMAT_RGB565, 100, mem, 200) == LV_RESULT_INVALID,
          "lv_draw_buf_init: a stride shorter than a row is refused");
    check(lv_draw_buf_init(&buf, 100, 2, LV_COLOR_FORMAT_RGB565A8, 201, mem, 603) == LV_RESULT_INVALID,
          "lv_draw_buf_init: an odd RGB565A8 stride is refused");
    check(lv_draw_buf_init(&buf, 3, 3, LV_COLOR_FORMAT_RGB565, LV_STRIDE_AUTO, mem, 18) == LV_RESULT_OK &&
          buf.header.w == 3 && buf.header.h == 3 && buf.header.stride == 6 && buf.data_size == 18,
          "lv_draw_buf_init: a 3x3 RGB565 buffer of exactly 18 bytes");

    lv_image_dsc_t img;
    memset(&img, 0, sizeof img);
    img.header.magic = LV_IMAGE_HEADER_MAGIC;
    img.header.cf = LV_COLOR_FORMAT_RGB565A8;
    img.header.w = 100;
    img.header.h = 50;
    img.header.stride = 200;
    img.data = mem;
    img.data_size = 200 * 50;
    check(lv_draw_buf_from_image(&buf, &img) == LV_RESULT_INVALID,
          "lv_draw_buf_from_image: an RGB565A8 image without room for its alpha plane is refused");
    img.data_size = 200 * 50 + 100 * 50;
    check(lv_draw_buf_from_image(&buf, &img) == LV_RESULT_OK && buf.header.stride == 200,
          "lv_draw_buf_from_image: an RGB565A8 image with both planes");
    /* An indexed image's palette (256 colours of 4 bytes for I8) comes before its rows. */
    img.header.cf = LV_COLOR_FORMAT_I8;
    img.header.stride = 100;
    img.data_size = 100 * 50;
    check(lv_draw_buf_from_image(&buf, &img) == LV_RESULT_INVALID,
          "lv_draw_buf_from_image: an I8 image without room for its palette is refused");
    check(buf.data == NULL && buf.header.cf == LV_COLOR_FORMAT_UNKNOWN,
          "a refused image leaves the draw buffer empty, as a refused lv_draw_buf_init() does");
    img.data_size = 256 * 4 + 100 * 50;
    check(lv_draw_buf_from_image(&buf, &img) == LV_RESULT_OK,
          "lv_draw_buf_from_image: an I8 image with its palette");

    /* An RGB565A8 buffer's stride stays as it is: its alpha plane, after the colour rows, would
     * be left where the old stride put it. */
    lv_draw_buf_t *rgba = lv_draw_buf_create(4, 2, LV_COLOR_FORMAT_RGB565A8, 16);
    check(rgba != NULL, "a 4x2 RGB565A8 buffer with a 16-byte stride");
    if (rgba) {
        memset(rgba->data, 0, 16 * 2);
        for (int i = 0; i < 8 * 2; i++) {
            rgba->data[16 * 2 + i] = (uint8_t)(0x40 + i);   /* the alpha plane: 2 rows of 8 */
        }
        check(lv_draw_buf_adjust_stride(rgba, 8) == LV_RESULT_INVALID && rgba->header.stride == 16,
              "adjusting an RGB565A8 stride is refused");
        /* Where LVGL reads the alpha plane, by the buffer's stride now. */
        const uint8_t *alpha = rgba->data + rgba->header.stride * 2;
        int kept = 1;
        for (uint32_t i = 0; i < rgba->header.stride; i++) {
            kept &= alpha[i] == (uint8_t)(0x40 + i);
        }
        check(kept, "the alpha plane LVGL reads is still the buffer's alpha");
        lv_draw_buf_destroy(rgba);
    }
}

/* `bytes` readable and writable, ending where an unreadable page starts. */
static uint8_t *guarded(size_t bytes, void **whole, size_t *whole_bytes)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t body = (bytes + page - 1) / page * page;
    size_t guard = 16 * page;
    *whole_bytes = body + guard;
    uint8_t *base = mmap(NULL, *whole_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        return NULL;
    }
    if (mprotect(base, body, PROT_READ | PROT_WRITE) != 0) {
        munmap(base, *whole_bytes);
        return NULL;
    }
    *whole = base;
    return base + body - bytes;
}

/* An RGB565A8 image whose data stops before its alpha plane isn't drawn: unpatched, drawing it
 * reads the alpha plane from past the data (here, an unreadable page). */
static void short_image(lv_display_t *disp)
{
    void *whole = NULL;
    size_t whole_bytes = 0;
    uint8_t *data = guarded(200 * 50, &whole, &whole_bytes);
    check(data != NULL, "memory for a 100x50 RGB565A8 image's colour rows");
    if (!data) {
        return;
    }
    memset(data, 0xff, 200 * 50);
    static lv_image_dsc_t img;
    memset(&img, 0, sizeof img);
    img.header.magic = LV_IMAGE_HEADER_MAGIC;
    img.header.cf = LV_COLOR_FORMAT_RGB565A8;
    img.header.w = 100;
    img.header.h = 50;
    img.header.stride = 200;
    img.data = data;
    img.data_size = 200 * 50;

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_t *image = lv_image_create(scr);
    lv_image_set_src(image, &img);
    lv_obj_set_pos(image, 0, 0);
    lv_obj_t *marker = lv_obj_create(scr);
    lv_obj_remove_style_all(marker);
    lv_obj_set_pos(marker, DISP_W - 40, DISP_H - 40);
    lv_obj_set_size(marker, 20, 20);
    lv_obj_set_style_bg_color(marker, lv_color_hex(0xff0000), 0);
    lv_obj_set_style_bg_opa(marker, LV_OPA_COVER, 0);

    memset(s_frame, 0, sizeof s_frame);
    lv_obj_invalidate(scr);
    lv_refr_now(disp);
    check(s_frame[(DISP_H - 30) * DISP_W + DISP_W - 30] == 0xf800,
          "an RGB565A8 image without its alpha plane: the screen around it still draws");

    lv_obj_delete(image);
    lv_obj_delete(marker);
    lv_refr_now(disp);
    munmap(whole, whole_bytes);
}

/* An RGB565A8 canvas with a buffer from lv_draw_buf_create() (both planes, and LVGL knows it)
 * draws: the supported way, as lv_canvas_set_buffer() records only the colour rows. */
static void rgb565a8_canvas(lv_display_t *disp)
{
    lv_draw_buf_t *buf = lv_draw_buf_create(20, 20, LV_COLOR_FORMAT_RGB565A8, LV_STRIDE_AUTO);
    check(buf != NULL, "a 20x20 RGB565A8 canvas buffer");
    if (!buf) {
        return;
    }
    uint32_t stride = buf->header.stride;
    for (uint32_t y = 0; y < 20; y++) {
        uint16_t *row = (uint16_t *)(buf->data + y * stride);
        for (uint32_t x = 0; x < 20; x++) {
            row[x] = 0xf800;
        }
        memset(buf->data + stride * 20 + y * (stride / 2), 0xff, 20);
    }
    lv_obj_t *scr = lv_screen_active();
    lv_obj_t *canvas = lv_canvas_create(scr);
    lv_canvas_set_draw_buf(canvas, buf);
    lv_obj_set_pos(canvas, 100, 100);

    memset(s_frame, 0, sizeof s_frame);
    lv_obj_invalidate(scr);
    lv_refr_now(disp);
    check(s_frame[110 * DISP_W + 110] == 0xf800, "an RGB565A8 canvas with both planes draws");

    lv_obj_delete(canvas);
    lv_refr_now(disp);
    lv_draw_buf_destroy(buf);
}

/* The deprecated lv_snapshot_take_to_buf() into a buffer past 64 KB (LVGL 9.6.0 passes its size
 * as a stride, more than the header holds): it takes the screen, pixels and all, as before. */
static void snapshot_to_buf(void)
{
    static uint8_t snap[DISP_W * DISP_H * 2] __attribute__((aligned(64)));
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_t *marker = lv_obj_create(scr);
    lv_obj_remove_style_all(marker);
    lv_obj_set_pos(marker, DISP_W - 40, DISP_H - 40);
    lv_obj_set_size(marker, 20, 20);
    lv_obj_set_style_bg_color(marker, lv_color_hex(0xff0000), 0);
    lv_obj_set_style_bg_opa(marker, LV_OPA_COVER, 0);

    lv_image_dsc_t dsc;
    memset(&dsc, 0, sizeof dsc);
    memset(snap, 0, sizeof snap);
    lv_result_t res = lv_snapshot_take_to_buf(scr, LV_COLOR_FORMAT_RGB565, &dsc, snap, sizeof snap);
    int ok = res == LV_RESULT_OK && dsc.data == snap && dsc.header.w == DISP_W && dsc.header.h == DISP_H;
    if (ok) {
        const uint16_t *row = (const uint16_t *)(snap + (size_t)(DISP_H - 30) * dsc.header.stride);
        ok = row[DISP_W - 30] == 0xf800 && row[10] == 0x0000;
    }
    check(ok, "a snapshot into a 150 KB buffer takes the screen");
    lv_obj_delete(marker);
}

/* A 4x4 RGB565 display, drawn into s_narrow_frame. */
static uint16_t s_narrow_frame[4 * 4];
static unsigned s_narrow_flushed;

static void narrow_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    int32_t w = lv_area_get_width(area);
    for (int32_t y = area->y1; y <= area->y2; y++) {
        memcpy(&s_narrow_frame[y * 4 + area->x1], px + (size_t)(y - area->y1) * w * 2, (size_t)w * 2);
    }
    s_narrow_flushed++;
    lv_display_flush_ready(disp);
}

static lv_display_t *narrow_new(void)
{
    lv_display_t *narrow = lv_display_create(4, 4);
    lv_display_set_color_format(narrow, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(narrow, narrow_flush);
    return narrow;
}

/* Fills the narrow display's screen with `rgb` and draws it: whether every pixel came out so. */
static int narrow_draws(lv_display_t *narrow, uint32_t rgb)
{
    lv_obj_t *scr = lv_display_get_screen_active(narrow);
    lv_obj_set_style_bg_color(scr, lv_color_hex(rgb), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    memset(s_narrow_frame, 0, sizeof s_narrow_frame);
    s_narrow_flushed = 0;
    lv_obj_invalidate(scr);
    lv_refr_now(narrow);
    uint16_t want = lv_color_to_u16(lv_color_hex(rgb));
    for (int i = 0; i < 4 * 4; i++) {
        if (s_narrow_frame[i] != want) {
            return 0;
        }
    }
    return s_narrow_flushed > 0;
}

static void narrow_done(lv_display_t *narrow, lv_display_t *main_disp)
{
    lv_display_delete(narrow);
    lv_display_set_default(main_disp);
}

/* A partial display buffer with room for 65536 rows (LVGL 9.6.0 takes the height from its size,
 * more than the header holds): the display draws, as before. */
static void narrow_display(lv_display_t *main_disp)
{
    static uint8_t big[4 * 2 * 65536] __attribute__((aligned(64)));
    check(sizeof big / lv_draw_buf_width_to_stride(4, LV_COLOR_FORMAT_RGB565) >= 65536,
          "the big buffer has 65536 rows of a 4 px RGB565 display");
    lv_display_t *narrow = narrow_new();
    lv_display_set_buffers(narrow, big, NULL, sizeof big, LV_DISPLAY_RENDER_MODE_PARTIAL);
    check(narrow_draws(narrow, 0xff0000), "a 4x4 display with a 65536-row partial buffer draws");
    narrow_done(narrow, main_disp);
}

/* Partial mode draws each area with an automatic stride, whatever stride the buffer came with:
 * displays given one shorter than a row, or past the header's 16 bits, draw as before. */
static void narrow_strides(lv_display_t *main_disp)
{
    static uint8_t short_rows[4 * 2 * 4] __attribute__((aligned(64)));
    static uint8_t wide_rows[70000 * 2] __attribute__((aligned(64)));
    struct {
        void *buf;
        uint32_t size, stride;
        const char *what;
    } cases[] = {
        {short_rows, sizeof short_rows, 6, "a partial buffer with a stride shorter than a row draws"},
        {wide_rows, sizeof wide_rows, 70000, "a partial buffer with a 70000-byte stride draws"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        lv_display_t *narrow = narrow_new();
        lv_display_set_buffers_with_stride(narrow, cases[i].buf, NULL, cases[i].size, cases[i].stride,
                                           LV_DISPLAY_RENDER_MODE_PARTIAL);
        check(narrow_draws(narrow, 0x00ff00), cases[i].what);
        narrow_done(narrow, main_disp);
    }
}

/* Buffers the display can't take (a full-screen one with a stride shorter than a row) leave it the
 * ones it has, still drawing. */
static void narrow_replacement(lv_display_t *main_disp)
{
    static uint8_t good[4 * 2 * 4] __attribute__((aligned(64)));
    static uint8_t bad[4 * 2 * 4] __attribute__((aligned(64)));
    lv_display_t *narrow = narrow_new();
    lv_display_set_buffers(narrow, good, NULL, sizeof good, LV_DISPLAY_RENDER_MODE_PARTIAL);
    int before = narrow_draws(narrow, 0xff0000);
    lv_display_set_buffers_with_stride(narrow, bad, NULL, sizeof bad, 6, LV_DISPLAY_RENDER_MODE_FULL);
    check(before && narrow_draws(narrow, 0x0000ff) && lv_display_get_buf_active(narrow)->data == good,
          "a display refused new buffers keeps drawing with its own");
    narrow_done(narrow, main_disp);
}

/* An 8x4 RGB565 display turned a quarter: LVGL draws it 4 wide and 8 high, whatever order the
 * buffers and the rotation come in. colour_flush() counts the pixels it's handed and those that
 * aren't s_px_want. */
static unsigned s_px_flushed, s_px_wrong;
static uint16_t s_px_want;

static void colour_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    int32_t w = lv_area_get_width(area);
    int32_t h = lv_area_get_height(area);
    uint32_t stride = lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_RGB565);
    for (int32_t y = 0; y < h; y++) {
        for (int32_t x = 0; x < w; x++) {
            uint16_t c;
            memcpy(&c, px + (size_t)y * stride + (size_t)x * 2, 2);
            s_px_wrong += c != s_px_want;
            s_px_flushed++;
        }
    }
    lv_display_flush_ready(disp);
}

static int rotated_draws(lv_display_t *disp, uint32_t rgb)
{
    lv_obj_t *scr = lv_display_get_screen_active(disp);
    lv_obj_set_style_bg_color(scr, lv_color_hex(rgb), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    s_px_want = lv_color_to_u16(lv_color_hex(rgb));
    s_px_flushed = s_px_wrong = 0;
    lv_obj_invalidate(scr);
    lv_refr_now(disp);
    return s_px_flushed >= (unsigned)(lv_display_get_horizontal_resolution(disp) * lv_display_get_vertical_resolution(disp)) &&
           s_px_wrong == 0;
}

/* A rotated display's own buffers, laid out for it as LVGL draws it: a full-screen one with rows
 * of the display's height, and a partial one of one such row. Both draw, as before. */
static void rotated(lv_display_t *main_disp)
{
    static uint8_t full[4 * 2 * 8] __attribute__((aligned(64)));
    static uint8_t row[4 * 2] __attribute__((aligned(64)));
    struct {
        int32_t w, h;   /* the display's own sides, before it's turned */
        void *buf;
        uint32_t size, stride;
        lv_display_render_mode_t mode;
        const char *what;
    } cases[] = {
        {8, 4, full, sizeof full, 4 * 2, LV_DISPLAY_RENDER_MODE_FULL,
         "a rotated display's full-screen buffer with its rows draws"},
        {8, 4, row, sizeof row, 4 * 2, LV_DISPLAY_RENDER_MODE_PARTIAL, "a rotated display's one-row partial buffer draws"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        lv_display_t *d = lv_display_create(cases[i].w, cases[i].h);
        lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
        lv_display_set_flush_cb(d, colour_flush);
        lv_display_set_buffers_with_stride(d, cases[i].buf, NULL, cases[i].size, cases[i].stride, cases[i].mode);
        lv_display_set_rotation(d, LV_DISPLAY_ROTATION_90);
        check(rotated_draws(d, 0xff00ff), cases[i].what);
        narrow_done(d, main_disp);
    }
}

/* A partial buffer given its own stride, then switched to DIRECT mode before it's drawn: its rows
 * stay at that stride, as the controller reads them. (Once a partial frame is drawn, LVGL keeps the
 * automatic stride it drew with, as it did before.) */
static void ready_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    (void)area;
    (void)px;
    lv_display_flush_ready(disp);
}

static void kept_stride(lv_display_t *main_disp)
{
    static uint8_t buf[12 * 2] __attribute__((aligned(64)));
    memset(buf, 0xAA, sizeof buf);
    lv_display_t *d = lv_display_create(4, 2);
    lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(d, ready_flush);
    lv_display_set_buffers_with_stride(d, buf, NULL, sizeof buf, 12, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_render_mode(d, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_obj_t *scr = lv_display_get_screen_active(d);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0xff0000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_invalidate(scr);
    lv_refr_now(d);
    uint16_t second_row;
    memcpy(&second_row, buf + 12, 2);
    check(lv_display_get_buf_active(d)->header.stride == 12 && second_row == 0xf800 && buf[8] == 0xAA,
          "a partial buffer switched to DIRECT mode before it's drawn keeps the stride it was given");
    narrow_done(d, main_disp);
}

/* An 8x4 display handed a full-screen buffer with rows of its height but room for only four of them:
 * it fits the display neither way round, so the display keeps drawing with its own. */
static void neither_way(lv_display_t *main_disp)
{
    static uint8_t good[8 * 2 * 4] __attribute__((aligned(64)));
    static uint8_t bad[8 * 4] __attribute__((aligned(64)));
    static uint8_t tight[3 * 2 * 3] __attribute__((aligned(64)));
    static uint8_t wide[8 * 2 * 4] __attribute__((aligned(64)));
    struct {
        int32_t w, h;
        void *buf;
        uint32_t size, stride;
        const char *what;
    } cases[] = {
        /* rows of the display's height, room for only four of them */
        {8, 4, bad, sizeof bad, 8, "a display refused a full-screen buffer it fits neither way round keeps its own"},
        /* LVGL sizes a draw buffer up to LV_DRAW_BUF_ALIGN: 3x3 RGB565 needs 20 bytes, not 18 */
        {3, 3, tight, sizeof tight, 6,
         "a display refused a full-screen buffer short of LVGL's aligned size keeps its own"},
        /* a tall display, unturned, and a buffer laid out for it turned wide: refused, as before */
        {4, 8, wide, sizeof wide, 8 * 2,
         "a display refused a full-screen buffer laid out for it turned the other way keeps its own"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        lv_display_t *d = lv_display_create(cases[i].w, cases[i].h);
        lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
        lv_display_set_flush_cb(d, colour_flush);
        lv_display_set_buffers(d, good, NULL, sizeof good, LV_DISPLAY_RENDER_MODE_PARTIAL);
        int before = rotated_draws(d, 0xff0000);
        lv_display_set_buffers_with_stride(d, cases[i].buf, NULL, cases[i].size, cases[i].stride,
                                           LV_DISPLAY_RENDER_MODE_FULL);
        check(before && rotated_draws(d, 0x00ff00) && lv_display_get_buf_active(d)->data == good, cases[i].what);
        narrow_done(d, main_disp);
    }
}

/* A double-buffered DIRECT display turned a quarter: the second buffer is synchronized from the first
 * before its own first draw (refr_sync_areas()), so it's shaped as LVGL draws it from the start. */
static void direct_double(lv_display_t *main_disp)
{
    static uint8_t first[4 * 2 * 8] __attribute__((aligned(64)));
    static uint8_t second[4 * 2 * 8] __attribute__((aligned(64)));
    lv_display_t *d = lv_display_create(8, 4);
    lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(d, ready_flush);
    lv_display_set_buffers_with_stride(d, first, second, sizeof first, 4 * 2, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_rotation(d, LV_DISPLAY_ROTATION_90);
    lv_obj_t *scr = lv_display_get_screen_active(d);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0xff0000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_invalidate(scr);
    lv_refr_now(d);   /* the whole screen, red, into the first buffer */
    lv_obj_t *left = lv_obj_create(scr);
    lv_obj_remove_style_all(left);
    lv_obj_set_size(left, 2, 8);
    lv_obj_set_style_bg_color(left, lv_color_hex(0x0000ff), 0);
    lv_obj_set_style_bg_opa(left, LV_OPA_COVER, 0);
    lv_refr_now(d);   /* the left half into the second, its right half copied over from the first */
    uint16_t right, left_px;
    memcpy(&right, second + 7 * 8 + 3 * 2, 2);
    memcpy(&left_px, second + 7 * 8, 2);
    check(right == 0xf800 && left_px == 0x001f,
          "a rotated double-buffered DIRECT display synchronizes its second buffer");
    narrow_done(d, main_disp);
}

static void layer(lv_display_t *disp)
{
    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    lv_obj_t *parent = lv_obj_create(scr);
    lv_obj_remove_style_all(parent);
    lv_obj_set_pos(parent, 0, 0);
    lv_obj_set_size(parent, 512, 512);
    lv_obj_set_style_transform_scale(parent, 2, 0);
    lv_obj_set_style_transform_pivot_x(parent, 0, 0);
    lv_obj_set_style_transform_pivot_y(parent, 0, 0);

    lv_obj_t *child = lv_obj_create(parent);
    lv_obj_remove_style_all(child);
    lv_obj_set_size(child, 65533, 16373);
    lv_obj_set_style_transform_scale(child, 2, 0);
    lv_obj_set_style_transform_pivot_x(child, 0, 0);
    lv_obj_set_style_transform_pivot_y(child, 0, 0);
    lv_obj_set_style_bg_color(child, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(child, LV_OPA_COVER, 0);

    lv_obj_t *marker = lv_obj_create(scr);
    lv_obj_remove_style_all(marker);
    lv_obj_set_pos(marker, DISP_W - 40, DISP_H - 40);
    lv_obj_set_size(marker, 20, 20);
    lv_obj_set_style_bg_color(marker, lv_color_hex(0xff0000), 0);
    lv_obj_set_style_bg_opa(marker, LV_OPA_COVER, 0);

    memset(s_frame, 0, sizeof s_frame);
    lv_obj_invalidate(scr);
    lv_refr_now(disp);
    check(s_frame[(DISP_H - 30) * DISP_W + DISP_W - 30] == 0xf800,
          "a huge transform layer: the screen around it still draws");

    lv_obj_delete(parent);
    lv_obj_delete(marker);
    lv_refr_now(disp);
}

/* With an argument, only the check it names (each runs on its own on a tree without the fix, where
 * one crashes or hangs). */
int main(int argc, char **argv)
{
    const char *only = argc > 1 ? argv[1] : NULL;
    unsigned ran = 0;
#define RUN(name, call)                         \
    do {                                        \
        if (!only || !strcmp(only, #name)) {    \
            call;                               \
            ran++;                              \
        }                                       \
    } while (0)

    lv_init();
    lv_display_t *disp = lv_display_create(DISP_W, DISP_H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(disp, s_draw, NULL, sizeof s_draw, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush);

    RUN(buffers, buffers());
    RUN(caller_memory, caller_memory());
    RUN(rgb565a8_canvas, rgb565a8_canvas(disp));
    RUN(snapshot_to_buf, snapshot_to_buf());
    RUN(narrow_display, narrow_display(disp));
    RUN(narrow_strides, narrow_strides(disp));
    RUN(narrow_replacement, narrow_replacement(disp));
    RUN(rotated, rotated(disp));
    RUN(kept_stride, kept_stride(disp));
    RUN(neither_way, neither_way(disp));
    RUN(direct_double, direct_double(disp));
    RUN(layer, layer(disp));
    RUN(short_image, short_image(disp));

    if (!ran) {
        fprintf(stderr, "no check named %s\n", only);
        return 2;
    }
    if (s_failed) {
        fprintf(stderr, "%u draw buffer checks failed\n", s_failed);
        return 1;
    }
    printf("every draw buffer is as large as its header says\n");
    return 0;
}
