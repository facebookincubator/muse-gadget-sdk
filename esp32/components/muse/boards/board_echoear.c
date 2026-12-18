/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Copyright (c) 2026 Mihir Jadhav.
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
 *
 * OSTB EchoEar-2ST and Espressif ESP-VoCat v1.2.
 * OSTB has 16 MB flash and 8 MB octal PSRAM (measured). Espressif ships
 * the v1.2 with 16 MB flash and 16 MB octal PSRAM. Both use native USB.
 * EchoEar-2ST routes verified in running vendor firmware and its original
 * image: LCD reset9/backlight41, touch0x15, ES8311/ES7210, amplifier18.
 * Product: https://docs.yishierniao.cn/details/ai/echoear-2st/product.html
 * Panel sequence: public 78/xiaozhi-esp32 ESP-VoCat source (MIT), separately
 * credited in echoear_display_init.h. Stock ESP-VoCat GPIOs do not match.
 * VoCat v1.2 pin and power references:
 * https://github.com/espressif/esp-bsp/tree/658b037c76e34661f87e3b9789edf15e367644eb/bsp/esp_vocat
 * https://dl.espressif.com/AE/esp-dev-kits/ESP-VoCat_SCH_V1_2.pdf
 */
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_st77916.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "muse_adapter_draw.h"
#include "muse_audio.h"
#include "muse_board.h"
#include "muse_mem.h"
#include "muse_press_order.h"
#include "echoear_display_init.h"
#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
#include <stdatomic.h>

#include "driver/usb_serial_jtag.h"
#include "esp_lcd_touch_cst816s.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "muse_lcd_touch_report.h"
#include "vocat_touch_idf.h"

#if CONFIG_CAPABILITIES_REGISTRY
#include "bmi270_device.h"
#include "board_capabilities.h"
#endif
#include "bq27220_power.h"
#else
#include "ostb_echoear_touch.h"
#endif

#define TAG "echoear"
#define LCD_HOST SPI2_HOST
#define LCD_RES 360
#define DRAW_BUF_LINES 10
/* Compile only the selected pin map. Several outputs are on the other
 * board's inputs, so the profiles must be chosen before driving any GPIO. */
typedef struct {
    gpio_num_t scl, sda;
    gpio_num_t mclk, bclk, ws, dout, din, amp;
    gpio_num_t lcd_clk, lcd_data[4], lcd_cs, lcd_dc, lcd_reset, lcd_bl;
    bool reset_active_high;
} echoear_pins_t;

#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
static const echoear_pins_t pins = {
    .scl = GPIO_NUM_1, .sda = GPIO_NUM_2,
    .mclk = GPIO_NUM_42, .bclk = GPIO_NUM_40, .ws = GPIO_NUM_39,
    .dout = GPIO_NUM_41, .din = GPIO_NUM_3, .amp = GPIO_NUM_15,
    .lcd_clk = GPIO_NUM_18, .lcd_data = {GPIO_NUM_46, GPIO_NUM_13, GPIO_NUM_11, GPIO_NUM_12},
    .lcd_cs = GPIO_NUM_14, .lcd_dc = GPIO_NUM_45, .lcd_reset = GPIO_NUM_47,
    .lcd_bl = GPIO_NUM_44, .reset_active_high = true,
};
#define LCD_SD_POWER GPIO_NUM_9
#define CODEC_POWER GPIO_NUM_48
#define TOUCH_IRQ GPIO_NUM_10
#define BOOT_GPIO GPIO_NUM_0
#else
static const echoear_pins_t pins = {
    .scl = GPIO_NUM_11, .sda = GPIO_NUM_12,
    .mclk = GPIO_NUM_10, .bclk = GPIO_NUM_15, .ws = GPIO_NUM_16,
    .dout = GPIO_NUM_14, .din = GPIO_NUM_13, .amp = GPIO_NUM_18,
    .lcd_clk = GPIO_NUM_8, .lcd_data = {GPIO_NUM_4, GPIO_NUM_5, GPIO_NUM_6, GPIO_NUM_7},
    .lcd_cs = GPIO_NUM_3, .lcd_dc = GPIO_NUM_NC, .lcd_reset = GPIO_NUM_9,
    .lcd_bl = GPIO_NUM_41,
};
#endif

static esp_lcd_panel_handle_t s_panel;
static i2c_master_bus_handle_t s_i2c;

#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
static i2c_master_dev_handle_t s_gauge;
static esp_lcd_touch_handle_t s_touch;
static atomic_bool s_touch_irq;
/* The last touch read that worked saw no finger, and no interrupt has come since: no touch has begun, so a read with
 * nothing to fetch still counts as a lift for pairing's order. Its interrupt marks each touch's start. */
static bool s_touch_lifted;
static bool safe_key(void)
{
    return muse_gpio_safe_key(BOOT_GPIO, true);
}
static bool s_capacitive_ready;

static esp_err_t output_pin(gpio_num_t pin, int level)
{
    const gpio_config_t cfg = {.pin_bit_mask = 1ULL << pin, .mode = GPIO_MODE_OUTPUT};
    ESP_RETURN_ON_ERROR(gpio_set_level(pin, level), TAG, "GPIO level");
    return gpio_config(&cfg);
}

static bool poll_capacitive_touch(muse_capacitive_frame_t *frame)
{
    return s_capacitive_ready && vocat_touch_poll(frame);
}

static esp_err_t read_power(muse_power_t *out)
{
    /* The stock charger has no USB-present signal to the MCU. Charging
     * current can also be supplied through the base connector. */
    muse_bq27220_read_power(s_gauge, usb_serial_jtag_is_connected(), out);
    out->usb |= out->charging;
    return ESP_OK;  /* Publish unknown battery data when the gauge is unavailable. */
}

static void on_touch_irq(esp_lcd_touch_handle_t touch)
{
    (void)touch;
    atomic_store(&s_touch_irq, true);
}

static esp_err_t touch_init(void)
{
    esp_lcd_panel_io_handle_t io;
    esp_lcd_panel_io_i2c_config_t io_cfg = ESP_LCD_TOUCH_IO_I2C_CST816S_CONFIG();
    io_cfg.transaction_timeout_ms = 20;  /* Bound the wait inside LVGL so touch_read can retry. */
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_i2c(s_i2c, &io_cfg, &io), TAG, "touch I2C");
    const esp_lcd_touch_config_t cfg = {
        .x_max = LCD_RES,
        .y_max = LCD_RES,
        .rst_gpio_num = GPIO_NUM_NC,
        .int_gpio_num = TOUCH_IRQ,
        .interrupt_callback = on_touch_irq,
    };
    esp_err_t err = esp_lcd_touch_new_i2c_cst816s(io, &cfg, &s_touch);
    if (err != ESP_OK) esp_lcd_panel_io_del(io);
    return err;
}

/* A read that works with no finger on the panel. */
static bool touch_reads_lifted(void)
{
    esp_lcd_touch_point_data_t point;
    uint8_t count = 0;
    return muse_lcd_touch_fetch(s_touch, &point, &count, 1) == MUSE_LCD_REPORT_NEW && count == 0;
}
#else
#define TOUCH_REG_NO_AUTO_SLEEP 0xFE   /* the 0x15 CST8xx-family controller's DisAutoSleep */
static i2c_master_dev_handle_t s_touch;
static bool s_touch_awake_due;   /* the no-auto-sleep write failed: tried again after the next read that works */

/* Keep the touch controller answering while idle, as the StopWatch does with its CST820: asleep, it doesn't answer
 * until a finger wakes it, so the read before a tap fails, and with no button here a setup's first tap after the
 * prompt shows couldn't confirm it. */
static void touch_keep_awake(void)
{
    const uint8_t cmd[2] = { TOUCH_REG_NO_AUTO_SLEEP, 0x01 };
    s_touch_awake_due = i2c_master_transmit(s_touch, cmd, sizeof(cmd), 20) != ESP_OK;
}
#endif

static esp_err_t init(void)
{
#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
    ESP_RETURN_ON_ERROR(output_pin(pins.amp, 0), TAG, "amplifier off");
    ESP_RETURN_ON_ERROR(output_pin(LCD_SD_POWER, 0), TAG, "display supply on");
    ESP_RETURN_ON_ERROR(output_pin(CODEC_POWER, 1), TAG, "codec supply on");
    vTaskDelay(pdMS_TO_TICKS(100));  /* Let the codec rail settle before probing. */
    esp_err_t cap_err = vocat_touch_init();
    s_capacitive_ready = cap_err == ESP_OK;
    if (cap_err != ESP_OK) ESP_LOGW(TAG, "capacitive touch unavailable: %s", esp_err_to_name(cap_err));
#if CONFIG_CAPABILITIES_REGISTRY
    if (cap_err == ESP_OK) board_capabilities_register_capacitive_touch();
#endif
#endif

    const i2c_master_bus_config_t cfg = {.i2c_port = I2C_NUM_0,
                                         .scl_io_num = pins.scl,
                                         .sda_io_num = pins.sda,
                                         .clk_source = I2C_CLK_SRC_DEFAULT,
                                         .glitch_ignore_cnt = 7,
                                         .flags.enable_internal_pullup = true};
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&cfg, &s_i2c), TAG, "I2C bus");
#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
    const i2c_device_config_t gauge = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x55, .scl_speed_hz = 100000};
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c, &gauge, &s_gauge), TAG, "battery gauge");
#if CONFIG_CAPABILITIES_REGISTRY
    /* Measured with the screen facing the viewer and ears at 12 o'clock.
     * Screen right, up and out correspond to sensor -X, -Z and -Y. */
    const bmi270_device_cfg_t imu = {
        .bus = s_i2c,
        .addr = 0x68,
        .axis = {0, 2, 1},
        .sign = {-1, -1, -1},
    };
    bmi270_device_register(&imu);
#endif
#else
    const i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x15, .scl_speed_hz = 400000};
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c, &dev, &s_touch), TAG, "touch device");
    ESP_RETURN_ON_ERROR(i2c_master_probe(s_i2c, 0x15, 100), TAG, "touch probe");
    ESP_LOGI(TAG, "touch controller responds at 0x15");
    touch_keep_awake();
    if (s_touch_awake_due) {
        ESP_LOGW(TAG, "touch auto-sleep still on: keeping it awake after its next read");
    }
#endif
    return ESP_OK;
}

static void touch_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    static uint16_t x, y;
#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
    /* The CST816S can stop responding while idle. Read after its interrupt
     * and keep reading until release, even if no release IRQ arrives. With
     * no lift known (boot, or reads given up), one read per prompt showing
     * looks for one, so a prompt's first tap can confirm it. A press its
     * reads gave up on stays lost (gone) while a read finds the finger still
     * down, read on from there until one shows it up or they give up again. */
    enum { TOUCH_RETRY_US = 100000 };
    static bool down, gone, gone_read;
    static int64_t retry_until;
    static uint32_t probed_seq;
    const uint32_t seq = muse_link_prompt_seq();
    const bool irq = atomic_exchange(&s_touch_irq, false);
    if (irq) s_touch_lifted = false;   /* a touch began: no lift until a read shows one */
    const bool probe = !irq && !down && !retry_until && !s_touch_lifted && seq != probed_seq;
    if (irq || down || gone_read || retry_until || probe) {
        esp_lcd_touch_point_data_t point;
        uint8_t count = 0;
        if (probe) probed_seq = seq;
        /* More than the CST816S's one point (its driver would report the first) is a read that failed too. */
        bool read = muse_lcd_touch_fetch(s_touch, &point, &count, 1) == MUSE_LCD_REPORT_NEW;
        /* A point off the panel is no reading of it either: a read that failed, so a held press ends as lost once
         * reads have failed for TOUCH_RETRY_US (a finger the panel can't place never holds a press open). */
        if (read && count && !gone && (point.x >= LCD_RES || point.y >= LCD_RES)) {
            read = false;
        }
        if (read) {
            retry_until = 0;
            s_touch_lifted = count == 0;
            if (count == 0) {
                down = gone = gone_read = false;
            } else if (gone) {
                muse_input_touch_unread();   /* the lost press's finger: neither a lift nor a touch, and no new press */
                gone_read = true;
            } else {
                down = true;
                x = point.x;
                y = point.y;
            }
        } else {
            muse_input_touch_unread();   /* not read, or off the panel: neither a lift nor a touch for pairing's order */
            const int64_t now = esp_timer_get_time();
            if (!probe && !retry_until) retry_until = now + TOUCH_RETRY_US;
            if (!probe && now >= retry_until) {
                /* LVGL emits PRESS_LOST instead of clicking at the last point.
                 * The video input task also polls this driver with LVGL paused. */
                if (down && lv_indev_active() == indev) lv_indev_wait_release(indev);
                gone = gone || down;
                down = gone_read = false;
                retry_until = 0;
            }
        }
    } else if (!s_touch_lifted) {
        muse_input_touch_unread();   /* nothing read since a touch began: no lift yet */
    }
    const bool pressed = down;
#else
    /* Reads in a row that fail before a press the panel can no longer read ends, as lost (it clicks nothing). */
    enum { TOUCH_LOST_READS = 3 };
    static bool down, gone;   /* gone: a press ended as lost, its finger not yet read up */
    static int failed;
    uint8_t reg = 2, raw[6];
    /* More than the CST816's one point is a corrupt frame: a read that failed. */
    bool read =
        i2c_master_transmit_receive(s_touch, &reg, 1, raw, sizeof(raw), 20) == ESP_OK && (raw[0] & 15) <= 1;
    /* A point off the panel is no reading of it either: a read that failed, so it ends a held press as lost in
     * TOUCH_LOST_READS (a finger the panel can't place never holds a press open). */
    if (read && (raw[0] & 15) != 0 && !gone && !ostb_echoear_touch_decode(raw, &x, &y)) {
        read = false;
    }
    if (!read) {
        muse_input_touch_unread();   /* not read: neither a lift nor a touch for pairing's order; the press stays */
        if (down && ++failed >= TOUCH_LOST_READS) {
            if (lv_indev_active() == indev) lv_indev_wait_release(indev);
            down = false;
            gone = true;
        }
    } else {
        failed = 0;
        if (s_touch_awake_due) touch_keep_awake();
        if ((raw[0] & 15) == 0) {
            down = gone = false;
        } else if (gone) {
            muse_input_touch_unread();   /* the lost press's finger: neither a lift nor a touch, and no new press */
        } else {
            down = true;   /* decoded above */
        }
    }
    const bool pressed = down;
#endif
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    data->point.x = x;
    data->point.y = y;
}

static unsigned poll_buttons(void)
{
    return 0; /* Daily controls come from touch. */
}

/* Both variants use the same ES8311/ES7210 duplex stereo bus. On VoCat,
 * the analog playback reference is on MIC3, outside these two slots. */
static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    ESP_RETURN_ON_ERROR(i2c_master_probe(s_i2c, 0x18, 100), TAG, "ES8311 probe");
    ESP_RETURN_ON_ERROR(i2c_master_probe(s_i2c, 0x40, 100), TAG, "ES7210 probe");
    i2s_chan_handle_t tx, rx;
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan, &tx, &rx), TAG, "I2S channels");
    const i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg =
            I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = pins.mclk, .bclk = pins.bclk, .ws = pins.ws,
                     .dout = pins.dout, .din = pins.din},
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx, &std), TAG, "I2S TX");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(rx, &std), TAG, "I2S RX");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), TAG, "I2S TX enable");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(rx), TAG, "I2S RX enable");
    audio_codec_i2s_cfg_t data_cfg = {.port = I2S_NUM_0, .rx_handle = rx, .tx_handle = tx};
    const audio_codec_data_if_t *data = audio_codec_new_i2s_data(&data_cfg);
    audio_codec_i2c_cfg_t ctrl_cfg = {.port = I2C_NUM_0, .addr = 0x30, .bus_handle = s_i2c};
    const audio_codec_ctrl_if_t *dac_ctrl = audio_codec_new_i2c_ctrl(&ctrl_cfg);
    ctrl_cfg.addr = 0x80;
    const audio_codec_ctrl_if_t *adc_ctrl = audio_codec_new_i2c_ctrl(&ctrl_cfg);
    const audio_codec_gpio_if_t *gpio = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(data && dac_ctrl && adc_ctrl && gpio, ESP_ERR_NO_MEM, TAG,
                        "codec interfaces");
    es8311_codec_cfg_t dac = {.ctrl_if = dac_ctrl,
                              .gpio_if = gpio,
                              .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
                              .pa_pin = pins.amp,
                              .pa_reverted = false,
                              .use_mclk = true,
                              .hw_gain = {.pa_voltage = 5.0, .codec_dac_voltage = 3.3}};
    es7210_codec_cfg_t adc = {.ctrl_if = adc_ctrl,
                              .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2};
    const audio_codec_if_t *out = es8311_codec_new(&dac), *in = es7210_codec_new(&adc);
    ESP_RETURN_ON_FALSE(out && in, ESP_FAIL, TAG, "codec initialization");
    esp_codec_dev_cfg_t out_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT, .codec_if = out, .data_if = data};
    esp_codec_dev_cfg_t in_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN, .codec_if = in, .data_if = data};
    *spk = esp_codec_dev_new(&out_cfg);
    *mic = esp_codec_dev_new(&in_cfg);
    ESP_RETURN_ON_FALSE(*spk && *mic, ESP_FAIL, TAG, "codec handles");
    ESP_LOGI(TAG, "ES8311/ES7210 initialized; live audio test still required");
    return ESP_OK;
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    *touch = NULL;
    const ledc_timer_config_t bl_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 20000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t bl_ch = {
        .gpio_num = pins.lcd_bl,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
    };
    if (ledc_timer_config(&bl_timer) != ESP_OK || ledc_channel_config(&bl_ch) != ESP_OK) {
        return NULL;
    }

    const spi_bus_config_t bus = {
        .sclk_io_num = pins.lcd_clk,
        .mosi_io_num = pins.lcd_data[0],
        .miso_io_num = pins.lcd_data[1],
        .quadwp_io_num = pins.lcd_data[2],
        .quadhd_io_num = pins.lcd_data[3],
        .max_transfer_sz = LCD_RES * DRAW_BUF_LINES * 2,
    };
    if (spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
        return NULL;
    }
    esp_lcd_panel_io_handle_t io;
    const esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = pins.lcd_cs,
        .dc_gpio_num = pins.lcd_dc,
        .spi_mode = 0,
        .pclk_hz = 40 * 1000 * 1000,
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 32,
        .lcd_param_bits = 8,
        .flags = {.quad_mode = true},
    };
    if (esp_lcd_new_panel_io_spi(LCD_HOST, &io_cfg, &io) != ESP_OK) {
        return NULL;
    }
    st77916_vendor_config_t vendor = {.init_cmds = echoear_init_cmds,
                                      .init_cmds_size =
                                          sizeof(echoear_init_cmds) / sizeof(echoear_init_cmds[0]),
                                      .flags = {.use_qspi_interface = true}};
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = pins.lcd_reset,
        .flags.reset_active_high = pins.reset_active_high,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config = &vendor,
    };
    if (esp_lcd_new_panel_st77916(io, &panel_cfg, &s_panel) != ESP_OK) {
        return NULL;
    }
    if (esp_lcd_panel_reset(s_panel) != ESP_OK || esp_lcd_panel_init(s_panel) != ESP_OK ||
        esp_lcd_panel_invert_color(s_panel, true) != ESP_OK ||
        esp_lcd_panel_swap_xy(s_panel, false) != ESP_OK ||
        esp_lcd_panel_mirror(s_panel, false, false) != ESP_OK ||
        esp_lcd_panel_disp_on_off(s_panel, true) != ESP_OK) {
        return NULL;
    }

    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.task_core_id = MUSE_UI_CORE;
    adapter_cfg.task_priority = MUSE_UI_PRIORITY;
    if (esp_lv_adapter_init(&adapter_cfg) != ESP_OK) {
        return NULL;
    }
    const esp_lv_adapter_display_config_t disp_cfg = {
        .panel = s_panel,
        .panel_io = io,
        .profile =
            {
                .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
                .rotation = ESP_LV_ADAPTER_ROTATE_0,
                .hor_res = LCD_RES,
                .ver_res = LCD_RES,
                .buffer_height = DRAW_BUF_LINES,
                .use_psram = false,
                .require_double_buffer = true,
            },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *disp = esp_lv_adapter_register_display(&disp_cfg);
    const esp_lv_adapter_draw_bitmap_callbacks_t draw = { .custom_draw_bitmap = muse_adapter_draw_bitmap };
    if (!disp || esp_lv_adapter_set_draw_bitmap_callbacks(disp, &draw, NULL) != ESP_OK) {
        return NULL;
    }
#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
    if (touch_init() != ESP_OK) return NULL;
    atomic_store(&s_touch_irq, false);
    s_touch_lifted = touch_reads_lifted();   /* the controller is awake now: a first prompt's tap counts from here */
#endif
    *touch = lv_indev_create();
    if (!*touch) {
        return NULL;
    }
    lv_indev_set_type(*touch, LV_INDEV_TYPE_POINTER);
    lv_indev_set_display(*touch, disp);
    lv_indev_set_read_cb(*touch, touch_read);
    if (esp_lv_adapter_start() != ESP_OK) {
        return NULL;
    }
    return disp;
}

static bool display_lock(int timeout_ms) { return esp_lv_adapter_lock(timeout_ms) == ESP_OK; }

static void set_brightness(int pct)
{
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, pct * 1023 / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void panel_sleep(bool sleep)
{
    esp_lcd_panel_disp_sleep(s_panel, sleep); /* SLPIN/SLPOUT; GRAM is kept */
}

/* SAFE mode (muse_board_t.safe_display_off): the backlight off (active high: its PWM's duty 0). */
static void safe_display_off(void)
{
    muse_board_pin_hold((gpio_num_t)pins.lcd_bl, 0);
}

static const muse_board_t s_board = {
#if CONFIG_MUSE_BOARD_ESP_VOCAT_1_2
    .name = "Espressif ESP-VoCat v1.2",
    .pairing_on_screen = true,
    .app_touch_exit = true,
    .safe_key = safe_key,
    .poll_capacitive_touch = poll_capacitive_touch,
    .read_power = read_power,
#else
    .name = "OSTB EchoEar-2ST",
#endif
    .talk_button = "screen microphone",
    .width = LCD_RES,
    .height = LCD_RES,
    .round = true,
    .touch = true,
    .touch_talk = true,
    .diagonal_in = 1.85f,
    .frame_ms = 40,
    .talk_hint = {LV_ALIGN_BOTTOM_MID, 0, -40},
    .init = init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .safe_display_off = safe_display_off,
    .panel_sleep = panel_sleep,
    .audio_init = audio_init,
    .mic_slot = -1,
    .poll_buttons = poll_buttons,
    /* No .power_off: the bottom switch controls power, with no verified
     * software latch, so Settings leaves Power off out. */
};
const muse_board_t *muse_board_get(void) { return &s_board; }
