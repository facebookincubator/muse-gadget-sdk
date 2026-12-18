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
 * Waveshare ESP32-P4-WIFI6-Touch-LCD-4.3: 480x800 ST7701 on 2-lane MIPI-DSI,
 * GT911 touch, ES8311 (speaker, NS4150B amp) and ES7210 (two mics) on one
 * I2S bus, a LiPo charger, and the ESP32-C6 for Wi-Fi and BLE over SDIO
 * (ESP-Hosted, as on the 3.5). Pins from the schematic (Rev1.2) and
 * Waveshare's examples (waveshareteam/ESP32-P4-WIFI6-Touch-LCD-4.3,
 * docs/HARDWARE.md).
 *
 * No vendor BSP: waveshare/esp32_p4_wifi6_touch_lcd_4_3 pins LVGL 9.5.0 and
 * esp_lvgl_adapter >= 0.8, which the rest of Muse doesn't use.
 *
 * Power: an ETA6098 charges the cell and a latch (U20) behind the POWER key
 * switches the 5 V rail. Neither reaches the P4, so there's no software
 * power-off, no charge status and no USB sense; the battery's voltage comes
 * through a 200K/100K divider on GPIO20.
 */
#include <stdlib.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/ledc.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_st7701.h"
#include "esp_lcd_touch_gt911.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "muse_audio.h"
#include "muse_board.h"
#include "muse_lcd_touch_read.h"
#include "muse_mem.h"

static const char *TAG = "board";

#define LCD_W 480
#define LCD_H 800
#define LCD_RST GPIO_NUM_27
#define LCD_BL_PWM GPIO_NUM_26     /* inverted: more duty, more light (Waveshare's BSP) */
#define LCD_BL_EN GPIO_NUM_33      /* the AP3032 backlight boost's EN, through R32 */
#define LCD_BL_CHANNEL LEDC_CHANNEL_1
#define LCD_BL_TIMER LEDC_TIMER_1
#define LCD_BL_MAX ((1 << 10) - 1)

/* The DSI PHY's 2.5 V comes from the P4's LDO VO3. */
#define DPHY_LDO_CHAN 3
#define DPHY_LDO_MV 2500
#define DSI_LANES 2
#define DSI_LANE_MBPS 500
#define DPI_CLOCK_MHZ 30           /* 576 x 870 total: about 60 Hz */

#define I2C_SDA GPIO_NUM_7         /* ES8311, ES7210, GT911 (and the CSI connector) */
#define I2C_SCL GPIO_NUM_8
#define I2C_HZ 400000

#define I2S_MCLK GPIO_NUM_13
#define I2S_BCLK GPIO_NUM_12
#define I2S_WS GPIO_NUM_10
#define I2S_DOUT GPIO_NUM_9        /* to the ES8311 */
#define I2S_DIN GPIO_NUM_11        /* from the ES7210's SDOUT1 */
#define PA_EN GPIO_NUM_53          /* NS4150B */

#define TALK_GPIO GPIO_NUM_35      /* BOOT */
#define BATT_ADC ADC_CHANNEL_4     /* GPIO20 (BAT_ADC): VBAT through 200K / 100K */

/* Waveshare's BSP for this glass, waveshare/esp32_p4_wifi6_touch_lcd_4_3
 * 1.0.1 (vendor_specific_init_default in esp32_p4_wifi6_touch_lcd_4_3.c),
 * which is Apache-2.0. */
static const st7701_lcd_init_cmd_t s_lcd_init[] = {
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x13}, 5, 0},
    {0xEF, (uint8_t[]){0x08}, 1, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x10}, 5, 0},
    {0xC0, (uint8_t[]){0x63, 0x00}, 2, 0},
    {0xC1, (uint8_t[]){0x0D, 0x02}, 2, 0},
    {0xC2, (uint8_t[]){0x17, 0x08}, 2, 0},
    {0xCC, (uint8_t[]){0x10}, 1, 0},
    {0xB0, (uint8_t[]){0x40, 0xC9, 0x94, 0x0E, 0x10, 0x05, 0x0B, 0x09, 0x08, 0x26, 0x04, 0x52, 0x10, 0x69, 0x6B, 0x69}, 16, 0},
    {0xB1, (uint8_t[]){0x40, 0xD2, 0x98, 0x0C, 0x92, 0x07, 0x09, 0x08, 0x07, 0x25, 0x02, 0x0E, 0x0C, 0x6E, 0x78, 0x55}, 16, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x11}, 5, 0},
    {0xB0, (uint8_t[]){0x5D}, 1, 0},
    {0xB1, (uint8_t[]){0x4E}, 1, 0},
    {0xB2, (uint8_t[]){0x87}, 1, 0},
    {0xB3, (uint8_t[]){0x80}, 1, 0},
    {0xB5, (uint8_t[]){0x4E}, 1, 0},
    {0xB7, (uint8_t[]){0x85}, 1, 0},
    {0xB8, (uint8_t[]){0x21}, 1, 0},
    {0xB9, (uint8_t[]){0x10, 0x1F}, 2, 0},
    {0xBB, (uint8_t[]){0x03}, 1, 0},
    {0xBC, (uint8_t[]){0x00}, 1, 0},
    {0xC1, (uint8_t[]){0x78}, 1, 0},
    {0xC2, (uint8_t[]){0x78}, 1, 0},
    {0xD0, (uint8_t[]){0x88}, 1, 0},
    {0xE0, (uint8_t[]){0x00, 0x3A, 0x02}, 3, 0},
    {0xE1, (uint8_t[]){0x04, 0xA0, 0x00, 0xA0, 0x05, 0xA0, 0x00, 0xA0, 0x00, 0x40, 0x40}, 11, 0},
    {0xE2, (uint8_t[]){0x30, 0x00, 0x40, 0x40, 0x32, 0xA0, 0x00, 0xA0, 0x00, 0xA0, 0x00, 0xA0, 0x00}, 13, 0},
    {0xE3, (uint8_t[]){0x00, 0x00, 0x33, 0x33}, 4, 0},
    {0xE4, (uint8_t[]){0x44, 0x44}, 2, 0},
    {0xE5, (uint8_t[]){0x09, 0x2E, 0xA0, 0xA0, 0x0B, 0x30, 0xA0, 0xA0, 0x05, 0x2A, 0xA0, 0xA0, 0x07, 0x2C, 0xA0, 0xA0}, 16, 0},
    {0xE6, (uint8_t[]){0x00, 0x00, 0x33, 0x33}, 4, 0},
    {0xE7, (uint8_t[]){0x44, 0x44}, 2, 0},
    {0xE8, (uint8_t[]){0x08, 0x2D, 0xA0, 0xA0, 0x0A, 0x2F, 0xA0, 0xA0, 0x04, 0x29, 0xA0, 0xA0, 0x06, 0x2B, 0xA0, 0xA0}, 16, 0},
    {0xEB, (uint8_t[]){0x00, 0x00, 0x4E, 0x4E, 0x00, 0x00, 0x00}, 7, 0},
    {0xEC, (uint8_t[]){0x08, 0x01}, 2, 0},
    {0xED, (uint8_t[]){0xB0, 0x2B, 0x98, 0xA4, 0x56, 0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xF7, 0x65, 0x4A, 0x89, 0xB2, 0x0B}, 16, 0},
    {0xEF, (uint8_t[]){0x08, 0x08, 0x08, 0x45, 0x3F, 0x54}, 6, 0},
    {0xFF, (uint8_t[]){0x77, 0x01, 0x00, 0x00, 0x00}, 5, 0},
    {0x11, (uint8_t[]){0x00}, 0, 120},
    {0x29, (uint8_t[]){0x00}, 0, 0},
};

static i2c_master_bus_handle_t s_i2c;
static esp_lcd_panel_handle_t s_panel;
static muse_gpio_button_t s_talk;
static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;
static bool s_bl_ready;

static esp_err_t init(void)
{
    const i2c_master_bus_config_t i2c_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = I2C_SDA,
        .scl_io_num = I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,   /* the board has 2.2K pull-ups too */
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&i2c_cfg, &s_i2c), TAG, "i2c");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_talk, TALK_GPIO), TAG, "BOOT");

    const adc_oneshot_unit_init_cfg_t adc_cfg = { .unit_id = ADC_UNIT_1 };
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&adc_cfg, &s_adc), TAG, "adc");
    const adc_oneshot_chan_cfg_t ch_cfg = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12 };
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc, BATT_ADC, &ch_cfg), TAG, "adc channel");
    const adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1,
        .chan = BATT_ADC,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali) != ESP_OK) {
        ESP_LOGW(TAG, "adc calibration unavailable; battery mV is uncalibrated");
    }
    return ESP_OK;
}

static bool safe_key(void)
{
    return muse_gpio_safe_key(TALK_GPIO, true);
}

/* Backlight boost off and its PWM at no light (inverted: the pin high). */
static void safe_display_off(void)
{
    muse_board_pin_hold(LCD_BL_EN, 0);
    muse_board_pin_hold(LCD_BL_PWM, 1);
}

static esp_err_t backlight_init(void)
{
    const gpio_config_t en = { .pin_bit_mask = 1ULL << LCD_BL_EN, .mode = GPIO_MODE_OUTPUT };
    ESP_RETURN_ON_ERROR(gpio_config(&en), TAG, "BL_EN");
    gpio_set_level(LCD_BL_EN, 0);
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LCD_BL_TIMER,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "backlight timer");
    const ledc_channel_config_t ch = {
        .gpio_num = LCD_BL_PWM,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LCD_BL_CHANNEL,
        .timer_sel = LCD_BL_TIMER,
        .duty = 0,
        .flags.output_invert = 1,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&ch), TAG, "backlight channel");
    s_bl_ready = true;
    return ESP_OK;
}

static void set_brightness(int pct)
{
    if (!s_bl_ready) {
        return;
    }
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LCD_BL_CHANNEL, pct * LCD_BL_MAX / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LCD_BL_CHANNEL);
    gpio_set_level(LCD_BL_EN, pct > 0);
}

static esp_err_t lcd_new(esp_lcd_panel_handle_t *ret_panel, uint8_t num_fbs)
{
    static esp_ldo_channel_handle_t s_ldo;
    const esp_ldo_channel_config_t ldo_cfg = { .chan_id = DPHY_LDO_CHAN, .voltage_mv = DPHY_LDO_MV };
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo_cfg, &s_ldo), TAG, "DSI PHY LDO");

    /* phy_clk_src 0: ESP-IDF picks the PHY's PLL reference for the silicon
     * (XTAL on v3.x, PLL_F20M before). MIPI_DSI_PHY_CLK_SRC_DEFAULT always
     * names PLL_F20M, which can abort the display's start on v3.x. */
    const esp_lcd_dsi_bus_config_t bus_cfg = {
        .bus_id = 0,
        .num_data_lanes = DSI_LANES,
        .phy_clk_src = 0,
        .lane_bit_rate_mbps = DSI_LANE_MBPS,
    };
    esp_lcd_dsi_bus_handle_t bus;
    ESP_RETURN_ON_ERROR(esp_lcd_new_dsi_bus(&bus_cfg, &bus), TAG, "DSI bus");
    const esp_lcd_dbi_io_config_t dbi_cfg = {
        .virtual_channel = 0,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    esp_lcd_panel_io_handle_t io;
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_dbi(bus, &dbi_cfg, &io), TAG, "DSI command IO");

    const esp_lcd_dpi_panel_config_t dpi_cfg = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .dpi_clock_freq_mhz = DPI_CLOCK_MHZ,
        .in_color_format = LCD_COLOR_FMT_RGB565,
        .out_color_format = LCD_COLOR_FMT_RGB565,
        .num_fbs = num_fbs,
        .video_timing = {
            .h_size = LCD_W,
            .v_size = LCD_H,
            .hsync_back_porch = 42,
            .hsync_pulse_width = 12,
            .hsync_front_porch = 42,
            .vsync_back_porch = 2,
            .vsync_pulse_width = 8,
            .vsync_front_porch = 60,
        },
    };
    const st7701_vendor_config_t vendor_cfg = {
        .init_cmds = s_lcd_init,
        .init_cmds_size = sizeof(s_lcd_init) / sizeof(s_lcd_init[0]),
        .mipi_config = {
            .dsi_bus = bus,
            .dpi_config = &dpi_cfg,
        },
        .flags.use_mipi_interface = 1,
    };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config = (void *)&vendor_cfg,
    };
    esp_lcd_panel_handle_t panel = NULL;
    esp_err_t err = esp_lcd_new_panel_st7701(io, &panel_cfg, &panel);
    if (err == ESP_OK) err = esp_lcd_panel_reset(panel);
    if (err == ESP_OK) err = esp_lcd_panel_init(panel);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "LCD: %s", esp_err_to_name(err));
        return err;
    }
    *ret_panel = panel;
    return ESP_OK;
}

/* GT911 polled: its INT isn't fitted (R35) and RST (GPIO23) is left alone, as
 * in Waveshare's BSP. Without either, its address is whichever it latched at
 * power-up: 0x5D, or 0x14. */
static lv_indev_t *touch_start(lv_display_t *disp)
{
    esp_lcd_panel_io_i2c_config_t io_cfg = ESP_LCD_TOUCH_IO_I2C_GT911_CONFIG();
    io_cfg.scl_speed_hz = I2C_HZ;
    if (i2c_master_probe(s_i2c, io_cfg.dev_addr, 100) != ESP_OK) {
        io_cfg.dev_addr = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS_BACKUP;
        if (i2c_master_probe(s_i2c, io_cfg.dev_addr, 100) != ESP_OK) {
            ESP_LOGE(TAG, "GT911 not responding at 0x5D or 0x14");
            return NULL;
        }
    }
    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_touch_handle_t tp;
    const esp_lcd_touch_config_t tc = {
        .x_max = LCD_W,
        .y_max = LCD_H,
        .rst_gpio_num = GPIO_NUM_NC,
        .int_gpio_num = GPIO_NUM_NC,
    };
    if (esp_lcd_new_panel_io_i2c(s_i2c, &io_cfg, &io) != ESP_OK
        || esp_lcd_touch_new_i2c_gt911(io, &tc, &tp) != ESP_OK) {
        ESP_LOGE(TAG, "GT911 driver");
        if (io) esp_lcd_panel_io_del(io);
        return NULL;
    }
    esp_lv_adapter_touch_config_t ic = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, tp);
    ic.callbacks.custom_touch_read = muse_lcd_touch_read;   /* a failed read is no lift */
    return esp_lv_adapter_register_touch(&ic);
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    esp_lv_adapter_config_t cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    cfg.task_core_id = MUSE_UI_CORE;
    cfg.task_priority = MUSE_UI_PRIORITY;
    cfg.task_stack_size = 32 * 1024;
    /* LVGL draws straight into the panel's two frame buffers (in PSRAM) and
     * the DPI scans whichever isn't being drawn: no copies, no tearing. */
    const esp_lv_adapter_tear_avoid_mode_t mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_DOUBLE_DIRECT;
    const uint8_t num_fbs = esp_lv_adapter_get_required_frame_buffer_count(mode, ESP_LV_ADAPTER_ROTATE_0);
    esp_lcd_panel_handle_t panel;
    if (esp_lv_adapter_init(&cfg) != ESP_OK || backlight_init() != ESP_OK || lcd_new(&panel, num_fbs) != ESP_OK) {
        return NULL;
    }
    s_panel = panel;
    esp_lv_adapter_display_config_t dc = ESP_LV_ADAPTER_DISPLAY_MIPI_DEFAULT_CONFIG(
        panel, NULL, LCD_W, LCD_H, ESP_LV_ADAPTER_ROTATE_0);
    dc.tear_avoid_mode = mode;
    lv_display_t *disp = esp_lv_adapter_register_display(&dc);
    if (!disp) {
        return NULL;
    }
    *touch = touch_start(disp);
    return esp_lv_adapter_start() == ESP_OK ? disp : NULL;
}

static bool display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

static void panel_sleep(bool sleep)
{
    esp_err_t err = esp_lcd_panel_disp_sleep(s_panel, sleep);   /* SLPIN/SLPOUT */
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "panel %s: %s", sleep ? "sleep" : "wake", esp_err_to_name(err));
    }
}

/* ES8311 out and ES7210 in on one duplex I2S bus with MCLK. The ES7210 also
 * sees the speaker on MIC3 (the schematic's "AEC" divider); Muse's software
 * echo canceller is ESP32-S3 only, so nothing uses it here and only MIC1 and
 * MIC2 are read. */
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
    const audio_codec_data_if_t *data_if = NULL;
    const audio_codec_ctrl_if_t *dac_ctrl = NULL, *adc_ctrl = NULL;
    const audio_codec_gpio_if_t *gpio_if = NULL;
    const audio_codec_if_t *dac = NULL, *adc = NULL;
    bool tx_on = false, rx_on = false;
    *spk = NULL;
    *mic = NULL;
    esp_err_t ret = ESP_OK;   /* the ESP_GOTO_ON_* macros set it */
    ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(tx, &std_cfg), fail, TAG, "i2s tx");
    ESP_GOTO_ON_ERROR(i2s_channel_init_std_mode(rx, &std_cfg), fail, TAG, "i2s rx");
    ESP_GOTO_ON_ERROR(i2s_channel_enable(tx), fail, TAG, "i2s tx on");
    tx_on = true;
    ESP_GOTO_ON_ERROR(i2s_channel_enable(rx), fail, TAG, "i2s rx on");
    rx_on = true;

    audio_codec_i2s_cfg_t i2s_cfg = { .port = I2S_NUM_0, .rx_handle = rx, .tx_handle = tx };
    data_if = audio_codec_new_i2s_data(&i2s_cfg);
    audio_codec_i2c_cfg_t dac_i2c = { .port = I2C_NUM_0, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = s_i2c };
    audio_codec_i2c_cfg_t adc_i2c = { .port = I2C_NUM_0, .addr = ES7210_CODEC_DEFAULT_ADDR, .bus_handle = s_i2c };
    dac_ctrl = audio_codec_new_i2c_ctrl(&dac_i2c);
    adc_ctrl = audio_codec_new_i2c_ctrl(&adc_i2c);
    gpio_if = audio_codec_new_gpio();
    /* ESP_FAIL, not ESP_ERR_NO_MEM: muse_audio takes that as DMA buffers to
     * retry later, which it can't without the codecs. */
    ESP_GOTO_ON_FALSE(data_if && dac_ctrl && adc_ctrl && gpio_if, ESP_FAIL, fail, TAG, "codec interfaces");

    es8311_codec_cfg_t dac_cfg = {
        .ctrl_if = dac_ctrl,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = PA_EN,
        .use_mclk = true,
        .hw_gain = { .pa_voltage = 5.0, .codec_dac_voltage = 3.3 },
    };
    dac = es8311_codec_new(&dac_cfg);
    ESP_GOTO_ON_FALSE(dac, ESP_FAIL, fail, TAG, "ES8311 not responding");
    es7210_codec_cfg_t adc_cfg = {
        .ctrl_if = adc_ctrl,
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2,
    };
    adc = es7210_codec_new(&adc_cfg);
    ESP_GOTO_ON_FALSE(adc, ESP_FAIL, fail, TAG, "ES7210 not responding");

    esp_codec_dev_cfg_t out_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_OUT, .codec_if = dac, .data_if = data_if };
    esp_codec_dev_cfg_t in_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_IN, .codec_if = adc, .data_if = data_if };
    *spk = esp_codec_dev_new(&out_cfg);
    *mic = esp_codec_dev_new(&in_cfg);
    ESP_GOTO_ON_FALSE(*spk && *mic, ESP_FAIL, fail, TAG, "codec devices");
    return ESP_OK;

fail:
    /* Everything above, in reverse: no handles and no I2S channels left. */
    if (*spk) esp_codec_dev_delete(*spk);
    if (*mic) esp_codec_dev_delete(*mic);
    *spk = NULL;
    *mic = NULL;
    if (adc) audio_codec_delete_codec_if(adc);
    if (dac) audio_codec_delete_codec_if(dac);
    if (gpio_if) audio_codec_delete_gpio_if(gpio_if);
    if (adc_ctrl) audio_codec_delete_ctrl_if(adc_ctrl);
    if (dac_ctrl) audio_codec_delete_ctrl_if(dac_ctrl);
    if (data_if) audio_codec_delete_data_if(data_if);
    if (rx_on) i2s_channel_disable(rx);
    if (tx_on) i2s_channel_disable(tx);
    i2s_del_channel(rx);
    i2s_del_channel(tx);
    return ret;
}

static void set_mic_gain(esp_codec_dev_handle_t mic, int db)
{
    /* ES7210 PGA steps are 3 dB; snap so the UI shows what's applied. */
    db = (db / 3) * 3;
    /* esp_codec_dev rounds 33 dB down to 30; the next real step up is 34.5. */
    esp_codec_dev_set_in_gain(mic, db == 33 ? 34.5f : (float)db);
}

static unsigned poll_buttons(void)
{
    return muse_gpio_button_poll(&s_talk);
}

static esp_err_t read_power(muse_power_t *out)
{
    int sum = 0;
    for (int i = 0; i < 8; i++) {
        int v;
        ESP_RETURN_ON_ERROR(adc_oneshot_read(s_adc, BATT_ADC, &v), TAG, "adc read");
        sum += v;
    }
    int raw = sum / 8;
    int mv;
    if (s_cali) {
        ESP_RETURN_ON_ERROR(adc_cali_raw_to_voltage(s_cali, raw, &mv), TAG, "adc cali");
    } else {
        mv = raw * 3300 / 4096;
    }
    out->battery_mv = mv * 3;
    /* Logged at the first read and on each 50 mV move, for checking the
     * divider against a meter. */
    static int s_logged_mv = -1000;
    if (abs(out->battery_mv - s_logged_mv) >= 50) {
        s_logged_mv = out->battery_mv;
        ESP_LOGI(TAG, "battery divider: %d mV (adc raw %d)", out->battery_mv, raw);
    }
    /* The charger's STAT only reaches test point TP1, and no VBUS reaches
     * the P4 (the console is on the CH343P), so USB never shows: Muse counts
     * the board as on battery, and on USB the percentage reads the charging
     * cell. Without a percentage Muse would show "USB" even on battery. */
    out->charging = false;
    out->usb = false;
    int v = out->battery_mv;
    /* On USB with no cell the charger holds BAT at a steady 4.22 V (measured:
     * no pulsing to tell it from a full cell), so that reads 100%. */
    if (v < 2500) {
        out->battery_pct = -1;     /* no cell: the divider reads near zero */
        return ESP_OK;
    }
    /* The LiPo curve the LCD-3.49 and StickC Plus2 use. */
    int pct = (-v * v + 9016 * v - 19189000) / 10000;
    out->battery_pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    return ESP_OK;
}

static const muse_board_t s_board = {
    .name = "Waveshare ESP32-P4 4.3",
    .width = LCD_W,
    .height = LCD_H,
    .round = false,
    .touch = true,
    .touch_talk = true,         /* the screen's microphone, beside BOOT */
    .diagonal_in = 4.3f,
    .talk_button = "BOOT",
    .talk_hint = { LV_ALIGN_BOTTOM_RIGHT, -16, -8 },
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
    .mic_slot = -1,             /* two mics, one on each slot */
    .set_mic_gain = set_mic_gain,
    .poll_buttons = poll_buttons,
    .read_power = read_power,
    /* No .power_off: POWER toggles the 5 V rail through its own latch, which
     * the P4 can't see or drive, so Settings has no Power off. */
};

const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
