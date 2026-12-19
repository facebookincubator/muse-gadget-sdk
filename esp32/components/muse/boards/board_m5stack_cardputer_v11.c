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
 *   speaker's word-select and the mic's PDM clock, so the two are
 *   never enabled at once: the pin follows whichever the voice task
 *   uses, as on the Core2 (a mic read takes it and the mic stays on
 *   across reads, a speaker write takes it back once the speaker's
 *   queued sound has played; see use_mic/use_speaker below). M5Unified
 *   hands the pin over by setting up the I2S driver again each time.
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
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "soc/gpio_sig_map.h"

#include "muse_adapter_draw.h"
#include "muse_audio.h"
#include "muse_board.h"
#include "muse_mem.h"
#include "muse_lvgl_hold.h"
#include "muse_press_order.h"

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
static bool s_space, s_talk_down, s_talk_by_space;   /* Space held; a talk turn held, and Space's (else GO's) */

/* Who has GPIO43, under s_audio_lock: mic reads and speaker writes come
 * from the voice task, esp_codec_dev's open and close (spk_enable) maybe
 * from another. The board owns both channels; esp_codec_dev reaches the
 * speaker only through spk_enable/spk_write. */
static i2s_chan_handle_t s_tx, s_mic_rx;
static bool s_tx_on, s_rx_on;
static int64_t s_tx_ring_us;     /* the speaker's DMA ring, end to end */
static int64_t s_tx_played_us;   /* when what's been written to the speaker will have played */
static SemaphoreHandle_t s_audio_lock;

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

/* The speaker stops: first what's been written plays out, since disabling
 * the channel drops it and a later start would play what was left. With
 * the lock. */
static void speaker_off(void)
{
    if (!s_tx_on) return;
    int64_t left = s_tx_played_us - esp_timer_get_time();
    if (left > 0) vTaskDelay(pdMS_TO_TICKS(left / 1000) + 1);
    i2s_channel_disable(s_tx);
    s_tx_on = false;
}

/* With the lock: the mic has GPIO43 and is on. */
static esp_err_t use_mic(void)
{
    if (s_rx_on) return ESP_OK;
    speaker_off();
    route_ws(true);
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_mic_rx), TAG, "mic on");
    s_rx_on = true;
    return ESP_OK;
}

/* With the lock: the speaker has GPIO43 and is on. */
static esp_err_t use_speaker(void)
{
    if (s_tx_on) return ESP_OK;
    if (s_rx_on) {
        i2s_channel_disable(s_mic_rx);
        s_rx_on = false;
    }
    route_ws(false);
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx), TAG, "speaker on");
    s_tx_on = true;
    return ESP_OK;
}

/* esp_codec_dev's open (nothing until a write takes the pin) and close to
 * rest: both channels stop, as a codec's would (muse_audio has no mic
 * codec to close here). */
static int spk_enable(const audio_codec_data_if_t *h, esp_codec_dev_type_t type, bool on)
{
    (void)h;
    (void)type;
    if (!on) {
        xSemaphoreTake(s_audio_lock, portMAX_DELAY);
        speaker_off();
        if (s_rx_on) {
            i2s_channel_disable(s_mic_rx);
            s_rx_on = false;
        }
        xSemaphoreGive(s_audio_lock);
    }
    return ESP_CODEC_DEV_OK;
}

static int spk_write(const audio_codec_data_if_t *h, uint8_t *data, int size)
{
    (void)h;
    xSemaphoreTake(s_audio_lock, portMAX_DELAY);
    size_t wrote = 0;
    esp_err_t err = use_speaker();
    if (err == ESP_OK) {
        err = i2s_channel_write(s_tx, data, size, &wrote, pdMS_TO_TICKS(1000));
    }
    if (wrote) {
        /* A write fills the buffers DMA has just sent, so its last samples
         * play once DMA has gone round the ring again (i2s_common.c). */
        s_tx_played_us = esp_timer_get_time() + s_tx_ring_us;
    }
    xSemaphoreGive(s_audio_lock);
    return err == ESP_OK && wrote == (size_t)size ? ESP_CODEC_DEV_OK : ESP_CODEC_DEV_WRITE_FAIL;
}

/* Keys Muse's menu needs, from M5Cardputer's 4x14 _key_value_map. */
enum { K_NONE = 0, K_SPACE, K_ENTER, K_ESC, K_UP, K_DOWN, K_LEFT, K_RIGHT, K_COUNT };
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
 * Audio: NS4168 speaker on I2S1 (std) and SPM1423 PDM mic on I2S0, set
 * up once and both left off; GPIO43 goes to whichever the voice task
 * uses next (use_mic/use_speaker). The speaker is esp_codec_dev's,
 * through spk_enable/spk_write; the mic is read through mic_read, and
 * muse_audio applies the gain and its high-pass to what it returns.
 */
static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    s_audio_lock = xSemaphoreCreateMutex();
    if (!s_audio_lock) return ESP_ERR_NO_MEM;

    i2s_chan_config_t tx_chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(SPK_I2S, I2S_ROLE_MASTER);
    tx_chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&tx_chan_cfg, &s_tx, NULL), TAG, "speaker I2S channel");
    s_tx_ring_us = (int64_t)tx_chan_cfg.dma_desc_num * tx_chan_cfg.dma_frame_num * 1000000 / MUSE_AUDIO_RATE;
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
    route_ws(false);   /* the PDM setup took GPIO43 */

    static const audio_codec_data_if_t spk_if = { .enable = spk_enable, .write = spk_write };
    esp_codec_dev_cfg_t tx_dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = NULL, /* NS4168 is a plain amp, no codec chip */
        .data_if = &spk_if,
    };
    *spk = esp_codec_dev_new(&tx_dev_cfg);
    *mic = NULL;
    return *spk ? ESP_OK : ESP_ERR_NO_MEM;
}

/* The mic keeps GPIO43 from one read to the next, so back-to-back reads
 * (pre-roll, a note, its tail after release) lose nothing between them. */
static esp_err_t mic_read(int16_t *mono, size_t frames)
{
    if (!s_audio_lock) return ESP_FAIL;
    xSemaphoreTake(s_audio_lock, portMAX_DELAY);
    size_t bytes_read = 0;
    esp_err_t err = use_mic();
    if (err == ESP_OK) {
        err = i2s_channel_read(s_mic_rx, mono, frames * sizeof(*mono), &bytes_read, pdMS_TO_TICKS(1000));
    }
    xSemaphoreGive(s_audio_lock);
    if (err != ESP_OK) return err;
    return bytes_read == frames * sizeof(*mono) ? ESP_OK : ESP_ERR_INVALID_SIZE;
}

static unsigned poll_buttons(void)
{
    /* Debounced 74HC138 scan, key by key: a key's state changes once it reads
     * the same on two polls in a row, whatever the other keys do, so a press
     * is reported within two polls of settling (another key bouncing or held
     * changing can't postpone it). Each key that confirms, dismisses, or talks
     * (Enter, Escape, Space) counts from its own last sample that read it up
     * with its debounced state up, the showing read before the scan
     * (muse_press_order.h): a key still debouncing across a new showing, or
     * bouncing up mid-press without settling up, gets no up evidence from it. */
    static uint64_t raw_prev, stable;
    static uint32_t key_up_seq[K_COUNT];
    static bool go_due;   /* GO's press, held back from a poll that reported Space's */
    uint32_t seq = muse_link_prompt_seq();
    uint64_t raw = keyboard_scan();
    uint64_t settled = ~(raw ^ raw_prev);
    uint64_t next = (stable & ~settled) | (raw & settled);
    raw_prev = raw;
    uint64_t pressed = next & ~stable;   /* press edges */
    stable = next;

    bool space_was = s_space;
    s_space = (stable & (1ULL << (3 * 14 + 13))) != 0;
    bool space_press = s_space && !space_was;
    unsigned ev = 0;

    if (pressed) {
        for (int bit = 0; bit < 56; ++bit) {
            if (!(pressed & (1ULL << bit))) continue;
            uint8_t k = KEYMAP[bit / 14][bit % 14];
            unsigned btn = 0;
            switch (k) {
            case K_ENTER: btn = MUSE_BTN_ENTER; break;
            case K_ESC: btn = MUSE_BTN_ESCAPE; break;
            case K_UP: btn = MUSE_BTN_UP; break;
            case K_DOWN: btn = MUSE_BTN_DOWN; break;
            case K_LEFT: btn = MUSE_BTN_LEFT; break;
            case K_RIGHT: btn = MUSE_BTN_RIGHT; break;
            default: break;
            }
            if (!btn) continue;
            if (k == K_ENTER || k == K_ESC) {
                muse_input_press_seen_up(key_up_seq[k]);
                ev |= muse_input_press_seen_for(btn);
            } else {
                ev |= btn;
            }
        }
    }
    if (space_press) {
        muse_input_press_seen_up(key_up_seq[K_SPACE]);
        muse_input_press_seen_for(MUSE_BTN_TALK_PRESS);
    }

    for (int bit = 0; bit < 56; ++bit) {
        uint8_t k = KEYMAP[bit / 14][bit % 14];
        if (k == K_NONE) continue;
        if (!(stable & (1ULL << bit)) && !(raw & (1ULL << bit))) {
            key_up_seq[k] = seq;
        }
    }

    /* GO and Space both talk. A poll reports one talk press, counted from its
     * own key's evidence: in a poll that reports Space's press, GO's waits for
     * the next poll and comes then, from GO's own last read up (s_talk.up_seq,
     * untouched while it is held). */
    unsigned go_edges = muse_gpio_button_poll(&s_talk);
    if (go_edges & MUSE_BTN_TALK_RELEASE) {
        go_due = false;
    } else if (go_edges & MUSE_BTN_TALK_PRESS) {
        go_due = true;
    }
    bool go_press = go_due && !space_press;
    if (go_press && !(go_edges & MUSE_BTN_TALK_PRESS)) {
        muse_input_press_seen_up(s_talk.up_seq);   /* a press Space's held back: up at its own last read up */
    }
    muse_input_press_seen_for(go_press ? MUSE_BTN_TALK_PRESS : 0);   /* the talk key's own evidence, or no one's */
    if (go_press) {
        go_due = false;
    }

    /* A press of one while the other holds talk hands talk to it: the held
     * press is let go first, in this poll, so the new press counts from its own
     * key's evidence and a hold never hides it. The turn is then the new
     * press's: its release ends it, and the other key's, still held, ends
     * nothing. */
    if (go_press || space_press) {
        ev |= s_talk_down ? MUSE_BTN_TALK_RELEASE | MUSE_BTN_TALK_PRESS : MUSE_BTN_TALK_PRESS;
        s_talk_down = true;
        s_talk_by_space = space_press;
    } else if (s_talk_down && !(s_talk_by_space ? s_space : s_talk.pressed)) {
        ev |= MUSE_BTN_TALK_RELEASE;
        s_talk_down = false;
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
    .i2s_ready_at_init = true,  /* audio_init: both channels' DMA buffers, the speaker 16-bit stereo at the defaults */
    .poll_buttons = poll_buttons,
    .power_off = power_off,
    .safe_key = safe_key,
};

/* Home Link's app_main starts Muse with this board (main/main.c). */
const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
