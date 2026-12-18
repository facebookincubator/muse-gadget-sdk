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

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config_store.h"
#include "device_key.h"
#include "nvs.h"

#define MAX_ENTRIES 24
#define KEY_BYTES 32
#define VALUE_BYTES 256

#define CHECK(cond, ...) do {                                                \
    if (!(cond)) {                                                           \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);               \
        fprintf(stderr, __VA_ARGS__);                                        \
        fputc('\n', stderr);                                                 \
        exit(1);                                                             \
    }                                                                        \
} while (0)

typedef struct {
    bool used;
    char key[KEY_BYTES];
    char value[VALUE_BYTES];
} fake_entry_t;

typedef enum {
    PENDING_NONE,
    PENDING_SET,
    PENDING_ERASE,
} pending_kind_t;

static fake_entry_t s_entries[MAX_ENTRIES];
static pending_kind_t s_pending_kind;
static char s_pending_key[KEY_BYTES];
static char s_pending_value[VALUE_BYTES];
static esp_err_t s_open_error;
static const char *s_get_error_key;
static const char *s_commit_error_key;
static bool s_require_endpoints_erased_first;
// Runs once, the next time key is read: what another task does meanwhile.
static const char *s_hook_key;
static void (*s_hook)(void);


static fake_entry_t *find_entry(const char *key) {
    for (size_t i = 0; i < MAX_ENTRIES; i++) {
        if (s_entries[i].used && strcmp(s_entries[i].key, key) == 0) {
            return &s_entries[i];
        }
    }
    return NULL;
}

static void fake_put(const char *key, const char *value) {
    fake_entry_t *entry = find_entry(key);
    if (!entry) {
        for (size_t i = 0; i < MAX_ENTRIES; i++) {
            if (!s_entries[i].used) {
                entry = &s_entries[i];
                entry->used = true;
                snprintf(entry->key, sizeof(entry->key), "%s", key);
                break;
            }
        }
    }
    CHECK(entry != NULL, "fake NVS is full");
    snprintf(entry->value, sizeof(entry->value), "%s", value);
}

static void fake_reset(void) {
    memset(s_entries, 0, sizeof(s_entries));
    s_pending_kind = PENDING_NONE;
    s_pending_key[0] = '\0';
    s_pending_value[0] = '\0';
    s_open_error = ESP_OK;
    s_get_error_key = NULL;
    s_commit_error_key = NULL;
    s_require_endpoints_erased_first = false;
    s_hook = NULL;
    s_hook_key = NULL;
    CHECK(config_resume_owner_reset(), "fresh fake boot");
}

esp_err_t nvs_flash_init(void) {
    return ESP_OK;
}

esp_err_t nvs_flash_init_partition(const char *part_name) {
    (void)part_name;
    return ESP_OK;
}

esp_err_t nvs_open(const char *namespace_name, nvs_open_mode_t open_mode,
                   nvs_handle_t *out_handle) {
    (void)namespace_name;
    (void)open_mode;
    if (s_open_error != ESP_OK) return s_open_error;
    *out_handle = 1;
    return ESP_OK;
}

void nvs_close(nvs_handle_t handle) {
    (void)handle;
    s_pending_kind = PENDING_NONE;
    s_pending_key[0] = '\0';
    s_pending_value[0] = '\0';
}

esp_err_t nvs_get_str(nvs_handle_t handle, const char *key, char *out_value,
                      size_t *length) {
    (void)handle;
    if (s_hook && s_hook_key && strcmp(s_hook_key, key) == 0) {
        void (*hook)(void) = s_hook;
        s_hook = NULL;
        hook();
    }
    if (s_get_error_key && strcmp(s_get_error_key, key) == 0) return ESP_FAIL;
    fake_entry_t *entry = find_entry(key);
    if (!entry) return ESP_ERR_NVS_NOT_FOUND;
    size_t required = strlen(entry->value) + 1;
    if (!out_value) {
        *length = required;
        return ESP_OK;
    }
    if (*length < required) {
        *length = required;
        return ESP_ERR_NVS_INVALID_LENGTH;
    }
    memcpy(out_value, entry->value, required);
    *length = required;
    return ESP_OK;
}

// No page with room for another string (ESP_ERR_NVS_NOT_ENOUGH_SPACE) until make_room() frees some.
static bool s_no_room;
static int s_make_room_calls;
static bool s_make_room_frees;
static bool fake_make_room(void) {
    s_make_room_calls++;
    if (s_make_room_frees) s_no_room = false;
    return s_make_room_frees;
}

esp_err_t nvs_set_str(nvs_handle_t handle, const char *key, const char *value) {
    (void)handle;
    if (s_no_room) return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    s_pending_kind = PENDING_SET;
    snprintf(s_pending_key, sizeof(s_pending_key), "%s", key);
    snprintf(s_pending_value, sizeof(s_pending_value), "%s", value);
    return ESP_OK;
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key) {
    (void)handle;
    if (s_require_endpoints_erased_first
        && strcmp(key, "api_url") != 0 && strcmp(key, "api_url_v2") != 0
        && strcmp(key, "noise_host") != 0) {
        CHECK(!find_entry("api_url") && !find_entry("api_url_v2")
              && !find_entry("noise_host"),
              "endpoint deletion must be committed before erasing %s", key);
    }
    if (!find_entry(key)) return ESP_ERR_NVS_NOT_FOUND;
    s_pending_kind = PENDING_ERASE;
    snprintf(s_pending_key, sizeof(s_pending_key), "%s", key);
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle) {
    (void)handle;
    if (s_commit_error_key
        && strcmp(s_commit_error_key, s_pending_key) == 0) {
        return ESP_FAIL;
    }
    if (s_pending_kind == PENDING_SET) {
        fake_put(s_pending_key, s_pending_value);
    } else if (s_pending_kind == PENDING_ERASE) {
        fake_entry_t *entry = find_entry(s_pending_key);
        if (entry) memset(entry, 0, sizeof(*entry));
    }
    s_pending_kind = PENDING_NONE;
    return ESP_OK;
}

const char *esp_err_to_name(esp_err_t err) {
    switch (err) {
        case ESP_OK: return "ESP_OK";
        case ESP_FAIL: return "ESP_FAIL";
        case ESP_ERR_NVS_NOT_FOUND: return "ESP_ERR_NVS_NOT_FOUND";
        default: return "ESP_ERR_UNKNOWN";
    }
}

static void test_lookup_is_tri_state(void) {
    fake_reset();
    CHECK(config_key_lookup("device_state") == CONFIG_KEY_NOT_FOUND,
          "missing identity must be explicit NOT_FOUND");

    fake_put("device_state", "private-key");
    CHECK(config_key_lookup("device_state") == CONFIG_KEY_FOUND,
          "stored identity must be FOUND");

    s_get_error_key = "device_state";
    CHECK(config_key_lookup("device_state") == CONFIG_KEY_LOOKUP_ERROR,
          "read failure must not collapse to NOT_FOUND");
    s_get_error_key = NULL;

    s_open_error = ESP_FAIL;
    CHECK(config_key_lookup("device_state") == CONFIG_KEY_LOOKUP_ERROR,
          "open failure must not collapse to NOT_FOUND");
    s_open_error = ESP_ERR_NVS_NOT_FOUND;   /* a namespace never written: a factory unit */
    CHECK(config_key_lookup("device_state") == CONFIG_KEY_NOT_FOUND,
          "a namespace that doesn't exist yet holds no key");
    s_open_error = ESP_OK;
}

static void test_erase_propagates_commit_failure(void) {
    fake_reset();
    fake_put("access_token", "token");
    s_commit_error_key = "access_token";

    CHECK(!config_erase_key("access_token"),
          "erase must fail when nvs_commit fails");
    CHECK(config_key_lookup("access_token") == CONFIG_KEY_FOUND,
          "failed commit must leave the credential present");
}

static void test_setup_clear_verifies_credentials_and_preserves_identity(void) {
    static const char *const setup_keys[] = {
        "access_token", "refresh_token", "auth_token", "vm_url", "setup_vm", "username",
        "pair_sdk_hint", "ssid", "password", "wifi_channel",
        "setup_complete", "api_url", "api_url_v2", "noise_host",
        "dev_key", "dev_key_id", "bound_vm_id", "bound_vm_kind",
    };
    fake_reset();
    for (size_t i = 0; i < sizeof(setup_keys) / sizeof(setup_keys[0]); i++) {
        fake_put(setup_keys[i], "credential");
    }
    fake_put("device_state", "device-identity");

    CHECK(config_clear_setup(), "setup clear should succeed");
    for (size_t i = 0; i < sizeof(setup_keys) / sizeof(setup_keys[0]); i++) {
        CHECK(config_key_lookup(setup_keys[i]) == CONFIG_KEY_NOT_FOUND,
              "%s was not deleted", setup_keys[i]);
    }
    char identity[32] = {0};
    CHECK(config_get_str("device_state", identity, sizeof(identity)),
          "unrelated device state was deleted");
    CHECK(strcmp(identity, "device-identity") == 0,
          "unrelated device state changed");
}

static void test_pairing_clear_preserves_wifi_channel(void) {
    fake_reset();
    fake_put("access_token", "access");
    fake_put("pair_sdk_hint", "mgst_AAAAAAA");
    fake_put("ssid", "network");
    fake_put("password", "secret");
    fake_put("wifi_channel", "104");

    CHECK(config_clear_pairing(), "pairing clear should succeed");
    CHECK(config_key_lookup("access_token") == CONFIG_KEY_NOT_FOUND,
          "pairing token was not deleted");
    CHECK(config_key_lookup("pair_sdk_hint") == CONFIG_KEY_NOT_FOUND,
          "the SDK token pairing used was not forgotten");
    CHECK(config_key_lookup("ssid") == CONFIG_KEY_FOUND,
          "pairing clear deleted wifi credentials");
    CHECK(config_key_lookup("wifi_channel") == CONFIG_KEY_FOUND,
          "pairing clear deleted wifi channel");
}

static void test_setup_clear_fails_closed_on_uncommitted_credential(void) {
    fake_reset();
    fake_put("access_token", "access");
    fake_put("refresh_token", "refresh");
    fake_put("ssid", "network");
    fake_put("device_state", "device-identity");
    s_commit_error_key = "refresh_token";

    CHECK(!config_clear_setup(),
          "setup clear must fail when any credential erase is uncommitted");
    CHECK(config_key_lookup("refresh_token") == CONFIG_KEY_FOUND,
          "uncommitted credential unexpectedly disappeared");
    CHECK(config_key_lookup("device_state") == CONFIG_KEY_FOUND,
          "failed setup clear deleted unrelated device state");
}

static void test_unpair_clears_pairing_wifi_and_marker(void) {
    static const char *const pairing_keys[] = {
        "access_token", "refresh_token", "auth_token", "vm_url", "setup_vm", "username",
        "pair_sdk_hint", "api_url", "api_url_v2", "noise_host", "setup_complete",
    };
    // Every saved network goes with the pairing: its name and password, the
    // other known ones, a Wi-Fi trial's records (wifi_known.h).
    static const char *const wifi_keys[] = {
        "ssid", "password", "wifi_auth", "wifi_channel", "wifi_others", "wifi_hidden",
        "wifi_proxy", "wifi_trial", "wifi_trial_f", "wifi_trial_o",
    };
    fake_reset();
    for (size_t i = 0; i < sizeof(pairing_keys) / sizeof(pairing_keys[0]); i++) {
        fake_put(pairing_keys[i], "credential");
    }
    for (size_t i = 0; i < sizeof(wifi_keys) / sizeof(wifi_keys[0]); i++) {
        fake_put(wifi_keys[i], "network");
    }
    fake_put("device_state", "device-identity");

    CHECK(config_unpair(), "unpair should succeed");
    for (size_t i = 0; i < sizeof(pairing_keys) / sizeof(pairing_keys[0]); i++) {
        CHECK(config_key_lookup(pairing_keys[i]) == CONFIG_KEY_NOT_FOUND,
              "%s was not deleted", pairing_keys[i]);
    }
    for (size_t i = 0; i < sizeof(wifi_keys) / sizeof(wifi_keys[0]); i++) {
        CHECK(config_key_lookup(wifi_keys[i]) == CONFIG_KEY_NOT_FOUND,
              "unpair kept wifi key %s", wifi_keys[i]);
    }
    CHECK(config_key_lookup("device_state") == CONFIG_KEY_FOUND,
          "unpair deleted unrelated device state");
}

static void test_unpair_keeps_marker_until_pairing_is_gone(void) {
    fake_reset();
    fake_put("access_token", "access");
    fake_put("refresh_token", "refresh");
    fake_put("setup_complete", "1");
    s_commit_error_key = "refresh_token";

    // A failed unpair must leave the device paired, marker included, rather
    // than tokens without it (which boot would mark complete again).
    CHECK(!config_unpair(), "unpair must fail when a token erase is uncommitted");
    CHECK(config_key_lookup("refresh_token") == CONFIG_KEY_FOUND,
          "uncommitted credential unexpectedly disappeared");
    CHECK(config_key_lookup("setup_complete") == CONFIG_KEY_FOUND,
          "marker cleared while pairing credentials remain");
}

static void test_reset_clears_endpoints_before_credentials(void) {
    bool (*const resetters[])(void) = {config_clear_pairing, config_unpair,
                                       config_clear_setup};
    for (size_t i = 0; i < sizeof(resetters) / sizeof(resetters[0]); i++) {
        fake_reset();
        fake_put("api_url", "https://previous.example");
        fake_put("api_url_v2", "https://previous-v2.example");
        fake_put("noise_host", "previous.example");
        fake_put("access_token", "access");
        fake_put("setup_complete", "1");
        s_require_endpoints_erased_first = true;

        CHECK(resetters[i](), "reset should succeed");
    }
}

static const char *value_of(const char *key) {
    fake_entry_t *entry = find_entry(key);
    return entry ? entry->value : NULL;
}

// The device session's credentials_update: the
// pair in one commit through the re-provisioning journal, K and node_id
// untouched (link_reprovision_journal_harness.c cuts the power at each write).
// A setting NVS has no room for gets what the diagnostics take (config_store_set_make_room()), once; without
// that, or when they free nothing, it fails as before.
static void test_a_setting_without_room_gets_the_diagnostics_room(void) {
    fake_reset();
    s_no_room = true;
    CHECK(!config_set_str("ssid", "home"), "a write with no room stored");
    config_store_set_make_room(fake_make_room);
    s_make_room_frees = true;
    s_make_room_calls = 0;
    CHECK(config_set_str("ssid", "home"), "the write after the diagnostics gave their room failed");
    CHECK(s_make_room_calls == 1 && value_of("ssid") && strcmp(value_of("ssid"), "home") == 0, "not stored once");
    s_no_room = true;
    s_make_room_frees = false;
    s_make_room_calls = 0;
    CHECK(!config_set_str("ssid", "office") && s_make_room_calls == 1, "tried again when nothing was freed");
    CHECK(strcmp(value_of("ssid"), "home") == 0, "the old value changed");
    // The token pair, which a failed write would leave without one.
    s_no_room = true;
    s_make_room_frees = true;
    CHECK(config_set_token_pair("new-access", "new-refresh", 0), "the token pair wasn't stored");
    char at[64], rt[64];
    CHECK(config_get_token_pair(at, sizeof(at), rt, sizeof(rt)) && strcmp(at, "new-access") == 0
          && strcmp(rt, "new-refresh") == 0, "the token pair reads back wrong");
    config_store_set_make_room(NULL);
    s_no_room = false;
}

static void test_token_pair_is_one_update(void) {
    fake_reset();
    fake_put("access_token", "old-access");
    fake_put("refresh_token", "old-refresh");
    fake_put("mg_proof_k", "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff");
    fake_put("node_id", "gadget-1a2b3c");
    CHECK(config_set_token_pair("new-access", "new-refresh", 0), "a token pair update must store");
    CHECK(value_of("access_token") && strcmp(value_of("access_token"), "new-access") == 0, "access not stored");
    CHECK(value_of("refresh_token") && strcmp(value_of("refresh_token"), "new-refresh") == 0, "refresh not stored");
    CHECK(strncmp(value_of("mg_proof_k"), "0011", 4) == 0 && strcmp(value_of("node_id"), "gadget-1a2b3c") == 0,
          "K and node_id must stay");
    CHECK(!find_entry("rp_open") && !find_entry("rp_at") && !find_entry("rp_k") && !find_entry("tok_update"),
          "the journal must be closed and its copies gone");
    CHECK(!config_set_token_pair("", "r", 0) && !config_set_token_pair("a", NULL, 0), "an empty token must be refused");

    // A write failing: refused, the old pair back, the journal closed.
    const char *failing[] = {"refresh_token", "access_token", "rp_at", "rp_open"};
    for (size_t f = 0; f < sizeof(failing) / sizeof(failing[0]); f++) {
        s_commit_error_key = failing[f];
        CHECK(!config_set_token_pair("third-access", "third-refresh", 0), "a failed write must fail the update");
        char at[64], rt[64];
        CHECK(config_get_token_pair(at, sizeof(at), rt, sizeof(rt)) && strcmp(at, "new-access") == 0
              && strcmp(rt, "new-refresh") == 0, "a failed update must be read as the old pair");
        s_commit_error_key = NULL;
        (void)config_reprovision_recover();   // boot: a rollback NVS refused finishes
        CHECK(strcmp(value_of("access_token"), "new-access") == 0
              && strcmp(value_of("refresh_token"), "new-refresh") == 0, "a failed update must leave the old pair");
        CHECK(!find_entry("rp_open"), "a failed update must close the journal");
    }
    // A re-setup's journal is open: refused, nothing touched.
    fake_put("rp_open", "1");
    CHECK(!config_set_token_pair("fourth-access", "fourth-refresh", 0), "refused while a journal is open");
    CHECK(strcmp(value_of("access_token"), "new-access") == 0 && strcmp(value_of("rp_open"), "1") == 0,
          "a refused update must change nothing");
    CHECK(config_erase_key("rp_open"), "erase");

    // A pair journalled by a build before 3.1 ("tok_update"): boot finishes it.
    fake_put("tok_update", "8:access-4refresh-4");
    config_store_init();
    CHECK(strcmp(value_of("access_token"), "access-4") == 0 && strcmp(value_of("refresh_token"), "refresh-4") == 0,
          "boot must apply a journalled pair");
    // A journal that can't be read is dropped, and changes nothing.
    fake_put("tok_update", "99:short");
    config_store_init();
    CHECK(!find_entry("tok_update") && strcmp(value_of("access_token"), "access-4") == 0,
          "an unreadable journal must be dropped without effect");
    // Reset erases a pending pair with the rest of the credentials.
    fake_put("tok_update", "1:ab");
    CHECK(config_clear_setup() && !find_entry("tok_update"), "setup clear must erase the journal");
    fake_put("tok_update", "1:ab");
    CHECK(config_clear_pairing() && !find_entry("tok_update"), "pairing clear must erase the journal");
}

static void test_token_pair_reader_never_mixes_pairs(void) {
    char access[64], refresh[64];
    fake_reset();
    CHECK(!config_get_token_pair(access, sizeof(access), refresh, sizeof(refresh)), "no pair, nothing read");
    fake_put("access_token", "old-access");
    fake_put("refresh_token", "old-refresh");
    CHECK(config_get_token_pair(access, sizeof(access), refresh, sizeof(refresh))
          && strcmp(access, "old-access") == 0 && strcmp(refresh, "old-refresh") == 0, "the stored pair");

    // NVS refuses access_token after refresh_token took the new token: the
    // update rolls back, and the reader gets the whole old pair.
    s_commit_error_key = "access_token";
    CHECK(!config_set_token_pair("new-access", "new-refresh", 0), "the update must fail");
    CHECK(config_get_token_pair(access, sizeof(access), refresh, sizeof(refresh))
          && strcmp(access, "old-access") == 0 && strcmp(refresh, "old-refresh") == 0,
          "while NVS refuses the rollback, the kept-aside pair is read");
    s_commit_error_key = NULL;
    (void)config_reprovision_recover();   // boot
    CHECK(config_get_token_pair(access, sizeof(access), refresh, sizeof(refresh))
          && strcmp(access, "old-access") == 0 && strcmp(refresh, "old-refresh") == 0,
          "a failed update must be read as the old pair, whole");

    // A pre-3.1 journal half applied (refresh_token new, access_token old)
    // while NVS still refuses access_token: read whole from the journal.
    fake_put("refresh_token", "new-refresh");
    fake_put("tok_update", "10:new-accessnew-refresh");
    s_commit_error_key = "access_token";
    CHECK(config_get_token_pair(access, sizeof(access), refresh, sizeof(refresh))
          && strcmp(access, "new-access") == 0 && strcmp(refresh, "new-refresh") == 0,
          "a half-applied update must be read whole from its journal");
    CHECK(!config_get_token_pair(access, 5, refresh, sizeof(refresh)), "a token that doesn't fit isn't cut");
    // Once NVS takes it, reading finishes the update.
    s_commit_error_key = NULL;
    CHECK(config_get_token_pair(access, sizeof(access), refresh, sizeof(refresh))
          && strcmp(access, "new-access") == 0 && !find_entry("tok_update")
          && strcmp(value_of("access_token"), "new-access") == 0, "reading must finish the update");
}

/* An unreadable setup marker never reads as "unset" to who fails closed. */
static void test_setup_marker_fails_closed(void) {
    fake_reset();
    CHECK(!config_setup_complete_or_unreadable(), "no marker is unset");
    fake_put("setup_complete", "1");
    CHECK(config_setup_complete_or_unreadable(), "the marker is set up");
    s_get_error_key = "setup_complete";
    CHECK(config_setup_complete_or_unreadable(), "a marker that can't be read must read as set up");
    CHECK(!config_setup_complete(), "config_setup_complete itself is unchanged (false on an error)");
    s_get_error_key = NULL;
    s_open_error = ESP_FAIL;
    CHECK(config_setup_complete_or_unreadable(), "a namespace that can't be opened must read as set up");
    s_open_error = ESP_ERR_NVS_NOT_FOUND;
    CHECK(!config_setup_complete_or_unreadable(), "a factory unit (namespace never written) is not set up");
    s_open_error = ESP_OK;
}

// The "counting" case of device_key_v1_known_answer.json.
#define COUNT_KEY_B64    "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8="
#define COUNT_KEY_ID_B64 "oKGio6SlpqeoqaqrrK2urw=="
#define BOUND_VM_ID      "4e024627-69ec-4c83-a7fa-9ff8b8d73c61"

static const char *const DEVICE_KEY_NVS_KEYS[] = {
    "dev_key", "dev_key_id", "bound_vm_id", "bound_vm_kind",
};

static device_key_binding_t counting_binding(void) {
    device_key_binding_t b;
    memset(&b, 0, sizeof(b));
    for (int i = 0; i < DEVICE_KEY_BYTES; i++) b.key[i] = (uint8_t)i;
    for (int i = 0; i < DEVICE_KEY_ID_BYTES; i++) b.key_id[i] = (uint8_t)(0xa0 + i);
    snprintf(b.vm_id, sizeof(b.vm_id), "%s", BOUND_VM_ID);
    b.vm_kind = DEVICE_VM_KIND_ATTESTED;
    snprintf(b.vm_kind_name, sizeof(b.vm_kind_name), "%s", "attested");
    return b;
}

static void put_counting_binding(void) {
    fake_put("dev_key", COUNT_KEY_B64);
    fake_put("dev_key_id", COUNT_KEY_ID_B64);
    fake_put("bound_vm_id", BOUND_VM_ID);
    fake_put("bound_vm_kind", "attested");
}

static void check_no_device_key_left(const char *context) {
    for (size_t i = 0; i < 4; i++) {
        CHECK(config_key_lookup(DEVICE_KEY_NVS_KEYS[i]) == CONFIG_KEY_NOT_FOUND,
              "%s: %s still present", context, DEVICE_KEY_NVS_KEYS[i]);
    }
}

static void test_device_key_round_trips_as_base64_strings(void) {
    fake_reset();
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_ABSENT,
          "no keys must be ABSENT");

    device_key_binding_t binding = counting_binding();
    CHECK(config_set_device_key(&binding), "device key write failed");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT,
          "stored key must be PRESENT");

    // NVS holds strings (config_key_lookup uses nvs_get_str), base64 for the
    // binary fields.
    CHECK(strcmp(find_entry("dev_key")->value, COUNT_KEY_B64) == 0, "dev_key value");
    CHECK(strcmp(find_entry("dev_key_id")->value, COUNT_KEY_ID_B64) == 0,
          "dev_key_id value");
    CHECK(strcmp(find_entry("bound_vm_id")->value, BOUND_VM_ID) == 0, "bound_vm_id");
    CHECK(strcmp(find_entry("bound_vm_kind")->value, "attested") == 0, "bound_vm_kind");

    uint8_t key[DEVICE_KEY_BYTES];
    uint8_t key_id[DEVICE_KEY_ID_BYTES];
    char vm_id[DEVICE_KEY_VM_ID_MAX + 1];
    device_vm_kind_t kind = DEVICE_VM_KIND_NONE;
    CHECK(config_get_device_key(key), "get key");
    CHECK(memcmp(key, binding.key, sizeof(key)) == 0, "key bytes");
    CHECK(config_get_device_key_id(key_id), "get key id");
    CHECK(memcmp(key_id, binding.key_id, sizeof(key_id)) == 0, "key id bytes");
    char kind_name[DEVICE_VM_KIND_NAME_MAX + 1];
    CHECK(config_get_bound_vm(vm_id, sizeof(vm_id), &kind, kind_name), "get bound vm");
    CHECK(strcmp(vm_id, BOUND_VM_ID) == 0 && kind == DEVICE_VM_KIND_ATTESTED, "bound vm");
    CHECK(strcmp(kind_name, "attested") == 0, "bound vm kind name %s", kind_name);
    CHECK(!config_get_bound_vm(vm_id, DEVICE_KEY_VM_ID_MAX, &kind, NULL),
          "a buffer that cannot hold a full vm_id must be refused");
}

static void test_partial_or_malformed_key_is_unusable(void) {
    static const struct {
        const char *key;
        const char *value;
    } corruptions[] = {
        {"dev_key", "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8"},
        {"dev_key", "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8=A"},
        {"dev_key", ""},
        {"dev_key_id", COUNT_KEY_B64},
        {"bound_vm_id", ""},
        {"bound_vm_id",
         "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"},
        {"bound_vm_kind", "Attested"},
        {"bound_vm_kind", "attested-but-longer"},
        {"bound_vm_kind", ""},
    };
    for (size_t i = 0; i < sizeof(corruptions) / sizeof(corruptions[0]); i++) {
        fake_reset();
        put_counting_binding();
        fake_put(corruptions[i].key, corruptions[i].value);
        CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_UNUSABLE,
              "corruption %zu (%s) must be UNUSABLE", i, corruptions[i].key);
    }

    for (size_t missing = 0; missing < 4; missing++) {
        fake_reset();
        put_counting_binding();
        memset(find_entry(DEVICE_KEY_NVS_KEYS[missing]), 0, sizeof(fake_entry_t));
        CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_UNUSABLE,
              "missing %s must be UNUSABLE, never ABSENT",
              DEVICE_KEY_NVS_KEYS[missing]);
    }

    fake_reset();
    put_counting_binding();
    s_get_error_key = "bound_vm_kind";
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_UNUSABLE,
          "a read error must not collapse to ABSENT");
    s_get_error_key = NULL;
    s_open_error = ESP_FAIL;
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_UNUSABLE,
          "an open error must not collapse to ABSENT");
}

static void test_failed_key_write_leaves_no_partial_binding(void) {
    fake_reset();
    device_key_binding_t binding = counting_binding();
    s_commit_error_key = "dev_key";
    CHECK(!config_set_device_key(&binding), "write must report the failure");
    s_commit_error_key = NULL;
    check_no_device_key_left("failed write");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_ABSENT,
          "rolled-back write must be ABSENT");

    binding.vm_kind = DEVICE_VM_KIND_NONE;
    CHECK(!config_set_device_key(&binding), "a binding without a VM kind is refused");
    binding = counting_binding();
    binding.vm_kind = DEVICE_VM_KIND_STANDARD;
    CHECK(!config_set_device_key(&binding), "a kind that does not match its name is refused");
    binding = counting_binding();
    binding.vm_kind_name[0] = '\0';
    CHECK(!config_set_device_key(&binding), "a binding without a kind name is refused");
    binding = counting_binding();
    binding.vm_id[0] = '\0';
    CHECK(!config_set_device_key(&binding), "a binding without a VM id is refused");
    CHECK(!config_set_device_key(NULL), "NULL binding");
    check_no_device_key_left("refused writes");
}

static void test_setup_clear_removes_device_key(void) {
    fake_reset();
    put_counting_binding();
    fake_put("access_token", "access");
    fake_put("device_state", "device-identity");

    CHECK(config_clear_setup(), "setup clear should succeed");
    check_no_device_key_left("setup clear");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_ABSENT, "after setup clear");
    CHECK(config_key_lookup("device_state") == CONFIG_KEY_FOUND,
          "setup clear deleted device identity");
}

static void test_pairing_clear_keeps_device_key(void) {
    // A refused refresh token is an unauthenticated server signal.
    fake_reset();
    put_counting_binding();
    fake_put("access_token", "access");
    fake_put("refresh_token", "refresh");

    CHECK(config_clear_pairing(), "pairing clear should succeed");
    CHECK(config_key_lookup("access_token") == CONFIG_KEY_NOT_FOUND, "token kept");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT,
          "pairing clear must keep the device key and its binding");
}

static void test_unpair_keeps_device_key(void) {
    // A revoked refresh token unpairs with config_unpair(): an unauthenticated
    // server signal, so the device key and its binding stay (Wi-Fi goes, as
    // with every unpair). An owner unpair instead uses the durable
    // config_clear_setup() protocol.
    static const char *const pairing_keys[] = {
        "access_token", "refresh_token", "auth_token", "vm_url", "username",
        "setup_complete", "api_url", "api_url_v2", "noise_host",
    };
    fake_reset();
    for (size_t i = 0; i < sizeof(pairing_keys) / sizeof(pairing_keys[0]); i++) {
        fake_put(pairing_keys[i], "credential");
    }
    fake_put("ssid", "network");
    put_counting_binding();

    CHECK(config_unpair(), "unpair should succeed");
    for (size_t i = 0; i < sizeof(pairing_keys) / sizeof(pairing_keys[0]); i++) {
        CHECK(config_key_lookup(pairing_keys[i]) == CONFIG_KEY_NOT_FOUND,
              "%s was not deleted", pairing_keys[i]);
    }
    CHECK(config_key_lookup("ssid") == CONFIG_KEY_NOT_FOUND, "unpair kept wifi");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT,
          "the device key and its binding must survive");
}

static void test_device_key_clear_fails_closed_on_uncommitted_erase(void) {
    fake_reset();
    put_counting_binding();
    s_commit_error_key = "bound_vm_id";

    CHECK(!config_clear_device_key(), "device key clear must report the failure");
    CHECK(!config_clear_setup(), "setup clear must report the failure");
    CHECK(config_key_lookup("bound_vm_id") == CONFIG_KEY_FOUND,
          "uncommitted erase unexpectedly disappeared");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_UNUSABLE,
          "a half-cleared binding must be UNUSABLE, never ABSENT");
    s_commit_error_key = NULL;

    CHECK(config_resume_owner_reset(), "interrupted setup clear should resume");
    CHECK(config_clear_device_key(), "device key clear should succeed");
    check_no_device_key_left("device key clear");
}

static void test_plaintext_store_reports_insecure_storage(void) {
    fake_reset();
    config_store_init();
    CHECK(!config_store_encrypted(),
          "plaintext NVS must not report secure storage");
}

// An unpair (a setup boot finds unfinished, a gadget's token-only setup cut
// short, or a revoked token's): it goes as config_clear_setup() would erase
// it, but the binding stays for the next pairing to replace, and it isn't an
// owner reset (writes go on).
static void test_unpair_is_not_an_owner_reset(void) {
    static const char *const gone[] = {
        "access_token", "refresh_token", "mg_proof_k", "node_id", "api_url_v2",
        "ssid", "password", "wifi_channel", "setup_wifi", "setup_complete",
    };
    fake_reset();
    put_counting_binding();
    for (size_t i = 0; i < sizeof(gone) / sizeof(gone[0]); i++) fake_put(gone[i], "1");
    fake_put("device_state", "device-identity");

    CHECK(config_unpair(), "unpair should succeed");
    for (size_t i = 0; i < sizeof(gone) / sizeof(gone[0]); i++) {
        CHECK(config_key_lookup(gone[i]) == CONFIG_KEY_NOT_FOUND, "%s was not deleted", gone[i]);
    }
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT, "the device key and its binding must stay");
    CHECK(config_key_lookup("device_state") == CONFIG_KEY_FOUND, "device identity must stay");
    CHECK(config_key_lookup("owner_reset") == CONFIG_KEY_NOT_FOUND, "not an owner reset");
    CHECK(config_set_str("ssid", "next-network"), "writes must go on without a reboot");

    s_commit_error_key = "setup_wifi";
    fake_put("setup_wifi", "skipped");
    fake_put("setup_complete", "1");
    CHECK(!config_unpair(), "an uncommitted erase must fail the unpair");
    CHECK(config_key_lookup("setup_complete") == CONFIG_KEY_FOUND, "the marker goes last");
    s_commit_error_key = NULL;
}

// Setting a set-up device up again keeps its binding aside with the rest of
// the setup, and every binding reader takes that committed one until the
// commit (config_store.h, re-provisioning journal).
static void test_reprovision_journal_keeps_the_binding_aside(void) {
    char key[48], key_id[28], vm_id[65], kind[16];
    fake_reset();
    put_counting_binding();
    fake_put("access_token", "old-access");
    fake_put("refresh_token", "old-refresh");

    // A keyed device set up again keyless: while that setup is under way the
    // keyed binding is still the one in use, never taken for keyless.
    CHECK(config_reprovision_begin(), "begin");
    CHECK(config_clear_device_key(), "a keyless setup clears the binding");
    CHECK(!find_entry("dev_key"), "the live binding is gone");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT, "the committed binding while the journal is open");
    CHECK(config_get_device_key_text(key, sizeof(key), key_id, sizeof(key_id), vm_id, sizeof(vm_id), kind,
                                     sizeof(kind)) == CONFIG_DEVICE_KEY_PRESENT
          && strcmp(key, COUNT_KEY_B64) == 0 && strcmp(kind, "attested") == 0, "handed over as committed");

    // Its rollback can't put the binding back yet: the journal stays open,
    // and the committed binding stays the one read.
    s_commit_error_key = "dev_key";
    CHECK(!config_reprovision_rollback(), "a rollback NVS refuses");
    s_commit_error_key = NULL;
    CHECK(config_reprovision_open(), "the journal stays open");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT, "no keyless downgrade after a failed rollback");
    uint8_t got[DEVICE_KEY_BYTES];
    CHECK(config_get_device_key(got) && got[31] == 31, "the committed key");
    // Boot finishes it.
    CHECK(config_reprovision_recover() == CONFIG_RECOVER_RESTORED, "boot restores the old setup");
    CHECK(find_entry("dev_key") && strcmp(value_of("bound_vm_kind"), "attested") == 0, "the binding is back");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT, "and read live again");

    // A rebinding setup cut short before its commit: boot puts the old back.
    device_key_binding_t standard = counting_binding();
    standard.vm_kind = DEVICE_VM_KIND_STANDARD;
    snprintf(standard.vm_kind_name, sizeof(standard.vm_kind_name), "%s", "svm");
    CHECK(config_reprovision_begin(), "begin again");
    CHECK(config_set_device_key(&standard), "a new binding");
    device_vm_kind_t vm_kind = DEVICE_VM_KIND_NONE;
    CHECK(config_get_bound_vm(vm_id, sizeof(vm_id), &vm_kind, kind) && vm_kind == DEVICE_VM_KIND_ATTESTED,
          "still the committed kind before the commit");
    CHECK(config_reprovision_recover() == CONFIG_RECOVER_RESTORED, "boot restores the old setup");
    CHECK(strcmp(value_of("bound_vm_kind"), "attested") == 0, "the old binding is back at boot");

    // Committed, the new binding is the setup and the copies go.
    CHECK(config_reprovision_begin(), "begin a third time");
    CHECK(config_set_device_key(&standard), "the new binding again");
    CHECK(config_reprovision_commit(), "commit");
    CHECK(config_get_bound_vm(vm_id, sizeof(vm_id), &vm_kind, kind) && vm_kind == DEVICE_VM_KIND_STANDARD
          && strcmp(kind, "svm") == 0, "the new binding is read after the commit");
    CHECK(!find_entry("rp_dk") && !find_entry("rp_dkid") && !find_entry("rp_bvm") && !find_entry("rp_bvk"),
          "the binding's copies must go with the commit");

    // A binding that can't be handed over whole gives nothing, never keyless.
    char small[4];
    CHECK(config_get_device_key_text(small, sizeof(small), key_id, sizeof(key_id), vm_id, sizeof(vm_id), kind,
                                     sizeof(kind)) == CONFIG_DEVICE_KEY_UNUSABLE
          && !small[0] && !key_id[0] && !vm_id[0] && !kind[0], "a key that doesn't fit is refused");
    fake_put("dev_key_id", "");
    CHECK(config_get_device_key_text(key, sizeof(key), key_id, sizeof(key_id), vm_id, sizeof(vm_id), kind,
                                     sizeof(kind)) == CONFIG_DEVICE_KEY_UNUSABLE && !key[0], "a broken binding");
    CHECK(config_clear_device_key(), "clear");
    CHECK(config_get_device_key_text(key, sizeof(key), key_id, sizeof(key_id), vm_id, sizeof(vm_id), kind,
                                     sizeof(kind)) == CONFIG_DEVICE_KEY_ABSENT && !key[0], "keyless: all empty");
}

// A journal marker that can't be read: the binding is unusable, never the
// absent copies of a journal that may not be there (a keyless downgrade).
static void test_unreadable_journal_marker_never_reads_keyless(void) {
    fake_reset();
    put_counting_binding();
    fake_put("rp_open", "1");
    s_get_error_key = "rp_open";
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_UNUSABLE, "an unreadable marker is unusable");
    char key[48], key_id[28], vm_id[65], kind[16];
    CHECK(config_get_device_key_text(key, sizeof(key), key_id, sizeof(key_id), vm_id, sizeof(vm_id), kind,
                                     sizeof(kind)) == CONFIG_DEVICE_KEY_UNUSABLE && !key[0], "nothing handed over");
    s_get_error_key = NULL;
    // No journal at all, a lookup of its marker failing: the same.
    fake_reset();
    put_counting_binding();
    s_get_error_key = "rp_open";
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_UNUSABLE, "a failed marker lookup is unusable");
    s_get_error_key = NULL;
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT, "read again once it reads");

    // Writers too: with the marker unreadable, neither a new journal (a token
    // update's) nor a rollback nor boot's recovery writes anything, so copies
    // that may not exist never go back over the live binding.
    fake_reset();
    put_counting_binding();
    fake_put("access_token", "old-access");
    fake_put("refresh_token", "old-refresh");
    s_get_error_key = "rp_open";
    CHECK(!config_reprovision_begin(), "no journal over an unreadable marker");
    CHECK(!config_reprovision_rollback(), "no rollback over an unreadable marker");
    CHECK(config_reprovision_recover() == CONFIG_RECOVER_FAILED, "boot leaves it as it is");
    CHECK(!config_set_token_pair("new-access", "new-refresh", 0), "a token update is refused");
    s_get_error_key = NULL;
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT && find_entry("dev_key"), "the binding untouched");
    CHECK(strcmp(value_of("access_token"), "old-access") == 0 && !find_entry("rp_at"), "the pair untouched");
}

static void commit_now(void) { CHECK(config_reprovision_commit(), "the other task's commit"); }
static void rollback_now(void) { CHECK(config_reprovision_rollback(), "the other task's rollback"); }

// A commit or rollback that lands while a reader is part-way through the
// kept-aside binding retires those copies: the reader reads again, and
// never takes their absence for a keyless setup.
static void test_binding_reads_survive_a_journal_change_midway(void) {
    device_key_binding_t standard = counting_binding();
    standard.vm_kind = DEVICE_VM_KIND_STANDARD;
    snprintf(standard.vm_kind_name, sizeof(standard.vm_kind_name), "%s", "svm");
    char vm_id[65], kind[16];
    device_vm_kind_t vm_kind;

    // Keyed (attested) set up again keyed (standard): the commit lands as the
    // reader reaches the kept-aside key.
    fake_reset();
    put_counting_binding();
    CHECK(config_reprovision_begin(), "begin");
    CHECK(config_set_device_key(&standard), "the staged binding");
    s_hook_key = "rp_dk";
    s_hook = commit_now;
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT, "keyed across the commit, never ABSENT");
    CHECK(!s_hook && !config_reprovision_open(), "the commit ran midway");
    CHECK(config_get_bound_vm(vm_id, sizeof(vm_id), &vm_kind, kind) && vm_kind == DEVICE_VM_KIND_STANDARD,
          "the committed binding now");

    // The same for the other readers.
    fake_reset();
    put_counting_binding();
    CHECK(config_reprovision_begin(), "begin");
    CHECK(config_set_device_key(&standard), "the staged binding");
    s_hook_key = "rp_bvk";
    s_hook = commit_now;
    CHECK(config_get_bound_vm(vm_id, sizeof(vm_id), &vm_kind, kind) && vm_kind == DEVICE_VM_KIND_STANDARD
          && strcmp(kind, "svm") == 0, "the bound VM read again after the commit");
    char key[48], key_id[28];
    fake_reset();
    put_counting_binding();
    CHECK(config_reprovision_begin(), "begin");
    CHECK(config_set_device_key(&standard), "the staged binding");
    s_hook_key = "rp_dkid";
    s_hook = commit_now;
    CHECK(config_get_device_key_text(key, sizeof(key), key_id, sizeof(key_id), vm_id, sizeof(vm_id), kind,
                                     sizeof(kind)) == CONFIG_DEVICE_KEY_PRESENT && strcmp(kind, "svm") == 0,
          "handed over whole after the commit");

    // A keyless setup again that fails: its rollback lands midway; the old
    // keyed binding is read, from the live keys it went back to.
    fake_reset();
    put_counting_binding();
    CHECK(config_reprovision_begin(), "begin");
    CHECK(config_clear_device_key(), "the staged keyless setup");
    s_hook_key = "rp_bvm";
    s_hook = rollback_now;
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT, "keyed across the rollback");
    CHECK(!config_reprovision_open() && find_entry("dev_key"), "rolled back midway");
}

// An unpair whose erase of the journal's marker fails keeps the journal
// whole: the copies stay with their marker, and the committed (kept-aside)
// binding is still the one read, never an absent one.
static void test_failed_marker_erase_keeps_the_journal_whole(void) {
    fake_reset();
    put_counting_binding();
    fake_put("access_token", "old-access");
    CHECK(config_reprovision_begin(), "begin");
    CHECK(config_clear_device_key(), "a keyless setup again");
    s_commit_error_key = "rp_open";
    CHECK(!config_clear_pairing(), "the marker's erase fails the clear");
    s_commit_error_key = NULL;
    CHECK(config_reprovision_open() && find_entry("rp_dk") && find_entry("rp_bvk") && find_entry("rp_at"),
          "the copies stay with their marker");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT, "the committed binding, never ABSENT");
    CHECK(config_clear_pairing(), "the clear goes through once NVS takes it");
    CHECK(!config_reprovision_open() && !find_entry("rp_dk") && !find_entry("rp_at"), "marker and copies gone");
}

// An unpair that keeps the device key (a revoked token's) retiring a journal
// still open (a setup again cut short whose rollback didn't finish at boot):
// the committed, kept-aside binding goes back live, never the staged one.
static void test_unpair_retiring_an_open_journal_keeps_the_committed_binding(void) {
    fake_reset();
    put_counting_binding();
    fake_put("access_token", "old-access");
    fake_put("refresh_token", "old-refresh");
    CHECK(config_reprovision_begin(), "begin");
    CHECK(config_clear_device_key(), "a keyless setup again, cut short here");
    CHECK(config_unpair(), "a revoked token's unpair");
    CHECK(!config_reprovision_open() && !find_entry("rp_dk") && !find_entry("access_token"), "journal and pair gone");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT
          && strcmp(value_of("bound_vm_kind"), "attested") == 0, "the committed binding kept, live");
    // The same with writes held until the restart (a revoked token's unpair at run time): putting the committed
    // binding back is the erase's own step, never held; other writes are.
    fake_reset();
    put_counting_binding();
    fake_put("access_token", "old-access");
    fake_put("refresh_token", "old-refresh");
    fake_put("ssid", "home");
    CHECK(config_reprovision_begin(), "begin");
    CHECK(config_clear_device_key(), "a keyless setup again, cut short here");
    CHECK(config_unpair_until_restart(), "a revoked token's unpair, writes held");
    CHECK(!config_reprovision_open() && !find_entry("access_token") && !find_entry("ssid"), "journal, pair and Wi-Fi gone");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT
          && strcmp(value_of("bound_vm_kind"), "attested") == 0, "the committed binding not put back under the hold");
    CHECK(!config_set_str("ssid", "saved-after"), "a write after the unpair, before its restart");

    // A committed keyless setup set up again keyed: the staged key goes.
    fake_reset();
    fake_put("access_token", "old-access");
    CHECK(config_reprovision_begin(), "begin");
    device_key_binding_t b = counting_binding();
    CHECK(config_set_device_key(&b), "the staged key");
    CHECK(config_unpair(), "unpair");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_ABSENT && !find_entry("dev_key"),
          "the committed setup was keyless: no staged key kept");

    // A marker that can't be read: nothing is retired or erased.
    fake_reset();
    put_counting_binding();
    fake_put("access_token", "old-access");
    fake_put("rp_open", "1");
    s_get_error_key = "rp_open";
    CHECK(!config_unpair(), "refused");
    s_get_error_key = NULL;
    CHECK(find_entry("rp_open") && find_entry("access_token") && find_entry("dev_key"), "nothing erased");
}

/* Who decides "set up" for an ownership gate: the marker or a device token, and a token record that can't be read
 * counts as set up too (config_is_provisioned alone reads it as unset). */
static void test_set_up_fails_closed(void) {
    fake_reset();
    CHECK(!config_set_up_or_unreadable(), "nothing stored is unset");
    s_open_error = ESP_ERR_NVS_NOT_FOUND;
    CHECK(!config_set_up_or_unreadable(), "a factory unit (namespace never written) is not set up");
    s_open_error = ESP_FAIL;
    CHECK(config_set_up_or_unreadable(), "a namespace that can't be opened must read as set up");
    s_open_error = ESP_OK;
    fake_put("access_token", "tok");
    CHECK(config_set_up_or_unreadable(), "a device token is set up");
    s_get_error_key = "access_token";
    CHECK(!config_is_provisioned(), "config_is_provisioned itself is unchanged (false on an error)");
    CHECK(config_set_up_or_unreadable(), "a device token that can't be read must read as set up");
    fake_reset();
    fake_put("auth_token", "tok");
    s_get_error_key = "auth_token";
    CHECK(config_set_up_or_unreadable(), "an auth token that can't be read must read as set up");
    fake_reset();
    fake_put("setup_complete", "1");
    CHECK(config_set_up_or_unreadable(), "the marker alone is set up (its token dropped)");
}

/* An owner change sweeps Link's store but what it keeps itself (owner_data_forget_late()): every key of the pairing,
 * its journal, Wi-Fi and the device key is this store's; a setting another file keeps here (the voice volume, the
 * pixel avatar's style) or one added later is not, and goes. */
static void test_the_owner_sweep_leaves_the_pairing_to_it(void) {
    static const char *const own[] = {
        "access_token", "refresh_token", "auth_token", "mg_proof_k", "setup_wifi", "username", "api_url",
        "api_url_v2", "noise_host", "pair_sdk_hint", "vm_url", "node_id", "tok_exp", "dev_key", "dev_key_id",
        "bound_vm_id", "bound_vm_kind", "rp_open", "rp_at", "rp_dk", "setup_complete", "owner_reset", "tok_update",
        "ssid", "password", "wifi_channel", "wifi_others", "wifi_hidden", "wifi_proxy",
        SETUP_STAGED_KEY,   /* a first Wi-Fi setup's own wipe runs with it there (app.c commit_setup()) */
    };
    for (size_t i = 0; i < sizeof(own) / sizeof(own[0]); i++) CHECK(config_store_owns(own[i]), own[i]);
    static const char *const others[] = {"voice_volume", "pixel_style", "pix_test_off", "a_new_setting",
                                         "avatar_vm"};   /* avatar sync's VM goes at every owner change */
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) CHECK(!config_store_owns(others[i]), others[i]);
}

/* A Wi-Fi setup's staged mark goes only once all it staged is verified gone: a token whose erase failed keeps it, so
 * no boot takes that token for a pair from older firmware (setup_boot.h). */
static void test_the_staged_mark_goes_last(void) {
    fake_reset();
    fake_put("access_token", "staged");
    fake_put("refresh_token", "staged");
    fake_put(SETUP_STAGED_KEY, "1");
    s_commit_error_key = "access_token";
    CHECK(!config_clear_pairing(), "a failed erase was reported as cleared");
    CHECK(find_entry(SETUP_STAGED_KEY) != NULL, "the staged mark went before the token it stood for");
    s_commit_error_key = NULL;
    CHECK(config_clear_pairing() && !find_entry(SETUP_STAGED_KEY) && !find_entry("access_token"), "clear again");
}

/* A Wi-Fi setup staged and never committed set nobody up: its clear keeps the face set by hand before it and drops the
 * device key binding it stored; a committed pairing's clear takes the face and keeps the binding (config_store.h). */
static void test_a_staged_setups_clear_keeps_the_face_set_by_hand(void) {
    device_key_binding_t binding = counting_binding();
    fake_reset();
    fake_put("pick", "3");
    fake_put("size", "1");
    CHECK(config_set_device_key(&binding), "fixture binding");
    fake_put("access_token", "staged");
    fake_put("refresh_token", "staged");
    fake_put(SETUP_STAGED_KEY, "1");
    CHECK(config_clear_pairing(), "staged clear");
    CHECK(find_entry("pick") != NULL && find_entry("size") != NULL, "a staged setup's clear took the face set by hand");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_ABSENT, "a staged setup's binding outlived it");
    CHECK(!find_entry("access_token") && !find_entry(SETUP_STAGED_KEY), "a staged setup's clear left its tokens");

    fake_reset();
    fake_put("pick", "3");
    CHECK(config_set_device_key(&binding), "fixture binding");
    fake_put("access_token", "committed");
    fake_put("refresh_token", "committed");
    fake_put("setup_complete", "1");
    CHECK(config_clear_pairing(), "committed clear");
    CHECK(find_entry("pick") == NULL, "a pairing's clear kept its face");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT, "a pairing's clear took the device key");
}

/* Tokens a boot withheld read as none, and as no proof the gadget is unset, until a setup stores its own pair; the next
 * boot decides again (config_store.h). */
static void test_withheld_tokens_read_as_none(void) {
    char access[16], refresh[16];
    fake_reset();
    fake_put("access_token", "left");
    fake_put("refresh_token", "left");
    CHECK(config_resume_owner_reset(), "boot");
    config_withhold_credentials();
    CHECK(!config_is_provisioned(), "withheld tokens read as provisioned");
    CHECK(!config_get_token_pair(access, sizeof(access), refresh, sizeof(refresh)), "withheld tokens were read");
    CHECK(config_set_up_or_unreadable(), "withheld tokens read as an unset gadget");
    CHECK(config_set_token_pair("mine", "mine-r", 0) && config_is_provisioned(), "a setup's own pair stayed withheld");
    CHECK(config_get_token_pair(access, sizeof(access), refresh, sizeof(refresh)) && !strcmp(access, "mine"),
          "a setup's own pair unreadable");
    config_withhold_credentials();
    CHECK(config_resume_owner_reset() && config_is_provisioned(), "a boot kept the last boot's decision");
}

int main(void) {
    test_a_staged_setups_clear_keeps_the_face_set_by_hand();
    test_withheld_tokens_read_as_none();
    test_the_staged_mark_goes_last();
    test_setup_marker_fails_closed();
    test_set_up_fails_closed();
    test_lookup_is_tri_state();
    test_the_owner_sweep_leaves_the_pairing_to_it();
    test_erase_propagates_commit_failure();
    test_token_pair_is_one_update();
    test_a_setting_without_room_gets_the_diagnostics_room();
    test_token_pair_reader_never_mixes_pairs();
    test_setup_clear_verifies_credentials_and_preserves_identity();
    test_pairing_clear_preserves_wifi_channel();
    test_setup_clear_fails_closed_on_uncommitted_credential();
    test_unpair_clears_pairing_wifi_and_marker();
    test_unpair_keeps_marker_until_pairing_is_gone();
    test_reset_clears_endpoints_before_credentials();
    test_device_key_round_trips_as_base64_strings();
    test_partial_or_malformed_key_is_unusable();
    test_failed_key_write_leaves_no_partial_binding();
    test_setup_clear_removes_device_key();
    test_pairing_clear_keeps_device_key();
    test_unpair_keeps_device_key();
    test_device_key_clear_fails_closed_on_uncommitted_erase();
    test_plaintext_store_reports_insecure_storage();
    test_unpair_is_not_an_owner_reset();
    test_reprovision_journal_keeps_the_binding_aside();
    test_unreadable_journal_marker_never_reads_keyless();
    test_binding_reads_survive_a_journal_change_midway();
    test_failed_marker_erase_keeps_the_journal_whole();
    test_unpair_retiring_an_open_journal_keeps_the_committed_binding();
    puts("config_store harness: PASS");
    return 0;
}
