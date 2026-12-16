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

#include "cJSON.h"
#include "config_store.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "wifi_known.h"

#define MAX_ENTRIES 24
#define KEY_BYTES 16
#define VALUE_BYTES 4000   // NVS's own limit for a string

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

static fake_entry_t s_entries[MAX_ENTRIES];
static bool s_pending_set;
static bool s_pending_erase;
static char s_pending_key[KEY_BYTES];
static char s_pending_value[VALUE_BYTES];
static int s_writes;
static int s_locked;
static int s_commit_budget = -1;   // commits left before the power goes (-1: never)
static const char *s_unreadable;   // a key whose value can't be read
static const char *s_unerasable;   // a key whose erase fails

// ---- Fakes ------------------------------------------------------------------

SemaphoreHandle_t xSemaphoreCreateMutex(void) {
    static int mutex;
    return &mutex;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t wait_ticks) {
    (void)semaphore;
    (void)wait_ticks;
    CHECK(s_locked == 0, "wifi_known took its lock twice");
    s_locked++;
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore) {
    (void)semaphore;
    CHECK(s_locked == 1, "wifi_known gave a lock it didn't hold");
    s_locked--;
    return pdTRUE;
}

static fake_entry_t *find_entry(const char *key) {
    for (size_t i = 0; i < MAX_ENTRIES; i++) {
        if (s_entries[i].used && strcmp(s_entries[i].key, key) == 0) {
            return &s_entries[i];
        }
    }
    return NULL;
}

static void fake_put(const char *key, const char *value) {
    CHECK(strlen(key) < KEY_BYTES, "NVS key too long: %s", key);
    CHECK(strlen(value) < VALUE_BYTES, "NVS value too long for %s", key);
    fake_entry_t *entry = find_entry(key);
    for (size_t i = 0; !entry && i < MAX_ENTRIES; i++) {
        if (!s_entries[i].used) {
            entry = &s_entries[i];
            entry->used = true;
            snprintf(entry->key, sizeof(entry->key), "%s", key);
        }
    }
    CHECK(entry != NULL, "fake NVS is full");
    snprintf(entry->value, sizeof(entry->value), "%s", value);
}

static const char *fake_get(const char *key) {
    fake_entry_t *entry = find_entry(key);
    return entry ? entry->value : NULL;
}

static void fake_reset(void) {
    memset(s_entries, 0, sizeof(s_entries));
    s_pending_set = s_pending_erase = false;
    s_writes = 0;
    s_commit_budget = -1;
    s_unreadable = NULL;
    s_unerasable = NULL;
    CHECK(config_resume_owner_reset(), "fresh device boot");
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
    *out_handle = 1;
    return ESP_OK;
}

void nvs_close(nvs_handle_t handle) {
    (void)handle;
    s_pending_set = s_pending_erase = false;
}

esp_err_t nvs_get_str(nvs_handle_t handle, const char *key, char *out_value,
                      size_t *length) {
    (void)handle;
    const char *value = fake_get(key);
    if (!value) return ESP_ERR_NVS_NOT_FOUND;
    if (out_value && s_unreadable && !strcmp(key, s_unreadable)) return ESP_FAIL;
    size_t required = strlen(value) + 1;
    if (!out_value) {
        *length = required;
        return ESP_OK;
    }
    if (*length < required) {
        *length = required;
        return ESP_ERR_NVS_INVALID_LENGTH;
    }
    memcpy(out_value, value, required);
    *length = required;
    return ESP_OK;
}

esp_err_t nvs_set_str(nvs_handle_t handle, const char *key, const char *value) {
    (void)handle;
    s_pending_set = true;
    snprintf(s_pending_key, sizeof(s_pending_key), "%s", key);
    snprintf(s_pending_value, sizeof(s_pending_value), "%s", value);
    return ESP_OK;
}

esp_err_t nvs_erase_key(nvs_handle_t handle, const char *key) {
    (void)handle;
    if (!find_entry(key)) return ESP_ERR_NVS_NOT_FOUND;
    if (s_unerasable && !strcmp(key, s_unerasable)) return ESP_FAIL;
    s_pending_erase = true;
    snprintf(s_pending_key, sizeof(s_pending_key), "%s", key);
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle) {
    (void)handle;
    if (s_commit_budget == 0) {   // the power went: nothing more reaches the flash
        s_pending_set = s_pending_erase = false;
        return ESP_OK;
    }
    if (s_commit_budget > 0 && (s_pending_set || s_pending_erase)) s_commit_budget--;
    if (s_pending_set) {
        fake_put(s_pending_key, s_pending_value);
        s_writes++;
    } else if (s_pending_erase) {
        fake_entry_t *entry = find_entry(s_pending_key);
        if (entry) memset(entry, 0, sizeof(*entry));
        s_writes++;
    }
    s_pending_set = s_pending_erase = false;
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

// ---- Helpers ----------------------------------------------------------------

static wifi_known_list_t s_list;

static int load(void) {
    int n = wifi_known_load(&s_list);
    CHECK(n == s_list.count, "load returned %d for %d networks", n, s_list.count);
    CHECK(s_locked == 0, "lock held after load");
    return n;
}

static void expect_order(const char *const *ssids, int count) {
    CHECK(load() == count, "expected %d networks, have %d", count, s_list.count);
    for (int i = 0; i < count; i++) {
        CHECK(strcmp(s_list.nets[i].ssid, ssids[i]) == 0,
              "network %d is %s, expected %s", i, s_list.nets[i].ssid, ssids[i]);
    }
}

// A password says a secured network, none an open one, as a person typing
// them in says it.
static wifi_known_auth_t typed(const char *password) {
    return password[0] ? WIFI_KNOWN_AUTH_PSK : WIFI_KNOWN_AUTH_OPEN;
}

static void remember(const char *ssid, const char *password, int hidden) {
    CHECK(wifi_known_remember(ssid, password, typed(password), hidden), "remember %s failed", ssid);
    CHECK(s_locked == 0, "lock held after remember");
}

static void remember_as(const char *ssid, const char *password, wifi_known_auth_t auth, int hidden) {
    CHECK(wifi_known_remember(ssid, password, auth, hidden), "remember %s failed", ssid);
    CHECK(s_locked == 0, "lock held after remember");
}

// Whether a join could use the saved network named ssid.
static bool joinable(const char *ssid) {
    load();
    for (int i = 0; i < s_list.count; i++) {
        if (!strcmp(s_list.nets[i].ssid, ssid)) {
            return wifi_known_auth_fits(s_list.nets[i].auth, s_list.nets[i].password);
        }
    }
    return false;
}

// ---- Tests ------------------------------------------------------------------

static void test_empty_and_round_trip(void) {
    fake_reset();
    CHECK(load() == 0, "nothing saved should load as no networks");

    remember("Home", "home-pass", 0);
    const char *one[] = {"Home"};
    expect_order(one, 1);
    CHECK(strcmp(s_list.nets[0].password, "home-pass") == 0, "password lost");
    CHECK(!s_list.nets[0].hidden, "not hidden");
    // The first network stays where one-network code (and older firmware)
    // reads it.
    CHECK(fake_get("ssid") && strcmp(fake_get("ssid"), "Home") == 0, "ssid key");
    CHECK(fake_get("password") && strcmp(fake_get("password"), "home-pass") == 0,
          "password key");
    CHECK(!fake_get("wifi_others"), "one network needs no list");
    CHECK(fake_get("wifi_hidden") && !strcmp(fake_get("wifi_hidden"), "0") && !s_list.nets[0].hidden_unknown,
          "saved as not hidden");

    remember("Office", "office \"pass\" \\ 1", 0);
    remember("Cafe", "", 0);
    const char *three[] = {"Cafe", "Office", "Home"};
    expect_order(three, 3);
    CHECK(strcmp(s_list.nets[0].password, "") == 0, "open network");
    CHECK(strcmp(s_list.nets[1].password, "office \"pass\" \\ 1") == 0,
          "password with quotes and backslash didn't survive: %s",
          s_list.nets[1].password);
    CHECK(strcmp(s_list.nets[2].password, "home-pass") == 0, "oldest password");
    CHECK(fake_get("wifi_others") != NULL, "others saved");
    CHECK(strstr(fake_get("wifi_others"), "Cafe") == NULL,
          "the first network isn't repeated in the list");

    // Saving what's already saved writes nothing.
    int writes = s_writes;
    remember("Cafe", "", -1);
    CHECK(s_writes == writes, "unchanged list rewrote %d keys", s_writes - writes);
}

// Saved before the kind was kept: a password says secured, an empty one open
// (how older firmware saved an open network), and none says nothing.
static void test_legacy_single_network(void) {
    fake_reset();
    fake_put("ssid", "Old");
    fake_put("password", "old-pass");
    const char *one[] = {"Old"};
    expect_order(one, 1);
    CHECK(strcmp(s_list.nets[0].password, "old-pass") == 0, "legacy password");
    CHECK(s_list.nets[0].auth == WIFI_KNOWN_AUTH_PSK && joinable("Old"), "legacy secured network");

    fake_reset();
    fake_put("ssid", "Cafe");
    fake_put("password", "");
    expect_order((const char *[]){"Cafe"}, 1);
    CHECK(s_list.nets[0].auth == WIFI_KNOWN_AUTH_OPEN && joinable("Cafe"), "legacy open network");

    // No password at all (erased to make room for a reset, say) is no open
    // network: it isn't joined.
    fake_reset();
    fake_put("ssid", "Home");
    expect_order((const char *[]){"Home"}, 1);
    CHECK(s_list.nets[0].auth == WIFI_KNOWN_AUTH_UNKNOWN && !joinable("Home"),
          "a missing password isn't an open network");
}

static void test_remember_reorders_and_caps(void) {
    fake_reset();
    remember("A", "pa", 0);
    remember("B", "pb", 0);
    remember("C", "pc", 0);
    remember("A", "pa2", -1);
    const char *order[] = {"A", "C", "B"};
    expect_order(order, 3);
    CHECK(strcmp(s_list.nets[0].password, "pa2") == 0, "new password kept");

    char name[8];
    for (int i = 0; i < 10; i++) {
        snprintf(name, sizeof(name), "N%d", i);
        remember(name, "secret", 0);
    }
    CHECK(load() == WIFI_KNOWN_MAX, "capped at %d, have %d", WIFI_KNOWN_MAX,
          s_list.count);
    for (int i = 0; i < WIFI_KNOWN_MAX; i++) {
        snprintf(name, sizeof(name), "N%d", 9 - i);
        CHECK(strcmp(s_list.nets[i].ssid, name) == 0, "slot %d is %s, not %s",
              i, s_list.nets[i].ssid, name);
    }

    // Eight of the longest names and passwords still fit.
    fake_reset();
    char ssid[WIFI_KNOWN_SSID_MAX + 1], pass[WIFI_KNOWN_PASS_MAX + 1];
    for (int i = 0; i < WIFI_KNOWN_MAX; i++) {
        memset(ssid, 'a' + i, WIFI_KNOWN_SSID_MAX);
        ssid[WIFI_KNOWN_SSID_MAX] = '\0';
        memset(pass, '"', WIFI_KNOWN_PASS_MAX);
        pass[WIFI_KNOWN_PASS_MAX] = '\0';
        remember(ssid, pass, i % 2);
    }
    CHECK(load() == WIFI_KNOWN_MAX, "long entries dropped: %d", s_list.count);
    CHECK(strcmp(s_list.nets[WIFI_KNOWN_MAX - 1].password, pass) == 0,
          "long password");

    CHECK(!wifi_known_remember("", "x", WIFI_KNOWN_AUTH_PSK, 0), "empty name refused");
    CHECK(!wifi_known_remember("123456789012345678901234567890123", "x", WIFI_KNOWN_AUTH_PSK, 0),
          "33-byte name refused");
}

static void test_forget(void) {
    fake_reset();
    remember("A", "pa", 0);
    remember("B", "pb", 1);
    remember("C", "pc", 0);
    fake_put("wifi_channel", "11");

    // Not the first: the first and its channel stay.
    CHECK(wifi_known_forget("A"), "forget A");
    expect_order((const char *[]){"C", "B"}, 2);
    CHECK(fake_get("wifi_channel") != NULL, "channel kept");

    // The first: the next takes its place, with its password and flag.
    CHECK(wifi_known_forget("C"), "forget C");
    expect_order((const char *[]){"B"}, 1);
    CHECK(strcmp(fake_get("ssid"), "B") == 0, "B promoted to the ssid key");
    CHECK(strcmp(fake_get("password"), "pb") == 0, "B's password promoted");
    CHECK(fake_get("wifi_hidden") && strcmp(fake_get("wifi_hidden"), "1") == 0,
          "B's hidden flag promoted");
    CHECK(!fake_get("wifi_others"), "list erased when one network is left");
    CHECK(!fake_get("wifi_channel"), "C's channel erased");

    CHECK(wifi_known_forget("nope"), "forgetting an unknown network is fine");
    expect_order((const char *[]){"B"}, 1);

    CHECK(wifi_known_forget("B"), "forget the last");
    CHECK(load() == 0, "nothing left");
    CHECK(!fake_get("ssid") && !fake_get("password") && !fake_get("wifi_hidden"),
          "keys erased");

    remember("A", "pa", 0);
    remember("B", "pb", 1);
    fake_put("wifi_channel", "6");
    CHECK(wifi_known_forget_all(), "forget all");
    CHECK(load() == 0, "forget all left networks");
    const char *keys[] = {"ssid", "password", "wifi_hidden", "wifi_others",
                          "wifi_channel"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        CHECK(!fake_get(keys[i]), "%s left after forget all", keys[i]);
    }
}

static void test_hidden_flag(void) {
    fake_reset();
    remember("Hidden", "ph", 1);
    CHECK(load() == 1 && s_list.nets[0].hidden, "hidden flag saved");
    CHECK(fake_get("wifi_hidden") && strcmp(fake_get("wifi_hidden"), "1") == 0,
          "wifi_hidden key");

    remember("Seen", "ps", 0);
    CHECK(fake_get("wifi_hidden") && !strcmp(fake_get("wifi_hidden"), "0"), "flag follows the first network");
    CHECK(load() == 2 && !s_list.nets[0].hidden && s_list.nets[1].hidden,
          "flag kept in the list");

    remember("Hidden", "ph", -1);
    CHECK(load() == 2 && s_list.nets[0].hidden, "-1 keeps the flag");
    remember("New", "pn", -1);
    CHECK(load() == 3 && !s_list.nets[0].hidden, "-1 on a new network is 0");
    remember("Hidden", "ph", 0);
    CHECK(load() == 3 && !s_list.nets[0].hidden, "0 clears the flag");
}

static void test_channel_follows_first_network(void) {
    fake_reset();
    remember("A", "pa", 0);
    fake_put("wifi_channel", "6");
    remember("A", "pa", 0);
    CHECK(fake_get("wifi_channel") != NULL, "same first network keeps channel");
    remember("B", "pb", 0);
    CHECK(!fake_get("wifi_channel"), "a new first network drops the channel");
}

// Saved text that doesn't parse holds networks that weren't read: the list
// is never saved over (a save from it would drop them). Records in a list
// that parses are taken as far as they go.
static void test_bad_list_is_never_saved_over(void) {
    fake_reset();
    fake_put("ssid", "A");
    fake_put("password", "pa");
    fake_put("wifi_others", "{not json");
    expect_order((const char *[]){"A"}, 1);
    CHECK(!wifi_known_remember("B", "pb", WIFI_KNOWN_AUTH_PSK, 0), "no save over a list that didn't parse");
    CHECK(wifi_known_snapshot() == NULL, "nor a copy of it");
    CHECK(!strcmp(fake_get("wifi_others"), "{not json"), "the text stays");

    // A list that repeats the first network, or itself, loads once each.
    fake_put("wifi_others",
             "[{\"s\":\"A\",\"p\":\"x\"},{\"s\":\"B\",\"p\":\"pb\",\"h\":true},"
             "{\"s\":\"B\",\"p\":\"y\"},{\"p\":\"no name\"},{\"s\":\"\"}]");
    expect_order((const char *[]){"A", "B"}, 2);
    CHECK(strcmp(s_list.nets[0].password, "pa") == 0, "first network's password");
    CHECK(s_list.nets[1].hidden && strcmp(s_list.nets[1].password, "pb") == 0,
          "first copy of B wins");
}

static void test_clear_setup_forgets_networks(void) {
    fake_reset();
    remember("A", "pa", 0);
    remember("B", "pb", 1);
    fake_put("wifi_channel", "1");
    fake_put("device_state", "identity");
    CHECK(fake_get("wifi_others") && fake_get("wifi_hidden"), "set up");
    CHECK(config_clear_setup(), "clear setup");
    CHECK(load() == 0, "networks left after clear setup");
    CHECK(!fake_get("wifi_others"), "wifi_others left");
    CHECK(!fake_get("wifi_hidden"), "wifi_hidden left");
    CHECK(fake_get("device_state") != NULL, "device keys kept");
}

static void test_proxy_follows_its_network(void) {
    fake_reset();
    remember("Office", "wifi1", 0);
    network_proxy_config_t proxy = {.type = NETWORK_PROXY_SOCKS5, .host = "proxy.example",
                                     .port = 1080, .username = "agent", .password = "secret"};
    CHECK(wifi_known_set_proxy("Office", &proxy), "set remembered network proxy");
    CHECK(load() == 1 && s_list.nets[0].proxy.type == NETWORK_PROXY_SOCKS5, "primary round trip");
    CHECK(!strcmp(s_list.nets[0].proxy.password, "secret"), "proxy password round trip");
    remember("Home", "wifi2", 0);
    CHECK(load() == 2 && s_list.nets[0].proxy.type == NETWORK_PROXY_OFF, "new network defaults to direct");
    CHECK(s_list.nets[1].proxy.port == 1080, "moving to others keeps proxy");
    CHECK(!strcmp(s_list.nets[1].proxy.username, "agent"), "secondary auth round trip");
    remember("Office", "new-wifi-password", -1);
    CHECK(load() == 2 && s_list.nets[0].proxy.port == 1080, "password edit preserves proxy");
    CHECK(wifi_known_forget("Home"), "forget another network");
    CHECK(load() == 1 && s_list.nets[0].proxy.port == 1080, "forget preserves survivor proxy");
    CHECK(!wifi_known_set_proxy("missing", &proxy), "cannot create phantom networks");
    network_proxy_config_t off = {0};
    CHECK(wifi_known_set_proxy("Office", &off), "turn proxy off");
    CHECK(load() == 1 && s_list.nets[0].proxy.type == NETWORK_PROXY_OFF, "off round trip");
    CHECK(!fake_get("wifi_proxy"), "off erases credentials");
    CHECK(wifi_known_set_proxy("Office", &proxy), "set again");
    fake_put("ssid", "Downgraded Home");
    CHECK(load() == 1 && s_list.nets[0].proxy.type == NETWORK_PROXY_OFF,
          "older firmware moving the first network cannot attach its predecessor's proxy");
    CHECK(config_clear_setup() && !fake_get("wifi_proxy"), "full setup reset erases proxy");
    CHECK(config_resume_owner_reset(), "reboot after full reset");
    // A primary proxy that doesn't parse (no memory to, say) fails closed: not
    // used, and the list isn't saved over (as one that couldn't be read),
    // which would put a placeholder where the proxy was. Forgetting every
    // network clears it.
    remember("Office", "wifi1", 0);
    fake_put("wifi_proxy", "{bad json");
    CHECK(load() == 1 && s_list.nets[0].proxy.type == NETWORK_PROXY_INVALID, "corrupt primary proxy fails closed");
    CHECK(!wifi_known_remember("Home", "wifi2", WIFI_KNOWN_AUTH_PSK, 0), "not saved over");
    CHECK(!strcmp(fake_get("wifi_proxy"), "{bad json"), "the text stays");
    CHECK(wifi_known_forget_all() && load() == 0 && !fake_get("wifi_proxy"), "forget_all clears it");
    // One saved invalid (a proxy set that couldn't be checked) is read whole,
    // and stays invalid as the network moves down.
    remember("Office", "wifi1", 0);
    fake_put("wifi_proxy", "{\"ssid\":\"Office\",\"type\":\"invalid\"}");
    CHECK(load() == 1 && s_list.nets[0].proxy.type == NETWORK_PROXY_INVALID, "saved invalid: fails closed");
    remember("Home", "wifi2", 0);
    CHECK(load() == 2 && s_list.nets[1].proxy.type == NETWORK_PROXY_INVALID, "invalid proxy survives MRU reorder");
    CHECK(wifi_known_forget("Office") && load() == 1, "forget removes network and proxy");
}

// A proxy set up for a network with a password stays with that network: the
// same name without one (an open lookalike, or the network opened up) gets no
// proxy, so the proxy's username and password never go out over it. And the
// reverse.
static void test_proxy_stays_with_its_auth(void) {
    fake_reset();
    remember("Office", "wifi1", 0);
    network_proxy_config_t proxy = {.type = NETWORK_PROXY_HTTP, .host = "proxy.example",
                                     .port = 3128, .username = "agent", .password = "secret"};
    CHECK(wifi_known_set_proxy("Office", &proxy), "set proxy");
    network_proxy_config_t got;
    CHECK(wifi_known_join_proxy("Office", WIFI_KNOWN_AUTH_PSK, &got) && got.port == 3128, "secured: its proxy");
    CHECK(wifi_known_join_proxy("Office", WIFI_KNOWN_AUTH_SAE, &got) && !strcmp(got.password, "secret"),
          "WPA3, still secured: its proxy");
    CHECK(!wifi_known_join_proxy("Office", WIFI_KNOWN_AUTH_OPEN, &got) && got.type == NETWORK_PROXY_OFF,
          "joined open: no proxy");
    CHECK(!wifi_known_join_proxy("Office", WIFI_KNOWN_AUTH_OWE, &got) && got.type == NETWORK_PROXY_OFF,
          "joined OWE (no password): no proxy");
    CHECK(!wifi_known_join_proxy("Office", WIFI_KNOWN_AUTH_UNKNOWN, &got) && got.type == NETWORK_PROXY_OFF,
          "a kind nobody knows: no proxy");
    CHECK(!wifi_known_join_proxy("Elsewhere", WIFI_KNOWN_AUTH_PSK, &got) && got.type == NETWORK_PROXY_OFF,
          "unknown: none");
    remember("Office", "", -1);
    CHECK(load() == 1 && s_list.nets[0].proxy.type == NETWORK_PROXY_OFF, "saved open: proxy dropped");
    CHECK(!fake_get("wifi_proxy"), "its credentials are gone from storage");
    // The other way: an open network's proxy doesn't follow it to a password.
    CHECK(wifi_known_set_proxy("Office", &proxy), "proxy on the open network");
    CHECK(wifi_known_join_proxy("Office", WIFI_KNOWN_AUTH_OPEN, &got) && got.port == 3128, "open join: its proxy");
    CHECK(!wifi_known_join_proxy("Office", WIFI_KNOWN_AUTH_PSK, &got), "secured join: none");
    remember("Office", "wifi1", -1);
    CHECK(load() == 1 && s_list.nets[0].proxy.type == NETWORK_PROXY_OFF, "saved secured: proxy dropped");
    // A network further down the list keeps its own when another changes.
    CHECK(wifi_known_set_proxy("Office", &proxy), "proxy again");
    remember("Home", "wifi2", 0);
    remember("Home", "", 0);
    CHECK(load() == 2 && s_list.nets[1].proxy.port == 3128, "Office's proxy untouched");
}

// A setup puts the saved networks back as they were when it doesn't commit.
static void test_put_back_restores_the_list(void) {
    fake_reset();
    remember("Home", "home-pass", 0);
    network_proxy_config_t proxy = {.type = NETWORK_PROXY_SOCKS5, .host = "proxy.example",
                                     .port = 1080, .username = "agent", .password = "secret"};
    CHECK(wifi_known_set_proxy("Home", &proxy), "proxy");
    remember("Office", "office-pass", 1);
    wifi_known_list_t *before = wifi_known_snapshot();
    CHECK(before && before->count == 2, "snapshot");
    remember("Home", "", 0);   // the same name, open: replaces the secured profile
    remember("Cafe", "", 0);
    expect_order((const char *[]){"Cafe", "Home", "Office"}, 3);
    CHECK(wifi_known_put_back(before), "put back");
    expect_order((const char *[]){"Office", "Home"}, 2);
    CHECK(!strcmp(s_list.nets[1].password, "home-pass") && s_list.nets[1].proxy.port == 1080
          && !strcmp(s_list.nets[1].proxy.password, "secret"), "the secured profile and its proxy are back");
    CHECK(s_list.nets[0].hidden, "flags too");
    CHECK(wifi_known_put_back(NULL), "nothing to put back");
    wifi_known_drop(wifi_known_snapshot());
}

// A power cut at any point while a secured network with a proxy is saved
// open never leaves the open network with that proxy (its username and
// password would go out over it).
static void test_power_cut_never_pairs_a_proxy_with_an_open_network(void) {
    network_proxy_config_t proxy = {.type = NETWORK_PROXY_HTTP, .host = "proxy.example",
                                     .port = 3128, .username = "agent", .password = "secret"};
    for (int cut = 0; cut < 16; cut++) {
        fake_reset();
        remember("Home", "home-pass", 0);
        remember("Office", "wifi1", 0);
        CHECK(wifi_known_set_proxy("Office", &proxy), "proxy");
        s_commit_budget = cut;
        (void)wifi_known_remember("Office", "", WIFI_KNOWN_AUTH_OPEN, -1);
        s_commit_budget = -1;   // power back: boot reads what reached the flash
        load();
        for (int i = 0; i < s_list.count; i++) {
            const wifi_known_net_t *n = &s_list.nets[i];
            CHECK(!(!strcmp(n->ssid, "Office") && !n->password[0] && n->proxy.type != NETWORK_PROXY_OFF),
                  "cut after %d writes: open Office kept the secured one's proxy", cut);
        }
    }
}

// Nor when a failed setup puts back an open network with a proxy of its own
// over the secured one setup saved with another: the secured one's proxy
// never ends up beside the open network.
static void test_power_cut_putting_back_never_pairs_the_wrong_proxy(void) {
    network_proxy_config_t own = {.type = NETWORK_PROXY_HTTP, .host = "own.example",
                                   .port = 8080, .username = "guest", .password = "guestpw"};
    network_proxy_config_t secured = {.type = NETWORK_PROXY_HTTP, .host = "proxy.example",
                                       .port = 3128, .username = "agent", .password = "secret"};
    for (int cut = 0; cut < 16; cut++) {
        fake_reset();
        remember("Home", "home-pass", 0);
        remember("Office", "", 0);
        CHECK(wifi_known_set_proxy("Office", &own), "own proxy");
        wifi_known_list_t *before = wifi_known_snapshot();
        CHECK(before != NULL, "copy");
        remember("Office", "wifi1", -1);
        CHECK(wifi_known_set_proxy("Office", &secured), "secured proxy");
        s_commit_budget = cut;
        (void)wifi_known_put_back(before);
        s_commit_budget = -1;
        load();
        for (int i = 0; i < s_list.count; i++) {
            const wifi_known_net_t *n = &s_list.nets[i];
            CHECK(!(!strcmp(n->ssid, "Office") && !n->password[0] && n->proxy.type != NETWORK_PROXY_OFF
                    && !strcmp(n->proxy.host, "proxy.example")),
                  "cut after %d writes: open Office got the secured one's proxy", cut);
        }
    }
}

// A proxy that can't be erased stops the save before the password changes:
// the secured network's proxy never stays beside an open one.
static void test_a_failed_proxy_erase_stops_the_password(void) {
    network_proxy_config_t proxy = {.type = NETWORK_PROXY_HTTP, .host = "proxy.example",
                                     .port = 3128, .username = "agent", .password = "secret"};
    fake_reset();
    remember("Office", "wifi1", 0);
    CHECK(wifi_known_set_proxy("Office", &proxy), "proxy");
    s_unerasable = "wifi_proxy";
    CHECK(!wifi_known_remember("Office", "", WIFI_KNOWN_AUTH_OPEN, -1), "the save fails");
    s_unerasable = NULL;
    load();
    CHECK(s_list.count == 1 && !strcmp(s_list.nets[0].password, "wifi1")
          && s_list.nets[0].proxy.type == NETWORK_PROXY_HTTP, "Office stays secured, with its proxy");

    // A first password that can't be read: the network isn't joined, and its
    // proxy, unread with it, fails closed for a secured join and is none of
    // an open one's.
    s_unreadable = "password";
    network_proxy_config_t out;
    CHECK(!joinable("Office"), "the network isn't joined");
    (void)wifi_known_join_proxy("Office", WIFI_KNOWN_AUTH_PSK, &out);
    CHECK(out.type == NETWORK_PROXY_INVALID, "a secured join: no proxy to go through");
    CHECK(!wifi_known_join_proxy("Office", WIFI_KNOWN_AUTH_OPEN, &out) && out.type == NETWORK_PROXY_OFF,
          "an open join: not its proxy");
    // Nor one whose kind can't be read: the kind is unknown, so no join uses
    // the network or its proxy.
    s_unreadable = "wifi_auth";
    CHECK(!joinable("Office"), "kind unread: not joined");
    CHECK(!wifi_known_join_proxy("Office", WIFI_KNOWN_AUTH_PSK, &out), "kind unread: no proxy");
    s_unreadable = NULL;
}

// A list that can't all be read is never saved over: the networks that
// couldn't be read would be lost.
static void test_a_list_partly_unreadable_is_left_alone(void) {
    fake_reset();
    remember("A", "pa", 0);
    remember("B", "pb", 0);
    s_unreadable = "wifi_others";
    CHECK(!wifi_known_remember("C", "pc", WIFI_KNOWN_AUTH_PSK, 0), "remembering over an unreadable list fails");
    network_proxy_config_t proxy = {.type = NETWORK_PROXY_SOCKS5, .host = "p.example", .port = 1080};
    CHECK(!wifi_known_set_proxy("B", &proxy), "and so does setting a proxy");
    CHECK(wifi_known_snapshot() == NULL, "no copy to put back later");
    s_unreadable = NULL;
    expect_order((const char *[]){"B", "A"}, 2);

    // A first network's password that can't be read isn't an open network's:
    // saved back, the secured network would become an open one.
    s_unreadable = "password";
    CHECK(wifi_known_snapshot() == NULL, "no copy with the password missing");
    CHECK(!wifi_known_remember("C", "pc", WIFI_KNOWN_AUTH_PSK, 0), "nor a save over it");
    s_unreadable = NULL;
    load();
    CHECK(s_list.count == 2 && !strcmp(s_list.nets[0].password, "pb"), "B keeps its password");

    // Nor one whose first network's name can't be read: it would drop it.
    s_unreadable = "ssid";
    CHECK(wifi_known_snapshot() == NULL, "no copy with the first network missing");
    CHECK(!wifi_known_remember("C", "pc", WIFI_KNOWN_AUTH_PSK, 0), "nor a save over it");
    s_unreadable = NULL;
    expect_order((const char *[]){"B", "A"}, 2);

    // Forgetting every network needs nothing read.
    s_unreadable = "wifi_others";
    CHECK(wifi_known_forget_all(), "forget all over an unreadable list");
    s_unreadable = NULL;
    load();
    CHECK(s_list.count == 0, "all forgotten");
}

// The kind a network was saved as comes back with it, for the first network
// and the rest; a password that doesn't fit the kind isn't saved.
static void test_kind_is_saved(void) {
    fake_reset();
    remember_as("Home", "home-pass", WIFI_KNOWN_AUTH_PSK, 0);
    remember_as("Lab", "lab-pass", WIFI_KNOWN_AUTH_SAE, 0);
    remember_as("Airport", "", WIFI_KNOWN_AUTH_OWE, 0);
    remember_as("Cafe", "", WIFI_KNOWN_AUTH_OPEN, 0);
    expect_order((const char *[]){"Cafe", "Airport", "Lab", "Home"}, 4);
    CHECK(s_list.nets[0].auth == WIFI_KNOWN_AUTH_OPEN && s_list.nets[1].auth == WIFI_KNOWN_AUTH_OWE
          && s_list.nets[2].auth == WIFI_KNOWN_AUTH_SAE && s_list.nets[3].auth == WIFI_KNOWN_AUTH_PSK,
          "each kind as saved");
    CHECK(fake_get("wifi_auth") && !strcmp(fake_get("wifi_auth"), "open:Cafe"), "the first network's kind, by name");
    CHECK(strstr(fake_get("wifi_others"), "\"a\":\"owe\"") != NULL, "the others' kinds");
    CHECK(!wifi_known_remember("Cafe", "x", WIFI_KNOWN_AUTH_OPEN, 0), "a password for an open network");
    CHECK(!wifi_known_remember("Airport", "x", WIFI_KNOWN_AUTH_OWE, 0), "a password for an OWE network");
    CHECK(!wifi_known_remember("Home", "", WIFI_KNOWN_AUTH_PSK, 0), "no password for a secured network");
    CHECK(!wifi_known_remember("Home", "pw", WIFI_KNOWN_AUTH_UNKNOWN, 0), "a kind nobody knows");
    CHECK(!wifi_known_remember("Home", "pw", WIFI_KNOWN_AUTH_UNSUPPORTED, 0), "a kind this firmware can't join");
    expect_order((const char *[]){"Cafe", "Airport", "Lab", "Home"}, 4);
    // Moving down the list, and back up, keeps each kind.
    remember_as("Home", "home-pass", WIFI_KNOWN_AUTH_PSK, -1);
    remember_as("Airport", "", WIFI_KNOWN_AUTH_OWE, -1);
    CHECK(joinable("Home") && joinable("Airport") && joinable("Cafe") && joinable("Lab"), "all joinable");
    load();
    CHECK(s_list.nets[0].auth == WIFI_KNOWN_AUTH_OWE && s_list.nets[1].auth == WIFI_KNOWN_AUTH_PSK
          && s_list.nets[2].auth == WIFI_KNOWN_AUTH_OPEN, "kinds follow their networks");

    // The others saved before the kind was kept: a password says secured,
    // an empty one open, none nothing. A password beside an open kind, or a
    // kind this firmware doesn't know (newer firmware's), isn't joined.
    fake_reset();
    fake_put("ssid", "A");
    fake_put("password", "pa");
    fake_put("wifi_others",
             "[{\"s\":\"Open\",\"p\":\"\"},{\"s\":\"Sec\",\"p\":\"x\"},{\"s\":\"Gone\"},"
             "{\"s\":\"Odd\",\"p\":\"x\",\"a\":\"open\"},{\"s\":\"Newer\",\"p\":\"x\",\"a\":\"eap\"}]");
    CHECK(joinable("A") && joinable("Open") && joinable("Sec"), "legacy kinds");
    CHECK(!joinable("Gone") && !joinable("Odd") && !joinable("Newer"), "no password, or a mismatch: not joined");
    // Saved again, a network of unknown kind keeps no password: it can't come
    // back as an open network.
    remember("B", "pb", 0);
    CHECK(load() == 7 && !joinable("Gone") && !joinable("Newer") && !joinable("Odd"), "still not joined");
    CHECK(strstr(fake_get("wifi_others"), "{\"s\":\"Gone\"}") != NULL, "saved with neither password nor kind");

    // The first network with no password (erased to make room for a reset)
    // moves down and back up without becoming an open network.
    fake_reset();
    fake_put("ssid", "Home");
    remember("Cafe", "", 0);
    expect_order((const char *[]){"Cafe", "Home"}, 2);
    CHECK(!joinable("Home"), "moved down: not joined");
    CHECK(wifi_known_forget("Cafe"), "forget the open one");
    expect_order((const char *[]){"Home"}, 1);
    CHECK(!joinable("Home") && !fake_get("password") && !fake_get("wifi_auth"),
          "first again: no password and no kind saved for it");
}

// A power cut anywhere in putting a network first never leaves a name
// joinable as another kind than its own (secured as open beside the open
// one's empty password, OWE as open, WPA3 as WPA2): only as its own kind, or
// not joinable at all.
static const struct { const char *ssid, *pass; wifi_known_auth_t auth; } s_kinds[] = {
    {"Cafe", "", WIFI_KNOWN_AUTH_OPEN},
    {"Airport", "", WIFI_KNOWN_AUTH_OWE},
    {"Home", "home-pass", WIFI_KNOWN_AUTH_PSK},
    {"Lab", "lab-pass", WIFI_KNOWN_AUTH_SAE},
};
#define KINDS ((int)(sizeof(s_kinds) / sizeof(s_kinds[0])))

static void test_power_cut_never_changes_a_kind(void) {
    for (int from = 0; from < KINDS; from++) {
        for (int to = 0; to < KINDS; to++) {
            if (from == to) continue;
            for (int saved = 0; saved < 2; saved++) {   // the new first network saved already, or new
                for (int cut = 0; cut < 24; cut++) {
                    fake_reset();
                    if (saved) remember_as(s_kinds[to].ssid, s_kinds[to].pass, s_kinds[to].auth, 0);
                    remember_as(s_kinds[from].ssid, s_kinds[from].pass, s_kinds[from].auth, 0);
                    s_commit_budget = cut;
                    (void)wifi_known_remember(s_kinds[to].ssid, s_kinds[to].pass, s_kinds[to].auth, -1);
                    s_commit_budget = -1;   // power back: boot reads what reached the flash
                    load();
                    // Neither network is lost: the one first before, and the
                    // one going first if it was saved already, stay joinable.
                    CHECK(joinable(s_kinds[from].ssid) && (!saved || joinable(s_kinds[to].ssid)),
                          "%s -> %s (saved %d), cut after %d writes: a network lost",
                          s_kinds[from].ssid, s_kinds[to].ssid, saved, cut);
                    for (int i = 0; i < s_list.count; i++) {
                        const wifi_known_net_t *n = &s_list.nets[i];
                        if (!wifi_known_auth_fits(n->auth, n->password)) continue;   // not joined
                        for (int k = 0; k < KINDS; k++) {
                            if (strcmp(n->ssid, s_kinds[k].ssid)) continue;
                            CHECK(n->auth == s_kinds[k].auth && !strcmp(n->password, s_kinds[k].pass),
                                  "%s -> %s (saved %d), cut after %d writes: %s joinable as kind %d",
                                  s_kinds[from].ssid, s_kinds[to].ssid, saved, cut, n->ssid, (int)n->auth);
                        }
                    }
                }
            }
        }
    }
}

// The first network's kind is saved with its name: one older firmware left
// for another name (it changed the first network, knowing nothing of the
// kind) is none, and the password says, as before kinds were saved.
static void test_kind_is_bound_to_its_name(void) {
    fake_reset();
    fake_put("ssid", "New");
    fake_put("password", "new-pass");
    fake_put("wifi_auth", "open:Old");
    CHECK(load() == 1 && s_list.nets[0].auth == WIFI_KNOWN_AUTH_PSK && joinable("New"), "a stale open kind: secured");
    fake_reset();
    fake_put("ssid", "New");
    fake_put("password", "");
    fake_put("wifi_auth", "sae:Old");
    CHECK(load() == 1 && s_list.nets[0].auth == WIFI_KNOWN_AUTH_OPEN && joinable("New"), "a stale WPA3 kind: open");
    // Its own name: the kind holds, a password that doesn't fit it or not.
    fake_reset();
    fake_put("ssid", "Lab");
    fake_put("password", "lab-pass");
    fake_put("wifi_auth", "sae:Lab");
    CHECK(load() == 1 && s_list.nets[0].auth == WIFI_KNOWN_AUTH_SAE, "its own kind");
    fake_put("wifi_auth", "owe:Lab");
    CHECK(load() == 1 && !joinable("Lab"), "a password beside OWE: not joined");
    // A value that isn't "<kind>:<name>", or a kind this firmware doesn't
    // know (a newer one's): unknown, not joined.
    fake_put("wifi_auth", "psk");
    CHECK(load() == 1 && !joinable("Lab"), "no name: unknown");
    fake_put("wifi_auth", "wpa4:Lab");
    CHECK(load() == 1 && !joinable("Lab"), "a newer kind: unknown");
    // Saved again, it's written with its name.
    remember_as("Lab", "lab-pass", WIFI_KNOWN_AUTH_SAE, -1);
    CHECK(!strcmp(fake_get("wifi_auth"), "sae:Lab") && joinable("Lab"), "rewritten with its name");
    // A name the value doesn't fit (as long as NVS allows) still reads.
    char ssid[WIFI_KNOWN_SSID_MAX + 1];
    memset(ssid, 'x', WIFI_KNOWN_SSID_MAX);
    ssid[WIFI_KNOWN_SSID_MAX] = '\0';
    remember_as(ssid, "pw-long-name", WIFI_KNOWN_AUTH_SAE, 0);
    CHECK(load() == 2 && s_list.nets[0].auth == WIFI_KNOWN_AUTH_SAE, "the longest name's kind");
}

// Whether a network is saved, and its kind, by name; and whether that could
// be told at all.
static wifi_known_auth_t looked_up(const char *ssid, bool *found) {
    wifi_known_auth_t auth;
    CHECK(wifi_known_lookup(ssid, found, &auth), "lookup of %s", ssid);
    return auth;
}

static void test_lookup(void) {
    bool found;
    fake_reset();
    CHECK(looked_up("Home", &found) == WIFI_KNOWN_AUTH_UNKNOWN && !found, "nothing saved");
    remember_as("Home", "home-pass", WIFI_KNOWN_AUTH_PSK, 0);
    remember_as("Lab", "lab-pass", WIFI_KNOWN_AUTH_SAE, 0);
    remember_as("Cafe", "", WIFI_KNOWN_AUTH_OPEN, 0);
    CHECK(looked_up("Home", &found) == WIFI_KNOWN_AUTH_PSK && found, "Home");
    CHECK(looked_up("Lab", &found) == WIFI_KNOWN_AUTH_SAE && found, "Lab");
    CHECK(looked_up("Cafe", &found) == WIFI_KNOWN_AUTH_OPEN && found, "Cafe");
    CHECK(looked_up("Gone", &found) == WIFI_KNOWN_AUTH_UNKNOWN && !found, "Gone");
    // The others unreadable: not that a name is absent, nor the first's kind
    // for sure (fail closed).
    s_unreadable = "wifi_others";
    wifi_known_auth_t auth;
    CHECK(!wifi_known_lookup("Gone", &found, &auth), "absence can't be told");
    CHECK(!wifi_known_lookup("Cafe", &found, &auth), "the first, with the list half read");
    // The first's kind unreadable: it can't say; one among the others can.
    s_unreadable = "wifi_auth";
    CHECK(!wifi_known_lookup("Cafe", &found, &auth), "the first's kind unread: can't tell");
    CHECK(wifi_known_lookup("Lab", &found, &auth) && found && auth == WIFI_KNOWN_AUTH_SAE, "another: known");
    s_unreadable = NULL;
}

// The first network's proxy that can't be read (no memory to parse it, say):
// not used, and the list isn't saved over, which would save the placeholder
// in its place.
static void test_unread_proxy_is_never_saved_over(void) {
    network_proxy_config_t proxy = {.type = NETWORK_PROXY_HTTP, .host = "proxy.example",
                                     .port = 3128, .username = "agent", .password = "secret"};
    fake_reset();
    remember("Office", "office-pass", 0);
    CHECK(wifi_known_set_proxy("Office", &proxy), "proxy");
    char *saved = strdup(fake_get("wifi_proxy"));
    s_unreadable = "wifi_proxy";
    CHECK(wifi_known_snapshot() == NULL, "no copy without it");
    CHECK(!wifi_known_remember("Home", "home-pass", WIFI_KNOWN_AUTH_PSK, 0), "no save over it");
    s_unreadable = NULL;
    CHECK(!strcmp(fake_get("wifi_proxy"), saved), "the proxy stays");
    free(saved);
}

// One allocation failing while a network is added (in reading the list, or
// in building what's saved) never drops the other saved networks: a list that
// didn't parse is never saved over, and nothing is written until all of it is
// built.
static int s_allocs_left = -1;   // cJSON allocations before one fails (-1: none fails)
static void *flaky_malloc(size_t n) {
    if (s_allocs_left == 0) {
        s_allocs_left = -1;
        return NULL;
    }
    if (s_allocs_left > 0) s_allocs_left--;
    return malloc(n);
}

static void test_one_failed_allocation_drops_no_network(void) {
    network_proxy_config_t proxy = {.type = NETWORK_PROXY_HTTP, .host = "proxy.example",
                                     .port = 3128, .username = "agent", .password = "secret"};
    cJSON_Hooks hooks = {flaky_malloc, free};
    for (int nth = 0; nth < 60; nth++) {
        fake_reset();
        remember("alpha", "one", 0);
        remember("bravo", "two", 0);
        CHECK(wifi_known_set_proxy("bravo", &proxy), "proxy");
        remember("charlie", "three", 0);
        CHECK(wifi_known_set_proxy("charlie", &proxy), "the first network's proxy");
        cJSON_InitHooks(&hooks);
        s_allocs_left = nth;
        bool saved = wifi_known_remember("delta", "four", WIFI_KNOWN_AUTH_PSK, 0);
        s_allocs_left = -1;
        cJSON_InitHooks(NULL);
        load();
        const char *kept[] = {"alpha", "bravo", "charlie"};
        for (int k = 0; k < 3; k++) {
            CHECK(joinable(kept[k]), "allocation %d failing (saved=%d): %s lost", nth, saved, kept[k]);
        }
        CHECK(!saved || joinable("delta"), "allocation %d failing: saved without delta", nth);
        CHECK(wifi_known_get_proxy("bravo", &proxy) && proxy.port == 3128, "allocation %d failing: proxy lost", nth);
        CHECK(wifi_known_get_proxy("charlie", &proxy) && proxy.port == 3128,
              "allocation %d failing: the first network's proxy lost", nth);
        proxy = (network_proxy_config_t){.type = NETWORK_PROXY_HTTP, .host = "proxy.example",
                                         .port = 3128, .username = "agent", .password = "secret"};
    }
}

// Putting the saved networks back needs nothing read: a list the setup left
// unreadable still gets them back.
static void test_put_back_needs_nothing_read(void) {
    fake_reset();
    remember("Home", "home-pass", 0);
    remember("Office", "office-pass", 0);
    wifi_known_list_t *before = wifi_known_snapshot();
    CHECK(before, "snapshot");
    remember("Cafe", "", 0);
    s_unreadable = "wifi_others";
    CHECK(wifi_known_put_back(before), "put back over a list that can't be read");
    s_unreadable = NULL;
    expect_order((const char *[]){"Office", "Home"}, 2);
    CHECK(joinable("Office") && joinable("Home"), "both joinable");
}

static bool trial_name(char *name) {
    return wifi_known_trial_ssid(name, WIFI_KNOWN_SSID_MAX + 1);
}

// The networks Home (secured, its proxy), Lab (WPA3, hidden), then a setup
// saving Cafe (open) first, on trial.
static void start_trial(void) {
    network_proxy_config_t proxy = {.type = NETWORK_PROXY_SOCKS5, .host = "proxy.example",
                                     .port = 1080, .username = "agent", .password = "secret"};
    fake_reset();
    remember("Home", "home-pass", 0);
    CHECK(wifi_known_set_proxy("Home", &proxy), "proxy");
    remember_as("Lab", "lab-pass", WIFI_KNOWN_AUTH_SAE, 1);
    wifi_known_list_t *before = wifi_known_snapshot();
    CHECK(before, "snapshot");
    remember("Cafe", "", 0);   // the setup's own save
    CHECK(wifi_known_trial_begin(before, "Cafe"), "trial begins");
    wifi_known_drop(before);
}

static void expect_networks_from_before(const char *what) {
    load();
    CHECK(s_list.count == 2 && !strcmp(s_list.nets[0].ssid, "Lab") && !strcmp(s_list.nets[1].ssid, "Home"),
          "%s: not the networks from before (%d)", what, s_list.count);
    CHECK(s_list.nets[0].auth == WIFI_KNOWN_AUTH_SAE && s_list.nets[0].hidden
          && !strcmp(s_list.nets[0].password, "lab-pass"), "%s: Lab as it was", what);
    CHECK(s_list.nets[1].auth == WIFI_KNOWN_AUTH_PSK && !strcmp(s_list.nets[1].password, "home-pass")
          && s_list.nets[1].proxy.port == 1080 && !strcmp(s_list.nets[1].proxy.password, "secret"),
          "%s: Home as it was, its proxy too", what);
}

// A setup finishing the last owner's unpair (app.c setup_unpair_keeping_network()): every network but the one it
// joined goes, with the trial that would bring them back; its own stays as saved. Nothing changes when it isn't saved
// or the list can't all be read.
static void test_keep_only(void) {
    char name[WIFI_KNOWN_SSID_MAX + 1];
    network_proxy_config_t theirs = {.type = NETWORK_PROXY_SOCKS5, .host = "proxy.example", .port = 1080};
    network_proxy_config_t own = {.type = NETWORK_PROXY_HTTP, .host = "own.example", .port = 3128};
    fake_reset();
    remember("Home", "home-pass", 0);
    CHECK(wifi_known_set_proxy("Home", &theirs), "their proxy");
    remember_as("Lab", "lab-pass", WIFI_KNOWN_AUTH_SAE, 1);
    wifi_known_list_t *before = wifi_known_snapshot();
    CHECK(before, "snapshot");
    remember("Office", "office-pass", 1);   // the setup's own save, on trial
    CHECK(wifi_known_set_proxy("Office", &own), "the setup's proxy");
    CHECK(wifi_known_trial_begin(before, "Office"), "trial begins");
    wifi_known_drop(before);
    fake_put("wifi_channel", "11");

    CHECK(!wifi_known_keep_only("Nope"), "a network not saved: nothing kept alone");
    expect_order((const char *[]){"Office", "Lab", "Home"}, 3);
    CHECK(trial_name(name), "and the trial stays");
    s_unreadable = "wifi_others";
    CHECK(!wifi_known_keep_only("Office"), "a list partly unreadable is left alone");
    s_unreadable = NULL;
    expect_order((const char *[]){"Office", "Lab", "Home"}, 3);

    CHECK(wifi_known_keep_only("Office"), "keep only Office");
    expect_order((const char *[]){"Office"}, 1);
    CHECK(!strcmp(s_list.nets[0].password, "office-pass") && s_list.nets[0].auth == WIFI_KNOWN_AUTH_PSK
          && s_list.nets[0].hidden && s_list.nets[0].proxy.port == 3128
          && !strcmp(s_list.nets[0].proxy.host, "own.example"), "Office as it was saved, its proxy too");
    CHECK(fake_get("wifi_channel") && !strcmp(fake_get("wifi_channel"), "11"), "its channel stays with it");
    CHECK(!fake_get("wifi_others"), "no other network left");
    CHECK(!trial_name(name) && !fake_get("wifi_trial") && !fake_get("wifi_trial_f") && !fake_get("wifi_trial_o"),
          "the trial and its copies of theirs are gone");
    CHECK(wifi_known_trial_revert() && joinable("Office") && !joinable("Home") && !joinable("Lab"),
          "a revert brings none of theirs back");

    // Wherever it is in the list.
    fake_reset();
    remember("Home", "home-pass", 0);
    remember("Lab", "lab-pass", 0);
    remember("Cafe", "", 0);
    CHECK(wifi_known_keep_only("Lab"), "keep only Lab");
    expect_order((const char *[]){"Lab"}, 1);
    CHECK(!strcmp(s_list.nets[0].password, "lab-pass"), "Lab keeps its password");
}

static void test_trial(void) {
    char name[WIFI_KNOWN_SSID_MAX + 1];
    // Nothing saved before: nothing to go back to, so no trial, and the
    // network stays.
    fake_reset();
    wifi_known_list_t *before = wifi_known_snapshot();
    remember("Cafe", "", 0);
    CHECK(wifi_known_trial_begin(before, "Cafe"), "no trial is no failure");
    wifi_known_drop(before);
    CHECK(!trial_name(name) && !fake_get("wifi_trial_f") && !fake_get("wifi_trial_o"), "no trial");
    CHECK(wifi_known_trial_revert() && joinable("Cafe"), "nothing to revert");

    // Reverted: the networks from before, as they were, and the trial ends.
    start_trial();
    CHECK(trial_name(name) && !strcmp(name, "Cafe"), "Cafe on trial");
    CHECK(joinable("Cafe"), "Cafe saved meanwhile");
    CHECK(wifi_known_trial_revert(), "revert");
    expect_networks_from_before("reverted");
    CHECK(!trial_name(name) && !fake_get("wifi_trial") && !fake_get("wifi_trial_f") && !fake_get("wifi_trial_o"),
          "the trial and its copies are gone");

    // Kept: the networks stay as they are.
    start_trial();
    CHECK(wifi_known_trial_end(), "keep");
    expect_order((const char *[]){"Cafe", "Lab", "Home"}, 3);
    CHECK(!fake_get("wifi_trial_f") && !fake_get("wifi_trial_o"), "copies gone");

    // A setup that changed a saved network's password: the old one comes back.
    fake_reset();
    remember("Home", "old-pass", 0);
    before = wifi_known_snapshot();
    remember("Home", "new-pass", -1);
    CHECK(wifi_known_trial_begin(before, "Home"), "trial");
    wifi_known_drop(before);
    CHECK(wifi_known_trial_revert(), "revert");
    expect_order((const char *[]){"Home"}, 1);
    CHECK(!strcmp(s_list.nets[0].password, "old-pass"), "the old password is back");

    // Saves within a trial (a join moving a network first, a setup's own
    // network and proxy) leave it running, and a revert undoes them;
    // forgetting a network ends it, so a revert never brings that one back.
    start_trial();
    remember_as("Lab", "lab-pass", WIFI_KNOWN_AUTH_SAE, -1);   // the keeper joined Lab
    CHECK(trial_name(name), "a join's move: still on trial");
    CHECK(wifi_known_trial_revert(), "revert");
    expect_networks_from_before("reverted after a move");
    start_trial();
    remember("Phone", "phone-pass", 0);
    network_proxy_config_t off = {0};
    CHECK(wifi_known_set_proxy("Home", &off), "a proxy changed");
    CHECK(trial_name(name), "saves: still on trial");
    CHECK(wifi_known_trial_revert(), "revert");
    expect_networks_from_before("reverted after saves");
    start_trial();
    CHECK(wifi_known_forget("Lab") && !trial_name(name), "a network forgotten: the trial ends");
    CHECK(wifi_known_trial_revert(), "nothing to revert");
    expect_order((const char *[]){"Cafe", "Home"}, 2);

    // A second setup while a trial runs: the trial keeps its copy (the
    // networks from before the first setup Muse hasn't answered since) and
    // takes the new network's name; reverted, both setups' networks go.
    start_trial();
    wifi_known_list_t *mid = wifi_known_snapshot();
    CHECK(mid && wifi_known_trial_begin(mid, "Office"), "a second trial");
    remember("Office", "office-pass", 0);
    CHECK(trial_name(name) && !strcmp(name, "Office"), "on trial: the newest network");
    // That setup failing: its networks back, and the first trial its name.
    CHECK(wifi_known_put_back(mid), "put back");
    CHECK(wifi_known_trial_rename("Cafe") && trial_name(name) && !strcmp(name, "Cafe"), "the first trial back");
    expect_order((const char *[]){"Cafe", "Lab", "Home"}, 3);
    CHECK(wifi_known_trial_revert(), "revert");
    expect_networks_from_before("reverted after a failed second setup");
    start_trial();
    mid = wifi_known_snapshot();
    CHECK(mid && wifi_known_trial_begin(mid, "Office"), "a second trial");
    wifi_known_drop(mid);
    remember("Office", "office-pass", 0);
    CHECK(wifi_known_trial_revert(), "revert");
    expect_networks_from_before("reverted after a second setup");
    // Renaming with no trial running starts none.
    fake_reset();
    CHECK(wifi_known_trial_rename("Cafe") && !trial_name(name) && !fake_get("wifi_trial"), "no trial: none");
    // A name left without its copies (a cut erasing them) is no trial, and a
    // new one starts whole.
    fake_reset();
    remember("Home", "home-pass", 0);
    fake_put("wifi_trial", "Stale");
    CHECK(!trial_name(name), "a name alone: no trial");
    mid = wifi_known_snapshot();
    CHECK(mid && wifi_known_trial_begin(mid, "Cafe") && trial_name(name) && !strcmp(name, "Cafe")
          && fake_get("wifi_trial_f"), "a new trial, whole");
    wifi_known_drop(mid);
    start_trial();
    CHECK(wifi_known_forget_all() && !trial_name(name) && !fake_get("wifi_trial_f") && !fake_get("wifi_trial_o"),
          "every network forgotten: the trial and its copies too");

    // The networks from before come back whatever the list now holds, even
    // one that can't be read.
    start_trial();
    s_unreadable = "wifi_others";
    CHECK(wifi_known_trial_revert(), "revert over a list that can't be read");
    s_unreadable = NULL;
    expect_networks_from_before("reverted over an unreadable list");

    // Copies that can't be read: nothing changes, and the trial stays for
    // another try.
    start_trial();
    s_unreadable = "wifi_trial_f";
    CHECK(!wifi_known_trial_revert() && trial_name(name), "copies unreadable: the trial stays");
    s_unreadable = "wifi_trial_o";
    CHECK(!wifi_known_trial_revert() && trial_name(name), "copies unreadable: the trial stays");
    s_unreadable = NULL;
    expect_order((const char *[]){"Cafe", "Lab", "Home"}, 3);
    CHECK(wifi_known_trial_revert(), "readable again");
    expect_networks_from_before("reverted on the second try");

    // A power cut anywhere while beginning a trial or putting the networks
    // back: tried again, they're back; and no secured name ever reads as an
    // open network meanwhile.
    for (int cut = 0; cut < 32; cut++) {
        start_trial();
        s_commit_budget = cut;
        (void)wifi_known_trial_revert();
        s_commit_budget = -1;
        load();
        // Without trying again (boot doesn't), the networks from before are
        // all there to join.
        CHECK(joinable("Lab") && joinable("Home"), "cut after %d writes: a network from before lost", cut);
        for (int i = 0; i < s_list.count; i++) {
            const wifi_known_net_t *n = &s_list.nets[i];
            CHECK(strcmp(n->ssid, "Cafe") == 0 || !(wifi_known_auth_fits(n->auth, n->password) && !n->password[0]),
                  "cut after %d writes: %s reads as open", cut, n->ssid);
        }
        CHECK(wifi_known_trial_revert(), "cut after %d writes: tried again", cut);
        expect_networks_from_before("reverted after a power cut");
    }

    // The longest list there is fits the copies.
    fake_reset();
    char ssid[WIFI_KNOWN_SSID_MAX + 1], pass[WIFI_KNOWN_PASS_MAX + 1];
    for (int i = 0; i < WIFI_KNOWN_MAX; i++) {
        memset(ssid, 'a' + i, WIFI_KNOWN_SSID_MAX);
        ssid[WIFI_KNOWN_SSID_MAX] = '\0';
        memset(pass, '"', WIFI_KNOWN_PASS_MAX);
        pass[WIFI_KNOWN_PASS_MAX] = '\0';
        remember(ssid, pass, i % 2);
    }
    before = wifi_known_snapshot();
    remember("Cafe", "", 0);
    CHECK(wifi_known_trial_begin(before, "Cafe"), "a full list's copies");
    wifi_known_drop(before);
    CHECK(wifi_known_trial_revert() && load() == WIFI_KNOWN_MAX, "all of them back");

    // Forgetting Wi-Fi in a reset forgets the copies (they hold passwords).
    start_trial();
    CHECK(config_clear_setup(), "full reset");
    CHECK(!fake_get("wifi_trial") && !fake_get("wifi_trial_f") && !fake_get("wifi_trial_o") && !fake_get("wifi_auth"),
          "the trial's copies and the kind are forgotten with the networks");
    CHECK(config_resume_owner_reset(), "reboot after the reset");
}

// Whether a network is hidden isn't known for one firmware before the list
// set up (no "wifi_hidden"), or a setup saves so: it stays unknown, wherever
// it moves, until a join says (wifi_known.h).
static void test_hidden_unknown(void) {
    fake_reset();
    fake_put("ssid", "Old");
    fake_put("password", "old-pass");
    CHECK(load() == 1 && s_list.nets[0].hidden_unknown && !s_list.nets[0].hidden, "set up before it was stored");
    remember("Old", "old-pass", -1);   // a join that doesn't say
    CHECK(load() == 1 && s_list.nets[0].hidden_unknown && !fake_get("wifi_hidden"), "a join's save keeps it unknown");
    remember("New", "new-pass", 0);
    CHECK(load() == 2 && !s_list.nets[0].hidden_unknown && s_list.nets[1].hidden_unknown,
          "unknown among the others too");
    remember("Old", "old-pass", -1);
    CHECK(load() == 2 && s_list.nets[0].hidden_unknown && !fake_get("wifi_hidden"), "and back first");
    remember("Old", "old-pass", 0);    // a scan showed it
    CHECK(load() == 2 && !s_list.nets[0].hidden_unknown && !s_list.nets[0].hidden
          && fake_get("wifi_hidden") && !strcmp(fake_get("wifi_hidden"), "0"), "known not hidden once seen");
    remember("Setup", "setup-pass", WIFI_KNOWN_HIDDEN_UNKNOWN);
    CHECK(load() == 3 && s_list.nets[0].hidden_unknown && !s_list.nets[0].hidden && !fake_get("wifi_hidden"),
          "a setup no scan showed it to: unknown");
    remember("Setup", "setup-pass", 1);
    CHECK(load() == 3 && s_list.nets[0].hidden && !s_list.nets[0].hidden_unknown, "said hidden: hidden");
}

// A power cut while the first network is saved again as WPA3, its password
// unchanged (a WPA2 network a join heard as WPA3 alone: app.c joined_kind()),
// never leaves it without that password: it stays joinable, as WPA2 or WPA3.
static void test_power_cut_relabelling_a_network_keeps_its_password(void) {
    for (int cut = 0; cut < 24; cut++) {
        fake_reset();
        remember_as("Home", "home-pass", WIFI_KNOWN_AUTH_PSK, 0);
        remember_as("Cafe", "", WIFI_KNOWN_AUTH_OPEN, 0);
        remember_as("Home", "home-pass", WIFI_KNOWN_AUTH_PSK, 0);   // first again, Cafe among the others
        s_commit_budget = cut;
        (void)wifi_known_remember("Home", "home-pass", WIFI_KNOWN_AUTH_SAE, 0);
        s_commit_budget = -1;   // power back: boot reads what reached the flash
        CHECK(load() == 2 && !strcmp(s_list.nets[0].ssid, "Home") && !strcmp(s_list.nets[0].password, "home-pass")
                  && (s_list.nets[0].auth == WIFI_KNOWN_AUTH_PSK || s_list.nets[0].auth == WIFI_KNOWN_AUTH_SAE),
              "relabelled as WPA3, cut after %d writes: Home lost its password or kind", cut);
        CHECK(joinable("Cafe"), "relabelled as WPA3, cut after %d writes: Cafe lost", cut);
    }
    fake_reset();
    remember_as("Home", "home-pass", WIFI_KNOWN_AUTH_PSK, 0);
    remember_as("Home", "home-pass", WIFI_KNOWN_AUTH_SAE, 0);
    CHECK(load() == 1 && s_list.nets[0].auth == WIFI_KNOWN_AUTH_SAE && !strcmp(s_list.nets[0].password, "home-pass"),
          "relabelled as WPA3: not saved as WPA3");

    // A password that can't be read matches nothing: putting back a WPA2
    // record whose password was never written (a save cut short) over the
    // WPA3 one keeps the ordered erase, so a cut never leaves the WPA3
    // password saved as WPA2.
    for (int cut = 0; cut < 24; cut++) {
        fake_reset();
        fake_put("ssid", "Home");
        fake_put("wifi_auth", "psk:Home");
        wifi_known_list_t *before = wifi_known_snapshot();
        CHECK(before && before->count == 1, "a copy of the WPA2 record without its password");
        remember_as("Home", "home-pass", WIFI_KNOWN_AUTH_SAE, 0);
        s_unreadable = "password";
        s_commit_budget = cut;
        (void)wifi_known_put_back(before);
        s_commit_budget = -1;
        s_unreadable = NULL;
        load();
        CHECK(!(s_list.count && !strcmp(s_list.nets[0].ssid, "Home") && s_list.nets[0].auth == WIFI_KNOWN_AUTH_PSK
                && !strcmp(s_list.nets[0].password, "home-pass")),
              "put back over an unreadable password, cut after %d writes: the WPA3 password saved as WPA2", cut);
    }
}

// A power cut while a hidden network becomes first never leaves it saved as
// not hidden (it would never be asked for by name again): wherever it is, it
// reads hidden, or as not known.
static void test_power_cut_never_makes_a_hidden_network_visible(void) {
    for (int cut = 0; cut < 16; cut++) {
        fake_reset();
        remember("Hid", "hid-pass", 1);
        remember("Seen", "seen-pass", 0);   // first, saved not hidden ("0")
        s_commit_budget = cut;
        (void)wifi_known_remember("Hid", "hid-pass", WIFI_KNOWN_AUTH_PSK, -1);   // a join moves it first
        s_commit_budget = -1;
        load();
        for (int i = 0; i < s_list.count; i++) {
            if (strcmp(s_list.nets[i].ssid, "Hid")) continue;
            CHECK(s_list.nets[i].hidden || s_list.nets[i].hidden_unknown,
                  "cut after %d writes: the hidden network reads as not hidden", cut);
        }
    }
}

// A revert owed outlasts everything but its own doing, a person's edit or a
// forget; joins of the network on trial add up until another takes its name.
static void test_trial_owed_and_joins(void) {
    char name[WIFI_KNOWN_SSID_MAX + 1];
    fake_reset();
    CHECK(!wifi_known_trial_owe_revert() && !wifi_known_trial_revert_owed(), "no trial: nothing owed");
    CHECK(wifi_known_trial_joins(1) == 0 && !fake_get("wifi_trial_n"), "no trial: no joins");
    start_trial();
    CHECK(!wifi_known_trial_revert_owed(), "a trial owes nothing of itself");
    CHECK(wifi_known_trial_joins(0) == 0 && wifi_known_trial_joins(1) == 1 && wifi_known_trial_joins(2) == 3,
          "joins add up");
    // Counted to the trial of that name alone: a setup renaming it in between gets none.
    CHECK(wifi_known_trial_count_joins("Cafe", 2) == 5 && wifi_known_trial_joins(0) == 5, "its own joins counted");
    CHECK(wifi_known_trial_count_joins("Lab", 4) == -1 && wifi_known_trial_joins(0) == 5, "another network's: none");
    CHECK(wifi_known_trial_count_joins("Cafe", 0) == 5, "none added: the count");
    // A count that can't be read is never written over (from 0): not stored.
    s_unreadable = "wifi_trial_n";
    CHECK(wifi_known_trial_count_joins("Cafe", 1) == WIFI_KNOWN_TRIAL_UNSTORED, "unreadable count: not stored");
    s_unreadable = NULL;
    CHECK(wifi_known_trial_joins(0) == 5, "unreadable count: kept as it was");
    // The trial's name that can't be read: it may be the one, so not stored (counted again next time).
    s_unreadable = "wifi_trial";
    CHECK(wifi_known_trial_count_joins("Cafe", 1) == WIFI_KNOWN_TRIAL_UNSTORED, "unreadable name: not stored");
    s_unreadable = NULL;
    CHECK(wifi_known_trial_joins(0) == 5, "unreadable name: count kept");
    CHECK(wifi_known_trial_owe_revert() && wifi_known_trial_revert_owed(), "owed");
    CHECK(wifi_known_trial_rename("Cafe2") && wifi_known_trial_revert_owed() && wifi_known_trial_joins(0) == 0,
          "another name: still owed, joins start over");
    CHECK(wifi_known_trial_rename("Cafe"), "named back");
    // Not done (its copy can't be read now): still owed.
    s_unreadable = "wifi_trial_f";
    CHECK(!wifi_known_trial_revert(), "the revert doesn't hold");
    s_unreadable = NULL;
    CHECK(wifi_known_trial_revert_owed() && trial_name(name), "still owed");
    CHECK(wifi_known_trial_revert() && !wifi_known_trial_revert_owed() && !trial_name(name)
          && !fake_get("wifi_trial_r") && !fake_get("wifi_trial_n"), "done: nothing owed");
    expect_order((const char *[]){"Lab", "Home"}, 2);
    // A trial whose name can't be read now isn't over: not taken as reverted.
    start_trial();
    s_unreadable = "wifi_trial";
    CHECK(!wifi_known_trial_revert(), "a trial whose name can't be read: not put back");
    s_unreadable = NULL;
    CHECK(trial_name(name), "still on trial");
    start_trial();
    CHECK(wifi_known_trial_owe_revert() && wifi_known_trial_end() && !wifi_known_trial_revert_owed(),
          "an edit ends it");
    start_trial();
    CHECK(wifi_known_trial_owe_revert() && wifi_known_forget("Home") && !wifi_known_trial_revert_owed(),
          "a forget ends it");
    start_trial();
    CHECK(wifi_known_trial_owe_revert() && wifi_known_trial_joins(1) == 1, "owed, joined");
    CHECK(config_clear_setup() && !fake_get("wifi_trial_r") && !fake_get("wifi_trial_n"), "a reset forgets both");
    CHECK(config_resume_owner_reset(), "reboot after the reset");
}

int main(void) {
    wifi_known_init();
    test_power_cut_never_pairs_a_proxy_with_an_open_network();
    test_power_cut_putting_back_never_pairs_the_wrong_proxy();
    test_a_failed_proxy_erase_stops_the_password();
    test_a_list_partly_unreadable_is_left_alone();
    test_put_back_restores_the_list();
    test_proxy_follows_its_network();
    test_proxy_stays_with_its_auth();
    test_empty_and_round_trip();
    test_legacy_single_network();
    test_remember_reorders_and_caps();
    test_forget();
    test_hidden_flag();
    test_channel_follows_first_network();
    test_bad_list_is_never_saved_over();
    test_clear_setup_forgets_networks();
    test_kind_is_saved();
    test_power_cut_never_changes_a_kind();
    test_kind_is_bound_to_its_name();
    test_lookup();
    test_unread_proxy_is_never_saved_over();
    test_one_failed_allocation_drops_no_network();
    test_put_back_needs_nothing_read();
    test_trial();
    test_keep_only();
    test_hidden_unknown();
    test_power_cut_never_makes_a_hidden_network_visible();
    test_power_cut_relabelling_a_network_keeps_its_password();
    test_trial_owed_and_joins();
    puts("wifi_known: ok");
    return 0;
}
