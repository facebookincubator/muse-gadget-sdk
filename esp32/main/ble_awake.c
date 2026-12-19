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

// See ble_awake.h.

#include "ble_awake.h"

#if CONFIG_BT_CTRL_MODEM_SLEEP_MODE_1

#include <stdbool.h>
#include <sys/lock.h>

#include "esp_bt.h"
#include "esp_log.h"

static const char *TAG = "link.ble";

static _lock_t s_lock;     // the count and the controller calls, together
static int s_holds;
static bool s_said;

// With s_lock held.
static void keep_awake(bool awake) {
    esp_err_t err = awake ? esp_bt_sleep_disable() : esp_bt_sleep_enable();
    // Not up (BLE off, or not started yet): it starts with modem sleep on,
    // and ble_awake_controller_up() applies a hold then.
    if (err == ESP_ERR_INVALID_STATE) return;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "BLE modem sleep %s: %s", awake ? "off" : "on", esp_err_to_name(err));
        return;
    }
    if (!awake) return;
    // Turning modem sleep off doesn't wake a controller already asleep until
    // its next event (an advertisement, or none while it's idle): wake it.
    if (esp_bt_controller_is_sleeping()) esp_bt_controller_wakeup_request();
    if (!s_said) {
        s_said = true;
        ESP_LOGI(TAG, "BLE controller stays awake while Wi-Fi scans or joins");
    }
}

void ble_awake_hold(void) {
    _lock_acquire(&s_lock);
    if (s_holds++ == 0) keep_awake(true);
    _lock_release(&s_lock);
}

void ble_awake_release(void) {
    _lock_acquire(&s_lock);
    if (s_holds > 0 && --s_holds == 0) keep_awake(false);
    _lock_release(&s_lock);
}

void ble_awake_controller_up(void) {
    _lock_acquire(&s_lock);
    if (s_holds > 0) keep_awake(true);
    _lock_release(&s_lock);
}

#endif  // CONFIG_BT_CTRL_MODEM_SLEEP_MODE_1
