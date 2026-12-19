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

#pragma once
// What main/ble_awake.c uses of ESP-IDF's esp32c3-family controller API
// (components/bt/include/esp32c3/include/esp_bt.h): tests/ble_awake_harness.c
// implements it over a fake controller.
#include <stdbool.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_STATE 0x103
const char *esp_err_to_name(esp_err_t err);
esp_err_t esp_bt_sleep_enable(void);
esp_err_t esp_bt_sleep_disable(void);
bool esp_bt_controller_is_sleeping(void);
void esp_bt_controller_wakeup_request(void);
