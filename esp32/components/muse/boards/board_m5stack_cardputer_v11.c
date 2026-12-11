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
 * M5Stack Cardputer v1.1 (K132-V11), ESP32-S3FN8, 8 MB flash, no PSRAM.
 * Port of board_m5stack_cardputer_adv.c to the v1.1 hardware. The two
 * boards share the chip, the 8 MB flash, the ST7789V2 240x135 panel and
 * its SPI pins, and the GO button on GPIO0, but the keyboard and the
 * audio chain are different, so the ADV firmware does NOT run on v1.1:
 *
 * Hardware references (vendor sources):
 * https://docs.m5stack.com/en/core/Cardputer_v1.1 (SKU K132-V11)
 * https://github.com/m5stack/M5Cardputer (src/utility/Keyboard/
 *   KeyboardReader/IOMatrix.{h,cpp} and Keyboard.h: the 74HC138 scan
 *   and the 4x14 key map used below)
 *
 * Display: ST7789V2, SPI3, SCLK36/MOSI35/CS37/DC34/RST33/BL38.
 *   Same pins as the ADV (M5GFX), landscape rotation 1, offsets 52/40.
 * Keyboard: 74HC138 3-to-8 decoder, NOT the ADV's TCA8418 I2C
 *   controller. Outputs GPIO8/9/11 select one of 8 rows (active low);
 *   inputs GPIO13/15/3/4/5/6/7 (pull-ups, low = pressed) read 7
 *   columns. Logical (x, y) follow M5Cardputer's IOMatrix: x comes
 *   from X_map_chart[j] (x_2 for rows 0..3, x_1 for rows 4..7) and
 *   y = 3 - (i > 3 ? i - 4 : i), over the 4x14 map in Keyboard.h.
 *   Only the keys Muse's menu needs are decoded (Space, Enter, ` as
 *   Esc, and ; . , / as Up/Down/Left/Right, with or without Fn, as on
 *   the ADV). Typing chat messages is not supported.
 * Audio: NS4168 I2S speaker amp + SPM1423 PDM microphone, NOT the
 *   ADV's ES8311 codec. Speaker: I2S1, BCLK41/WS43/DOUT42. Mic: I2S0
 *   PDM (only I2S0 does PDM), CLK43/DIN46. GPIO43 is BOTH the
 *   speaker's word-select and the mic's PDM clock, so the two can
 *   never be enabled at once. The board therefore switches audio
 *   mode on the talk press/release (see audio_mode_rx/tx below):
 *   recording runs with the speaker channel disabled and GPIO43
 *   carrying the mic's clock, playback with the mic channel disabled
 *   and GPIO43 carrying the speaker's word select (M5Unified sets up
 *   the I2S driver again each time it hands the pin over).
 * No IMU, no 3.5 mm jack, no EXT bus (all ADV-only). Battery ADC on
 *   GPIO10 exists on the hardware but, as on the ADV port, battery
 *   telemetry is not implemented (read_power is NULL).
 * Uses the SDK's no-PSRAM voice-input/text-reply mode, as the ADV does.
 */
#include "driver/i2s_pdm.h"
#include "driver/i2s_std.h"
#include "driver/ledc.h"
#include "driver/rtc_io.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "soc/gpio_sig_map.h"

#include "muse_audio.h"
#include "muse_board.h"
#include "muse_mem.h"
#include "muse_lvgl_hold.h"

static const char *TAG = "board";

#define LCD_WIDTH 240
#define LCD_HEIGHT 135
#define LCD_HOST SPI3_HOST
#define LCD_SCLK GPIO_NUM_36
#define LCD_MOSI GPIO_NUM_35
#define LCD_CS GPIO_NUM_37
#define LCD_DC GPIO_NUM_34
#define LCD_RST GPIO_NUM_33
#define LCD_BL GPIO_NUM_38
#define DRAW_BUF_LINES 4 /* two DMA strips: 3.75 KB; leave RAM for concurrent TLS RX/TX */

#define TALK_GPIO GPIO_NUM_0

/* 74HC138 keyboard matrix (v1.1, from M5Cardputer IOMatrix.h). */
static const gpio_num_t KEY_OUT_PINS[3] = { GPIO_NUM_8, GPIO_NUM_9, GPIO_NUM_11 };
static const gpio_num_t KEY_IN_PINS[7] = {
    GPIO_NUM_13, GPIO_NUM_15, GPIO_NUM_3, GPIO_NUM_4,
    GPIO_NUM_5, GPIO_NUM_6, GPIO_NUM_7,
};
/* X_map_chart[j]: {value, x_1 (row index i > 3), x_2 (i <= 3)}. */
static const uint8_t KEY_X1[7] = { 0, 2, 4, 6, 8, 10, 12 };
static const uint8_t KEY_X2[7] = { 1, 3, 5, 7, 9, 11, 13 };

/* Speaker (NS4168) on I2S1, microphone (SPM1423 PDM) on I2S0. */
#define SPK_I2S I2S_NUM_1
#define MIC_I2S I2S_NUM_0
#define I2S_BCLK GPIO_NUM_41
#define I2S_WS GPIO_NUM_43   /* shared: speaker WS and mic PDM clock */
#define I2S_DOUT GPIO_NUM_42
#define I2S_DIN GPIO_NUM_46  /* mic PDM data */

static esp_lcd_panel_handle_t s_panel;
static muse_gpio_button_t s_talk;
static bool s_space, s_talk_down;

/* Audio mode switch (GPIO43 is shared). Guarded by s_audio_mux: the
 * input task switches it on talk press/release, the voice task only
 * reads the mic while in RX mode. The mic channel is the board's alone;
 * esp_codec_dev also enables the speaker channel (open) and disables it
 * (close to rest), so s_tx_paused records only a stop made here. */
static i2s_chan_handle_t s_tx, s_mic_rx;
static bool s_tx_paused, s_rx_on;
static SemaphoreHandle_t s_audio_mux;

/* GPIO43's output through the GPIO matrix: the mic's PDM clock (I2S0's RX
 * word select) or the speaker's word select (I2S1's TX). Enabling a channel
 * doesn't route its pins, setting one up does, so without this the PDM
 * channel, set up last, would keep the pin and the speaker get no word
 * select. */
static void route_ws(bool mic)
{
    esp_rom_gpio_connect_out_signal(I2S_WS, mic ? I2S0I_WS_OUT_IDX : I2S1O_WS_OUT_IDX, false, false);
}
_Static_assert(MIC_I2S == I2S_NUM_0 && SPK_I2S == I2S_NUM_1, "route_ws() names I2S0's RX and I2S1's TX signals");

/* The speaker channel stopped or started without i2s_common's error log
 * when esp_codec_dev has already done it (as muse_audio_power() does). */
static esp_err_t speaker_channel(bool on)
{
    esp_log_level_t lvl = esp_log_level_get("i2s_common");
    esp_log_level_set("i2s_common", ESP_LOG_NONE);
    esp_err_t err = on ? i2s_channel_enable(s_tx) : i2s_channel_disable(s_tx);
    esp_log_level_set("i2s_common", lvl);
    return err;
}

static void audio_mode_rx(void)
{
    if (s_rx_on) return;
    if (speaker_channel(false) == ESP_OK) s_tx_paused = true;
    route_ws(true);
    if (i2s_channel_enable(s_mic_rx) == ESP_OK) s_rx_on = true;
}

static void audio_mode_tx(void)
{
    if (s_rx_on) {
        i2s_channel_disable(s_mic_rx);
        s_rx_on = false;
    }
    route_ws(false);
    if (s_tx_paused) {
        speaker_channel(true);   /* back as it was: closed to rest stays closed */
        s_tx_paused = false;
    }
}

/* Keys Muse's menu needs, from M5Cardputer's 4x14 _key_value_map. */
enum { K_NONE = 0, K_SPACE, K_ENTER, K_ESC, K_UP, K_DOWN, K_LEFT, K_RIGHT };
static const uint8_t KEYMAP[4][14] = {
    /* y=0: ` 1 2 3 4 5 6 7 8 9 0 - = DEL */
    { K_ESC, K_NONE, K_NONE, K_NONE, K_NONE, K_NONE, K_NONE, K_NONE,
      K_NONE, K_NONE, K_NONE, K_NONE, K_NONE, K_NONE },
    /* y=1: TAB q w e r t y u i o p [ ] \ */
    { K_NONE, K_NONE, K_NONE, K_NONE, K_NONE, K_NONE, K_NONE, K_NONE,
      K_NONE, K_NONE, K_NONE, K_NONE, K_NONE, K_NONE },
    /* y=2: FN SHT a s d f g h j k l ; ' ENT */
    { K_NONE, K_NONE, K_NONE, K_NONE, K_NONE, K_NONE, K_NONE, K_NONE,
      K_NONE, K_NONE, K_NONE, K_UP, K_NONE, K_ENTER },
    /* y=3: CTL OPT ALT z x c v b n m , . / SPC */
    { K_NONE, K_NONE, K_NONE, K_NONE, K_NONE, K_NONE, K_NONE, K_NONE,
      K_NONE, K_NONE, K_LEFT, K_DOWN, K_RIGHT, K_SPACE },
};

/* One full 74HC138 scan. Returns a 56-bit mask, bit y*14+x. */
static uint64_t keyboard_scan(void)
{
    uint64_t mask = 0;
    for (int i = 0; i < 8; ++i) {
        gpio_set_level(KEY_OUT_PINS[0], (i >> 0) & 1);
        gpio_set_level(KEY_OUT_PINS[1], (i >> 1) & 1);
        gpio_set_level(KEY_OUT_PINS[2], (i >> 2) & 1);
        esp_rom_delay_us(5); /* let the decoder outputs settle */
        for (int j = 0; j < 7; ++j) {
            if (gpio_get_level(KEY_IN_PINS[j]) == 0) {
                int x = (i > 3) ? KEY_X1[j] : KEY_X2[j];
                int y = 3 - (i > 3 ? i - 4 : i);
                mask |= 1ULL << (y * 14 + x);
            }
        }
    }
    return mask;
}

static esp_err_t keyboard_init(void)
{
    gpio_config_t out = {
        .pin_bit_mask = (1ULL << KEY_OUT_PINS[0]) | (1ULL << KEY_OUT_PINS[1]) |
                        (1ULL << KEY_OUT_PINS[2]),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&out), TAG, "keyboard outputs");
    gpio_config_t in = {
        .pin_bit_mask = 0,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    for (int j = 0; j < 7; ++j) in.pin_bit_mask |= 1ULL << KEY_IN_PINS[j];
    ESP_RETURN_ON_ERROR(gpio_config(&in), TAG, "keyboard inputs");
    gpio_set_level(KEY_OUT_PINS[0], 0);
    gpio_set_level(KEY_OUT_PINS[1], 0);
    gpio_set_level(KEY_OUT_PINS[2], 0);
    return ESP_OK;
}

static esp_err_t init(void)
{
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_talk, TALK_GPIO), TAG, "talk button");
    return keyboard_init();
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    *touch = NULL;
    const ledc_timer_config_t bl_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 256, /* match M5GFX's Cardputer backlight timing */
        .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t bl_ch = {
        .gpio_num = LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
    };
    if (ledc_timer_config(&bl_timer) != ESP_OK || ledc_channel_config(&bl_ch) != ESP_OK) {
        return NULL;
    }

    const spi_bus_config_t bus = {
        .sclk_io_num = LCD_SCLK,
        .mosi_io_num = LCD_MOSI,
        .miso_io_num = GPIO_NUM_NC,
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = LCD_WIDTH * DRAW_BUF_LINES * 2,
    };
    if (spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
        return NULL;
    }
    esp_lcd_panel_io_handle_t io;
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
        return NULL;
    }
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    if (esp_lcd_new_panel_st7789(io, &panel_cfg, &s_panel) != ESP_OK) {
        return NULL;
    }
    if (esp_lcd_panel_reset(s_panel) != ESP_OK ||
        esp_lcd_panel_init(s_panel) != ESP_OK ||
        esp_lcd_panel_invert_color(s_panel, true) != ESP_OK ||
        esp_lcd_panel_swap_xy(s_panel, true) != ESP_OK ||
        esp_lcd_panel_mirror(s_panel, true, false) != ESP_OK ||
        esp_lcd_panel_set_gap(s_panel, 40, 53) != ESP_OK ||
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
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = LCD_WIDTH,
            .ver_res = LCD_HEIGHT,
            .buffer_height = DRAW_BUF_LINES,
            .use_psram = false,
            .require_double_buffer = true,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *disp = esp_lv_adapter_register_display(&disp_cfg);
    if (!disp || esp_lv_adapter_start() != ESP_OK) {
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
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, pct * 1023 / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void panel_sleep(bool sleep)
{
    esp_lcd_panel_disp_sleep(s_panel, sleep);   /* SLPIN/SLPOUT; GRAM is kept */
}

static void display_pause(bool pause)
{
    if (pause) {
        muse_lvgl_hold(MUSE_LVGL_HOLD_SCREEN, true);   /* bounded, shared with video */
    } else {
        muse_lvgl_hold(MUSE_LVGL_HOLD_SCREEN, false);
    }
}

/*
 * Audio: NS4168 speaker on I2S1 (std) and SPM1423 PDM mic on I2S0.
 * The two share GPIO43, so they are never enabled together: the TX
 * channel starts enabled, the PDM RX channel starts disabled, and
 * poll_buttons() switches to RX on talk press and back to TX on
 * talk release. mic_read() therefore normally finds RX already on;
 * it only does a temporary switch for callers outside a talk turn
 * (e.g. the mic self-test), restoring TX before returning.
 * muse_audio drops the PDM DC offset before applying the mic gain.
 */
static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    s_audio_mux = xSemaphoreCreateMutex();
    if (!s_audio_mux) return ESP_ERR_NO_MEM;

    i2s_chan_config_t tx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(SPK_I2S, I2S_ROLE_MASTER);
    tx_chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&tx_chan_cfg, &s_tx, NULL), TAG, "speaker I2S channel");
    i2s_chan_config_t rx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(MIC_I2S, I2S_ROLE_MASTER);
    rx_chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&rx_chan_cfg, NULL, &s_mic_rx), TAG, "microphone I2S channel");

    const i2s_std_config_t tx_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = I2S_BCLK,
            .ws = I2S_WS,
            .dout = I2S_DOUT,
            .din = I2S_GPIO_UNUSED,
        },
    };
    const i2s_pdm_rx_config_t rx_cfg = {
        .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(MUSE_AUDIO_RATE),
        .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .clk = I2S_WS,
            .din = I2S_DIN,
        },
    };
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx, &tx_cfg), TAG, "speaker I2S");
    ESP_RETURN_ON_ERROR(i2s_channel_init_pdm_rx_mode(s_mic_rx, &rx_cfg), TAG, "microphone PDM");
    route_ws(false);   /* the PDM setup took GPIO43: the speaker holds it between talks */
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx), TAG, "speaker I2S enable");
    s_rx_on = false;

    audio_codec_i2s_cfg_t tx_data_cfg = { .port = SPK_I2S, .tx_handle = s_tx };
    const audio_codec_data_if_t *tx_data = audio_codec_new_i2s_data(&tx_data_cfg);
    ESP_RETURN_ON_FALSE(tx_data, ESP_ERR_NO_MEM, TAG, "speaker data interface");
    esp_codec_dev_cfg_t tx_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = NULL, /* NS4168 is a plain amp, no codec chip */
        .data_if = tx_data,
    };
    *spk = esp_codec_dev_new(&tx_dev_cfg);
    *mic = NULL;
    return *spk ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t mic_read(int16_t *mono, size_t frames)
{
    if (!s_audio_mux) return ESP_FAIL;
    if (xSemaphoreTake(s_audio_mux, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_FAIL;
    bool temp_switch = false;
    if (!s_rx_on) {
        /* Outside a talk turn (self-test): switch, read, switch back. */
        temp_switch = true;
        audio_mode_rx();
    }
    size_t bytes_read = 0;
    esp_err_t err = i2s_channel_read(s_mic_rx, mono, frames * sizeof(*mono),
                                     &bytes_read, pdMS_TO_TICKS(1000));
    if (temp_switch) audio_mode_tx();
    xSemaphoreGive(s_audio_mux);
    if (err != ESP_OK) return err;
    return bytes_read == frames * sizeof(*mono) ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

static unsigned poll_buttons(void)
{
    muse_gpio_button_poll(&s_talk);
    unsigned ev = 0;

    /* Debounced 74HC138 scan: the same keys on two polls in a row make a state. */
    static uint64_t raw_prev, stable;
    static int stable_count;
    uint64_t raw = keyboard_scan();
    if (raw == raw_prev) {
        if (stable_count < 2) ++stable_count;
    } else {
        stable_count = 0;
        raw_prev = raw;
    }
    if (stable_count >= 1 && raw != stable) {
        uint64_t pressed = raw & ~stable; /* press edges only for menu keys */
        stable = raw;
        for (int bit = 0; bit < 56; ++bit) {
            if (!(pressed & (1ULL << bit))) continue;
            switch (KEYMAP[bit / 14][bit % 14]) {
            case K_ENTER: ev |= MUSE_BTN_ENTER; break;
            case K_ESC: ev |= MUSE_BTN_ESCAPE; break;
            case K_UP: ev |= MUSE_BTN_UP; break;
            case K_DOWN: ev |= MUSE_BTN_DOWN; break;
            case K_LEFT: ev |= MUSE_BTN_LEFT; break;
            case K_RIGHT: ev |= MUSE_BTN_RIGHT; break;
            default: break;
            }
        }
    }
    s_space = (stable & (1ULL << (3 * 14 + 13))) != 0;

    bool talk = s_talk.pressed || s_space;
    if (talk != s_talk_down) {
        ev |= talk ? MUSE_BTN_TALK_PRESS : MUSE_BTN_TALK_RELEASE;
        s_talk_down = talk;
    }
    /* The shared GPIO43 follows the talk state. The input task must not
     * block: while the voice task holds the lock (a mic read), the switch
     * waits for a later poll. No lock yet (audio_init() hasn't run, or
     * never will): no audio to switch, the keys still work. */
    if (s_audio_mux && xSemaphoreTake(s_audio_mux, 0) == pdTRUE) {
        if (s_talk_down != s_rx_on) {
            if (s_talk_down) audio_mode_rx(); else audio_mode_tx();
        }
        xSemaphoreGive(s_audio_mux);
    }
    return ev;
}

static esp_err_t power_off(void)
{
    set_brightness(0);
    esp_lcd_panel_disp_on_off(s_panel, false);
    /* The v1.1 has a physical power switch, no software power latch.
     * Sleep until GO is pressed; the side switch fully powers it down. */
    while (gpio_get_level(TALK_GPIO) == 0) vTaskDelay(pdMS_TO_TICKS(20));
    esp_sleep_enable_ext0_wakeup(TALK_GPIO, 0);
    esp_deep_sleep_start();
    return ESP_FAIL;
}

/* SAFE mode (muse_board_t.safe_display_off): the backlight off (active high: its PWM's duty 0). */
static void safe_display_off(void)
{
    muse_board_pin_hold(LCD_BL, 0);
}

/* The SAFE key (muse_board_t.safe_key: the way into and out of SAFE): GPIO0 (the talk key), read raw. */
static bool safe_key(void)
{
    return muse_gpio_safe_key(TALK_GPIO, true);
}

static const muse_board_t s_board = {
    .name = "M5Stack Cardputer v1.1",
    .width = LCD_WIDTH,
    .height = LCD_HEIGHT,
    .round = false,
    .touch = false,
    .talk_button = "GO/space",
    .aux_button = "Esc",
    .keyboard = true,
    /* Keyboard controls sit below the screen. */
    .talk_hint = { LV_ALIGN_BOTTOM_RIGHT, -14, -4 },
    .aux_hint = { LV_ALIGN_BOTTOM_LEFT, 15, -4 },
    .frame_ms = 40,
    .init = init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .safe_display_off = safe_display_off,
    .panel_sleep = panel_sleep,
    .display_pause = display_pause,
    .audio_init = audio_init,
    .mic_read = mic_read,
    .mic_slot = 0,              /* one mic, mono PDM */
    .poll_buttons = poll_buttons,
    .power_off = power_off,
    .safe_key = safe_key,
};

/* Home Link's app_main starts Muse with this board (main/main.c). */
const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
