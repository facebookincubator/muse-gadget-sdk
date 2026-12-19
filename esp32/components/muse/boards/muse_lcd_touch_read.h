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

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_err.h"
#include "esp_lcd_touch.h"
#include "lvgl.h"
#include "muse_input.h"
#include "muse_lcd_touch_report.h"

/* Reads in a row that fail before a press the panel can no longer read ends, as lost (it clicks nothing). */
#define MUSE_LCD_TOUCH_LOST_READS 3
#define MUSE_LCD_TOUCH_POINTS 5

/* The panel's reads (one touch panel per board, read on LVGL's task): muse_lcd_touch_read, muse_lcd_touch_lose. */
typedef struct {
    esp_lcd_touch_point_data_t last[MUSE_LCD_TOUCH_POINTS];   /* the last read that worked */
    uint8_t last_count;
    int failed;   /* reads failed in a row */
    bool lost;    /* a press ended as lost that LVGL's read hasn't ended yet */
    bool gone;    /* a press ended as lost, its finger not yet read up */
    bool unsure;  /* a read failed since the last report */
} muse_lcd_touch_t;
static muse_lcd_touch_t s_muse_lcd_touch;

/* Shared touch read behind esp_lvgl_adapter's custom_touch_read (muse_lcd_touch_read) and esp_lvgl_port's
 * muse_lcd_indev_read. Failed reads are neither a lift nor a touch (muse_input_touch_read_failed) and replay the last
 * points until failed reads in a row end a held press as lost (no click): MUSE_LCD_TOUCH_LOST_READS (3) on polled
 * panels and on esp_lvgl_adapter's read (which polls every LVGL read while pressed or gone via
 * cmake/esp_lvgl_adapter_fix.cmake), or the first failed read when irq_immediate is true (esp_lvgl_port on an
 * interrupt panel, where no further read follows). The finger still down when reads work again is that lost press, not
 * a new one: no finger for LVGL and no read for pairing until a read that works shows none. What a read brought is its
 * driver's frame (muse_lcd_touch_fetch): a read with no new report (the GT911's and TT21100's empty reads, the
 * CST9220's ACK-only frame) lets the last one stand unless a read failed since the last report (then it counts as
 * failed too, until a new report); a corrupt frame (an impossible point count, a bad header) is a read that failed.
 * One touch panel per board, read on LVGL's task. */
static inline void muse_lcd_touch_read_panel(esp_lcd_touch_handle_t tp, esp_lcd_touch_point_data_t *points,
                                             uint8_t *count, uint8_t max_count, bool irq_immediate)
{
    muse_lcd_touch_t *t = &s_muse_lcd_touch;
    muse_lcd_report_t report = muse_lcd_touch_fetch(tp, points, count, max_count);
    if (report == MUSE_LCD_REPORT_SAME && !t->unsure) {
        *count = t->last_count < max_count ? t->last_count : max_count;   /* no new report: the last one stands */
        memcpy(points, t->last, *count * sizeof(*points));
        return;
    }
    bool ok = report == MUSE_LCD_REPORT_NEW;
    if (ok && t->gone && *count) {
        ok = false;   /* the lost press's finger: neither a lift nor a touch, and no new press */
        *count = 0;
        t->failed = 0;
        t->unsure = false;
    } else if (ok) {
        t->gone = false;
        t->lost = false;
        t->failed = 0;
        t->unsure = false;
        t->last_count = *count < MUSE_LCD_TOUCH_POINTS ? *count : MUSE_LCD_TOUCH_POINTS;
        memcpy(t->last, points, t->last_count * sizeof(*points));
    } else {
        t->unsure = true;
        if (t->last_count && (irq_immediate || ++t->failed >= MUSE_LCD_TOUCH_LOST_READS)) {
            t->last_count = 0;
            t->failed = 0;
            t->lost = t->gone = true;
        } else if (t->gone && t->failed < MUSE_LCD_TOUCH_LOST_READS) {
            t->failed++;
        }
        *count = t->last_count < max_count ? t->last_count : max_count;
        memcpy(points, t->last, *count * sizeof(*points));
    }
    muse_input_touch_read_failed(!ok);   /* not read: neither a lift nor a touch for pairing's order; the press stays */
    lv_indev_t *indev = lv_indev_active();   /* LVGL's read of this panel, or NULL (a read outside it) */
    if (t->lost && indev) {
        lv_indev_wait_release(indev);   /* ended by failed reads: no click */
        t->lost = false;
    } else if (t->lost) {
        muse_input_touch_mark_lost();   /* direct poll outside LVGL (e.g. paused-LVGL call video): cancel, no tap */
    }
}

/* esp_lvgl_adapter's touch read for a panel read through esp_lcd_touch (custom_touch_read). Uses the 3-in-a-row
 * MUSE_LCD_TOUCH_LOST_READS rule on both polled and interrupt panels (with cmake/esp_lvgl_adapter_fix.cmake reading
 * again on every LVGL tick while pressed), returning the last points with ESP_OK in between so the press stays and a
 * lift is seen at the next working read. While a lost press is waiting for a 0-point lift (t->gone) and consecutive
 * errors stay below MUSE_LCD_TOUCH_LOST_READS, returns ESP_ERR_INVALID_STATE with *count == 0 so the fixed adapter
 * releases LVGL now while keeping error-bounded forced reads running until a 0-point report clears gone. */
static inline esp_err_t muse_lcd_touch_read(esp_lcd_touch_handle_t tp, esp_lcd_touch_point_data_t *points,
                                            uint8_t *count, uint8_t max_count, void *ctx)
{
    (void)ctx;
    muse_lcd_touch_read_panel(tp, points, count, max_count, false);
    muse_lcd_touch_t *t = &s_muse_lcd_touch;
    return t->gone && t->failed < MUSE_LCD_TOUCH_LOST_READS ? ESP_ERR_INVALID_STATE : ESP_OK;
}

/* LVGL's read of a panel read through esp_lcd_touch on a board that adds its input device through esp_lvgl_port
 * (lvgl_port_add_touch, then lv_indev_set_read_cb): the port's own read also takes a failed read as no finger, so this
 * reads the panel through muse_lcd_touch_read_panel above. With the panel's interrupt the port reads only after it, so
 * a failed read ends a held press at once (no further read may follow). */
static inline void muse_lcd_indev_read(esp_lcd_touch_handle_t tp, lv_indev_data_t *data)
{
    esp_lcd_touch_point_data_t point;
    uint8_t count = 0;
    muse_lcd_touch_read_panel(tp, &point, &count, 1, tp->config.int_gpio_num != GPIO_NUM_NC);
    if (count) {
        data->point.x = point.x;
        data->point.y = point.y;
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

/* A board whose own read takes a press off the panel (the Core2's touch strip): the press ends now, as lost, as failed
 * reads end it (no click), and the finger is that lost press until a read that works shows it up. After
 * muse_lcd_indev_read, on the same read. */
static inline void muse_lcd_touch_lose(void)
{
    s_muse_lcd_touch.last_count = 0;
    s_muse_lcd_touch.failed = 0;
    s_muse_lcd_touch.gone = true;
    lv_indev_t *indev = lv_indev_active();
    if (indev) {
        lv_indev_wait_release(indev);
    } else {
        s_muse_lcd_touch.lost = true;   /* a read outside LVGL's: its next read ends it */
        muse_input_touch_mark_lost();
    }
}
