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
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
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
static atomic_bool s_loaded;   // s_enabled holds the saved setting (wake_word_init ran)
static atomic_bool s_listening;   // the model is hearing the mic now (wake_word_listening)
static atomic_uint s_wakes;
// Disable generation, as on the full UI: bumped by every disable. A listen
// takes the value when it starts (wake_word_arm), and its wake's note goes on
// only while it's unchanged, so off and on again still drops that note.
static atomic_uint s_disables;
// One change of the setting at a time, boot's load of it included: a lock
// that needs no setting up, so a USB wake.off before voice starts waits too.
static atomic_flag s_set_busy = ATOMIC_FLAG_INIT;
static void set_lock(void) {
    while (atomic_flag_test_and_set(&s_set_busy)) vTaskDelay(1);
}
static void set_unlock(void) {
    atomic_flag_clear(&s_set_busy);
}

static atomic_uint s_arm_gen;   // set by the voice task; Muse's session reads it (muse_hatch_turn_guard)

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
    set_lock();   // a change meanwhile comes after the load, never under it
    atomic_store(&s_enabled, muse_settings_wakeword_on());
    atomic_store(&s_loaded, true);
    set_unlock();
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

void wake_word_arm(void) {
    atomic_store(&s_arm_gen, atomic_load(&s_disables));
}

bool wake_word_turn_wanted(void) {
    return atomic_load(&s_enabled) && atomic_load(&s_disables) == atomic_load(&s_arm_gen);
}

void wake_word_listening(bool on) {
    atomic_store(&s_listening, on);
    led_status_set_wake_listening(on);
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

static bool store_wakeword(bool on) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(MUSE_SETTINGS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = on ? nvs_set_u8(h, MUSE_SETTINGS_KEY_WAKEWORD, 1) : nvs_erase_key(h, MUSE_SETTINGS_KEY_WAKEWORD);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;   // already off
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "wake word setting could not be stored: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

void muse_settings_set_wakeword_on(bool on) {
    (void)store_wakeword(on);
}

bool muse_settings_wakeword_saved(void) {
    return muse_settings_wakeword_on();   // read from NVS each time on this path
}

// ---- muse_wakeword_glue.h's opt-in API, for wake.on/wake.off, wakeword.disable and the owner reset ----

// False when the change couldn't be saved. Off always takes effect at once,
// saved or not; on only once it's saved, and only with a working detector
// (as on the full UI: an "on" saved without one would start listening at a
// later boot nobody asked for).
static bool set_enabled_locked(bool on) {
    if (on && !atomic_load(&s_ready)) return true;   // refused, not failed: the status says off
    bool stored = true;
    if (on) {
        stored = store_wakeword(true);
        if (!stored) return false;
    } else {
        atomic_fetch_add(&s_disables, 1);   // the note of a wake already heard goes too
    }
    bool was = atomic_exchange(&s_enabled, on);
    if (!on) stored = store_wakeword(false);
    if (was != on) {
        ESP_LOGI(TAG, "wake word listening %s", on ? "on" : "off");
        led_status_show_wake_word(on);
    }
    return stored;
}

// One change at a time (the USB console, Muse's wakeword.disable, an owner
// reset): what's saved and what's live never end up apart.
static bool set_enabled(bool on) {
    set_lock();
    bool ok = set_enabled_locked(on);
    set_unlock();
    return ok;
}

void muse_wakeword_set_enabled(bool on) {
    (void)set_enabled(on);
}

bool wake_word_disable(void) {
    return set_enabled(false);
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
        .listening = on && atomic_load(&s_listening),
        .runner = muse_wakeword_runner_kind(),
        .wakes = atomic_load(&s_wakes),
    };
}

// ---- The USB console (sdk_token_console.c) ----

bool wake_word_console(const char *line) {
    if (!strcmp(line, "wake") || !strcmp(line, "wake.on") || !strcmp(line, "wake.off")) {
        // The full UI's words and answer (muse_input.c); a change that
        // couldn't be saved says so instead.
        if (line[4] == '.' && !set_enabled(!strcmp(line, "wake.on"))) {
            printf("@wake error: the setting couldn't be saved\n");
            fflush(stdout);
            return true;
        }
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
        // The saved setting: what the next boot does (an off that couldn't
        // be saved shows as still on).
        bool on = muse_settings_wakeword_saved();
        printf("@status {\"board\":\"%s\",\"device\":{\"fw\":\"%s\"},\"wake_word\":%s}\n",
               CONFIG_MUSE_DEVICE_MODEL_NAME, esp_app_get_description()->version, on ? "true" : "false");
        fflush(stdout);
        return true;
    }
    return false;
}
