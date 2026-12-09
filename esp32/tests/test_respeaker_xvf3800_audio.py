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

"""Compile and exercise the reSpeaker XVF3800 audio board and its I2C driver."""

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
#define ESP_ERR_INVALID_RESPONSE 0x108
#define ESP_ERR_TIMEOUT 0x107
#define I2C_CLK_SRC_DEFAULT 0
#define I2C_ADDR_BIT_LEN_7 0
#define I2S_NUM_0 0
#define I2S_ROLE_MASTER 1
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
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
const char *esp_err_to_name(esp_err_t);
SemaphoreHandle_t xSemaphoreCreateMutex(void);
void xSemaphoreTake(SemaphoreHandle_t, uint32_t);
void xSemaphoreGive(SemaphoreHandle_t);
void vTaskDelay(uint32_t);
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
#include "xvf3800.h"

#define XVF3800_LED_EFFECT_CMD     12
#define XVF3800_LED_BRIGHTNESS_CMD 13
#define XVF3800_LED_COLOUR_CMD     16
#define XVF3800_LED_RING_CMD       19

#define READ_ATTEMPTS 256

typedef struct {
    int attempts, receives;
    int tx_errors[READ_ATTEMPTS], rx_errors[READ_ATTEMPTS], status[READ_ATTEMPTS];
    uint8_t version[3];
} script_t;

static int locked, bus, xmos, codec, rx, tx, lock, lock_epoch;
static bool mutex_null;
static int mutex_create_calls, bus_new_calls;
static int bus_error, add_error_at, bus_add_calls;
static int device_addresses[2];
static script_t version_script, gpo_script, gpi_script;
static script_t *pending_script;
static int pending_resource, pending_attempt, pending_len, last_read_resource;
static bool pending_receive;
static uint8_t gpo_values[5];   /* X0D11, X0D30 (latched mute), X0D31, X0D33, X0D39 */
static uint8_t gpi_values[3];   /* X1D09 (Mute button, high when released), X1D13, X1D34 */
static int boot_waits;
static int amp_attempts, amp_error;
static uint8_t amp_values[32];
static int ring_power_attempts;
static uint8_t ring_power_values[16];
static int led_effect_calls, led_brightness_calls, led_colour_calls, led_ring_calls;
static uint8_t led_ring_buf[48];
static int codec_calls, codec_error_at;
static uint8_t codec_regs[1024], codec_vals[1024];
static int codec_epoch[1024];   /* which hold of the lock each codec write ran under */
static int i2s_new_calls, i2s_new_error, i2s_mode_calls, i2s_mode_error_on;
static int tx_enable_calls, tx_enable_error, rx_enable_calls, rx_enable_error, rx_disable_calls;
static int i2s_read_calls, read_error;
static int write_calls, write_error;
static bool short_write;
static int32_t written_pcm[256];
static size_t written_samples;

const char *esp_err_to_name(esp_err_t err) { (void)err; return "fake"; }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { mutex_create_calls++; return mutex_null ? NULL : &lock; }
void xSemaphoreTake(SemaphoreHandle_t h, uint32_t timeout) {
    (void)timeout;
    assert(h == &lock && !locked);
    locked = 1;
    lock_epoch++;
}
void xSemaphoreGive(SemaphoreHandle_t h) { assert(h == &lock && locked); locked = 0; }
void vTaskDelay(uint32_t ms) {
    if (ms == 250) boot_waits++;
}

esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *cfg, void **handle) {
    bus_new_calls++;
    assert(cfg->sda_io_num == 5 && cfg->scl_io_num == 6);
    *handle = &bus;
    return bus_error;
}
esp_err_t i2c_master_bus_add_device(void *handle, const i2c_device_config_t *cfg, void **device) {
    assert(handle == &bus && cfg->dev_addr_length == I2C_ADDR_BIT_LEN_7);
    assert(bus_add_calls < 2);
    device_addresses[bus_add_calls] = cfg->device_address;
    bus_add_calls++;
    if (add_error_at == bus_add_calls) return ESP_FAIL;
    *device = cfg->device_address == 0x2c ? &xmos : &codec;
    return ESP_OK;
}

static script_t *script_for(uint8_t resource) {
    if (resource == XVF3800_RES_APP) return &version_script;
    return resource == XVF3800_RES_IO ? &gpi_script : &gpo_script;
}

esp_err_t i2c_master_transmit(void *handle, const uint8_t *data, size_t len, int timeout) {
    (void)timeout;
    assert(locked);
    if (handle == &codec) {
        /* The codec is set up only once the XMOS has answered VERSION. */
        assert(len == 2 && codec_calls < 1024 && version_script.receives > 0);
        codec_regs[codec_calls] = data[0];
        codec_vals[codec_calls] = data[1];
        codec_epoch[codec_calls] = lock_epoch;
        codec_calls++;
        return codec_error_at == codec_calls ? ESP_FAIL : ESP_OK;
    }
    assert(handle == &xmos);
    if (len == 3 && (data[1] & 0x80)) {
        pending_resource = last_read_resource = data[0];
        pending_len = data[2];
        pending_script = script_for(data[0]);
        pending_attempt = pending_script->attempts++;
        pending_receive = true;
        return pending_attempt < READ_ATTEMPTS ? pending_script->tx_errors[pending_attempt] : ESP_OK;
    }

    assert(len >= 3);
    assert(len == (size_t)(3 + data[2]));
    if (data[0] == XVF3800_RES_GPO && data[1] == 1 && data[2] == 2) {
        if (data[3] == XVF3800_GPO_AMP) {
            assert(amp_attempts < 32);
            amp_values[amp_attempts++] = data[4];
            return amp_error;
        } else {
            assert(data[3] == XVF3800_GPO_LED_PWR && ring_power_attempts < 16);
            ring_power_values[ring_power_attempts++] = data[4];
        }
    } else if (data[0] == XVF3800_RES_GPO && data[1] == XVF3800_LED_EFFECT_CMD) {
        led_effect_calls++;
    } else if (data[0] == XVF3800_RES_GPO && data[1] == XVF3800_LED_BRIGHTNESS_CMD) {
        led_brightness_calls++;
    } else if (data[0] == XVF3800_RES_GPO && data[1] == XVF3800_LED_COLOUR_CMD) {
        led_colour_calls++;
    } else if (data[0] == XVF3800_RES_GPO && data[1] == XVF3800_LED_RING_CMD) {
        led_ring_calls++;
        assert(data[2] <= sizeof(led_ring_buf));
        memcpy(led_ring_buf, data + 3, data[2]);
    } else {
        assert(false);
    }
    return ESP_OK;
}

esp_err_t i2c_master_receive(void *handle, uint8_t *data, size_t len, int timeout) {
    (void)timeout;
    assert(handle == &xmos && locked && pending_receive);
    pending_receive = false;
    pending_script->receives++;
    assert(len == (size_t)pending_len);
    memset(data, 0, len);
    data[0] = pending_attempt < READ_ATTEMPTS ? (uint8_t)pending_script->status[pending_attempt] : 0;
    if (pending_resource == XVF3800_RES_APP) {
        for (int i = 0; i < 3; i++) data[i + 1] = version_script.version[i];
    } else if (pending_resource == XVF3800_RES_IO) {
        for (size_t i = 0; i + 1 < len && i < sizeof(gpi_values); i++) data[i + 1] = gpi_values[i];
    } else {
        for (size_t i = 0; i + 1 < len && i < sizeof(gpo_values); i++) data[i + 1] = gpo_values[i];
    }
    return pending_attempt < READ_ATTEMPTS ? pending_script->rx_errors[pending_attempt] : ESP_OK;
}

esp_err_t i2s_new_channel(const i2s_chan_config_t *cfg, void **out, void **in) {
    i2s_new_calls++;
    assert(cfg->port == I2S_NUM_0 && cfg->role == I2S_ROLE_MASTER);
    *out = &tx;
    *in = &rx;
    return i2s_new_error;
}
esp_err_t i2s_channel_init_std_mode(void *handle, const i2s_std_config_t *cfg) {
    assert(handle == &tx || handle == &rx);
    assert(cfg->clk_cfg.sample_rate == 16000);
    assert(cfg->slot_cfg.data_bit_width == 32 && cfg->slot_cfg.slot_mode == I2S_SLOT_MODE_STEREO);
    assert(cfg->slot_cfg.philips);
    assert(cfg->gpio_cfg.bclk == 8 && cfg->gpio_cfg.ws == 7);
    assert(cfg->gpio_cfg.dout == 44 && cfg->gpio_cfg.din == 43);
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
    (void)timeout;
    assert(handle == &rx && len <= 320 * 8 && len % 8 == 0);
    i2s_read_calls++;
    if (read_error) {
        *got = 0;
        return read_error;
    }
    const int32_t left[] = {INT32_C(0x11110000), INT32_MIN, INT32_C(0x0001ffff), -1};
    const int32_t right[] = {INT32_C(0x7fff1234), INT32_MIN, INT32_C(0x00020000), 0};
    int32_t *samples = out;
    for (size_t i = 0; i < len / 8; i++) {
        samples[2 * i] = left[i % 4];
        samples[2 * i + 1] = right[i % 4];
    }
    *got = len;
    return ESP_OK;
}
esp_err_t i2s_channel_write(void *handle, const void *pcm, size_t len, size_t *got, int timeout) {
    (void)timeout;
    assert(handle == &tx && len <= 32 * 8);
    assert(written_samples + len / 4 <= 256);
    memcpy(written_pcm + written_samples, pcm, len);
    written_samples += len / 4;
    write_calls++;
    *got = short_write ? len - 4 : len;
    return write_error;
}

/* The seven codec writes from `base`, under one hold of the lock: page 0, both
 * DAC volumes, then the headphone and line-out stages, all powered and unmuted
 * at one gain. Returns the output level in 0.5 dB steps relative to the DAC's 0 dB. */
static int codec_level(int base) {
    static const uint8_t regs[] = {0x00, 0x2B, 0x2C, 0x33, 0x41, 0x56, 0x5D};
    assert(codec_calls == base + 7);
    for (int i = 0; i < 7; i++) assert(codec_regs[base + i] == regs[i] && codec_epoch[base + i] == codec_epoch[base]);
    assert(codec_vals[base] == 0 && codec_vals[base + 1] == codec_vals[base + 2]);
    assert((codec_vals[base + 3] & 0x0F) == 0x0D && (codec_vals[base + 4] & 0x0F) == 0x0D);
    assert((codec_vals[base + 5] & 0x0F) == 0x0B && (codec_vals[base + 6] & 0x0F) == 0x0B);
    int gain = codec_vals[base + 3] >> 4;
    for (int i = 4; i < 7; i++) assert(codec_vals[base + i] >> 4 == gain);
    assert(gain <= 9);
    return 2 * gain - (codec_vals[base + 1] & 0x7F);
}
static bool dac_muted(int base) { return codec_vals[base + 1] & 0x80; }

static void expect_init(void) {
    assert(voice_board_init() == ESP_OK);
    assert(mutex_create_calls == 1 && bus_new_calls == 1);
    assert(bus_add_calls == 2 && device_addresses[0] == 0x2c && device_addresses[1] == 0x18);
    assert(version_script.attempts >= 1 && version_script.receives >= 1 && !pending_receive && !locked);
    codec_level(0);   /* outputs up, */
    assert(dac_muted(0));   /* silent until voice.c applies the stored volume */
    assert(amp_attempts == 1 && amp_values[0] == 1);
    assert(i2s_new_calls == 1 && i2s_mode_calls == 2 && tx_enable_calls == 1);
    assert(!voice_board_echo_cancelled() && voice_board_dial_steps() == 0);
}

static void expect_failed_safe(void) {
    int xmos_calls = version_script.attempts + gpo_script.attempts + gpi_script.attempts +
                     amp_attempts + ring_power_attempts;
    int codec_before = codec_calls;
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
    assert(version_script.attempts + gpo_script.attempts + gpi_script.attempts + amp_attempts +
               ring_power_attempts == xmos_calls);
    assert(codec_calls == codec_before && write_calls == writes_before && !locked);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    version_script.version[0] = 1;
    version_script.version[1] = 0;
    version_script.version[2] = 9;
    gpi_values[0] = 1;
    const char *scenario = argv[1];
    if (!strcmp(scenario, "init")) {
        expect_init();
    } else if (!strcmp(scenario, "newer")) {
        version_script.version[1] = 1;
        expect_init();
    } else if (!strcmp(scenario, "old")) {
        version_script.version[2]--;
        assert(voice_board_init() == ESP_ERR_INVALID_RESPONSE && i2s_new_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "major")) {
        version_script.version[0] = 2;
        assert(voice_board_init() == ESP_ERR_INVALID_RESPONSE && i2s_new_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "retry")) {
        version_script.tx_errors[0] = ESP_FAIL;
        expect_init();
        assert(version_script.attempts == 2 && version_script.receives == 1 && boot_waits == 0);
    } else if (!strcmp(scenario, "cold_boot")) {
        for (int i = 0; i < 6; i++) version_script.tx_errors[i] = ESP_FAIL;
        expect_init();
        assert(version_script.attempts == 7 && boot_waits == 1);
    } else if (!strcmp(scenario, "busy")) {
        for (int i = 0; i < READ_ATTEMPTS; i++) version_script.status[i] = 64;
        assert(voice_board_init() == ESP_ERR_TIMEOUT);
        assert(version_script.attempts == 65 && version_script.receives == 65 && boot_waits == 12);
        expect_failed_safe();
    } else if (!strcmp(scenario, "status_error")) {
        for (int i = 0; i < READ_ATTEMPTS; i++) version_script.status[i] = 1;
        assert(voice_board_init() == ESP_ERR_INVALID_RESPONSE);
        assert(version_script.attempts == 13 && boot_waits == 12);
        expect_failed_safe();
    } else if (!strcmp(scenario, "transient")) {
        for (int i = 0; i < READ_ATTEMPTS; i++) version_script.tx_errors[i] = ESP_FAIL;
        assert(voice_board_init() == ESP_FAIL);
        assert(version_script.attempts == 65 && version_script.receives == 0 && boot_waits == 12);
        expect_failed_safe();
    } else if (!strcmp(scenario, "bus_failure")) {
        bus_error = ESP_FAIL;
        assert(voice_board_init() == ESP_FAIL && bus_add_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "add_failure")) {
        add_error_at = 1;
        assert(voice_board_init() == ESP_FAIL && version_script.attempts == 0 && i2s_new_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "mutex_failure")) {
        mutex_null = true;
        assert(voice_board_init() == ESP_ERR_NO_MEM && bus_add_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "amp_failure")) {
        /* Audio needs the amplifier under control: no I2S, no codec. */
        amp_error = ESP_FAIL;
        assert(voice_board_init() == ESP_FAIL && amp_attempts == 5 && i2s_new_calls == 0 && codec_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "codec_missing")) {
        /* ...and the codec: the ring can still use the XMOS, audio can't. */
        add_error_at = 2;
        assert(voice_board_init() == ESP_ERR_INVALID_STATE && i2s_new_calls == 0 && codec_calls == 0);
        expect_failed_safe();
    } else if (!strcmp(scenario, "codec_failure")) {
        codec_error_at = 2;
        assert(voice_board_init() == ESP_FAIL && i2s_new_calls == 0 && codec_calls == 2);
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
    } else if (!strcmp(scenario, "mute")) {
        expect_init();
        /* The latched X0D30 is the state, not the Mute button's level: muted
         * with the button released, unmuted while it is held down. */
        int before = gpo_script.attempts;
        gpo_values[1] = 1;
        gpi_values[0] = 1;
        assert(voice_board_muted() && gpo_script.attempts == before + 1);
        assert(last_read_resource == XVF3800_RES_GPO);
        gpo_values[1] = 0;
        gpi_values[0] = 0;
        assert(!voice_board_muted() && gpo_script.attempts == before + 2);
        before = gpo_script.attempts;
        gpo_values[1] = 1;
        gpo_script.status[before] = 64;
        assert(voice_board_muted() && gpo_script.attempts == before + 2);
        gpo_values[1] = 0;
        for (int i = 0; i < READ_ATTEMPTS; i++) gpo_script.rx_errors[i] = ESP_FAIL;
        before = gpo_script.attempts;
        assert(voice_board_muted() && gpo_script.attempts == before + 5);
        for (int i = 0; i < READ_ATTEMPTS; i++) {
            gpo_script.rx_errors[i] = 0;
            gpo_script.status[i] = 1;
        }
        before = gpo_script.attempts;
        assert(voice_board_muted() && gpo_script.attempts == before + 1 && !locked);
        assert(gpi_script.attempts == 0);
    } else if (!strcmp(scenario, "amp")) {
        expect_init();
        int reads = gpo_script.attempts;
        voice_board_amp(true);
        voice_board_amp(false);
        assert(amp_attempts == 3 && amp_values[1] == 0 && amp_values[2] == 1 && !locked);
        assert(gpo_script.attempts == reads + 1);
    } else if (!strcmp(scenario, "led")) {
        expect_init();
        assert(xvf3800_ring_power(true) == ESP_OK && ring_power_values[0] == 1);
        assert(xvf3800_led_effect(XVF3800_LED_RING) == ESP_OK && led_effect_calls == 1);
        assert(xvf3800_led_brightness(128) == ESP_OK && led_brightness_calls == 1);
        assert(xvf3800_led_colour(1, 2, 3) == ESP_OK && led_colour_calls == 1);
        uint8_t rgb[3] = {10, 20, 30};
        assert(xvf3800_led_ring(rgb, 1) == ESP_OK && led_ring_calls == 1);
        assert(led_ring_buf[0] == 30 && led_ring_buf[1] == 20 && led_ring_buf[2] == 10 && led_ring_buf[3] == 0);
    } else if (!strcmp(scenario, "capture")) {
        expect_init();
        int16_t pcm[324];
        for (int i = 0; i < 324; i++) pcm[i] = 42;
        int peak;
        assert(voice_board_mic_read(pcm, 4, &peak) == 0 && peak == 0 && i2s_read_calls == 0);
        assert(voice_board_mic_start() == ESP_OK);
        assert(voice_board_mic_start() == ESP_OK && rx_enable_calls == 1);
        assert(voice_board_mic_read(pcm, 324, &peak) == 320 && peak == 32768);
        assert(pcm[0] == 4369 && pcm[1] == -32768 && pcm[2] == 1 && pcm[3] == -1);
        for (int i = 320; i < 324; i++) assert(pcm[i] == 42);
        voice_board_mic_stop();
        voice_board_mic_stop();
        assert(rx_disable_calls == 1);
        assert(voice_board_mic_read(pcm, 4, &peak) == 0 && peak == 0);
    } else if (!strcmp(scenario, "capture_error")) {
        expect_init();
        assert(voice_board_mic_start() == ESP_OK);
        int16_t pcm[4];
        int peak = -1;
        read_error = ESP_FAIL;
        assert(voice_board_mic_read(pcm, 4, &peak) == 0 && peak == 0);
    } else if (!strcmp(scenario, "speaker")) {
        expect_init();
        int32_t pcm[99 * 2];
        for (int i = 0; i < 99; i++) {
            pcm[2 * i] = INT32_MAX;
            pcm[2 * i + 1] = INT32_MIN;
        }
        assert(voice_board_speaker_write(pcm, 99) == ESP_OK);
        assert(write_calls == 2 && written_samples == 66);
        for (int i = 0; i < 33; i++) {
            assert(written_pcm[2 * i] == INT32_MAX && written_pcm[2 * i + 1] == INT32_MIN);
        }
        int32_t mixed[] = {0, -3, 3, -6, 6, -9};
        written_samples = 0;
        assert(voice_board_speaker_write(mixed, 3) == ESP_OK);
        assert(written_pcm[0] == 3 && written_pcm[1] == -6);
        int writes_before = write_calls;
        assert(voice_board_speaker_write(mixed, 2) == ESP_ERR_INVALID_SIZE);
        assert(write_calls == writes_before);
        short_write = true;
        assert(voice_board_speaker_write(mixed, 3) == ESP_ERR_TIMEOUT);
        short_write = false;
        write_error = ESP_ERR_INVALID_STATE;
        assert(voice_board_speaker_write(mixed, 3) == ESP_ERR_INVALID_STATE);
        write_error = 0;
        assert(voice_board_speaker_write(mixed, 0) == ESP_OK);
    } else if (!strcmp(scenario, "volume")) {
        expect_init();
        /* 0% is the DAC's mute; 1..100% only ever get louder, from near
         * silence (30 dB or more down) to the output stages' gain at the top. */
        int base = codec_calls;
        voice_board_set_volume(0);
        codec_level(base);
        assert(dac_muted(base));
        int level = -1000;
        for (int percent = 1; percent <= 100; percent++) {
            base = codec_calls;
            voice_board_set_volume(percent);
            int now = codec_level(base);
            assert(!dac_muted(base) && now >= level);
            if (percent == 1) assert(now <= -60);
            level = now;
        }
        assert(level > 0);
        base = codec_calls;
        voice_board_set_volume(-10);
        codec_level(base);
        assert(dac_muted(base));
        base = codec_calls;
        voice_board_set_volume(110);
        assert(codec_level(base) == level && !dac_muted(base) && !locked);
    } else {
        assert(false);
    }
    assert(!locked);
    return 0;
}
'''

COMMON_SCENARIOS = (
    "init",
    "newer",
    "old",
    "major",
    "retry",
    "cold_boot",
    "busy",
    "status_error",
    "transient",
    "bus_failure",
    "add_failure",
    "mutex_failure",
    "i2s_new_failure",
    "i2s_mode_failure",
    "i2s_enable_failure",
    "amp_failure",
    "codec_missing",
    "codec_failure",
    "led",
    "capture",
    "capture_error",
    "speaker",
    "volume",
)
SCENARIOS = COMMON_SCENARIOS + ("amp", "mute")


class RespeakerXvf3800AudioTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        tmp = Path(cls.temp.name)
        (tmp / "fake.h").write_text(FAKE)
        for name in (
            "esp_err.h",
            "esp_log.h",
            "driver/i2c_master.h",
            "driver/i2s_std.h",
            "freertos/FreeRTOS.h",
            "freertos/semphr.h",
            "freertos/task.h",
        ):
            path = tmp / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('#include "fake.h"\n')
        (tmp / "test.c").write_text(HARNESS)
        cls.tmp = tmp
        cls.executable = tmp / "test-xvf3800"
        result = subprocess.run(
            shlex.split(os.environ.get("CC", "cc"))
            + [
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-DCONFIG_HOMEHUB_VOICE_BOARD_RESPEAKER_XVF3800=1",
                "-I",
                str(tmp),
                "-I",
                str(ROOT / "main"),
                str(ROOT / "main" / "voice_board_xvf3800.c"),
                str(ROOT / "main" / "xvf3800.c"),
                str(tmp / "test.c"),
                "-o",
                str(cls.executable),
            ],
            capture_output=True,
            text=True,
        )
        if result.returncode:
            raise RuntimeError(result.stdout + result.stderr)

    def run_scenario(self, scenario):
        result = subprocess.run(
            [str(self.executable), scenario],
            capture_output=True,
            text=True,
            timeout=10,
        )
        self.assertEqual(result.returncode, 0, f"XVF3800/{scenario}\n{result.stdout}{result.stderr}")

    def test_initialization_version_retry_and_pcm_behavior(self):
        for scenario in SCENARIOS:
            with self.subTest(scenario=scenario):
                self.run_scenario(scenario)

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
                str(ROOT / "main" / "voice_board_xvf3800.c"),
                "-o",
                str(self.tmp / "guard.o"),
            ],
            capture_output=True,
            text=True,
        )
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("requires CONFIG_HOMEHUB_VOICE_BOARD_RESPEAKER_XVF3800", result.stderr)


if __name__ == "__main__":
    unittest.main()
