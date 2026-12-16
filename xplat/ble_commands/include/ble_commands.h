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

// Muse commands for a gadget's Bluetooth LE: ble.state, ble.power,
// ble.advertise, ble.scan, ble.connect, ble.disconnect, ble.discover,
// ble.read, ble.write and ble.subscribe, over the central in ble_client.h.
// Every firmware runs them one at a time on its own task: the ESP32's
// (esp32/main/ble_commands_task.c, CONFIG_HOMEHUB_BLE_COMMANDS) replies
// through noise_ctrl_send_command_result().

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

// Wording where a port's Bluetooth differs from the ESP32's. Each NULL keeps
// the ESP32's.
typedef struct {
    const char *off;               // ble_off's message
    const char *start_failed;      // ble.power on failed
    const char *stop_failed;       // ble.power off failed
    const char *keeps_advertising; // set: advertising never stops, and ble.advertise
                                   // with enabled false answers "unsupported" with this
    const char *error_label;       // an unknown error's: "<what> failed (<label> <rc>)"
} ble_commands_text_t;

// What the commands need from the rest of the firmware.
typedef struct {
    bool (*power)(bool on);              // bring the stack up or down
    bool (*is_on)(void);
    void (*advertise)(bool on, int interval_ms);   // interval 0: unchanged
    bool (*is_advertising)(void);
    int (*adv_interval_ms)(void);
    bool (*own_address)(uint8_t addr[6]);          // little-endian
    const char *(*name)(void);
    bool (*peripheral_connected)(void);            // a phone is connected to us
    void (*set_wifi_first)(bool on);
    bool (*wifi_first)(void);
    // The rest are optional (the ESP32 leaves them unset).
    int (*max_connections)(void);   // the controller's, a phone's included; > 0: in ble.state
    bool central_only;              // power and is_on are the central role alone: the
                                    // advertising and the phone's link stay up either way
    void *(*alloc)(size_t n);       // zeroed memory for a scan's devices and a
                                    // subscription's values, freed with free(); NULL: calloc
    const ble_commands_text_t *text;
} ble_commands_ops_t;

void ble_commands_init(const ble_commands_ops_t *ops);

// Add the commands to link.register's commands_v2 object.
void ble_commands_register(cJSON *commands);

// Whether `command` is one of these.
bool ble_commands_handles(const char *command);

// What a firmware's task does when a session ends: closes the connections
// and subscriptions the commands opened, and gives Wi-Fi its radio priority
// back if a command took it. Now, on the calling task.
void ble_commands_cleanup(void);

// Run one command now, on the calling task, and return its result
// ({"ok": true, "payload": ...} or an error). A firmware's task uses this;
// so do the host tests.
cJSON *ble_commands_run(const char *command, const cJSON *params);

// {"ok": false, "error": {"code": code, "message": message}}, for a
// firmware's task.
cJSON *ble_commands_error(const char *code, const char *message);

#ifdef __cplusplus
}
#endif
