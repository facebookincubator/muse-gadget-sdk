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

// The BLE controller kept out of modem sleep while Wi-Fi scans or joins.
//
// The boards that light-sleep with the screen dark on battery (the S3 ones
// with CONFIG_PM_ENABLE) let the controller sleep between BLE events
// (CONFIG_BT_CTRL_MODEM_SLEEP_MODE_1). Asleep, it lets go of the RF and PHY it
// shares with Wi-Fi (esp_phy_disable(PHY_MODEM_BT) in ESP-IDF's
// components/bt/controller/esp32c3/bt.c), every time it's idle, which is
// most of the time while it only advertises or nothing at all. With
// coexistence running, Wi-Fi is awake only in its own time slices, even at
// WIFI_PS_NONE (the driver's "Coexist!!! Wi-Fi station would only keep waked
// when available"), so the RF goes off and on around Wi-Fi's slices while it
// listens for access points. Those boards stopped finding weak networks once
// BLE came up, with BLE advertising or not; the C5, whose controller doesn't
// sleep, keeps finding them beside BLE.
//
// wifi_mgr holds the controller awake from the start of a scan or a join
// (wifi_mgr_connect()) to its end; it sleeps again between them and once
// Wi-Fi is connected, as before. A build whose controller doesn't sleep has
// nothing to hold: these do nothing.

#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#if CONFIG_BT_CTRL_MODEM_SLEEP_MODE_1

// Keeps the controller awake until the matching ble_awake_release(): holds
// nest, from any task. One taken before the controller is up applies once it
// is (ble_awake_controller_up()).
void ble_awake_hold(void);
void ble_awake_release(void);
// The controller was just enabled (it starts with modem sleep on): applies
// any hold that's in place.
void ble_awake_controller_up(void);

#else

static inline void ble_awake_hold(void) {}
static inline void ble_awake_release(void) {}
static inline void ble_awake_controller_up(void) {}

#endif

#ifdef __cplusplus
}
#endif
