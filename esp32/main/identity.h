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

#include <stdbool.h>
#include <stddef.h>

#define IDENTITY_SDK_TOKEN_LEN 48

// XXXXXX = last 3 WiFi STA MAC octets. The node id (lower hex) is the backend
// device identifier (device-token mint/refresh, link.register, chat turns);
// ble_name "MuseGadget-XXXXXX" (upper) is the advertised BLE name.
//
// Node ids: a new Link setup offers "gadget-XXXXXX" on every build of this
// SDK (identity_setup_node_id()); a product built for Muse's Home Link token
// offers "homelink-XXXXXX" (MUSE_NODE_ID_PREFIX, identity.c). Setup stores
// the id it offered with the device tokens (and K, on a Muse Gadget build;
// NVS "node_id"), and that stored id is the one in use (identity_node_id())
// until the next setup commits, so a device set up with "homelink-XXXXXX"
// keeps it through reboots, updates and token refreshes. A device not set up
// uses the setup id.
void identity_init(void);
const char *identity_node_id(void);
const char *identity_setup_node_id(void);
// Reads the stored setup again (identity_init() does it at boot): call once a
// setup has committed (stored new credentials) or been erased. Returns true
// when the id in use changed. The id in use is "" while a stored id can't be
// read (it's read again after a few tries, and by identity_paired_node_id()),
// and for credentials stored with none (below): never the setup id in the
// stored one's place.
bool identity_refresh_node_id(void);
// The id to mint, refresh or register with: identity_node_id(), read again
// when it's "". "": none to use (no device token goes out under a guess).
const char *identity_paired_node_id(void);
// Credentials stored without a node id come from a setup that stored none
// (firmware before ids were stored), which offered "homelink-XXXXXX" and had
// tokens issued for it. They're usable only where that's the id this build
// offers (the Home Link product); elsewhere the id in use is "" and boot
// clears them, and the device is set up again (app.c).
bool identity_unstored_id_usable(void);
const char *identity_ble_name(void);
const char *identity_mac(void);
const char *identity_device_id(void);
// The maker's SDK token: the one stored in NVS, else the build's
// (CONFIG_GADGET_SDK_TOKEN), else NULL. Call after identity_init().
const char *identity_sdk_token(void);
// Whether token looks like an SDK token, the way the build checks one.
bool identity_sdk_token_valid(const char *token);
// Stores a valid token in NVS; it's used from the next boot. False if token
// isn't valid or can't be stored.
bool identity_set_sdk_token(const char *token);

// The part of an SDK token gadgets.muse.ai shows: "mgst_" and 7 more.
#define IDENTITY_SDK_TOKEN_HINT_LEN 12
// Muse records a gadget's SDK token only when it pairs, so a token set later
// takes effect only after pairing again. Call when the gadget stores
// credentials from pairing or a mint, to remember the token they were issued
// for. config_clear_pairing() forgets it.
void identity_note_paired_sdk_token(void);
// True when the gadget is paired with another SDK token (or with none) than
// identity_sdk_token(), and needs pairing again to use it. paired_hint gets
// that token's hint, or "none". False when no token was noted, as for a
// gadget paired by older firmware.
bool identity_sdk_token_changed_since_pairing(char *paired_hint, size_t cap);
