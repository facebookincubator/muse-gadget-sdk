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

#include <stddef.h>
#include <stdint.h>

#include "esp_lv_adapter.h"

#include "../muse_board_win.h"   /* muse_board_win_t (beside muse_board.h) */

/*
 * LVGL on a QSPI panel, drawn in a few tall bands in PSRAM.
 *
 * LVGL walks every widget once per band it draws, so a full screen in 4 tall
 * bands rather than 40-odd short ones is what lets a swipe keep up with the
 * finger. The SPI DMA can't read PSRAM fast enough while both cores draw, so a
 * task copies each band out a few rows at a time, into one of two internal
 * buffers while the other is on the wire. LVGL draws the next band meanwhile,
 * in the panel's byte order so nothing has to swap each one.
 */

/*
 * One task sends to the panel, on MUSE_UI_CORE, and the panel's SPI interrupt
 * has to be there too. ESP-IDF's SPI bus lock can lose a task waiting for the
 * bus if the interrupt that finishes a transfer is on the other core: the
 * interrupt decides nobody is waiting, the task starts to, and it waits
 * forever with the screen half drawn. An interrupt goes to the core of the
 * task that set it up, so set up the panel's SPI bus from a task pinned to
 * MUSE_UI_CORE.
 */

/*
 * esp_lv_adapter_register_display() with bands of `lines` rows, sent in
 * pieces of up to chunk_bytes, which the panel's SPI bus must take in one
 * transfer. Pieces are whole even numbers of rows. Takes over the panel IO's
 * color-done callback. Call it from the task that set up the bus. NULL if
 * something couldn't be set up.
 */
lv_display_t *muse_lcd_bands_register(esp_lv_adapter_display_config_t cfg, int lines, size_t chunk_bytes);

/*
 * Runs fn(arg) on the task that sends, between bands, and returns once it
 * has. Any other use of the panel or its IO once registered goes through
 * this, whichever core it's called from.
 */
void muse_lcd_bands_run(void (*fn)(void *arg), void *arg);

/*
 * The panel's tearing-effect output on `gpio` (high during vertical
 * blanking; the panel sends it once told to, DCS 35h). Each band LVGL sends
 * then goes out at a moment its write won't meet the panel's scan (usually
 * at once): no tear line where the scan would have passed the write. Logs
 * the refresh period, and how many bands it held or couldn't keep clear,
 * every 1000 bands. Call it after muse_lcd_bands_register. Frames drawn with
 * muse_lcd_bands_frame are timed the same way.
 */
void muse_lcd_bands_set_te(int gpio);

/* The GPIO ISR service, installed once whoever asks first (muse_board.c: the board's buttons, the tearing line). */
esp_err_t muse_gpio_isr_service(void);

/*
 * The scan's phase against TE as measured on the board's glass, before muse_lcd_bands_set_te: the scan starts
 * lead_us before TE's falling edge, and every band LVGL sends starts behind the scan at its own first row. `glass`
 * names it in the boot log. Not called: the scan taken to start at the edge, bands held clear as before.
 */
void muse_lcd_bands_set_te_phase(int lead_us, const char *glass);

/* Video frames and window groups written with TE on so far, and how many met the scan (a call's end line). */
void muse_lcd_bands_video_met(uint32_t *frames, uint32_t *met, uint32_t *groups, uint32_t *groups_met);

/*
 * Draws the rectangle (x1, y1)-(x2, y2) (end exclusive) without LVGL, in
 * pieces of `rows` rows (even; fewer if a piece wouldn't fit chunk_bytes):
 * fill(dst, stride, row, rows, arg) writes rows [row, row + rows) of the
 * rectangle in the panel's byte order into dst, which is 16-byte aligned,
 * stride bytes a row. Runs on the send task (fill too) and returns once the
 * last piece has gone. LVGL must be paused or have nothing to draw there.
 */
/* The panel's gap (esp_lcd_panel_set_gap), for muse_lcd_bands_frame, which
 * writes the panel's memory directly. */
void muse_lcd_bands_set_gap(int x, int y);
typedef void (*muse_lcd_fill_fn)(uint8_t *dst, int stride, int row, int rows, void *arg);
void muse_lcd_bands_frame(int x1, int y1, int x2, int y2, int rows, muse_lcd_fill_fn fill, void *arg);

/* LVGL submits bands in order, with at most one in flight. Read the ticket
 * at RENDER_READY and poll for the actual panel transfer to finish. */
uint32_t muse_lcd_bands_submitted(void);
uint32_t muse_lcd_bands_completed(void);
uint32_t muse_lcd_bands_failures(void);
/*
 * muse_board_t.draw_windows: n windows of a picture whose top left is (x0,
 * y0), each its own panel window (CASET / RASET, then its pieces as Memory
 * Write and Write Continue), the rest of the panel left as it was. Each piece
 * is as many of its window's rows as a DMA buffer holds (in fours; rows is
 * muse_board_t's and unused), filled while the one
 * before is on the wire, the mic ring and the turn dot painted on it as on a
 * frame. Timed against the scan a group of touching windows at a time (each
 * group's write held clear of the scan over its own rows; its own stats line:
 * "video window group"). Same rules as muse_lcd_bands_frame.
 */
typedef void (*muse_lcd_fill_win_fn)(uint8_t *dst, int stride, int x, int y, int w, int rows, void *arg);
void muse_lcd_bands_windows(int x0, int y0, const muse_board_win_t *win, int n, int rows, muse_lcd_fill_win_fn fill,
                            void *arg);
/* muse_board_t.panel_writes: bumped by every band LVGL sends and every muse_lcd_bands_run (frames and
 * windows included). */
uint32_t muse_lcd_bands_writes(void);

/* The send task's stack never used yet, in bytes (0: not started): muse_board_t.panel_stack_free. */
uint32_t muse_lcd_bands_stack_free(void);
