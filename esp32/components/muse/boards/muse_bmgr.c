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

#include "muse_bmgr.h"

#include <string.h>
#include "esp_board_manager.h"
#include "esp_check.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lv_adapter.h"
#include "muse_mem.h"

#if CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT
#include "dev_audio_codec.h"
#endif
#if CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT
#include "dev_display_lcd.h"
#endif
#if CONFIG_ESP_BOARD_DEV_LCD_TOUCH_SUPPORT
#include "dev_lcd_touch.h"
#endif
#if CONFIG_ESP_BOARD_PERIPH_LEDC_SUPPORT
#include "periph_ledc.h"
#if CONFIG_ESP_BOARD_DEV_LEDC_CTRL_SUPPORT
#include "dev_ledc_ctrl.h"
#endif
#endif
#if CONFIG_ESP_BOARD_DEV_BUTTON_SUPPORT && CONFIG_ESP_BOARD_PERIPH_GPIO_SUPPORT
#include "dev_button.h"
#include "periph_gpio.h"
#endif

static const char *TAG = "muse_bmgr";
static esp_lcd_panel_handle_t s_panel;
#if CONFIG_ESP_BOARD_PERIPH_LEDC_SUPPORT
static const periph_ledc_handle_t *s_backlight;
static unsigned s_max_duty;
#endif

esp_err_t muse_bmgr_init(void)
{
    return esp_board_manager_init();
}

void *muse_bmgr_get_device(const char *name)
{
    void *handle = NULL;
    if (esp_board_manager_check_name(name)) {
        esp_board_manager_get_device_handle(name, &handle);
    }
    return handle;
}

#if CONFIG_ESP_BOARD_PERIPH_LEDC_SUPPORT
static void *get_periph(const char *name)
{
    void *handle = NULL;
    if (esp_board_manager_check_name(name)) {
        esp_board_manager_get_periph_handle(name, &handle);
    }
    return handle;
}
#endif

#if CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT
static lv_indev_t *register_touch(lv_display_t *disp)
{
#if CONFIG_ESP_BOARD_DEV_LCD_TOUCH_SUPPORT
    const dev_lcd_touch_handles_t *touch = muse_bmgr_get_device("lcd_touch");
    if (touch) {
        const esp_lv_adapter_touch_config_t cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, touch->touch_handle);
        return esp_lv_adapter_register_touch(&cfg);
    }
#else
    (void)disp;
#endif
    return NULL;
}

static esp_err_t draw_spi_le(lv_display_t *disp, esp_lcd_panel_handle_t panel, int x1, int y1,
                             int x2, int y2, const void *pixels, void *ctx)
{
    (void)disp;
    (void)ctx;
    /* The adapter already swapped its writable RGB565 buffer for SPI.
     * Swap it back for a controller configured to accept little endian. */
    lv_draw_sw_rgb565_swap((void *)pixels, (x2 - x1) * (y2 - y1));
    return esp_lcd_panel_draw_bitmap(panel, x1, y1, x2, y2, pixels);
}
#endif

esp_err_t muse_bmgr_display_start(const muse_bmgr_display_opts_t *opts,
                                 lv_display_t **disp, lv_indev_t **touch)
{
    *disp = NULL;
    *touch = NULL;
#if CONFIG_ESP_BOARD_DEV_DISPLAY_LCD_SUPPORT
    const dev_display_lcd_handles_t *lcd = muse_bmgr_get_device("display_lcd");
    void *config = NULL;
    ESP_RETURN_ON_FALSE(lcd, ESP_ERR_NOT_FOUND, TAG, "display_lcd unavailable");
    ESP_RETURN_ON_ERROR(esp_board_manager_get_device_config("display_lcd", &config), TAG, "LCD config");
    const dev_display_lcd_config_t *lcd_cfg = config;
    esp_lv_adapter_panel_interface_t interface = ESP_LV_ADAPTER_PANEL_IF_OTHER;
    if (strcmp(lcd_cfg->sub_type, ESP_BOARD_DEVICE_LCD_SUB_TYPE_DSI) == 0) {
        interface = ESP_LV_ADAPTER_PANEL_IF_MIPI_DSI;
    } else if (strcmp(lcd_cfg->sub_type, ESP_BOARD_DEVICE_LCD_SUB_TYPE_RGB) == 0 ||
               strcmp(lcd_cfg->sub_type, ESP_BOARD_DEVICE_LCD_SUB_TYPE_RGB_3WIRE_SPI) == 0) {
        interface = ESP_LV_ADAPTER_PANEL_IF_RGB;
    }

    esp_lv_adapter_config_t adapter = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter.task_core_id = MUSE_UI_CORE;
    adapter.task_priority = MUSE_UI_PRIORITY;
    if (opts->stack_size) {
        adapter.task_stack_size = opts->stack_size;
    }
    adapter.stack_in_psram = false;
    ESP_RETURN_ON_ERROR(esp_lv_adapter_init(&adapter), TAG, "LVGL init");

    const esp_lv_adapter_display_config_t cfg = {
        .panel = lcd->panel_handle,
        .panel_io = lcd->io_handle,
        .profile = {
            .interface = interface,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = lcd_cfg->lcd_width,
            .ver_res = lcd_cfg->lcd_height,
            .buffer_height = opts->buffer_height,
            .require_double_buffer = true,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *display = esp_lv_adapter_register_display(&cfg);
    esp_err_t err = ESP_ERR_NO_MEM;
    if (display) {
        err = ESP_OK;
        if (interface == ESP_LV_ADAPTER_PANEL_IF_OTHER &&
            lcd_cfg->frame_format == DEV_DISPLAY_LCD_FRAME_FORMAT_RGB565_LE) {
            const esp_lv_adapter_draw_bitmap_callbacks_t callbacks = { .custom_draw_bitmap = draw_spi_le };
            err = esp_lv_adapter_set_draw_bitmap_callbacks(display, &callbacks, NULL);
        }
        if (err == ESP_OK) {
            *touch = register_touch(display);
            err = esp_lv_adapter_start();
        }
    }
    if (err != ESP_OK) {
        esp_lv_adapter_deinit();
        *touch = NULL;
        return err;
    }
    s_panel = lcd->panel_handle;
    *disp = display;
    return ESP_OK;
#else
    (void)opts;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

bool muse_bmgr_display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

void muse_bmgr_display_unlock(void)
{
    esp_lv_adapter_unlock();
}

void muse_bmgr_panel_sleep(bool sleep)
{
    if (s_panel) {
        esp_lcd_panel_disp_sleep(s_panel, sleep);
    }
}

esp_err_t muse_bmgr_backlight_init(void)
{
#if CONFIG_ESP_BOARD_PERIPH_LEDC_SUPPORT
    const char *name = "ledc_backlight";
    void *config = NULL;
#if CONFIG_ESP_BOARD_DEV_LEDC_CTRL_SUPPORT
    if (esp_board_manager_check_name("lcd_brightness") &&
        esp_board_manager_get_device_config("lcd_brightness", &config) == ESP_OK) {
        const dev_ledc_ctrl_config_t *device = config;
        name = device->ledc_name;
    }
#endif
    s_backlight = get_periph(name);
    if (s_backlight && esp_board_manager_get_periph_config(name, &config) == ESP_OK) {
        const periph_ledc_config_t *ledc = config;
        s_max_duty = (1U << ledc->duty_resolution) - 1;
        return ESP_OK;
    }
    s_backlight = NULL;
#endif
    return ESP_ERR_NOT_FOUND;
}

static esp_err_t backlight_set(int pct)
{
#if CONFIG_ESP_BOARD_PERIPH_LEDC_SUPPORT
    if (s_backlight) {
        unsigned duty = s_max_duty * (pct < 0 ? 0 : pct > 100 ? 100 : pct) / 100U;
        ledc_mode_t mode = s_backlight->speed_mode;
        ledc_channel_t channel = s_backlight->channel;
        ESP_RETURN_ON_ERROR(ledc_set_duty(mode, channel, duty), TAG, "backlight duty");
        return ledc_update_duty(mode, channel);
    }
#else
    (void)pct;
#endif
    return ESP_ERR_NOT_FOUND;
}

void muse_bmgr_set_brightness(int pct)
{
    (void)backlight_set(pct);
}

esp_err_t muse_bmgr_audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
#if CONFIG_ESP_BOARD_DEV_AUDIO_CODEC_SUPPORT
    if (spk) {
        const dev_audio_codec_handles_t *dac = muse_bmgr_get_device("audio_dac");
        *spk = dac ? dac->codec_dev : NULL;
    }
    if (mic) {
        const dev_audio_codec_handles_t *adc = muse_bmgr_get_device("audio_adc");
        *mic = adc ? adc->codec_dev : NULL;
    }
    if ((!spk || *spk) && (!mic || *mic)) {
        return ESP_OK;
    }
#else
    if (spk) *spk = NULL;
    if (mic) *mic = NULL;
#endif
    return ESP_ERR_NOT_FOUND;
}

gpio_num_t muse_bmgr_boot_pin(bool *active_high)
{
#if CONFIG_ESP_BOARD_DEV_BUTTON_SUPPORT && CONFIG_ESP_BOARD_PERIPH_GPIO_SUPPORT
    void *config = NULL;
    if (esp_board_manager_check_name("boot_button") &&
        esp_board_manager_get_device_config("boot_button", &config) == ESP_OK) {
        const dev_button_config_t *button = config;
        if (strcmp(button->sub_type, "gpio") == 0 &&
            esp_board_manager_get_periph_config(button->sub_cfg.gpio.gpio_name, &config) == ESP_OK) {
            const periph_gpio_config_t *gpio = config;
            *active_high = button->sub_cfg.gpio.active_level != 0;
            if (gpio->gpio_config.pin_bit_mask) {
                return __builtin_ctzll(gpio->gpio_config.pin_bit_mask);
            }
        }
    }
#else
    (void)active_high;
#endif
    return GPIO_NUM_NC;
}
