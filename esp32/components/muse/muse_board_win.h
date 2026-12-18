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

/* A window of a picture (muse_board_t.draw_windows): x, y relative to the
 * picture's top left on the panel. */
typedef struct {
    int16_t x, y, w, h;
} muse_board_win_t;

/* A display adapter gave up on a transfer it finished for LVGL (a band or piece lost, a flush wait that ran out, a
 * failed draw): what LVGL flushed may not be on the panel. Counted (muse_board.c), so the UI arms a prompt only on a
 * frame no such failure touched (muse_ui.c). Any task. */
void muse_display_fault(void);
uint32_t muse_display_faults(void);
/* A board whose panel scans a frame buffer continuously (a direct RGB panel, or a slow GRAM panel): a count of the
 * frames it has scanned since boot (one per VSYNC or tearing-effect pulse), read off the board's own interrupt. With
 * it set, the UI arms a prompt only once two scans have passed since the frame that shows it was in the buffer, so a
 * whole scan carried it (muse_ui.c).
 * muse_display_scans: false when no board set one. Once, from display_start. */
void muse_display_set_scans(uint32_t (*scans)(void));
bool muse_display_scans(uint32_t *scans);
