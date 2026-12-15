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

// "Hey Muse" on the Link voice path. See wake_word.h.

#include "wake_word.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "muse_wakeword.h"
#include "muse_wakeword_glue.h"
#include "sdkconfig.h"
#include "ww_runner.h"

#include "esp_app_desc.h"
#include "led_status.h"
#include "muse_owner_keys.h"
#include "muse_settings.h"
#include "nvs.h"
#include "voice_board.h"

static const char *TAG = "link.wake_word";

// The note starts at most this long before the speech that follows a wake
// (the full UI's pre-roll).
#define PREROLL_FRAMES (VOICE_MIC_RATE * 1)

// The model's runner exists only while listening is on: created and freed
// on the voice task (wake_word_start/stop), which is also the only task
// that feeds it. Created at boot it would take internal RAM (ww_alloc keeps
// 48 KB free, but at boot BLE, Wi-Fi and TLS haven't allocated yet) that
// pairing then lacks: TLS to Muse failed with "esp-aes: Failed to allocate
// memory" on the reSpeaker XVF3800.
static ww_runner_t *s_runner;
static atomic_bool s_ready;    // the pre-roll is allocated and the model hasn't failed to load
static muse_ww_ring_t s_preroll;
static int16_t *s_snapshot;   // the pre-roll, linearised for the turn
static atomic_bool s_enabled;
static atomic_uint s_wakes;

static ww_sensitivity_t sensitivity(void) {
#if CONFIG_MUSE_WAKEWORD_SENSITIVITY_LOW
    return WW_SENSITIVITY_LOW;
#elif CONFIG_MUSE_WAKEWORD_SENSITIVITY_HIGH
    return WW_SENSITIVITY_HIGH;
#else
    return WW_SENSITIVITY_DEFAULT;
#endif
}

bool wake_word_init(void) {
    atomic_store(&s_enabled, muse_settings_wakeword_on());
    int16_t *storage = heap_caps_malloc(PREROLL_FRAMES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    s_snapshot = heap_caps_malloc(PREROLL_FRAMES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!storage || !s_snapshot) {
        ESP_LOGE(TAG, "out of memory for the pre-roll - wake word off, push-to-talk still works");
        heap_caps_free(storage);
        heap_caps_free(s_snapshot);
        s_snapshot = NULL;
        return false;
    }
    muse_ww_ring_init(&s_preroll, storage, PREROLL_FRAMES);
    atomic_store(&s_ready, true);
    ESP_LOGI(TAG, "wake word ready: \"Hey Muse\", listening %s (wake.on and wake.off on the USB console, or the "
                  "web flasher's Device settings, turn it on and off)",
             atomic_load(&s_enabled) ? "on" : "off");
    return true;
}

bool wake_word_available(void) {
    return atomic_load(&s_ready);
}

bool wake_word_start(void) {
    if (s_runner) return true;
    if (!atomic_load(&s_ready)) return false;
    ww_config_t cfg = {
        .model = NULL,   // the embedded models/hey_muse.pte
        .sample_rate_hz = VOICE_MIC_RATE,
        .sensitivity = sensitivity(),
        .vad = WW_VAD_ENERGY,
    };
    s_runner = ww_runner_create(&cfg);
    if (!s_runner || !ww_runner_ok(s_runner)) {
        ww_runner_destroy(s_runner);
        s_runner = NULL;
        atomic_store(&s_ready, false);
        ESP_LOGE(TAG, "the \"Hey Muse\" model didn't load - wake word off, push-to-talk still works");
        return false;
    }
    muse_ww_ring_clear(&s_preroll);
    ESP_LOGI(TAG, "model loaded (internal RAM free %u B)", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return true;
}

void wake_word_stop(void) {
    if (!s_runner) return;
    ww_runner_destroy(s_runner);
    s_runner = NULL;
    muse_ww_ring_clear(&s_preroll);
    ESP_LOGI(TAG, "model unloaded (internal RAM free %u B)", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

bool wake_word_enabled(void) {
    return atomic_load(&s_enabled);
}

bool wake_word_feed(const int16_t *pcm, size_t frames) {
    if (!s_runner || !pcm) return false;
    muse_ww_ring_push(&s_preroll, pcm, frames);
    if (ww_runner_feed(s_runner, pcm, frames) != WW_EVENT_WAKE) return false;
    atomic_fetch_add(&s_wakes, 1);
    ESP_LOGI(TAG, "wake word heard: \"Hey Muse\", listening for speech");
    return true;
}

void wake_word_note_audio(const int16_t *pcm, size_t frames) {
    if (atomic_load(&s_ready) && pcm) muse_ww_ring_push(&s_preroll, pcm, frames);
}

bool wake_word_voiced(const int16_t *pcm, size_t frames) {
    return muse_wakeword_energy_voiced(pcm, frames, CONFIG_HOMEHUB_WAKE_SPEECH_RMS);
}

size_t wake_word_take_preroll(const int16_t **pcm) {
    *pcm = s_snapshot;
    if (!atomic_load(&s_ready)) return 0;
    size_t n = muse_ww_ring_snapshot(&s_preroll, s_snapshot, PREROLL_FRAMES);
    muse_ww_ring_clear(&s_preroll);
    return n;
}

void wake_word_reset(void) {
    if (!atomic_load(&s_ready)) return;
    muse_ww_ring_clear(&s_preroll);
    if (s_runner) ww_runner_reset(s_runner);
}

// ---- muse_settings.h's wake word opt-in: the full UI's own key, so every board keeps it the same way ----

bool muse_settings_wakeword_on(void) {
    nvs_handle_t h;
    uint8_t on = 0;
    if (nvs_open(MUSE_SETTINGS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, MUSE_SETTINGS_KEY_WAKEWORD, &on) != ESP_OK) on = 0;
        nvs_close(h);
    }
    return on;
}

void muse_settings_set_wakeword_on(bool on) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(MUSE_SETTINGS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = on ? nvs_set_u8(h, MUSE_SETTINGS_KEY_WAKEWORD, 1) : nvs_erase_key(h, MUSE_SETTINGS_KEY_WAKEWORD);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;   // already off
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "wake word setting could not be stored: %s", esp_err_to_name(err));
}

// ---- muse_wakeword_glue.h's opt-in API, for wake.on/wake.off, wakeword.disable and the owner reset ----

void muse_wakeword_set_enabled(bool on) {
    // As on the full UI: without a working detector nothing listens, and an
    // "on" saved now would start listening at a later boot nobody asked for.
    if (on && !atomic_load(&s_ready)) return;
    muse_settings_set_wakeword_on(on);
    bool was = atomic_exchange(&s_enabled, on);
    if (was != on) {
        ESP_LOGI(TAG, "wake word listening %s", on ? "on" : "off");
        led_status_show_wake_word(on);
    }
}

bool muse_wakeword_enabled(void) {
    return atomic_load(&s_enabled);
}

const char *muse_wakeword_runner_kind(void) {
    return atomic_load(&s_ready) ? "executorch" : "off";
}

void muse_wakeword_status(muse_wakeword_status_t *out) {
    if (!out) return;
    bool on = atomic_load(&s_enabled);
    *out = (muse_wakeword_status_t){
        .enabled = on,
        .listening = on && wake_word_available() && !voice_board_muted(),
        .runner = muse_wakeword_runner_kind(),
        .wakes = atomic_load(&s_wakes),
    };
}

// ---- The USB console (sdk_token_console.c) ----

bool wake_word_console(const char *line) {
    if (!strcmp(line, "wake") || !strcmp(line, "wake.on") || !strcmp(line, "wake.off")) {
        // The full UI's words and answer (muse_input.c).
        if (line[4] == '.') muse_wakeword_set_enabled(!strcmp(line, "wake.on"));
        muse_wakeword_status_t st;
        muse_wakeword_status(&st);
        printf("@wake {\"enabled\":%s,\"listening\":%s,\"runner\":\"%s\",\"wakes\":%u,\"cancels\":%u,"
               "\"submits\":%u,\"drops\":%u}\n",
               st.enabled ? "true" : "false", st.listening ? "true" : "false", st.runner, (unsigned)st.wakes,
               (unsigned)st.cancels, (unsigned)st.submits, (unsigned)st.dropped_frames);
        fflush(stdout);
        return true;
    }
    if (!strcmp(line, "status")) {
        // What the web flasher's Device settings reads: this board's one
        // setting there is the wake word.
        printf("@status {\"board\":\"%s\",\"device\":{\"fw\":\"%s\"},\"wake_word\":%s}\n",
               CONFIG_MUSE_DEVICE_MODEL_NAME, esp_app_get_description()->version,
               atomic_load(&s_enabled) ? "true" : "false");
        fflush(stdout);
        return true;
    }
    return false;
}
