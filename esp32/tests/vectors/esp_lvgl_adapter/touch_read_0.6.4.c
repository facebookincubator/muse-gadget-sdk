/*
 * SPDX-FileCopyrightText: 2025 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * lvgl_touch_read() (LVGL v9 copy) from espressif/esp_lvgl_adapter 0.6.4
 * (src/input/esp_lv_adapter_input_touch.c, esp-iot-solution commit 5d75f3f0),
 * verbatim: tests/test_lvgl_adapter_touch_fix.py applies
 * cmake/esp_lvgl_adapter_fix.cmake's touch edit to it and runs the unfixed and
 * fixed copies.
 */

static void lvgl_touch_read(lv_indev_t *indev_drv, lv_indev_data_t *data)
{
    esp_lv_adapter_touch_ctx_t *touch_ctx = (esp_lv_adapter_touch_ctx_t *)lv_indev_get_driver_data(indev_drv);
    if (!touch_ctx || !touch_ctx->handle) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }

    /* Determine if we should read touch data */
    bool should_read = true;
    if (touch_ctx->with_irq) {
        /* In IRQ mode, only read if semaphore is available (signaled by ISR) */
        should_read = (xSemaphoreTake(touch_ctx->touch_sem, 0) == pdTRUE);
    }

    if (should_read) {
        esp_lcd_touch_point_data_t touch_data[MAX_TOUCH_POINTS_V9] = {0};
        uint8_t count = 0;

        esp_err_t ret;
        if (touch_ctx->cbs.custom_touch_read) {
            ret = touch_ctx->cbs.custom_touch_read(touch_ctx->handle, touch_data, &count,
                                                   MAX_TOUCH_POINTS_V9, touch_ctx->cbs.user_ctx);
        } else {
            esp_lcd_touch_read_data(touch_ctx->handle);
            ret = esp_lcd_touch_get_data(touch_ctx->handle, touch_data, &count, MAX_TOUCH_POINTS_V9);
        }

#if LV_USE_GESTURE_RECOGNITION
        if (ret == ESP_OK) {
            lv_indev_touch_data_t gesture_touches[MAX_TOUCH_POINTS_V9 * 2] = {0};
            uint8_t curr_hw_ids[MAX_TOUCH_POINTS_V9] = {0};
            uint8_t curr_lv_ids[MAX_TOUCH_POINTS_V9] = {0};
            lv_point_t curr_points[MAX_TOUCH_POINTS_V9] = {0};
            uint8_t curr_count = count > MAX_TOUCH_POINTS_V9 ? MAX_TOUCH_POINTS_V9 : count;
            uint16_t gesture_touch_count = 0;
            uint32_t ts = lv_tick_get();
            bool primary_found = false;

            for (uint8_t i = 0; i < curr_count; i++) {
                uint8_t hw_track_id = touch_data[i].track_id;
                uint8_t lv_id = resolve_lv_id(touch_ctx, hw_track_id, curr_lv_ids, i);

                curr_hw_ids[i] = hw_track_id;
                curr_lv_ids[i] = lv_id;
                curr_points[i].x = (lv_coord_t)(touch_ctx->scale.x * touch_data[i].x);
                curr_points[i].y = (lv_coord_t)(touch_ctx->scale.y * touch_data[i].y);

                gesture_touches[gesture_touch_count].id = lv_id;
                gesture_touches[gesture_touch_count].point = curr_points[i];
                gesture_touches[gesture_touch_count].state = LV_INDEV_STATE_PRESSED;
                gesture_touches[gesture_touch_count].timestamp = ts;
                gesture_touch_count++;

                if (touch_ctx->primary_valid && touch_ctx->primary_hw_track_id == hw_track_id) {
                    touch_ctx->last_point = curr_points[i];
                    primary_found = true;
                }
            }

            append_released_touches(touch_ctx, curr_hw_ids, curr_count, gesture_touches, &gesture_touch_count, ts);

            if (gesture_touch_count > 0) {
                lv_indev_gesture_recognizers_update(indev_drv, gesture_touches, gesture_touch_count);
                lv_indev_gesture_recognizers_set_data(indev_drv, data);
            }

            save_current_tracks(touch_ctx, curr_hw_ids, curr_lv_ids, curr_points, curr_count);
            update_primary_pointer(touch_ctx, curr_hw_ids, curr_points, curr_count, primary_found);
        } else {
            flush_released_touches_on_error(touch_ctx, indev_drv, data);
            reset_gesture_state(touch_ctx);
        }
#else
        /* Single-point pointer path */
        if (ret == ESP_OK && count > 0) {
            touch_ctx->last_point.x = (lv_coord_t)(touch_ctx->scale.x * touch_data[0].x);
            touch_ctx->last_point.y = (lv_coord_t)(touch_ctx->scale.y * touch_data[0].y);
            touch_ctx->last_state = LV_INDEV_STATE_PRESSED;
        } else {
            touch_ctx->last_state = LV_INDEV_STATE_RELEASED;
        }
#endif
    }

    /* Return last known state */
    data->point.x = touch_ctx->last_point.x;
    data->point.y = touch_ctx->last_point.y;
    data->state = touch_ctx->last_state;
}
