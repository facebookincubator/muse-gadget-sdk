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

// The task the ble.* commands (xplat/ble_commands, CONFIG_HOMEHUB_BLE_COMMANDS)
// run on, one at a time; each replies through noise_ctrl_send_command_result().

#include <stdint.h>

#include "ble_commands.h"

#ifdef __cplusplus
extern "C" {
#endif

// on_ws_command() for these: queues the command and returns {"_async": true},
// or an error result.
cJSON *ble_commands_handle(const char *command, const cJSON *params,
                           const char *request_id, uint64_t session_generation);

// The Muse session ended. Nothing owns the connections and subscriptions it
// opened any more, so they are closed, and Wi-Fi gets its radio priority back
// if a command took it. Returns at once; the work (ble_commands_cleanup()) runs
// on the command task after the command in progress, and before any from a
// later session.
void ble_commands_session_ended(void);

#ifdef __cplusplus
}
#endif
