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
 * LilyGO T-Embed CC1101: ESP32-S3 with 16 MB flash, 8 MB octal PSRAM,
 * 1.9" 170x320 ST7789V IPS LCD (used in 320x170 landscape, no touch),
 * rotary encoder with click button (BOOT/GPIO0), side user button (GPIO6),
 * PDM microphone and MAX98357A I2S speaker.
 *
 * Pins and panel setup follow Xinyuan-LilyGO/T-Embed-CC1101:
 *   docs/pinmap_cn.md
 *   lib/TFT_eSPI/User_Setups/Setup214_LilyGo_T_Embed_PN532.h
 *   examples/test_mic_speaker/test_mic_speaker.ino
 *   examples/encode_test/encode_test.ino
 */
#include <stdatomic.h>

#include "driver/gpio.h"
#include "driver/i2s_pdm.h"
#include "driver/i2s_std.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "muse_adapter_draw.h"
#include "muse_audio.h"
#include "muse_board.h"
#include "muse_press_order.h"   /* muse_input_press_seen_for() */
#include "muse_mem.h"

static const char *TAG = "board";

/* Switched 3.3 V rail enable (powers peripherals on VCC3V3). */
#define PWR_EN_GPIO GPIO_NUM_15

/* Shared SPI2 bus: LCD, microSD, CC1101. */
#define LCD_HOST SPI2_HOST
#define LCD_SCK GPIO_NUM_11
#define LCD_MOSI GPIO_NUM_9
#define LCD_MISO GPIO_NUM_10
#define LCD_CS GPIO_NUM_41
#define LCD_DC GPIO_NUM_16
#define LCD_RST GPIO_NUM_NC
#define LCD_BL GPIO_NUM_21
#define SD_CS_GPIO GPIO_NUM_13
#define CC1101_CS_GPIO GPIO_NUM_12

#define LCD_W 320
#define LCD_H 170
#define DRAW_BUF_LINES 10 /* 12.8 KB double-buffered in internal DMA RAM */

/* Controls: rotary encoder (A/B + click/BOOT) and side user button. */
#define ENC_A_GPIO GPIO_NUM_4
#define ENC_B_GPIO GPIO_NUM_5
#define TALK_GPIO GPIO_NUM_0
#define AUX_GPIO GPIO_NUM_6

/* Audio: MAX98357A I2S speaker on I2S1, PDM microphone on I2S0. */
#define SPK_BCLK_GPIO GPIO_NUM_46
#define SPK_WS_GPIO GPIO_NUM_40
#define SPK_DOUT_GPIO GPIO_NUM_7
#define MIC_CLK_GPIO GPIO_NUM_39
#define MIC_DATA_GPIO GPIO_NUM_42

static esp_lcd_panel_handle_t s_panel;
static i2s_chan_handle_t s_mic_rx;
static muse_gpio_button_t s_talk, s_aux;

/* Quadrature decoder for the rotary encoder: 2 transitions per detent, as
 * LilyGO's factory firmware and encoder example count them. */
static uint8_t s_enc_state;
static int8_t s_enc_quarter;
static atomic_int s_enc_steps;

static void IRAM_ATTR encoder_isr(void *arg)
{
    (void)arg;
    static const int8_t table[16] = {
         0, -1,  1,  0,
         1,  0,  0, -1,
        -1,  0,  0,  1,
         0,  1, -1,  0,
    };
    uint8_t cur = ((uint8_t)gpio_get_level(ENC_A_GPIO) << 1) |
                   (uint8_t)gpio_get_level(ENC_B_GPIO);
    int8_t delta = table[(s_enc_state << 2) | cur];
    s_enc_state = cur;
    if (delta == 0) {
        return;
    }
    s_enc_quarter += delta;
    if (s_enc_quarter >= 2) {
        s_enc_quarter = 0;
        atomic_fetch_add_explicit(&s_enc_steps, 1, memory_order_relaxed);
    } else if (s_enc_quarter <= -2) {
        s_enc_quarter = 0;
        atomic_fetch_sub_explicit(&s_enc_steps, 1, memory_order_relaxed);
    }
}

static esp_err_t init_encoder(void)
{
    const gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << ENC_A_GPIO) | (1ULL << ENC_B_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "encoder gpio");
    s_enc_state = ((uint8_t)gpio_get_level(ENC_A_GPIO) << 1) |
                   (uint8_t)gpio_get_level(ENC_B_GPIO);
    s_enc_quarter = 0;
    atomic_store_explicit(&s_enc_steps, 0, memory_order_relaxed);

    /* muse_gpio_button_init() has installed the GPIO ISR service. */
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(ENC_A_GPIO, encoder_isr, NULL), TAG, "enc A isr");
    return gpio_isr_handler_add(ENC_B_GPIO, encoder_isr, NULL);
}

static esp_err_t init(void)
{
    /* Enable the switched 3.3 V rail and deselect all shared SPI devices. */
    const gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << PWR_EN_GPIO) | (1ULL << LCD_CS) |
                        (1ULL << SD_CS_GPIO) | (1ULL << CC1101_CS_GPIO),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&out_cfg), TAG, "power/cs gpio");
    gpio_set_level(PWR_EN_GPIO, 1);
    gpio_set_level(LCD_CS, 1);
    gpio_set_level(SD_CS_GPIO, 1);
    gpio_set_level(CC1101_CS_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(20));

    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_talk, TALK_GPIO), TAG, "talk button");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_aux, AUX_GPIO), TAG, "aux button");
    s_talk.pressed = gpio_get_level(TALK_GPIO) == 0;
    s_aux.pressed = gpio_get_level(AUX_GPIO) == 0;

    return init_encoder();
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    *touch = NULL;

    /* AW9364 backlight driver on GPIO21: keep off until panel is initialized. */
    const gpio_config_t bl_cfg = {
        .pin_bit_mask = 1ULL << LCD_BL,
        .mode = GPIO_MODE_OUTPUT,
    };
    if (gpio_config(&bl_cfg) != ESP_OK) {
        return NULL;
    }
    gpio_set_level(LCD_BL, 0);

    const spi_bus_config_t bus = {
        .sclk_io_num = LCD_SCK,
        .mosi_io_num = LCD_MOSI,
        .miso_io_num = LCD_MISO,
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = LCD_W * DRAW_BUF_LINES * 2,
    };
    if (spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
        ESP_LOGE(TAG, "spi bus");
        return NULL;
    }

    esp_lcd_panel_io_handle_t io = NULL;
    const esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = LCD_CS,
        .dc_gpio_num = LCD_DC,
        .spi_mode = 0,
        .pclk_hz = 40 * 1000 * 1000,
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    if (esp_lcd_new_panel_io_spi(LCD_HOST, &io_cfg, &io) != ESP_OK) {
        ESP_LOGE(TAG, "panel io");
        return NULL;
    }

    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    if (esp_lcd_new_panel_st7789(io, &panel_cfg, &s_panel) != ESP_OK) {
        ESP_LOGE(TAG, "st7789");
        return NULL;
    }

    /* Landscape orientation matching TFT_eSPI rotation 3 on 170x320 ST7789V. */
    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);
    esp_lcd_panel_invert_color(s_panel, true);
    esp_lcd_panel_swap_xy(s_panel, true);
    esp_lcd_panel_mirror(s_panel, false, true);
    esp_lcd_panel_set_gap(s_panel, 0, 35);
    esp_lcd_panel_disp_on_off(s_panel, true);

    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.task_core_id = MUSE_UI_CORE;
    adapter_cfg.task_priority = MUSE_UI_PRIORITY;
    if (esp_lv_adapter_init(&adapter_cfg) != ESP_OK) {
        return NULL;
    }
    const esp_lv_adapter_display_config_t disp_cfg = {
        .panel = s_panel,
        .panel_io = io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = LCD_W,
            .ver_res = LCD_H,
            .buffer_height = DRAW_BUF_LINES,
            .use_psram = false,
            .require_double_buffer = true,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *disp = esp_lv_adapter_register_display(&disp_cfg);
    const esp_lv_adapter_draw_bitmap_callbacks_t draw = { .custom_draw_bitmap = muse_adapter_draw_bitmap };
    if (!disp || esp_lv_adapter_set_draw_bitmap_callbacks(disp, &draw, NULL) != ESP_OK
        || esp_lv_adapter_start() != ESP_OK) {
        return NULL;
    }
    return disp;
}

static bool display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

static void set_brightness(int pct)
{
    /* AW9364 backlight: HIGH enables full brightness, LOW shuts down. */
    gpio_set_level(LCD_BL, pct > 0 ? 1 : 0);
}

static void panel_sleep(bool sleep)
{
    esp_lcd_panel_disp_sleep(s_panel, sleep);
}

static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    i2s_chan_handle_t tx = NULL;
    i2s_chan_config_t tx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    tx_chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&tx_chan_cfg, &tx, NULL), TAG, "speaker I2S channel");

    i2s_chan_config_t rx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    rx_chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&rx_chan_cfg, NULL, &s_mic_rx), TAG, "mic I2S channel");

    const i2s_std_config_t tx_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = SPK_BCLK_GPIO,
            .ws = SPK_WS_GPIO,
            .dout = SPK_DOUT_GPIO,
            .din = I2S_GPIO_UNUSED,
        },
    };
    const i2s_pdm_rx_config_t rx_cfg = {
        .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .clk = MIC_CLK_GPIO,
            .din = MIC_DATA_GPIO,
        },
    };

    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx, &tx_cfg), TAG, "speaker I2S");
    ESP_RETURN_ON_ERROR(i2s_channel_init_pdm_rx_mode(s_mic_rx, &rx_cfg), TAG, "mic PDM");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), TAG, "speaker I2S enable");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_mic_rx), TAG, "mic PDM enable");

    audio_codec_i2s_cfg_t tx_data_cfg = { .port = I2S_NUM_1, .tx_handle = tx };
    const audio_codec_data_if_t *tx_data = audio_codec_new_i2s_data(&tx_data_cfg);
    ESP_RETURN_ON_FALSE(tx_data, ESP_ERR_NO_MEM, TAG, "speaker data interface");

    esp_codec_dev_cfg_t tx_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = NULL,
        .data_if = tx_data,
    };
    *spk = esp_codec_dev_new(&tx_dev_cfg);
    *mic = NULL;
    return *spk ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t mic_read(int16_t *mono, size_t frames)
{
    size_t bytes_read = 0;
    esp_err_t err = i2s_channel_read(s_mic_rx, mono, frames * sizeof(*mono),
                                     &bytes_read, pdMS_TO_TICKS(1000));
    if (err != ESP_OK) {
        return err;
    }
    return bytes_read == frames * sizeof(*mono) ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

static unsigned poll_buttons(void)
{
    unsigned ev = muse_input_press_seen_for(muse_gpio_button_poll(&s_talk));   /* each key's press its own */
    ev |= muse_input_press_seen_for(muse_gpio_button_poll(&s_aux) << 2);
    int steps = atomic_load_explicit(&s_enc_steps, memory_order_relaxed);
    if (steps > 0) {
        atomic_fetch_sub_explicit(&s_enc_steps, 1, memory_order_relaxed);
        ev |= MUSE_BTN_DOWN;
    } else if (steps < 0) {
        atomic_fetch_add_explicit(&s_enc_steps, 1, memory_order_relaxed);
        ev |= MUSE_BTN_UP;
    }
    return ev;
}

static void wait_buttons(int timeout_ms)
{
    muse_gpio_buttons_wait((muse_gpio_button_t *const[]){ &s_talk, &s_aux }, 2, timeout_ms);
}

static esp_err_t power_off(void)
{
    set_brightness(0);
    if (s_panel) {
        esp_lcd_panel_disp_on_off(s_panel, false);
    }
    while (gpio_get_level(TALK_GPIO) == 0 || gpio_get_level(AUX_GPIO) == 0) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    ESP_RETURN_ON_ERROR(esp_sleep_enable_ext0_wakeup(TALK_GPIO, 0), TAG, "wake button");
    esp_deep_sleep_start();
    return ESP_FAIL;
}

static void safe_display_off(void)
{
    muse_board_pin_hold(LCD_BL, 0);
}

static bool safe_key(void)
{
    return muse_gpio_safe_key(TALK_GPIO, true);
}

static const muse_board_t s_board = {
    .name = "LilyGO T-Embed CC1101",
    .width = LCD_W,
    .height = LCD_H,
    .round = false,
    .touch = false,
    .diagonal_in = 1.9f,
    .talk_button = "knob",
    .aux_button = "side",
    .wake_button = "knob",
    .talk_hint = { LV_ALIGN_RIGHT_MID, -6, 0 },
    .aux_hint = { LV_ALIGN_TOP_RIGHT, -6, 6 },
    .flat_menu_hints = true,
    .frame_ms = 40,
    .init = init,
    .safe_key = safe_key,
    .safe_display_off = safe_display_off,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .panel_sleep = panel_sleep,
    .audio_init = audio_init,
    .mic_read = mic_read,
    .mic_slot = 0,
    .poll_buttons = poll_buttons,
    .wait_buttons = wait_buttons,
    .power_off = power_off,
};

const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
