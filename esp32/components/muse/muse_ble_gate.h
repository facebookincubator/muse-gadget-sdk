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

/*
 * Muse's phone setup service (muse_ble.c, Wi-Fi builds): which writes it
 * takes. Every write needs a passkey-authenticated LE Secure Connections
 * bond (the code on the screen). The ones that change the gadget's Wi-Fi or
 * Muse account (Wi-Fi credentials, the Muse host, VM and token) are taken
 * only while the gadget isn't set up (no device token, no Muse token set by
 * hand), or within MUSE_BLE_SETUP_WINDOW_US after the user turns Phone setup
 * on in Settings. Once set up, they're refused until Reset pairing (as setup
 * v2's own rules). Only the BLE write is gated; the USB console's lines run
 * with no window (muse_ble.c). Pure, for the host tests.
 */

#include <stdbool.h>
#include <stdint.h>

#define MUSE_BLE_SETUP_WINDOW_US (10LL * 60 * 1000 * 1000)

/* A command that changes the gadget's Wi-Fi or Muse account. */
bool muse_ble_gate_is_provisioning(const char *cmd);

/* Whether cmd may run: set_up = a device token (or a hand-set Muse token) is
 * stored; token_parts = a token's earlier parts are kept in RAM, in order on
 * this connection; window_until_us = the end of the user's setup window (0:
 * none). A hatch.token+ only continues such a token: one whose earlier parts
 * were dropped or lost is refused, set up or not, so no fragment is ever
 * stored. */
bool muse_ble_gate_allows(const char *cmd, bool set_up, bool token_parts, int64_t now_us, int64_t window_until_us);

/* Whether a write may come over this link at all: encrypted with a bond
 * made with the passkey (authenticated) over LE Secure Connections. Keys
 * from a legacy pairing never count, whatever the build's security manager
 * options allow for other BLE roles. */
bool muse_ble_gate_link_ok(bool encrypted, bool authenticated, bool secure_connections);

/* Whether the phone-owned secrets (pending Wi-Fi credentials, a token's
 * parts) kept for connection generation from (0: not a phone's) belong to a
 * link that's gone: conn_gen is the latest connection's generation, ended_gen
 * the last one that ended (equal while no link is up). Any link but the live
 * one, so two links ending back to back both lose theirs. */
bool muse_ble_gate_secrets_stale(unsigned from, unsigned conn_gen, unsigned ended_gen);
