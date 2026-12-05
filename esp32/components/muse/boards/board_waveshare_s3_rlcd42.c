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

/*
 * Waveshare ESP32-S3-Touch-LCD-1.85B: ESP32-S3R8 (16 MB flash, 8 MB octal
 * PSRAM), round 1.85" 360 px ST77916 LCD on QSPI with CST816S touch, ES8311
 * speaker codec (amp enable on GPIO9) and ES7210 dual mic. BOOT (GPIO0) is
 * the only readable user button. BQ27220 reports battery percent/voltage;
 * power-off is deep sleep until BOOT.
 *
 * Pins, the panel's two init sequences (waveshare_s3_185b_init.h) and the
 * codec setup are from Waveshare's Apache-2.0 BSP for the board. Reference:
 * https://github.com/waveshareteam/ESP32-S3-Touch-LCD-1.85B/tree/7232af4c501c64d34215b73e1d8319376dfd9c19/examples/esp-idf/05_bq27220/components/esp32_s3_touch_lcd_1_85B
 * The panel tables originated in its earlier ESP-IDF-V5.5.3 BSP. This port
 * uses the registry ST77916/CST816S drivers and IDF's master I2C API directly.
 */
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_lcd_io_spi.h"
#include "esp_lcd_panel_io.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "muse_audio.h"
#include "muse_board.h"
#include "muse_mem.h"

#define LCD_HOST SPI2_HOST
#define LCD_PIN_SCLK 11
#define LCD_PIN_MOSI 12
#define LCD_PIN_CS 40
#define LCD_PIN_DC 5
#define LCD_PIN_RST 41
#define LCD_PCLK_HZ (24 * 1000 * 1000)
#define LCD_H_RES 400
#define LCD_V_RES 300
#define LCD_FB_SIZE (LCD_H_RES * LCD_V_RES / 8)
#define DRAW_ROWS 24
#define PA_GPIO 46
#define I2S_MCLK 16
#define I2S_BCLK 9
#define I2S_WS 45
#define I2S_DOUT 8
#define I2S_DIN 10

static const char *TAG = "rlcd42";
static esp_lcd_panel_io_handle_t s_io;
static uint8_t *s_fb;
static i2c_master_bus_handle_t s_i2c;
static muse_gpio_button_t s_boot;
static SemaphoreHandle_t s_lv_lock;
static SemaphoreHandle_t s_started;
static lv_display_t *s_display;

typedef struct {
    uint8_t cmd, len;
    uint16_t delay_ms;
    uint8_t data[10];
} st7305_cmd_t;

/* ST7305 landscape sequence and packed pixel layout from the Boeing board port. */
static const st7305_cmd_t s_st7305_init[] = {
    {0xD6, 2, 0,   {0x17, 0x02}},
    {0xD1, 1, 0,   {0x01}},
    {0xC0, 2, 0,   {0x11, 0x04}},
    {0xC1, 4, 0,   {0x69, 0x69, 0x69, 0x69}},
    {0xC2, 4, 0,   {0x19, 0x19, 0x19, 0x19}},
    {0xC4, 4, 0,   {0x4B, 0x4B, 0x4B, 0x4B}},
    {0xC5, 4, 0,   {0x19, 0x19, 0x19, 0x19}},
    {0xD8, 2, 0,   {0x80, 0xE9}},
    {0xB2, 1, 0,   {0x02}},
    {0xB3, 10, 0,  {0xE5, 0xF6, 0x05, 0x46, 0x77, 0x77, 0x77, 0x77, 0x76, 0x45}},
    {0xB4, 8, 0,   {0x05, 0x46, 0x77, 0x77, 0x77, 0x77, 0x76, 0x45}},
    {0x62, 3, 0,   {0x32, 0x03, 0x1F}},
    {0xB7, 1, 0,   {0x13}},
    {0xB0, 1, 0,   {0x64}},  // 100 * 3 = 300 gate lines
    {0x11, 0, 200, {0}},     // sleep out
    {0xC9, 1, 0,   {0x00}},
    {0x36, 1, 0,   {0x48}},  // MX=1, DO=1: landscape
    {0x3A, 1, 0,   {0x11}},  // 1-bit monochrome
    {0xB9, 1, 0,   {0x20}},  // mono gamma
    {0xB8, 1, 0,   {0x29}},
    {0x21, 0, 0,   {0}},     // inversion on
    {0x2A, 2, 0,   {0x12, 0x2A}},
    {0x2B, 2, 0,   {0x00, 0xC7}},
    {0x35, 1, 0,   {0x00}},
    {0xD0, 1, 0,   {0xFF}},
};

static esp_err_t panel_init(void) {
    gpio_config_t rst_cfg = {
        .pin_bit_mask = 1ULL << LCD_PIN_RST,
        .mode = GPIO_MODE_OUTPUT,
    };
    esp_err_t err = gpio_config(&rst_cfg);
    if (err == ESP_OK) {
        gpio_set_level(LCD_PIN_RST, 1);
        vTaskDelay(pdMS_TO_TICKS(50));
        gpio_set_level(LCD_PIN_RST, 0);
        vTaskDelay(pdMS_TO_TICKS(20));
        gpio_set_level(LCD_PIN_RST, 1);
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    spi_bus_config_t bus_cfg = {
        .sclk_io_num = LCD_PIN_SCLK,
        .mosi_io_num = LCD_PIN_MOSI,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_FB_SIZE,
    };
    if (err == ESP_OK) err = spi_bus_initialize(LCD_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = LCD_PIN_CS,
        .dc_gpio_num = LCD_PIN_DC,
        .spi_mode = 0,
        .pclk_hz = LCD_PCLK_HZ,
        .trans_queue_depth = 4,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    if (err == ESP_OK) {
        err = esp_lcd_new_panel_io_spi(LCD_HOST, &io_cfg, &s_io);
    }
    for (size_t i = 0; err == ESP_OK && i < sizeof(s_st7305_init) / sizeof(s_st7305_init[0]); i++) {
        const st7305_cmd_t *c = &s_st7305_init[i];
        err = esp_lcd_panel_io_tx_param(s_io, c->cmd, c->data, c->len);
        if (err == ESP_OK && c->delay_ms) vTaskDelay(pdMS_TO_TICKS(c->delay_ms));
    }
    if (err != ESP_OK) return err;
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, 0x38, NULL, 0), TAG, "mono mode");
    return esp_lcd_panel_io_tx_param(s_io, 0x29, NULL, 0);
}

static const uint8_t s_bayer[64] = {
     0, 32,  8, 40,  2, 34, 10, 42,
    48, 16, 56, 24, 50, 18, 58, 26,
    12, 44,  4, 36, 14, 46,  6, 38,
    60, 28, 52, 20, 62, 30, 54, 22,
     3, 35, 11, 43,  1, 33,  9, 41,
    51, 19, 59, 27, 49, 17, 57, 25,
    15, 47,  7, 39, 13, 45,  5, 37,
    63, 31, 55, 23, 61, 29, 53, 21,
};

static void rlcd_set_pixel(int x, int y, uint16_t px) {
    if (x < 0 || x >= LCD_H_RES || y < 0 || y >= LCD_V_RES) return;
    int r = (px >> 11) & 0x1F, g = (px >> 5) & 0x3F, b = px & 0x1F;
    int lum = (r * 255 / 31) * 299 / 1000 + (g * 255 / 63) * 587 / 1000 +
              (b * 255 / 31) * 114 / 1000;
    bool black = lum < s_bayer[(y & 7) * 8 + (x & 7)] * 4 + 2;
    int inv_y = LCD_V_RES - 1 - y;
    int idx = (x >> 1) * (LCD_V_RES >> 2) + (inv_y >> 2);
    uint8_t bit = (uint8_t)(1 << (7 - (((inv_y & 3) << 1) | (x & 1))));
    if (black) s_fb[idx] &= (uint8_t)~bit;
    else s_fb[idx] |= bit;
}

static void flush(lv_display_t *disp, const lv_area_t *area, uint8_t *data)
{
    const uint16_t *pixels = (const uint16_t *)data;
    const uint32_t stride = lv_draw_buf_width_to_stride(lv_area_get_width(area),
                                                        LV_COLOR_FORMAT_RGB565) / sizeof(*pixels);
    for (int y = area->y1; y <= area->y2; ++y) {
        for (int x = area->x1; x <= area->x2; ++x) {
            rlcd_set_pixel(x, y, pixels[x - area->x1]);
        }
        pixels += stride;
    }
    /* The panel needs a full packed frame. Send once per LVGL refresh, after
     * all dirty strips are merged. tx_param is synchronous. */
    if (lv_display_flush_is_last(disp)) {
        esp_err_t err = esp_lcd_panel_io_tx_param(s_io, 0x2A, (const uint8_t[]){0x12, 0x2A}, 2);
        if (err == ESP_OK) err = esp_lcd_panel_io_tx_param(s_io, 0x2B, (const uint8_t[]){0, 0xC7}, 2);
        if (err == ESP_OK) err = esp_lcd_panel_io_tx_param(s_io, 0x2C, s_fb, LCD_FB_SIZE);
        if (err != ESP_OK) ESP_LOGW(TAG, "flush: %s", esp_err_to_name(err));
    }
    lv_display_flush_ready(disp);
}

static uint32_t tick_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static esp_err_t start_panel(void)
{
    s_fb = heap_caps_malloc(LCD_FB_SIZE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    const uint32_t draw_size = LCD_H_RES * DRAW_ROWS * sizeof(uint16_t);
    void *draw = heap_caps_malloc(draw_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(s_fb && draw, ESP_ERR_NO_MEM, TAG, "display buffers");
    memset(s_fb, 0xFF, LCD_FB_SIZE);
    ESP_RETURN_ON_ERROR(panel_init(), TAG, "panel init");
    lv_init();
    lv_tick_set_cb(tick_ms);
    s_display = lv_display_create(LCD_H_RES, LCD_V_RES);
    ESP_RETURN_ON_FALSE(s_display, ESP_ERR_NO_MEM, TAG, "LVGL display");
    lv_display_set_color_format(s_display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(s_display, draw, NULL, draw_size, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_display, flush);
    ESP_LOGI(TAG, "ST7305 400x300 LVGL display ready");
    return ESP_OK;
}

static void lvgl_task(void *arg)
{
    (void)arg;
    const esp_err_t err = start_panel();
    xSemaphoreGive(s_started);
    if (err != ESP_OK) {
        vTaskDelete(NULL);
        return;
    }
    for (;;) {
        xSemaphoreTakeRecursive(s_lv_lock, portMAX_DELAY);
        uint32_t ms = lv_timer_handler();
        xSemaphoreGiveRecursive(s_lv_lock);
        ms = ms < 5 ? 5 : ms > 50 ? 50 : ms;
        vTaskDelay(pdMS_TO_TICKS(ms) ? pdMS_TO_TICKS(ms) : 1);
    }
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    *touch = NULL;
    s_lv_lock = xSemaphoreCreateRecursiveMutex();
    s_started = xSemaphoreCreateBinary();
    if (!s_lv_lock || !s_started ||
        xTaskCreatePinnedToCoreWithCaps(lvgl_task, "lvgl", 8192, NULL, MUSE_UI_PRIORITY,
                                        NULL, MUSE_UI_CORE, MUSE_BIG_CAPS) != pdPASS) {
        return NULL;
    }
    xSemaphoreTake(s_started, portMAX_DELAY);
    return s_display;
}

static bool display_lock(int timeout_ms)
{
    return xSemaphoreTakeRecursive(s_lv_lock, timeout_ms < 0 ? portMAX_DELAY :
                                   pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

static void display_unlock(void)
{
    xSemaphoreGiveRecursive(s_lv_lock);
}

static esp_err_t init(void)
{
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_boot, GPIO_NUM_0), TAG, "BOOT button");
    s_boot.pressed = gpio_get_level(GPIO_NUM_0) == 0;
    const i2c_master_bus_config_t bus = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = 13,
        .scl_io_num = 14,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    return i2c_new_master_bus(&bus, &s_i2c);
}

/* ES8311 plays and ES7210 records, over one duplex I2S bus clocked from MCLK. */
static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    i2s_chan_handle_t tx, rx;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &tx, &rx), TAG, "i2s channel");
    const i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_MCLK,
            .bclk = I2S_BCLK,
            .ws = I2S_WS,
            .dout = I2S_DOUT,
            .din = I2S_DIN,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx, &std_cfg), TAG, "i2s tx");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(rx, &std_cfg), TAG, "i2s rx");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), TAG, "i2s tx on");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(rx), TAG, "i2s rx on");

    audio_codec_i2s_cfg_t i2s_cfg = { .port = I2S_NUM_0, .rx_handle = rx, .tx_handle = tx };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);
    audio_codec_i2c_cfg_t spk_i2c = { .port = I2C_NUM_0, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = s_i2c };
    audio_codec_i2c_cfg_t mic_i2c = { .port = I2C_NUM_0, .addr = ES7210_CODEC_DEFAULT_ADDR, .bus_handle = s_i2c };
    const audio_codec_ctrl_if_t *spk_ctrl = audio_codec_new_i2c_ctrl(&spk_i2c);
    const audio_codec_ctrl_if_t *mic_ctrl = audio_codec_new_i2c_ctrl(&mic_i2c);
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(data_if && spk_ctrl && mic_ctrl && gpio_if, ESP_ERR_NO_MEM, TAG, "codec interfaces");

    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = spk_ctrl,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = PA_GPIO,
        .use_mclk = true,
        .hw_gain = { .pa_voltage = 5.0, .codec_dac_voltage = 3.3 },
    };
    const audio_codec_if_t *es8311 = es8311_codec_new(&es8311_cfg);
    ESP_RETURN_ON_FALSE(es8311, ESP_FAIL, TAG, "ES8311 not responding");
    es7210_codec_cfg_t es7210_cfg = {
        .ctrl_if = mic_ctrl,
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC3,
    };
    const audio_codec_if_t *es7210 = es7210_codec_new(&es7210_cfg);
    ESP_RETURN_ON_FALSE(es7210, ESP_FAIL, TAG, "ES7210 not responding");

    esp_codec_dev_cfg_t out_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_OUT, .codec_if = es8311, .data_if = data_if };
    esp_codec_dev_cfg_t in_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_IN, .codec_if = es7210, .data_if = data_if };
    *spk = esp_codec_dev_new(&out_cfg);
    *mic = esp_codec_dev_new(&in_cfg);
    return *spk && *mic ? ESP_OK : ESP_FAIL;
}

/* The reflective panel has no backlight to dim. */
static void set_brightness(int pct)
{
    (void)pct;
}

static unsigned poll_buttons(void)
{
    return muse_gpio_button_poll(&s_boot);
}

static const muse_board_t s_board = {
    .name = "Waveshare ESP32-S3-RLCD-4.2",
    .width = LCD_H_RES,
    .height = LCD_V_RES,
    .diagonal_in = 4.2f,
    .talk_button = "boot",
    .talk_hint = { LV_ALIGN_BOTTOM_MID, 0, -8 },
    .frame_ms = 50,
    .init = init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = display_unlock,
    .set_brightness = set_brightness,
    .audio_init = audio_init,
    .mic_slot = 0,
    .poll_buttons = poll_buttons,
};

const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
