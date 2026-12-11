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

// Runs main/identity.c against an in-memory config store. The build's token
// (CONFIG_GADGET_SDK_TOKEN) is BUILD_TOKEN; tests/test_link_identity.py
// passes both.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config_store.h"
#include "esp_mac.h"
#include "identity.h"

#define CHECK(cond, ...) do {                                                \
    if (!(cond)) {                                                           \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);               \
        fprintf(stderr, __VA_ARGS__);                                        \
        fputc('\n', stderr);                                                 \
        exit(1);                                                             \
    }                                                                        \
} while (0)

#define OTHER_TOKEN "mgst_BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBA"

#define MAX_ENTRIES 8

static struct {
    char key[32];
    char value[64];
} s_entries[MAX_ENTRIES];

static int find(const char *key) {
    for (int i = 0; i < MAX_ENTRIES; i++) {
        if (s_entries[i].key[0] && strcmp(s_entries[i].key, key) == 0) return i;
    }
    return -1;
}

bool config_get_str(const char *key, char *out, size_t buf_size) {
    int i = find(key);
    if (i < 0 || strlen(s_entries[i].value) >= buf_size) return false;
    strcpy(out, s_entries[i].value);
    return true;
}

bool config_set_str(const char *key, const char *value) {
    int i = find(key);
    for (int j = 0; i < 0 && j < MAX_ENTRIES; j++) {
        if (!s_entries[j].key[0]) i = j;
    }
    if (i < 0) return false;
    snprintf(s_entries[i].key, sizeof(s_entries[i].key), "%s", key);
    snprintf(s_entries[i].value, sizeof(s_entries[i].value), "%s", value);
    return true;
}

// The stored node id (no re-provisioning journal here).
bool config_get_node_id(char *out, size_t size) {
    return config_get_str("node_id", out, size) && out[0];
}
config_key_lookup_t config_read_node_id(char *out, size_t size) {
    out[0] = '\0';
    if (find("node_id") < 0) return CONFIG_KEY_NOT_FOUND;
    return config_get_node_id(out, size) ? CONFIG_KEY_FOUND : CONFIG_KEY_LOOKUP_ERROR;
}

// Pairing credentials (identity.c: a set-up gadget that stored no node id).
bool config_is_provisioned(void) {
    return find("access_token") >= 0 || find("auth_token") >= 0;
}
config_key_lookup_t config_key_lookup(const char *key) {
    return find(key) >= 0 ? CONFIG_KEY_FOUND : CONFIG_KEY_NOT_FOUND;
}

static void erase(const char *key) {
    int i = find(key);
    if (i >= 0) memset(&s_entries[i], 0, sizeof(s_entries[i]));
}

// The Wi-Fi STA MAC ends 11:22:33, the Bluetooth address 44:55:66 (zeros
// elsewhere); with NO_BT_ADDRESS the Bluetooth address can't be read.
esp_err_t esp_read_mac(uint8_t *mac, int type) {
    memset(mac, 0, 6);
    if (type == ESP_MAC_WIFI_STA) {
        mac[3] = 0x11, mac[4] = 0x22, mac[5] = 0x33;
    } else if (type == ESP_MAC_BT) {
#ifdef NO_BT_ADDRESS
        return ESP_FAIL;
#endif
        mac[3] = 0x44, mac[4] = 0x55, mac[5] = 0x66;
    } else {
        return ESP_FAIL;
    }
    return ESP_OK;
}

// The advertised name for the build's prefix (tests/test_link_identity.py
// builds this once per case, with EXPECT_BLE_NAME); the name never changes the
// node id (node ids: link_node_id_harness.c).
static void test_names(void) {
    identity_init();
    CHECK(strcmp(identity_node_id(), "gadget-112233") == 0, "node_id was %s", identity_node_id());
#ifdef EXPECT_BLE_NAME
    CHECK(strcmp(identity_ble_name(), EXPECT_BLE_NAME) == 0, "ble_name was %s, not %s",
          identity_ble_name(), EXPECT_BLE_NAME);
#endif
}

static void test_a_token_set_after_pairing_needs_pairing_again(void) {
    char paired[IDENTITY_SDK_TOKEN_HINT_LEN + 1] = "";
    identity_init();
    CHECK(strcmp(identity_sdk_token(), BUILD_TOKEN) == 0, "build token not used");
    CHECK(!identity_sdk_token_changed_since_pairing(paired, sizeof(paired)),
          "an unpaired gadget reported a changed token");

    identity_note_paired_sdk_token();
    CHECK(!identity_sdk_token_changed_since_pairing(paired, sizeof(paired)),
          "the token pairing used reported as changed");

    CHECK(identity_set_sdk_token(OTHER_TOKEN), "valid token refused");
    identity_init();
    CHECK(strcmp(identity_sdk_token(), OTHER_TOKEN) == 0, "stored token not used");
    CHECK(identity_sdk_token_changed_since_pairing(paired, sizeof(paired)),
          "a token set after pairing was not reported");
    CHECK(strcmp(paired, "mgst_AAAAAAA") == 0, "paired hint was %s", paired);

    identity_note_paired_sdk_token();
    CHECK(!identity_sdk_token_changed_since_pairing(NULL, 0),
          "pairing again did not take the new token");
}

static void test_unknown_or_tokenless_pairings(void) {
    char paired[IDENTITY_SDK_TOKEN_HINT_LEN + 1] = "";
    erase("pair_sdk_hint");
    CHECK(!identity_sdk_token_changed_since_pairing(paired, sizeof(paired)),
          "a pairing with no noted token reported a change");

    config_set_str("pair_sdk_hint", "none");
    CHECK(identity_sdk_token_changed_since_pairing(paired, sizeof(paired)),
          "a token added after a tokenless pairing was not reported");
    CHECK(strcmp(paired, "none") == 0, "paired hint was %s", paired);
}

int main(void) {
    test_names();
    test_a_token_set_after_pairing_needs_pairing_again();
    test_unknown_or_tokenless_pairings();
    puts("identity harness: PASS");
    return 0;
}
