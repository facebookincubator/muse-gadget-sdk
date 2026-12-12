# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0

"""Compile and exercise the FutureProofHomes Satellite1 audio board."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

FAKE = r'''
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <assert.h>
typedef int esp_err_t;
typedef void *SemaphoreHandle_t;
typedef void *i2c_master_bus_handle_t;
typedef void *i2c_master_dev_handle_t;
typedef void *i2s_chan_handle_t;
typedef void *spi_device_handle_t;
typedef int spi_host_device_t;
typedef struct {
    int i2c_port, sda_io_num, scl_io_num, clk_source, glitch_ignore_cnt;
    struct { bool enable_internal_pullup; } flags;
} i2c_master_bus_config_t;
typedef struct { int dev_addr_length, device_address, scl_speed_hz; } i2c_device_config_t;
typedef struct { int port, role, dma_desc_num, dma_frame_num; bool auto_clear; } i2s_chan_config_t;
typedef struct { int sample_rate; } i2s_std_clk_config_t;
typedef struct { int data_bit_width, slot_mode; bool philips; } i2s_std_slot_config_t;
typedef struct {
    i2s_std_clk_config_t clk_cfg;
    i2s_std_slot_config_t slot_cfg;
    struct { int mclk, bclk, ws, dout, din; } gpio_cfg;
} i2s_std_config_t;
typedef struct {
    int mosi_io_num, miso_io_num, sclk_io_num, quadwp_io_num, quadhd_io_num;
    int max_transfer_sz;
} spi_bus_config_t;
typedef struct { int clock_speed_hz, mode, spics_io_num, queue_size; } spi_device_interface_config_t;
typedef struct { int length; const void *tx_buffer; void *rx_buffer; } spi_transaction_t;
typedef struct { uint64_t pin_bit_mask; int mode, pull_up_en, pull_down_en, intr_type; } gpio_config_t;
#define ESP_OK 0
#define ESP_ERR_INVALID_SIZE 1
#define ESP_ERR_INVALID_RESPONSE 2
#define ESP_ERR_INVALID_STATE 3
#define ESP_ERR_NO_MEM 4
#define ESP_ERR_TIMEOUT 5
#define ESP_FAIL 6
#define I2C_CLK_SRC_DEFAULT 0
#define I2C_ADDR_BIT_LEN_7 0
#define I2S_NUM_0 0
#define I2S_ROLE_SLAVE 1
#define I2S_GPIO_UNUSED -1
#define I2S_DATA_BIT_WIDTH_32BIT 32
#define I2S_SLOT_MODE_STEREO 2
#define I2S_CHANNEL_DEFAULT_CONFIG(num, role_value) \
    ((i2s_chan_config_t){.port = (num), .role = (role_value)})
#define I2S_STD_CLK_DEFAULT_CONFIG(rate) ((i2s_std_clk_config_t){.sample_rate = (rate)})
#define I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(bits, mode) \
    ((i2s_std_slot_config_t){.data_bit_width = (bits), .slot_mode = (mode), .philips = true})
#define SPI2_HOST 1
#define SPI_DMA_DISABLED 0
#define GPIO_MODE_OUTPUT 1
#define GPIO_PULLUP_DISABLE 0
#define GPIO_PULLDOWN_DISABLE 0
#define GPIO_INTR_DISABLE 0
#define portMAX_DELAY UINT32_MAX
#define pdMS_TO_TICKS(ms) (ms)
#define ESP_LOGD(tag, ...) ((void)(tag))
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
const char *esp_err_to_name(esp_err_t);
SemaphoreHandle_t xSemaphoreCreateMutex(void);
void xSemaphoreTake(SemaphoreHandle_t, uint32_t);
void xSemaphoreGive(SemaphoreHandle_t);
void vTaskDelay(uint32_t);
typedef uint32_t TickType_t;
TickType_t xTaskGetTickCount(void);
esp_err_t spi_bus_initialize(spi_host_device_t, const spi_bus_config_t *, int);
esp_err_t spi_bus_add_device(spi_host_device_t, const spi_device_interface_config_t *, spi_device_handle_t *);
esp_err_t spi_device_polling_transmit(spi_device_handle_t, spi_transaction_t *);
esp_err_t gpio_config(const gpio_config_t *);
esp_err_t gpio_set_level(int, int);
void esp_rom_delay_us(uint32_t);
esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *, i2c_master_bus_handle_t *);
esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t, const i2c_device_config_t *, i2c_master_dev_handle_t *);
esp_err_t i2c_master_transmit(i2c_master_dev_handle_t, const uint8_t *, size_t, int);
esp_err_t i2c_master_receive(i2c_master_dev_handle_t, uint8_t *, size_t, int);
esp_err_t i2s_new_channel(const i2s_chan_config_t *, i2s_chan_handle_t *, i2s_chan_handle_t *);
esp_err_t i2s_channel_init_std_mode(i2s_chan_handle_t, const i2s_std_config_t *);
esp_err_t i2s_channel_enable(i2s_chan_handle_t);
esp_err_t i2s_channel_disable(i2s_chan_handle_t);
esp_err_t i2s_channel_read(i2s_chan_handle_t, void *, size_t, size_t *, int);
esp_err_t i2s_channel_write(i2s_chan_handle_t, const void *, size_t, size_t *, int);
'''

HARNESS = r'''
#include "fake.h"
#include <string.h>
#include "voice_board.h"

static int locked, bus, tas, rx, tx, spi_dev, lock;
static bool mutex_null;
static int mutex_create_calls;
static int spi_bus_calls, spi_bus_error, spi_add_calls, spi_add_error;
static int gpio_config_calls, gpio_config_error, gpio_set_calls, gpio_level4;
static int dummy_tx, spi_tx_calls;
// Chip select (GPIO 10) is driven by the board, not the SPI driver.
static int cs_config_calls, cs_level = -1, cs_delays;
static uint8_t version_bytes[5] = {1, 0, 3, 0, 0};
static int version_first_calls, version_second_calls;
static int version_first_ignored, version_second_ignored, version_first_zero;
static bool pending_second;
static uint8_t status_in_a;
static int status_calls, status_ignored, status_fail;
static int i2c_bus_calls, i2c_bus_error, i2c_add_calls, i2c_add_error;
static uint8_t tas_read_values[256];
static uint8_t tas_last_reg;
static int i2c_tx_calls, i2c_tx_error_at;
static uint8_t i2c_log[512][2];
static size_t i2c_log_len[512];
static int i2c_log_count;
static int i2s_new_calls, i2s_new_error, i2s_mode_calls, i2s_mode_error_on;
static int tx_enable_calls, tx_enable_error, rx_enable_calls, rx_enable_error, rx_disable_calls;
static int i2s_read_calls, read_error, mic_mode;
static int write_calls, write_error;
static bool short_write;
static int32_t written_pcm[4096];
static size_t written_samples;
static int boot_waits, reset_waits;

const char *esp_err_to_name(esp_err_t err) { (void)err; return "fake"; }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { mutex_create_calls++; return mutex_null ? NULL : &lock; }
void xSemaphoreTake(SemaphoreHandle_t h, uint32_t timeout) {
    (void)timeout;
    assert(h == &lock && !locked);
    locked = 1;
}
void xSemaphoreGive(SemaphoreHandle_t h) { assert(h == &lock && locked); locked = 0; }
static TickType_t ticks;  // advanced by the dial scenario
TickType_t xTaskGetTickCount(void) { return ticks; }
void vTaskDelay(uint32_t ms) {
    assert(ms == 1 || ms == 100 || ms == 250);
    if (ms == 250) boot_waits++;
    if (ms == 100) reset_waits++;
}

esp_err_t spi_bus_initialize(spi_host_device_t host, const spi_bus_config_t *cfg, int dma) {
    spi_bus_calls++;
    assert(host == SPI2_HOST && dma == SPI_DMA_DISABLED);
    assert(cfg->mosi_io_num == 11 && cfg->miso_io_num == 13 && cfg->sclk_io_num == 12);
    assert(cfg->quadwp_io_num == -1 && cfg->quadhd_io_num == -1 && cfg->max_transfer_sz == 0);
    return spi_bus_error;
}
esp_err_t spi_bus_add_device(spi_host_device_t host, const spi_device_interface_config_t *cfg, void **handle) {
    spi_add_calls++;
    assert(host == SPI2_HOST);
    assert(cfg->clock_speed_hz == 8000000 && cfg->mode == 3);
    assert(cfg->spics_io_num == -1 && cfg->queue_size == 1);
    // CS is a GPIO, configured and idle high before the device is added.
    assert(cs_config_calls == 1 && cs_level == 1);
    *handle = &spi_dev;
    return spi_add_error;
}
esp_err_t spi_device_polling_transmit(void *handle, spi_transaction_t *trans) {
    assert(handle == &spi_dev);
    assert(cs_level == 0);  // every transaction is framed by CS low
    spi_tx_calls++;
    const uint8_t *txb = trans->tx_buffer;
    uint8_t *rxb = trans->rx_buffer;
    if (trans->length == 8) {
        // The one dummy byte at the start of init.
        dummy_tx++;
        return ESP_OK;
    }
    if (trans->length == 64 && txb[0] == 240) {
        // Version first phase: [240, 0xD8, 0x06, 0, 0, 0, 0, 0] (len + 1
        // for the read bit, as in ESPHome's transfer()).
        assert(txb[1] == 0xd8 && txb[2] == 0x06);
        version_first_calls++;
        memset(rxb, 0, 8);
        if (version_first_zero) return ESP_OK;
        if (version_first_calls <= version_first_ignored) { rxb[0] = 7; return ESP_OK; }
        rxb[0] = 2;
        pending_second = true;
        return ESP_OK;
    }
    if (trans->length == 64 && txb[0] == 0) {
        // Version second phase: all-zero 8-byte command; the reply is
        // [PAYLOAD_AVAILABLE (23), CMD_SUCCESS (0), payload...] under
        // control protocol 0x11.
        assert(pending_second);
        version_second_calls++;
        memset(rxb, 0, 8);
        if (version_second_calls <= version_second_ignored) { rxb[0] = 7; return ESP_OK; }
        pending_second = false;
        rxb[0] = 23;
        memcpy(rxb + 2, version_bytes, 5);
        return ESP_OK;
    }
    if (trans->length == 48 && txb[0] == 0) {
        // Status-register update: [0, 0, 0, 0, 0, 0]; report at rx[2..5].
        status_calls++;
        memset(rxb, 0, 6);
        if (status_fail) return ESP_OK;
        if (status_calls <= status_ignored) { rxb[0] = 7; return ESP_OK; }
        rxb[0] = 1;
        rxb[1] = 0;
        rxb[3] = status_in_a;
        return ESP_OK;
    }
    assert(false);
    return ESP_FAIL;
}
void esp_rom_delay_us(uint32_t us) {
    // CS setup and hold both fall inside the CS-low window.
    assert(us > 0 && cs_level == 0);
    cs_delays++;
}
esp_err_t gpio_config(const gpio_config_t *cfg) {
    if (cfg->pin_bit_mask == (1ULL << 10)) {
        assert(cfg->mode == GPIO_MODE_OUTPUT);
        cs_config_calls++;
        return ESP_OK;
    }
    gpio_config_calls++;
    assert(cfg->pin_bit_mask == (1ULL << 4) && cfg->mode == GPIO_MODE_OUTPUT);
    return gpio_config_error;
}
esp_err_t gpio_set_level(int gpio, int level) {
    if (gpio == 10) {
        cs_level = level;
        return ESP_OK;
    }
    assert(gpio == 4);
    gpio_set_calls++;
    gpio_level4 = level;
    return ESP_OK;
}

esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *cfg, void **handle) {
    i2c_bus_calls++;
    assert(cfg->i2c_port == 0 && cfg->sda_io_num == 5 && cfg->scl_io_num == 6);
    assert(cfg->glitch_ignore_cnt == 7 && cfg->flags.enable_internal_pullup);
    *handle = &bus;
    return i2c_bus_error;
}
esp_err_t i2c_master_bus_add_device(void *handle, const i2c_device_config_t *cfg, void **device) {
    assert(handle == &bus && cfg->dev_addr_length == I2C_ADDR_BIT_LEN_7);
    i2c_add_calls++;
    assert(cfg->device_address == 0x3f && cfg->scl_speed_hz == 400000);
    *device = &tas;
    return i2c_add_error;
}
esp_err_t i2c_master_transmit(void *handle, const uint8_t *data, size_t len, int timeout) {
    assert(handle == &tas && locked && timeout == 100 && len <= 2);
    i2c_tx_calls++;
    assert(i2c_log_count < 512);
    i2c_log_len[i2c_log_count] = len;
    if (len == 1) { tas_last_reg = data[0]; i2c_log[i2c_log_count][0] = data[0]; i2c_log[i2c_log_count][1] = 0; }
    else { i2c_log[i2c_log_count][0] = data[0]; i2c_log[i2c_log_count][1] = data[1]; }
    i2c_log_count++;
    return i2c_tx_error_at == i2c_tx_calls ? ESP_FAIL : ESP_OK;
}
esp_err_t i2c_master_receive(void *handle, uint8_t *data, size_t len, int timeout) {
    assert(handle == &tas && locked && timeout == 100 && len == 1);
    data[0] = tas_read_values[tas_last_reg];
    return ESP_OK;
}

esp_err_t i2s_new_channel(const i2s_chan_config_t *cfg, void **out, void **in) {
    i2s_new_calls++;
    assert(cfg->port == I2S_NUM_0 && cfg->role == I2S_ROLE_SLAVE);
    assert(cfg->dma_desc_num == 6 && cfg->dma_frame_num == 480 && cfg->auto_clear);
    *out = &tx;
    *in = &rx;
    return i2s_new_error;
}
esp_err_t i2s_channel_init_std_mode(void *handle, const i2s_std_config_t *cfg) {
    assert(handle == &tx || handle == &rx);
    assert(cfg->clk_cfg.sample_rate == 48000);
    assert(cfg->slot_cfg.data_bit_width == 32 && cfg->slot_cfg.slot_mode == I2S_SLOT_MODE_STEREO);
    assert(cfg->slot_cfg.philips);
    assert(cfg->gpio_cfg.mclk == 16 && cfg->gpio_cfg.bclk == 8 && cfg->gpio_cfg.ws == 7);
    assert(cfg->gpio_cfg.dout == 9 && cfg->gpio_cfg.din == 15);
    i2s_mode_calls++;
    return i2s_mode_error_on == i2s_mode_calls ? ESP_FAIL : ESP_OK;
}
esp_err_t i2s_channel_enable(void *handle) {
    if (handle == &tx) {
        tx_enable_calls++;
        return tx_enable_error;
    }
    assert(handle == &rx);
    rx_enable_calls++;
    return rx_enable_error;
}
esp_err_t i2s_channel_disable(void *handle) { assert(handle == &rx); rx_disable_calls++; return ESP_OK; }
esp_err_t i2s_channel_read(void *handle, void *out, size_t len, size_t *got, int timeout) {
    assert(handle == &rx && timeout == 500 && len <= 320 * 24 && len % 24 == 0);
    i2s_read_calls++;
    if (read_error) { *got = 0; return read_error; }
    int32_t *samples = out;
    for (size_t i = 0; i < len / 8; i++) {
        if (mic_mode == 1) {
            // Single impulse on the left slot of frame 3 (output index 1).
            samples[2 * i] = i == 3 ? INT32_C(0x40000000) : 0;
            samples[2 * i + 1] = 0;
        } else if (mic_mode == 2) {
            // Constant DC on the left slot.
            samples[2 * i] = INT32_C(0x10000000);
            samples[2 * i + 1] = 0;
        } else {
            const int32_t left[] = {INT32_C(0x10000000), INT32_C(0x40000000), INT32_C(-0x10000000), 0};
            const int32_t right[] = {INT32_C(0x20000000), INT32_C(-0x20000000), INT32_C(0x08000000), 0};
            samples[2 * i] = left[i % 4];
            samples[2 * i + 1] = right[i % 4];
        }
    }
    *got = len;
    return ESP_OK;
}
esp_err_t i2s_channel_write(void *handle, const void *pcm, size_t len, size_t *got, int timeout) {
    assert(handle == &tx && timeout == 1000);
    assert(written_samples + len / 4 <= 4096);
    memcpy(written_pcm + written_samples, pcm, len);
    written_samples += len / 4;
    write_calls++;
    *got = short_write ? len - 4 : len;
    return write_error;
}

// The TAS2780 init + deactivate sequence, as raw (len, b0, b1) transmits.
static const uint8_t EXPECTED_I2C[60][3] = {
    {2, 0x00, 0x00}, {2, 0x00, 0x00}, {2, 0x00, 0x00}, {2, 0x01, 0x01},
    {2, 0x00, 0x00}, {1, 0x05, 0x00}, {2, 0x00, 0x00}, {2, 0x00, 0x00},
    {2, 0x00, 0x00}, {2, 0x0e, 0x44}, {2, 0x00, 0x00}, {2, 0x0f, 0x40},
    {2, 0x00, 0x01}, {2, 0x19, 0x00}, {2, 0x00, 0x01}, {2, 0x17, 0xc8},
    {2, 0x00, 0x01}, {2, 0x21, 0x00}, {2, 0x00, 0x01}, {2, 0x35, 0x74},
    {2, 0x00, 0xfd}, {2, 0x0d, 0x0d}, {2, 0x00, 0xfd}, {2, 0x3e, 0x4a},
    {2, 0x00, 0xfd}, {2, 0x0d, 0x00}, {2, 0x00, 0x00}, {2, 0x00, 0x00},
    {2, 0x00, 0x00}, {1, 0x03, 0x00}, {2, 0x00, 0x00}, {2, 0x03, 0x80},
    {2, 0x00, 0x00}, {1, 0x04, 0x00}, {2, 0x00, 0x00}, {2, 0x04, 0x00},
    {2, 0x00, 0x00}, {2, 0x71, 0x03}, {2, 0x00, 0x00}, {2, 0x00, 0x00},
    {2, 0x00, 0x00}, {2, 0x3d, 0xff}, {2, 0x00, 0x00}, {2, 0x40, 0xff},
    {2, 0x00, 0x00}, {2, 0x41, 0xff}, {2, 0x00, 0x00}, {2, 0x3c, 0xff},
    {2, 0x00, 0x00}, {1, 0x5c, 0x00}, {2, 0x00, 0x00}, {2, 0x5c, 0x00},
    {2, 0x00, 0x00}, {1, 0x03, 0x00}, {2, 0x00, 0x00}, {2, 0x03, 0x10},
    {2, 0x00, 0x00}, {2, 0x0a, 0x3e}, {2, 0x00, 0x00}, {2, 0x02, 0x82},
};

static void expect_i2c_prefix(int count) {
    assert(i2c_log_count == count);
    for (int i = 0; i < count; i++) {
        assert(i2c_log_len[i] == EXPECTED_I2C[i][0]);
        assert(i2c_log[i][0] == EXPECTED_I2C[i][1]);
        assert(i2c_log[i][1] == EXPECTED_I2C[i][2]);
    }
}

static void expect_init(void) {
    assert(voice_board_init() == ESP_OK);
    assert(mutex_create_calls == 1 && spi_bus_calls == 1 && spi_add_calls == 1);
    assert(dummy_tx == 1 && gpio_config_calls == 1 && gpio_set_calls == 0);
    // CS ends released, and every transaction got its setup and hold delay.
    assert(cs_level == 1 && cs_delays == 2 * spi_tx_calls);
    assert(version_first_calls >= 1 && version_second_calls >= 1);
    assert(boot_waits == 0 && reset_waits == 0 && !pending_second && !locked);
    assert(i2c_bus_calls == 1 && i2c_add_calls == 1);
    expect_i2c_prefix(60);
    assert(i2s_new_calls == 1 && i2s_mode_calls == 2);
    assert(tx_enable_calls == 1 && rx_enable_calls == 0 && rx_disable_calls == 0);
    assert(!voice_board_muted() && !voice_board_echo_cancelled() && voice_board_dial_steps() == 0);
}

static void expect_failed_safe(void) {
    int spi_before = spi_tx_calls;
    int i2c_before = i2c_log_count;
    int writes_before = write_calls;
    int16_t pcm[4] = {42, 42, 42, 42};
    int32_t playback[6] = {0};
    int peak = -1;
    assert(voice_board_mic_start() == ESP_ERR_INVALID_STATE);
    assert(voice_board_mic_read(pcm, 4, &peak) == 0 && peak == 0);
    voice_board_mic_stop();
    assert(voice_board_speaker_write(playback, 3) == ESP_ERR_INVALID_STATE);
    voice_board_amp(true);
    voice_board_amp(false);
    voice_board_set_volume(50);
    assert(voice_board_muted());
    assert(!voice_board_echo_cancelled() && voice_board_dial_steps() == 0);
    assert(spi_tx_calls == spi_before && i2c_log_count == i2c_before);
    assert(write_calls == writes_before && !locked);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    tas_read_values[0x05] = 0x41;
    const char *scenario = argv[1];
    if (!strcmp(scenario, "init")) {
        expect_init();
    } else if (!strcmp(scenario, "newer")) {
        version_bytes[1] = 0;
        version_bytes[2] = 4;
        expect_init();
    } else if (!strcmp(scenario, "wrong_major")) {
        version_bytes[0] = 2;
        expect_init();
    } else if (!strcmp(scenario, "retry")) {
        version_first_ignored = 1;
        expect_init();
        assert(version_first_calls == 2 && version_second_calls == 1);
    } else if (!strcmp(scenario, "retry_second")) {
        version_second_ignored = 1;
        expect_init();
        assert(version_first_calls == 1 && version_second_calls == 2);
    } else if (!strcmp(scenario, "ignored_exhausted")) {
        version_first_ignored = 1000;
        assert(voice_board_init() == ESP_ERR_TIMEOUT);
        assert(version_first_calls == 104 && version_second_calls == 0);
        assert(boot_waits == 24 && reset_waits == 2 && gpio_set_calls == 2 && gpio_level4 == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "all_zero")) {
        version_first_zero = 1;
        assert(voice_board_init() == ESP_ERR_TIMEOUT);
        assert(version_first_calls == 26 && version_second_calls == 0);
        assert(boot_waits == 24 && reset_waits == 2);
        expect_failed_safe();
    } else if (!strcmp(scenario, "zero_version")) {
        memset(version_bytes, 0, 5);
        assert(voice_board_init() == ESP_ERR_TIMEOUT);
        assert(version_first_calls == 26 && version_second_calls == 26);
        assert(boot_waits == 24 && reset_waits == 2);
        expect_failed_safe();
    } else if (!strcmp(scenario, "spi_bus_failure")) {
        spi_bus_error = ESP_FAIL;
        assert(voice_board_init() == ESP_FAIL && spi_add_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "spi_add_failure")) {
        spi_add_error = ESP_FAIL;
        assert(voice_board_init() == ESP_FAIL && dummy_tx == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "mutex_failure")) {
        mutex_null = true;
        assert(voice_board_init() == ESP_ERR_NO_MEM && spi_bus_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "gpio_failure")) {
        gpio_config_error = ESP_FAIL;
        assert(voice_board_init() == ESP_FAIL && i2c_bus_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "i2c_bus_failure")) {
        i2c_bus_error = ESP_FAIL;
        assert(voice_board_init() == ESP_FAIL && i2c_add_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "i2c_add_failure")) {
        i2c_add_error = ESP_FAIL;
        assert(voice_board_init() == ESP_FAIL && i2c_log_count == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "i2s_new_failure")) {
        i2s_new_error = ESP_FAIL;
        assert(voice_board_init() == ESP_FAIL && i2s_mode_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "i2s_mode_failure")) {
        i2s_mode_error_on = 2;
        assert(voice_board_init() == ESP_FAIL && tx_enable_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "i2s_enable_failure")) {
        tx_enable_error = ESP_FAIL;
        assert(voice_board_init() == ESP_FAIL && rx_enable_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "amp_missing")) {
        tas_read_values[0x05] = 0x00;
        assert(voice_board_init() == ESP_OK);
        expect_i2c_prefix(6);  // init stops at the chip check; no deactivate
        int log_before = i2c_log_count;
        voice_board_amp(true);
        voice_board_amp(false);
        voice_board_set_volume(50);
        assert(i2c_log_count == log_before);
        assert(i2s_new_calls == 1 && tx_enable_calls == 1);
    } else if (!strcmp(scenario, "amp")) {
        expect_init();
        voice_board_amp(true);
        voice_board_amp(false);
        assert(i2c_log_count == 66);
        assert(i2c_log[60][0] == 0x00 && i2c_log[60][1] == 0x00);
        assert(i2c_log[61][0] == 0x5c && i2c_log[61][1] == 0x1d);
        assert(i2c_log[62][0] == 0x00 && i2c_log[62][1] == 0x00);
        assert(i2c_log[63][0] == 0x02 && i2c_log[63][1] == 0x80);
        assert(i2c_log[64][0] == 0x00 && i2c_log[64][1] == 0x00);
        assert(i2c_log[65][0] == 0x02 && i2c_log[65][1] == 0x82);
        assert(!locked);
    } else if (!strcmp(scenario, "volume")) {
        expect_init();
        voice_board_set_volume(0);
        voice_board_set_volume(50);
        voice_board_set_volume(100);
        voice_board_set_volume(-10);
        voice_board_set_volume(110);
        assert(i2c_log_count == 70);
        assert(i2c_log[61][0] == 0x1a && i2c_log[61][1] == 0xc9);
        assert(i2c_log[63][0] == 0x1a && i2c_log[63][1] == 0x23);
        assert(i2c_log[65][0] == 0x1a && i2c_log[65][1] == 0x00);
        assert(i2c_log[67][0] == 0x1a && i2c_log[67][1] == 0xc9);
        assert(i2c_log[69][0] == 0x1a && i2c_log[69][1] == 0x00);
        assert(!locked);
    } else if (!strcmp(scenario, "mute")) {
        expect_init();
        status_in_a = 0;
        assert(!voice_board_muted());
        status_in_a = 1 << 3;
        assert(voice_board_muted());
        status_in_a = 0;
        assert(!voice_board_muted());
        status_fail = 1;
        assert(voice_board_muted());  // fail closed
        assert(!locked);
    } else if (!strcmp(scenario, "dial")) {
        expect_init();
        // expect_init polled with both held (status_in_a 0): release first.
        status_in_a = 0xff;  // nothing pressed (Vol+/- inverted)
        for (int i = 0; i < 5; i++) assert(voice_board_dial_steps() == 0);
        status_in_a = 0xfe;  // Vol+ pressed
        assert(voice_board_dial_steps() == 1);
        assert(voice_board_dial_steps() == 0);  // held: no repeat
        status_in_a = 0xff;  // bounces open for one poll mid-press
        assert(voice_board_dial_steps() == 0);
        status_in_a = 0xfe;
        assert(voice_board_dial_steps() == 0);  // bounce: not a new press
        status_in_a = 0xff;  // a real release: five polls
        for (int i = 0; i < 4; i++) assert(voice_board_dial_steps() == 0);
        status_in_a = 0xfe;
        assert(voice_board_dial_steps() == 0);  // four polls: still too soon
        status_in_a = 0xff;
        for (int i = 0; i < 5; i++) assert(voice_board_dial_steps() == 0);
        status_in_a = 0xfe;
        assert(voice_board_dial_steps() == 1);
        status_in_a = 0xfb;  // Vol- pressed (released all along)
        assert(voice_board_dial_steps() == -1);
        status_in_a = 0xff;  // release both, so both are fresh next
        for (int i = 0; i < 5; i++) assert(voice_board_dial_steps() == 0);
        status_in_a = 0xfa;  // both pressed
        assert(voice_board_dial_steps() == 0);
        // Hold-repeat: one more step per 500 ms held, bounces included.
        status_in_a = 0xff;
        for (int i = 0; i < 5; i++) assert(voice_board_dial_steps() == 0);
        status_in_a = 0xfb;  // Vol- pressed and held
        assert(voice_board_dial_steps() == -1);
        ticks += 499;
        assert(voice_board_dial_steps() == 0);
        ticks += 1;
        assert(voice_board_dial_steps() == -1);
        assert(voice_board_dial_steps() == 0);
        status_in_a = 0xff;  // bounce open mid-hold: the hold goes on
        assert(voice_board_dial_steps() == 0);
        status_in_a = 0xfb;
        ticks += 500;
        assert(voice_board_dial_steps() == -1);
        ticks += 1700;       // a late poll steps once, no catch-up burst
        assert(voice_board_dial_steps() == -1);
        assert(voice_board_dial_steps() == 0);
        status_in_a = 0xff;  // release: the next press is fresh at once
        for (int i = 0; i < 5; i++) assert(voice_board_dial_steps() == 0);
        status_in_a = 0xfb;
        assert(voice_board_dial_steps() == -1);
        assert(!locked);
    } else if (!strcmp(scenario, "capture")) {
        expect_init();
        int16_t pcm[324];
        for (int i = 0; i < 324; i++) pcm[i] = 42;
        int peak;
        assert(voice_board_mic_read(pcm, 4, &peak) == 0 && peak == 0 && i2s_read_calls == 0);
        assert(voice_board_mic_start() == ESP_OK);
        assert(voice_board_mic_start() == ESP_OK && rx_enable_calls == 1);
        assert(voice_board_mic_read(pcm, 324, &peak) == 320 && peak == 16369);
        assert(pcm[0] == 4092);
        for (int i = 320; i < 324; i++) assert(pcm[i] == 42);
        voice_board_mic_stop();
        voice_board_mic_stop();
        assert(rx_disable_calls == 1);
        assert(voice_board_mic_read(pcm, 4, &peak) == 0 && peak == 0);
    } else if (!strcmp(scenario, "capture_right")) {
        // Only run on the right-slot binary: the right slot reads 8192.
        expect_init();
        int16_t pcm[4];
        int peak;
        assert(voice_board_mic_start() == ESP_OK);
        assert(voice_board_mic_read(pcm, 4, &peak) == 4 && peak == 8193);
        assert(pcm[0] == 8184);
    } else if (!strcmp(scenario, "decimate")) {
        mic_mode = 1;
        expect_init();
        int16_t pcm[4];
        int peak;
        assert(voice_board_mic_start() == ESP_OK);
        assert(voice_board_mic_read(pcm, 4, &peak) == 4 && peak == 16368);
        assert(pcm[0] == 0 && pcm[1] == 16368);
    } else if (!strcmp(scenario, "dc_offset")) {
        mic_mode = 2;
        expect_init();
        int16_t pcm[320];
        int peak;
        assert(voice_board_mic_start() == ESP_OK);
        assert(voice_board_mic_read(pcm, 320, &peak) == 320 && peak == 4092);
        for (int i = 0; i < 19; i++) {
            assert(voice_board_mic_read(pcm, 320, &peak) == 320);
        }
        assert(peak < 100);
    } else if (!strcmp(scenario, "capture_muted")) {
        expect_init();
        assert(voice_board_mic_start() == ESP_OK);
        int16_t pcm[4] = {42, 42, 42, 42};
        int peak = -1;
        int reads_before = i2s_read_calls;
        status_in_a = 1 << 3;
        assert(voice_board_mic_read(pcm, 4, &peak) == 0 && peak == 0 && pcm[0] == 42);
        assert(i2s_read_calls == reads_before + 1);  // DMA still drained
        status_in_a = 0;
        status_fail = 1;
        assert(voice_board_mic_read(pcm, 4, &peak) == 0 && peak == 0 && pcm[0] == 42);
    } else if (!strcmp(scenario, "capture_error")) {
        expect_init();
        assert(voice_board_mic_start() == ESP_OK);
        int16_t pcm[4];
        int peak = -1;
        read_error = ESP_FAIL;
        assert(voice_board_mic_read(pcm, 4, &peak) == 0 && peak == 0);
    } else if (!strcmp(scenario, "speaker")) {
        expect_init();
        int32_t pcm[960 * 2];
        for (int i = 0; i < 960; i++) { pcm[2 * i] = INT32_MAX; pcm[2 * i + 1] = INT32_MIN; }
        assert(voice_board_speaker_write(pcm, 960) == ESP_OK);
        assert(write_calls == 1 && written_samples == 1920);
        for (int i = 0; i < 960; i++) {
            assert(written_pcm[2 * i] == INT32_MAX && written_pcm[2 * i + 1] == INT32_MIN);
        }
        assert(voice_board_speaker_write(pcm, 0) == ESP_OK);
        short_write = true;
        assert(voice_board_speaker_write(pcm, 3) == ESP_ERR_TIMEOUT);
        short_write = false;
        write_error = ESP_ERR_INVALID_STATE;
        assert(voice_board_speaker_write(pcm, 3) == ESP_ERR_INVALID_STATE);
        assert(!locked);
    } else {
        assert(false);
    }
    assert(!locked);
    return 0;
}
'''

SCENARIOS = (
    "init",
    "newer",
    "wrong_major",
    "retry",
    "retry_second",
    "ignored_exhausted",
    "all_zero",
    "zero_version",
    "spi_bus_failure",
    "spi_add_failure",
    "mutex_failure",
    "gpio_failure",
    "i2c_bus_failure",
    "i2c_add_failure",
    "i2s_new_failure",
    "i2s_mode_failure",
    "i2s_enable_failure",
    "amp_missing",
    "amp",
    "volume",
    "mute",
    "dial",
    "capture",
    "decimate",
    "dc_offset",
    "capture_muted",
    "capture_error",
    "speaker",
)


class Satellite1AudioTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        tmp = Path(cls.temp.name)
        (tmp / "fake.h").write_text(FAKE)
        for name in (
            "esp_err.h",
            "esp_log.h",
            "esp_rom_sys.h",
            "driver/gpio.h",
            "driver/i2c_master.h",
            "driver/i2s_std.h",
            "driver/spi_master.h",
            "freertos/FreeRTOS.h",
            "freertos/semphr.h",
            "freertos/task.h",
        ):
            path = tmp / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('#include "fake.h"\n')
        (tmp / "test.c").write_text(HARNESS)
        cls.tmp = tmp
        cls.executable = tmp / "test-satellite1"
        cls.executable_right = tmp / "test-satellite1-right"
        for exe, slot in ((cls.executable, "0"), (cls.executable_right, "1")):
            result = subprocess.run(
                shlex.split(os.environ.get("CC", "cc"))
                + [
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-DCONFIG_HOMEHUB_VOICE_BOARD_SATELLITE1=1",
                    f"-DCONFIG_SATELLITE1_MIC_SLOT_RIGHT={slot}",
                    "-I",
                    str(tmp),
                    "-I",
                    str(ROOT / "main"),
                    str(ROOT / "main" / "voice_board_satellite1.c"),
                    str(tmp / "test.c"),
                    "-o",
                    str(exe),
                ],
                capture_output=True,
                text=True,
            )
            if result.returncode:
                raise RuntimeError(result.stdout + result.stderr)

    def run_scenario(self, scenario, right=False):
        exe = self.executable_right if right else self.executable
        result = subprocess.run(
            [str(exe), scenario],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(result.returncode, 0, f"Satellite1/{scenario}\n{result.stdout}{result.stderr}")

    def test_initialization_version_retry_and_pcm_behavior(self):
        for scenario in SCENARIOS:
            with self.subTest(scenario=scenario):
                self.run_scenario(scenario)

    def test_right_slot_capture(self):
        self.run_scenario("capture_right", right=True)

    def test_compile_time_profile_guard(self):
        result = subprocess.run(
            shlex.split(os.environ.get("CC", "cc"))
            + ["-std=c11", "-Wall", "-Wextra", "-Werror"]
            + [
                "-I",
                str(self.tmp),
                "-I",
                str(ROOT / "main"),
                "-c",
                str(ROOT / "main" / "voice_board_satellite1.c"),
                "-o",
                str(self.tmp / "guard.o"),
            ],
            capture_output=True,
            text=True,
        )
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("requires CONFIG_HOMEHUB_VOICE_BOARD_SATELLITE1", result.stderr)


if __name__ == "__main__":
    unittest.main()
