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

/* A Muse LCD board using the device names from ESP Board Manager's boards. */
#include "muse_bmgr.h"

#include "esp_board_manager.h"
#include "esp_check.h"
#if CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT
#include "dev_display_lcd.h"
#endif

static const char *TAG = "board";
static muse_gpio_button_t s_boot;
static bool s_has_boot;
static muse_board_t s_board;

static unsigned poll_buttons(void)
{
    return s_has_boot ? muse_gpio_button_poll(&s_boot) : 0;
}

static esp_err_t init(void)
{
    ESP_RETURN_ON_ERROR(muse_bmgr_init(), TAG, "BMGR init");
#if CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT
    void *config = NULL;
    ESP_RETURN_ON_ERROR(esp_board_manager_get_device_config("display_lcd", &config), TAG, "LCD config");
    const dev_display_lcd_config_t *lcd = config;
    s_board.width = lcd->lcd_width;
    s_board.height = lcd->lcd_height;
#else
    ESP_LOGE(TAG, "Muse requires a display_lcd device");
    return ESP_ERR_NOT_SUPPORTED;
#endif
    s_board.touch = muse_bmgr_get_device("lcd_touch") != NULL;
    s_board.touch_talk = s_board.touch;
    (void)muse_bmgr_backlight_init();
    if (muse_bmgr_get_device("audio_dac") && muse_bmgr_get_device("audio_adc")) {
        s_board.audio_init = muse_bmgr_audio_init;
    }
    bool active_high;
    /* Some boards leave BOOT uninitialized because the display uses its pin. */
    gpio_num_t boot = muse_bmgr_get_device("boot_button") ? muse_bmgr_boot_pin(&active_high) : GPIO_NUM_NC;
    if (boot != GPIO_NUM_NC) {
        esp_err_t err = active_high ? muse_gpio_button_init_high(&s_boot, boot) : muse_gpio_button_init(&s_boot, boot);
        ESP_RETURN_ON_ERROR(err, TAG, "BOOT button");
        s_has_boot = true;
        s_board.talk_button = "boot";
    } else if (s_board.touch) {
        s_board.talk_button = "screen microphone";
    }
    return ESP_OK;
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    const muse_bmgr_display_opts_t opts = { .buffer_height = 10, .stack_size = 10240 };
    lv_display_t *disp;
    return muse_bmgr_display_start(&opts, &disp, touch) == ESP_OK ? disp : NULL;
}

static muse_board_t s_board = {
    .name = CONFIG_ESP_BOARD_NAME,
    .frame_ms = 40,
    .talk_hint = { LV_ALIGN_TOP_LEFT, 8, 8 },
    .init = init,
    .display_start = display_start,
    .display_lock = muse_bmgr_display_lock,
    .display_unlock = muse_bmgr_display_unlock,
    .set_brightness = muse_bmgr_set_brightness,
    .panel_sleep = muse_bmgr_panel_sleep,
    .poll_buttons = poll_buttons,
    .mic_slot = -1,
    .i2s_ready_at_init = true,
};

const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
