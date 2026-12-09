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
 * Then the way the UI meets it: an object much larger than the screen inside a
 * scaled-down parent gets a transform layer as large as itself. Unpatched,
 * clearing that layer writes far past its buffer (AddressSanitizer stops it,
 * MUSE_SIM_SANITIZERS); fixed, the layer is refused and skipped, and the rest
 * of the screen still draws. */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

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
              "an odd RGB565A8 stride is refused");
        lv_draw_buf_destroy(buf);
    }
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

int main(void)
{
    lv_init();
    lv_display_t *disp = lv_display_create(DISP_W, DISP_H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(disp, s_draw, NULL, sizeof s_draw, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush);

    buffers();
    layer(disp);

    if (s_failed) {
        fprintf(stderr, "%u draw buffer checks failed\n", s_failed);
        return 1;
    }
    printf("every draw buffer is as large as its header says\n");
    return 0;
}
