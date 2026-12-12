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

/* What one read of a touch panel through esp_lcd_touch brought. esp_lcd_touch_read_data() returns ESP_OK for reads
 * that brought no report, and some drivers then report no finger (their get_xy clears the points once taken) or a
 * finger from a corrupt frame, so a read can't be judged by its result: here it is judged by the frame its driver
 * read first, seen through the panel IO (the first read of each esp_lcd_touch_read_data() call that worked, told
 * apart by its register and length), as each driver at its pinned version reads it:
 *
 *   GT911 1.2.1      0x814E, 1 byte: buffer status bit 7 clear: no new report (the driver keeps its points); a point
 *                    count over 5: a corrupt frame (the driver clears the points: a lift).
 *   FT5x06 1.1.1     0x02, 1 byte: the point count, current at every read. The boards that read through it have an
 *                    FT6336U or an FT3168, each with two point slots (P1, P2; the FT3168 application note's "Touch
 *                    points: 2"), so a count over 2 is a corrupt frame: 3 to 5 the driver would report as fingers at
 *                    the registers past P2, over 5 it keeps no points (a lift).
 *   CST816S 1.1.2    0x02, 5 bytes (its data_t: the count, then X and Y in 12 bits each): the point count first,
 *                    current at every read; over 1 (a single-touch chip): a corrupt frame (the driver clamps it to one
 *                    finger at its point). The CST820 boards read through it.
 *   TT21100 1.2.1    no register, 2 bytes: the report's length. 0: no new report, 14: a button record (neither moves
 *                    the points, which the driver's last get_xy cleared: a lift); under 7, or too long for the driver's
 *                    buffer: a corrupt frame (no points: a lift). Then the report itself, its length again: a 7-byte
 *                    header whose byte 5 holds the record count (low five bits), and 10 bytes per record; a count
 *                    whose records don't fit in the length is a corrupt frame (the driver reads them all, past what
 *                    this report brought, from its buffer: an earlier report's points). The driver also ignores its
 *                    report's own read failing, so any read after the length that fails makes the frame corrupt.
 *   CST9217 2.0.0    no register, 10 bytes (after the register write): byte 5 the point count; over 1: a corrupt frame
 *                    (the driver would report its first slot). A bad ACK byte the driver fails itself.
 *   CST9220 0.1.2    no register, 15 bytes: ESP_ERR_NOT_FINISHED for three frames: byte 0 0xAB, the ACK-only frame (no
 *                    new report since the last, acknowledged: the driver keeps its points); a header whose last byte is
 *                    not 0xAB, or a point count over 2: corrupt frames.
 *   SPD2010 2.1.0    no register, 4 bytes (the status): the touch firmware not running yet (bit 6 of byte 1, in its
 *                    BIOS; bit 5, started but not yet scanning: the driver starts it and reports no points): no report.
 *                    Running with nothing to report (00 08 00 00) is a read with no finger: the driver has no other
 *                    lift (its point packets always carry a point).
 *
 * A read with no new report (MUSE_LCD_REPORT_SAME) changes nothing: the last report stands, for LVGL and pairing
 * alike, as it does between a panel's interrupts (a finger held stays held; a panel last read up stays up, so the
 * first tap after a prompt confirms). A corrupt frame or no report at all (MUSE_LCD_REPORT_FAILED) is a read that
 * failed: neither a finger nor a lift. Any other frame (another driver) is judged by the read's result, as before. One
 * touch panel per board. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_io_interface.h"
#include "esp_lcd_touch.h"

typedef enum {
    MUSE_LCD_REPORT_NEW,      /* a report: its points (none: no finger) are the panel's now */
    MUSE_LCD_REPORT_SAME,     /* no new report since the last: the last one stands */
    MUSE_LCD_REPORT_FAILED,   /* no report to go by: the read failed, or the frame is corrupt */
} muse_lcd_report_t;

/* The panel IO's reads during one esp_lcd_touch_read_data() call. */
typedef struct {
    esp_lcd_panel_io_handle_t io;   /* the IO whose rx_param is muse_lcd_report_rx */
    esp_err_t (*rx)(esp_lcd_panel_io_t *io, int lcd_cmd, void *param, size_t param_size);   /* its own */
    bool on;             /* a read of the panel under way */
    bool got;            /* its first IO read that worked: cmd, len, head */
    bool failed_after;   /* an IO read after that one failed */
    bool got_body;       /* the IO read after the first that worked: body_len, body */
    int cmd;
    size_t len, body_len;
    uint8_t head[16], body[8];
} muse_lcd_report_watch_t;
static muse_lcd_report_watch_t s_muse_lcd_report;

static inline esp_err_t muse_lcd_report_rx(esp_lcd_panel_io_t *io, int lcd_cmd, void *param, size_t param_size)
{
    muse_lcd_report_watch_t *w = &s_muse_lcd_report;
    esp_err_t err = w->rx(io, lcd_cmd, param, param_size);
    if (!w->on) {
        return err;
    }
    if (err != ESP_OK) {
        w->failed_after = w->failed_after || w->got;
    } else if (!w->got) {
        w->got = true;
        w->cmd = lcd_cmd;
        w->len = param_size;
        memcpy(w->head, param, param_size < sizeof(w->head) ? param_size : sizeof(w->head));
    } else if (!w->got_body) {
        w->got_body = true;
        w->body_len = param_size;
        memcpy(w->body, param, param_size < sizeof(w->body) ? param_size : sizeof(w->body));
    }
    return err;
}

/* The frame a read's driver read first, and the read's result: what the read brought (the table above). */
static inline muse_lcd_report_t muse_lcd_report_judge(const muse_lcd_report_watch_t *w, esp_err_t err)
{
    const uint8_t *h = w->head;
    if (!w->got) {
        return err == ESP_OK ? MUSE_LCD_REPORT_NEW : MUSE_LCD_REPORT_FAILED;
    }
    if (w->cmd == 0x814E && w->len == 1) {   /* GT911 */
        if (err != ESP_OK) return MUSE_LCD_REPORT_FAILED;
        if (!(h[0] & 0x80)) return MUSE_LCD_REPORT_SAME;
        return (h[0] & 0x0F) > 5 ? MUSE_LCD_REPORT_FAILED : MUSE_LCD_REPORT_NEW;
    }
    if (w->cmd == 0x02 && w->len == 1) {   /* FT5x06: an FT6336U or FT3168 */
        return err != ESP_OK || h[0] > 2 ? MUSE_LCD_REPORT_FAILED : MUSE_LCD_REPORT_NEW;
    }
    if (w->cmd == 0x02 && w->len == 5) {   /* CST816S */
        return err != ESP_OK || h[0] > 1 ? MUSE_LCD_REPORT_FAILED : MUSE_LCD_REPORT_NEW;
    }
    if (w->cmd == -1 && w->len == 2) {   /* TT21100 */
        unsigned len = h[0] | (unsigned)h[1] << 8;
        if (err != ESP_OK || w->failed_after) return MUSE_LCD_REPORT_FAILED;
        if (len == 0 || len == 14) return MUSE_LCD_REPORT_SAME;
        if (len < 7 || len >= 7 + 10 * CONFIG_ESP_LCD_TOUCH_MAX_POINTS) return MUSE_LCD_REPORT_FAILED;
        /* the report's records, as many as its byte 5 counts, must fit in its length */
        return !w->got_body || w->body_len < 6 || 7 + 10 * (unsigned)(w->body[5] & 0x1F) > len ? MUSE_LCD_REPORT_FAILED
                                                                                               : MUSE_LCD_REPORT_NEW;
    }
    if (w->cmd == -1 && w->len == 10) {   /* CST9217 */
        return err != ESP_OK || (h[5] & 0x7F) > 1 ? MUSE_LCD_REPORT_FAILED : MUSE_LCD_REPORT_NEW;
    }
    if (w->cmd == -1 && w->len == 15) {   /* CST9220 */
        if (err == ESP_OK) return MUSE_LCD_REPORT_NEW;
        return err == ESP_ERR_NOT_FINISHED && h[0] == 0xAB ? MUSE_LCD_REPORT_SAME : MUSE_LCD_REPORT_FAILED;
    }
    if (w->cmd == -1 && w->len == 4) {   /* SPD2010 */
        return err != ESP_OK || (h[1] & 0x60) ? MUSE_LCD_REPORT_FAILED : MUSE_LCD_REPORT_NEW;
    }
    if (err == ESP_OK) return MUSE_LCD_REPORT_NEW;
    return err == ESP_ERR_NOT_FINISHED ? MUSE_LCD_REPORT_SAME : MUSE_LCD_REPORT_FAILED;
}

/* One read of the panel: what it brought, and with MUSE_LCD_REPORT_NEW its points in points and count (count 0 with
 * anything else; the last report's points are the caller's to keep). Every read takes the driver's points, so what a
 * read that brought no report left there never reaches a later one: the FT5x06 driver keeps a corrupt frame's points
 * (a count of 3 to 5) and its next read with no finger returns before touching them. The panel's first read here is
 * the report its driver's own read at init took, if that one held a finger (the TT21100's driver reads a report as it
 * starts, and nothing takes its points before this): a report like any other, so the reads after it with no new
 * report keep that finger down, never a panel read up; with none, the read is made now. */
static inline muse_lcd_report_t muse_lcd_touch_fetch(esp_lcd_touch_handle_t tp, esp_lcd_touch_point_data_t *points,
                                                     uint8_t *count, uint8_t max_count)
{
    muse_lcd_report_watch_t *w = &s_muse_lcd_report;
    if (w->io != tp->io) {   /* the panel's first read: its IO's reads seen from here on */
        w->io = tp->io;
        w->rx = tp->io->rx_param;
        tp->io->rx_param = muse_lcd_report_rx;
        if (esp_lcd_touch_get_data(tp, points, count, max_count) == ESP_OK && *count) {
            return MUSE_LCD_REPORT_NEW;   /* the init read's finger */
        }
    }
    w->on = true;
    w->got = w->failed_after = w->got_body = false;
    esp_err_t err = esp_lcd_touch_read_data(tp);
    w->on = false;
    muse_lcd_report_t r = muse_lcd_report_judge(w, err);
    *count = 0;
    if (r != MUSE_LCD_REPORT_NEW) {
        esp_lcd_touch_point_data_t drop;
        uint8_t n;
        (void)esp_lcd_touch_get_data(tp, &drop, &n, 1);   /* its get_xy clears them all */
    } else if (esp_lcd_touch_get_data(tp, points, count, max_count) != ESP_OK) {
        *count = 0;
        r = MUSE_LCD_REPORT_FAILED;
    }
    return r;
}
