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

#include "identity.h"

#include <stdatomic.h>
#include <stdio.h>
#include <ctype.h>
#include <string.h>

#include "esp_mac.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#if CONFIG_ESP_HOSTED_ENABLED
#include "esp_wifi.h"
#endif

#include "config_store.h"

static const char *TAG = "link.identity";

// Device identity. The device advertises over BLE as "MuseGadget-XXXXXX" and
// identifies itself to the remote service by its node id (device-token
// mint/refresh): a new setup offers "gadget-XXXXXX", and a set-up device
// keeps the id its setup stored (identity.h). XXXXXX = last 3 WiFi STA MAC
// octets in hex. Builds may change the visible BLE prefix
// (CONFIG_HOMEHUB_BLE_NAME_PREFIX) and bench boards add a suffix
// (CONFIG_HOMEHUB_BLE_NAME_SUFFIX). A product in the Muse Gadget catalog adds
// its model code (CONFIG_HOMEHUB_BLE_PRODUCT_CODE): MuseGadget-<PRODUCT>-XXXXXX,
// XXXXXX then from its Bluetooth address, or still from the Wi-Fi MAC on the
// ESP32 catalog boards (name_tail_is_bt_address()). None of them changes the
// node id.
#define BLE_NAME_PREFIX CONFIG_HOMEHUB_BLE_NAME_PREFIX CONFIG_HOMEHUB_BLE_NAME_SUFFIX
// Every build of this SDK offers gadget-XXXXXX. Firmware for a product whose
// devices hold Muse's Home Link device token defines MUSE_NODE_ID_PREFIX
// "homelink" (docs/product-integration.md).
#ifndef MUSE_NODE_ID_PREFIX
#define MUSE_NODE_ID_PREFIX "gadget"
#endif
_Static_assert(sizeof(MUSE_NODE_ID_PREFIX) > 1 && sizeof(MUSE_NODE_ID_PREFIX) - 1 <= 16,
               "MUSE_NODE_ID_PREFIX must be 1 to 16 characters");
// The id setups offered before setup stored it (identity_unstored_id_usable()).
#define UNSTORED_NODE_ID_PREFIX "homelink"
#define PRODUCT_CODE CONFIG_HOMEHUB_BLE_PRODUCT_CODE
// The name has to fit the scan response with the -XXXXXX tail.
_Static_assert(sizeof(BLE_NAME_PREFIX) - 1 + (sizeof(PRODUCT_CODE) > 1 ? sizeof(PRODUCT_CODE) : 0) <= 22,
               "BLE name prefix, suffix and product code together exceed 22 characters");

// The catalog names a product MuseGadget-<PRODUCT>-XXXXXX, XXXXXX the last
// three bytes of its Bluetooth address (what a BLE scan shows): a product
// code brings that tail with it, and CONFIG_HOMEHUB_BLE_NAME_BT_ADDRESS asks
// for it without one. Otherwise the tail is the Wi-Fi STA MAC's, as SDK
// boards have always advertised (MuseGadget-XXXXXX, the node_id's digits).
// ESP32 catalog boards may keep that tail with their code:
// CONFIG_HOMEHUB_BLE_NAME_TAIL_WIFI_MAC.
static bool name_tail_is_bt_address(void) {
#if CONFIG_HOMEHUB_BLE_NAME_BT_ADDRESS
    return true;
#elif CONFIG_HOMEHUB_BLE_NAME_TAIL_WIFI_MAC
    return false;
#else
    return PRODUCT_CODE[0] != '\0';
#endif
}

static char s_setup_node_id[32];
// The stored id, in two buffers so a reader of the one in use never sees it
// rewritten (it changes only when a setup commits).
static char s_stored_node_id[2][32];
static int s_stored_slot;
static _Atomic(const char *) s_node_id = "";
static char s_ble_name[32];
static char s_mac[18];
static char s_device_id[48];
// Set over serial (sdk_token_console.h), which the web flasher does after
// installing a build that has no token of its own.
static char s_sdk_token[IDENTITY_SDK_TOKEN_LEN + 1];

#define SDK_TOKEN_KEY "sdk_token"
// Cleared with the pairing credentials (config_clear_pairing).
#define PAIRED_SDK_TOKEN_KEY "pair_sdk_hint"
#define NO_SDK_TOKEN_HINT "none"

void identity_init(void) {
    uint8_t mac[6] = {0};
#if CONFIG_ESP_HOSTED_ENABLED
    /* The STA MAC is the Wi-Fi coprocessor's: app_run() brings Wi-Fi up first.
     * It names the device to Muse, so retry a failed call before using zeros. */
    esp_err_t err = esp_wifi_get_mac(WIFI_IF_STA, mac);
    for (int i = 0; i < 4 && err != ESP_OK; i++) {
        vTaskDelay(pdMS_TO_TICKS(250));
        err = esp_wifi_get_mac(WIFI_IF_STA, mac);
    }
#else
    esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
#endif
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "STA MAC unavailable (%s); using zeros", esp_err_to_name(err));
    }
    snprintf(s_setup_node_id, sizeof(s_setup_node_id), "%s-%02x%02x%02x",
             MUSE_NODE_ID_PREFIX, mac[3], mac[4], mac[5]);
    identity_refresh_node_id();
    uint8_t tail[6];
    memcpy(tail, mac, sizeof(tail));
    if (name_tail_is_bt_address() && esp_read_mac(tail, ESP_MAC_BT) != ESP_OK) {
        ESP_LOGW(TAG, "no Bluetooth address; the name ends in the Wi-Fi MAC's bytes");
        memcpy(tail, mac, sizeof(tail));
    }
    snprintf(s_ble_name, sizeof(s_ble_name), BLE_NAME_PREFIX "%s%s-%02X%02X%02X",
             PRODUCT_CODE[0] ? "-" : "", PRODUCT_CODE, tail[3], tail[4], tail[5]);
    snprintf(s_mac, sizeof(s_mac), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(s_device_id, sizeof(s_device_id), "hatch-link:%s", s_mac);
    ESP_LOGI(TAG, "node_id=%s ble_name=%s", identity_node_id(), s_ble_name);

    char stored[sizeof(s_sdk_token) + 1];
    if (config_get_str(SDK_TOKEN_KEY, stored, sizeof(stored))) {
        if (identity_sdk_token_valid(stored)) {
            memcpy(s_sdk_token, stored, sizeof(s_sdk_token));
        } else {
            ESP_LOGW(TAG, "ignoring an invalid stored SDK token");
        }
    }
}

// identity_refresh_node_id() runs on more than one task (a setup's commit, a token refresh, a connect): one at a time.
static atomic_flag s_refreshing = ATOMIC_FLAG_INIT;
#define NODE_ID_READ_TRIES 3

bool identity_refresh_node_id(void) {
    while (atomic_flag_test_and_set(&s_refreshing)) vTaskDelay(1);
    const char *before = atomic_load(&s_node_id);
    const char *use;
    char stored[sizeof(s_stored_node_id[0])];
    config_key_lookup_t found = config_read_node_id(stored, sizeof(stored));
    for (int i = 1; found == CONFIG_KEY_LOOKUP_ERROR && i < NODE_ID_READ_TRIES; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
        found = config_read_node_id(stored, sizeof(stored));
    }
    if (found == CONFIG_KEY_FOUND) {
        // The id this device was set up with: never renamed.
        if (strcmp(stored, before) == 0) {
            atomic_flag_clear(&s_refreshing);
            return false;
        }
        s_stored_slot ^= 1;
        memcpy(s_stored_node_id[s_stored_slot], stored, sizeof(stored));
        use = s_stored_node_id[s_stored_slot];
    } else if (found == CONFIG_KEY_LOOKUP_ERROR) {
        // A stored id that can't be read is no proof there's none: no id until it reads (identity_paired_node_id()
        // reads it again), never the setup id in its place.
        ESP_LOGW(TAG, "the stored node id can't be read; none in use until it can");
        use = "";
    } else if ((config_is_provisioned() || config_key_lookup("access_token") == CONFIG_KEY_LOOKUP_ERROR
                || config_key_lookup("auth_token") == CONFIG_KEY_LOOKUP_ERROR)
               && !identity_unstored_id_usable()) {
        // Credentials stored with none (firmware before ids were stored: their tokens are homelink-XXXXXX's), or
        // ones there that can't be read (no proof there are none): no id to use them under (boot unpairs such a
        // setup, app.c).
        use = "";
    } else {
        use = s_setup_node_id;   // not set up
    }
    atomic_store(&s_node_id, use);
    atomic_flag_clear(&s_refreshing);
    return strcmp(before, use) != 0;
}

const char *identity_node_id(void) { return atomic_load(&s_node_id); }

const char *identity_paired_node_id(void) {
    const char *node = identity_node_id();
    if (!node[0]) {
        identity_refresh_node_id();   // read again: one that couldn't be read before may read now
        node = identity_node_id();
    }
    return node;
}
const char *identity_setup_node_id(void) { return s_setup_node_id; }
bool identity_unstored_id_usable(void) { return strcmp(MUSE_NODE_ID_PREFIX, UNSTORED_NODE_ID_PREFIX) == 0; }
const char *identity_ble_name(void) { return s_ble_name; }
const char *identity_mac(void) { return s_mac; }
const char *identity_device_id(void) { return s_device_id; }
const char *identity_sdk_token(void) {
    if (s_sdk_token[0]) return s_sdk_token;
    return CONFIG_GADGET_SDK_TOKEN[0] ? CONFIG_GADGET_SDK_TOKEN : NULL;
}

// The same check as cmake/validate_config.cmake: "mgst_", then base64url of
// 32 bytes, whose last character carries only four bits.
bool identity_sdk_token_valid(const char *token) {
    if (!token || strlen(token) != IDENTITY_SDK_TOKEN_LEN || strncmp(token, "mgst_", 5) != 0) {
        return false;
    }
    for (const char *c = token + 5; *c; c++) {
        if (!isalnum((unsigned char)*c) && *c != '_' && *c != '-') return false;
    }
    return strchr("AEIMQUYcgkosw048", token[IDENTITY_SDK_TOKEN_LEN - 1]) != NULL;
}

// Pairing and the API client take the token at boot, so it stays the same
// until the next one.
bool identity_set_sdk_token(const char *token) {
    return identity_sdk_token_valid(token) && config_set_str(SDK_TOKEN_KEY, token);
}

static void sdk_token_hint(char out[IDENTITY_SDK_TOKEN_HINT_LEN + 1]) {
    const char *token = identity_sdk_token();
    snprintf(out, IDENTITY_SDK_TOKEN_HINT_LEN + 1, "%.*s", IDENTITY_SDK_TOKEN_HINT_LEN,
             token ? token : NO_SDK_TOKEN_HINT);
}

void identity_note_paired_sdk_token(void) {
    char hint[IDENTITY_SDK_TOKEN_HINT_LEN + 1];
    sdk_token_hint(hint);
    if (!config_set_str(PAIRED_SDK_TOKEN_KEY, hint)) {
        ESP_LOGW(TAG, "couldn't store which SDK token pairing used");
    }
}

bool identity_sdk_token_changed_since_pairing(char *paired_hint, size_t cap) {
    char paired[IDENTITY_SDK_TOKEN_HINT_LEN + 1];
    if (!config_get_str(PAIRED_SDK_TOKEN_KEY, paired, sizeof(paired))) return false;
    char current[IDENTITY_SDK_TOKEN_HINT_LEN + 1];
    sdk_token_hint(current);
    if (strcmp(paired, current) == 0) return false;
    if (paired_hint && cap) snprintf(paired_hint, cap, "%s", paired);
    return true;
}
