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
 * Waveshare ESP32-S3-Touch-AMOLED-2.16: 480x480 CO5300 AMOLED with CST9220
 * touch, ES8311 speaker + ES7210 dual mic, AXP2101 PMU, PCF85063 RTC.
 * KEY3 (GPIO18, active low, board pull-up) is talk; BOOT (GPIO0) is aux.
 * PWR reaches only the PMU, so its key edges are latched over I2C and mapped
 * to talk as well. Schematic-checked: the PMU IRQ line is not wired to the
 * ESP32 (I2C polling still works), DCDC1=VCC3V3, ALDO1=A3V3 (codecs).
 */

#include "esp_err.h" /* this BSP's display.h uses esp_err_t without including it */

#include "bsp/display.h"
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_lcd_panel_io.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "muse_board.h"
#include "muse_lcd_bands.h"
#include "muse_lcd_touch_read.h"
#include "muse_mem.h"
#include "muse_pmu.h"
#include "muse_lvgl_hold.h"

static const char *TAG = "board";

#define DRAW_BUF_LINES 118 /* four bands to the screen (muse_lcd_bands.h) */
#define LCD_CHUNK_BYTES (BSP_LCD_H_RES * 8 * 2)

#define KEY_GPIO GPIO_NUM_18 /* KEY3, active low with the board's pull-up */
#define PMU_KEY_EVERY 2      /* poll the PMU over I2C every 20 ms */

static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_touch_handle_t s_tp;
static muse_gpio_button_t s_key, s_boot;

static esp_err_t init(void)
{
    ESP_RETURN_ON_ERROR(bsp_i2c_init(), TAG, "i2c init");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_key, KEY_GPIO), TAG, "key button");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_boot, GPIO_NUM_0), TAG, "boot button");

    /* PWR reaches only the PMU: latch its key IRQs and poll them over I2C.
     * Drain the latch; the press that turned the board on may still be held. */
    esp_err_t err = muse_pmu_init(bsp_i2c_get_handle(), true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PMU unavailable (%s): battery status disabled", esp_err_to_name(err));
        return ESP_OK;
    }
    (void)muse_pmu_poll_key();
    /* PWR talks: the 10 s hold-off back on, whatever a reset in a held talk
     * left (a 16 s shutdown cleared then stays off, the datasheet default). */
    (void)muse_pmu_set_key_shutdown(true);   /* logs if it can't */

    /* Only DCDC1 (VCC3V3) and ALDO1 (A3V3, for the codecs) feed anything; the
     * schematic leaves the rest unconnected. Waveshare's AXP2101 example and
     * xiaozhi's board turn them off too. */
    err = muse_pmu_keep_rails(BIT(0), BIT(0));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "unused rails left on (%s)", esp_err_to_name(err));
    }
    return ESP_OK;
}

/* The CO5300 needs even-aligned update windows. */
static void round_area(lv_event_t *e)
{
    lv_area_t *a = lv_event_get_param(e);
    a->x1 &= ~1;
    a->y1 &= ~1;
    a->x2 |= 1;
    a->y2 |= 1;
}

/*
 * bsp_display_start(), less its draw buffers: the BSP's are PSRAM, and every
 * flush from them needs a fresh 46 KB internal DMA bounce buffer, which can't
 * be had once Wi-Fi and BLE are up. The bands go out through two fixed 7 KB
 * internal buffers instead; 9 KB ones left 1 KB free while Wi-Fi joined.
 */
static lv_display_t *display_start(lv_indev_t **touch)
{
    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.task_core_id = MUSE_UI_CORE;
    adapter_cfg.task_priority = MUSE_UI_PRIORITY;
    if (esp_lv_adapter_init(&adapter_cfg) != ESP_OK) {
        return NULL;
    }

    esp_lcd_panel_handle_t panel;
    const bsp_display_config_t panel_cfg = {
        .max_transfer_sz = LCD_CHUNK_BYTES,
    };
    if (bsp_display_new(&panel_cfg, &panel, &s_io) != ESP_OK) {
        return NULL;
    }

    const esp_lv_adapter_display_config_t disp_cfg = {
        .panel = panel,
        .panel_io = s_io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = BSP_LCD_H_RES,
            .ver_res = BSP_LCD_V_RES,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *disp = muse_lcd_bands_register(disp_cfg, DRAW_BUF_LINES, LCD_CHUNK_BYTES);
    if (!disp) {
        return NULL;
    }
    lv_display_add_event_cb(disp, round_area, LV_EVENT_INVALIDATE_AREA, NULL);

    /* As the BSP's own bsp_display_start() maps touch at ROTATE_0. */
    const bsp_display_cfg_t touch_cfg = {
        .touch_flags = { .swap_xy = 1, .mirror_y = 1 },
    };
    if (bsp_touch_new(&touch_cfg, &s_tp) != ESP_OK) {
        return NULL;
    }

    esp_lv_adapter_touch_config_t tp_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, s_tp);
    tp_cfg.callbacks.custom_touch_read = muse_lcd_touch_read;   /* a failed read is no lift */
    *touch = esp_lv_adapter_register_touch(&tp_cfg);
    if (!*touch || esp_lv_adapter_start() != ESP_OK) {
        return NULL;
    }
    return disp;
}

static bool display_lock(int timeout_ms)
{
    return esp_lv_adapter_lock(timeout_ms) == ESP_OK;
}

static void send_brightness(void *level)
{
    /* CO5300 "write display brightness" (0x51), as the BSP sends it. */
    esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x51 << 8), level, 1);
}

static void set_brightness(int pct)
{
    uint8_t level = (uint8_t)(pct * 255 / 100);
    muse_lcd_bands_run(send_brightness, &level);
}

static void send_sleep(void *sleep)
{
    esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | ((*(bool *)sleep ? 0x10 : 0x11) << 8), NULL, 0);
}

/* Plain SLPIN/SLPOUT over the QSPI command path. The driver's own sleep also
 * enters deep standby, whose wake pulses the reset line; panel (GPIO39) and
 * touch (GPIO40) resets are separate lines here. */
static void panel_sleep(bool sleep)
{
    muse_lcd_bands_run(send_sleep, &sleep);
    vTaskDelay(pdMS_TO_TICKS(120)); /* settle before the next command */
}

/*
 * Screen off: LVGL stops, and the touch controller is put to sleep with the
 * CST9217's deep-sleep command (0xD1 0x05, as on the 1.75C), where it only
 * answers its reset line (GPIO40).
 */
static void display_pause(bool pause)
{
    if (pause) {
        muse_lvgl_hold(MUSE_LVGL_HOLD_SCREEN, true);   /* bounded, shared with video */
        esp_lcd_panel_io_tx_param(s_tp->io, 0xD1, (uint8_t[]){ 0x05 }, 1);
    } else {
        gpio_set_level(BSP_LCD_TOUCH_RST, 0);
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level(BSP_LCD_TOUCH_RST, 1);
        vTaskDelay(pdMS_TO_TICKS(50)); /* as the driver waits after its reset */
        muse_lvgl_hold(MUSE_LVGL_HOLD_SCREEN, false);
    }
}

static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    *spk = bsp_audio_codec_speaker_init();
    *mic = bsp_audio_codec_microphone_init();
    return *spk && *mic ? ESP_OK : ESP_FAIL;
}

static void set_mic_gain(esp_codec_dev_handle_t mic, int db)
{
    /* ES7210 PGA steps are 3 dB; snap so the UI shows what's applied. */
    db = (db / 3) * 3;
    /* esp_codec_dev rounds 33 dB down to 30; the next real step up is 34.5. */
    esp_codec_dev_set_in_gain(mic, db == 33 ? 34.5f : (float)db);
}

/* KEY3 and PWR both talk. A poll reports one talk press, counted from its own key's evidence: in a poll that reads a
 * PWR press, a KEY3 press waits for the next poll and comes then, from KEY3's own last read up. A press of either takes
 * the turn (one held is let go first), and the turn ends at its holder's release: the other key's, still held, ends
 * nothing. A PWR click takes the turn and lets it go at the next poll. */
static unsigned poll_buttons(void)
{
    enum { TURN_NONE, TURN_KEY3, TURN_PWR, TURN_CLICK };
    static unsigned tick;
    static bool key_held, pwr_held, key_due;
    static int owner;   /* who holds the turn (TURN_CLICK: PWR's click, let go at this poll) */
    bool pwr_press = false, pwr_click = false;
    /* PWR only reaches the PMU, as on the 1.75. Read first: its press has evidence only from this read. */
    if (muse_pmu_key_due(&tick, PMU_KEY_EVERY)) {
        unsigned pmu = muse_pmu_poll_key();
        pwr_press = pmu & MUSE_PMU_KEY_PRESS;
        muse_input_press_seen_for(pwr_press ? MUSE_BTN_TALK_PRESS : 0);
        if ((pmu & (MUSE_PMU_KEY_PRESS | MUSE_PMU_KEY_RELEASE)) == (MUSE_PMU_KEY_PRESS | MUSE_PMU_KEY_RELEASE)) {
            /* Both edges in one read: a whole press since the last (a click between PMU reads, or while
             * wait_buttons slept on KEY3 and BOOT); or, held at the last read, its release, a new press and that
             * one's release too (a new press still down comes at the next read: muse_pmu_poll_key). Either way PWR
             * counts as up after it, a click: a
             * press and its release, a tap, as a quick KEY3 tap is. Held at the last read, its turn ends and the new
             * press takes the turn and lets it go at the next poll, so a turn never stays open with PWR up (one
             * still held talks again at its next press). */
            pwr_click = true;
            pwr_held = false;
        } else if (pwr_press) {
            pwr_held = true;
        } else if (pmu & MUSE_PMU_KEY_RELEASE) {
            pwr_held = false;
        }
        /* A talk can outlast the PMU's hold-off: held, PWR mustn't power off. */
        if (pmu & (MUSE_PMU_KEY_PRESS | MUSE_PMU_KEY_RELEASE))
            (void)muse_pmu_set_key_shutdown(!pwr_held);   /* logs if it can't */
    }
    unsigned key = muse_gpio_button_poll(&s_key);
    if (key & MUSE_BTN_TALK_RELEASE) {
        key_held = key_due = false;
    } else if (key & MUSE_BTN_TALK_PRESS) {
        key_due = true;
    }
    bool key_press = key_due && !pwr_press;
    if (key_press && !(key & MUSE_BTN_TALK_PRESS)) {
        muse_input_press_seen_up(s_key.up_seq);   /* a press a PWR press held back: up at its own last read up */
    }
    muse_input_press_seen_for(key_press ? MUSE_BTN_TALK_PRESS : 0);   /* or no one's: a press held back */
    if (key_press) {
        key_held = true;
        key_due = false;
    }
    unsigned edges = muse_input_press_seen_for(muse_gpio_button_poll(&s_boot) << 2); /* BOOT is aux */
    /* A press of one while the other holds talk hands talk to it: the held press is let go first, in this poll, so
     * the new press counts from its own key's evidence and a hold never hides it. */
    int from = pwr_press ? (pwr_click ? TURN_CLICK : TURN_PWR) : key_press ? TURN_KEY3 : TURN_NONE;
    if (from == TURN_CLICK && owner == TURN_NONE) {
        edges |= MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE;   /* PWR's click, with nothing held: a tap */
    } else if (from != TURN_NONE) {
        edges |= owner != TURN_NONE ? MUSE_BTN_TALK_RELEASE | MUSE_BTN_TALK_PRESS : MUSE_BTN_TALK_PRESS;
        owner = from;
    } else if (owner == TURN_CLICK || (owner == TURN_KEY3 && !key_held) || (owner == TURN_PWR && !pwr_held)) {
        edges |= MUSE_BTN_TALK_RELEASE;
        owner = TURN_NONE;
    }
    return edges;
}

static void wait_buttons(int timeout_ms)
{
    /* The PMU's IRQ line isn't wired to the ESP32, so PWR can't wake the chip
     * from light sleep; the PMU handles power on/off itself. */
    muse_gpio_buttons_wait((muse_gpio_button_t *const[]){ &s_key, &s_boot }, 2, timeout_ms);
}

/* SAFE mode (muse_board_t.safe_display_off): the AMOLED held in reset (it drops its frame and stays dark; no backlight). */
static void safe_display_off(void)
{
    muse_board_pin_hold(BSP_LCD_RST, 0);   /* GPIO39 (its BSP 2.0.1) */
}

/* The SAFE key (muse_board_t.safe_key: the way into and out of SAFE): KEY3 (GPIO18, the talk key), read raw. */
static bool safe_key(void)
{
    return muse_gpio_safe_key(KEY_GPIO, true);
}

static const muse_board_t s_board = {
    .name = "Waveshare ESP32-S3-Touch-AMOLED-2.16",
    .oled = true,   /* self-lit panel: Appearance defaults to Dark */
    .width = BSP_LCD_H_RES, .height = BSP_LCD_V_RES, .round = false, .touch = true, .diagonal_in = 2.16f,
    .talk_button = "key", .aux_button = "boot",
    /* The buttons are on the top edge: BOOT, PWR, KEY3 from the left, seen from
     * the front. Icons sit between the edge and the ring, under KEY3 and BOOT. */
    .talk_hint = { LV_ALIGN_TOP_MID, 113, 6 },
    .aux_hint = { LV_ALIGN_TOP_MID, -113, 6 },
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
    .mic_slot = -1,
    .set_mic_gain = set_mic_gain,
    .poll_buttons = poll_buttons,
    .wait_buttons = wait_buttons,
    .read_power = muse_pmu_read_power,
    .charged = MUSE_CHARGED_DONE,   /* the AXP2101's charge-done state */
    .power_off = muse_pmu_power_off,
    .safe_key = safe_key,
};

/* Home Link's app_main starts Muse with this board (main/main.c). */
const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
