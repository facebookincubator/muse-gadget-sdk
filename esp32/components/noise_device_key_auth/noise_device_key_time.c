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

#include "noise_device_key_time.h"

#include <stdatomic.h>
#include <stdint.h>
#include <sys/time.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"

#ifndef NOISE_DEVICE_KEY_BUILD_TIME_FLOOR
#error "NOISE_DEVICE_KEY_BUILD_TIME_FLOOR must come from the component's CMakeLists.txt"
#endif

static const char *TAG = "device_key.time";

// Kept as "link_time", the name earlier firmware saved the floor under, so a
// device updated to this code keeps it.
#define NVS_NAMESPACE "link_time"
#define NVS_FLOOR_KEY "floor"
// A connected device rarely re-reads the clock, so a timer keeps the
// retained floor current (what a panic or watchdog reset can lose) and saves
// its advance to NVS once per persist step.
#define PERSIST_CHECK_US (60LL * 1000000)

static atomic_bool s_synced;
static bool s_started;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static noise_device_key_time_state_t s_state;
static esp_timer_handle_t s_persist_timer;
// Survives a software reset, not a power cycle. Written only once
// noise_device_key_time_init() has read what the previous boot left.
#if CONFIG_SOC_RTC_FAST_MEM_SUPPORTED || CONFIG_SOC_RTC_SLOW_MEM_SUPPORTED
static RTC_NOINIT_ATTR noise_device_key_time_retained_t s_retained;
#else
static __NOINIT_ATTR noise_device_key_time_retained_t s_retained;   /* no RTC memory (the C61) */
#endif
static bool s_retaining;

static uint64_t read_floor(void) {
    int64_t mono = esp_timer_get_time();
    taskENTER_CRITICAL(&s_lock);
    uint64_t floor = noise_device_key_time_state_floor(&s_state, mono);
    if (s_retaining) noise_device_key_time_retained_store(&s_retained, floor);
    taskEXIT_CRITICAL(&s_lock);
    return floor;
}

// esp_restart() (an OTA, a restart after setup) runs this last.
static void retain_floor_on_shutdown(void) {
    (void)read_floor();
}

static void on_sntp_sync(struct timeval *tv) {
    atomic_store(&s_synced, true);
    ESP_LOGI(TAG, "SNTP sync: %lld (floor %llu)", (long long)tv->tv_sec,
             (unsigned long long)read_floor());
}

// NVS writes need an internal-RAM stack; callers (Muse chat) may run on PSRAM.
static void persist_floor_task(void *arg) {
    uint64_t floor = (uint64_t)(uintptr_t)arg;
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_u64(nvs, NVS_FLOOR_KEY, floor);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "time floor not saved: %s", esp_err_to_name(err));
        taskENTER_CRITICAL(&s_lock);
        if (s_state.saved_unix_s == floor) s_state.saved_unix_s = 0;
        taskEXIT_CRITICAL(&s_lock);
    }
    vTaskDelete(NULL);
}

// Saves the floor once it has advanced a persist step, from evidence or with
// the monotonic clock.
static void persist_floor_if_due(void) {
    int64_t mono = esp_timer_get_time();
    uint64_t floor = 0;
    taskENTER_CRITICAL(&s_lock);
    bool due = noise_device_key_time_state_persist_due(&s_state, mono, &floor);
    taskEXIT_CRITICAL(&s_lock);
    // Unix seconds fit the 32-bit task argument until 2106.
    if (!due || floor > UINTPTR_MAX) return;
    if (xTaskCreate(persist_floor_task, "time_floor", 3072,
                    (void *)(uintptr_t)floor, 3, NULL) != pdPASS) {
        ESP_LOGW(TAG, "time floor not saved: no task");
        taskENTER_CRITICAL(&s_lock);
        if (s_state.saved_unix_s == floor) s_state.saved_unix_s = 0;
        taskEXIT_CRITICAL(&s_lock);
    }
}

static void persist_timer_cb(void *arg) {
    (void)arg;
    (void)read_floor();
    persist_floor_if_due();
}

void noise_device_key_time_init(void) {
    if (s_started) return;
    s_started = true;

    uint64_t stored = 0;
    nvs_handle_t nvs;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs) == ESP_OK) {
        if (nvs_get_u64(nvs, NVS_FLOOR_KEY, &stored) != ESP_OK) stored = 0;
        nvs_close(nvs);
    }
    uint64_t build = (uint64_t)NOISE_DEVICE_KEY_BUILD_TIME_FLOOR;
    // The stored and retained floors held before this boot started.
    taskENTER_CRITICAL(&s_lock);
    uint64_t retained = noise_device_key_time_retained_load(&s_retained);
    s_state = noise_device_key_time_state_boot(build, stored, retained, esp_timer_get_time());
    s_retaining = true;
    taskEXIT_CRITICAL(&s_lock);
    esp_err_t err = esp_register_shutdown_handler(retain_floor_on_shutdown);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "time floor shutdown hook unavailable: %s", esp_err_to_name(err));
    }

    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(CONFIG_HOMEHUB_SNTP_SERVER);
    config.sync_cb = on_sntp_sync;
    config.wait_for_sync = false;
    err = esp_netif_sntp_init(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SNTP init failed: %s", esp_err_to_name(err));
    }

    const esp_timer_create_args_t timer = {
        .callback = persist_timer_cb,
        .name = "time_floor",
    };
    err = esp_timer_create(&timer, &s_persist_timer);
    if (err == ESP_OK) err = esp_timer_start_periodic(s_persist_timer, PERSIST_CHECK_US);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "time floor timer unavailable: %s", esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "time floor %llu (build %llu, stored %llu, retained %llu), SNTP %s",
             (unsigned long long)read_floor(), (unsigned long long)build,
             (unsigned long long)stored, (unsigned long long)retained,
             CONFIG_HOMEHUB_SNTP_SERVER);
    persist_floor_if_due();
}

noise_device_key_time_status_t noise_device_key_time_trusted_now(uint64_t *now_unix_s) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint64_t now = tv.tv_sec > 0 ? (uint64_t)tv.tv_sec : 0;
    uint64_t floor = read_floor();
    noise_device_key_time_status_t status = noise_device_key_time_evaluate(atomic_load(&s_synced), now, floor);
    if (status == NOISE_DEVICE_KEY_TIME_BELOW_FLOOR) {
        ESP_LOGW(TAG, "clock %llu is %llu s below the floor %llu",
                 (unsigned long long)now, (unsigned long long)(floor - now),
                 (unsigned long long)floor);
    }
    if (status == NOISE_DEVICE_KEY_TIME_TRUSTED && now_unix_s) *now_unix_s = now;
    return status;
}

uint64_t noise_device_key_time_floor(void) {
    return read_floor();
}

void noise_device_key_time_note_authenticated(uint64_t evidence_unix_s) {
    int64_t mono = esp_timer_get_time();
    taskENTER_CRITICAL(&s_lock);
    noise_device_key_time_state_note(&s_state, evidence_unix_s, mono);
    if (s_retaining) noise_device_key_time_retained_store(&s_retained, noise_device_key_time_state_floor(&s_state, mono));
    taskEXIT_CRITICAL(&s_lock);
    persist_floor_if_due();
}
