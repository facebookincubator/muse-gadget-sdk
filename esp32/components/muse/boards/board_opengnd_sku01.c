/*
 * Copyright (c) 2026 OpenGND
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * OpenGND S1 (SKU-01) · Power Standard v1.2.0. Pins, the NV3031A init table,
 * the CST226SE protocol and the power latch follow the vendor's Apache-2.0
 * firmware (github.com/OpenGND/s1-firmware: firmware/muse-gadget-bsp/,
 * components/opengnd_board_power/, components/opengnd_lcd_hil/).
 *   - Module: ESP32-S3-WROOM-1U-N16R8 (16 MB QIO Flash, 8 MB Octal PSRAM @ 80 MHz)
 *   - Soft-Power Latch & Watchdog (`v1.2.0`): PWR_Control (GPIO7 / RTC_GPIO7) ->
 *     Q3 (MMBT3904) -> Q1 (AO3401A). Locked with rtc_gpio_hold_en(GPIO_NUM_7) +
 *     gpio_deep_sleep_hold_en() in both ESP_SYSTEM_INIT_FN (prio 120) and init().
 *     High-priority `ognd_pwr_sup` (configMAX_PRIORITIES - 1) arms 2-stage silicon
 *     WDT_RWDT (15s RESET_SYSTEM -> +5s RESET_RTC), enforces a 150ms startup
 *     key-release gate, handles runtime chords (SW4>=4s / SW4+SW3>=2s Power-Off,
 *     SW3+IO14>=2.5s / SW3 3..6.99s Soft Reboot). ROM download mode is left to
 *     esptool over USB Serial/JTAG (and the boot guard): no key path writes the
 *     ROM's download flag.
 *     Low battery: Muse's shared shutdown at battery_shutdown_mv (3250 mV).
 *   - Display & Touch: NV3031A 320x240 IPS on SPI3_HOST @ 80 MHz (MOSI=13, SCLK=10,
 *     CS=12, DC=11, RST=9 shared, BL=8) + Hynitron CST226SE capacitive touch at 0x5A
 *     (INT=46, shared RST=9) on I2C_NUM_1 (SDA=2, SCL=1).
 *   - Audio: ES8311 mono DAC (0x18 -> 0x30, NS4150B PA_PWR=45) + ES7210 ADC
 *     (0x40 -> 0x80) on duplex I2S_NUM_1 (MCLK=42, BCLK=40, WS=39, DOUT=41, DIN=38).
 *   - Controls & Power Telemetry: Top rotary knob push (TALK_GPIO=14), quadrature
 *     dial (GPIO47/21, PCNT volume +/-5%), Settings key SW4 (AUX_GPIO=18), Return
 *     key SW3 (GPIO48), TP4056-MS CHRG_STAT (GPIO6), VBAT ADC 4:1 (GPIO5 / ADC1_CH4).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/ledc.h"
#include "driver/pulse_cnt.h"
#include "driver/rtc_io.h"
#include "driver/spi_master.h"
#include "driver/usb_serial_jtag.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_codec_dev_defaults.h"
#include "esp_idf_version.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "muse_ui.h"
#include "esp_private/startup_internal.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/rtc.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/rtc_cntl_struct.h"

#ifndef RTC_CNTL_WDT_WKEY_VALUE
#define RTC_CNTL_WDT_WKEY_VALUE 0x50D83AA1U
#endif
#include "soc/system_struct.h"
#include "soc/usb_serial_jtag_struct.h"
#include "soc/usb_wrap_struct.h"
#if defined(__has_include) && __has_include("hal/wdt_hal.h")
#include "hal/wdt_hal.h"
#define OGND_MUSE_HAS_WDT_HAL 1
#else
#define OGND_MUSE_HAS_WDT_HAL 0
#endif

#include "muse_adapter_draw.h"
#include "muse_audio.h"
#include "muse_board.h"
#include "muse_mem.h"
#include "muse_passcode.h"
#include "muse_press_order.h"
#include "muse_restart.h"
#include "muse_settings.h"
#include "muse_state.h"

static const char *TAG = "board_sku01";

/* --------------------------------------------------------------------------
 * Hardware Pin Map (the vendor firmware's)
 * -------------------------------------------------------------------------- */
#define PWR_HOLD_GPIO       GPIO_NUM_7      /* RTC_GPIO7: Active-High Q3/Q1 latch */
#define BATT_ADC_GPIO       GPIO_NUM_5      /* ADC1_CH4: 4:1 VBAT resistor divider */
#define BATT_ADC_CHANNEL    ADC_CHANNEL_4
#define CHARGE_GPIO         GPIO_NUM_6      /* TP4056-MS CHRG_STAT (0 = Charging) */

#define I2C_PORT            I2C_NUM_1
#define I2C_SDA             GPIO_NUM_2
#define I2C_SCL             GPIO_NUM_1
#define I2C_FREQ_HZ         100000

#define LCD_H_RES           320
#define LCD_V_RES           240
#define LCD_HOST            SPI3_HOST
#define LCD_PCLK_HZ         (80 * 1000 * 1000)
#define LCD_MOSI            GPIO_NUM_13
#define LCD_SCLK            GPIO_NUM_10
#define LCD_CS              GPIO_NUM_12
#define LCD_DC              GPIO_NUM_11
#define LCD_RST             GPIO_NUM_9      /* Shared with CST226SE Touch RST */
#define LCD_TE              GPIO_NUM_3
#define LCD_BL              GPIO_NUM_8      /* Active-High PWM @ 5000 Hz */
#define LCD_BL_FREQ_HZ      5000
#define DRAW_BUF_LINES      10

#define TOUCH_I2C_ADDR      0x5A            /* Hynitron CST226SE */
#define TOUCH_INT_GPIO      GPIO_NUM_46     /* Active-Low IRQ */
#define TOUCH_REG_DATA      0xD000          /* 7-byte header read */
#define TOUCH_CMD_CLEAR     0xAB            /* 0xD000AB frame ack */

#define I2S_PORT            I2S_NUM_1
#define I2S_MCLK            GPIO_NUM_42
#define I2S_BCLK            GPIO_NUM_40
#define I2S_WS              GPIO_NUM_39
#define I2S_DOUT            GPIO_NUM_41     /* MCU -> ES8311 DAC */
#define I2S_DIN             GPIO_NUM_38     /* ES7210 ADC -> MCU */
#define PA_EN_GPIO          GPIO_NUM_45     /* NS4150B Class-D PA_PWR (1 = Unmute) */

#define TALK_GPIO           GPIO_NUM_14     /* Rotary knob push (RE_Press, HW wake #1) */
#define AUX_GPIO            GPIO_NUM_18     /* Settings key (SW4, HW wake #2) */
#define RETURN_GPIO         GPIO_NUM_48     /* Return / Rescue key (SW3) */
#define ENC_A_GPIO          GPIO_NUM_47     /* Quadrature Phase A */
#define ENC_B_GPIO          GPIO_NUM_21     /* Quadrature Phase B */

#define BSP_VERSION_STR         "1.2.0"
#define SHUTDOWN_RELEASE_MS     8000
#define SHUTDOWN_DEBOUNCE_MS    80
#define SHUTDOWN_RAIL_WAIT_MS   600
#define SHUTDOWN_LOCK_MS        500     /* power-off's wait for LVGL's lock */
#define SUP_POLL_MS             50
#define SUP_RELEASE_GATE_MS     150
#define RWDT_STAGE0_MS          15000
#define RWDT_STAGE1_MS          5000
#define GESTURE_OFF_SW4_MS      4000
#define GESTURE_OFF_CHORD_MS    2000
#define GESTURE_REBOOT_CHORD_MS 2500
#define GESTURE_REBOOT_SW3_MS   3000
#define GESTURE_REBOOT_SW3_MAX_MS 7000
#define ENC_COUNTS_PER_DETENT   4
#define ENC_VOLUME_STEP_PCT     5
#define CROWN_SAVE_US           (500 * 1000)   /* the crown at rest this long: save its level */

typedef struct {
    uint8_t cmd;
    const uint8_t *data;
    uint8_t len;
    uint8_t delay_ms;
} nv3031a_cmd_t;

/* Exact production NV3031A initialization sequence (240x320 native -> 320x240 landscape) */
static const nv3031a_cmd_t s_nv3031a_init[] = {
    { 0xFD, (const uint8_t[]){ 0x06, 0x08 }, 2, 0 },
    { 0x61, (const uint8_t[]){ 0x07, 0x07 }, 2, 0 },
    { 0x73, (const uint8_t[]){ 0x70 }, 1, 0 },
    { 0x73, (const uint8_t[]){ 0x00 }, 1, 0 },
    { 0x62, (const uint8_t[]){ 0x00, 0x44, 0x40 }, 3, 0 },
    { 0x63, (const uint8_t[]){ 0x41, 0x07, 0x12, 0x12 }, 4, 0 },
    { 0x65, (const uint8_t[]){ 0x09, 0x17, 0x21 }, 3, 0 },
    { 0x66, (const uint8_t[]){ 0x09, 0x17, 0x21 }, 3, 0 },
    { 0x67, (const uint8_t[]){ 0x21, 0x40 }, 2, 0 },
    { 0x68, (const uint8_t[]){ 0x90, 0x30, 0x27, 0x21 }, 4, 0 },
    { 0xB1, (const uint8_t[]){ 0x0F, 0x02, 0x01 }, 3, 0 },
    { 0xB4, (const uint8_t[]){ 0x01 }, 1, 0 },
    { 0xB5, (const uint8_t[]){ 0x02, 0x02, 0x0A, 0x14 }, 4, 0 },
    { 0xB6, (const uint8_t[]){ 0x44, 0x01, 0x9F, 0x00, 0x02 }, 5, 0 },
    { 0xDF, (const uint8_t[]){ 0x11 }, 1, 0 },
    { 0xE0, (const uint8_t[]){ 0x06, 0x05, 0x0D, 0x10, 0x10, 0x0F, 0x11, 0x16 }, 8, 0 },
    { 0xE3, (const uint8_t[]){ 0x16, 0x11, 0x0F, 0x10, 0x10, 0x0D, 0x05, 0x06 }, 8, 0 },
    { 0xE1, (const uint8_t[]){ 0x28, 0x6B }, 2, 0 },
    { 0xE4, (const uint8_t[]){ 0x6B, 0x27 }, 2, 0 },
    { 0xE2, (const uint8_t[]){ 0x10, 0x20, 0x1F, 0x30, 0x33, 0x3A }, 6, 0 },
    { 0xE5, (const uint8_t[]){ 0x3C, 0x33, 0x30, 0x1F, 0x21, 0x10 }, 6, 0 },
    { 0xE6, (const uint8_t[]){ 0x00, 0xFF }, 2, 0 },
    { 0xE7, (const uint8_t[]){ 0x01, 0x04, 0x03, 0x03, 0x00, 0x12 }, 6, 0 },
    { 0xE8, (const uint8_t[]){ 0x00, 0x70, 0x00 }, 3, 0 },
    { 0xEC, (const uint8_t[]){ 0x52 }, 1, 0 },
    { 0xF1, (const uint8_t[]){ 0x01, 0x01, 0x02 }, 3, 0 },
    { 0xF6, (const uint8_t[]){ 0x01, 0x30, 0x00, 0x00 }, 4, 0 },
    { 0xFD, (const uint8_t[]){ 0xFA, 0xFC }, 2, 0 },
    { 0x3A, (const uint8_t[]){ 0x55 }, 1, 0 },
    { 0x35, (const uint8_t[]){ 0x00 }, 1, 0 },
    { 0x36, (const uint8_t[]){ 0x00 }, 1, 120 },
    { 0x11, NULL, 0, 120 },
    { 0x29, NULL, 0, 0 },
};

static i2c_master_bus_handle_t s_i2c;
static i2c_master_dev_handle_t s_touch_dev;
static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_panel_handle_t s_panel;
static muse_gpio_button_t s_talk, s_aux, s_ret;
static pcnt_unit_handle_t s_knob;
static int s_enc_last;
static int s_detents;           /* crown detents not yet applied */
static int s_crown_vol = -1;    /* the level the crown set, not yet saved; -1: none */
static bool s_crown_up;         /* it turned up since the last save */
static int64_t s_crown_us;      /* when it last turned */
static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;

static TaskHandle_t s_sup_task = NULL;
static volatile bool s_rwdt_armed = false;
static volatile bool s_shutting_down = false;
static portMUX_TYPE s_pwr_lock = portMUX_INITIALIZER_UNLOCKED;

static esp_err_t power_off(void);
static void set_brightness(int pct);

static void latch_soft_power(void)
{
    rtc_gpio_hold_dis(GPIO_NUM_7);
    rtc_gpio_init(GPIO_NUM_7);
    rtc_gpio_set_direction(GPIO_NUM_7, RTC_GPIO_MODE_OUTPUT_ONLY);
    rtc_gpio_set_level(GPIO_NUM_7, 1);
    rtc_gpio_hold_en(GPIO_NUM_7);
    gpio_deep_sleep_hold_en();
}

static uint32_t rwdt_ms_to_ticks(uint32_t timeout_ms)
{
    uint32_t slow_hz = rtc_clk_slow_freq_get_hz();
    if (slow_hz == 0U) {
        slow_hz = 136000U;
    }
    uint32_t ticks = (uint32_t)(((uint64_t)timeout_ms * (uint64_t)slow_hz) / 1000ULL);
    return (ticks < 2U) ? 2U : ticks;
}

static void rwdt_arm(uint32_t stg0_ms, uint32_t stg0_act, uint32_t stg1_ms, uint32_t stg1_act)
{
    uint32_t s0 = rwdt_ms_to_ticks(stg0_ms);
    uint32_t s1 = (stg1_act != 0U) ? rwdt_ms_to_ticks(stg1_ms) : 0U;
    portENTER_CRITICAL(&s_pwr_lock);
#if OGND_MUSE_HAS_WDT_HAL
    wdt_hal_context_t ctx = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_init(&ctx, WDT_RWDT, 0, false);
    wdt_hal_write_protect_disable(&ctx);
    wdt_hal_set_flashboot_en(&ctx, false);
    wdt_hal_config_stage(&ctx, WDT_STAGE0, s0, (wdt_stage_action_t)stg0_act);
    wdt_hal_config_stage(&ctx, WDT_STAGE1, s1, (wdt_stage_action_t)stg1_act);
    wdt_hal_enable(&ctx);
    wdt_hal_feed(&ctx);
    wdt_hal_write_protect_enable(&ctx);
#else
    RTCCNTL.wdt_wprotect = RTC_CNTL_WDT_WKEY_VALUE;
    RTCCNTL.wdt_config0.en = 0;
    RTCCNTL.wdt_config0.flashboot_mod_en = 0;
    RTCCNTL.wdt_config0.appcpu_reset_en = 1;
    RTCCNTL.wdt_config0.procpu_reset_en = 1;
    RTCCNTL.wdt_config0.pause_in_slp = 1;
    RTCCNTL.wdt_config0.cpu_reset_length = 7;
    RTCCNTL.wdt_config0.sys_reset_length = 7;
    RTCCNTL.wdt_config0.stg0 = stg0_act;
    RTCCNTL.wdt_config1 = s0 >> 1;
    RTCCNTL.wdt_config0.stg1 = stg1_act;
    RTCCNTL.wdt_config2 = s1;
    RTCCNTL.wdt_config0.stg2 = 0;
    RTCCNTL.wdt_config0.stg3 = 0;
    RTCCNTL.wdt_config0.en = 1;
    RTCCNTL.wdt_feed.feed = 1;
    RTCCNTL.wdt_wprotect = 0;
#endif
    s_rwdt_armed = true;
    portEXIT_CRITICAL(&s_pwr_lock);
}

static void rwdt_feed(void)
{
    portENTER_CRITICAL(&s_pwr_lock);
    if (s_rwdt_armed && !s_shutting_down) {
#if OGND_MUSE_HAS_WDT_HAL
        wdt_hal_context_t ctx = RWDT_HAL_CONTEXT_DEFAULT();
        wdt_hal_write_protect_disable(&ctx);
        wdt_hal_feed(&ctx);
        wdt_hal_write_protect_enable(&ctx);
#else
        RTCCNTL.wdt_wprotect = RTC_CNTL_WDT_WKEY_VALUE;
        RTCCNTL.wdt_feed.feed = 1;
        RTCCNTL.wdt_wprotect = 0;
#endif
    }
    portEXIT_CRITICAL(&s_pwr_lock);
}

static void rwdt_disarm(void)
{
    portENTER_CRITICAL(&s_pwr_lock);
#if OGND_MUSE_HAS_WDT_HAL
    wdt_hal_context_t ctx = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_write_protect_disable(&ctx);
    wdt_hal_feed(&ctx);
    wdt_hal_disable(&ctx);
    wdt_hal_set_flashboot_en(&ctx, false);
    wdt_hal_write_protect_enable(&ctx);
#else
    RTCCNTL.wdt_wprotect = RTC_CNTL_WDT_WKEY_VALUE;
    RTCCNTL.wdt_feed.feed = 1;
    RTCCNTL.wdt_config0.en = 0;
    RTCCNTL.wdt_config0.flashboot_mod_en = 0;
    RTCCNTL.wdt_wprotect = 0;
#endif
    s_rwdt_armed = false;
    portEXIT_CRITICAL(&s_pwr_lock);
}

static void restore_native_usj_phy_with_se0_detach(void)
{
    SYSTEM.perip_clk_en0.usb_clk_en = 1;
    SYSTEM.perip_rst_en0.usb_rst = 0;
    SYSTEM.perip_clk_en1.usb_device_clk_en = 1;
    SYSTEM.perip_rst_en1.usb_device_rst = 0;

    USB_WRAP.otg_conf.dp_pullup = 0;
    USB_WRAP.otg_conf.dm_pullup = 0;
    USB_WRAP.otg_conf.dp_pulldown = 1;
    USB_WRAP.otg_conf.dm_pulldown = 1;
    USB_WRAP.otg_conf.pad_pull_override = 1;

    USB_SERIAL_JTAG.conf0.phy_sel = 0;
    USB_SERIAL_JTAG.conf0.dp_pullup = 0;
    USB_SERIAL_JTAG.conf0.dm_pullup = 0;
    USB_SERIAL_JTAG.conf0.dp_pulldown = 1;
    USB_SERIAL_JTAG.conf0.dm_pulldown = 1;
    USB_SERIAL_JTAG.conf0.pad_pull_override = 1;
    USB_SERIAL_JTAG.conf0.usb_pad_enable = 1;

    REG_CLR_BIT(RTC_CNTL_USB_CONF_REG,
                RTC_CNTL_SW_HW_USB_PHY_SEL | RTC_CNTL_SW_USB_PHY_SEL | RTC_CNTL_USB_RESET_DISABLE);
    esp_rom_delay_us(60000);

    SYSTEM.perip_rst_en0.usb_rst = 1;
    SYSTEM.perip_rst_en0.usb_rst = 0;

    USB_SERIAL_JTAG.conf0.dp_pulldown = 0;
    USB_SERIAL_JTAG.conf0.dm_pulldown = 0;
    USB_SERIAL_JTAG.conf0.dp_pullup = 1;
    USB_SERIAL_JTAG.conf0.pad_pull_override = 0;
    USB_SERIAL_JTAG.conf0.usb_pad_enable = 1;
}

static _Noreturn void soft_reboot(void)
{
    ESP_LOGW(TAG, "Soft rebooting with GPIO7 latch and native USB PHY restoration");
    latch_soft_power();
    rwdt_disarm();
    restore_native_usj_phy_with_se0_detach();
    esp_rom_delay_us(20000);
    muse_restart_soon(MUSE_RESTART_OTHER);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void power_supervisor_task(void *arg)
{
    (void)arg;
    gpio_set_direction(TALK_GPIO, GPIO_MODE_INPUT);
    gpio_pullup_en(TALK_GPIO);
    gpio_set_direction(AUX_GPIO, GPIO_MODE_INPUT);
    gpio_pullup_en(AUX_GPIO);
    gpio_set_direction(RETURN_GPIO, GPIO_MODE_INPUT);
    gpio_pullup_en(RETURN_GPIO);

    rwdt_arm(RWDT_STAGE0_MS, 3 /* RESET_SYSTEM */, RWDT_STAGE1_MS, 4 /* RESET_RTC */);
    ESP_LOGI(TAG, "Muse BSP v%s `ognd_pwr_sup` active (RWDT 15s SYS + 5s RTC)", BSP_VERSION_STR);

    bool armed = false;
    uint32_t rel_ms = 0;
    uint32_t sw4_ms = 0;
    uint32_t chord_off_ms = 0;
    uint32_t chord_rb_ms = 0;
    uint32_t sw3_ms = 0;

    for (;;) {
        rwdt_feed();
        if (s_shutting_down) {
            vTaskDelay(pdMS_TO_TICKS(SUP_POLL_MS));
            continue;
        }

        const bool k14 = (gpio_get_level(TALK_GPIO) == 0);
        const bool k18 = (gpio_get_level(AUX_GPIO) == 0);
        const bool k48 = (gpio_get_level(RETURN_GPIO) == 0);

        if (!armed) {
            if (!k14 && !k18 && !k48) {
                rel_ms += SUP_POLL_MS;
                if (rel_ms >= SUP_RELEASE_GATE_MS) {
                    armed = true;
                }
            } else {
                rel_ms = 0;
            }
            vTaskDelay(pdMS_TO_TICKS(SUP_POLL_MS));
            continue;
        }

        if (k18 && k48) {
            chord_off_ms += SUP_POLL_MS;
            if (chord_off_ms >= GESTURE_OFF_CHORD_MS) {
                (void)power_off();
            }
        } else {
            chord_off_ms = 0;
        }

        if (k18) {
            sw4_ms += SUP_POLL_MS;
            if (sw4_ms >= GESTURE_OFF_SW4_MS) {
                (void)power_off();
            }
        } else {
            sw4_ms = 0;
        }

        if (k48 && k14 && !k18) {
            chord_rb_ms += SUP_POLL_MS;
            if (chord_rb_ms >= GESTURE_REBOOT_CHORD_MS) {
                soft_reboot();
            }
        } else {
            chord_rb_ms = 0;
        }

        if (k48 && !k18 && !k14) {
            sw3_ms += SUP_POLL_MS;
        } else {
            if (!k48 && !k18 && !k14 &&
                sw3_ms >= GESTURE_REBOOT_SW3_MS && sw3_ms < GESTURE_REBOOT_SW3_MAX_MS) {
                soft_reboot();
            }
            sw3_ms = 0;
        }

        vTaskDelay(pdMS_TO_TICKS(SUP_POLL_MS));
    }
}

/*
 * Early constructor (priority 120, runs before app_main) so Q1/Q3 stays latched
 * across USB_SERIAL_JTAG resets, watchdog resets, and brief button taps.
 */
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0)
ESP_SYSTEM_INIT_FN(opengnd_sku01_power_hold_early, CORE, BIT(0), 120)
#else
ESP_SYSTEM_INIT_FN(opengnd_sku01_power_hold_early, BIT(0), 120)
#endif
{
    latch_soft_power();
    return ESP_OK;
}

static esp_err_t init_rotary_encoder(void)
{
    const pcnt_unit_config_t unit_cfg = {
        .low_limit = -100,
        .high_limit = 100,
    };
    ESP_RETURN_ON_ERROR(pcnt_new_unit(&unit_cfg, &s_knob), TAG, "pcnt unit");
    const pcnt_glitch_filter_config_t filter = { .max_glitch_ns = 1000 };
    ESP_RETURN_ON_ERROR(pcnt_unit_set_glitch_filter(s_knob, &filter), TAG, "pcnt filter");

    pcnt_channel_handle_t ch_a, ch_b;
    const pcnt_chan_config_t a_cfg = { .edge_gpio_num = ENC_A_GPIO, .level_gpio_num = ENC_B_GPIO };
    const pcnt_chan_config_t b_cfg = { .edge_gpio_num = ENC_B_GPIO, .level_gpio_num = ENC_A_GPIO };
    ESP_RETURN_ON_ERROR(pcnt_new_channel(s_knob, &a_cfg, &ch_a), TAG, "pcnt ch a");
    ESP_RETURN_ON_ERROR(pcnt_new_channel(s_knob, &b_cfg, &ch_b), TAG, "pcnt ch b");
    ESP_RETURN_ON_ERROR(
        pcnt_channel_set_edge_action(ch_a, PCNT_CHANNEL_EDGE_ACTION_DECREASE, PCNT_CHANNEL_EDGE_ACTION_INCREASE),
        TAG, "pcnt a edge");
    ESP_RETURN_ON_ERROR(
        pcnt_channel_set_level_action(ch_a, PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE),
        TAG, "pcnt a level");
    ESP_RETURN_ON_ERROR(
        pcnt_channel_set_edge_action(ch_b, PCNT_CHANNEL_EDGE_ACTION_INCREASE, PCNT_CHANNEL_EDGE_ACTION_DECREASE),
        TAG, "pcnt b edge");
    ESP_RETURN_ON_ERROR(
        pcnt_channel_set_level_action(ch_b, PCNT_CHANNEL_LEVEL_ACTION_KEEP, PCNT_CHANNEL_LEVEL_ACTION_INVERSE),
        TAG, "pcnt b level");

    gpio_pullup_en(ENC_A_GPIO);
    gpio_pullup_en(ENC_B_GPIO);
    ESP_RETURN_ON_ERROR(pcnt_unit_enable(s_knob), TAG, "pcnt enable");
    ESP_RETURN_ON_ERROR(pcnt_unit_clear_count(s_knob), TAG, "pcnt clear");
    s_enc_last = 0;
    return pcnt_unit_start(s_knob);
}

static esp_err_t init(void)
{
    /* Lock Q1/Q3 soft-power latch first so battery & USB downloads never self-cut. */
    latch_soft_power();

    const i2c_master_bus_config_t i2c_cfg = {
        .i2c_port = I2C_PORT,
        .sda_io_num = I2C_SDA,
        .scl_io_num = I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&i2c_cfg, &s_i2c), TAG, "i2c1");

    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_talk, TALK_GPIO), TAG, "talk button");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_aux, AUX_GPIO), TAG, "aux button");
    ESP_RETURN_ON_ERROR(muse_gpio_button_init(&s_ret, RETURN_GPIO), TAG, "return button");
    /* Power-on buttons (RE_Press IO14 or SW4 IO18) may still be held at boot. */
    s_talk.pressed = gpio_get_level(TALK_GPIO) == 0;
    s_aux.pressed = gpio_get_level(AUX_GPIO) == 0;
    s_ret.pressed = gpio_get_level(RETURN_GPIO) == 0;

    if (init_rotary_encoder() != ESP_OK) {
        ESP_LOGW(TAG, "rotary encoder PCNT init failed; volume dial disabled");
        s_knob = NULL;
    }

    const gpio_config_t chg_cfg = {
        .pin_bit_mask = 1ULL << CHARGE_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&chg_cfg), TAG, "charge pin");

    const adc_oneshot_unit_init_cfg_t adc_cfg = { .unit_id = ADC_UNIT_1 };
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&adc_cfg, &s_adc), TAG, "adc1");
    const adc_oneshot_chan_cfg_t ch_cfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_adc, BATT_ADC_CHANNEL, &ch_cfg), TAG, "batt adc");

    const adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = ADC_UNIT_1,
        .chan = BATT_ADC_CHANNEL,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_12,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_cali) != ESP_OK) {
        s_cali = NULL;
        ESP_LOGW(TAG, "ADC curve calibration unavailable; using nominal scaling");
    }

    if (s_sup_task == NULL &&
        xTaskCreate(power_supervisor_task, "ognd_pwr_sup", 4096, NULL,
                    configMAX_PRIORITIES - 1, &s_sup_task) != pdPASS) {
        s_sup_task = NULL;
        ESP_LOGE(TAG, "no power supervisor: key power-off, rescue and RTC watchdog are off");
    }
    return ESP_OK;
}

/* Reads in a row with no report before a press the panel can no longer read ends, as lost (it clicks nothing). */
#define TOUCH_LOST_READS 3

/*
 * Hynitron CST226SE polling read:
 *   1. Write 2-byte register 0xD000, read 7-byte frame header.
 *   2. Verify magic sync byte buf[6] == 0xAB, then write 3-byte clear 0xD000AB.
 *   3. Apply SKU-01 landscape mapping (SWAP_XY=1, MIRROR_X=0, MIRROR_Y=1).
 */
static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    static int16_t last_x, last_y;
    static bool last_down, gone;   /* a press ended as lost, its finger not yet read up */
    static int failed;
    data->point.x = last_x;
    data->point.y = last_y;
    data->state = LV_INDEV_STATE_RELEASED;

    if (!s_touch_dev) {
        return;
    }

    static const uint8_t reg_read[2] = {
        (uint8_t)(TOUCH_REG_DATA >> 8),
        (uint8_t)(TOUCH_REG_DATA & 0xFF),
    };
    static const uint8_t reg_clear[3] = {
        (uint8_t)(TOUCH_REG_DATA >> 8),
        (uint8_t)(TOUCH_REG_DATA & 0xFF),
        TOUCH_CMD_CLEAR,
    };
    uint8_t buf[7] = { 0 };
    /* More than the CST226SE's five points is a corrupt frame: no report either. */
    if (i2c_master_transmit_receive(s_touch_dev, reg_read, sizeof(reg_read), buf, sizeof(buf), 20) != ESP_OK ||
        buf[6] != TOUCH_CMD_CLEAR || (buf[5] & 0x7F) > 5) {
        muse_input_touch_unread();   /* no report read: neither a lift nor a touch for pairing's order; the press stays */
        if (last_down && ++failed >= TOUCH_LOST_READS) {
            if (lv_indev_active() == indev) lv_indev_wait_release(indev);
            last_down = false;
            gone = true;
        }
        data->state = last_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
        return;
    }
    (void)i2c_master_transmit(s_touch_dev, reg_clear, sizeof(reg_clear), 20);
    failed = 0;

    uint8_t finger_num = buf[5] & 0x7F;
    bool down = (buf[0] != TOUCH_CMD_CLEAR) && ((buf[0] & 0x0F) == 0x06) && (finger_num > 0) && (buf[5] != 0x80);
    if (down && gone) {
        muse_input_touch_unread();   /* the lost press's finger: neither a lift nor a touch, and no new press */
        return;
    }
    last_down = down;
    gone = false;
    if (!down) {
        return;
    }

    uint16_t raw_x = ((uint16_t)buf[1] << 4) | ((buf[3] >> 4) & 0x0F);
    uint16_t raw_y = ((uint16_t)buf[2] << 4) | (buf[3] & 0x0F);

    /* BOARD_TOUCH_SWAP_XY=1, BOARD_TOUCH_MIRROR_X=0, BOARD_TOUCH_MIRROR_Y=1 */
    uint16_t tx = raw_y;
    uint16_t ty = raw_x;
    if (tx >= LCD_H_RES) {
        tx = LCD_H_RES - 1;
    }
    if (ty >= LCD_V_RES) {
        ty = LCD_V_RES - 1;
    }
    ty = (uint16_t)(LCD_V_RES - 1 - ty);

    last_x = (int16_t)tx;
    last_y = (int16_t)ty;
    data->point.x = last_x;
    data->point.y = last_y;
    data->state = LV_INDEV_STATE_PRESSED;
}

static lv_display_t *display_start(lv_indev_t **touch)
{
    *touch = NULL;

    const ledc_timer_config_t bl_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = LCD_BL_FREQ_HZ,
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
        .max_transfer_sz = LCD_H_RES * DRAW_BUF_LINES * 2,
    };
    if (spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) {
        return NULL;
    }

    const esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = LCD_CS,
        .dc_gpio_num = LCD_DC,
        .spi_mode = 0,
        .pclk_hz = LCD_PCLK_HZ,
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    if (esp_lcd_new_panel_io_spi(LCD_HOST, &io_cfg, &s_io) != ESP_OK) {
        return NULL;
    }

    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    if (esp_lcd_new_panel_st7789(s_io, &panel_cfg, &s_panel) != ESP_OK) {
        return NULL;
    }

    if (esp_lcd_panel_reset(s_panel) != ESP_OK || esp_lcd_panel_init(s_panel) != ESP_OK) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(s_nv3031a_init) / sizeof(s_nv3031a_init[0]); i++) {
        if (esp_lcd_panel_io_tx_param(s_io, s_nv3031a_init[i].cmd,
                                      s_nv3031a_init[i].data, s_nv3031a_init[i].len) != ESP_OK) {
            ESP_LOGE(TAG, "NV3031A init command 0x%02x failed", s_nv3031a_init[i].cmd);
            return NULL;
        }
        if (s_nv3031a_init[i].delay_ms) {
            vTaskDelay(pdMS_TO_TICKS(s_nv3031a_init[i].delay_ms));
        }
    }
    esp_lcd_panel_swap_xy(s_panel, true);
    esp_lcd_panel_mirror(s_panel, true, false);
    esp_lcd_panel_invert_color(s_panel, false);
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
            .hor_res = LCD_H_RES,
            .ver_res = LCD_V_RES,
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

    /* CST226SE shares GPIO9 reset with NV3031A; probe after panel reset completes. */
    const gpio_config_t tp_int_cfg = {
        .pin_bit_mask = 1ULL << TOUCH_INT_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    (void)gpio_config(&tp_int_cfg);

    if (i2c_master_probe(s_i2c, TOUCH_I2C_ADDR, 50) == ESP_OK) {
        const i2c_device_config_t tp_dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = TOUCH_I2C_ADDR,
            .scl_speed_hz = I2C_FREQ_HZ,
        };
        if (i2c_master_bus_add_device(s_i2c, &tp_dev_cfg, &s_touch_dev) == ESP_OK) {
            ESP_LOGI(TAG, "CST226SE touch ready at 0x%02X", TOUCH_I2C_ADDR);
        }
    } else {
        ESP_LOGW(TAG, "CST226SE not detected at 0x%02X; touch events idle", TOUCH_I2C_ADDR);
    }

    lv_indev_t *indev = lv_indev_create();
    if (!indev) {
        return NULL;
    }
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_display(indev, disp);
    lv_indev_set_read_cb(indev, touch_read_cb);
    *touch = indev;

    if (esp_lv_adapter_start() != ESP_OK) {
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
    if (pct < 0) {
        pct = 0;
    } else if (pct > 100) {
        pct = 100;
    }
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, pct * 1023 / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

/* SLPIN/SLPOUT without touching shared GPIO9 reset (shared with CST226SE). */
static void panel_sleep(bool sleep)
{
    if (!s_io) {
        return;
    }
    esp_lcd_panel_io_tx_param(s_io, sleep ? 0x10 : 0x11, NULL, 0);
    if (!sleep) {
        vTaskDelay(pdMS_TO_TICKS(120));
    }
}

/*
 * ES8311 DAC (0x18 -> 0x30, PA=GPIO45) and ES7210 ADC (0x40 -> 0x80) on duplex
 * I2S_NUM_1. On the PCB, MIC1 is the primary voice mic and ADC_MIC3_P/N carries
 * RC-attenuated speaker-out hardware AEC loopback; Muse's 2-slot stereo audio
 * pipeline selects MIC1/MIC2 in I2S Philips mode and reads Slot 0 (MIC1).
 *
 * Speaker level: the NS4150B + S1 cavity speaker clips above roughly DAC
 * -7.5 dBFS when preserving 400 Hz speech body. Setting pa_voltage =
 * codec_dac_voltage = 3.3 V avoids esp_codec_dev's +3.6 dB compensation,
 * capping volume 100 at -7.5 dB while .speaker_speech_chain (muse_spk_dsp:
 * 400 Hz HPF + compressor + -1 dBFS look-ahead limiter) recovers clean speech
 * loudness without clipping.
 */
#define SPK_HW_PA_V    3.3f
#define SPK_HW_DAC_V   3.3f
#define SPK_VOL_TOP_DB (-7.5f)
#define SPK_DSP_HPF_HZ 400.0f

static esp_err_t audio_init(esp_codec_dev_handle_t *spk, esp_codec_dev_handle_t *mic)
{
    ESP_RETURN_ON_ERROR(i2c_master_probe(s_i2c, 0x18, 50), TAG, "ES8311 probe");
    ESP_RETURN_ON_ERROR(i2c_master_probe(s_i2c, 0x40, 50), TAG, "ES7210 probe");

    i2s_chan_handle_t tx, rx;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_PORT, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &tx, &rx), TAG, "i2s1 channel");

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
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(tx, &std_cfg), TAG, "i2s1 tx");
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(rx, &std_cfg), TAG, "i2s1 rx");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(tx), TAG, "i2s1 tx on");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(rx), TAG, "i2s1 rx on");

    audio_codec_i2s_cfg_t i2s_cfg = { .port = I2S_PORT, .rx_handle = rx, .tx_handle = tx };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);
    audio_codec_i2c_cfg_t dac_i2c = {
        .port = I2C_PORT,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = s_i2c,
    };
    audio_codec_i2c_cfg_t adc_i2c = {
        .port = I2C_PORT,
        .addr = ES7210_CODEC_DEFAULT_ADDR,
        .bus_handle = s_i2c,
    };
    const audio_codec_ctrl_if_t *dac_ctrl = audio_codec_new_i2c_ctrl(&dac_i2c);
    const audio_codec_ctrl_if_t *adc_ctrl = audio_codec_new_i2c_ctrl(&adc_i2c);
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    ESP_RETURN_ON_FALSE(data_if && dac_ctrl && adc_ctrl && gpio_if, ESP_ERR_NO_MEM, TAG, "codec interfaces");

    es8311_codec_cfg_t dac_cfg = {
        .ctrl_if = dac_ctrl,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC,
        .pa_pin = PA_EN_GPIO,
        .use_mclk = true,
        .hw_gain = { .pa_voltage = SPK_HW_PA_V, .codec_dac_voltage = SPK_HW_DAC_V },
    };
    const audio_codec_if_t *dac = es8311_codec_new(&dac_cfg);
    ESP_RETURN_ON_FALSE(dac, ESP_FAIL, TAG, "ES8311 not responding");

    es7210_codec_cfg_t adc_cfg = {
        .ctrl_if = adc_ctrl,
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2,
    };
    const audio_codec_if_t *adc = es7210_codec_new(&adc_cfg);
    ESP_RETURN_ON_FALSE(adc, ESP_FAIL, TAG, "ES7210 not responding");

    esp_codec_dev_cfg_t out_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_OUT, .codec_if = dac, .data_if = data_if };
    esp_codec_dev_cfg_t in_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_IN, .codec_if = adc, .data_if = data_if };
    *spk = esp_codec_dev_new(&out_cfg);
    *mic = esp_codec_dev_new(&in_cfg);
    if (*spk) {
        esp_codec_dev_vol_map_t map[2] = { { .vol = 0, .db_value = SPK_VOL_TOP_DB - 50.0f },
                                           { .vol = 100, .db_value = SPK_VOL_TOP_DB } };
        esp_codec_dev_vol_curve_t curve = { .vol_map = map, .count = 2 };
        if (esp_codec_dev_set_vol_curve(*spk, &curve) != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "speaker volume curve failed");
        }
    }
    return *spk && *mic ? ESP_OK : ESP_FAIL;
}

static void set_mic_gain(esp_codec_dev_handle_t mic, int db)
{
    /* ES7210 PGA steps are 3 dB; snap 33 dB to 34.5 dB as upstream boards do. */
    db = (db / 3) * 3;
    esp_codec_dev_set_in_gain(mic, db == 33 ? 34.5f : (float)db);
}

/* Turning: heard at once and shown, as a swipe previews. At rest: saved once
 * (not a flash write per detent); 0 mutes, turning up unmutes, as the swipe.
 * Locked or asleep, a turn does nothing, as a volume swipe doesn't. */
static void crown_apply(void)
{
    int64_t now = esp_timer_get_time();
    if (s_detents && (muse_passcode_locked() || muse_state_asleep())) {
        s_detents = 0;
    }
    if (s_detents) {
        int vol = (s_crown_vol >= 0 ? s_crown_vol : muse_settings_volume()) + s_detents * ENC_VOLUME_STEP_PCT;
        vol = vol < 0 ? 0 : (vol > 100 ? 100 : vol);
        s_crown_up |= s_detents > 0;
        s_detents = 0;
        s_crown_vol = vol;
        s_crown_us = now;
        muse_audio_set_volume(vol);
        muse_state_poke();
        muse_ui_show_volume_hint(vol);
    } else if (s_crown_vol >= 0 && now - s_crown_us >= CROWN_SAVE_US) {
        int vol = s_crown_vol;
        bool up = s_crown_up;
        s_crown_vol = -1;
        s_crown_up = false;
        if (vol != muse_settings_volume()) {
            muse_settings_set_volume(vol);
        }
        bool on = muse_settings_speaker_on();
        if ((vol == 0 && on) || (up && vol > 0 && !on)) {
            muse_settings_set_speaker_on(vol > 0);
        }
    }
}

static unsigned poll_buttons(void)
{
    /* Each key's press counts from its own key's evidence. */
    unsigned ev = muse_input_press_seen_for(muse_gpio_button_poll(&s_talk));
    ev |= muse_input_press_seen_for(muse_gpio_button_poll(&s_aux) << 2);
    unsigned ret_ev = muse_gpio_button_poll(&s_ret);
    ev |= muse_input_press_seen_for((ret_ev & MUSE_BTN_TALK_PRESS ? MUSE_BTN_SPEAKER_PRESS : 0) |
                                    (ret_ev & MUSE_BTN_TALK_RELEASE ? MUSE_BTN_SPEAKER_RELEASE : 0));

    if (s_knob) {
        int count = 0;
        if (pcnt_unit_get_count(s_knob, &count) == ESP_OK) {
            int detents = (count - s_enc_last) / ENC_COUNTS_PER_DETENT;
            s_enc_last += detents * ENC_COUNTS_PER_DETENT;
            s_detents += detents;
            if (count >= 40 || count <= -40) {
                pcnt_unit_clear_count(s_knob);
                s_enc_last -= count;
            }
        }
    }
    /* The crown's work waits while a key is down or just changed, so a press
     * is debounced and reported on schedule. */
    if (!ev && gpio_get_level(TALK_GPIO) != 0 && gpio_get_level(AUX_GPIO) != 0 &&
        gpio_get_level(RETURN_GPIO) != 0) {
        crown_apply();
    }
    return ev;
}

static void wait_buttons(int timeout_ms)
{
    muse_gpio_buttons_wait((muse_gpio_button_t *const[]){ &s_talk, &s_aux, &s_ret }, 3, timeout_ms);
}

/* Battery voltage via 4:1 divider on GPIO5 (ADC1_CH4) and TP4056-MS CHRG_STAT on GPIO6. */
static esp_err_t read_power(muse_power_t *out)
{
    int sum = 0;
    for (int i = 0; i < 8; i++) {
        int raw = 0;
        ESP_RETURN_ON_ERROR(adc_oneshot_read(s_adc, BATT_ADC_CHANNEL, &raw), TAG, "adc read");
        sum += raw;
    }
    int avg_raw = sum / 8;
    int adc_mv = 0;
    if (s_cali && adc_cali_raw_to_voltage(s_cali, avg_raw, &adc_mv) == ESP_OK) {
        /* calibrated mV */
    } else {
        adc_mv = (avg_raw * 3100) / 4095;
    }

    int vbat_mv = adc_mv * 4;
    out->battery_mv = vbat_mv;
    if (vbat_mv < 2500) {
        out->battery_pct = -1;
    } else {
        int pct = ((vbat_mv - 3300) * 100) / (4200 - 3300);
        out->battery_pct = pct < 0 ? 0 : (pct > 100 ? 100 : pct);
    }

    bool charging = gpio_get_level(CHARGE_GPIO) == 0;
    out->charging = charging && out->battery_pct >= 0 && out->battery_pct < 100;
    out->usb = charging || usb_serial_jtag_is_connected();
    return ESP_OK;
}

/*
 * Clean software power-off (`v1.2.0`), from the menu or the supervisor's key
 * gestures:
 *   1. Mute backlight and speaker PA, panel off under LVGL's lock, codecs closed
 *      under muse_audio's (as their other users take them), and disarm RWDT.
 *   2. Wait up to 8s (+80ms debounce) until both hardware power-on keys
 *      (RE_Press IO14 & SW4 IO18) are released so D4 does not keep Q1 ON.
 *   3. Release RTC_GPIO7 pad hold, drive GPIO7 LOW, wait 600ms for Q3/Q1 drop,
 *      and enter ext1 deep sleep on IO14/IO18 if USB_5V holds power alive.
 */
static esp_err_t power_off(void)
{
    bool already = false;
    portENTER_CRITICAL(&s_pwr_lock);
    if (s_shutting_down) {
        already = true;
    } else {
        s_shutting_down = true;
    }
    portEXIT_CRITICAL(&s_pwr_lock);
    if (already) {
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    /* Pins first: safe from any task. */
    gpio_set_direction(PA_EN_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(PA_EN_GPIO, 0);
    set_brightness(0);
    gpio_set_direction(LCD_BL, GPIO_MODE_OUTPUT);
    gpio_set_level(LCD_BL, 0);
    /* The panel shares its SPI bus with LVGL's flushes: off under LVGL's
     * lock, kept so nothing more is drawn. If a stuck task holds the lock
     * the panel stays on until the rail cut below. */
    if (s_panel && display_lock(SHUTDOWN_LOCK_MS)) {
        esp_lcd_panel_disp_on_off(s_panel, false);
    }
    /* The codecs close as muse_audio closes them to rest, under the lock the
     * voice task's reads and writes take. The RTC watchdog is still armed
     * here: a task stuck holding that lock gets the board reset. */
    muse_audio_power(false);

    rwdt_disarm();

    uint32_t rel_streak = 0;
    for (int waited = 0; waited < SHUTDOWN_RELEASE_MS; waited += 20) {
        if (gpio_get_level(TALK_GPIO) != 0 && gpio_get_level(AUX_GPIO) != 0) {
            rel_streak += 20;
            if (rel_streak >= SHUTDOWN_DEBOUNCE_MS) {
                break;
            }
        } else {
            rel_streak = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    gpio_deep_sleep_hold_dis();
    rtc_gpio_hold_dis(GPIO_NUM_7);
    rtc_gpio_set_level(GPIO_NUM_7, 0);
    vTaskDelay(pdMS_TO_TICKS(SHUTDOWN_RAIL_WAIT_MS));

    const uint64_t wake_mask = (1ULL << TALK_GPIO) | (1ULL << AUX_GPIO);
    gpio_pullup_en(TALK_GPIO);
    gpio_pulldown_dis(TALK_GPIO);
    gpio_pullup_en(AUX_GPIO);
    gpio_pulldown_dis(AUX_GPIO);
    (void)esp_sleep_disable_ext1_wakeup_io(0ULL);
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
    esp_sleep_enable_ext1_wakeup_io(wake_mask, ESP_EXT1_WAKEUP_ANY_LOW);
    esp_deep_sleep_start();
    return ESP_FAIL;
}

static const muse_board_t s_board = {
    .name = "OpenGND S1",
    .width = LCD_H_RES,
    .height = LCD_V_RES,
    .round = false,
    .touch = true,
    .diagonal_in = 2.8f,
    .talk_button = "knob",
    .aux_button = "settings",
    .wake_button = "knob",
    .speaker_button = "return",
    .talk_hint = { LV_ALIGN_TOP_LEFT, 8, 8 },
    .aux_hint = { LV_ALIGN_TOP_RIGHT, -8, 8 },
    .frame_ms = 40,
    .init = init,
    .display_start = display_start,
    .display_lock = display_lock,
    .display_unlock = esp_lv_adapter_unlock,
    .set_brightness = set_brightness,
    .panel_sleep = panel_sleep,
    .audio_init = audio_init,
    .speaker_speech_chain = true,   /* replies & sounds through muse_spk_dsp (SPK_VOL_TOP_DB above) */
    .speaker_dsp_hpf_hz = SPK_DSP_HPF_HZ,
    .mic_slot = 0,
    .set_mic_gain = set_mic_gain,
    .poll_buttons = poll_buttons,
    .wait_buttons = wait_buttons,
    .read_power = read_power,
    .power_off = power_off,
    .battery_shutdown_mv = 3250,   /* the vendor firmware's UVLO cut-off */
};

/* Home Link's app_main starts Muse with this board (main/main.c). */
const muse_board_t *muse_board_get(void)
{
    return &s_board;
}
