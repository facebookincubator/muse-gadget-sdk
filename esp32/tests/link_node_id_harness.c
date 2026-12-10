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
 * Node ids: main/identity.c on the real
 * main/config_store.c, over a fake NVS that keeps its contents across
 * "reboots" (identity_init() again). Every build of the SDK offers
 * gadget-XXXXXX to a new setup and stores it with its tokens; a Home Link
 * product build (HOME_LINK: MUSE_NODE_ID_PREFIX "homelink") offers
 * homelink-XXXXXX. A device set up earlier keeps its stored id through
 * reboots, updates and token refreshes until a setup commits a new one; a
 * stored id is never renamed. Credentials stored without an id were issued
 * for homelink-XXXXXX: only the Home Link build uses them
 * (identity_unstored_id_usable(); app.c clears them on every other build).
 *
 * A setup stores the id before its tokens (app.c accept_pairing_credentials());
 * a Muse Gadget build (GADGET_BUILD) also commits it with K through the
 * re-provisioning journal (commit_setup()): an abandoned or power-cut
 * re-setup keeps the old id, and the device session's handover names the
 * current pair's. XXXXXX is the Wi-Fi STA MAC's last three octets,
 * lowercase, the BLE name's digits.
 */

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config_store.h"
#include "esp_mac.h"
#include "identity.h"
#include "nvs.h"

#define CHECK(cond, ...) do {                                                \
    if (!(cond)) {                                                           \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);               \
        fprintf(stderr, __VA_ARGS__);                                        \
        fputc('\n', stderr);                                                 \
        exit(1);                                                             \
    }                                                                        \
} while (0)

#define MAX_ENTRIES 64
#define KEY_BYTES 16
#define VALUE_BYTES 256

static struct {
    bool used;
    char key[KEY_BYTES];
    char value[VALUE_BYTES];
} s_nvs[MAX_ENTRIES];

static int find(const char *key) {
    for (int i = 0; i < MAX_ENTRIES; i++) {
        if (s_nvs[i].used && strcmp(s_nvs[i].key, key) == 0) return i;
    }
    return -1;
}

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out) {
    (void)ns;
    (void)mode;
    *out = 1;
    return ESP_OK;
}
void nvs_close(nvs_handle_t h) { (void)h; }
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
esp_err_t nvs_flash_init(void) { return ESP_OK; }
esp_err_t nvs_flash_init_partition(const char *part) { (void)part; return ESP_OK; }
const char *esp_err_to_name(esp_err_t err) { return err == ESP_OK ? "ESP_OK" : "ESP_FAIL"; }

static const char *s_read_fails;   // reading this key fails (it's there): s_read_fail_times reads, 0 for every read
static int s_read_fail_times;
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len) {
    (void)h;
    if (s_read_fails && !strcmp(key, s_read_fails) && find(key) >= 0) {
        if (s_read_fail_times > 0 && --s_read_fail_times == 0) s_read_fails = NULL;
        return ESP_FAIL;
    }
    int i = find(key);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    size_t need = strlen(s_nvs[i].value) + 1;
    if (!out) {
        *len = need;
        return ESP_OK;
    }
    if (*len < need) {
        *len = need;
        return ESP_ERR_NVS_INVALID_LENGTH;
    }
    memcpy(out, s_nvs[i].value, need);
    *len = need;
    return ESP_OK;
}

esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *value) {
    (void)h;
    int i = find(key);
    for (int j = 0; i < 0 && j < MAX_ENTRIES; j++) {
        if (!s_nvs[j].used) i = j;
    }
    CHECK(i >= 0 && strlen(key) < KEY_BYTES && strlen(value) < VALUE_BYTES, "fake NVS: %s", key);
    s_nvs[i].used = true;
    snprintf(s_nvs[i].key, sizeof(s_nvs[i].key), "%s", key);
    snprintf(s_nvs[i].value, sizeof(s_nvs[i].value), "%s", value);
    return ESP_OK;
}

esp_err_t nvs_erase_key(nvs_handle_t h, const char *key) {
    (void)h;
    int i = find(key);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    memset(&s_nvs[i], 0, sizeof(s_nvs[i]));
    return ESP_OK;
}

// The Wi-Fi STA MAC ends ab:cd:ef (lowercase in the node id, uppercase in
// the name: the same digits), the Bluetooth address 44:55:66.
esp_err_t esp_read_mac(uint8_t *mac, int type) {
    memset(mac, 0, 6);
    if (type == ESP_MAC_WIFI_STA) {
        mac[3] = 0xab, mac[4] = 0xcd, mac[5] = 0xef;
    } else if (type == ESP_MAC_BT) {
        mac[3] = 0x44, mac[4] = 0x55, mac[5] = 0x66;
    } else {
        return ESP_FAIL;
    }
    return ESP_OK;
}

#define GADGET_ID "gadget-abcdef"
#define HOMELINK_ID "homelink-abcdef"
#ifdef HOME_LINK
#define SETUP_ID HOMELINK_ID
#define OTHER_ID GADGET_ID
#else
#define SETUP_ID GADGET_ID
#define OTHER_ID HOMELINK_ID
#endif
#define K_HEX "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff"

static const char *nvs(const char *key) {
    int i = find(key);
    return i < 0 ? NULL : s_nvs[i].value;
}

static void wipe(void) { memset(s_nvs, 0, sizeof(s_nvs)); }

// A boot (or the first boot of an update): boot recovery, then the identity,
// in app_run()'s order (an owner reset first, then the re-provisioning journal).
static void boot(void) {
    CHECK(config_resume_owner_reset(), "boot resumes owner reset before identity");
    (void)config_reprovision_recover();
    identity_init();
}

static void expect(const char *in_use, const char *when) {
    CHECK(strcmp(identity_node_id(), in_use) == 0, "%s: node id %s, not %s", when, identity_node_id(), in_use);
}

static void test_stored_id_never_renamed(void) {
    wipe();
    config_set_str("node_id", HOMELINK_ID);
    config_set_str("access_token", "access");
    boot();
    expect(HOMELINK_ID, "stored homelink- id");
    wipe();
    config_set_str("node_id", GADGET_ID);
    config_set_str("access_token", "access");
    boot();
    expect(GADGET_ID, "stored gadget- id");
}

// What a setup stores (app.c, accept_pairing_credentials() and the commit):
// the id device_info offered first, then the tokens, the setup marker; then
// the refresh.
static void set_up(const char *access) {
    CHECK(config_set_str("node_id", identity_setup_node_id()) && config_set_str("access_token", access)
              && config_set_str("refresh_token", "refresh") && config_mark_setup_complete(),
          "setup writes");
    (void)identity_refresh_node_id();
}

// A device set up by firmware that stored no id: tokens, no node_id.
static void unstored_setup(void) {
    wipe();
    config_set_str("ssid", "home");
    config_set_str("access_token", "old-access");
    config_set_str("refresh_token", "old-refresh");
    config_set_str("setup_complete", "1");
}

// A device set up earlier with the other prefix, stored with its tokens.
static void other_setup(void) {
    unstored_setup();
    config_set_str("node_id", OTHER_ID);
}

static void test_new_setup_offers_and_stores_its_id(void) {
    wipe();
    boot();
    CHECK(strcmp(identity_setup_node_id(), SETUP_ID) == 0, "setup id %s", identity_setup_node_id());
    expect(SETUP_ID, "not set up");
    CHECK(strcmp(identity_ble_name(), "MuseGadget-ABCDEF") == 0, "name %s", identity_ble_name());
    set_up("access");
    CHECK(strcmp(nvs("node_id"), SETUP_ID) == 0, "stored %s", nvs("node_id"));
    expect(SETUP_ID, "set up");
    boot();
    expect(SETUP_ID, "reboot after setup");
    // A token refresh leaves the id alone.
    CHECK(config_set_str("access_token", "refreshed") && config_set_str("refresh_token", "r2"), "refresh");
    CHECK(!identity_refresh_node_id(), "a refresh changed the id");
    expect(SETUP_ID, "after a refresh");
}

static void test_stored_other_id_kept_until_set_up_again(void) {
    other_setup();
    boot();
    expect(OTHER_ID, "boot");
    CHECK(strcmp(identity_setup_node_id(), SETUP_ID) == 0, "setup id %s", identity_setup_node_id());
    boot();   // an update's first boot reads the same NVS
    expect(OTHER_ID, "reboot / OTA");
    CHECK(config_set_token_pair("new-access", "new-refresh", 0), "token update");
    CHECK(!identity_refresh_node_id(), "a token update changed the id");
    boot();
    expect(OTHER_ID, "reboot after a token update");
    CHECK(strcmp(nvs("node_id"), OTHER_ID) == 0, "stored id renamed to %s", nvs("node_id"));
    set_up("second-access");
    expect(SETUP_ID, "set up again");
    boot();
    expect(SETUP_ID, "reboot");
}

static void test_unstored_credentials(void) {
    unstored_setup();
    boot();
#ifdef HOME_LINK
    // Issued for homelink-XXXXXX, the id this build offers: kept under it.
    CHECK(identity_unstored_id_usable(), "a Home Link build refused unstored credentials");
    expect(SETUP_ID, "unstored credentials");
    CHECK(strcmp(identity_paired_node_id(), SETUP_ID) == 0, "unstored credentials: none to use");
#else
    // Issued for homelink-XXXXXX, not this build's id: never used under another, the setup id included (app.c
    // clears them at boot); no id in use until they're gone.
    CHECK(!identity_unstored_id_usable(), "a community build kept unstored credentials");
    expect("", "unstored credentials");
    CHECK(!identity_paired_node_id()[0], "unstored credentials used under %s", identity_paired_node_id());
    // Gone (the unpair): not set up, the device offers its own.
    CHECK(config_erase_key("access_token") && config_erase_key("refresh_token") && config_erase_key("setup_complete"),
          "unpair");
    (void)identity_refresh_node_id();
    expect(SETUP_ID, "unstored credentials gone");
#endif
    CHECK(!nvs("node_id"), "an id was stored for them");
    wipe();
    config_set_str("auth_token", "legacy");   // the oldest credentials
    boot();
#ifdef HOME_LINK
    expect(SETUP_ID, "legacy auth token");
#else
    expect("", "legacy auth token");
#endif
}

// A stored id that can't be read is never taken for none: not the setup id in its place, no id until it reads (a
// few tries at once, then each time one is asked for), and the stored one once it does.
static void test_unreadable_stored_id(void) {
    other_setup();
    s_read_fails = "node_id";
    s_read_fail_times = 2;   // the first two reads: refresh's own retries read it
    boot();
    expect(OTHER_ID, "a stored id read on a retry");
    other_setup();
    s_read_fails = "node_id";
    s_read_fail_times = 0;   // every read
    boot();
    expect("", "an unreadable stored id");
    CHECK(!identity_paired_node_id()[0], "an unreadable stored id taken for %s", identity_paired_node_id());
    s_read_fails = NULL;   // readable again
    CHECK(strcmp(identity_paired_node_id(), OTHER_ID) == 0, "the stored id not read again: %s",
          identity_paired_node_id());
    expect(OTHER_ID, "the stored id, read again");
    // Nor while the re-provisioning journal's marker can't be read: which key holds the id is unknown.
    other_setup();
    config_set_str("rp_open", "1");
    s_read_fails = "rp_open";
    s_read_fail_times = 0;
    boot();
    expect("", "the id while the journal's marker can't be read");
    s_read_fails = NULL;
    config_erase_key("rp_open");
    // Set up with none stored and tokens that can't be read: no proof it's unset, so no id either.
    unstored_setup();
    s_read_fails = "access_token";
    s_read_fail_times = 0;
    boot();
#ifdef HOME_LINK
    expect(SETUP_ID, "unreadable tokens on a Home Link build");   // its own id, as with readable ones
#else
    expect("", "the setup id for unreadable tokens");
#endif
    s_read_fails = NULL;
    // One that fails a single read, then reads: still none (the setup id needs both tokens read as absent).
    unstored_setup();
    s_read_fails = "access_token";
    s_read_fail_times = 1;
    boot();
#ifdef HOME_LINK
    expect(SETUP_ID, "a token read failing once on a Home Link build");
#else
    expect("", "the setup id after a token read failed once");
#endif
    s_read_fails = NULL;
    // One stored empty (a torn write) is no id either, never the setup id in its place.
    other_setup();
    config_set_str("node_id", "");
    boot();
    expect("", "an empty stored id");
    // Not set up: an unreadable id key there still isn't the setup id's to take.
    wipe();
    config_set_str("node_id", OTHER_ID);
    s_read_fails = "node_id";
    s_read_fail_times = 0;
    boot();
    expect("", "an unreadable id on a device not set up");
    s_read_fails = NULL;
}

static void test_reset_or_unpair_then_setup(void) {
    other_setup();
    boot();
    CHECK(config_clear_setup(), "reset");
    boot();
    expect(SETUP_ID, "after reset");
    set_up("access");
    expect(SETUP_ID, "setup after reset");
    other_setup();
    boot();
    CHECK(config_unpair(), "unpair");
    CHECK(!nvs("node_id"), "unpair kept the node id");
    CHECK(identity_refresh_node_id(), "an unpair kept the old id");
    expect(SETUP_ID, "unpaired");
    other_setup();
    boot();
    CHECK(config_clear_pairing(), "credentials cleared");
    CHECK(identity_refresh_node_id(), "cleared credentials kept the old id");
    expect(SETUP_ID, "credentials cleared");
}

#ifdef GADGET_BUILD
// What commit_setup() stores (app.c): the pair, K, the id device_info
// offered, the setup marker; then the journal's end and the refresh.
static void commit_setup(const char *access, bool again) {
    CHECK(config_set_str("refresh_token", "refresh") && config_set_str("access_token", access)
              && config_set_str("mg_proof_k", K_HEX) && config_set_str("node_id", identity_setup_node_id())
              && config_mark_setup_complete(),
          "setup writes");
    if (again) CHECK(config_reprovision_commit(), "journal commit");
    (void)identity_refresh_node_id();
}

// A gadget set up earlier with the other id, stored with K.
static void old_gadget_setup(void) {
    wipe();
    config_set_str("access_token", "old-access");
    config_set_str("refresh_token", "old-refresh");
    config_set_str("mg_proof_k", K_HEX);
    config_set_str("node_id", OTHER_ID);
    config_set_str("setup_complete", "1");
}

// The node id the device session's credentials hand over (mg_glue.c session_credentials(), run by
// test_link_node_id.py's HandoverTest): the one stored with the current pair, journal-aware.
static const char *handover_node(void) {
    static char node[64];
    return config_get_node_id(node, sizeof(node)) ? node : "";
}

static void test_gadget_commit_stores_its_id(void) {
    wipe();
    boot();
    commit_setup("access", false);
    CHECK(strcmp(nvs("node_id"), SETUP_ID) == 0, "stored %s", nvs("node_id"));
    expect(SETUP_ID, "set up");
    boot();
    expect(SETUP_ID, "reboot after setup");
    // A credentials update (the device session's, or a refresh): the pair
    // changes in one journalled commit, K and the id stay.
    CHECK(config_set_token_pair("new-access", "new-refresh", 0), "token update");
    CHECK(!identity_refresh_node_id(), "a token update changed the id");
    expect(SETUP_ID, "credentials update");
}

static void test_setup_again_takes_the_new_id(void) {
    old_gadget_setup();
    boot();
    CHECK(config_reprovision_begin(), "journal begin");
    expect(OTHER_ID, "during a re-setup, before its commit");
    commit_setup("second-access", true);
    expect(SETUP_ID, "re-setup committed");
    boot();
    expect(SETUP_ID, "reboot after re-setup");
}

static void test_abandoned_setup_again_keeps_old_id(void) {
    old_gadget_setup();
    boot();
    CHECK(config_reprovision_begin(), "journal begin");
    config_set_str("access_token", "second-access");
    config_set_str("node_id", SETUP_ID);
    CHECK(config_reprovision_rollback(), "rollback");
    CHECK(!identity_refresh_node_id(), "a rolled-back setup changed the id");
    expect(OTHER_ID, "rolled back");
    // A power cut before the commit: boot recovery puts the old setup back.
    CHECK(config_reprovision_begin(), "journal begin");
    config_set_str("access_token", "third-access");
    config_set_str("node_id", SETUP_ID);
    boot();
    expect(OTHER_ID, "power cut before the commit");
    CHECK(strcmp(nvs("node_id"), OTHER_ID) == 0, "stored %s", nvs("node_id"));
}

static void test_handover_names_the_current_pairs_id(void) {
    // A gadget being set up again: device_info offers the new id, the
    // re-setup has written it, but until the commit the handover names the
    // id the current pair is for.
    old_gadget_setup();
    boot();
    CHECK(strcmp(handover_node(), OTHER_ID) == 0, "set up: %s", handover_node());
    CHECK(config_reprovision_begin(), "journal begin");
    CHECK(config_set_str("access_token", "second-access") && config_set_str("node_id", identity_setup_node_id()),
          "re-setup writes");
    CHECK(strcmp(identity_setup_node_id(), SETUP_ID) == 0, "offer %s", identity_setup_node_id());
    CHECK(strcmp(handover_node(), OTHER_ID) == 0, "mid re-setup: %s", handover_node());
    commit_setup("second-access", true);
    CHECK(strcmp(handover_node(), SETUP_ID) == 0, "committed: %s", handover_node());

    // Abandoned: still the old id.
    old_gadget_setup();
    boot();
    CHECK(config_reprovision_begin(), "journal begin");
    CHECK(config_set_str("node_id", SETUP_ID), "re-setup write");
    CHECK(strcmp(handover_node(), OTHER_ID) == 0, "mid re-setup: %s", handover_node());
    CHECK(config_reprovision_rollback(), "rollback");
    CHECK(strcmp(handover_node(), OTHER_ID) == 0, "abandoned: %s", handover_node());
}
#endif

int main(void) {
    test_stored_id_never_renamed();
    test_new_setup_offers_and_stores_its_id();
    test_stored_other_id_kept_until_set_up_again();
    test_unstored_credentials();
    test_unreadable_stored_id();
    test_reset_or_unpair_then_setup();
#ifdef GADGET_BUILD
    test_gadget_commit_stores_its_id();
    test_setup_again_takes_the_new_id();
    test_abandoned_setup_again_keeps_old_id();
    test_handover_names_the_current_pairs_id();
#endif
#if defined(HOME_LINK)
    puts("node id harness (Home Link): PASS");
#elif defined(GADGET_BUILD)
    puts("node id harness (gadget): PASS");
#else
    puts("node id harness (Wi-Fi): PASS");
#endif
    return 0;
}
