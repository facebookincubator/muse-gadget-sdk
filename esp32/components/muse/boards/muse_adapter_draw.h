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

#include "esp_lcd_panel_ops.h"
#include "esp_lv_adapter.h"
#include "muse_board_win.h"

/* esp_lv_adapter's own draw of a flushed area, with a failed draw counted as a display fault: the adapter then tells
 * LVGL the flush is done, though it isn't on the panel, so a prompt in it doesn't arm (muse_display_fault). Register
 * it with esp_lv_adapter_set_draw_bitmap_callbacks() before esp_lv_adapter_start(). */
static inline esp_err_t muse_adapter_draw_bitmap(lv_display_t *disp, esp_lcd_panel_handle_t panel, int x_start,
                                                 int y_start, int x_end, int y_end, const void *color_map, void *ctx)
{
    (void)disp;
    (void)ctx;
    esp_err_t err = esp_lcd_panel_draw_bitmap(panel, x_start, y_start, x_end, y_end, color_map);
    if (err != ESP_OK) {
        muse_display_fault();
    }
    return err;
}
