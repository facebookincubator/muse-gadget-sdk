/*
 * MIT License
 *
 * Copyright (c) 2026 JoJang2u
 * Copyright (c) 2026 limengdu
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * SSD1677 panel protocol and refresh sequence reference:
 * Seeed-reTerminal-E10xx-Firmware factory_fw,
 * components/seeed_epaper/driver/ssd1677.c.
 *
 * SSD2677 support: newer Sticky batches swap the SSD1677 for an SSD2677.
 * The IC is detected at init (CMD 0x70 reply 0x07, plus the BUSY idle level
 * as a tiebreaker) and the refresh sequences follow Seeed's seeed_epaper
 * component, driver/ssd2677.c (stock v1.2.0 ssd2677_init_otp table).
 */
#include "epd_panel.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "reterminal_sht4x.h"

static const char *TAG = "link.led";

#define EPD_HOST        SPI2_HOST
#define EPD_PIN_SCLK    13
#define EPD_PIN_MOSI    14
#define EPD_PIN_CS      15
#define EPD_PIN_DC      16
#define EPD_PIN_RST     17
#define EPD_PIN_BUSY    18
#define EPD_PIN_EN      47
#define EPD_SPI_HZ      (10 * 1000 * 1000)
#define EPD_W           800
#define EPD_H           480
#define EPD_LOGICAL_W   EPD_H
#define EPD_LOGICAL_H   EPD_W
#define EPD_ROW_BYTES   (EPD_W / 8)
#define EPD_CHUNK_ROWS  40
#define EPD_CHUNK_BYTES (EPD_ROW_BYTES * EPD_CHUNK_ROWS)
// The SSD2677 streams 2bpp-packed chunks: twice the 1bpp chunk size.
#define EPD_CHUNK_BYTES_2BPP (2 * EPD_CHUNK_BYTES)
#define EPD_BUSY_TIMEOUT_MS 30000
// A started refresh can take a moment to pull BUSY: the wait for it to
// begin, before the wait for it to end.
#define EPD_BUSY_START_MS 100

static spi_device_handle_t s_spi;
static uint8_t *s_chunk;
static bool s_full_needed = true;
static bool s_partial_prepared;

// The panel IC: false = SSD1677 (older Stickys), true = SSD2677 (newer ones).
// Resolved once at init; every refresh path branches on it.
static bool s_ssd2677;

// SSD2677 streaming geometry (see seeed_epaper driver/ssd2677.c); its BUSY
// idle level (high, vs the SSD1677's low) is asserted by the probe below.
#define EPD_SSD2677_2BPP_ROW_BYTES   (EPD_W / 4)

static esp_err_t epd_write(bool data, const uint8_t *buf, size_t len) {
    gpio_set_level(EPD_PIN_DC, data);
    while (len) {
        size_t n = len < EPD_CHUNK_BYTES ? len : EPD_CHUNK_BYTES;
        memcpy(s_chunk, buf, n);
        spi_transaction_t t = {.length = n * 8, .tx_buffer = s_chunk};
        esp_err_t err = spi_device_polling_transmit(s_spi, &t);
        if (err != ESP_OK) return err;
        buf += n;
        len -= n;
    }
    return ESP_OK;
}

static esp_err_t epd_cmd(uint8_t cmd, const uint8_t *data, size_t len) {
    esp_err_t err = epd_write(false, &cmd, 1);
    if (err == ESP_OK && len) err = epd_write(true, data, len);
    return err;
}

// Newer Stickys carry an SSD2677 where older ones have an SSD1677. Read CMD
// 0x70 over 3-wire half-duplex SDA (MOSI GPIO 14) before starting the SPI host:
// the SSD2677 answers 0x07, while BUSY idle level (high vs SSD1677 low) acts
// as a tiebreaker. Cached: the probe toggles the panel through a reset once.
static void epd_probe_clock_pulse(void) {
    gpio_set_level(EPD_PIN_SCLK, 1);
    esp_rom_delay_us(5);
    gpio_set_level(EPD_PIN_SCLK, 0);
    esp_rom_delay_us(5);
}

static bool epd_probe_is_ssd2677(void) {
    static bool probed;
    static bool cached;

    if (probed) return cached;
    probed = true;
    cached = false;

    const gpio_config_t out_pins = {
        .pin_bit_mask = 1ULL << EPD_PIN_CS | 1ULL << EPD_PIN_SCLK | 1ULL << EPD_PIN_MOSI,
        .mode = GPIO_MODE_OUTPUT,
    };
    if (gpio_config(&out_pins) != ESP_OK) return cached;
    gpio_set_level(EPD_PIN_CS, 1);
    gpio_set_level(EPD_PIN_SCLK, 0);
    gpio_set_level(EPD_PIN_MOSI, 0);
    gpio_set_level(EPD_PIN_DC, 1);

    gpio_set_level(EPD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));

    gpio_set_level(EPD_PIN_CS, 0);
    gpio_set_level(EPD_PIN_DC, 0);
    esp_rom_delay_us(5);
    for (uint8_t cmd = 0x70, i = 0; i < 8; i++, cmd <<= 1) {
        gpio_set_level(EPD_PIN_MOSI, (cmd & 0x80) ? 1 : 0);
        epd_probe_clock_pulse();
    }

    const gpio_config_t sda_in = {
        .pin_bit_mask = 1ULL << EPD_PIN_MOSI,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&sda_in);
    gpio_set_level(EPD_PIN_DC, 1);
    esp_rom_delay_us(5);
    uint8_t id = 0;
    for (uint8_t i = 0; i < 8; i++) {
        id = (uint8_t)((id << 1) | (gpio_get_level(EPD_PIN_MOSI) ? 1 : 0));
        epd_probe_clock_pulse();
    }
    gpio_set_level(EPD_PIN_CS, 1);
    gpio_set_direction(EPD_PIN_MOSI, GPIO_MODE_OUTPUT);

    vTaskDelay(pdMS_TO_TICKS(30));
    const bool busy_high = gpio_get_level(EPD_PIN_BUSY) == 1;
    cached = id == 0x07 || busy_high;
    ESP_LOGI(TAG, "e-paper IC probe: CMD 0x70 reply 0x%02X, BUSY idle %s: %s",
             id, busy_high ? "high" : "low", cached ? "SSD2677" : "SSD1677");
    return cached;
}

static esp_err_t epd_wait_idle(void) {
    // The SSD1677 asserts BUSY high while busy (idles low); the SSD2677
    // asserts it low instead (idles high). Wait while the pin reads busy.
    const int busy_active = s_ssd2677 ? 0 : 1;
    int64_t give_up = esp_timer_get_time() + EPD_BUSY_TIMEOUT_MS * 1000LL;
    while (gpio_get_level(EPD_PIN_BUSY) == busy_active) {
        if (esp_timer_get_time() > give_up) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return ESP_OK;
}

// After a refresh starts (DRF, 0x12): BUSY going active first, then idle, so
// the panel isn't powered down before its waveform has begun. A BUSY that
// never goes active is a refresh that didn't run (or a BUSY line stuck idle):
// it fails, and the caller makes the next refresh a full one.
static esp_err_t ssd2677_wait_refresh(void) {
    int64_t give_up = esp_timer_get_time() + EPD_BUSY_START_MS * 1000LL;
    while (gpio_get_level(EPD_PIN_BUSY) != 0) {
        if (esp_timer_get_time() >= give_up) {
            ESP_LOGE(TAG, "e-paper refresh: BUSY not active %d ms after DRF", EPD_BUSY_START_MS);
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
    return epd_wait_idle();
}

// A failed SSD2677 refresh may have left the panel powered (0x04): power it off (0x02), as a
// finished one does. Best effort: the caller reports the failure either way.
static void ssd2677_power_off_after_failure(void) {
    if (epd_cmd(0x02, (const uint8_t[]){0x00}, 1) == ESP_OK) (void)epd_wait_idle();
}

static void ssd1677_transpose_rows(uint8_t *dst, const uint8_t *src,
                                   int first_row, int rows, int logical_width, int logical_height) {
    int src_stride = logical_width / 8;
    int dst_stride = logical_height / 8;
    for (int row = 0; row < rows; row++) {
        int src_x = first_row + row;
        uint8_t mask = (uint8_t)(0x80 >> (src_x & 7));
        uint8_t *out = dst + (size_t)row * dst_stride;
        for (int col = 0; col < dst_stride; col++) {
            uint8_t byte = 0;
            for (int bit = 0; bit < 8; bit++) {
                int src_y = col * 8 + bit;
                byte = (uint8_t)(byte << 1 | !!(src[(size_t)src_y * src_stride + src_x / 8] & mask));
            }
            out[col] = byte;
        }
    }
}

static void ssd1677_gray4_plane_rows(uint8_t *dst, const uint8_t *src,
                                      int first_row, int rows, int logical_width,
                                      int logical_height, int plane) {
    int src_stride = logical_width / 4;
    int dst_stride = logical_height / 8;
    for (int row = 0; row < rows; row++) {
        int src_x = first_row + row;
        uint8_t *out = dst + (size_t)row * dst_stride;
        for (int col = 0; col < dst_stride; col++) {
            uint8_t byte = 0;
            for (int bit = 0; bit < 8; bit++) {
                int src_y = col * 8 + bit;
                uint8_t gray = (uint8_t)(src[(size_t)src_y * src_stride + src_x / 4]
                                         >> (6 - 2 * (src_x & 3)) & 3);
                byte = (uint8_t)(byte << 1 | !((gray >> plane) & 1));
            }
            out[col] = byte;
        }
    }
}

static esp_err_t epd_frame(uint8_t cmd, const uint8_t *frame) {
    esp_err_t err = epd_write(false, &cmd, 1);
    if (err != ESP_OK) return err;
    gpio_set_level(EPD_PIN_DC, 1);
    for (int y = 0; y < EPD_H; y += EPD_CHUNK_ROWS) {
        ssd1677_transpose_rows(s_chunk, frame, y, EPD_CHUNK_ROWS, EPD_LOGICAL_W, EPD_LOGICAL_H);
        spi_transaction_t t = {.length = EPD_CHUNK_BYTES * 8, .tx_buffer = s_chunk};
        err = spi_device_polling_transmit(s_spi, &t);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static esp_err_t epd_gray4_frame(uint8_t cmd, const uint8_t *frame, int plane) {
    esp_err_t err = epd_write(false, &cmd, 1);
    if (err != ESP_OK) return err;
    gpio_set_level(EPD_PIN_DC, 1);
    for (int y = 0; y < EPD_H; y += EPD_CHUNK_ROWS) {
        ssd1677_gray4_plane_rows(s_chunk, frame, y, EPD_CHUNK_ROWS,
                                 EPD_LOGICAL_W, EPD_LOGICAL_H, plane);
        spi_transaction_t t = {.length = EPD_CHUNK_BYTES * 8, .tx_buffer = s_chunk};
        err = spi_device_polling_transmit(s_spi, &t);
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static esp_err_t ssd1677_reset(void) {
    gpio_set_level(EPD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    return epd_wait_idle();
}

static esp_err_t ssd1677_init(void) {
    const gpio_config_t out = {
        .pin_bit_mask = 1ULL << EPD_PIN_DC | 1ULL << EPD_PIN_RST | 1ULL << EPD_PIN_EN,
        .mode = GPIO_MODE_OUTPUT,
    };
    const gpio_config_t busy = {
        .pin_bit_mask = 1ULL << EPD_PIN_BUSY,
        .mode = GPIO_MODE_INPUT,
    };
    esp_err_t err = gpio_config(&out);
    if (err == ESP_OK) err = gpio_config(&busy);
    if (err != ESP_OK) return err;
    gpio_set_level(EPD_PIN_EN, 1);
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
    s_ssd2677 = epd_probe_is_ssd2677();
    const spi_bus_config_t bus = {
        .sclk_io_num = EPD_PIN_SCLK,
        .mosi_io_num = EPD_PIN_MOSI,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = EPD_CHUNK_BYTES_2BPP,
    };
    const spi_device_interface_config_t dev = {
        .mode = 0,
        .clock_speed_hz = EPD_SPI_HZ,
        .spics_io_num = EPD_PIN_CS,
        .queue_size = 1,
    };
    // Sized for the largest chunk streamed: the SSD2677's 2bpp-packed rows.
    s_chunk = heap_caps_malloc(EPD_CHUNK_BYTES_2BPP, MALLOC_CAP_DMA);
    if (!s_chunk) return ESP_ERR_NO_MEM;
    err = spi_bus_initialize(EPD_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err == ESP_OK) err = spi_bus_add_device(EPD_HOST, &dev, &s_spi);
    return err;
}

static esp_err_t ssd1677_set_window(void) {
    const uint8_t x_range[] = {0, 0, (EPD_W - 1) & 0xFF, (EPD_W - 1) >> 8};
    const uint8_t y_range[] = {0, 0, (EPD_H - 1) & 0xFF, (EPD_H - 1) >> 8};
    const uint8_t cursor[] = {0, 0};
    esp_err_t err = epd_cmd(0x44, x_range, sizeof(x_range));
    if (err == ESP_OK) err = epd_cmd(0x45, y_range, sizeof(y_range));
    if (err == ESP_OK) err = epd_cmd(0x4E, cursor, sizeof(cursor));
    if (err == ESP_OK) err = epd_cmd(0x4F, cursor, sizeof(cursor));
    return err;
}

// ── SSD2677 paths (newer Sticky batches) ─────────────────────────────────
// Register-level sequences from Seeed's seeed_epaper component, driver/
// ssd2677.c (the stock v1.2.0 ssd2677_init_otp table): one OTP-based init,
// per-temperature waveform latches, and 2bpp-packed frame streams. The
// panel needs no window commands: DTM1 streams cover the full 800x480.

static void ssd2677_pack_mono_byte(uint8_t mono, uint8_t *out, uint8_t black_pair) {
    out[0] = 0;
    out[1] = 0;
    for (int i = 0; i < 8; i++) {
        const uint8_t pair = (mono >> (7 - i)) & 1 ? 0x03 : black_pair;
        if (i < 4) out[0] |= (uint8_t)(pair << (6 - i * 2));
        else out[1] |= (uint8_t)(pair << (14 - i * 2));
    }
}

// The panel's 2bpp plane packs pixel pairs high-bit-first; the frame here
// is the SDK's 1bpp row-major canvas (logical 480x800, hardware 800x480).
// A hardware row is logical column src_x across all 800 logical rows
// (100 mono bytes -> 200 2bpp bytes), matching ssd1677_transpose_rows.
static esp_err_t ssd2677_stream_packed_frame(const uint8_t *frame, uint8_t black_pair) {
    const int src_stride = EPD_LOGICAL_W / 8;
    for (int y = 0; y < EPD_H; y += EPD_CHUNK_ROWS) {
        for (int row = 0; row < EPD_CHUNK_ROWS; row++) {
            const int src_x = y + row;
            const uint8_t mask = (uint8_t)(0x80 >> (src_x & 7));
            uint8_t *out = s_chunk + (size_t)row * EPD_SSD2677_2BPP_ROW_BYTES;
            for (int col = 0; col < EPD_ROW_BYTES; col++) {
                uint8_t mono = 0;
                for (int bit = 0; bit < 8; bit++) {
                    int src_y = col * 8 + bit;
                    mono = (uint8_t)(mono << 1 |
                                     !!(frame[(size_t)src_y * src_stride + src_x / 8] & mask));
                }
                ssd2677_pack_mono_byte(mono, out + col * 2, black_pair);
            }
        }
        spi_transaction_t t = {.length = EPD_SSD2677_2BPP_ROW_BYTES * EPD_CHUNK_ROWS * 8, .tx_buffer = s_chunk};
        esp_err_t err = spi_device_polling_transmit(s_spi, &t);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ssd2677 frame stream failed: %s", esp_err_to_name(err));
            return err;
        }
    }
    return ESP_OK;
}

static uint8_t ssd2677_temp_c(bool log_reading) {
#if CONFIG_HOMEHUB_RETERMINAL_SHT4X
    float ambient_c;
    if (reterminal_sht4x_temperature_c(&ambient_c)) {
        uint8_t temp = (uint8_t)(ambient_c < 0 ? 0 : ambient_c > 127 ? 127 : ambient_c);
        if (log_reading) ESP_LOGI(TAG, "ssd2677 waveform temperature: %.1f C (SHT4x)", ambient_c);
        return temp;
    }
#endif
    if (log_reading) ESP_LOGW(TAG, "ssd2677 no ambient reading; assuming 20 C");
    return 20;
}

static esp_err_t ssd2677_init_and_latch(uint8_t waveform) {
    gpio_set_level(EPD_PIN_EN, 1);
    esp_err_t err = ssd1677_reset();
    // OTP init (stock v1.2.0 ssd2677_init_otp): PSR, booster, PLL/CDI,
    // timing, resolution 800x480, GSST.
    if (err == ESP_OK) err = epd_cmd(0x00, (const uint8_t[]){0x2F, 0x0E}, 2);          // PSR
    if (err == ESP_OK) err = epd_cmd(0x06, (const uint8_t[]){0x0F, 0x8B, 0x93, 0xC1}, 4);  // booster
    if (err == ESP_OK) err = epd_cmd(0xE7, (const uint8_t[]){0xC1}, 1);
    if (err == ESP_OK) err = epd_cmd(0x30, (const uint8_t[]){0x08}, 1);                // PLL on
    if (err == ESP_OK) err = epd_cmd(0x50, (const uint8_t[]){0x77}, 1);                // CDI
    if (err == ESP_OK) err = epd_cmd(0x62, (const uint8_t[]){0x76, 0x76, 0x76, 0x5A, 0x9D, 0x8A, 0x76, 0x62}, 8);  // timing
    if (err == ESP_OK) err = epd_cmd(0x61, (const uint8_t[]){0x03, 0x20, 0x02, 0xA8}, 4);  // 800x480
    if (err == ESP_OK) err = epd_cmd(0xE0, (const uint8_t[]){0x10}, 1);
    if (err == ESP_OK) err = epd_cmd(0x65, (const uint8_t[]){0x00, 0x00, 0x00, 0x00}, 4);  // GSST
    if (err == ESP_OK) err = epd_cmd(0xE9, (const uint8_t[]){0x01}, 1);
    if (err == ESP_OK) err = epd_wait_idle();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ssd2677 init failed: %s", esp_err_to_name(err));
        return err;
    }

    // Waveform latch (0xE0 gate + 0xE6 temperature bucket + 0xA5 apply).
    err = epd_cmd(0xE0, (const uint8_t[]){0x12}, 1);
    if (err == ESP_OK) err = epd_cmd(0xE6, &waveform, 1);
    if (err == ESP_OK) err = epd_cmd(0xA5, NULL, 0);
    if (err == ESP_OK) err = epd_wait_idle();
    vTaskDelay(pdMS_TO_TICKS(10));
    if (err != ESP_OK) ESP_LOGE(TAG, "ssd2677 waveform latch failed: %s", esp_err_to_name(err));
    return err;
}

static esp_err_t ssd2677_stream_gray4_frame(const uint8_t *frame) {
    // The gray4 frame comes from dither_gray4 over the logical 480x800
    // canvas (EPD_W x EPD_H as the SDK sees them): 2 bits per pixel, MSB
    // pair first, 0 = black and 3 = white — the panel's wire packing, but
    // in logical orientation. The panel streams 800-pixel rows, and a
    // hardware row is a canvas column, so transpose like the mono path
    // does: 4 canvas rows (hardware x) pack into each output byte.
    const int src_stride = EPD_LOGICAL_W / 4;  // 480 px / 4 = 120 bytes
    for (int y = 0; y < EPD_H; y += EPD_CHUNK_ROWS) {
        for (int row = 0; row < EPD_CHUNK_ROWS; row++) {
            const int src_x = y + row;  // hardware row = canvas column
            uint8_t *out = s_chunk + (size_t)row * EPD_SSD2677_2BPP_ROW_BYTES;
            for (int col = 0; col < EPD_SSD2677_2BPP_ROW_BYTES; col++) {
                // Four canvas rows (hardware x pixels) per output byte,
                // MSB pair first on the wire.
                uint8_t byte = 0;
                for (int k = 0; k < 4; k++) {
                    const int src_y = col * 4 + k;
                    const uint8_t v = frame[(size_t)src_y * src_stride + src_x / 4];
                    const int shift = 6 - (src_x & 3) * 2;  // pair within byte, MSB first
                    const uint8_t level = (uint8_t)((v >> shift) & 0x03);
                    byte = (uint8_t)(byte << 2 | level);
                }
                out[col] = byte;
            }
        }
        spi_transaction_t t = {.length = EPD_SSD2677_2BPP_ROW_BYTES * EPD_CHUNK_ROWS * 8, .tx_buffer = s_chunk};
        esp_err_t err = spi_device_polling_transmit(s_spi, &t);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "ssd2677 gray4 stream failed: %s", esp_err_to_name(err));
            return err;
        }
    }
    return ESP_OK;
}

static esp_err_t ssd2677_update(const uint8_t *frame, const uint8_t *prev, bool full) {
    if (!frame || !prev) return ESP_ERR_INVALID_ARG;
    full = full || s_full_needed;

    const uint8_t temp = ssd2677_temp_c(true);
    const uint8_t full_waveform = temp <= 10 ? 0xE8 : temp <= 20 ? 0xEB : temp <= 30 ? 0xEE : 0xF1;
    const uint8_t partial_waveform = temp <= 10 ? 0x08 : temp <= 20 ? 0x0F : temp <= 30 ? 0x19 : 0x23;

    esp_err_t err = ssd2677_init_and_latch(full ? full_waveform : partial_waveform);
    if (err != ESP_OK) {
        s_full_needed = true;
        return err;
    }

    int64_t start = esp_timer_get_time();
    err = epd_cmd(0x10, NULL, 0);
    gpio_set_level(EPD_PIN_DC, 1);
    if (err == ESP_OK && !full) {
        const int src_stride = EPD_LOGICAL_W / 8;
        for (int y = 0; y < EPD_H; y += EPD_CHUNK_ROWS) {
            for (int row = 0; row < EPD_CHUNK_ROWS; row++) {
                const int src_x = y + row;
                const uint8_t mask = (uint8_t)(0x80 >> (src_x & 7));
                uint8_t *out = s_chunk + (size_t)row * EPD_SSD2677_2BPP_ROW_BYTES;
                for (int col = 0; col < EPD_ROW_BYTES; col++) {
                    uint8_t hi = 0, lo = 0;
                    for (int bit = 0; bit < 8; bit++) {
                        int src_y = col * 8 + bit;
                        uint8_t p = !!(prev[(size_t)src_y * src_stride + src_x / 8] & mask);
                        uint8_t c = !!(frame[(size_t)src_y * src_stride + src_x / 8] & mask);
                        const uint8_t pair = (uint8_t)((p << 1) | c);
                        if (bit < 4) hi |= (uint8_t)(pair << (6 - bit * 2));
                        else lo |= (uint8_t)(pair << (14 - bit * 2));
                    }
                    out[col * 2] = hi;
                    out[col * 2 + 1] = lo;
                }
            }
            spi_transaction_t t = {.length = EPD_SSD2677_2BPP_ROW_BYTES * EPD_CHUNK_ROWS * 8, .tx_buffer = s_chunk};
            err = spi_device_polling_transmit(s_spi, &t);
            if (err != ESP_OK) break;
        }
    } else if (err == ESP_OK) {
        err = ssd2677_stream_packed_frame(frame, 0x00);
    }

    if (err == ESP_OK) err = epd_cmd(0x04, NULL, 0);
    if (err == ESP_OK) err = epd_wait_idle();
    if (err == ESP_OK) err = epd_cmd(0x12, (const uint8_t[]){0x00}, 1);
    if (err == ESP_OK) err = ssd2677_wait_refresh();

    if (err == ESP_OK && full) {
        // Follow a full OTP pass with a partial white-to-black reinforcement pass
        // before powering down so black pixels reach full density without flashing.
        err = ssd2677_init_and_latch(partial_waveform);
        if (err == ESP_OK) err = epd_cmd(0x10, NULL, 0);
        if (err == ESP_OK) {
            gpio_set_level(EPD_PIN_DC, 1);
            err = ssd2677_stream_packed_frame(frame, 0x02);
        }
        if (err == ESP_OK) err = epd_cmd(0x04, NULL, 0);
        if (err == ESP_OK) err = epd_wait_idle();
        if (err == ESP_OK) err = epd_cmd(0x12, (const uint8_t[]){0x00}, 1);
        if (err == ESP_OK) err = ssd2677_wait_refresh();
        if (err == ESP_OK) err = epd_cmd(0x02, (const uint8_t[]){0x00}, 1);
        if (err == ESP_OK) err = epd_wait_idle();
    }

    s_full_needed = err != ESP_OK;
    s_partial_prepared = err == ESP_OK && !full;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "e-paper refresh failed: %s", esp_err_to_name(err));
        ssd2677_power_off_after_failure();
        return err;
    }
    ESP_LOGI(TAG, "e-paper %s refresh in %d ms", full ? "full" : "fast",
             (int)((esp_timer_get_time() - start) / 1000));
    return ESP_OK;
}

// Gray4 on SSD2677: the panel takes a full-width 2bpp stream; the SDK's
// gray4 canvas is 4 gray levels per pixel (2 bits) in logical orientation.
static esp_err_t ssd2677_update_gray4(const uint8_t *frame) {
    if (!frame) return ESP_ERR_INVALID_ARG;
    const uint8_t temp = ssd2677_temp_c(false);
    const uint8_t waveform = temp <= 15 ? 0xF1 : 0xFA;
    esp_err_t err = ssd2677_init_and_latch(waveform);
    if (err != ESP_OK) {
        s_full_needed = true;
        return err;
    }
    err = epd_cmd(0x10, NULL, 0);
    gpio_set_level(EPD_PIN_DC, 1);
    if (err == ESP_OK) err = ssd2677_stream_gray4_frame(frame);
    if (err == ESP_OK) err = epd_cmd(0x04, NULL, 0);
    if (err == ESP_OK) err = epd_wait_idle();
    if (err == ESP_OK) err = epd_cmd(0x12, (const uint8_t[]){0x00}, 1);
    if (err == ESP_OK) err = ssd2677_wait_refresh();
    if (err == ESP_OK) err = epd_cmd(0x02, (const uint8_t[]){0x00}, 1);
    if (err == ESP_OK) err = epd_wait_idle();
    s_full_needed = true;
    s_partial_prepared = false;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "e-paper gray4 refresh failed: %s", esp_err_to_name(err));
        ssd2677_power_off_after_failure();
        return err;
    }
    return ESP_OK;
}

static esp_err_t ssd1677_update(const uint8_t *frame, const uint8_t *prev, bool full) {
    if (s_ssd2677) return ssd2677_update(frame, prev, full);
    if (!frame || !prev) return ESP_ERR_INVALID_ARG;
    full = full || s_full_needed;
    gpio_set_level(EPD_PIN_EN, 1);
    esp_err_t err = ESP_OK;
    if (full || !s_partial_prepared) {
        gpio_set_level(EPD_PIN_RST, 0);
        vTaskDelay(pdMS_TO_TICKS(10));
        gpio_set_level(EPD_PIN_RST, 1);
        vTaskDelay(pdMS_TO_TICKS(10));
        err = epd_wait_idle();
        if (err == ESP_OK && full) err = epd_cmd(0x12, NULL, 0);
        if (err == ESP_OK && full) err = epd_wait_idle();
        const uint8_t temp = 0x80, border = full ? 0x01 : 0x80;
        const uint8_t softstart[] = {0xAE, 0xC7, 0xC3, 0xC0, 0x80};
        const uint8_t driver[] = {(EPD_H - 1) & 0xFF, (EPD_H - 1) >> 8, 0x02};
        const uint8_t entry = 0x03;
        if (err == ESP_OK) err = epd_cmd(0x18, &temp, 1);
        if (err == ESP_OK) err = epd_cmd(0x3C, &border, 1);
        if (err == ESP_OK) err = epd_cmd(0x0C, softstart, sizeof(softstart));
        if (err == ESP_OK) err = epd_cmd(0x01, driver, sizeof(driver));
        if (err == ESP_OK) err = epd_cmd(0x11, &entry, 1);
        if (err == ESP_OK) err = epd_wait_idle();
    }
    if (err == ESP_OK) err = ssd1677_set_window();
    if (err == ESP_OK) err = epd_frame(0x26, full ? frame : prev);
    if (err == ESP_OK) err = epd_frame(0x24, frame);
    const uint8_t update_control[] = {0, 0};
    if (err == ESP_OK && !full) err = epd_cmd(0x21, update_control, sizeof(update_control));
    uint8_t refresh = full ? 0xF7 : 0xFF;
    if (err == ESP_OK) err = epd_cmd(0x22, &refresh, 1);
    int64_t start = esp_timer_get_time();
    if (err == ESP_OK) err = epd_cmd(0x20, NULL, 0);
    if (err == ESP_OK) err = epd_wait_idle();
    if (err == ESP_OK && !full) err = ssd1677_set_window();
    if (err == ESP_OK && !full) err = epd_frame(0x26, frame);
    if (err == ESP_OK && !full) err = epd_frame(0x24, frame);
    s_full_needed = err != ESP_OK;
    s_partial_prepared = err == ESP_OK && !full;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "e-paper refresh failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "e-paper %s refresh in %d ms", full ? "full" : "fast",
             (int)((esp_timer_get_time() - start) / 1000));
    return ESP_OK;
}

static esp_err_t ssd1677_update_gray4(const uint8_t *frame) {
    if (s_ssd2677) return ssd2677_update_gray4(frame);
    if (!frame) return ESP_ERR_INVALID_ARG;
    gpio_set_level(EPD_PIN_EN, 1);
    gpio_set_level(EPD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(EPD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    esp_err_t err = epd_wait_idle();
    if (err == ESP_OK) err = epd_cmd(0x12, NULL, 0);
    if (err == ESP_OK) err = epd_wait_idle();
    const uint8_t temp = 0x80, border = 0x00;
    const uint8_t softstart[] = {0xAE, 0xC7, 0xC3, 0xC0, 0x80};
    const uint8_t driver[] = {(EPD_H - 1) & 0xFF, (EPD_H - 1) >> 8, 0x02};
    const uint8_t entry = 0x03;
    if (err == ESP_OK) err = epd_cmd(0x18, &temp, 1);
    if (err == ESP_OK) err = epd_cmd(0x3C, &border, 1);
    if (err == ESP_OK) err = epd_cmd(0x0C, softstart, sizeof(softstart));
    if (err == ESP_OK) err = epd_cmd(0x01, driver, sizeof(driver));
    if (err == ESP_OK) err = epd_cmd(0x11, &entry, 1);
    if (err == ESP_OK) err = epd_wait_idle();
    if (err == ESP_OK) err = ssd1677_set_window();
    if (err == ESP_OK) err = epd_gray4_frame(0x24, frame, 1);
    if (err == ESP_OK) err = epd_gray4_frame(0x26, frame, 0);
    const uint8_t forced_temp[] = {0x67, 0x00};
    if (err == ESP_OK) err = epd_cmd(0x1A, forced_temp, sizeof(forced_temp));
    const uint8_t refresh = 0xD7;
    if (err == ESP_OK) err = epd_cmd(0x22, &refresh, 1);
    int64_t start = esp_timer_get_time();
    if (err == ESP_OK) err = epd_cmd(0x20, NULL, 0);
    if (err == ESP_OK) err = epd_wait_idle();
    s_full_needed = true;
    s_partial_prepared = false;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "e-paper gray4 refresh failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "e-paper gray4 refresh in %d ms",
             (int)((esp_timer_get_time() - start) / 1000));
    return ESP_OK;
}

static const epd_panel_t s_panel = {
    .name            = "reTerminal Sticky (SSD1677/SSD2677 auto)",
    .depth           = "1 bit per pixel",
    .width           = EPD_LOGICAL_W,
    .height          = EPD_LOGICAL_H,
    .bits_per_pixel  = 1,
    .title_y         = 96,
    .title_max_scale = 5,
    .anim_scale      = 4,
    .anim_y          = 260,
    .status_y        = 660,
    .status_scale    = 3,
    .init            = ssd1677_init,
    .update          = ssd1677_update,
    .update_gray4    = ssd1677_update_gray4,
};

const epd_panel_t *epd_panel_get(void) { return &s_panel; }
