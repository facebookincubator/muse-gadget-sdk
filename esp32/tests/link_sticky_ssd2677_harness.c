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
 * The Sticky Link status screen's SSD2677 refreshes (main/epd_ssd1677.c),
 * against a fake panel: a clock, a BUSY line that starts a moment after a
 * refresh begins (as the controller may) or never does, and a SPI bus that
 * can fail.
 * test_link_sticky_ssd2677.py puts the driver's own code in epd_ssd2677.inc.
 */
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_TIMEOUT 0x107
static const char *esp_err_to_name(esp_err_t err) { return err == ESP_OK ? "ESP_OK" : "error"; }
static void log_line(const char *tag, const char *fmt, ...) { (void)tag; (void)fmt; }
#define ESP_LOGI(tag, ...) log_line(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) log_line(tag, __VA_ARGS__)
#define ESP_LOGE(tag, ...) log_line(tag, __VA_ARGS__)
#define SPI2_HOST 1
#define CONFIG_HOMEHUB_RETERMINAL_SHT4X 0
typedef void *spi_device_handle_t;
typedef struct {
    size_t length;
    const void *tx_buffer;
} spi_transaction_t;

/* The clock: 10 ms ticks, moved only by the driver's waits. */
static int64_t s_now_us;
#define pdMS_TO_TICKS(ms) ((ms) / 10)
static void vTaskDelay(int ticks) { s_now_us += (ticks > 0 ? ticks : 1) * 10000LL; }
static int64_t esp_timer_get_time(void) { return s_now_us; }

/* The panel: DC low is a command byte, DC high its data. */
static int s_dc;
static int64_t s_refresh_at = -1;     /* when the last DRF (0x12) arrived */
static int64_t s_after_refresh = -1;  /* when the next command after it arrived */
static int s_fail_data_after = -1;    /* data transfers before the one that fails */
static uint8_t s_last_cmd;            /* the last command byte sent */
#define BUSY_STARTS_US 30000LL        /* BUSY goes low this long after DRF */
static bool s_busy_never;             /* ... or never: a refresh that doesn't run */
#define REFRESH_US 1500000LL          /* ... and stays low this long */

static void gpio_set_level(int pin, int level) {
    if (pin == 16) s_dc = level;
}
static int gpio_get_level(int pin) {
    (void)pin;
    if (s_refresh_at < 0 || s_busy_never) return 1;   /* idle: the SSD2677's BUSY idles high */
    int64_t since = s_now_us - s_refresh_at;
    return since >= BUSY_STARTS_US && since < BUSY_STARTS_US + REFRESH_US ? 0 : 1;
}
static esp_err_t spi_device_polling_transmit(spi_device_handle_t dev, spi_transaction_t *t) {
    (void)dev;
    if (!s_dc) {
        uint8_t cmd = ((const uint8_t *)t->tx_buffer)[0];
        s_last_cmd = cmd;
        if (s_refresh_at >= 0 && s_after_refresh < 0) s_after_refresh = s_now_us;
        if (cmd == 0x12) {
            s_refresh_at = s_now_us;
            s_after_refresh = -1;
        }
        return ESP_OK;
    }
    if (s_fail_data_after == 0) {   /* one transfer lost; the bus works again after */
        s_fail_data_after = -1;
        return ESP_FAIL;
    }
    if (s_fail_data_after > 0) s_fail_data_after--;
    return ESP_OK;
}
static bool reterminal_sht4x_temperature_c(float *c) { (void)c; return false; }

#include "epd_ssd2677.inc"

int main(void) {
    s_chunk = malloc(EPD_CHUNK_BYTES_2BPP);
    static uint8_t frame[EPD_LOGICAL_W / 8 * EPD_LOGICAL_H], prev[sizeof(frame)];
    static uint8_t gray4[EPD_LOGICAL_W / 4 * EPD_LOGICAL_H];
    assert(s_chunk);
    s_ssd2677 = true;

    /* Each refresh returns only once its waveform has run, and a full one
     * sends nothing after DRF until then (the reinforcement pass's DRF last). */
    s_full_needed = true;
    assert(ssd2677_update(frame, prev, true) == ESP_OK);
    assert(s_after_refresh >= s_refresh_at + BUSY_STARTS_US + REFRESH_US);
    assert(s_now_us >= s_refresh_at + BUSY_STARTS_US + REFRESH_US);
    assert(ssd2677_update(frame, prev, false) == ESP_OK);
    assert(s_now_us >= s_refresh_at + BUSY_STARTS_US + REFRESH_US);
    assert(ssd2677_update_gray4(gray4) == ESP_OK);
    assert(s_after_refresh >= s_refresh_at + BUSY_STARTS_US + REFRESH_US);

    /* A frame that doesn't reach the panel is a failed refresh, and the next
     * one is full. Data transfers: 12 for the init and its waveform latch,
     * then 12 chunks per frame; a full refresh's reinforcement pass streams
     * after 25 more (its first frame, DRF's, another init and latch). */
    const int fails[] = {12 + 5, 12 + 12 + 1 + 12 + 5, 12 + 5};
    const bool full[] = {true, true, false};
    for (int i = 0; i < 3; i++) {
        s_full_needed = false;
        s_fail_data_after = fails[i];
        assert(ssd2677_update(frame, prev, full[i]) != ESP_OK);
        assert(s_full_needed);
        s_fail_data_after = -1;
    }
    s_fail_data_after = 12 + 5;
    assert(ssd2677_update_gray4(gray4) != ESP_OK);
    s_fail_data_after = -1;

    /* A refresh whose BUSY never goes active (the panel didn't start it, or
     * BUSY is stuck idle) is a failed one too, and the next one is full; the
     * panel is powered off (0x02) after it, as after a refresh that ran. */
    s_busy_never = true;
    for (int i = 0; i < 2; i++) {
        s_full_needed = false;
        assert(ssd2677_update(frame, prev, i == 0) != ESP_OK);
        assert(s_full_needed && s_last_cmd == 0x02);
    }
    assert(ssd2677_update_gray4(gray4) != ESP_OK && s_last_cmd == 0x02);
    s_busy_never = false;

    free(s_chunk);
    puts("ok");
    return 0;
}
