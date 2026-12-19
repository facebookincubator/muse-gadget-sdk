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

/*
 * Muse's ble.* commands on the AI Toy: the shared xplat/ble_commands (the ESP32 Home Link's), over the board's central
 * (ble_client.h: lc_ble_bk.c on Armino's host, a fake in host/test_ble.c). What is the board's own: how link.register
 * describes the commands (lc_ble_cmds), its wording (lc_ble_text), and the advertising data its central decodes
 * (lc_ble.c).
 *
 * Errors beyond ble_client.h's: ATT errors from the peer at 0x100 + code, link (HCI) errors at 0x200 + reason; a link
 * the peer or a supervision timeout ended comes back as BLE_CLIENT_EDISCONNECTED.
 */
#ifndef LC_BLE_H
#define LC_BLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ble_client.h"
#include "ble_commands.h"
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LC_BC_ATT(code) (0x100 + (code))
#define LC_BC_LINK(reason) (0x200 + (reason))

/* The table Muse sees (link.register): name, description, params JSON, timeout. */
typedef struct {
	const char *name;
	const char *description;
	const char *params;
	uint32_t timeout_ms;
} lc_cmd_desc_t;
extern const lc_cmd_desc_t lc_ble_cmds[];
extern const int lc_ble_cmd_count;

/* ble_commands_ops_t.text: the central role is all ble.power turns, and the advertising stays. */
extern const ble_commands_text_t lc_ble_text;

/* Shared by the board's central: the advertising data's fields merged into d (name, UUIDs, manufacturer data,
 * TX power), and a case-insensitive "contains". */
void lc_adv_merge(ble_client_dev_t *d, const uint8_t *data, size_t len);
bool lc_name_matches(const char *name, const char *filter);
/* 0x180F == 0000180f-0000-1000-8000-00805f9b34fb. */
bool lc_uuid_eq(const ble_client_uuid_t *a, const ble_client_uuid_t *b);

#ifdef __cplusplus
}
#endif

#endif
