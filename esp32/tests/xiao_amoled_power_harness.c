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
 * The Seeed XIAO AMOLED's power off and wake (board_seeed_xiao_amoled.c),
 * against a fake carrier: a clock, ENTER and BACK pressed over spans of time,
 * SD detect, and a PCA9535 whose INT is low while its inputs differ from
 * their last read (so it lets go once an input changes back). Deep sleep
 * ends at the first moment INT is low; init() then reads the expander
 * BOOT_MS later. test_xiao_amoled_power.py puts the board's own code in
 * xiao_amoled_power.inc.
 */
#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_STATE 0x103
static const char *esp_err_to_name(esp_err_t err) { return err == ESP_OK ? "ESP_OK" : "error"; }
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_RETURN_ON_ERROR(x, tag, msg) do { esp_err_t e_ = (x); if (e_ != ESP_OK) return e_; } while (0)
#define ESP_RETURN_ON_FALSE(c, err, tag, msg) do { if (!(c)) return (err); } while (0)
#define BIT(n) (1UL << (n))
#define BIT64(n) (1ULL << (n))
#define RTC_DATA_ATTR
static const char *TAG = "board";

typedef int gpio_num_t;
#define GPIO_NUM_3 3
#define GPIO_NUM_4 4
#define GPIO_NUM_5 5
#define GPIO_NUM_6 6
#define GPIO_NUM_38 38
#define GPIO_NUM_39 39
#define GPIO_NUM_40 40
#define GPIO_NUM_41 41
#define GPIO_NUM_42 42
#define ADC_CHANNEL_0 0
#define TP_ADDR 0x15

/* The clock: milliseconds, moved only by the board's waits and the scenarios. */
static int64_t s_now_ms;
typedef int BaseType_t;
typedef void *SemaphoreHandle_t;
typedef void *TaskHandle_t;
#define pdFALSE 0
#define portMAX_DELAY 0
#define pdMS_TO_TICKS(ms) (ms)
static void vTaskDelay(int ms) { s_now_ms += ms > 0 ? ms : 1; }
static SemaphoreHandle_t xSemaphoreCreateMutex(void) { static int lock; return &lock; }
#define xSemaphoreTake(lock, wait) ((void)(lock), (void)(wait))
#define xSemaphoreGive(lock) ((void)(lock))
#define vTaskNotifyGiveFromISR(task, woken) ((void)(task), (void)(woken))
#define portYIELD_FROM_ISR(woken) ((void)(woken))

typedef uintptr_t i2c_master_bus_handle_t;
typedef uintptr_t i2c_master_dev_handle_t;
#define I2C_NUM_0 0
#define I2C_CLK_SRC_DEFAULT 0
#define I2C_ADDR_BIT_LEN_7 0
typedef struct {
    int i2c_port, sda_io_num, scl_io_num, clk_source, glitch_ignore_cnt;
    struct { unsigned enable_internal_pullup; } flags;
} i2c_master_bus_config_t;
typedef struct { int dev_addr_length; uint16_t device_address; uint32_t scl_speed_hz; } i2c_device_config_t;
static esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *cfg, i2c_master_bus_handle_t *bus)
{
    (void)cfg;
    *bus = 1;
    return ESP_OK;
}
static esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus, const i2c_device_config_t *cfg,
                                           i2c_master_dev_handle_t *dev)
{
    (void)bus;
    *dev = cfg->device_address;
    return ESP_OK;
}
static esp_err_t i2c_master_transmit(i2c_master_dev_handle_t dev, const uint8_t *buf, size_t n, int timeout_ms);
static esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t dev, const uint8_t *w, size_t wn, uint8_t *r,
                                             size_t rn, int timeout_ms);

#define GPIO_MODE_INPUT 1
#define GPIO_PULLUP_ENABLE 1
typedef struct { uint64_t pin_bit_mask; int mode, pull_up_en; } gpio_config_t;
static esp_err_t gpio_config(const gpio_config_t *cfg) { (void)cfg; return ESP_OK; }
static esp_err_t gpio_install_isr_service(int flags) { (void)flags; return ESP_OK; }
static esp_err_t gpio_isr_handler_add(gpio_num_t pin, void (*fn)(void *), void *arg)
{
    (void)pin, (void)fn, (void)arg;
    return ESP_OK;
}
static void gpio_intr_disable(gpio_num_t pin) { (void)pin; }
static void rtc_gpio_pullup_en(gpio_num_t pin) { (void)pin; }
static void rtc_gpio_pulldown_dis(gpio_num_t pin) { (void)pin; }

typedef enum { ESP_SLEEP_WAKEUP_UNDEFINED, ESP_SLEEP_WAKEUP_ALL, ESP_SLEEP_WAKEUP_EXT0, ESP_SLEEP_WAKEUP_EXT1,
               ESP_SLEEP_WAKEUP_TIMER } esp_sleep_source_t;
static uint32_t s_wakeup_causes;
static uint32_t esp_sleep_get_wakeup_causes(void) { return s_wakeup_causes; }
static void esp_sleep_enable_ext0_wakeup(gpio_num_t pin, int level) { assert(pin == 4 && level == 0); }
static void esp_sleep_disable_wakeup_source(esp_sleep_source_t source) { (void)source; }
/* Deep sleep: back to the scenario that put it there. */
static jmp_buf s_jump;
static int64_t s_slept_at = -1;
__attribute__((noreturn)) static void esp_deep_sleep_start(void)
{
    s_slept_at = s_now_ms;
    longjmp(s_jump, 1);
}

typedef void *adc_oneshot_unit_handle_t;
typedef void *adc_cali_handle_t;
#define ADC_UNIT_1 0
#define ADC_ATTEN_DB_12 3
#define ADC_BITWIDTH_DEFAULT 0
typedef struct { int unit_id; } adc_oneshot_unit_init_cfg_t;
typedef struct { int atten, bitwidth; } adc_oneshot_chan_cfg_t;
typedef struct { int unit_id, chan, atten, bitwidth; } adc_cali_curve_fitting_config_t;
static esp_err_t adc_oneshot_new_unit(const adc_oneshot_unit_init_cfg_t *cfg, adc_oneshot_unit_handle_t *unit)
{
    (void)cfg;
    *unit = NULL;
    return ESP_OK;
}
static esp_err_t adc_oneshot_config_channel(adc_oneshot_unit_handle_t unit, int chan, const adc_oneshot_chan_cfg_t *cfg)
{
    (void)unit, (void)chan, (void)cfg;
    return ESP_OK;
}
static esp_err_t adc_cali_create_scheme_curve_fitting(const adc_cali_curve_fitting_config_t *cfg,
                                                      adc_cali_handle_t *cali)
{
    (void)cfg, (void)cali;
    return ESP_OK;
}
typedef void *esp_lcd_panel_io_handle_t;
typedef void *esp_lcd_panel_handle_t;

/* The panel and touch, which power_off() turns off: not what this checks. */
static void set_brightness(int pct) { (void)pct; }
static void lcd_power(bool on) { (void)on; }
static void tp_sleep(void) {}
static void send_brightness(void *level) { (void)level; }
static void muse_lcd_bands_run(void (*fn)(void *), void *arg) { fn(arg); }

#include "xiao_amoled_power.inc"

/* The carrier. Inputs idle high (pull-ups); a key held reads low. */
#define SD_DETECT BIT(5)
#define BOOT_MS 400                  /* waking to init()'s first expander read */
static struct { uint16_t key; int64_t down, up; } s_presses[2];
static int s_npresses;
static int64_t s_sd_changes_at = -1;
static uint16_t s_out_reg;
static uint16_t s_last_read = 0xFFFF;   /* the inputs as last read */

static uint16_t inputs_at(int64_t t)
{
    uint16_t v = 0xFFFF;
    for (int i = 0; i < s_npresses; i++) {
        if (t >= s_presses[i].down && t < s_presses[i].up) v &= ~s_presses[i].key;
    }
    if (s_sd_changes_at >= 0 && t >= s_sd_changes_at) v &= ~SD_DETECT;
    return v & (uint16_t)~EXP_OUTPUTS;
}
static bool int_low_at(int64_t t) { return inputs_at(t) != s_last_read; }
/* Expander input reads since power_off_at(); from read s_fail_read on, s_fail_reads of them fail (0: none). */
static int s_reads, s_fail_read, s_fail_reads;

static esp_err_t i2c_master_transmit(i2c_master_dev_handle_t dev, const uint8_t *buf, size_t n, int timeout_ms)
{
    (void)timeout_ms;
    if (dev == EXP_ADDR && n == 3 && buf[0] == EXP_REG_OUTPUT) s_out_reg = (uint16_t)(buf[1] | buf[2] << 8);
    return ESP_OK;
}
static esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t dev, const uint8_t *w, size_t wn, uint8_t *r,
                                             size_t rn, int timeout_ms)
{
    (void)timeout_ms;
    assert(dev == EXP_ADDR && wn == 1 && w[0] == EXP_REG_INPUT && rn == 2);
    if (++s_reads == s_fail_read || (s_fail_read && s_reads > s_fail_read && s_reads < s_fail_read + s_fail_reads)) {
        return ESP_FAIL;   /* an I2C read that failed: INT isn't let go */
    }
    s_last_read = inputs_at(s_now_ms);
    const uint16_t v = (uint16_t)((s_out_reg & EXP_OUTPUTS) | s_last_read);
    r[0] = v & 0xff;
    r[1] = v >> 8;
    return ESP_OK;
}

static void carrier(void)
{
    s_npresses = 0;
    s_sd_changes_at = -1;
    s_fail_read = s_fail_reads = 0;
}
static void press(uint16_t key, int64_t down, int64_t up)
{
    s_presses[s_npresses].key = key;
    s_presses[s_npresses].down = down;
    s_presses[s_npresses].up = up;
    s_npresses++;
}

/* Powers off at t; returns once it's asleep. */
static void power_off_at(int64_t t)
{
    s_now_ms = t;
    s_slept_at = -1;
    s_reads = 0;
    if (setjmp(s_jump) == 0) {
        power_off();
        assert(!"power_off() returned");
    }
    assert(s_slept_at >= t);
}

/* The first moment within 10 s that INT wakes the sleeping chip, or -1. */
static int64_t woken_at(void)
{
    for (int64_t t = s_slept_at; t < s_slept_at + 10000; t++) {
        if (int_low_at(t)) return t;
    }
    return -1;
}

/* Woken at t, boots: whether init() stays on, rather than sleeping again. */
static bool stays_on(int64_t woke)
{
    s_wakeup_causes = BIT(ESP_SLEEP_WAKEUP_EXT0);
    s_now_ms = woke + BOOT_MS;
    s_slept_at = -1;
    if (setjmp(s_jump) == 0) {
        assert(init() == ESP_OK);
        return true;
    }
    return false;
}

/* Off, a tap of either key turns it on, though it's let go before init()
 * reads the expander; so does a key held through boot. An SD card put in
 * wakes the chip, which sleeps again. */
static void a_key_turns_it_on(void)
{
    const uint16_t keys[] = { EXP_KEY_ENTER, EXP_KEY_BACK };
    for (int i = 0; i < 2; i++) {
        carrier();
        power_off_at(0);
        press(keys[i], 1000, 1100);
        int64_t woke = woken_at();
        assert(woke == 1000);
        assert(stays_on(woke));

        carrier();
        power_off_at(0);
        press(keys[i], 1000, 1000 + BOOT_MS + 500);
        woke = woken_at();
        assert(woke == 1000 && stays_on(woke));
    }

    carrier();
    power_off_at(0);
    s_sd_changes_at = 1000;
    assert(woken_at() == 1000);
    assert(!stays_on(1000));

}

/* The read as it goes to sleep fails once (read 2: after the keys-up check): read again, so a tap still turns it on
 * and an SD card still doesn't. Failing on: what the inputs were is unknown, so a wake turns it on rather than lose a
 * tap (an SD card does too). */
static void a_failed_read_keeps_the_tap(void)
{
    for (int fails = 1; fails <= 2; fails++) {
        carrier();
        s_fail_read = 2;
        s_fail_reads = fails;
        power_off_at(0);
        s_fail_read = 0;
        press(EXP_KEY_ENTER, 1000, 1100);
        int64_t woke = woken_at();
        assert(woke == 1000 && stays_on(woke));
        carrier();
        s_fail_read = 2;
        s_fail_reads = fails;
        power_off_at(0);
        s_fail_read = 0;
        s_sd_changes_at = 1000;
        assert(woken_at() == 1000 && stays_on(1000) == (fails == 2));
    }
}

/* BACK held to power off, then let go: it stays asleep. */
static void letting_go_of_back_keeps_it_off(void)
{
    carrier();
    press(EXP_KEY_BACK, 0, 3000);
    power_off_at(2000);
    assert(woken_at() < 0);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    s_wakeup_causes = 0;   /* the slide switch: a cold boot */
    carrier();
    assert(init() == ESP_OK);
    if (!strcmp(argv[1], "key")) {
        a_key_turns_it_on();
    } else if (!strcmp(argv[1], "failed-read")) {
        a_failed_read_keeps_the_tap();
    } else {
        assert(!strcmp(argv[1], "back-hold"));
        letting_go_of_back_keeps_it_off();
    }
    puts("ok");
    return 0;
}
