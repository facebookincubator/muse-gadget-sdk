# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Compile and exercise the Satellite1 audio board against a fake XMOS and TAS2780."""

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
typedef void *spi_device_handle_t;
typedef void *i2c_master_bus_handle_t;
typedef void *i2c_master_dev_handle_t;
typedef void *i2s_chan_handle_t;
typedef struct { uint64_t pin_bit_mask; int mode, pull_up_en, pull_down_en, intr_type; } gpio_config_t;
typedef struct {
    int mosi_io_num, miso_io_num, sclk_io_num, quadwp_io_num, quadhd_io_num, max_transfer_sz;
} spi_bus_config_t;
typedef struct { int mode, clock_speed_hz, spics_io_num, queue_size; } spi_device_interface_config_t;
typedef struct { size_t length; const void *tx_buffer; void *rx_buffer; } spi_transaction_t;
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
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_TIMEOUT 0x107
#define ESP_ERR_INVALID_RESPONSE 0x108
#define GPIO_MODE_OUTPUT 2
#define GPIO_PULLUP_DISABLE 0
#define GPIO_PULLDOWN_DISABLE 0
#define GPIO_INTR_DISABLE 0
#define SPI2_HOST 1
#define SPI_DMA_DISABLED 0
#define I2C_CLK_SRC_DEFAULT 0
#define I2C_ADDR_BIT_LEN_7 0
#define I2S_NUM_0 0
#define I2S_ROLE_MASTER 1
#define I2S_ROLE_SLAVE 2
#define I2S_GPIO_UNUSED -1
#define I2S_DATA_BIT_WIDTH_32BIT 32
#define I2S_SLOT_MODE_STEREO 2
#define I2S_CHANNEL_DEFAULT_CONFIG(num, role_value) \
    ((i2s_chan_config_t){.port = (num), .role = (role_value)})
#define I2S_STD_CLK_DEFAULT_CONFIG(rate) ((i2s_std_clk_config_t){.sample_rate = (rate)})
#define I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(bits, mode) \
    ((i2s_std_slot_config_t){.data_bit_width = (bits), .slot_mode = (mode), .philips = true})
#define portMAX_DELAY UINT32_MAX
#define pdMS_TO_TICKS(ms) (ms)
void fake_log(char level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define ESP_LOGI(tag, ...) ((void)(tag), fake_log('I', __VA_ARGS__))
#define ESP_LOGW(tag, ...) ((void)(tag), fake_log('W', __VA_ARGS__))
#define ESP_LOGE(tag, ...) ((void)(tag), fake_log('E', __VA_ARGS__))
const char *esp_err_to_name(esp_err_t);
SemaphoreHandle_t xSemaphoreCreateMutex(void);
void xSemaphoreTake(SemaphoreHandle_t, uint32_t);
void xSemaphoreGive(SemaphoreHandle_t);
void vTaskDelay(uint32_t);
void esp_rom_delay_us(uint32_t);
int64_t esp_timer_get_time(void);
esp_err_t gpio_config(const gpio_config_t *);
esp_err_t gpio_set_level(int, uint32_t);
esp_err_t spi_bus_initialize(int, const spi_bus_config_t *, int);
esp_err_t spi_bus_add_device(int, const spi_device_interface_config_t *, spi_device_handle_t *);
esp_err_t spi_device_polling_transmit(spi_device_handle_t, spi_transaction_t *);
esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *, i2c_master_bus_handle_t *);
esp_err_t i2c_master_probe(i2c_master_bus_handle_t, uint16_t, int);
esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t, const i2c_device_config_t *, i2c_master_dev_handle_t *);
esp_err_t i2c_master_transmit(i2c_master_dev_handle_t, const uint8_t *, size_t, int);
esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t, const uint8_t *, size_t, uint8_t *, size_t, int);
esp_err_t i2s_new_channel(const i2s_chan_config_t *, i2s_chan_handle_t *, i2s_chan_handle_t *);
esp_err_t i2s_channel_init_std_mode(i2s_chan_handle_t, const i2s_std_config_t *);
esp_err_t i2s_channel_enable(i2s_chan_handle_t);
esp_err_t i2s_channel_disable(i2s_chan_handle_t);
esp_err_t i2s_channel_read(i2s_chan_handle_t, void *, size_t, size_t *, int);
esp_err_t i2s_channel_write(i2s_chan_handle_t, const void *, size_t, size_t *, int);
'''

HARNESS = r'''
#include "fake.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "voice_board.h"

#if CONFIG_SATELLITE1_MIC_SLOT_RIGHT
#define RIGHT_SLOT 1
#else
#define RIGHT_SLOT 0
#endif

#define PIN_RST 4
#define PIN_CS 10
#define PORT_IDLE 0x7F   /* buttons released (bits 4, 6 high), unmuted (bit 7 low) */
#define PORT_UP 0x10
#define PORT_DOWN 0x40
#define PORT_MUTE 0x80

static char logs[32768];
static size_t log_len;
void fake_log(char level, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_len += (size_t)snprintf(logs + log_len, sizeof(logs) - log_len, "%c:", level);
    log_len += (size_t)vsnprintf(logs + log_len, sizeof(logs) - log_len, fmt, ap);
    log_len += (size_t)snprintf(logs + log_len, sizeof(logs) - log_len, "\n");
    va_end(ap);
    assert(log_len < sizeof(logs) - 256);
}
static bool logged(const char *text) { return strstr(logs, text) != NULL; }

/* ---- FreeRTOS / timing ---- */
static int lock, locked, lock_epoch, mutex_calls;
static int poll_waits, locked_waits, turn_on_waits;
static uint64_t delay_total_us;
static int64_t now_us;
const char *esp_err_to_name(esp_err_t err) { (void)err; return "fake"; }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { mutex_calls++; return &lock; }
void xSemaphoreTake(SemaphoreHandle_t h, uint32_t t) { (void)t; assert(h == &lock && !locked); locked = 1; lock_epoch++; }
void xSemaphoreGive(SemaphoreHandle_t h) { assert(h == &lock && locked); locked = 0; }
void vTaskDelay(uint32_t ms) {
    if (locked) locked_waits++;
    else if (ms == 50) poll_waits++;
    else turn_on_waits++;
}
int64_t esp_timer_get_time(void) { return now_us; }

/* ---- GPIO: reset and chip select ---- */
static int rst_level = -1, cs_level = -1, gpio_config_calls, resets;
static uint32_t rst_high_us, cs_setup_us, cs_after_us;
static int cs_transfers;
void esp_rom_delay_us(uint32_t us) {
    delay_total_us += us;
    if (rst_level == 1) rst_high_us += us;
    if (cs_level == 0) {
        if (cs_transfers) cs_after_us += us;
        else cs_setup_us += us;
    }
}
esp_err_t gpio_config(const gpio_config_t *cfg) {
    gpio_config_calls++;
    /* Only the reset and CS lines: never MCLK (16), GPIO40, the ring (21) or BOOT (0). */
    assert(cfg->pin_bit_mask == ((1ULL << PIN_RST) | (1ULL << PIN_CS)));
    assert(cfg->mode == GPIO_MODE_OUTPUT);
    assert(rst_level == 0 && cs_level == 1);   /* levels set before the pins drive */
    return ESP_OK;
}
static void xmos_reset_released(void);
esp_err_t gpio_set_level(int pin, uint32_t level) {
    if (pin == PIN_RST) {
        if (level) {
            assert(locked && cs_level == 1);
            rst_high_us = 0;
        } else if (rst_level == 1) {
            assert(locked && rst_high_us >= 5);
            resets++;
            xmos_reset_released();
        }
        rst_level = (int)level;
    } else {
        assert(pin == PIN_CS);
        if (!level) {
            assert(cs_level == 1 && locked);
            cs_setup_us = cs_after_us = 0;
            cs_transfers = 0;
        } else if (cs_level == 0) {
            assert(cs_transfers == 1 && cs_after_us >= 2);
        }
        cs_level = (int)level;
    }
    return ESP_OK;
}

/* ---- Fake XMOS on SPI ----
 * Frames as the v1.1.0-beta.2 firmware stages them. Any request other than
 * GETVERSION (READ_PORT on 211 in particular) wedges it: code 7 on every
 * transfer until reset, as on hardware. */
static int spi, spi_bus_calls;
static int transfers, version_reqs, forbidden_reqs, nops;
static int silent_transfers;        /* the first N transfers see no XMOS (0x00) */
static bool silent_until_reset, silent_forever;
static bool wedged;                 /* code 7 on everything until reset */
static bool wedge_after_reset;      /* ...and wedged again after a reset */
static int not_ready_nops;          /* the ready flag reads 0 until N NOPs have run */
static bool not_ready_now;
static int busy_left;               /* the next N transfers are dropped (code 7) */
static int busy_before_request;     /* the next N request transfers are dropped */
static int busy_after_request;      /* after the next accepted request, N transfers are dropped */
static int version_status_left;     /* next N version requests end in a status frame (ret 2) */
static uint8_t port = PORT_IDLE;    /* raw port 8D */
static uint8_t version[5] = {1, 1, 0, 2, 2};
static uint8_t staged[8];
static int staged_kind;             /* 0 status, 1 version payload */
static int pending_epoch;
static bool version_delivered;
static uint8_t mosi_log[16][8];
static int mosi_count;

static void stage_status(uint8_t ret) {
    memset(staged, 0, 8);
    staged_kind = 0;
    staged[0] = 1;
    staged[1] = ret;
    staged[2] = !not_ready_now && nops >= not_ready_nops;
    staged[3] = (uint8_t)((port & 0xF0) >> 4);
}
static void xmos_reset_released(void) {
    silent_until_reset = false;
    wedged = wedge_after_reset;
    pending_epoch = 0;
    stage_status(0);
}
static bool xmos_silent(void) {
    return silent_forever || silent_until_reset || transfers <= silent_transfers;
}
esp_err_t spi_bus_initialize(int host, const spi_bus_config_t *cfg, int dma) {
    (void)dma;
    spi_bus_calls++;
    assert(host == SPI2_HOST);
    assert(cfg->sclk_io_num == 12 && cfg->mosi_io_num == 11 && cfg->miso_io_num == 13);
    assert(cfg->max_transfer_sz >= 8);
    return ESP_OK;
}
esp_err_t spi_bus_add_device(int host, const spi_device_interface_config_t *cfg, spi_device_handle_t *dev) {
    assert(host == SPI2_HOST && cfg->mode == 3);
    assert(cfg->clock_speed_hz > 0 && cfg->clock_speed_hz <= 8000000);
    assert(cfg->spics_io_num == -1);   /* CS is a plain GPIO */
    *dev = &spi;
    return ESP_OK;
}
static void busy(uint8_t *rx) { memset(rx, 0, 8); rx[0] = 7; }
esp_err_t spi_device_polling_transmit(spi_device_handle_t dev, spi_transaction_t *t) {
    assert(dev == &spi && locked);
    assert(rst_level == 0);   /* never while the bus is routed to the XMOS boot flash */
    assert(cs_level == 0 && cs_transfers == 0 && cs_setup_us >= 10);
    assert(t->length == 64 && t->tx_buffer && t->rx_buffer);
    cs_transfers = 1;
    cs_after_us = 0;
    transfers++;
    const uint8_t *tx = t->tx_buffer;
    uint8_t *rx = t->rx_buffer;
    if (mosi_count < 16) memcpy(mosi_log[mosi_count++], tx, 8);
    for (int i = 3; i < 8; i++) assert(tx[i] == 0);
    bool nop = !tx[0] && !tx[1] && !tx[2];
    if (xmos_silent()) { memset(rx, 0, 8); return ESP_OK; }
    /* A dropped transfer has no effect at all. */
    if (wedged) { busy(rx); return ESP_OK; }
    if (busy_left > 0) { busy_left--; busy(rx); return ESP_OK; }
    if (!nop && busy_before_request > 0) { busy_before_request--; busy(rx); return ESP_OK; }
    memcpy(rx, staged, 8);
    if (nop) {
        nops++;
        if (pending_epoch) { assert(pending_epoch == lock_epoch); pending_epoch = 0; }
        if (staged_kind == 1) version_delivered = true;
        stage_status(0);
        return ESP_OK;
    }
    pending_epoch = lock_epoch;
    if (tx[0] == 0xF0 && tx[1] == 0xD8 && tx[2] == 6) {
        version_reqs++;
        if (version_status_left > 0) { version_status_left--; stage_status(2); }
        else { memset(staged, 0, 8); staged[0] = 23; memcpy(staged + 2, version, 5); staged_kind = 1; }
    } else {
        forbidden_reqs++;   /* READ_PORT on 211, a write, DFU, LED...: never */
        wedged = true;
        return ESP_OK;
    }
    if (busy_after_request) { busy_left = busy_after_request; busy_after_request = 0; }
    return ESP_OK;
}

/* ---- Fake TAS2780 on I2C ---- */
static int bus, amp;
static bool amp_absent;
static int bus_error;
static int amp_writes, amp_write_error_at;
static uint8_t amp_reg[512], amp_val[512];
static uint64_t amp_delay_at[512];
static uint8_t amp_page;
static uint8_t page0[128];
static int amp_reads;
esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *cfg, i2c_master_bus_handle_t *h) {
    assert(cfg->sda_io_num == 5 && cfg->scl_io_num == 6);
    *h = &bus;
    return bus_error;
}
esp_err_t i2c_master_probe(i2c_master_bus_handle_t h, uint16_t addr, int timeout) {
    (void)timeout;
    assert(h == &bus && addr == 0x3F);
    return amp_absent ? ESP_ERR_NOT_FOUND : ESP_OK;
}
esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t h, const i2c_device_config_t *cfg, i2c_master_dev_handle_t *dev) {
    assert(h == &bus && cfg->device_address == 0x3F && cfg->dev_addr_length == I2C_ADDR_BIT_LEN_7);
    assert(cfg->scl_speed_hz <= 400000);
    *dev = &amp;
    return ESP_OK;
}
esp_err_t i2c_master_transmit(i2c_master_dev_handle_t dev, const uint8_t *data, size_t len, int timeout) {
    (void)timeout;
    /* Only after the XMOS has answered, so its I2S clocks are running. */
    assert(dev == &amp && locked && len == 2 && version_delivered && amp_writes < 512);
    amp_reg[amp_writes] = data[0];
    amp_val[amp_writes] = data[1];
    amp_delay_at[amp_writes] = delay_total_us;
    amp_writes++;
    if (amp_write_error_at == amp_writes) return ESP_FAIL;
    if (data[0] == 0) amp_page = data[1];
    else if (amp_page == 0) {
        page0[data[0]] = data[1];
        if (data[0] == 0x5C && (data[1] & 0x04)) {
            static const uint8_t latches[] = {0x49, 0x4A, 0x4B, 0x4F, 0x50, 0x51};
            for (size_t i = 0; i < sizeof(latches); i++) page0[latches[i]] = 0;
        }
    }
    return ESP_OK;
}
esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t dev, const uint8_t *w, size_t wl,
                                      uint8_t *r, size_t rl, int timeout) {
    (void)timeout;
    assert(dev == &amp && locked && wl == 1 && rl == 1 && amp_page == 0);
    amp_reads++;
    *r = page0[w[0]];
    return ESP_OK;
}

/* ---- Fake I2S ---- */
static int rx, tx;
static int i2s_new_calls, i2s_mode_calls, tx_enable_calls, rx_enable_calls, rx_disable_calls;
static int i2s_new_error, i2s_read_calls, read_error, write_calls, write_error;
static bool short_write, mute_during_read;
static const void *written_buf;
static size_t written_len;
esp_err_t i2s_new_channel(const i2s_chan_config_t *cfg, i2s_chan_handle_t *out, i2s_chan_handle_t *in) {
    i2s_new_calls++;
    assert(cfg->port == I2S_NUM_0 && cfg->role == I2S_ROLE_SLAVE);   /* the XMOS is clock master */
    *out = &tx;
    *in = &rx;
    return i2s_new_error;
}
esp_err_t i2s_channel_init_std_mode(i2s_chan_handle_t h, const i2s_std_config_t *cfg) {
    assert(h == &tx || h == &rx);
    assert(cfg->clk_cfg.sample_rate == 48000);
    assert(cfg->slot_cfg.data_bit_width == 32 && cfg->slot_cfg.slot_mode == I2S_SLOT_MODE_STEREO);
    assert(cfg->slot_cfg.philips);
    assert(cfg->gpio_cfg.mclk == I2S_GPIO_UNUSED);
    assert(cfg->gpio_cfg.bclk == 8 && cfg->gpio_cfg.ws == 7);
    assert(cfg->gpio_cfg.dout == 9 && cfg->gpio_cfg.din == 15);
    i2s_mode_calls++;
    return ESP_OK;
}
esp_err_t i2s_channel_enable(i2s_chan_handle_t h) {
    if (h == &tx) { tx_enable_calls++; return ESP_OK; }
    assert(h == &rx);
    rx_enable_calls++;
    return ESP_OK;
}
esp_err_t i2s_channel_disable(i2s_chan_handle_t h) { assert(h == &rx); rx_disable_calls++; return ESP_OK; }
/* 16 kHz groups, each spread over three 48 kHz frames. Group 4 isn't a clean
 * repeat, to show the three are averaged. */
static const int32_t LEFT[5][3] = {
    {0x11110000, 0x11110000, 0x11110000}, {INT32_MIN, INT32_MIN, INT32_MIN},
    {0x0001ffff, 0x0001ffff, 0x0001ffff}, {-1, -1, -1}, {0x00030000, 0x00060000, 0x00090000},
};
static const int32_t RIGHT[5][3] = {
    {0x7fff1234, 0x7fff1234, 0x7fff1234}, {0x00020000, 0x00020000, 0x00020000},
    {0, 0, 0}, {-65536, -65536, -65536}, {0x00040000, 0x00050000, 0x00060000},
};
esp_err_t i2s_channel_read(i2s_chan_handle_t h, void *out, size_t len, size_t *got, int timeout) {
    (void)timeout;
    assert(h == &rx && len % 24 == 0 && len <= 320 * 24);
    i2s_read_calls++;
    if (mute_during_read) port |= PORT_MUTE;
    if (read_error) { *got = 0; return read_error; }
    int32_t *s = out;
    for (size_t f = 0; f < len / 8; f++) {
        s[2 * f] = LEFT[(f / 3) % 5][f % 3];
        s[2 * f + 1] = RIGHT[(f / 3) % 5][f % 3];
    }
    *got = len;
    return ESP_OK;
}
esp_err_t i2s_channel_write(i2s_chan_handle_t h, const void *pcm, size_t len, size_t *got, int timeout) {
    (void)timeout;
    assert(h == &tx);
    write_calls++;
    written_buf = pcm;
    written_len = len;
    *got = short_write ? len - 4 : len;
    return write_error;
}

/* ---- Expectations ---- */
static const uint8_t AMP_EXPECTED[][2] = {
    /* datasheet 10.1 pre-reset */
    {0x00, 0x01}, {0x37, 0x3A}, {0x00, 0xFD}, {0x0D, 0x0D}, {0x06, 0xC1},
    {0x00, 0x01}, {0x19, 0xC0}, {0x00, 0xFD}, {0x0D, 0x0D}, {0x06, 0xD5},
    {0x00, 0x00}, {0x7F, 0x00}, {0x01, 0x01},
    /* post-reset */
    {0x00, 0x01}, {0x37, 0x3A}, {0x00, 0xFD}, {0x0D, 0x0D}, {0x06, 0xC1}, {0x06, 0xD5},
    /* datasheet 10.2 PWR_MODE0 */
    {0x00, 0x01}, {0x21, 0x00}, {0x17, 0xC8}, {0x19, 0x00}, {0x35, 0x74},
    {0x00, 0xFD}, {0x0D, 0x0D}, {0x3E, 0x4A}, {0x0D, 0x00}, {0x00, 0x00},
    /* board configuration, shut down */
    {0x02, 0x9A}, {0x03, 0x80}, {0x71, 0x03}, {0x0A, 0x3E}, {0x0E, 0x02}, {0x0F, 0x00},
    {0x1A, 0x24}, {0x5C, 0x1D},
};
#define AMP_INIT_WRITES ((int)(sizeof(AMP_EXPECTED) / sizeof(AMP_EXPECTED[0])))

static void expect_amp_init(void) {
    assert(amp_writes == AMP_INIT_WRITES);
    for (int i = 0; i < AMP_INIT_WRITES; i++) {
        assert(amp_reg[i] == AMP_EXPECTED[i][0] && amp_val[i] == AMP_EXPECTED[i][1]);
    }
    /* At least 1 ms between the software reset and the next command. */
    assert(amp_delay_at[13] - amp_delay_at[12] >= 1000);
    /* Starts in software shutdown at 60% (-18 dB). */
    assert(page0[0x02] == 0x9A && page0[0x1A] == 0x24 && amp_page == 0);
}

static void expect_init(void) {
    assert(voice_board_init() == ESP_OK);
    assert(mutex_calls == 1 && gpio_config_calls == 1 && spi_bus_calls == 1);
    assert(rst_level == 0 && cs_level == 1 && !locked);
    assert(version_delivered);
    assert(i2s_new_calls == 1 && i2s_mode_calls == 2 && tx_enable_calls == 1 && rx_enable_calls == 0);
    assert(logged("I:Satellite1 XMOS firmware "));
    assert(logged("I:Satellite1 audio ready; action button is push-to-talk"));
    assert(!voice_board_echo_cancelled());
}

static void expect_failed_safe(void) {
    int t = transfers, w = amp_writes, wc = write_calls;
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
    assert(voice_board_dial_steps() == 0);
    assert(transfers == t && amp_writes == w && write_calls == wc && !locked);
}

static int dial_at(int ms) {
    now_us = (int64_t)ms * 1000;
    return voice_board_dial_steps();
}
/* Poll every 20 ms in [from, to) with the port fixed; every result must be 0. */
static void dial_quiet(int from, int to) {
    for (int t = from; t < to; t += 20) assert(dial_at(t) == 0);
}

static uint8_t volume_code(int percent) {
    int base = amp_writes;
    voice_board_set_volume(percent);
    assert(amp_writes == base + 2 && amp_reg[base] == 0x00 && amp_val[base] == 0);
    assert(amp_reg[base + 1] == 0x1A);
    return amp_val[base + 1];
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const char *s = argv[1];
    stage_status(0);
    static const uint8_t nop[8] = {0};
    static const uint8_t req[8] = {0xF0, 0xD8, 0x06, 0, 0, 0, 0, 0};
    if (!strcmp(s, "init")) {
        expect_init();
        expect_amp_init();
        /* Answered straight away: no reset, no waiting. */
        assert(resets == 0 && poll_waits == 0 && version_reqs == 1);
        assert(!logged("W:") && logged("I:Satellite1 XMOS firmware 1.1.0 "));
        assert(logged("I:XMOS status byte 3 raw 0x07"));
    } else if (!strcmp(s, "not_ready")) {
        expect_failed_safe();
        assert(transfers == 0);
    } else if (!strcmp(s, "spi_framing")) {
        expect_init();
        /* Boot: a NOP finds the ready status frame, then GETVERSION and a NOP
         * that clocks out its reply, then two NOPs for the raw status log. */
        assert(mosi_count == 5 && !memcmp(mosi_log[0], nop, 8) && !memcmp(mosi_log[1], req, 8));
        for (int i = 2; i < 5; i++) assert(!memcmp(mosi_log[i], nop, 8));
        /* Mute: two NOPs under one lock hold, nothing else. */
        mosi_count = 0;
        int epoch = lock_epoch;
        assert(!voice_board_muted());
        assert(lock_epoch == epoch + 1 && mosi_count == 2);
        assert(!memcmp(mosi_log[0], nop, 8) && !memcmp(mosi_log[1], nop, 8));
        /* Dropped NOPs are resent. */
        mosi_count = 0;
        busy_left = 2;
        port = PORT_IDLE | PORT_MUTE;
        assert(voice_board_muted() && mosi_count == 4);
        for (int i = 0; i < 4; i++) assert(!memcmp(mosi_log[i], nop, 8));
        port = PORT_IDLE;
        assert(!voice_board_muted() && !locked);
    } else if (!strcmp(s, "version_busy")) {
        /* Dropped in the request phase: resend the request. Dropped in the
         * response phase: resend the NOP, not the request. */
        busy_before_request = 2;
        busy_after_request = 3;
        expect_init();
        assert(version_reqs == 1);
        assert(!memcmp(mosi_log[0], nop, 8));
        for (int i = 1; i < 4; i++) assert(!memcmp(mosi_log[i], req, 8));
        for (int i = 4; i < 8; i++) assert(!memcmp(mosi_log[i], nop, 8));
    } else if (!strcmp(s, "boot_slow")) {
        silent_transfers = 10;   /* still booting for ten polls */
        expect_init();
        assert(resets == 0 && poll_waits == 10 && version_reqs == 1);
    } else if (!strcmp(s, "boot_not_ready")) {
        not_ready_nops = 5;   /* armed, but the ready task hasn't run */
        stage_status(0);
        expect_init();
        assert(resets == 0 && poll_waits == 5 && version_reqs == 1);
    } else if (!strcmp(s, "boot_registering")) {
        /* GETVERSION ends in a status frame twice, then answers. */
        version_status_left = 2;
        expect_init();
        assert(version_reqs == 3 && poll_waits == 2 && resets == 0);
    } else if (!strcmp(s, "boot_wedged")) {
        /* Stuck at 7 from before this boot: reset after two polls, not 3 s. */
        wedged = true;
        expect_init();
        assert(resets == 1 && poll_waits == 1 && locked_waits == 1 && version_reqs == 1);
        assert(logged("W:XMOS wedged (code 7); resetting it once"));
        expect_amp_init();
    } else if (!strcmp(s, "boot_wedged_forever")) {
        wedged = wedge_after_reset = true;
        assert(voice_board_init() == ESP_ERR_TIMEOUT);
        assert(resets == 1 && version_reqs == 0 && rst_level == 0);
        assert(logged("E:XMOS wedged (code 7) after reset") && logged("v1.1.0-beta.2"));
        assert(amp_writes == 0 && i2s_new_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(s, "boot_reset")) {
        silent_until_reset = true;
        expect_init();
        /* About 3 s of polls, one reset with a settle, then the answer. */
        assert(poll_waits == 59 && resets == 1 && locked_waits == 1);
        assert(logged("W:XMOS not answering; resetting it once"));
        expect_amp_init();
    } else if (!strcmp(s, "boot_dead")) {
        silent_forever = true;
        assert(voice_board_init() == ESP_ERR_TIMEOUT);
        assert(poll_waits == 2 * 59 && resets == 1 && rst_level == 0);
        assert(logged("E:XMOS not answering after reset") && logged("v1.1.0-beta.2"));
        assert(amp_writes == 0 && i2s_new_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(s, "version_warning")) {
        version[1] = 2;
        expect_init();
        assert(logged("I:Satellite1 XMOS firmware 1.2.0") && logged("W:XMOS firmware is not 1.1.0"));
    } else if (!strcmp(s, "runtime_wedge")) {
        expect_init();
        /* Wedged after boot: about 20 ms of retries, then one reset and a fresh read. */
        wedged = true;
        int before = transfers;
        assert(!voice_board_muted());
        assert(resets == 1 && logged("E:XMOS device control wedged") && logged("W:resetting the wedged XMOS"));
        assert(transfers - before == 80 + 2);
        /* Again within 10 s: no reset; fail closed, one transfer per call. */
        wedged = true;
        assert(voice_board_muted() && resets == 1);
        before = transfers;
        assert(voice_board_muted() && voice_board_dial_steps() == 0);
        assert(transfers - before == 2 && resets == 1);
        /* 10 s on: reset again, and recovered. */
        now_us += 10 * 1000 * 1000;
        assert(!voice_board_muted() && resets == 2 && !locked);
    } else if (!strcmp(s, "i2s_failure")) {
        i2s_new_error = ESP_FAIL;
        assert(voice_board_init() == ESP_FAIL);
        expect_failed_safe();
    } else if (!strcmp(s, "mute")) {
        expect_init();
        assert(!voice_board_muted());
        port = PORT_IDLE | PORT_MUTE;
        assert(voice_board_muted());
        port = PORT_IDLE;
        assert(!voice_board_muted());
        /* Fail closed: not ready, status not reported yet (0x00), silent. */
        not_ready_now = true;
        assert(voice_board_muted());
        not_ready_now = false;
        port = 0x0F;
        assert(voice_board_muted());
        port = PORT_IDLE;
        silent_forever = true;
        assert(voice_board_muted());
        silent_forever = false;
        assert(!voice_board_muted() && !locked);
    } else if (!strcmp(s, "capture")) {
        expect_init();
        int16_t pcm[324];
        for (int i = 0; i < 324; i++) pcm[i] = 42;
        int peak = -1;
        assert(voice_board_mic_read(pcm, 4, &peak) == 0 && peak == 0 && i2s_read_calls == 0);
        assert(voice_board_mic_start() == ESP_OK);
        assert(voice_board_mic_start() == ESP_OK && rx_enable_calls == 1);
        int before = nops;
        assert(voice_board_mic_read(pcm, 324, &peak) == 320);
        assert(nops == before + 2);   /* the mute check */
        for (int i = 320; i < 324; i++) assert(pcm[i] == 42);
        if (RIGHT_SLOT) {
            static const int16_t want[5] = {32767, 2, 0, -1, 5};
            for (int i = 0; i < 320; i++) assert(pcm[i] == want[i % 5]);
            assert(peak == 32767);
        } else {
            static const int16_t want[5] = {4369, -32768, 1, -1, 6};
            for (int i = 0; i < 320; i++) assert(pcm[i] == want[i % 5]);
            assert(peak == 32768);
        }
        voice_board_mic_stop();
        voice_board_mic_stop();
        assert(rx_disable_calls == 1);
        assert(voice_board_mic_read(pcm, 4, &peak) == 0 && peak == 0);
    } else if (!strcmp(s, "capture_muted")) {
        expect_init();
        assert(voice_board_mic_start() == ESP_OK);
        int16_t pcm[8];
        int peak = -1;
        /* Muted while the chunk was captured: dropped, though the frame staged
         * before the read still said unmuted. */
        mute_during_read = true;
        assert(voice_board_mic_read(pcm, 8, &peak) == 0 && peak == 0 && i2s_read_calls == 1);
        /* XMOS silent: dropped too. */
        mute_during_read = false;
        port = PORT_IDLE;
        silent_forever = true;
        assert(voice_board_mic_read(pcm, 8, &peak) == 0 && peak == 0 && i2s_read_calls == 2);
        silent_forever = false;
        assert(voice_board_mic_read(pcm, 8, &peak) == 8 && peak > 0);
    } else if (!strcmp(s, "capture_error")) {
        expect_init();
        assert(voice_board_mic_start() == ESP_OK);
        int16_t pcm[4];
        int peak = -1;
        read_error = ESP_ERR_TIMEOUT;
        assert(voice_board_mic_read(pcm, 4, &peak) == 0 && peak == 0);
    } else if (!strcmp(s, "speaker")) {
        expect_init();
        int32_t pcm[99 * 2];
        for (int i = 0; i < 99; i++) { pcm[2 * i] = INT32_MAX - i; pcm[2 * i + 1] = INT32_MIN + i; }
        assert(voice_board_speaker_write(pcm, 99) == ESP_OK);
        /* Unchanged 48 kHz stereo straight to I2S. */
        assert(write_calls == 1 && written_len == sizeof(pcm) && !memcmp(written_buf, pcm, sizeof(pcm)));
        assert(voice_board_speaker_write(pcm, 0) == ESP_OK && write_calls == 1);
        short_write = true;
        assert(voice_board_speaker_write(pcm, 3) == ESP_ERR_TIMEOUT);
        short_write = false;
        write_error = ESP_ERR_INVALID_STATE;
        assert(voice_board_speaker_write(pcm, 3) == ESP_ERR_INVALID_STATE);
    } else if (!strcmp(s, "amp")) {
        expect_init();
        expect_amp_init();
        int base = amp_writes;
        voice_board_amp(true);
        assert(page0[0x02] == 0x98 && amp_reg[base] == 0 && amp_val[base] == 0);
        assert(turn_on_waits == 1 && amp_reads > 0);
        voice_board_amp(false);
        assert(page0[0x02] == 0x9A);
        voice_board_amp(true);
        assert(page0[0x02] == 0x98 && !logged("W:"));
        /* 0% mutes; 1..100% only ever get louder, from about -45 dB to 0 dB. */
        assert(volume_code(0) == 0xFF && volume_code(-10) == 0xFF);
        assert(volume_code(5) == 0x56 && volume_code(60) == 0x24);
        assert(volume_code(100) == 0x00 && volume_code(110) == 0x00);
        assert(volume_code(1) == 90);
        int last = 0x100;
        for (int p = 1; p <= 100; p++) {
            int code = volume_code(p);
            assert(code <= last && code <= 0xC8);
            last = code;
        }
        assert(!locked);
    } else if (!strcmp(s, "amp_undervoltage")) {
        expect_init();
        page0[0x4F] = 0x01;   /* PVDD UVLO latched when going active */
        int base = amp_writes;
        voice_board_amp(true);
        /* clear the latch, shut down, then active again */
        assert(amp_reg[amp_writes - 3] == 0x5C && amp_val[amp_writes - 3] == 0x1D);
        assert(amp_reg[amp_writes - 2] == 0x02 && amp_val[amp_writes - 2] == 0x9A);
        assert(amp_reg[amp_writes - 1] == 0x02 && amp_val[amp_writes - 1] == 0x98);
        assert(amp_writes - base == 6 && page0[0x4F] == 0);
        assert(logged("W:TAS2780 PVDD under-voltage"));
    } else if (!strcmp(s, "amp_absent")) {
        amp_absent = true;
        expect_init();
        assert(amp_writes == 0 && logged("W:TAS2780 amplifier not answering"));
        voice_board_amp(true);
        voice_board_amp(false);
        voice_board_set_volume(40);
        assert(amp_writes == 0 && turn_on_waits == 0);
        /* The mic still works. */
        assert(voice_board_mic_start() == ESP_OK);
        int16_t pcm[4];
        int peak;
        assert(voice_board_mic_read(pcm, 4, &peak) == 4);
    } else if (!strcmp(s, "amp_write_failure")) {
        amp_write_error_at = 5;
        expect_init();
        assert(logged("W:TAS2780 amplifier not answering"));
        int w = amp_writes;
        voice_board_amp(true);
        voice_board_set_volume(40);
        assert(amp_writes == w);
    } else if (!strcmp(s, "i2c_bus_failure")) {
        bus_error = ESP_FAIL;
        expect_init();
        assert(amp_writes == 0 && logged("W:TAS2780 amplifier not answering"));
    } else if (!strcmp(s, "fake_wedges_on_read_port")) {
        expect_init();
        uint8_t rx[8];
        static const uint8_t read_port[8] = {0xD3, 0x80, 0x02, 0, 0, 0, 0, 0};
        spi_transaction_t t = {.length = 64, .tx_buffer = read_port, .rx_buffer = rx};
        xSemaphoreTake(&lock, 0);
        gpio_set_level(PIN_CS, 0);
        esp_rom_delay_us(10);
        spi_device_polling_transmit(&spi, &t);
        esp_rom_delay_us(2);
        gpio_set_level(PIN_CS, 1);
        xSemaphoreGive(&lock);
        assert(rx[0] == 1 && wedged && forbidden_reqs == 1);
        wedge_after_reset = true;
        assert(voice_board_muted());   /* the driver sees 7 and fails closed */
        forbidden_reqs = 0;
        wedged = false;
    } else if (!strcmp(s, "dial")) {
        expect_init();
        assert(dial_at(0) == 0);
        /* Vol+ pressed: one step, then one more every 500 ms while held. */
        port = PORT_IDLE & ~PORT_UP;
        assert(dial_at(20) == 1);
        dial_quiet(40, 520);
        assert(dial_at(520) == 1);
        /* Bounces open for 60 ms mid-press: not a new press, and the repeat keeps its time. */
        port = PORT_IDLE;
        dial_quiet(600, 660);
        port = PORT_IDLE & ~PORT_UP;
        dial_quiet(660, 1020);
        assert(dial_at(1020) == 1);
        /* Released for 80 ms (4 polls) still counts as held. */
        port = PORT_IDLE;
        dial_quiet(1040, 1120);
        port = PORT_IDLE & ~PORT_UP;
        assert(dial_at(1120) == 0);
        /* Released for 100 ms (5 polls): the next press is new. */
        port = PORT_IDLE;
        dial_quiet(1140, 1240);
        port = PORT_IDLE & ~PORT_UP;
        assert(dial_at(1240) == 1);
        /* A late poll doesn't catch up missed repeats. */
        assert(dial_at(3000) == 1);
        dial_quiet(3020, 3500);
        assert(dial_at(3500) == 1);
        /* Vol- counts down; both together sum. */
        port = PORT_IDLE;
        dial_quiet(3520, 3620);
        port = PORT_IDLE & ~PORT_DOWN;
        assert(dial_at(3620) == -1);
        port = PORT_IDLE & ~PORT_DOWN & ~PORT_UP;
        assert(dial_at(3640) == 1);
        assert(dial_at(4120) == -1);   /* Vol- repeats on its own clock */
        assert(dial_at(4140) == 1);
        port = PORT_IDLE;
        dial_quiet(4160, 4260);
        port = PORT_IDLE & ~PORT_DOWN & ~PORT_UP;
        assert(dial_at(4260) == 0);
        /* Unreadable: no steps, state kept. */
        silent_forever = true;
        assert(dial_at(4760) == 0);
        silent_forever = false;
        assert(dial_at(4780) == 0);   /* +1 and -1 again */
        /* The mute and action bits don't count. */
        port = PORT_IDLE;
        dial_quiet(4800, 4900);
        port = (uint8_t)(PORT_IDLE ^ 0x2F) | PORT_MUTE;
        dial_quiet(4900, 5000);
        /* Status 0x00 (not reported yet) reads as released, not "all pressed". */
        port = PORT_IDLE & ~PORT_UP;
        assert(dial_at(5000) == 1);
        port = 0x0F;
        dial_quiet(5020, 5120);
        port = PORT_IDLE & ~PORT_UP;
        assert(dial_at(5120) == 1);
    } else {
        assert(false);
    }
    assert(!locked && rst_level <= 0 && forbidden_reqs == 0);
    return 0;
}
'''

SCENARIOS = (
    "init",
    "not_ready",
    "spi_framing",
    "version_busy",
    "boot_slow",
    "boot_not_ready",
    "boot_registering",
    "boot_wedged",
    "boot_wedged_forever",
    "boot_reset",
    "boot_dead",
    "version_warning",
    "runtime_wedge",
    "i2s_failure",
    "mute",
    "capture",
    "capture_muted",
    "capture_error",
    "speaker",
    "amp",
    "amp_undervoltage",
    "amp_absent",
    "amp_write_failure",
    "i2c_bus_failure",
    "dial",
)

HEADERS = (
    "esp_err.h",
    "esp_log.h",
    "esp_rom_sys.h",
    "esp_timer.h",
    "driver/gpio.h",
    "driver/i2c_master.h",
    "driver/i2s_std.h",
    "driver/spi_master.h",
    "freertos/FreeRTOS.h",
    "freertos/semphr.h",
    "freertos/task.h",
)


class Satellite1AudioTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        tmp = Path(cls.temp.name)
        (tmp / "fake.h").write_text(FAKE)
        for name in HEADERS:
            path = tmp / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('#include "fake.h"\n')
        (tmp / "test.c").write_text(HARNESS)
        cls.tmp = tmp
        cls.executables = {}
        for slot in (0, 1):
            exe = tmp / f"test-satellite1-slot{slot}"
            cls.compile(
                [
                    "-DCONFIG_HOMEHUB_VOICE_BOARD_SATELLITE1=1",
                    f"-DCONFIG_SATELLITE1_MIC_SLOT_RIGHT={slot}",
                    str(ROOT / "main" / "voice_board_satellite1.c"),
                    str(tmp / "test.c"),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            cls.executables[slot] = exe

    @classmethod
    def compile(cls, args, check):
        result = subprocess.run(
            shlex.split(os.environ.get("CC", "cc"))
            + ["-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(cls.tmp), "-I", str(ROOT / "main")]
            + args,
            capture_output=True,
            text=True,
        )
        if check and result.returncode:
            raise RuntimeError(result.stdout + result.stderr)
        return result

    def run_scenario(self, scenario, slot=0):
        result = subprocess.run(
            [str(self.executables[slot]), scenario],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(result.returncode, 0, f"Satellite1/{scenario}/slot{slot}\n{result.stdout}{result.stderr}")

    def test_xmos_spi_framing_and_chip_select(self):
        for scenario in ("spi_framing", "version_busy"):
            with self.subTest(scenario=scenario):
                self.run_scenario(scenario)

    def test_version_policy(self):
        for scenario in ("init", "boot_slow", "boot_not_ready", "boot_registering", "boot_reset",
                         "boot_dead", "version_warning"):
            with self.subTest(scenario=scenario):
                self.run_scenario(scenario)

    def test_microphone_conversion_slots_and_mute(self):
        for slot in (0, 1):
            for scenario in ("capture", "capture_muted", "capture_error"):
                with self.subTest(scenario=scenario, slot=slot):
                    self.run_scenario(scenario, slot)

    def test_speaker_write_through(self):
        self.run_scenario("speaker")

    def test_amplifier_init_volume_and_power(self):
        for scenario in ("amp", "amp_undervoltage"):
            with self.subTest(scenario=scenario):
                self.run_scenario(scenario)

    def test_mute_fails_closed(self):
        for scenario in ("mute", "not_ready"):
            with self.subTest(scenario=scenario):
                self.run_scenario(scenario)

    def test_volume_buttons_debounce_and_repeat(self):
        self.run_scenario("dial")

    def test_wedged_xmos_recovery(self):
        for scenario in ("boot_wedged", "boot_wedged_forever", "runtime_wedge"):
            with self.subTest(scenario=scenario):
                self.run_scenario(scenario)

    def test_never_sends_read_port(self):
        # Every scenario ends asserting forbidden_reqs == 0; this one checks the
        # fake itself wedges on resource 211 the way the hardware did.
        self.run_scenario("fake_wedges_on_read_port")

    def test_failure_paths(self):
        for scenario in ("amp_absent", "amp_write_failure", "i2c_bus_failure", "boot_dead", "i2s_failure"):
            with self.subTest(scenario=scenario):
                self.run_scenario(scenario)

    def test_compile_time_profile_guard(self):
        result = self.compile(
            ["-c", str(ROOT / "main" / "voice_board_satellite1.c"), "-o", str(self.tmp / "guard.o")],
            check=False,
        )
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("requires CONFIG_HOMEHUB_VOICE_BOARD_SATELLITE1", result.stderr)


if __name__ == "__main__":
    unittest.main()
