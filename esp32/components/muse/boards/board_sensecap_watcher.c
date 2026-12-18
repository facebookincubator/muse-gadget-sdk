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
 * Seeed SenseCAP Watcher: ESP32-S3 with 8 MB PSRAM, round 412 px SPD2010 LCD
 * on QSPI with built-in touch, ES8311 speaker and ES7243E (older units:
 * ES7243) mic, and a wheel in the top-right corner: a rotary encoder on GPIOs
 * with its push on a PCA9535 expander. The expander also switches the power
 * rails and reads the charger. The wheel's push powers the board on, and the
 * firmware then holds the system rail. The Himax camera rail stays off until
 * a capture request or live preview; the SD card and Grove rails stay off.
 * Pins follow Seeed's sensecap-watcher BSP
 * (SenseCAP-Watcher-Firmware) and xiaozhi-esp32's sensecap-watcher board.
 */
#include <stdlib.h>
#include <string.h>

#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/ledc.h"
#include "driver/pulse_cnt.h"
#include "driver/rtc_io.h"
#include "driver/spi_master.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_io_interface.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_spd2010.h"
#include "esp_lcd_touch_spd2010.h"
#include "esp_log.h"
#include "esp_rom_gpio.h"
#include "esp_lv_adapter.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "muse_audio.h"
#include "muse_audio_dma.h"
#include "muse_board.h"
#include "muse_press_order.h"
#include "muse_touch_cache.h"
#include "muse_lcd_touch_report.h"
#include "muse_settings.h"
#include "muse_lcd_bands.h"
#include "muse_lvgl_hold.h"
#include "muse_mem.h"
#if CONFIG_MUSE_POWER_TEST
#include "boards/muse_power_test_board.h"

/* Board-owned descriptors: host tests compile this exact block as well. */
#define STATE(id, note, load, mhz, bl, amp) { id, note, load, mhz, bl, amp, 0, 1000, MUSE_PTEST_CODEC_KEEP, "other", "" }
static const muse_ptest_state_t s_matrix[] = {
    STATE("baseline_pre", "radio-off, codecs uninitialized/closed, LCD+ADC rail off, DFS + automatic light sleep", MUSE_PTEST_IDLE, 0, -1, false),
    STATE("cpu_fixed_40_idle", "fixed CPU clock, idle (not a busy loop)", MUSE_PTEST_IDLE, 40, -1, false),
    STATE("cpu_fixed_80_idle", "fixed CPU clock, idle", MUSE_PTEST_IDLE, 80, -1, false),
    STATE("cpu_fixed_160_idle", "fixed CPU clock, idle", MUSE_PTEST_IDLE, 160, -1, false),
    STATE("cpu_fixed_240_idle", "fixed CPU clock, idle", MUSE_PTEST_IDLE, 240, -1, false),
    STATE("baseline_cpu_post", "paired DFS baseline after fixed clocks", MUSE_PTEST_IDLE, 0, -1, false),
    STATE("lcd_rail_off_pre", "LCD and touch rail off, fixed 80MHz", MUSE_PTEST_IDLE, 80, -1, false),
    STATE("lcd_black_bl_0", "LCD rail on, static black, backlight 0%, no LVGL/touch task", MUSE_PTEST_LCD, 80, 0, false),
    STATE("lcd_black_bl_25", "LCD rail on, static black, backlight 25%", MUSE_PTEST_LCD, 80, 25, false),
    STATE("lcd_black_bl_50", "LCD rail on, static black, backlight 50%", MUSE_PTEST_LCD, 80, 50, false),
    STATE("lcd_black_bl_100", "LCD rail on, static black, backlight 100%", MUSE_PTEST_LCD, 80, 100, false),
    STATE("lcd_rail_off_post", "paired LCD rail-off after brightness sequence", MUSE_PTEST_IDLE, 80, -1, false),
    STATE("codecs_closed_pre", "always-powered codec rail, no initialized I2S yet or codecs closed", MUSE_PTEST_IDLE, 80, -1, false),
    STATE("codecs_open_amp_off", "16kHz stereo-slot codecs open, I2S clocks on, no drain, amp off", MUSE_PTEST_CODECS_IDLE, 80, -1, false),
    STATE("codecs_open_amp_on", "same codecs and I2S, amp enabled, no playback", MUSE_PTEST_CODECS_IDLE, 80, -1, true),
    STATE("mic_capture_16k", "16kHz stereo I2S drained/discarded, right-slot mic, 0dB gain, amp off", MUSE_PTEST_MIC, 80, -1, false),
    STATE("sine_1k_minus18dbfs", "1kHz sine -18dBFS peak, volume 25/100, 16kHz stereo slots", MUSE_PTEST_SINE, 80, -1, true),
    STATE("codecs_closed_post", "paired baseline after codec close and I2S stop", MUSE_PTEST_IDLE, 80, -1, false),
    STATE("adc_divider_rail_on", "battery divider enabled, no ADC sampling", MUSE_PTEST_ADC_RAIL, 80, -1, false),
    STATE("adc_sample_1hz", "battery divider enabled, calibrated 8-sample reading once/second", MUSE_PTEST_ADC_SAMPLE, 80, -1, false),
    STATE("adc_divider_off_post", "paired ADC rail-off baseline", MUSE_PTEST_IDLE, 80, -1, false),
    STATE("wifi_scanning", "unassociated active scans, no credentials/NVS; completed scans counted", MUSE_PTEST_WIFI_SCAN, 80, -1, false),
    STATE("wifi_associated_idle", "skipped: no known AP credentials; never load production NVS", MUSE_PTEST_UNSUPPORTED, 80, -1, false),
    STATE("ble_advertising", "skipped: standalone NimBLE lifecycle not characterized; controller never initialized", MUSE_PTEST_UNSUPPORTED, 80, -1, false),
    STATE("camera_capture", "skipped: coprocessor/SSCMA lifecycle excluded from minimum sweep; AI rail stays off", MUSE_PTEST_UNSUPPORTED, 80, -1, false),
    STATE("deep_sleep_timer", "skipped: no deep-sleep reset or auto-resume in this sweep; use measured automatic light sleep", MUSE_PTEST_UNSUPPORTED, 0, -1, false),
    STATE("baseline_post", "radio-off resting, LCD+ADC+amp+AI off, codecs closed, DFS + automatic light sleep", MUSE_PTEST_IDLE, 0, -1, false),
};
#define MATRIX_COUNT (sizeof(s_matrix) / sizeof(s_matrix[0]))
_Static_assert(MATRIX_COUNT * MUSE_PTEST_MAX_REPEATS <= MUSE_PTEST_MAX_RECORDS, "result capacity");

#define SLEEP_STATE(id, note, knobs, codec, role, group, poll, load) \
    { id, note, load, 0, -1, false, knobs, poll, codec, role, group }
#define BEST_KNOBS (MUSE_PTEST_I2S_LOW | MUSE_PTEST_UART_HIZ | MUSE_PTEST_RGB_LOW | MUSE_PTEST_PULLS_OFF | MUSE_PTEST_UNUSED_HIZ | MUSE_PTEST_GPIO_ISOLATE | MUSE_PTEST_CPU_PD)
static const muse_ptest_state_t s_sleep_matrix[] = {
    SLEEP_STATE("cold_ref", "untouched codec and I2S state; cold means no audio constructor has run", 0, MUSE_PTEST_CODEC_COLD, "other", "", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("cold_i2s_low", "cold codec, I2S outputs low and DIN pulldown; reference for hiz", MUSE_PTEST_I2S_LOW, MUSE_PTEST_CODEC_COLD, "ref", "cold", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("cold_i2s_hiz", "cold codec, I2S pads floating", MUSE_PTEST_I2S_HIZ, MUSE_PTEST_CODEC_COLD, "variant", "cold", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("cold_i2s_low_b", "paired cold I2S-low reference", MUSE_PTEST_I2S_LOW, MUSE_PTEST_CODEC_COLD, "ref", "cold", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("codec_initialized", "audio constructors only, never stream-opened; ADC constructor powers ADC; I2S stopped", 0, MUSE_PTEST_CODEC_INITIALIZED, "other", "", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("codec_suspended", "16kHz codecs opened then closed; shutdown registers checked; always-on codec rail", 0, MUSE_PTEST_CODEC_SUSPENDED, "other", "", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("warm_ref", "warm baseline_post policy; no parking knobs", 0, MUSE_PTEST_CODEC_KEEP, "ref", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("uart_hiz", "UART0 floating only without VBUS; rerouted immediately on USB", MUSE_PTEST_UART_HIZ, MUSE_PTEST_CODEC_KEEP, "variant", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("warm_ref_2", "paired warm reference", 0, MUSE_PTEST_CODEC_KEEP, "ref", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("rgb_low", "GPIO40 DIN driven low; powered LED is not rail-off", MUSE_PTEST_RGB_LOW, MUSE_PTEST_CODEC_KEEP, "variant", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("warm_ref_3", "paired warm reference", 0, MUSE_PTEST_CODEC_KEEP, "ref", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("pulls_off", "internal I2C0/EXP_INT pulls off; external pulls retained; knob pads hiz, no wake", MUSE_PTEST_PULLS_OFF, MUSE_PTEST_CODEC_KEEP, "variant", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("warm_ref_4", "paired warm reference", 0, MUSE_PTEST_CODEC_KEEP, "ref", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("unused_hiz", "unowned Himax/shared SD pads floating, both rails off", MUSE_PTEST_UNUSED_HIZ, MUSE_PTEST_CODEC_KEEP, "variant", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("warm_ref_5", "paired warm reference", 0, MUSE_PTEST_CODEC_KEEP, "ref", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("gpio_isolate", "sleep-pad isolation, LCD/touch rail-off outputs stay low", MUSE_PTEST_GPIO_ISOLATE, MUSE_PTEST_CODEC_KEEP, "variant", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("warm_ref_6", "paired warm reference", 0, MUSE_PTEST_CODEC_KEEP, "ref", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("cpu_pd", "CPU retention power-down permitted; other vetoes/eligibility still apply", MUSE_PTEST_CPU_PD, MUSE_PTEST_CODEC_KEEP, "variant", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("warm_ref_7", "paired warm reference", 0, MUSE_PTEST_CODEC_KEEP, "ref", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("best_combined", "all safe sleep knobs, I2S low", BEST_KNOBS, MUSE_PTEST_CODEC_KEEP, "variant", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("warm_ref_8", "paired warm reference", 0, MUSE_PTEST_CODEC_KEEP, "ref", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("best_combined_b", "repeat best-combined variant", BEST_KNOBS, MUSE_PTEST_CODEC_KEEP, "variant", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("best_poll_5s", "best-combined with five-second VBUS poll; boundary timers remain", BEST_KNOBS, MUSE_PTEST_CODEC_KEEP, "variant", "warm", 5000, MUSE_PTEST_IDLE),
    /* Final A closes both late B variants; explicitly requested for A/B/A. */
    SLEEP_STATE("warm_ref_9", "final paired warm reference for best-combined-b and five-second polling", 0, MUSE_PTEST_CODEC_KEEP, "ref", "warm", 1000, MUSE_PTEST_IDLE),
    SLEEP_STATE("deep_sleep_timer", "timer-only reset, sleep-pad isolation; no held I2S/RGB outputs", MUSE_PTEST_GPIO_ISOLATE, MUSE_PTEST_CODEC_SUSPENDED, "other", "", 0, MUSE_PTEST_DEEP_SLEEP),
    SLEEP_STATE("deep_sleep_timer_held", "timer-only reset; I2S outputs and RGB low held across deep sleep", MUSE_PTEST_GPIO_ISOLATE | MUSE_PTEST_I2S_LOW | MUSE_PTEST_RGB_LOW | MUSE_PTEST_GPIO_HOLD, MUSE_PTEST_CODEC_SUSPENDED, "other", "", 0, MUSE_PTEST_DEEP_SLEEP),
};
#define SLEEP_MATRIX_COUNT (sizeof(s_sleep_matrix) / sizeof(s_sleep_matrix[0]))
_Static_assert(SLEEP_MATRIX_COUNT <= MUSE_PTEST_MAX_RECORDS, "sleep result capacity");

const char *muse_ptest_board_name(void) { return "Seeed SenseCAP Watcher"; }

const muse_ptest_state_t *muse_ptest_board_matrix(const char *name, size_t *count)
{
    if (count) { *count = 0; }
    if (name && !strcmp(name, "peripheral")) {
        if (count) { *count = MATRIX_COUNT; }
        return s_matrix;
    }
    if (name && !strcmp(name, "sleep")) {
        if (count) { *count = SLEEP_MATRIX_COUNT; }
        return s_sleep_matrix;
    }
    return NULL;
}
/* End board-owned power-test descriptors. */
#endif
#include "hal/i2c_periph.h"
#include "soc/spi_periph.h"
#if CONFIG_MUSE_WATCHER_CAMERA
#include "boards/watcher_camera.h"
#include "camera.h"
#include "camera_sscma.h"
#endif

static const char *TAG = "board";

#define LCD_RES 412
#define LCD_HOST SPI3_HOST
#define LCD_PCLK GPIO_NUM_7
#define LCD_D0 GPIO_NUM_9
#define LCD_D1 GPIO_NUM_1
#define LCD_D2 GPIO_NUM_14
#define LCD_D3 GPIO_NUM_13
#define LCD_CS GPIO_NUM_45
#define LCD_BL GPIO_NUM_8
#define DRAW_BUF_LINES 104      /* four bands to the screen (muse_lcd_bands.h) */
#define LCD_CHUNK_BYTES (LCD_RES * 8 * 2)
#define LCD_POWER_UP_MS 200   /* the LCD rail on before the panel's setup (lcd_power) */

#define TP_SDA GPIO_NUM_39     /* touch has its own I2C bus */
#define TP_SCL GPIO_NUM_38

#define I2C_SDA GPIO_NUM_47
#define I2C_SCL GPIO_NUM_48
#define I2S_MCLK GPIO_NUM_10
#define I2S_BCLK GPIO_NUM_11
#define I2S_WS GPIO_NUM_12
#define I2S_DIN GPIO_NUM_15
#define I2S_DOUT GPIO_NUM_16
#define ES7243_ADDR 0x13       /* 7-bit; newer units have an ES7243E at 0x14 */
#define ES7243E_ADDR 0x14
#define AMP_ON_MS 20           /* the speaker amp starting up before the first sound */

#define KNOB_A GPIO_NUM_41
#define KNOB_B GPIO_NUM_42
#define BATT_ADC ADC_CHANNEL_2     /* GPIO3, through a 62k/20k divider */

/* PCA9535 at 0x21: port 0 in the low byte, port 1 in the high byte. */
#define EXP_ADDR 0x21
#define EXP_INT GPIO_NUM_2         /* low when an input changes */
#define EXP_REG_INPUT 0x00
#define EXP_REG_OUTPUT 0x02
#define EXP_REG_CONFIG 0x06        /* 1 = input */
#define EXP_INPUTS 0x20FF          /* port 0 and BAT_DET (13), which read_power() ignores */
#define EXP_STDBY BIT(1)           /* low once charged */
#define EXP_VBUS BIT(2)            /* low on USB power */
#define EXP_WHEEL BIT(3)           /* low while pressed */
#define EXP_TP_INT BIT(5)          /* the touch controller's INT (on the LCD rail) */
#define EXP_CAM_SYNC BIT(6)        /* high while the Himax has a reply waiting */
#define EXP_PWR_LCD BIT(9)
#define EXP_PWR_SYSTEM BIT(10)     /* holds the board on from battery */
#define EXP_PWR_AI BIT(11)         /* Himax vision coprocessor */
#define EXP_PWR_CODEC_PA BIT(12)
#define EXP_PWR_BAT_ADC BIT(15)
#define EXP_RAILS (EXP_PWR_LCD | EXP_PWR_CODEC_PA | EXP_PWR_BAT_ADC)

/* The Himax camera speaks SSCMA on its own SPI bus (Seeed's BSP pins). */
#define CAM_HOST SPI2_HOST
#define CAM_SCLK GPIO_NUM_4
#define CAM_MOSI GPIO_NUM_5
#define CAM_MISO GPIO_NUM_6
#define CAM_CS GPIO_NUM_21

#define DEBOUNCE_SAMPLES 3
#define TURN_COUNTS 2      /* encoder quarter-steps that make a turn */
#define TP_LIFT_MS 40      /* touch reads empty this long before the finger counts as lifted */
#define TP_POLL_MS 10      /* between touch polls while a finger is down or not yet lifted */
#define TP_IDLE_POLL_MS 20 /* and while not */
#define WAIT_DEBOUNCE_MS 10 /* wait_buttons() mid-debounce: the awake poll */
#define WAIT_BUSY_MS 50    /* ... and with EXP_INT already low: as often as it polled before */

static i2c_master_bus_handle_t s_i2c;
static i2c_master_dev_handle_t s_exp;
static uint16_t s_exp_out;
static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_panel_handle_t s_panel;
static pcnt_unit_handle_t s_knob;
static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;
static bool s_wheel_down;
static uint8_t s_wheel_stable;     /* samples the push has read changed */
static bool s_paused;
static volatile bool s_wheel_moved;
static TaskHandle_t s_waiter;      /* the input task, woken out of wait_buttons() */

static esp_err_t exp_write(uint8_t reg, uint16_t v)
{
    const uint8_t buf[] = { reg, v & 0xff, v >> 8 };
    return i2c_master_transmit(s_exp, buf, sizeof(buf), 50);
}

static esp_err_t exp_read(uint16_t *v)
{
    const uint8_t reg = EXP_REG_INPUT;
    uint8_t buf[2];
    ESP_RETURN_ON_ERROR(i2c_master_transmit_receive(s_exp, &reg, 1, buf, sizeof(buf), 50), TAG, "expander read");
    *v = buf[0] | buf[1] << 8;
    return ESP_OK;
}

/* The camera switches its rail from its own task, so changes to s_exp_out take turns. */
static SemaphoreHandle_t s_exp_lock;

static esp_err_t exp_set(uint16_t mask, bool on)
{
    xSemaphoreTake(s_exp_lock, portMAX_DELAY);
    s_exp_out = on ? s_exp_out | mask : s_exp_out & ~mask;
    esp_err_t err = exp_write(EXP_REG_OUTPUT, s_exp_out);
    xSemaphoreGive(s_exp_lock);
    return err;
}

#if CONFIG_MUSE_WATCHER_CAMERA
static esp_err_t camera_power(bool on)
{
    return exp_set(EXP_PWR_AI, on);
}

static bool camera_has_data(void)
{
    uint16_t in;
    return exp_read(&in) == ESP_OK && (in & EXP_CAM_SYNC);
}
#endif

/* The I2C bus and the expander, for early_power() and init(), whichever
 * comes first. */
static esp_err_t exp_open(void)
{
    if (s_exp) {
        return ESP_OK;
    }
    const i2c_master_bus_config_t i2c_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = I2C_SDA,
        .scl_io_num = I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&i2c_cfg, &s_i2c), TAG, "i2c");
    const i2c_device_config_t exp_cfg = { .device_address = EXP_ADDR, .scl_speed_hz = 400000 };
    return i2c_master_bus_add_device(s_i2c, &exp_cfg, &s_exp);
}

/* The battery divider's ADC (GPIO3), likewise. */
static esp_err_t adc_open(void)
{
    if (s_adc) {
        return ESP_OK;
    }
    const adc_oneshot_unit_init_cfg_t adc_cfg = { .unit_id = ADC_UNIT_1 };
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&adc_cfg, &s_adc), TAG, "adc");
    const adc_oneshot_chan_cfg_t ch_cfg = { .atten = ADC_ATTEN_DB_2_5, .bitwidth = ADC_BITWIDTH_DEFAULT };
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc, BATT_ADC, &ch_cfg), TAG, "adc channel");
    const adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1,
        .chan = BATT_ADC,
        .atten = ADC_ATTEN_DB_2_5,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali) != ESP_OK) {
        ESP_LOGW(TAG, "no ADC calibration: battery level disabled");
    }
    return ESP_OK;
}

/* The divider's eight-sample average in battery mV (62k/20k); 0 without calibration. */
static int battery_mv(void)
{
    if (!s_cali) {
        return 0;
    }
    int sum = 0;
    for (int i = 0; i < 8; i++) {
        int raw, mv;
        if (adc_oneshot_read(s_adc, BATT_ADC, &raw) != ESP_OK || adc_cali_raw_to_voltage(s_cali, raw, &mv) != ESP_OK) {
            return 0;
        }
        sum += mv;
    }
    return sum / 8 * 82 / 20;
}

/*
 * The LCD and touch lines driven low: before the LCD rail is up (init(), as
 * Seeed's BSP does) and before deep sleep. The touch controller shares the
 * LCD rail, and with the rail off its I2C bus's pull-ups (and the panel's
 * lines) still feed it, so its INT (expander P0.5, Seeed's BSP_TOUCH_GPIO_INT)
 * stays high; deep sleep then lets go of them, INT falls, and the expander
 * wakes the chip ("woke from deep sleep: causes 0x4, changed 0x0020", one
 * wake after a quiet sleep). Driven low first, INT falls
 * while sleep_until_wheel() is still settling, so nothing changes at sleep.
 */
static esp_err_t lcd_lines_low(void)
{
    const gpio_num_t pins[] = { TP_SDA, TP_SCL, LCD_PCLK, LCD_D0, LCD_D1, LCD_D2, LCD_D3, LCD_CS, LCD_BL };
    uint64_t mask = 0;
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        gpio_set_level(pins[i], 0);
        mask |= BIT64(pins[i]);
    }
    const gpio_config_t cfg = { .pin_bit_mask = mask, .mode = GPIO_MODE_OUTPUT };
    ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "lcd pins");
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        gpio_set_level(pins[i], 0);
    }
    return ESP_OK;
}

/*
 * Deep sleep until an expander input changes. The wheel's push is one.
 *
 * ext0 wakes on EXP_INT's low level, and the PCA9535 holds it low from any
 * input change until its inputs are read (it has no interrupt mask), and the
 * wheel's push reaches the S3 only through it (no direct GPIO; the encoder's
 * GPIO 41/42 can't wake deep sleep). Powered off on USB, the first
 * sleep woke at once and, with a 60 ms quiet window,
 * twice: input changes about 0.1 s and 1.7 s after the
 * rails went off, the sleep from 2.7 s held. The inputs on the rails
 * power_off() cut keep changing for a second or two as they decay, with
 * gaps longer than any short window. So: read until the inputs have held still for
 * SLEEP_SETTLE_QUIET_MS with EXP_INT high (at most SLEEP_SETTLE_MAX_MS; a line
 * that still moves costs a wake that comes back here from early_power()),
 * clear every wake source (light sleep's timer and GPIO wakes too), arm ext0.
 * The LCD and touch lines go low first (lcd_lines_low()), so the touch
 * controller's INT has fallen before the settling ends rather than at sleep.
 * The inputs it slept on stay in RTC memory, so the next boot can log which
 * one woke it.
 */
#define SLEEP_SETTLE_STEP_MS 20
#define SLEEP_SETTLE_QUIET_MS 2000  /* unchanged with EXP_INT high this long: past the measured 1.6 s gap */
#define SLEEP_SETTLE_MAX_MS 6000

static RTC_NOINIT_ATTR uint32_t s_slept_inputs;   /* inputs | ~inputs << 16 when it slept */

static void sleep_until_wheel(void)
{
    uint16_t in, last = 0, first;
    int quiet = 0, waited = 0;
    lcd_lines_low();   /* the touch controller's INT falls now, not at sleep entry */
    gpio_set_direction(EXP_INT, GPIO_MODE_INPUT);
    gpio_pullup_en(EXP_INT);
    gpio_wakeup_disable(EXP_INT);
    exp_read(&last);  /* clears the interrupt */
    first = last;
    while (waited < SLEEP_SETTLE_MAX_MS && quiet < SLEEP_SETTLE_QUIET_MS) {
        vTaskDelay(pdMS_TO_TICKS(SLEEP_SETTLE_STEP_MS));
        waited += SLEEP_SETTLE_STEP_MS;
        if (exp_read(&in) != ESP_OK) {
            break;
        }
        quiet = (in == last && gpio_get_level(EXP_INT)) ? quiet + SLEEP_SETTLE_STEP_MS : 0;
        last = in;
    }
    ESP_LOGI(TAG, "deep sleep until the wheel: inputs 0x%04x, quiet after %d ms (changed 0x%04x)", last,
             waited - quiet, first ^ last);
    s_slept_inputs = last | (uint32_t)(uint16_t)~last << 16;
    /* Nothing but the expander may wake this: not light sleep's timer or GPIO
     * wakes. ESP_SLEEP_WAKEUP_ALL clears them all without complaining about
     * one that wasn't set. */
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    rtc_gpio_pullup_en(EXP_INT);
    rtc_gpio_pulldown_dis(EXP_INT);
    esp_sleep_enable_ext0_wakeup(EXP_INT, 0);
    esp_deep_sleep_start();
}

/* A line reached the level it was armed at: a wheel line (display_pause) or
 * the expander's INT (wait_buttons). Level-triggered, so off until armed
 * again: a wheel line, once per pause. */
static void on_wake_line(void *arg)
{
    gpio_num_t gpio = (gpio_num_t)(intptr_t)arg;
    gpio_intr_disable(gpio);
    if (gpio != EXP_INT) {
        s_wheel_moved = true;
    }
    BaseType_t woken = pdFALSE;
    if (s_waiter) {
        vTaskNotifyGiveFromISR(s_waiter, &woken);
    }
    portYIELD_FROM_ISR(woken);
}

static esp_err_t knob_init(void)
{
    const pcnt_unit_config_t unit_cfg = { .low_limit = -100, .high_limit = 100 };
    ESP_RETURN_ON_ERROR(pcnt_new_unit(&unit_cfg, &s_knob), TAG, "pcnt");
    const pcnt_glitch_filter_config_t filter = { .max_glitch_ns = 1000 };
    ESP_RETURN_ON_ERROR(pcnt_unit_set_glitch_filter(s_knob, &filter), TAG, "pcnt filter");
    /* Full quadrature: count both edges of both lines. */
    pcnt_channel_handle_t a, b;
    const pcnt_chan_config_t a_cfg = { .edge_gpio_num = KNOB_A, .level_gpio_num = KNOB_B };
    const pcnt_chan_config_t b_cfg = { .edge_gpio_num = KNOB_B, .level_gpio_num = KNOB_A };
    ESP_RETURN_ON_ERROR(pcnt_new_channel(s_knob, &a_cfg, &a), TAG, "pcnt a");
    ESP_RETURN_ON_ERROR(pcnt_new_channel(s_knob, &b_cfg, &b), TAG, "pcnt b");
    pcnt_channel_set_edge_action(a, PCNT_CHANNEL_EDGE_ACTION_DECREASE, PCNT_CHANNEL_EDGE_ACTION_INCREASE);
    pcnt_channel_set_level_action(a, PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE);
    pcnt_channel_set_edge_action(b, PCNT_CHANNEL_EDGE_ACTION_INCREASE, PCNT_CHANNEL_EDGE_ACTION_DECREASE);
    pcnt_channel_set_level_action(b, PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE);
    gpio_pullup_en(KNOB_A);
    gpio_pullup_en(KNOB_B);
    /* For display_pause(); the lines don't interrupt until then. */
    esp_err_t err = gpio_install_isr_service(0);
    ESP_RETURN_ON_FALSE(err == ESP_OK || err == ESP_ERR_INVALID_STATE, err, TAG, "gpio isr");
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(KNOB_A, on_wake_line, (void *)(intptr_t)KNOB_A), TAG, "knob a isr");
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(KNOB_B, on_wake_line, (void *)(intptr_t)KNOB_B), TAG, "knob b isr");
    gpio_intr_disable(KNOB_A);
    gpio_intr_disable(KNOB_B);
    ESP_RETURN_ON_ERROR(pcnt_unit_enable(s_knob), TAG, "pcnt enable");
    ESP_RETURN_ON_ERROR(pcnt_unit_clear_count(s_knob), TAG, "pcnt clear");
    return pcnt_unit_start(s_knob);
}

static esp_err_t init(void)
{
    /* Hold the LCD and touch lines low until the LCD rail is up, as Seeed's BSP does. */
    ESP_RETURN_ON_ERROR(lcd_lines_low(), TAG, "lcd pins");

    ESP_RETURN_ON_ERROR(exp_open(), TAG, "expander");

    s_exp_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_exp_lock, ESP_ERR_NO_MEM, TAG, "expander lock");
    /* Outputs start low, then the system rail, then the rails Muse uses (Seeed's order). */
#if CONFIG_MUSE_POWER_TEST
    /* Isolated diagnostic: preserve the system latch even on a USB-induced
     * reset. Do not briefly drop it or energize all production BSP loads. */
    s_exp_out = EXP_PWR_SYSTEM;
    ESP_RETURN_ON_ERROR(exp_write(EXP_REG_OUTPUT, s_exp_out), TAG, "system latch");
#else
    s_exp_out = 0;   /* early_power() may have had the battery divider on */
    ESP_RETURN_ON_ERROR(exp_write(EXP_REG_OUTPUT, 0), TAG, "expander outputs");
#endif
    ESP_RETURN_ON_ERROR(exp_write(EXP_REG_CONFIG, EXP_INPUTS), TAG, "expander config");
    uint16_t in;
    ESP_RETURN_ON_ERROR(exp_read(&in), TAG, "expander inputs");
    if ((esp_sleep_get_wakeup_causes() & BIT(ESP_SLEEP_WAKEUP_EXT0)) && (in & EXP_WHEEL)) {
        /* Powered off on USB, and something other than the wheel woke us (the charger). */
        sleep_until_wheel();
    }
    ESP_RETURN_ON_ERROR(exp_set(EXP_PWR_SYSTEM, true), TAG, "system rail");
    vTaskDelay(pdMS_TO_TICKS(100));
#if CONFIG_MUSE_POWER_TEST
    /* No PCNT PM locks, touch polling, camera worker, ADC, or UI tasks. The
     * diagnostic owns optional peripheral initialization lazily. */
    return ESP_OK;
#endif
    ESP_RETURN_ON_ERROR(exp_set(EXP_RAILS, true), TAG, "rails");
    vTaskDelay(pdMS_TO_TICKS(50));
#if CONFIG_MUSE_WATCHER_CAMERA
    ESP_RETURN_ON_ERROR(watcher_camera_prepare(), TAG, "camera lock");
    /* Reset stays untouched, as before: powering the camera up resets it. */
    const camera_sscma_config_t cam = {
        .name = "Himax WiseEye2 (SenseCAP Watcher)",
        .host = CAM_HOST,
        .sclk = CAM_SCLK,
        .mosi = CAM_MOSI,
        .miso = CAM_MISO,
        .cs = CAM_CS,
        .power = camera_power,
        .has_data = camera_has_data,
        .resolution = 3,          /* 640x480 stills */
        .stream_resolution = 1,   /* 416x416 preview frames: they fit the round screen */
    };
    camera_register(camera_sscma(&cam));
#endif
    ESP_LOGI(TAG, "expander inputs 0x%04x", in);
    /* The wheel is held at boot to power on; don't count that as a press. */
    s_wheel_down = !(in & EXP_WHEEL);

    ESP_RETURN_ON_ERROR(knob_init(), TAG, "knob");
    /* The expander holds EXP_INT low from an input changing until the inputs
     * are read. wait_buttons() sleeps on it, as Seeed's BSP does. */
    const gpio_config_t int_cfg = {
        .pin_bit_mask = BIT64(EXP_INT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&int_cfg), TAG, "expander int");
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(EXP_INT, on_wake_line, (void *)(intptr_t)EXP_INT), TAG,
                        "expander int isr");
    gpio_intr_disable(EXP_INT);

    ESP_RETURN_ON_ERROR(adc_open(), TAG, "adc");
    return ESP_OK;
}

/* The SPD2010 needs update windows that start and end on 4-column boundaries. */
static void round_area(lv_event_t *e)
{
    lv_area_t *a = lv_event_get_param(e);
    a->x1 &= ~3;
    a->x2 |= 3;
}

/* The touch driver writes the register address, then reads with an empty
 * command. IDF 6 rejects that as a zero-length write; -1 makes it a plain read. */
static esp_err_t (*s_tp_rx)(esp_lcd_panel_io_t *io, int lcd_cmd, void *param, size_t param_size);

static esp_err_t tp_rx_param(esp_lcd_panel_io_t *io, int lcd_cmd, void *param, size_t param_size)
{
    return s_tp_rx(io, -1, param, param_size);
}

/*
 * The SPD2010 is polled (it has no interrupt line here), and now and then a
 * poll finds no report though the finger is still down. Taken as a lift, that
 * turns one tap into two, so the last point stands until reads have come back
 * empty for TP_LIFT_MS.
 *
 * A poll takes about 2 ms of I2C and the driver's busy waits, so it runs on a
 * task of its own rather than holding up LVGL's drawing every frame, and
 * stops while the screen is off.
 */
static TaskHandle_t s_tp_task;
static portMUX_TYPE s_tp_lock = portMUX_INITIALIZER_UNLOCKED;
static esp_lcd_touch_point_data_t s_tp_point;
static muse_touch_cache_t s_tp_cache;

static void poll_touch(void *arg)
{
    esp_lcd_touch_handle_t tp = arg;
    esp_lcd_touch_point_data_t p;
    for (;;) {
        if (s_paused) {
            taskENTER_CRITICAL(&s_tp_lock);
            muse_touch_cache_pause(&s_tp_cache);
            taskEXIT_CRITICAL(&s_tp_lock);
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        uint32_t seq = muse_link_prompt_seq();   /* before the read: no finger in it, none after this showing */
        uint8_t n = 0;
        /* A status with the touch firmware not yet running (after the panel's power-up) is no read at all; one with
         * nothing to report is a read with no finger (muse_lcd_touch_report.h). */
        bool ok = muse_lcd_touch_fetch(tp, &p, &n, 1) == MUSE_LCD_REPORT_NEW;
        int64_t now = esp_timer_get_time();
        taskENTER_CRITICAL(&s_tp_lock);
        if (n) {
            s_tp_point = p;
        }
        muse_touch_cache_poll(&s_tp_cache, ok, n, now, TP_LIFT_MS, seq);
        bool held = muse_touch_cache_held(&s_tp_cache);   /* its lift needs polls close together */
        taskEXIT_CRITICAL(&s_tp_lock);
        /* Sooner when a prompt arms and the last poll was before it (tp_read). */
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(held ? TP_POLL_MS : TP_IDLE_POLL_MS));
    }
}

static esp_err_t tp_read(esp_lcd_touch_handle_t tp, esp_lcd_touch_point_data_t *points, uint8_t *count,
                         uint8_t max_count, void *ctx)
{
    (void)tp;
    (void)max_count;
    (void)ctx;
    taskENTER_CRITICAL(&s_tp_lock);
    points[0] = s_tp_point;
    *count = s_tp_cache.down;
    uint32_t up_seq = s_tp_cache.up_seq, read_seq = s_tp_cache.read_seq;
    lv_indev_t *indev = lv_indev_active();   /* LVGL's read of this panel, or NULL (the arming's) */
    bool lost = s_tp_cache.lost && indev;
    if (lost) {
        s_tp_cache.lost = false;
    }
    taskEXIT_CRITICAL(&s_tp_lock);
    if (lost) {
        lv_indev_wait_release(indev);   /* ended by failed polls: no click */
    }
    /* The last poll's, not a read now: it counts as up only after the showing read before that poll, and the touch
     * counts as read under a showing only once a poll under it has worked (the keys don't wait for it). */
    muse_input_touch_cached(up_seq, read_seq);
    if (read_seq != muse_link_prompt_seq() && s_tp_task) {
        xTaskNotifyGive(s_tp_task);   /* a showing since: the panel read now, by its poller */
    }
    return ESP_OK;
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    const ledc_timer_config_t bl_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 5000,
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

    const spi_bus_config_t bus =
        SPD2010_PANEL_BUS_QSPI_CONFIG(LCD_PCLK, LCD_D0, LCD_D1, LCD_D2, LCD_D3, LCD_CHUNK_BYTES);
    if (spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
        return NULL;
    }
    esp_lcd_panel_io_spi_config_t io_cfg = SPD2010_PANEL_IO_QSPI_CONFIG(LCD_CS, NULL, NULL);
    io_cfg.pclk_hz = 40 * 1000 * 1000;
    if (esp_lcd_new_panel_io_spi(LCD_HOST, &io_cfg, &s_io) != ESP_OK) {
        return NULL;
    }
    spd2010_vendor_config_t vendor_cfg = { .flags.use_qspi_interface = 1 };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = GPIO_NUM_NC,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config = &vendor_cfg,
    };
    if (esp_lcd_new_panel_spd2010(s_io, &panel_cfg, &s_panel) != ESP_OK) {
        return NULL;
    }
    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);
    esp_lcd_panel_disp_on_off(s_panel, true);

    esp_lv_adapter_config_t adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    adapter_cfg.task_core_id = MUSE_UI_CORE;
    adapter_cfg.task_priority = MUSE_UI_PRIORITY;
    if (esp_lv_adapter_init(&adapter_cfg) != ESP_OK) {
        return NULL;
    }
    const esp_lv_adapter_display_config_t disp_cfg = {
        .panel = s_panel,
        .panel_io = s_io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = LCD_RES,
            .ver_res = LCD_RES,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *disp = muse_lcd_bands_register(disp_cfg, DRAW_BUF_LINES, LCD_CHUNK_BYTES);
    if (!disp) {
        return NULL;
    }
    lv_display_add_event_cb(disp, round_area, LV_EVENT_INVALIDATE_AREA, NULL);

    i2c_master_bus_handle_t tp_bus;
    const i2c_master_bus_config_t tp_bus_cfg = {
        .i2c_port = I2C_NUM_1,
        .sda_io_num = TP_SDA,
        .scl_io_num = TP_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    if (i2c_new_master_bus(&tp_bus_cfg, &tp_bus) != ESP_OK) {
        return NULL;
    }
    esp_lcd_panel_io_handle_t tp_io;
    esp_lcd_panel_io_i2c_config_t tp_io_cfg = ESP_LCD_TOUCH_IO_I2C_SPD2010_CONFIG();
    tp_io_cfg.scl_speed_hz = 400000;
    if (esp_lcd_new_panel_io_i2c(tp_bus, &tp_io_cfg, &tp_io) != ESP_OK) {
        return NULL;
    }
    s_tp_rx = tp_io->rx_param;
    tp_io->rx_param = tp_rx_param;
    const esp_lcd_touch_config_t tp_cfg = {
        .x_max = LCD_RES,
        .y_max = LCD_RES,
        .rst_gpio_num = GPIO_NUM_NC,
        .int_gpio_num = GPIO_NUM_NC,
    };
    esp_lcd_touch_handle_t tp;
    if (esp_lcd_touch_new_i2c_spd2010(tp_io, &tp_cfg, &tp) != ESP_OK) {
        return NULL;
    }
    /* Seeed reads once to start the touch controller. */
    vTaskDelay(pdMS_TO_TICKS(50));
    esp_lcd_touch_read_data(tp);

    if (xTaskCreatePinnedToCore(poll_touch, "touch", 3072, tp, MUSE_UI_PRIORITY, &s_tp_task, !MUSE_UI_CORE) != pdPASS) {
        return NULL;
    }
    esp_lv_adapter_touch_config_t lv_tp_cfg = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, tp);
    lv_tp_cfg.callbacks.custom_touch_read = tp_read;
    *touch = esp_lv_adapter_register_touch(&lv_tp_cfg);
    if (!*touch || esp_lv_adapter_start() != ESP_OK) {
        return NULL;
    }
    return disp;
}

static void send_sleep(void *sleep)
{
    esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | ((*(bool *)sleep ? 0x10 : 0x11) << 8), NULL, 0);
}

/* SLPIN/SLPOUT: the SPD2010 stops driving the panel and scanning for touch. */
static void panel_sleep(bool sleep)
{
    muse_lcd_bands_run(send_sleep, &sleep);
    vTaskDelay(pdMS_TO_TICKS(120));   /* settle before the next command */
}

/*
 * The LCD rail is off while paused. Idle, the SPI holds the clock (mode 3) and
 * CS high, which would feed the unpowered panel, so the lines go to plain
 * GPIOs driven low first, as init() holds them before the rail is up.
 */
static void lcd_bus(void *spi)
{
    const spi_signal_conn_t *sig = &spi_periph_signal[LCD_HOST];
    const struct {
        gpio_num_t pin;
        int in, out;
    } lines[] = {
        { LCD_PCLK, -1, sig->spiclk_out },
        { LCD_D0, sig->spid_in, sig->spid_out },
        { LCD_D1, sig->spiq_in, sig->spiq_out },
        { LCD_D2, sig->spiwp_in, sig->spiwp_out },
        { LCD_D3, sig->spihd_in, sig->spihd_out },
        { LCD_CS, -1, sig->spics_out[0] },
    };
    for (int i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        if (*(bool *)spi) {
            gpio_set_direction(lines[i].pin, lines[i].in >= 0 ? GPIO_MODE_INPUT_OUTPUT : GPIO_MODE_OUTPUT);
            if (lines[i].in >= 0) {
                esp_rom_gpio_connect_in_signal(lines[i].pin, lines[i].in, false);
            }
            esp_rom_gpio_connect_out_signal(lines[i].pin, lines[i].out, false, false);
        } else {
            gpio_set_level(lines[i].pin, 0);
            gpio_set_direction(lines[i].pin, GPIO_MODE_OUTPUT);
        }
    }
}

/*
 * Powered again, the panel has lost its setup and what it showed. Its reset
 * line follows the chip's, so a software reset. Its memory comes up random,
 * and the backlight goes on before LVGL's redraw has reached the panel, so it
 * is cleared to black first. Runs on the send task between bands, so its
 * chunk buffers are idle; the clearing takes a buffer of its own for a moment.
 */
static void panel_setup(void *arg)
{
    bool spi = true;
    lcd_bus(&spi);
    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);   /* ends with SLPOUT */
    uint8_t *black = heap_caps_calloc(1, LCD_CHUNK_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (black) {
        for (int y = 0; y < LCD_RES; y += 8) {
            esp_lcd_panel_draw_bitmap(s_panel, 0, y, LCD_RES, y + 8 < LCD_RES ? y + 8 : LCD_RES, black);
        }
    }
    esp_lcd_panel_disp_on_off(s_panel, true);   /* waits for the queued draws first */
    free(black);
}

/*
 * The touch controller shares the rail, and its bus's pull-ups would feed it
 * too, so its lines are held low as well, as init() holds them. The touch task
 * is parked while paused. The I2C peripheral sees an idle (high) bus meanwhile.
 */
static void tp_bus(bool on)
{
    const i2c_signal_conn_t *sig = &i2c_periph_signal[I2C_NUM_1];
    const struct {
        gpio_num_t pin;
        int in, out;
    } lines[] = {
        { TP_SDA, sig->sda_in_sig, sig->sda_out_sig },
        { TP_SCL, sig->scl_in_sig, sig->scl_out_sig },
    };
    for (int i = 0; i < 2; i++) {
        if (on) {
            gpio_set_level(lines[i].pin, 1);
            gpio_set_direction(lines[i].pin, GPIO_MODE_INPUT_OUTPUT_OD);
            gpio_pullup_en(lines[i].pin);
            esp_rom_gpio_connect_out_signal(lines[i].pin, lines[i].out, false, false);
            esp_rom_gpio_connect_in_signal(lines[i].pin, lines[i].in, false);
        } else {
            esp_rom_gpio_connect_in_signal(GPIO_MATRIX_CONST_ONE_INPUT, lines[i].in, false);
            gpio_pullup_dis(lines[i].pin);
            gpio_set_level(lines[i].pin, 0);
            gpio_set_direction(lines[i].pin, GPIO_MODE_OUTPUT);
        }
    }
}

static void lcd_power(bool on)
{
    if (!on) {
        bool spi = false;
        muse_lcd_bands_run(lcd_bus, &spi);
        tp_bus(false);
        exp_set(EXP_PWR_LCD, false);
        ESP_LOGI(TAG, "LCD rail off");
        return;
    }
    exp_set(EXP_PWR_LCD, true);
    /* The SPD2010 runs firmware of its own, which takes a while to start: at
     * boot ~150 ms pass between the rail and its setup, and after only 50 ms
     * some of the setup was lost and the panel showed garbage. */
    vTaskDelay(pdMS_TO_TICKS(LCD_POWER_UP_MS));
    tp_bus(true);
    muse_lcd_bands_run(panel_setup, NULL);
    ESP_LOGI(TAG, "LCD rail on, panel set up");
}

/*
 * Screen off: LVGL stops and the chip light-sleeps in wait_buttons(). PCNT has
 * to stop too: it holds the APB clock up, and light sleep would stop it
 * anyway. Instead each wheel line wakes the chip, and interrupts, at the level
 * it isn't at now. The panel sleeps, then loses its rail: left scanning with
 * its backlight off, its touch interrupt reached the expander about six times
 * a second, and each one woke the chip. Touch doesn't wake it while paused, so
 * nothing is lost; the touch driver restarts the controller on its first read
 * after. LVGL redraws the whole screen on resume, since the panel forgot it.
 */
static void display_pause(bool pause)
{
    static const gpio_num_t lines[] = { KNOB_A, KNOB_B };
    s_paused = pause;
    if (pause) {
        s_waiter = xTaskGetCurrentTaskHandle();   /* the input task, before a line can fire */
        muse_lvgl_hold(MUSE_LVGL_HOLD_SCREEN, true);   /* bounded, shared with video */
        panel_sleep(true);
        lcd_power(false);
        pcnt_unit_stop(s_knob);
        pcnt_unit_disable(s_knob);
        s_wheel_moved = false;
        for (int i = 0; i < 2; i++) {
            gpio_wakeup_enable(lines[i], gpio_get_level(lines[i]) ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL);
            gpio_intr_enable(lines[i]);
        }
        esp_sleep_enable_gpio_wakeup();
    } else {
        esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
        for (int i = 0; i < 2; i++) {
            gpio_intr_disable(lines[i]);
            gpio_wakeup_disable(lines[i]);
            gpio_set_intr_type(lines[i], GPIO_INTR_DISABLE);
        }
        pcnt_unit_enable(s_knob);
        pcnt_unit_clear_count(s_knob);
        pcnt_unit_start(s_knob);
        lcd_power(true);
        xTaskNotifyGive(s_tp_task);
        muse_lvgl_hold(MUSE_LVGL_HOLD_SCREEN, false);
        if (esp_lv_adapter_lock(-1) == ESP_OK) {
            lv_obj_invalidate(lv_screen_active());
            esp_lv_adapter_unlock();
        }
    }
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

/*
 * EXP_PWR_CODEC_PA is the speaker amp's enable. The amp runs straight from the
 * battery, so left enabled while resting it idles all night. The codecs have
 * a rail of their own, always on, and keep their setup.
 */
static void audio_power(bool on)
{
    exp_set(EXP_PWR_CODEC_PA, on);
    if (on) {
        vTaskDelay(pdMS_TO_TICKS(AMP_ON_MS));
    }
}

#if CONFIG_MUSE_POWER_TEST
static i2s_chan_handle_t s_ptest_tx, s_ptest_rx;
static bool s_ptest_i2s_stopped;
static const audio_codec_if_t *s_ptest_dac_if, *s_ptest_adc_if;
static int s_ptest_adc_addr;
#endif

/* ES8311 plays and a separate ES7243(E) ADC records, on one duplex I2S bus with MCLK. */
static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    i2s_chan_handle_t tx, rx;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    /* Live reply audio: 30 ms of DMA each way, not ESP-IDF's 90 (muse_audio_dma.h). */
    chan_cfg.dma_desc_num = MUSE_AUDIO_DMA_LIVE_DESC;
    chan_cfg.dma_frame_num = MUSE_AUDIO_DMA_LIVE_FRAMES;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &tx, &rx), TAG, "i2s channel");
#if CONFIG_MUSE_POWER_TEST
    /* Publish ownership BEFORE init/enable: partial TX/RX failures must still
     * be tracked and stopped by the standalone diagnostic cleanup path. */
    s_ptest_tx = tx;
    s_ptest_rx = rx;
    s_ptest_i2s_stopped = false;
#endif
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
    muse_audio_attach_tx(tx);   /* a barge-in clears its DMA (muse_audio_tx.h); before enable, or ESP-IDF refuses */
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), TAG, "i2s tx on");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(rx), TAG, "i2s rx on");

    audio_codec_i2s_cfg_t i2s_cfg = { .port = I2S_NUM_0, .rx_handle = rx, .tx_handle = tx };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);
    audio_codec_i2c_cfg_t dac_i2c = { .port = I2C_NUM_0, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = s_i2c };
    const audio_codec_ctrl_if_t *dac_ctrl = audio_codec_new_i2c_ctrl(&dac_i2c);
    /* Seeed probes for the older ES7243 first. */
    bool es7243 = i2c_master_probe(s_i2c, ES7243_ADDR, 50) == ESP_OK;
#if CONFIG_MUSE_POWER_TEST
    s_ptest_adc_addr = es7243 ? ES7243_ADDR : ES7243E_ADDR;
    ESP_RETURN_ON_ERROR(i2c_master_probe(s_i2c, s_ptest_adc_addr, 50), TAG, "mic probe");
    ESP_RETURN_ON_ERROR(i2c_master_probe(s_i2c, ES8311_CODEC_DEFAULT_ADDR >> 1, 50), TAG, "speaker probe");
#endif
    audio_codec_i2c_cfg_t adc_i2c = {
        .port = I2C_NUM_0,
        .addr = (es7243 ? ES7243_ADDR : ES7243E_ADDR) << 1,
        .bus_handle = s_i2c,
    };
    const audio_codec_ctrl_if_t *adc_ctrl = audio_codec_new_i2c_ctrl(&adc_i2c);
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(data_if && dac_ctrl && adc_ctrl && gpio_if, ESP_ERR_NO_MEM, TAG, "codec interfaces");

    es8311_codec_cfg_t es_cfg = {
        .ctrl_if = dac_ctrl,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = GPIO_NUM_NC,     /* the amplifier is on an expander rail */
        .use_mclk = true,
        .hw_gain = { .pa_voltage = 5.0, .codec_dac_voltage = 3.3 },
    };
    const audio_codec_if_t *dac = es8311_codec_new(&es_cfg);
#if CONFIG_MUSE_POWER_TEST
    s_ptest_dac_if = dac; /* own low-level cleanup even if wrapper allocation fails */
#endif
    ESP_RETURN_ON_FALSE(dac, ESP_FAIL, TAG, "ES8311 not responding");
    const audio_codec_if_t *adc;
    if (es7243) {
        es7243_codec_cfg_t cfg = { .ctrl_if = adc_ctrl };
        adc = es7243_codec_new(&cfg);
    } else {
        es7243e_codec_cfg_t cfg = { .ctrl_if = adc_ctrl };
        adc = es7243e_codec_new(&cfg);
    }
#if CONFIG_MUSE_POWER_TEST
    s_ptest_adc_if = adc;
#endif
    ESP_RETURN_ON_FALSE(adc, ESP_FAIL, TAG, "%s not responding", es7243 ? "ES7243" : "ES7243E");

    esp_codec_dev_cfg_t out_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_OUT, .codec_if = dac, .data_if = data_if };
    esp_codec_dev_cfg_t in_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_IN, .codec_if = adc, .data_if = data_if };
    *spk = esp_codec_dev_new(&out_cfg);
    *mic = esp_codec_dev_new(&in_cfg);
    return *spk && *mic ? ESP_OK : ESP_FAIL;
}

/* The wheel's push, debounced like muse_gpio_button_poll(), and where it was last seen up. */
static unsigned poll_wheel_push(void)
{
    static uint32_t up_seq;   /* the pairing prompt's showing read before its last read of it up, debounced up too */
    uint32_t seq = muse_link_prompt_seq();
    uint16_t in;
    if (exp_read(&in) != ESP_OK) {
        return 0;
    }
    bool raw = !(in & EXP_WHEEL);
    unsigned ev = 0;
    if (raw == s_wheel_down) {
        s_wheel_stable = 0;
    } else if (++s_wheel_stable >= DEBOUNCE_SAMPLES || (raw && muse_state_asleep())) {
        /* Asleep, a press is what woke the input task: it counts on its first sample. */
        s_wheel_stable = 0;
        s_wheel_down = raw;
        if (raw) {
            muse_input_press_seen_up(up_seq);   /* it begins at its debounced edge */
        }
        ev = raw ? MUSE_BTN_TALK_PRESS : MUSE_BTN_TALK_RELEASE;
    }
    if (!s_wheel_down && !raw) {
        up_seq = seq;
    }
    return ev;
}

/* Keep the encoder's direction and sub-step remainder for reply navigation. */
static unsigned poll_wheel_turn(void)
{
    static int moved;
    int n = 0;
    if (s_paused) {
        if (!s_wheel_moved) return 0;
        s_wheel_moved = false;
        moved = 0;
        /* PCNT stops during sleep; the first edge opens the first page. */
        return MUSE_BTN_REVIEW_NEXT;
    } else if (pcnt_unit_get_count(s_knob, &n) == ESP_OK && n) {
        pcnt_unit_clear_count(s_knob);
    }
    moved += n;
    if (abs(moved) >= TURN_COUNTS) {
        unsigned ev = moved > 0 ? MUSE_BTN_REVIEW_NEXT : MUSE_BTN_REVIEW_PREV;
        moved %= TURN_COUNTS;
        return ev;
    }
    return 0;
}

static unsigned poll_buttons(void)
{
    return poll_wheel_push() | poll_wheel_turn();
}

/*
 * Display paused: sleeps until the wheel turns (display_pause armed its
 * lines) or an expander input changes: the push, USB power, the charger, the
 * touch panel's interrupt. poll_buttons() reads the inputs before each wait,
 * which lets EXP_INT go high again. If it's low already, an input changed
 * since then: a noisy one can't make this poll faster than it did without
 * the wait.
 */
static void wait_buttons(int timeout_ms)
{
    if (s_wheel_stable) {
        vTaskDelay(pdMS_TO_TICKS(WAIT_DEBOUNCE_MS));
        return;
    }
    if (!gpio_get_level(EXP_INT)) {
        vTaskDelay(pdMS_TO_TICKS(WAIT_BUSY_MS));
        return;
    }
    gpio_wakeup_enable(EXP_INT, GPIO_INTR_LOW_LEVEL);
    gpio_intr_enable(EXP_INT);
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(timeout_ms));
    gpio_intr_disable(EXP_INT);
    gpio_wakeup_disable(EXP_INT);
}

/*
 * Battery voltage and Seeed's charge curve; the expander has the rest. The
 * battery is built in. The expander's BAT_DET line reads high with it charging
 * and charged, and neither Seeed's firmware nor xiaozhi's reads it. Taking it
 * as "no battery" kept Muse from ever counting as on battery.
 */
static esp_err_t read_power(muse_power_t *out)
{
    uint16_t in;
    ESP_RETURN_ON_ERROR(exp_read(&in), TAG, "expander read");
    out->usb = !(in & EXP_VBUS);
    out->charging = out->usb && (in & EXP_STDBY);
    out->charge_done = out->usb && !(in & EXP_STDBY);   /* the charger's STDBY: charge done */
    out->battery_pct = -1;
    out->battery_mv = 0;
    ESP_RETURN_ON_FALSE(s_cali, ESP_ERR_INVALID_STATE, TAG, "no ADC calibration");
    int v = battery_mv();
    ESP_RETURN_ON_FALSE(v > 0, ESP_FAIL, TAG, "adc read");
    out->battery_mv = v;
    int pct = (-v * v + 9016 * v - 19189000) / 10000;
    out->battery_pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    return ESP_OK;
}

static void panel_off(void *arg)
{
    (void)arg;
    esp_lcd_panel_disp_on_off(s_panel, false);
}

static esp_err_t power_off(void)
{
    set_brightness(0);
    muse_lcd_bands_run(panel_off, NULL);
    /* On battery, dropping the system rail cuts power once the wheel is up.
     * USB keeps the board on, so sleep until the wheel is pressed. */
    ESP_RETURN_ON_ERROR(exp_set(EXP_RAILS | EXP_PWR_AI | EXP_PWR_SYSTEM, false), TAG, "rails off");
    uint16_t in;
    while (exp_read(&in) == ESP_OK && !(in & EXP_WHEEL)) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    sleep_until_wheel();
    return ESP_FAIL;
}

/* SAFE mode's key: the wheel's press, on the expander as early_power()
 * reads it (exp_open: the bus and the expander, nothing more; SAFE skips init()). */
static bool safe_key(void)
{
    uint16_t in;
    return exp_open() == ESP_OK && exp_read(&in) == ESP_OK && !(in & EXP_WHEEL);
}

/*
 * (muse_charge_dark.h). With the system latch off, plugging USB in
 * powers the S3 anyway: VBUS reaches VCC_IN through the "VBAT & VUSB"
 * switch, ahead of the 3.3 V buck (schematic sheet 4, DC-DC 5 -> 3.3 V), so
 * a cold boot with VBUS and the wheel up is USB turning it on, and the board
 * runs from USB while U3 charges the cell. Called from app_main before
 * init(): it touches the expander's outputs only on USB, for the battery
 * divider (EXP_PWR_BAT_ADC), and never the latch.
 */
static esp_err_t early_power(muse_cd_reading_t *out)
{
    static bool s_first = true;
    static bool s_wheel_boot;
    uint16_t in;
    ESP_RETURN_ON_ERROR(exp_open(), TAG, "expander");
    ESP_RETURN_ON_ERROR(exp_read(&in), TAG, "expander read");
    if (s_first) {
        s_first = false;
        uint32_t causes = esp_sleep_get_wakeup_causes();
        if (causes) {
            /* Which input changed since the sleep (what woke a power-off on USB). */
            bool known = (uint16_t)(s_slept_inputs >> 16) == (uint16_t)~s_slept_inputs;
            unsigned changed = known ? (unsigned)(in ^ (uint16_t)s_slept_inputs) : 0xFFFFu;
            ESP_LOGI(TAG, "woke from deep sleep: causes 0x%lx, inputs 0x%04x, changed 0x%04x%s, INT %d",
                     (unsigned long)causes, in, changed, changed == EXP_TP_INT ? " (touch INT only)" : "",
                     gpio_get_level(EXP_INT));
        }
        if ((causes & BIT(ESP_SLEEP_WAKEUP_EXT0)) && (in & EXP_WHEEL)) {
            /* Powered off on USB, and the charger or VBUS woke us, not the
             * wheel: back to sleep before Link or BLE start (as init() does). */
            sleep_until_wheel();
        }
        s_wheel_boot = !(in & EXP_WHEEL);
        ESP_LOGI(TAG, "power-up: %s, USB %s", s_wheel_boot ? "wheel held" : "wheel up",
                 in & EXP_VBUS ? "absent" : "present");
    }
    out->usb = !(in & EXP_VBUS);
    out->usb_on = out->usb && !s_wheel_boot;
    out->by_key = s_wheel_boot || !(in & EXP_WHEEL);
    out->battery_mv = 0;
    if (out->usb) {
        if (!(s_exp_out & EXP_PWR_BAT_ADC)) {
            s_exp_out |= EXP_PWR_BAT_ADC;
            ESP_RETURN_ON_ERROR(exp_write(EXP_REG_OUTPUT, s_exp_out), TAG, "battery divider");
            ESP_RETURN_ON_ERROR(exp_write(EXP_REG_CONFIG, EXP_INPUTS), TAG, "expander config");
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        ESP_RETURN_ON_ERROR(adc_open(), TAG, "adc");
        out->battery_mv = battery_mv();
    }
    return ESP_OK;
}

/* From the hold: the latch was never set, so without USB the board is
 * already off; on USB, sleep until the wheel as power_off() does. */
static esp_err_t early_power_off(void)
{
    ESP_RETURN_ON_ERROR(exp_open(), TAG, "expander");
    s_exp_out = 0;
    exp_write(EXP_REG_OUTPUT, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    sleep_until_wheel();
    return ESP_FAIL;
}

#if CONFIG_MUSE_POWER_TEST
/* Diagnostic-only hooks. Reference: Seeed SenseCAP-Watcher-Firmware
 * 8e37f7c components/sensecap-watcher/{sensecap-watcher.c,include/sensecap-watcher.h}:
 * PCA9535 input mask 0x20ff; P1.1 LCD+touch, P1.4 PA enable (NOT codec rail),
 * P1.7 battery divider. Schematic names and normal board pin map agree.
 * Do not switch SD/Grove, drive GPIO3 (ADC), or reflash the Himax.
 */
#include <math.h>
#include "driver/uart.h"
#include "esp_attr.h"
#include "soc/gpio_struct.h"
#include "soc/gpio_periph.h"
#include "soc/gpio_sig_map.h"
#include "soc/io_mux_reg.h"

static bool s_ptest_lcd_on, s_ptest_pwm, s_ptest_audio_attempted, s_ptest_audio_failed;
static bool s_ptest_audio_poisoned, s_ptest_usb_dryrun;
void muse_ptest_board_usb_dryrun(bool on) { s_ptest_usb_dryrun = on; }
static muse_ptest_codec_regs_t s_ptest_codec_regs;
static bool s_ptest_spk_open, s_ptest_mic_open;
static muse_ptest_codec_t s_ptest_codec_state = MUSE_PTEST_CODEC_COLD;
static uint16_t s_ptest_knobs;
static bool s_ptest_i2s_parked, s_ptest_uart_parked;
static uint64_t s_ptest_held_mask;
#define PTEST_HOLD_MAGIC 0x50544844u
#define PTEST_WARM_MAGIC 0x5054574du
static RTC_NOINIT_ATTR volatile struct { uint32_t magic, inverse, warm_magic, warm_inverse; } s_ptest_hold_owner;
_Static_assert(sizeof(s_ptest_hold_owner) == MUSE_PTEST_RTC_RECOVERY_BYTES, "recovery markers RTC budget");
static void ptest_mark_warm(void)
{
    s_ptest_hold_owner.warm_inverse = ~PTEST_WARM_MAGIC;
    s_ptest_hold_owner.warm_magic = PTEST_WARM_MAGIC;
    __sync_synchronize(); /* before ANY constructor/partial hardware write */
}
bool muse_ptest_board_warm_seen(void)
{
    return s_ptest_hold_owner.warm_magic == PTEST_WARM_MAGIC && s_ptest_hold_owner.warm_inverse == ~PTEST_WARM_MAGIC;
}
bool muse_ptest_board_deep_holds_owned(void)
{
    return s_ptest_hold_owner.magic == PTEST_HOLD_MAGIC && s_ptest_hold_owner.inverse == ~PTEST_HOLD_MAGIC;
}
/* Schematic A1: I2C0 R30/R31 2.2k to VCC_3V3; EXP_INT R131 10k;
 * knob R122/R123 100k. GPIO4/5/6 are shared Himax/SD SPI, 21 camera CS,
 * 46 SD CS (R154, external pulldown R162); 17/18 Himax UART. RGB40 DIN
 * goes through R111 220R. These are connected nets, never arbitrary NCs. */
static const gpio_num_t s_ptest_i2s_pins[] = { I2S_MCLK, I2S_BCLK, I2S_WS, I2S_DOUT, I2S_DIN };
static const gpio_num_t s_ptest_unused_pins[] = { CAM_SCLK, CAM_MOSI, CAM_MISO, CAM_CS, GPIO_NUM_46, GPIO_NUM_17, GPIO_NUM_18 };
static const gpio_num_t s_ptest_pull_pins[] = { I2C_SDA, I2C_SCL, EXP_INT, KNOB_A, KNOB_B };
typedef struct { gpio_num_t pin; gpio_io_config_t io; uint32_t matrix_out; int level; } ptest_pin_save_t;
static ptest_pin_save_t s_ptest_i2s_save[5], s_ptest_unused_save[7], s_ptest_pull_save[5];
static size_t s_ptest_i2s_saved, s_ptest_unused_saved, s_ptest_pull_saved;

static int ptest_latch(gpio_num_t pin)
{
    return pin < 32 ? (GPIO.out >> pin) & 1 : (GPIO.out1.val >> (pin - 32)) & 1;
}
static esp_err_t ptest_snapshot(const gpio_num_t *pins, size_t n, ptest_pin_save_t *saved, size_t *count)
{
    *count = 0;
    for (size_t i = 0; i < n; i++) {
        saved[i].pin = pins[i];
        ESP_RETURN_ON_ERROR(gpio_get_io_config(pins[i], &saved[i].io), TAG, "pin snapshot");
        saved[i].matrix_out = GPIO.func_out_sel_cfg[pins[i]].val;
        saved[i].level = ptest_latch(pins[i]);
        (*count)++;
    }
    return ESP_OK;
}
static esp_err_t ptest_pin(gpio_num_t pin, gpio_mode_t mode, bool down)
{
    if (mode & GPIO_MODE_OUTPUT) { ESP_RETURN_ON_ERROR(gpio_set_level(pin, 0), TAG, "pin low latch"); }
    const gpio_config_t cfg = {
        .pin_bit_mask = BIT64(pin), .mode = mode,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = down ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "pin mode");
    if (rtc_gpio_is_valid_gpio(pin)) {
        ESP_RETURN_ON_ERROR(rtc_gpio_pullup_dis(pin), TAG, "RTC pullup off");
        ESP_RETURN_ON_ERROR(down ? rtc_gpio_pulldown_en(pin) : rtc_gpio_pulldown_dis(pin), TAG, "RTC pulldown");
    }
    return ESP_OK;
}
static esp_err_t ptest_restore_pins(ptest_pin_save_t *saved, size_t *count)
{
    for (size_t i = 0; i < *count; i++) {
        ptest_pin_save_t *s = &saved[i];
        gpio_mode_t mode = (s->io.ie ? GPIO_MODE_INPUT : 0) | (s->io.oe ? GPIO_MODE_OUTPUT : 0);
        if (s->io.od) { mode |= GPIO_MODE_DEF_OD; }
        ESP_RETURN_ON_ERROR(gpio_set_level(s->pin, s->level), TAG, "restore latch");
        const gpio_config_t cfg = { .pin_bit_mask = BIT64(s->pin), .mode = mode,
            .pull_up_en = s->io.pu, .pull_down_en = s->io.pd, .intr_type = GPIO_INTR_DISABLE };
        ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "restore pin");
        ESP_RETURN_ON_ERROR(gpio_set_drive_capability(s->pin, s->io.drv), TAG, "restore drive");
        /* gpio_config disconnects output matrices. Restore the exact stopped
         * I2S (or boot-default) routing, polarity and peripheral OE selection. */
        PIN_FUNC_SELECT(GPIO_PIN_MUX_REG[s->pin], s->io.fun_sel);
        GPIO.func_out_sel_cfg[s->pin].val = s->matrix_out;
        ESP_RETURN_ON_ERROR(s->io.slp_sel ? gpio_sleep_sel_en(s->pin) : gpio_sleep_sel_dis(s->pin), TAG, "restore SLP_SEL");
        if (rtc_gpio_is_valid_gpio(s->pin)) {
            ESP_RETURN_ON_ERROR(s->io.pu ? rtc_gpio_pullup_en(s->pin) : rtc_gpio_pullup_dis(s->pin), TAG, "restore RTC PU");
            ESP_RETURN_ON_ERROR(s->io.pd ? rtc_gpio_pulldown_en(s->pin) : rtc_gpio_pulldown_dis(s->pin), TAG, "restore RTC PD");
        }
    }
    *count = 0;
    return ESP_OK;
}

esp_err_t muse_ptest_board_uart_restore(void)
{
    if (!s_ptest_uart_parked) { return ESP_OK; }
    ESP_RETURN_ON_ERROR(uart_set_pin(CONFIG_ESP_CONSOLE_UART_NUM, GPIO_NUM_43, GPIO_NUM_44,
                                   UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE), TAG, "restore UART0");
    s_ptest_uart_parked = false;
    s_ptest_knobs &= ~MUSE_PTEST_UART_HIZ;
    return ESP_OK;
}

esp_err_t muse_ptest_board_release_deep_holds(void)
{
    const gpio_num_t pins[] = { I2S_MCLK, I2S_BCLK, I2S_WS, I2S_DOUT, GPIO_NUM_40 };
    /* Called on boot only when the valid journal owns these holds. Program
     * the same low state before release, avoiding an output glitch. */
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        ESP_RETURN_ON_ERROR(ptest_pin(pins[i], GPIO_MODE_OUTPUT, false), TAG, "held pin low");
        ESP_RETURN_ON_ERROR(gpio_hold_dis(pins[i]), TAG, "release held pin");
        ESP_RETURN_ON_ERROR(ptest_pin(pins[i], GPIO_MODE_DISABLE, false), TAG, "released pin safe hiz");
    }
    gpio_deep_sleep_hold_dis();
    __sync_synchronize();
    s_ptest_hold_owner.magic = 0; /* clear ownership only after every release */
    s_ptest_hold_owner.inverse = 0;
    s_ptest_held_mask = 0;
    s_ptest_knobs &= ~MUSE_PTEST_GPIO_HOLD;
    return ESP_OK;
}

static esp_err_t ptest_revert_knobs(void)
{
    esp_sleep_enable_gpio_switch(false);
    if (s_ptest_held_mask || muse_ptest_board_deep_holds_owned()) { ESP_RETURN_ON_ERROR(muse_ptest_board_release_deep_holds(), TAG, "release own holds"); }
    ESP_RETURN_ON_ERROR(muse_ptest_board_uart_restore(), TAG, "UART unpark");
    ESP_RETURN_ON_ERROR(ptest_restore_pins(s_ptest_i2s_save, &s_ptest_i2s_saved), TAG, "I2S unpark");
    s_ptest_i2s_parked = false;
    ESP_RETURN_ON_ERROR(ptest_restore_pins(s_ptest_pull_save, &s_ptest_pull_saved), TAG, "pull restore");
    ESP_RETURN_ON_ERROR(ptest_restore_pins(s_ptest_unused_save, &s_ptest_unused_saved), TAG, "unused restore");
    if (s_ptest_knobs & MUSE_PTEST_RGB_LOW) { ESP_RETURN_ON_ERROR(ptest_pin(GPIO_NUM_40, GPIO_MODE_DISABLE, false), TAG, "RGB hiz restore"); }
    s_ptest_knobs = 0;
    return ESP_OK;
}

static esp_err_t ptest_apply_knobs(uint16_t knobs)
{
    if ((knobs & (MUSE_PTEST_I2S_LOW | MUSE_PTEST_I2S_HIZ)) == (MUSE_PTEST_I2S_LOW | MUSE_PTEST_I2S_HIZ)) { return ESP_ERR_INVALID_ARG; }
    if (knobs & (MUSE_PTEST_I2S_LOW | MUSE_PTEST_I2S_HIZ)) {
        ESP_RETURN_ON_FALSE(!s_ptest_spk_open && !s_ptest_mic_open, ESP_ERR_INVALID_STATE, TAG, "park open codecs");
        ESP_RETURN_ON_ERROR(ptest_snapshot(s_ptest_i2s_pins, 5, s_ptest_i2s_save, &s_ptest_i2s_saved), TAG, "save I2S");
        s_ptest_i2s_parked = true;
        for (size_t i = 0; i < 5; i++) {
            bool low = (knobs & MUSE_PTEST_I2S_LOW) != 0;
            ESP_RETURN_ON_ERROR(ptest_pin(s_ptest_i2s_pins[i], !low ? GPIO_MODE_DISABLE : i == 4 ? GPIO_MODE_INPUT : GPIO_MODE_OUTPUT, low && i == 4), TAG, "park I2S");
        }
        s_ptest_knobs |= knobs & (MUSE_PTEST_I2S_LOW | MUSE_PTEST_I2S_HIZ);
    }
    if (knobs & MUSE_PTEST_UART_HIZ) {
        muse_ptest_readback_t p = {0};
        ESP_RETURN_ON_ERROR(muse_ptest_board_power(&p), TAG, "park UART VBUS");
        ESP_RETURN_ON_FALSE(!p.usb || s_ptest_usb_dryrun, ESP_ERR_INVALID_STATE, TAG, "UART on USB");
        /* uart_write_bytes can return with a FIFO tail still on the wire. */
        ESP_RETURN_ON_ERROR(uart_wait_tx_done(CONFIG_ESP_CONSOLE_UART_NUM, pdMS_TO_TICKS(1000)), TAG, "UART TX drain before parking");
        s_ptest_uart_parked = true; /* publish before either pin changes */
        ESP_RETURN_ON_ERROR(ptest_pin(GPIO_NUM_43, GPIO_MODE_DISABLE, false), TAG, "UART TX hiz");
        ESP_RETURN_ON_ERROR(ptest_pin(GPIO_NUM_44, GPIO_MODE_DISABLE, false), TAG, "UART RX hiz");
        s_ptest_knobs |= MUSE_PTEST_UART_HIZ;
    }
    if (knobs & MUSE_PTEST_RGB_LOW) {
        s_ptest_knobs |= MUSE_PTEST_RGB_LOW;
        ESP_RETURN_ON_ERROR(ptest_pin(GPIO_NUM_40, GPIO_MODE_OUTPUT, false), TAG, "RGB low");
    }
    if (knobs & MUSE_PTEST_PULLS_OFF) {
        ESP_RETURN_ON_ERROR(ptest_snapshot(s_ptest_pull_pins, 5, s_ptest_pull_save, &s_ptest_pull_saved), TAG, "save pulls");
        for (size_t i = 0; i < 5; i++) {
            gpio_num_t pin = s_ptest_pull_pins[i];
            if (i >= 3) { ESP_RETURN_ON_ERROR(ptest_pin(pin, GPIO_MODE_DISABLE, false), TAG, "knob hiz no wake"); }
            else {
                ESP_RETURN_ON_ERROR(gpio_pullup_dis(pin), TAG, "digital PU off");
                ESP_RETURN_ON_ERROR(gpio_pulldown_dis(pin), TAG, "digital PD off");
                if (rtc_gpio_is_valid_gpio(pin)) {
                    ESP_RETURN_ON_ERROR(rtc_gpio_pullup_dis(pin), TAG, "RTC PU off");
                    ESP_RETURN_ON_ERROR(rtc_gpio_pulldown_dis(pin), TAG, "RTC PD off");
                }
            }
        }
        s_ptest_knobs |= MUSE_PTEST_PULLS_OFF;
    }
    if (knobs & MUSE_PTEST_UNUSED_HIZ) {
        /* GPIO4/5/6 are SD/Himax shared; no driver owns these in this image.
         * Expander SD(8)/AI(11) rail-off readback is mandatory before parking. */
        ESP_RETURN_ON_FALSE(!(s_exp_out & (BIT(8) | EXP_PWR_AI)), ESP_ERR_INVALID_STATE, TAG, "unused rails on");
        ESP_RETURN_ON_ERROR(ptest_snapshot(s_ptest_unused_pins, 7, s_ptest_unused_save, &s_ptest_unused_saved), TAG, "save unused");
        for (size_t i = 0; i < 7; i++) { ESP_RETURN_ON_ERROR(ptest_pin(s_ptest_unused_pins[i], GPIO_MODE_DISABLE, false), TAG, "unused hiz"); }
        s_ptest_knobs |= MUSE_PTEST_UNUSED_HIZ;
    }
    if (knobs & MUSE_PTEST_GPIO_ISOLATE) {
        esp_sleep_config_gpio_isolate();
        esp_sleep_enable_gpio_switch(true);
        /* Exempt only explicit driven-low pads; never MSPI or analog GPIO3.
         * Apply after global enable (it would otherwise re-enable SLP_SEL). */
        const gpio_num_t lcd[] = { TP_SDA, TP_SCL, LCD_PCLK, LCD_D0, LCD_D1, LCD_D2, LCD_D3, LCD_CS, LCD_BL };
        for (size_t i = 0; i < sizeof(lcd) / sizeof(lcd[0]); i++) { ESP_RETURN_ON_ERROR(gpio_sleep_sel_dis(lcd[i]), TAG, "LCD low in sleep"); }
        if (knobs & MUSE_PTEST_I2S_LOW) {
            for (size_t i = 0; i < 4; i++) { ESP_RETURN_ON_ERROR(gpio_sleep_sel_dis(s_ptest_i2s_pins[i]), TAG, "I2S low in sleep"); }
            ESP_RETURN_ON_ERROR(gpio_sleep_set_direction(I2S_DIN, GPIO_MODE_INPUT), TAG, "DIN sleep input");
            ESP_RETURN_ON_ERROR(gpio_sleep_set_pull_mode(I2S_DIN, GPIO_PULLDOWN_ONLY), TAG, "DIN sleep pulldown");
        }
        if (knobs & MUSE_PTEST_RGB_LOW) { ESP_RETURN_ON_ERROR(gpio_sleep_sel_dis(GPIO_NUM_40), TAG, "RGB low in sleep"); }
        s_ptest_knobs |= MUSE_PTEST_GPIO_ISOLATE;
    }
    return ESP_OK;
}

esp_err_t muse_ptest_board_prepare_deep(bool held)
{
    if (!held) { return ESP_OK; }
    ESP_RETURN_ON_FALSE((s_ptest_knobs & (MUSE_PTEST_I2S_LOW | MUSE_PTEST_RGB_LOW)) == (MUSE_PTEST_I2S_LOW | MUSE_PTEST_RGB_LOW), ESP_ERR_INVALID_STATE, TAG, "deep hold requires low pins");
    /* Independent, tiny ownership bank survives a torn large run journal.
     * Claim all five pads before acquiring any: releasing an unheld owned
     * pad is safe, missing ownership after acquisition is not. */
    ptest_mark_warm(); /* ownership recovery may outlive the large warm journal */
    s_ptest_hold_owner.inverse = ~PTEST_HOLD_MAGIC;
    s_ptest_hold_owner.magic = PTEST_HOLD_MAGIC;
    __sync_synchronize();
    const gpio_num_t pins[] = { I2S_MCLK, I2S_BCLK, I2S_WS, I2S_DOUT, GPIO_NUM_40 };
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        ESP_RETURN_ON_ERROR(gpio_hold_en(pins[i]), TAG, "deep hold low");
        s_ptest_held_mask |= BIT64(pins[i]);
    }
    gpio_deep_sleep_hold_en();
    s_ptest_knobs |= MUSE_PTEST_GPIO_HOLD;
    return ESP_OK;
}

unsigned muse_ptest_board_codec_history(void) { return s_ptest_audio_attempted && s_ptest_codec_state == MUSE_PTEST_CODEC_COLD ? MUSE_PTEST_CODEC_INITIALIZED : s_ptest_codec_state; }
void muse_ptest_board_restore_codec_history(unsigned history)
{
    if (history >= MUSE_PTEST_CODEC_INITIALIZED && history <= MUSE_PTEST_CODEC_SUSPENDED) { s_ptest_codec_state = (muse_ptest_codec_t)history; }
}

static esp_codec_dev_handle_t s_ptest_spk, s_ptest_mic;
static SemaphoreHandle_t s_ptest_draw_done;
static int s_ptest_volume, s_ptest_battery_mv, s_ptest_expected_duty;
static uint32_t s_ptest_frames, s_ptest_adc_samples;
static int64_t s_ptest_next_adc_us;
static muse_ptest_load_t s_ptest_load;

static esp_err_t ptest_reg(uint8_t reg, uint16_t *out)
{
    uint8_t b[2];
    esp_err_t e = i2c_master_transmit_receive(s_exp, &reg, 1, b, sizeof(b), 50);
    if (!e) { *out = b[0] | b[1] << 8; }
    return e;
}

/* Only owned safe output bits. Shadow updates AFTER success, and readback
 * checks actual output + direction + input register, not just a cache. */
static esp_err_t ptest_set(uint16_t mask, bool on)
{
    const uint16_t allowed = EXP_PWR_SYSTEM | EXP_PWR_LCD | EXP_PWR_CODEC_PA | EXP_PWR_BAT_ADC;
    if (mask & ~allowed) { return ESP_ERR_INVALID_ARG; }
    uint16_t next = on ? s_exp_out | mask : s_exp_out & ~mask;
    esp_err_t e = exp_write(EXP_REG_OUTPUT, next);
    if (!e) { s_exp_out = next; }
    return e;
}

esp_err_t muse_ptest_board_init(void)
{
    return init();
}

esp_err_t muse_ptest_board_power(muse_ptest_readback_t *out)
{
    if (!out || !s_exp) { return ESP_ERR_INVALID_STATE; }
    uint16_t in;
    esp_err_t e = exp_read(&in);
    if (e) { return e; }
    out->input = in;
    out->usb = !(in & EXP_VBUS);
    out->charging = out->usb && (in & EXP_STDBY);
    /* ADC-independent, so gating works with rail off and without eFuse cal. */
    return ESP_OK;
}

static bool ptest_draw_complete(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *event, void *ctx)
{
    (void)io; (void)event; (void)ctx;
    BaseType_t wake = pdFALSE;
    xSemaphoreGiveFromISR(s_ptest_draw_done, &wake);
    return wake == pdTRUE;
}

static esp_err_t ptest_lcd_lines_low(void)
{
    /* Only the vendor's LCD/touch outputs, never a blanket pin loop. GPIO
     * config disconnects the peripheral output matrices before rail-off. */
    const gpio_config_t cfg = {
        .pin_bit_mask = BIT64(TP_SDA) | BIT64(TP_SCL) | BIT64(LCD_PCLK) | BIT64(LCD_D0) |
                        BIT64(LCD_D1) | BIT64(LCD_D2) | BIT64(LCD_D3) | BIT64(LCD_CS) | BIT64(LCD_BL),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "diagnostic LCD GPIO");
    const gpio_num_t pins[] = { TP_SDA, TP_SCL, LCD_PCLK, LCD_D0, LCD_D1, LCD_D2, LCD_D3, LCD_CS, LCD_BL };
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        ESP_RETURN_ON_ERROR(gpio_set_level(pins[i], 0), TAG, "diagnostic LCD low");
    }
    return ESP_OK;
}

static esp_err_t ptest_lcd_off(void)
{
    if (s_ptest_pwm) {
        ESP_RETURN_ON_ERROR(ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0), TAG, "backlight zero");
        ESP_RETURN_ON_ERROR(ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0), TAG, "backlight update");
    }
    if (s_ptest_lcd_on && s_panel) {
        ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(s_panel, false), TAG, "panel off");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io, (0x02 << 24) | (0x10 << 8), NULL, 0), TAG, "panel sleep");
        vTaskDelay(pdMS_TO_TICKS(120));
    }
    ESP_RETURN_ON_ERROR(ptest_lcd_lines_low(), TAG, "LCD lines");
    ESP_RETURN_ON_ERROR(ptest_set(EXP_PWR_LCD, false), TAG, "LCD rail off");
    s_ptest_lcd_on = false;
    return ESP_OK;
}

static esp_err_t ptest_lcd(int percent)
{
    if (!s_ptest_lcd_on) {
        ESP_RETURN_ON_ERROR(ptest_set(EXP_PWR_LCD, true), TAG, "LCD rail on");
        s_ptest_lcd_on = true; /* Cleanup must run even if setup fails. */
        vTaskDelay(pdMS_TO_TICKS(LCD_POWER_UP_MS));
        if (!s_panel) {
            const spi_bus_config_t bus = SPD2010_PANEL_BUS_QSPI_CONFIG(LCD_PCLK, LCD_D0, LCD_D1, LCD_D2, LCD_D3, LCD_CHUNK_BYTES);
            ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "diagnostic LCD SPI");
            s_ptest_draw_done = xSemaphoreCreateBinary();
            ESP_RETURN_ON_FALSE(s_ptest_draw_done, ESP_ERR_NO_MEM, TAG, "LCD done semaphore");
            esp_lcd_panel_io_spi_config_t io = SPD2010_PANEL_IO_QSPI_CONFIG(LCD_CS, ptest_draw_complete, NULL);
            io.pclk_hz = 40 * 1000 * 1000;
            ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi(LCD_HOST, &io, &s_io), TAG, "diagnostic LCD IO");
            spd2010_vendor_config_t vendor = { .flags.use_qspi_interface = 1 };
            const esp_lcd_panel_dev_config_t cfg = {
                .reset_gpio_num = GPIO_NUM_NC, .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
                .bits_per_pixel = 16, .vendor_config = &vendor,
            };
            ESP_RETURN_ON_ERROR(esp_lcd_new_panel_spd2010(s_io, &cfg, &s_panel), TAG, "diagnostic panel");
        } else {
            bool spi = true;
            lcd_bus(&spi);
        }
        ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "panel reset");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "panel init");
        uint8_t *black = heap_caps_calloc(1, LCD_CHUNK_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        ESP_RETURN_ON_FALSE(black, ESP_ERR_NO_MEM, TAG, "black stripe");
        esp_err_t e = ESP_OK;
        for (int y = 0; y < LCD_RES; y += 8) {
            e = esp_lcd_panel_draw_bitmap(s_panel, 0, y, LCD_RES, y + 8 < LCD_RES ? y + 8 : LCD_RES, black);
            if (e) { break; }
            if (xSemaphoreTake(s_ptest_draw_done, pdMS_TO_TICKS(1000)) != pdTRUE) { e = ESP_ERR_TIMEOUT; break; }
        }
        /* IO timeout may mean a DMA buffer is still in flight. Keep it alive
         * on failure (a bounded 6.6KiB diagnostic-only leak) rather than UAF. */
        if (!e) { free(black); }
        ESP_RETURN_ON_ERROR(e, TAG, "black draw");
        ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(s_panel, true), TAG, "panel display on");
    }
    if (!s_ptest_pwm) {
        const ledc_timer_config_t timer = {
            .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
            .timer_num = LEDC_TIMER_0, .freq_hz = 5000, .clk_cfg = LEDC_USE_XTAL_CLK,
        };
        ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "diagnostic PWM");
        s_ptest_pwm = true;
    }
    /* Rebind after rail-off GPIO matrix disconnect. No LVGL or touch bus. */
    const ledc_channel_config_t ch = {
        .gpio_num = LCD_BL, .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0,
        .duty = percent * 1023 / 100,
    };
    return ledc_channel_config(&ch);
}

static esp_err_t ptest_force_suspend(void);
static esp_err_t ptest_verify_suspended(void);
static esp_err_t ptest_audio_close(void)
{
    bool was_open = s_ptest_spk_open || s_ptest_mic_open;
    bool orphaned_warm = s_ptest_codec_state >= MUSE_PTEST_CODEC_INITIALIZED && (!s_ptest_spk || !s_ptest_mic);
    bool check_hw = was_open || s_ptest_audio_failed || orphaned_warm;
    bool force = s_ptest_audio_failed || orphaned_warm;
    if (s_ptest_audio_failed) { s_ptest_audio_poisoned = true; }
    esp_err_t first = ptest_set(EXP_PWR_CODEC_PA, false);
    /* Wrapper open may mark its own flags before failing. Close every owned
     * wrapper, not only ones whose open returned success to this caller. */
    if (s_ptest_spk) {
        int e = esp_codec_dev_close(s_ptest_spk);
        if (!first && e != ESP_CODEC_DEV_OK) { first = ESP_FAIL; }
        if (e == ESP_CODEC_DEV_OK) { s_ptest_spk_open = false; }
    }
    if (s_ptest_mic) {
        int e = esp_codec_dev_close(s_ptest_mic);
        if (!first && e != ESP_CODEC_DEV_OK) { first = ESP_FAIL; }
        if (e == ESP_CODEC_DEV_OK) { s_ptest_mic_open = false; }
    }
    if (!s_ptest_i2s_stopped) {
        const i2s_chan_handle_t channels[] = { s_ptest_tx, s_ptest_rx };
        bool stopped = true;
        for (size_t i = 0; i < 2; i++) {
            if (channels[i]) {
                esp_err_t e = i2s_channel_disable(channels[i]);
                if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
                    stopped = false;
                    if (!first) { first = e; }
                }
            }
        }
        s_ptest_i2s_stopped = stopped;
    }
    if (first && s_ptest_codec_state >= MUSE_PTEST_CODEC_INITIALIZED) {
        check_hw = force = true;
        s_ptest_audio_poisoned = true;
    }
    if (check_hw) {
        /* close ignores low-level errors. Explicit enable(false) both checks
         * errors and keeps the driver's enabled flag consistent for reuse.
         * Never do this to the intentional constructor-only initialized state. */
        const audio_codec_if_t *codecs[] = { s_ptest_dac_if, s_ptest_adc_if };
        for (size_t i = 0; i < 2; i++) {
            if (codecs[i] && (!codecs[i]->enable || codecs[i]->enable(codecs[i], false) != ESP_CODEC_DEV_OK)) {
                if (!first) { first = ESP_FAIL; }
                force = true;
                s_ptest_audio_poisoned = true;
            }
        }
        esp_err_t e = force ? ptest_force_suspend() : ptest_verify_suspended();
        if (e) {
            s_ptest_audio_poisoned = true;
            if (!first) { first = e; }
            if (!force) { ptest_force_suspend(); } /* best effort, preserve first error */
        }
        if (!first) {
            s_ptest_codec_state = MUSE_PTEST_CODEC_SUSPENDED;
            s_ptest_audio_failed = false;
        }
    }
    return first;
}

static esp_err_t ptest_audio_initialize(void)
{
    ESP_RETURN_ON_FALSE(!s_ptest_audio_poisoned, ESP_ERR_INVALID_STATE, TAG, "audio lifecycle poisoned");
    if (!s_ptest_spk || !s_ptest_mic) {
        ESP_RETURN_ON_FALSE(!s_ptest_i2s_parked, ESP_ERR_INVALID_STATE, TAG, "I2S parked");
        /* Do not retry a partially-created shared I2S bus on later commands. */
        ESP_RETURN_ON_FALSE(!s_ptest_audio_attempted, ESP_ERR_INVALID_STATE, TAG, "partial audio init");
        s_ptest_audio_attempted = s_ptest_audio_failed = true;
        ptest_mark_warm(); /* sticky across retained resets, even torn run journal */
        ESP_RETURN_ON_ERROR(audio_init(&s_ptest_spk, &s_ptest_mic), TAG, "diagnostic codecs");
        s_ptest_codec_state = MUSE_PTEST_CODEC_INITIALIZED;
        s_ptest_audio_failed = false;
    }
    return ESP_OK;
}

static esp_err_t ptest_audio_open(void)
{
    ESP_RETURN_ON_FALSE(!s_ptest_i2s_parked, ESP_ERR_INVALID_STATE, TAG, "audio open with parked I2S");
    ESP_RETURN_ON_ERROR(ptest_audio_initialize(), TAG, "audio initialized");
    s_ptest_audio_failed = true; /* Includes a failure after wrapper flags change. */
    s_ptest_i2s_stopped = false; /* wrapper open may enable DMA before failing */
    esp_codec_dev_sample_info_t fs = { .sample_rate = 16000, .channel = 2, .bits_per_sample = 16 };
    if (!s_ptest_spk_open) {
        s_ptest_spk_open = true;
        ESP_RETURN_ON_FALSE(esp_codec_dev_open(s_ptest_spk, &fs) == ESP_CODEC_DEV_OK, ESP_FAIL, TAG, "speaker open");
    }
    if (!s_ptest_mic_open) {
        s_ptest_mic_open = true;
        ESP_RETURN_ON_FALSE(esp_codec_dev_open(s_ptest_mic, &fs) == ESP_CODEC_DEV_OK, ESP_FAIL, TAG, "mic open");
    }
    ESP_RETURN_ON_FALSE(esp_codec_dev_set_out_vol(s_ptest_spk, 25) == ESP_CODEC_DEV_OK, ESP_FAIL, TAG, "bounded volume");
    s_ptest_volume = 25;
    ESP_RETURN_ON_FALSE(esp_codec_dev_set_in_gain(s_ptest_mic, 0.0f) == ESP_CODEC_DEV_OK, ESP_FAIL, TAG, "mic gain");
    /* Opening a codec may skip re-enabling an already-open shared data IF.
     * Ensure clocks, but accept already-enabled as the documented state. */
    s_ptest_i2s_stopped = false; /* enable may partially succeed */
    const i2s_chan_handle_t channels[] = { s_ptest_tx, s_ptest_rx };
    for (size_t i = 0; i < 2; i++) {
        esp_err_t e = i2s_channel_enable(channels[i]);
        ESP_RETURN_ON_FALSE(e == ESP_OK || e == ESP_ERR_INVALID_STATE, e, TAG, "I2S enable");
    }
    s_ptest_audio_failed = false;
    return ESP_OK;
}

static esp_err_t ptest_adc_init(void)
{
    if (!s_adc) {
        const adc_oneshot_unit_init_cfg_t unit = { .unit_id = ADC_UNIT_1 };
        ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&unit, &s_adc), TAG, "diagnostic ADC");
        const adc_oneshot_chan_cfg_t channel = { .atten = ADC_ATTEN_DB_2_5, .bitwidth = ADC_BITWIDTH_DEFAULT };
        ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc, BATT_ADC, &channel), TAG, "diagnostic ADC channel");
    }
    if (!s_cali) {
        const adc_cali_curve_fitting_config_t cfg = {
            .unit_id = ADC_UNIT_1, .chan = BATT_ADC, .atten = ADC_ATTEN_DB_2_5, .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        esp_err_t e = adc_cali_create_scheme_curve_fitting(&cfg, &s_cali);
        if (e == ESP_ERR_NOT_SUPPORTED) { return e; }
        ESP_RETURN_ON_ERROR(e, TAG, "ADC calibration");
    }
    return ESP_OK;
}

esp_err_t muse_ptest_board_apply(const muse_ptest_state_t *state)
{
    if (!state || !s_exp) { return ESP_ERR_INVALID_STATE; }
    if (state->load == MUSE_PTEST_UNSUPPORTED) { return ESP_ERR_NOT_SUPPORTED; }
    bool audio = state->load == MUSE_PTEST_CODECS_IDLE || state->load == MUSE_PTEST_MIC || state->load == MUSE_PTEST_SINE;
    ESP_RETURN_ON_FALSE(!audio || !(state->knobs & (MUSE_PTEST_I2S_LOW | MUSE_PTEST_I2S_HIZ)), ESP_ERR_INVALID_STATE, TAG, "audio conflicts with parked pins");
    ESP_RETURN_ON_ERROR(ptest_revert_knobs(), TAG, "revert diagnostic knobs");
    ESP_RETURN_ON_FALSE(state->codec_policy != MUSE_PTEST_CODEC_COLD || (!s_ptest_audio_attempted && s_ptest_codec_state == MUSE_PTEST_CODEC_COLD), ESP_ERR_INVALID_STATE, TAG, "cold codec label after init");
    ESP_RETURN_ON_FALSE(state->codec_policy != MUSE_PTEST_CODEC_INITIALIZED || s_ptest_codec_state != MUSE_PTEST_CODEC_SUSPENDED, ESP_ERR_INVALID_STATE, TAG, "never-opened codec label after suspend");
    s_ptest_load = state->load;
    s_ptest_frames = s_ptest_adc_samples = 0;
    s_ptest_battery_mv = 0;
    s_ptest_next_adc_us = 0;
    ESP_RETURN_ON_ERROR(ptest_set(EXP_PWR_SYSTEM, true), TAG, "system latch retained");
    /* Amp goes off before closing/reprogramming codecs, no power-up pop. */
    ESP_RETURN_ON_ERROR(ptest_set(EXP_PWR_CODEC_PA, false), TAG, "amp off");
    if (state->codec_policy == MUSE_PTEST_CODEC_INITIALIZED) {
        /* Constructors write ES8311 setup and enable ES7243(E) ADC. No
         * esp_codec_dev_open: wrapper close is a no-op, but stop I2S DMA. */
        ESP_RETURN_ON_ERROR(ptest_audio_initialize(), TAG, "constructor-only codecs");
        ESP_RETURN_ON_ERROR(ptest_audio_close(), TAG, "stop initialized I2S");
    } else if (state->codec_policy == MUSE_PTEST_CODEC_SUSPENDED) {
        ESP_RETURN_ON_ERROR(ptest_audio_open(), TAG, "codec suspend open");
        ESP_RETURN_ON_ERROR(ptest_audio_close(), TAG, "codec suspend close");
    } else {
        ESP_RETURN_ON_ERROR(audio ? ptest_audio_open() : ptest_audio_close(), TAG, "diagnostic audio state");
    }
    ESP_RETURN_ON_ERROR(state->backlight_pct < 0 ? ptest_lcd_off() : ptest_lcd(state->backlight_pct), TAG, "diagnostic LCD state");
    s_ptest_expected_duty = state->backlight_pct < 0 ? 0 : state->backlight_pct * 1023 / 100;
    bool adc = state->load == MUSE_PTEST_ADC_RAIL || state->load == MUSE_PTEST_ADC_SAMPLE;
    ESP_RETURN_ON_ERROR(ptest_set(EXP_PWR_BAT_ADC, adc), TAG, "ADC divider rail");
    if (state->load == MUSE_PTEST_ADC_SAMPLE) { ESP_RETURN_ON_ERROR(ptest_adc_init(), TAG, "ADC sampling available"); }
    if (state->amplifier) {
        ESP_RETURN_ON_ERROR(ptest_set(EXP_PWR_CODEC_PA, true), TAG, "amp on");
        vTaskDelay(pdMS_TO_TICKS(AMP_ON_MS));
    }
    return ptest_apply_knobs(state->knobs);
}

static esp_err_t ptest_codec_read(unsigned addr, const uint8_t *regs, size_t n, uint8_t *values, uint8_t *valid)
{
    i2c_master_dev_handle_t device = NULL;
    const i2c_device_config_t cfg = { .device_address = addr, .scl_speed_hz = 400000 };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c, &cfg, &device), TAG, "codec snapshot handle");
    esp_err_t first = ESP_OK;
    for (size_t i = 0; i < n; i++) {
        esp_err_t e = i2c_master_transmit_receive(device, &regs[i], 1, &values[i], 1, 50);
        if (!e) { *valid |= (uint8_t)(1u << i); }
        else {
            ESP_LOGE(TAG, "codec @%02x reg %02x read error %x", addr, regs[i], (unsigned)e);
            if (!first) { first = e; }
        }
    }
    esp_err_t cleanup = i2c_master_bus_rm_device(device);
    return first ? first : cleanup;
}

static esp_err_t ptest_adc_discover(void)
{
    if (s_ptest_adc_addr == ES7243_ADDR || s_ptest_adc_addr == ES7243E_ADDR) { return ESP_OK; }
    if (i2c_master_probe(s_i2c, ES7243_ADDR, 50) == ESP_OK) { s_ptest_adc_addr = ES7243_ADDR; return ESP_OK; }
    ESP_RETURN_ON_ERROR(i2c_master_probe(s_i2c, ES7243E_ADDR, 50), TAG, "ADC snapshot probe");
    s_ptest_adc_addr = ES7243E_ADDR;
    return ESP_OK;
}

static esp_err_t ptest_codec_snapshot(void)
{
    static const uint8_t dac_regs[] = {0x00,0x01,0x02,0x0d,0x0e,0x12,0x14};
    static const uint8_t old_regs[] = {0x00,0x05,0x06};
    static const uint8_t new_regs[] = {0x00,0x01,0x04,0xf9};
    memset(&s_ptest_codec_regs, 0, sizeof(s_ptest_codec_regs));
    esp_err_t first = ptest_codec_read(ES8311_CODEC_DEFAULT_ADDR >> 1, dac_regs, 7, s_ptest_codec_regs.dac, &s_ptest_codec_regs.dac_mask);
    esp_err_t e = ptest_adc_discover();
    if (!e) {
        bool old = s_ptest_adc_addr == ES7243_ADDR;
        s_ptest_codec_regs.adc_variant = old ? 1 : 2;
        e = ptest_codec_read(s_ptest_adc_addr, old ? old_regs : new_regs, old ? 3 : 4, s_ptest_codec_regs.adc, &s_ptest_codec_regs.adc_mask);
    }
    if (!first) { first = e; }
    if (!first && !s_ptest_spk_open && !s_ptest_mic_open) {
        const uint8_t *d = s_ptest_codec_regs.dac, *a = s_ptest_codec_regs.adc;
        if (s_ptest_codec_state == MUSE_PTEST_CODEC_INITIALIZED) {
            bool adc = s_ptest_codec_regs.adc_variant == 1 ? a[0] == 1 && a[1] == 0x13 && a[2] == 0 : a[0] == 0x80 && a[1] == 0x3a && a[2] == 1 && a[3] == 0;
            s_ptest_codec_regs.expected = d[3] == 0xfa && adc; /* constructor-final writes */
        } else if (s_ptest_codec_state == MUSE_PTEST_CODEC_SUSPENDED) {
            bool adc = s_ptest_codec_regs.adc_variant == 1 ? a[2] == 0x5c : a[0] == 0x1e && a[1] == 0 && a[2] == 1 && a[3] == 1;
            s_ptest_codec_regs.expected = d[1] == 0 && d[2] == 0 && d[3] == 0xfc && d[4] == 0xff && d[5] == 2 && d[6] == 0 && adc;
        }
    }
    return first; /* values, including mismatches, are evidence, never ESP_FAIL */
}

void muse_ptest_board_codec_regs(muse_ptest_codec_regs_t *out)
{
    if (out) { *out = s_ptest_codec_regs; }
}

static esp_err_t ptest_verify_suspended(void)
{
    return ptest_codec_snapshot(); /* transport check, not a chip-value assertion */
}

static esp_err_t ptest_codec_sequence(unsigned addr, const uint8_t regs[][2], size_t n)
{
    i2c_master_dev_handle_t device = NULL;
    const i2c_device_config_t cfg = { .device_address = addr, .scl_speed_hz = 400000 };
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(s_i2c, &cfg, &device), TAG, "shutdown handle");
    esp_err_t first = ESP_OK;
    for (size_t i = 0; i < n; i++) {
        esp_err_t e = i2c_master_transmit(device, regs[i], 2, 50);
        if (!first && e) { first = e; } /* attempt rest, never erase an earlier error */
    }
    esp_err_t cleanup = i2c_master_bus_rm_device(device);
    return first ? first : cleanup;
}

static esp_err_t ptest_force_suspend(void)
{
    /* esp_codec_dev 1.5.11 vendor suspend sequences, sole diagnostic codec
     * ownership, amp already off and DMA stopped. Error/missing-wrapper
     * recovery only; never cold or intentional constructor-only measurement. */
    ptest_mark_warm(); /* includes warm bootstrap from a valid older journal */
    static const uint8_t dac[][2] = {
        {0x32,0x00},{0x17,0x00},{0x0e,0xff},{0x12,0x02},{0x14,0x00},
        {0x0d,0xfa},{0x15,0x00},{0x02,0x10},{0x00,0x00},{0x00,0x1f},
        {0x01,0x30},{0x01,0x00},{0x45,0x00},{0x0d,0xfc},{0x02,0x00},
    };
    static const uint8_t adc_old[][2] = {
        {0x06,0x05},{0x05,0x1b},{0x06,0x5c},{0x07,0x3f},{0x08,0x4b},{0x09,0x9f},
    };
    static const uint8_t adc_new[][2] = {
        {0x04,0x02},{0x04,0x01},{0xf7,0x30},{0xf9,0x01},{0x16,0xff},
        {0x17,0x00},{0x01,0x38},{0x20,0x00},{0x21,0x00},{0x00,0x00},
        {0x00,0x1e},{0x01,0x30},{0x01,0x00},
    };
    esp_err_t first = ptest_codec_sequence(ES8311_CODEC_DEFAULT_ADDR >> 1, dac, sizeof(dac) / sizeof(dac[0]));
    esp_err_t e = ptest_adc_discover();
    if (!e) {
        e = s_ptest_adc_addr == ES7243_ADDR
            ? ptest_codec_sequence(s_ptest_adc_addr, adc_old, sizeof(adc_old) / sizeof(adc_old[0]))
            : ptest_codec_sequence(s_ptest_adc_addr, adc_new, sizeof(adc_new) / sizeof(adc_new[0]));
    }
    if (!first) { first = e; }
    e = ptest_verify_suspended();
    return first ? first : e;
}

static esp_err_t ptest_check_knobs(void)
{
    gpio_io_config_t io;
    if (s_ptest_knobs & (MUSE_PTEST_I2S_LOW | MUSE_PTEST_I2S_HIZ)) {
        for (size_t i = 0; i < 5; i++) {
            ESP_RETURN_ON_ERROR(gpio_get_io_config(s_ptest_i2s_pins[i], &io), TAG, "I2S pin readback");
            bool low = (s_ptest_knobs & MUSE_PTEST_I2S_LOW) != 0;
            bool match = low ? i == 4 ? io.ie && !io.oe && io.pd && !io.pu : io.oe && !io.pu && !io.pd && io.sig_out == SIG_GPIO_OUT_IDX && !ptest_latch(s_ptest_i2s_pins[i]) : !io.ie && !io.oe && !io.pu && !io.pd;
            ESP_RETURN_ON_FALSE(match, ESP_FAIL, TAG, "I2S parking mismatch");
        }
    }
    if (s_ptest_knobs & MUSE_PTEST_UART_HIZ) {
        const gpio_num_t pins[] = { GPIO_NUM_43, GPIO_NUM_44 };
        for (size_t i = 0; i < 2; i++) {
            ESP_RETURN_ON_ERROR(gpio_get_io_config(pins[i], &io), TAG, "UART pin readback");
            ESP_RETURN_ON_FALSE(!io.ie && !io.oe && !io.pu && !io.pd, ESP_FAIL, TAG, "UART parking mismatch");
        }
    }
    if (s_ptest_knobs & MUSE_PTEST_RGB_LOW) {
        ESP_RETURN_ON_ERROR(gpio_get_io_config(GPIO_NUM_40, &io), TAG, "RGB readback");
        ESP_RETURN_ON_FALSE(io.oe && io.sig_out == SIG_GPIO_OUT_IDX && !ptest_latch(GPIO_NUM_40), ESP_FAIL, TAG, "RGB low mismatch");
    }
    if (s_ptest_knobs & MUSE_PTEST_PULLS_OFF) {
        for (size_t i = 0; i < 5; i++) {
            ESP_RETURN_ON_ERROR(gpio_get_io_config(s_ptest_pull_pins[i], &io), TAG, "pull readback");
            ESP_RETURN_ON_FALSE(!io.pu && !io.pd && (i < 3 || (!io.ie && !io.oe)), ESP_FAIL, TAG, "pull/knob mismatch");
        }
    }
    if (s_ptest_knobs & MUSE_PTEST_UNUSED_HIZ) {
        ESP_RETURN_ON_FALSE(!(s_exp_out & (BIT(8) | EXP_PWR_AI)), ESP_FAIL, TAG, "unused rails changed");
        for (size_t i = 0; i < 7; i++) {
            ESP_RETURN_ON_ERROR(gpio_get_io_config(s_ptest_unused_pins[i], &io), TAG, "unused readback");
            ESP_RETURN_ON_FALSE(!io.ie && !io.oe && !io.pu && !io.pd, ESP_FAIL, TAG, "unused pin mismatch");
        }
    }
    ESP_RETURN_ON_ERROR(gpio_get_io_config(EXP_INT, &io), TAG, "sleep switch readback");
    ESP_RETURN_ON_FALSE(io.slp_sel == ((s_ptest_knobs & MUSE_PTEST_GPIO_ISOLATE) != 0), ESP_FAIL, TAG, "sleep switch mismatch");
    return ESP_OK;
}

esp_err_t muse_ptest_board_readback(muse_ptest_readback_t *out)
{
    if (!out) { return ESP_ERR_INVALID_ARG; }
    memset(&s_ptest_codec_regs, 0, sizeof(s_ptest_codec_regs));
    out->codec_state = s_ptest_codec_state;
    ESP_RETURN_ON_ERROR(muse_ptest_board_power(out), TAG, "diagnostic VBUS read");
    ESP_RETURN_ON_ERROR(ptest_reg(EXP_REG_OUTPUT, &out->output), TAG, "output readback");
    ESP_RETURN_ON_ERROR(ptest_reg(EXP_REG_CONFIG, &out->direction), TAG, "direction readback");
    const uint16_t outputs = (uint16_t)~EXP_INPUTS;
    ESP_RETURN_ON_FALSE(out->direction == EXP_INPUTS && out->output == s_exp_out &&
                        (out->input & outputs) == (out->output & outputs), ESP_FAIL, TAG, "expander mismatch");
    out->backlight_duty = s_ptest_pwm ? (int)ledc_get_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0) : -1;
    ESP_RETURN_ON_FALSE(!s_ptest_pwm || out->backlight_duty == s_ptest_expected_duty, ESP_FAIL, TAG, "backlight duty mismatch");
    out->codecs_open = s_ptest_spk_open && s_ptest_mic_open;
    out->configured_volume = s_ptest_volume;
    out->battery_mv = s_ptest_battery_mv;
    out->io_frames = s_ptest_frames;
    out->adc_samples = s_ptest_adc_samples;
    ESP_RETURN_ON_ERROR(ptest_check_knobs(), TAG, "diagnostic knob readback");
    out->knobs_applied = s_ptest_knobs;
    out->codec_state = s_ptest_codec_state;
    ESP_RETURN_ON_ERROR(ptest_codec_snapshot(), TAG, "codec register transport");
    return ESP_OK;
}

esp_err_t muse_ptest_board_service(muse_ptest_load_t load)
{
    if (load != s_ptest_load) { return ESP_ERR_INVALID_STATE; }
    if (load == MUSE_PTEST_MIC || load == MUSE_PTEST_SINE) {
        /* A 10ms chunk, bounded 100ms DMA timeout. No voice/network task and
         * no buffers saved. Sine is -18dBFS PEAK, not RMS, on both slots. */
        int16_t pcm[160 * 2];
        size_t transferred = 0;
        esp_err_t e;
        if (load == MUSE_PTEST_MIC) {
            e = i2s_channel_read(s_ptest_rx, pcm, sizeof(pcm), &transferred, 100);
        } else {
            /* 16 samples/period at 16kHz. Fixed table avoids per-sample libm
             * load: +/-4125 ~= 32767 * 10^(-18/20). */
            static const int16_t tone[16] = { 0,1579,2917,3811,4125,3811,2917,1579,0,-1579,-2917,-3811,-4125,-3811,-2917,-1579 };
            for (size_t i = 0; i < 160; i++) { pcm[2*i] = pcm[2*i+1] = tone[i % 16]; }
            e = i2s_channel_write(s_ptest_tx, pcm, sizeof(pcm), &transferred, 100);
        }
        if (e) { return e; }
        if (transferred != sizeof(pcm)) { return ESP_FAIL; }
        s_ptest_frames += transferred / (2 * sizeof(int16_t));
    } else if (load == MUSE_PTEST_ADC_SAMPLE && esp_timer_get_time() >= s_ptest_next_adc_us) {
        muse_power_t p = {0};
        ESP_RETURN_ON_ERROR(read_power(&p), TAG, "calibrated ADC samples");
        s_ptest_battery_mv = p.battery_mv;
        s_ptest_adc_samples += 8;
        s_ptest_next_adc_us = esp_timer_get_time() + 1000000;
    }
    return ESP_OK;
}
#endif

/* SAFE mode (muse_board_t.safe_display_off): the backlight off (active high: its PWM's duty 0). */
static void safe_display_off(void)
{
    muse_board_pin_hold(LCD_BL, 0);
}

static const muse_board_t s_board = {
    .name = "Seeed SenseCAP Watcher",
    .width = LCD_RES,
    .height = LCD_RES,
    .round = true,
    .touch = true,
    .diagonal_in = 1.45f,
    .panel_w_mm = 36.8,   /* derived from the 1.45" diagonal */
    .talk_button = "wheel",
    .aux_button = "wheel",
    /* Hold to talk, click to sleep/wake, turn to review the latest reply. */
    .talk_hint = { LV_ALIGN_CENTER, 100, -143 },    /* 55 degrees above 3 o'clock */
    .frame_ms = 40,
    .init = init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .safe_display_off = safe_display_off,
    .display_pause = display_pause,
    /* Video and UI streams straight to the panel (no TE line: frames may tear),
     * in windows on 4-column boundaries, as round_area keeps LVGL's. */
    .draw_frame = muse_lcd_bands_frame,
    .draw_windows = muse_lcd_bands_windows,   /* only what changed of a streamed picture */
    .panel_writes = muse_lcd_bands_writes,
    .panel_stack_free = muse_lcd_bands_stack_free,
    .frame_x_align = 4,
    .audio_init = audio_init,
    /* set_mic_gain's 100 (ES7243E / ES7243): the tuned gain, 30 dB, until this board's
     * 30 cm speech clip check is measured; then raised to the measured ceiling. */
    .mic_gain_speech_max_db = MUSE_MIC_GAIN_TUNED,
    .i2s_dma_desc = MUSE_AUDIO_DMA_LIVE_DESC,   /* the channels as audio_init makes them */
    .i2s_dma_frames = MUSE_AUDIO_DMA_LIVE_FRAMES,
    .audio_power = audio_power,
    .mic_slot = 1,              /* one mic, on the right slot */
    .poll_buttons = poll_buttons,
    .safe_key = safe_key,
    .wait_buttons = wait_buttons,
    .read_power = read_power,
    .charged = MUSE_CHARGED_DONE,   /* the charger's STDBY on the expander */
    .power_off = power_off,
    /* Low-battery shutdown: 3.30 V, where Seeed's curve above reads
     * 0 %. Unmeasured on the bench: devices/README.md, Low battery. */
    .battery_shutdown_mv = 3300,
    /* Charge dark below the low-cell level above: a USB power-up on a
     * low cell boots at battery_shutdown_mv + MUSE_CD_CHARGE_MARGIN_MV on
     * charge (3.6 V). */
    .early_power = early_power,
    .early_power_off = early_power_off,
};

/* Home Link's app_main starts Muse with this board (main/main.c). */
const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
