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
#include "vocat_touch_idf.h"
#include "vocat_touch_profile.h"
#include "driver/gpio.h"
#include "driver/touch_sens.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include <inttypes.h>

typedef struct {
    int64_t at_us;
    uint32_t sequence;
    uint32_t raw[2], benchmark[2];
#if CONFIG_MUSE_VOCAT_TOUCH_TRACE
    uint32_t smooth[2];
#endif
} scan_t;

static const char *const TAG = "vocat_touch";
static const gpio_num_t pads[] = {GPIO_NUM_7, GPIO_NUM_6};
static touch_channel_handle_t channel[2];
static QueueHandle_t scans;

static uint32_t scan_number, last_received;
static two_pad_gestures_t gestures;

static bool IRAM_ATTR scan_done(touch_sensor_handle_t sensor, const touch_scan_done_event_data_t *event,
                                void *ctx)
{
    (void)sensor;
    (void)event;
    (void)ctx;
    scan_t scan = { .at_us = esp_timer_get_time(), .sequence = ++scan_number };
    for (unsigned i = 0; i < 2; i++) {
        /* S3 touch v2 has one sample configuration. A failed pair still
         * consumes its sequence number so the task sees the discontinuity. */
        if (touch_channel_read_data(channel[i], TOUCH_CHAN_DATA_TYPE_RAW, &scan.raw[i]) != ESP_OK ||
            touch_channel_read_data(channel[i], TOUCH_CHAN_DATA_TYPE_BENCHMARK, &scan.benchmark[i]) != ESP_OK)
            return false;
#if CONFIG_MUSE_VOCAT_TOUCH_TRACE
        touch_channel_read_data(channel[i], TOUCH_CHAN_DATA_TYPE_SMOOTH, &scan.smooth[i]);
#endif
    }
    BaseType_t wake = pdFALSE;
    xQueueSendFromISR(scans, &scan, &wake);
    return wake == pdTRUE;
}

esp_err_t vocat_touch_init(void)
{
    touch_sensor_sample_config_t sample[] = {
        TOUCH_SENSOR_V2_DEFAULT_SAMPLE_CONFIG(VOCAT_TOUCH_CHARGE_CYCLES, TOUCH_VOLT_LIM_L_0V5, TOUCH_VOLT_LIM_H_2V7),
    };
    touch_sensor_config_t config = TOUCH_SENSOR_DEFAULT_BASIC_CONFIG(1, sample);
    config.meas_interval_us = VOCAT_TOUCH_MEAS_INTERVAL_US;
    const touch_sensor_filter_config_t filter = TOUCH_SENSOR_DEFAULT_FILTER_CONFIG();
    const touch_event_callbacks_t callbacks = { .on_scan_done = scan_done };
    touch_sensor_handle_t sensor = NULL;
    bool enabled = false;
    scans = xQueueCreate(64, sizeof(scan_t));
    if (!scans) return ESP_ERR_NO_MEM;
    esp_err_t err = touch_sensor_new_controller(&config, &sensor);
    for (unsigned i = 0; err == ESP_OK && i < 2; ++i) {
        touch_channel_config_t chan = {
            .charge_speed = TOUCH_CHARGE_SPEED_7,
            .init_charge_volt = TOUCH_INIT_CHARGE_VOLT_DEFAULT,
            .active_thresh = {vocat_pad_calibration.active_threshold[i]},
        };
        err = touch_sensor_new_channel(sensor, pads[i], &chan, &channel[i]);
    }
    if (err == ESP_OK) err = touch_sensor_config_filter(sensor, &filter);
    if (err == ESP_OK) err = touch_sensor_register_callbacks(sensor, &callbacks, NULL);
    if (err == ESP_OK) {
        err = touch_sensor_enable(sensor);
        enabled = err == ESP_OK;
    }
    if (err == ESP_OK) err = touch_sensor_start_continuous_scanning(sensor);
    if (err != ESP_OK) {
        if (enabled) touch_sensor_disable(sensor);
        for (unsigned i = 0; i < 2; ++i) {
            if (channel[i]) touch_sensor_del_channel(channel[i]);
            channel[i] = NULL;
        }
        if (sensor) touch_sensor_del_controller(sensor);
        vQueueDelete(scans);
    }
    return err;
}

bool vocat_touch_poll(muse_capacitive_frame_t *frame)
{
    scan_t scan;
    if (xQueueReceive(scans, &scan, 0) != pdTRUE) return false;
    uint32_t missing = scan.sequence - last_received - 1;
    last_received = scan.sequence;
    bool ready = gestures.calibrated;
    two_pad_update(&gestures, &vocat_pad_calibration, &two_pad_default_policy,
                   scan.raw, scan.benchmark, scan.at_us, missing != 0, frame);
    if (!ready && gestures.calibrated) {
        ESP_LOGI(TAG, "baseline A/B=%ld/%ld noise=%lu/%lu",
                 (long)gestures.reference[0], (long)gestures.reference[1],
                 (unsigned long)gestures.noise[0], (unsigned long)gestures.noise[1]);
    }
#if CONFIG_MUSE_VOCAT_TOUCH_TRACE
    static int64_t previous_us;
    if (missing) ESP_LOGW(TAG, "missed %"PRIu32" scans; interval %"PRId64" us", missing, scan.at_us - previous_us);
    if (previous_us && scan.sequence % 256 == 0)
        ESP_LOGI(TAG, "paired scan interval %"PRId64" us", scan.at_us - previous_us);
    previous_us = scan.at_us;
    unsigned events = 0;
    for (unsigned i = 0; i < frame->count; i++) events |= 1u << frame->events[i];
    ESP_LOGI(TAG, "scan %"PRIu32" %"PRId64" %"PRIu32" %"PRIu32" %"PRIu32" %"PRIu32" %"PRIu32" %"PRIu32" %u %u %u %u",
             scan.sequence, scan.at_us, scan.raw[0], scan.raw[1], scan.smooth[0], scan.smooth[1],
             scan.benchmark[0], scan.benchmark[1], (unsigned)gestures.phase, (unsigned)frame->slider_position, events, (unsigned)gestures.calibrated);
#endif
    return true;
}
