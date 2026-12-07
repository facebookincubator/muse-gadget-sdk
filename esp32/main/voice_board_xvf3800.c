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

/* Seeed reSpeaker XVF3800 with the XIAO ESP32-S3.
 * Hardware and pin references:
 *   https://wiki.seeedstudio.com/respeaker_xvf3800_xiao_getting_started/
 *   https://wiki.seeedstudio.com/respeaker_xvf3800_xiao_record_playback/
 *   https://wiki.seeedstudio.com/respeaker_xvf_3800_i2c_list/
 *   https://wiki.seeedstudio.com/respeaker_xvf3800_xiao_gpio/
 * The XVF3800 runs the 16 kHz I2S firmware as the I2S slave, so the ESP32-S3
 * is the I2S master and generates BCLK/WS. Its NS/AEC/AGC are left as shipped;
 * this file only moves audio and does the small amount of control Muse needs
 * (mute state, amplifier, volume). Volume follows Seeed's AIC3104 example:
 *   https://wiki.seeedstudio.com/respeaker_xvf3800_xiao_volume/
 */
#include "voice_board.h"

#include "xvf3800.h"

#include "driver/i2s_std.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#if !CONFIG_HOMEHUB_VOICE_BOARD_RESPEAKER_XVF3800
#error "voice_board_xvf3800.c requires CONFIG_HOMEHUB_VOICE_BOARD_RESPEAKER_XVF3800"
#endif

#define CHUNK 320
// The XMOS boots in a few seconds; poll its VERSION before failing the board.
#define XVF3800_BOOT_ATTEMPTS 13
#define XVF3800_BOOT_RETRY_MS 250
// 1..100% spread evenly in dB over Seeed's example range: DAC attenuation
// down to -36 dB, then AIC3104 output gain up to +9 dB. 0% mutes the DAC.
#define XVF3800_VOLUME_MIN_HALF_DB (-72)
#define XVF3800_VOLUME_MAX_HALF_DB 18
static const char *TAG = "link.xvf3800";
static i2s_chan_handle_t s_rx, s_tx;
static int32_t s_raw[CHUNK * 2];
static bool s_mic_on;
static bool s_audio_ready;

void voice_board_set_volume(int percent) {
    if (!s_audio_ready) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    esp_err_t err;
    if (percent == 0) {
        err = xvf3800_codec_level(0x7F, true, 0);
    } else {
        int half_db = XVF3800_VOLUME_MIN_HALF_DB +
                      (percent - 1) * (XVF3800_VOLUME_MAX_HALF_DB - XVF3800_VOLUME_MIN_HALF_DB) / 99;
        err = xvf3800_codec_level(half_db < 0 ? (uint8_t)-half_db : 0, false,
                                  half_db > 0 ? (uint8_t)(half_db / 2) : 0);
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "volume: %s", esp_err_to_name(err));
}

// No verified AEC playback-reference route is claimed: calls stay half duplex.
bool voice_board_echo_cancelled(void) {
    return false;
}

bool voice_board_muted(void) {
    if (!s_audio_ready) return true;
    return xvf3800_muted();
}

int voice_board_dial_steps(void) { return 0; }

void voice_board_amp(bool on) {
    if (!s_audio_ready) return;
    esp_err_t err = xvf3800_amp_enable(on);
    if (on && err == ESP_OK) {
        // The GPO servicer can take a moment to apply the write.
        vTaskDelay(pdMS_TO_TICKS(20));
        // X0D11, X0D30 (mute), X0D31 (amp), X0D33 (ring power), X0D39.
        uint8_t gpo[5] = {0};
        if (xvf3800_read(XVF3800_RES_GPO, 0, gpo, sizeof(gpo)) == ESP_OK) {
            ESP_LOGI(TAG, "amp on: X0D30=%u X0D31=%u X0D33=%u",
                     gpo[1], gpo[2], gpo[3]);
        }
    }
}

esp_err_t voice_board_mic_start(void) {
    if (!s_audio_ready || !s_rx) return ESP_ERR_INVALID_STATE;
    if (s_mic_on) return ESP_OK;
    esp_err_t err = i2s_channel_enable(s_rx);
    if (err == ESP_OK) s_mic_on = true;
    return err;
}

void voice_board_mic_stop(void) {
    if (s_mic_on) {
        i2s_channel_disable(s_rx);
        s_mic_on = false;
    }
}

size_t voice_board_mic_read(int16_t *pcm, size_t frames, int *peak) {
    *peak = 0;
    if (!s_mic_on) return 0;
    if (frames > CHUNK) frames = CHUNK;
    size_t bytes = 0;
    if (i2s_channel_read(s_rx, s_raw, frames * 2 * sizeof(int32_t), &bytes, 500) != ESP_OK) {
        return 0;
    }
    size_t count = bytes / (2 * sizeof(int32_t));
    for (size_t i = 0; i < count; i++) {
        // The processed ASR beam: both slots carry it on firmware 1.0.7 and later.
        pcm[i] = (int16_t)(s_raw[2 * i] >> 16);
        int magnitude = pcm[i] < 0 ? -(int)pcm[i] : pcm[i];
        if (magnitude > *peak) *peak = magnitude;
    }
    return count;
}

esp_err_t voice_board_speaker_write(const int32_t *frames, size_t count) {
    // The player produces 48 kHz stereo. Average each three frames down to the
    // XVF3800's 16 kHz bus; player chunks are always a multiple of three.
    if (!s_audio_ready || !s_tx) return ESP_ERR_INVALID_STATE;
    if (count % 3) return ESP_ERR_INVALID_SIZE;
    // Keep the player's 3 KB task stack free for I2S and logging.
    int32_t out[32 * 2];
    while (count) {
        size_t n = count / 3;
        if (n > 32) n = 32;
        for (size_t i = 0; i < n; i++) {
            for (size_t c = 0; c < 2; c++) {
                int64_t sum = (int64_t)frames[6 * i + c] + frames[6 * i + 2 + c] +
                              frames[6 * i + 4 + c];
                out[2 * i + c] = (int32_t)(sum / 3);
            }
        }
        size_t written = 0;
        esp_err_t err = i2s_channel_write(s_tx, out, n * 2 * sizeof(int32_t), &written, 1000);
        if (err != ESP_OK) return err;
        if (written != n * 2 * sizeof(int32_t)) return ESP_ERR_TIMEOUT;
        frames += 6 * n;
        count -= 3 * n;
    }
    return ESP_OK;
}

esp_err_t voice_board_init(void) {
    esp_err_t err = xvf3800_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "XVF3800 I2C init failed: %s", esp_err_to_name(err));
        return err;
    }

    uint8_t version[3] = {0};
    esp_err_t verr = ESP_ERR_TIMEOUT;
    for (int attempt = 0; attempt < XVF3800_BOOT_ATTEMPTS; attempt++) {
        verr = xvf3800_version(version);
        if (verr == ESP_OK) break;
        if (attempt + 1 < XVF3800_BOOT_ATTEMPTS) {
            vTaskDelay(pdMS_TO_TICKS(XVF3800_BOOT_RETRY_MS));
        }
    }
    if (verr != ESP_OK) {
        ESP_LOGE(TAG, "XVF3800 did not answer version: %s", esp_err_to_name(verr));
        return verr;
    }
    // Same major as the 1.0.9 baseline the interface was verified on.
    if (version[0] != 1 || (version[1] == 0 && version[2] < 9)) {
        ESP_LOGE(TAG, "XVF3800 firmware %u.%u.%u is not the 16 kHz I2S-slave 1.0.9 baseline",
                 version[0], version[1], version[2]);
        return ESP_ERR_INVALID_RESPONSE;
    }
    ESP_LOGI(TAG, "XVF3800 firmware %u.%u.%u; 16 kHz I2S slave, ESP32 is master",
             version[0], version[1], version[2]);
    err = xvf3800_amp_enable(false);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "amplifier: %s", esp_err_to_name(err));
        return err;
    }
    // The AIC3104's output stages are down after reset: power them up, muted
    // until voice.c applies the stored volume, or the JST speaker stays silent.
    err = xvf3800_codec_level(0x7F, true, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "AIC3104: %s", esp_err_to_name(err));
        return err;
    }

    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan.dma_desc_num = 6;
    chan.dma_frame_num = CHUNK;
    chan.auto_clear = true;
    err = i2s_new_channel(&chan, &s_tx, &s_rx);
    i2s_std_config_t cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(VOICE_MIC_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = 8,
            .ws = 7,
            // The XVF3800 uses the opposite data-pin order from the reSpeaker Lite.
            .dout = 44,
            .din = 43,
        },
    };
    if (err == ESP_OK) err = i2s_channel_init_std_mode(s_tx, &cfg);
    if (err == ESP_OK) err = i2s_channel_init_std_mode(s_rx, &cfg);
    if (err == ESP_OK) err = i2s_channel_enable(s_tx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S init failed: %s", esp_err_to_name(err));
        return err;
    }

    s_audio_ready = true;
    ESP_LOGI(TAG, "reSpeaker XVF3800 audio ready; XIAO BOOT is push-to-talk");
    return ESP_OK;
}
