# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Setup-time OTA rounds and the first boot of the image they install.

A `provision_v2` that carries an OTA URL is the first of two rounds: the phone
pairs again on the new image, with a device key when it has one. If the first
round left its tokens behind, the new image's boot would promote Wi-Fi plus
tokens to a finished setup, refuse BLE pairing, and run keyless for good.

Runs app.c's real on_provision() (with the helpers it owns) against recording
fakes, and setup_boot.h's boot decision over every input combination.
"""

from __future__ import annotations

import itertools
import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / "main" / "app.c"


# What on_provision() needs of app.c besides itself.
FUNCTIONS = (
    "static esp_err_t running_image_rollback_pending(",
    "static bool commit_pending_image_on_this_stack(",
    "static bool commit_pending_image(",
    "static bool store_device_key_binding(",
    "static bool save_setup_endpoints(",
    "static bool save_setup_vm(",
    "static bool save_setup_wifi(",
    "static void commit_setup_wifi(",
    "static void give_back_trial(",
    "static wifi_known_auth_t owe_kept(",
    "static wifi_known_auth_t joined_kind(",
    "static bool put_back_setup_wifi(",
    "static bool start_wifi_join_ota_if_requested(",
    "static void ble_ota_status(const ota_event_t *ev, void *user) {",
    "static void on_provision(",
)


def function_source(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for end in range(brace, len(source)):
        if source[end] == "{":
            depth += 1
        elif source[end] == "}":
            depth -= 1
            if depth == 0:
                return source[start:end + 1]
    raise AssertionError(f"Unclosed function: {signature}")


# The fakes on_provision() runs against (test_link_open_wifi_setup.py uses them too).
FAKES = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "device_key.h"
#include "led_status.h"
#include "network_proxy.h"
#include "ota.h"
#include "wifi_known.h"

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
typedef uint32_t TickType_t;
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define pdPASS 1
// Type-check log arguments without printing them.
#define ESP_LOGI(tag, ...) ((void)(tag), (void)sizeof(printf(__VA_ARGS__)))
#define ESP_LOGW ESP_LOGI
#define ESP_LOGE ESP_LOGI
#define WIFI_CONNECT_TIMEOUT_MS 60000
static const char *TAG = "test";

// ---- What happened, in order --------------------------------------------------

static char g_events[64][48];
static int g_n;
static void ev(const char *e) {
    assert(g_n < 64);
    snprintf(g_events[g_n++], sizeof(g_events[0]), "%s", e);
}
static int find(const char *e) {
    for (int i = 0; i < g_n; i++) if (strcmp(g_events[i], e) == 0) return i;
    return -1;
}
static bool has(const char *e) { return find(e) >= 0; }

// ---- Fakes ----------------------------------------------------------------------

static bool g_ota_enabled = true;
static bool g_attestation_supported = true;
static bool g_commit_ok = true;
static bool g_tokens_ok = true;
static bool g_endpoints_ok = true;
static bool g_complete_ok = true;
static __attribute__((unused)) bool g_vm_ok = true;   /* (no VM check in a pair-then-restart build) */
static bool g_remember_ok = true;
static wifi_known_auth_t g_network_auth = WIFI_KNOWN_AUTH_OPEN;   /* what a scan says of the network */
static const char *g_last_join_failure = "";   /* what an earlier join left (wifi_mgr_last_join_failure) */
static bool g_trial_ok = true;
static __attribute__((unused)) bool g_answered;   /* Muse's API answered during the VM check */
static __attribute__((unused)) bool g_asks = true;   /* the VM check asked the API at all */
static atomic_bool s_ota_pending_verify;
static atomic_bool s_link_wifi_left;
static char g_status[48];

static bool provision_gate_take(void) { ev("gate"); return true; }
static void operation_gate_give(void) { ev("ungate"); }
static bool link_pairing_provisioning_session_valid(uint32_t g) { return g != 0; }
static bool link_pairing_extend_provisioning_deadline(uint32_t g) { return g != 0; }
static bool require_provisioning_pairing_session(uint32_t g) { return g != 0; }
static bool link_pairing_session_is_current(uint32_t g) { return g != 0; }
static void setup_stage_set(const char *s) { (void)s; }
static atomic_bool s_setup_credentials_on_trial;
static bool ble_server_send_pairing_status(const char *s, uint32_t g) {
    (void)g;
    snprintf(g_status, sizeof(g_status), "%s", s);
    char e[48];
    snprintf(e, sizeof(e), "status:%s", s);
    ev(e);
    return true;
}
static void setup_window_lock_take(void) {}
static void setup_window_lock_give(void) {}
/* The session a failed Wi-Fi join kept for a retry (app.c, run by test_link_pairing_handshake). */
static uint32_t s_retry_session;
static void ui_set_status(const char *s) { (void)s; }
static void ui_set_wifi(const char *s) { (void)s; }
void led_status_set_state(led_state_t s) { (void)s; }
static bool g_join_ok = true;
static wifi_known_auth_t g_join_kind;
static bool wifi_mgr_connect(const char *ssid, const char *pw, wifi_known_auth_t auth, int timeout) {
    (void)ssid; (void)pw; (void)timeout; ev("wifi_connect");
    g_join_kind = auth;
    if (!g_join_ok) g_last_join_failure = "wrong_password";
    return g_join_ok;
}
static const char *wifi_mgr_last_join_failure(void) { return g_last_join_failure; }
static bool g_connected = true;   /* Wi-Fi up after the join */
static bool g_set_up;             /* a set-up gadget set up again: its old setup stays on failure */
static bool wifi_mgr_is_connected(void) { return g_connected; }
static __attribute__((unused)) void wifi_mgr_disconnect(void) { ev("wifi_disconnect"); }
/* config_store.h's reading of the marker (config_setup_t): this harness's, or unknown while held or marker_unknown. */
typedef enum { CONFIG_SETUP_UNSET, CONFIG_SETUP_DONE, CONFIG_SETUP_UNKNOWN } config_setup_t;
static bool setup_held, marker_unknown;
__attribute__((unused)) static config_setup_t config_setup_state(void) {
    return setup_held || marker_unknown ? CONFIG_SETUP_UNKNOWN : (g_set_up) ? CONFIG_SETUP_DONE : CONFIG_SETUP_UNSET;
}
__attribute__((unused)) static bool config_setup_complete(void) { return config_setup_state() == CONFIG_SETUP_DONE; }
__attribute__((unused)) static bool config_setup_unset(void) { return config_setup_state() == CONFIG_SETUP_UNSET; }
__attribute__((unused)) static bool config_setup_held(void) { return setup_held; }
__attribute__((unused)) static void config_hold_setup(void) { setup_held = true; }
/* app.c's: a setup's network out on trial (save_setup_wifi() to done:). */
static __attribute__((unused)) bool s_setup_wifi_out, s_setup_wifi_owed_before, s_setup_wifi_owed_now;
static void setup_fail_for_session(const char *stage, const char *status, const char *reason, uint32_t g) {
    (void)g;
    char e[48];
    /* A re-setup's failure owes its network's revert before its journal is rolled back (app.c). */
    if (g_set_up && s_setup_wifi_out) { ev("owe"); s_setup_wifi_owed_now = true; }
    snprintf(e, sizeof(e), "fail:%s:%s", stage, status);
    ev(e);
    snprintf(e, sizeof(e), "reason:%s", reason);
    ev(e);
}
/* A boot that left the last owner's unpair for later, which a setup finishes first (app.c): none here
 * (test_link_token_refusal.py runs it). */
static __attribute__((unused)) bool s_owner_unpair_deferred, s_setup_unpaired_owner;
static __attribute__((unused)) bool config_unpair(void) { ev("unpair"); return true; }
static __attribute__((unused)) bool setup_unpair_keeping_network(const char *ssid) {
    (void)ssid; ev("unpair"); return true;
}
static __attribute__((unused)) bool owner_data_forget_making_room(const char *why, bool forget_wifi, bool locks_held) {
    (void)why; (void)forget_wifi; (void)locks_held; return true;
}
static __attribute__((unused)) bool forget_owner_live(bool keep_phone) { (void)keep_phone; ev("forget_owner_live"); return true; }
static bool config_set_str(const char *key, const char *value) {
    (void)value;
    char e[48];
    snprintf(e, sizeof(e), "set:%s", key);
    ev(e);
    return g_endpoints_ok || strcmp(key, "noise_host") != 0;
}
static bool config_erase_key(const char *key) {
    char e[48];
    snprintf(e, sizeof(e), "erase:%s", key);
    ev(e);
    return true;
}
static wifi_known_auth_t g_saved_kind;   /* the kind the setup saved its network as */
static bool remember_joined_wifi(const char *ssid, const char *pw, wifi_known_auth_t auth) {
    (void)ssid; (void)pw;
    if (!g_remember_ok) return false;
    g_saved_kind = auth;
    ev("set:ssid"); ev("set:password");
    return true;
}
/* The saved networks (wifi_known.h): a copy taken, put back or dropped, and a trial. */
static wifi_known_list_t g_saved_copy;
wifi_known_list_t *wifi_known_snapshot(void) { ev("snapshot"); return &g_saved_copy; }
bool wifi_known_put_back(wifi_known_list_t *l) { assert(l == &g_saved_copy); ev("put_back"); return true; }
void wifi_known_drop(wifi_known_list_t *l) { assert(l == &g_saved_copy); ev("drop"); }
static const char *g_prior_trial;
static int g_trial_joins;
bool wifi_known_trial_begin(const wifi_known_list_t *before, const char *ssid) {
    assert(before == &g_saved_copy); (void)ssid; ev("trial_begin");
    if (g_trial_ok && g_prior_trial[0]) g_trial_joins = 0;   /* another network takes the trial: its joins start over */
    return g_trial_ok;
}
bool wifi_known_trial_end(void) { ev("trial_end"); return true; }
/* A trial an earlier setup left running (its network's name), given back by one that fails. */
static const char *g_prior_trial = "";
bool wifi_known_trial_ssid(char *ssid, size_t cap) {
    snprintf(ssid, cap, "%s", g_prior_trial);
    return g_prior_trial[0] != '\0';
}
bool wifi_known_trial_rename(const char *ssid) {
    char e[48];
    snprintf(e, sizeof(e), "trial_rename:%s", ssid);
    ev(e);
    return true;
}
/* The kind the network is saved as, if it is (wifi_known_lookup), and whether
 * the saved networks could be read to tell. */
static wifi_known_auth_t g_saved_auth = WIFI_KNOWN_AUTH_UNKNOWN;
static bool g_lookup_ok = true;
bool wifi_known_lookup(const char *ssid, bool *found, wifi_known_auth_t *auth) {
    (void)ssid;
    ev("lookup");
    *found = g_saved_auth != WIFI_KNOWN_AUTH_UNKNOWN;
    *auth = g_saved_auth;
    return g_lookup_ok;
}
/* Whether this build joins OWE networks (wifi_mgr_joins). */
static bool g_owe_joins = true;
static bool wifi_mgr_joins(wifi_known_auth_t auth) {
    return auth == WIFI_KNOWN_AUTH_OPEN || auth == WIFI_KNOWN_AUTH_PSK || auth == WIFI_KNOWN_AUTH_SAE
           || (auth == WIFI_KNOWN_AUTH_OWE && g_owe_joins);
}
static wifi_known_auth_t wifi_mgr_network_auth(const char *ssid) { (void)ssid; ev("network_auth"); return g_network_auth; }
/* The access point the join took speaks WPA3 alone (wifi_mgr_connected_wpa3_only), the
 * kind the device's scans heard the network as (wifi_mgr_heard_network_auth), and the
 * connection held to WPA3 (wifi_mgr_require_wpa3). */
static bool g_wpa3_only;
static wifi_known_auth_t g_listed = WIFI_KNOWN_AUTH_UNKNOWN;
static bool wifi_mgr_connected_wpa3_only(void) { return g_wpa3_only; }
static wifi_known_auth_t wifi_mgr_heard_network_auth(const char *ssid, bool with_password) {
    (void)ssid; assert(with_password); return g_listed;
}
static bool g_require_fails;
static bool wifi_mgr_require_wpa3(void) { ev("require_wpa3"); return !g_require_fails; }
/* A revert a re-setup a power cut stopped owes (wifi_known_trial_revert_owed), and
 * whether it holds. */
static bool g_revert_owed, g_revert_fails;
static bool s_trial_revert_due;   /* app.c's: a cut-short re-setup's revert boot couldn't owe */
bool wifi_known_trial_revert_owed(void) { return g_revert_owed; }
bool wifi_known_trial_owe_clear(void) { ev("owe_clear"); g_revert_owed = false; return true; }
bool wifi_known_trial_revert(void) {
    ev("trial_revert");
    if (g_revert_fails) return false;
    g_revert_owed = false;
    return true;
}
/* The trial's joins as stored (wifi_known_trial_joins: a trial already running
 * keeps its count until another takes its name). */
static int g_trial_joins;
int wifi_known_trial_joins(int added) { return g_trial_joins += added; }
static bool g_joins_unread;   /* the running trial's joins can't be read */
int wifi_known_trial_joins_read(void) { ev("joins_read"); return g_joins_unread ? WIFI_KNOWN_TRIAL_UNSTORED : g_trial_joins; }
/* The heartbeat's clock for the network on trial (wifi_trial_tick()), started
 * (with what the trial it took over had used up), and given back with it. */
static int g_clock_joins = -1;
static void trial_clock_take(void) { ev("clock_lock"); }
static void trial_clock_give(void) { ev("clock_unlock"); }
static void wifi_trial_clock_take_over(int prior_joins) { g_clock_joins = prior_joins; ev("clock_take_over"); }
static void wifi_trial_clock_start(const char *ssid) { (void)ssid; ev("trial_clock"); }
static void wifi_trial_clock_give_back(const char *prior) {
    char e[48];
    snprintf(e, sizeof(e), "clock_back:%s", prior);
    ev(e);
}
bool wifi_known_set_proxy(const char *ssid, const network_proxy_config_t *p) {
    (void)ssid; (void)p; ev("set:proxy"); return true;
}
static void network_proxy_set_active(const network_proxy_config_t *p) { (void)p; ev("proxy_live"); }
static void persist_connected_wifi_channel(void) { ev("set:wifi_channel"); }
static void vm_api_set_base_url(const char *u) { (void)u; ev("api_url_live"); }
static void noise_ctrl_set_host(const char *h) { (void)h; ev("noise_host_live"); }
/* The id a setup registers with until it commits, and the one in use after
 * (identity.h): not this harness's subject. */
/* (A pair-then-restart build registers after its restart: unused there.) */
static __attribute__((unused)) const char *identity_setup_node_id(void) { return "setup-node"; }
static __attribute__((unused)) const char *identity_node_id(void) { return "node"; }
static __attribute__((unused)) void noise_ctrl_set_node_id(const char *id) { (void)id; }
/* Not a Muse Gadget: no Wi-Fi OTA refusal (test_link_ota covers one). */
bool ota_wifi_refused(void) { return false; }
void ota_log_refusal(const char *via, const char *url, const char *offered_version) {
    (void)via; (void)url; (void)offered_version;
}
static bool noise_ctrl_attestation_supported(void) { return g_attestation_supported; }
static bool config_clear_device_key(void) { ev("clear_device_key"); return true; }
static bool config_set_device_key(const device_key_binding_t *k) { (void)k; ev("set_device_key"); return true; }
static __attribute__((unused)) bool config_mark_setup_staged(void) { ev("stage_setup"); return true; }
void device_key_id_hint(const uint8_t key_id[DEVICE_KEY_ID_BYTES], char *out) { (void)key_id; strcpy(out, "00000000"); }
static bool accept_pairing_credentials(const char *a, const char *r, const char *u) {
    (void)a; (void)r; (void)u;
    if (!g_tokens_ok) return false;
    ev("store_tokens");
    return true;
}
bool ota_is_enabled(void) { return g_ota_enabled; }
static int g_ota_result = -1;   /* <0: the update runs on (g_ota_cb finishes it); else it ends at once so */
static ota_status_cb g_ota_cb;
static void *g_ota_user;
void ota_start(const char *url, bool force, ota_status_cb cb, void *user) {
    (void)url; (void)force; ev("ota_start");
    g_ota_cb = cb;
    g_ota_user = user;
    if (g_ota_result >= 0) {
        ota_event_t e = {.result = (ota_result_t)g_ota_result};
        cb(&e, user);
    }
}
/* The OTA boot (#605): a restart that runs the update before anything else. */
void ota_start_or_restart(const char *url, bool force, ota_status_cb cb, void *user) {
    (void)url; (void)force; (void)cb; (void)user; ev("ota_boot_restart");
}
static __attribute__((unused)) void ota_finish(ota_result_t result) {
    ota_event_t e = {.result = result};
    g_ota_cb(&e, g_ota_user);
}
static wifi_known_list_t *s_ota_wifi_before;
static void ble_ota_status(const ota_event_t *ev, void *user);
/* What was set by hand on the unset gadget goes (app.c owner_change_forget(), test_link_token_refusal.py). */
static __attribute__((unused)) bool owner_change_forget(const char *why, bool keep_phone, bool owned) {
    (void)why; (void)keep_phone; (void)owned; ev("forget_hand_set"); return true;
}
#if !PAIR_THEN_RESTART
/* The VM check: it asks the API (g_asks; not when it fails before, on a
 * binding it can't use), which answers (g_answered) or not at all. */
static int64_t g_clock_us = 1000;
static int64_t g_answer_us, g_request_us;
static int64_t esp_timer_get_time(void) { return ++g_clock_us; }   /* time goes on */
static int64_t vm_api_last_answer_us(void) { return g_answer_us; }
static int64_t vm_api_last_request_us(void) { return g_request_us; }
static bool connect_preferred_vm_with_gate_held(uint32_t g) {
    (void)g; ev("connect_vm");
    g_clock_us += 1000;
    if (g_asks || g_vm_ok) g_request_us = g_clock_us;
    if (g_vm_ok || (g_asks && g_answered)) g_answer_us = g_clock_us;
    return g_vm_ok;
}
/* An owner change restarts after auth_ok (app.c owner_data_restart_owed()); none happens here. */
static bool owner_data_restart_owed(void) { return false; }
static __attribute__((unused)) bool owner_data_sweep_before_answer(void) { ev("sweep_before_answer"); return true; }
/* app.c's sweep before a gadget's auth_ok and its failure path (test_link_gadget_setup.py runs it): no owner change. */
static __attribute__((unused)) bool sweep_before_answer(uint32_t g) {
    (void)g;
    return !owner_data_restart_owed() || owner_data_sweep_before_answer();
}
static void vTaskDelay(TickType_t t) { (void)t; }
static void restart_after_setup_reset(void) { ev("restart"); }
#endif
static void ble_server_disconnect_pairing_session(uint32_t g) { (void)g; ev("drop_session"); }
#if CONFIG_MUSE_GADGET_BLE_AUDIO
/* A gadget set up again commits through its journal (app.c's gadget_commit_*,
 * config_store.h), with no VM check before it. */
#include "link_pairing.h"
link_wifi_mode_t link_pairing_wifi_mode(void) { return LINK_WIFI_REQUIRED; }
static bool provision_token_only_with_gate_held(const char *a, const char *r, const char *u, const char *api,
                                                const char *api2, const char *noise,
                                                const device_key_binding_t *k, const char *vm, uint32_t g) {
    (void)a; (void)r; (void)u; (void)api; (void)api2; (void)noise; (void)k; (void)vm; (void)g;
    ev("token_only");
    return false;
}
static uint32_t s_consumed_session;
static struct { bool attempted, have_key; } s_gadget_commit;
static bool reprovision_begin_holding_session_tokens(void) { ev("journal_open"); return true; }
static bool gadget_commit_prepare(bool token_only, const char *a, const char *r) {
    (void)token_only; (void)a; (void)r;
    s_gadget_commit.have_key = true;
    return true;
}
static bool commit_setup(void) {
    if (!g_complete_ok) return false;
    ev("setup_complete");
    return true;
}
bool link_pairing_commit_provisioning(uint32_t g, bool (*commit)(void)) {
    (void)g;
    s_gadget_commit.attempted = true;
    return commit();
}
static void gadget_commit_clear(void) { memset(&s_gadget_commit, 0, sizeof(s_gadget_commit)); }
#if CONFIG_MUSE_GADGET_BLE_AUDIO
static void forget_vm_session(void) { ev("disconnect_vm"); }   /* a gadget set up again (app.c on_provision) */
#else
static void disconnect_vm_transports(void) { ev("disconnect_vm"); }
#endif
static void mg_glue_setup_changed(void) {}
static void session_tokens_release(void) {}
static void stop_setup_ble(const char *why) { (void)why; ev("stop_ble"); }
#endif
static bool complete_setup_and_stop_ble(const char *r, uint32_t g) {
    (void)r; (void)g;
    if (!g_complete_ok) return false;
    ev("setup_complete");
    return true;
}
/* The running app and otadata's two copies, as the bootloader keeps them:
 * PENDING_VERIFY until committed, whoever installed it (a Bluetooth update
 * leaves the Wi-Fi health-check flag alone). */
typedef enum { ESP_OTA_IMG_PENDING_VERIFY = 1, ESP_OTA_IMG_VALID = 2 } esp_ota_img_states_t;
typedef struct { uint32_t ota_seq; uint8_t seq_label[20]; uint32_t ota_state; uint32_t crc; } esp_ota_select_entry_t;
typedef struct { int subtype; size_t erase_size; } esp_partition_t;
#define ESP_PARTITION_SUBTYPE_APP_FACTORY 0x00
#define ESP_PARTITION_SUBTYPE_APP_OTA_MIN 0x10
#define ESP_PARTITION_SUBTYPE_APP_OTA_MAX 0x20
#define ESP_PARTITION_TYPE_DATA 0x01
#define ESP_PARTITION_SUBTYPE_DATA_OTA 0x00
#define ESP_ERR_NOT_FOUND 0x105
static const char *esp_err_to_name(esp_err_t e) { (void)e; return "error"; }
static esp_partition_t g_running = { ESP_PARTITION_SUBTYPE_APP_OTA_MIN, 4096 };   /* ota_0 */
static const esp_partition_t g_otadata = { ESP_PARTITION_SUBTYPE_DATA_OTA, 4096 };
static esp_ota_select_entry_t g_otadata_copy[2];
static bool g_otadata_read_fails, g_mark_holds = true;
static const esp_partition_t *esp_ota_get_running_partition(void) { return &g_running; }
static const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label) {
    (void)label;
    return type == ESP_PARTITION_TYPE_DATA && subtype == ESP_PARTITION_SUBTYPE_DATA_OTA ? &g_otadata : NULL;
}
static uint8_t esp_ota_get_app_partition_count(void) { return 2; }
static esp_err_t esp_partition_read(const esp_partition_t *p, size_t offset, void *dst, size_t n) {
    if (g_otadata_read_fails) return ESP_FAIL;
    memcpy(dst, &g_otadata_copy[offset / p->erase_size], n);
    return ESP_OK;
}
/* (The CRC stands in as 1.) */
static bool bootloader_common_ota_select_valid(const esp_ota_select_entry_t *s) {
    return s->ota_seq != UINT32_MAX && s->crc == 1;
}
/* ota_0's entry in the first copy with this state; -1: blank, as flashing leaves it. */
static void set_running_state(int state) {
    memset(g_otadata_copy, 0xff, sizeof(g_otadata_copy));
    if (state < 0) return;
    g_otadata_copy[0].ota_seq = 1;
    g_otadata_copy[0].ota_state = (uint32_t)state;
    g_otadata_copy[0].crc = 1;
}
static __attribute__((unused)) bool running_pending(void) { return g_otadata_copy[0].ota_state == ESP_OTA_IMG_PENDING_VERIFY; }
static esp_err_t esp_ota_mark_app_valid_cancel_rollback(void) {
    ev("commit_image");
    if (g_commit_ok && g_mark_holds && g_otadata_copy[0].ota_seq == 1) g_otadata_copy[0].ota_state = ESP_OTA_IMG_VALID;
    return g_commit_ok ? ESP_OK : ESP_FAIL;
}
#if PAIR_THEN_RESTART
static void vTaskDelay(TickType_t t) { (void)t; }
#define MUSE_RESTART_SETUP 0
#define SETUP_RESTART_DELAY_MS 500
/* The restart task, after an owner change's last sweep (owner_data.h). */
static void __attribute__((unused)) restart_after_setup_reset(void) { ev("restart"); }
#endif

@FUNCTIONS@
'''

SCENARIOS = r'''
// ---- Scenarios -------------------------------------------------------------------

static device_key_binding_t key(device_vm_kind_t kind) {
    device_key_binding_t k;
    memset(&k, 0x11, sizeof(k));
    strcpy(k.vm_id, "vm-1");
    k.vm_kind = kind;
    strcpy(k.vm_kind_name, kind == DEVICE_VM_KIND_ATTESTED ? "attested" : "svm");
    return k;
}

static void reset(bool pending) {
    g_n = 0;
    g_status[0] = '\0';
    g_ota_enabled = true;
    g_attestation_supported = true;
    g_commit_ok = true;
    g_tokens_ok = true;
    g_endpoints_ok = true;
    g_complete_ok = true;
    g_vm_ok = true;
    g_connected = true;
    g_set_up = false;
    g_join_ok = true;
    g_ota_result = -1;
    g_remember_ok = true;
    g_network_auth = WIFI_KNOWN_AUTH_OPEN;
    g_last_join_failure = "";
    g_trial_ok = true;
    g_prior_trial = "";
    g_saved_auth = WIFI_KNOWN_AUTH_UNKNOWN;
    g_lookup_ok = true;
    g_owe_joins = true;
    g_answered = false;
    g_asks = true;
    atomic_store(&s_ota_pending_verify, pending);
    set_running_state(pending ? ESP_OTA_IMG_PENDING_VERIFY : ESP_OTA_IMG_VALID);
    g_running.subtype = ESP_PARTITION_SUBTYPE_APP_OTA_MIN;
    g_otadata_read_fails = false;
    g_mark_holds = true;
}

static void provision(const char *ota_url, const device_key_binding_t *k) {
    on_provision("home", "pw", WIFI_KNOWN_AUTH_UNKNOWN, "access", "refresh", "user", ota_url, false,
                 "https://api.example", "https://api-v2.example", "noise.example", NULL, k,
                 "4e024627-69ec-4c83-a7fa-9ff8b8d73c61", 7);
}

#define EXPECT(cond, what) do { if (!(cond)) { \
    fprintf(stderr, "FAILED: %s\n  events:", what); \
    for (int i_ = 0; i_ < g_n; i_++) fprintf(stderr, " %s", g_events[i_]); \
    fprintf(stderr, "\n"); exit(1); } } while (0)

static const char *const kCredentials[] = {
    "store_tokens", "set_device_key", "clear_device_key", "commit_image", "connect_vm",
    "setup_complete", "set:api_url", "set:api_url_v2", "set:noise_host", "noise_host_live",
    "erase:vm_url", "set:setup_vm", "forget_hand_set", "stage_setup",
};

static void expect_ota_round_stores_only_wifi(const char *what) {
    EXPECT(has("set:ssid") && has("set:password"), what);
    EXPECT(has("ota_start"), what);
    for (size_t i = 0; i < sizeof(kCredentials) / sizeof(kCredentials[0]); i++) {
        char msg[160];
        snprintf(msg, sizeof(msg), "%s: OTA round must not do %s", what, kCredentials[i]);
        EXPECT(!has(kCredentials[i]), msg);
    }
    // Async updater owns the gate; no later setup can write credentials yet.
    EXPECT(!has("ungate"), what);
}

int main(void) {
    device_key_binding_t standard = key(DEVICE_VM_KIND_STANDARD), attested = key(DEVICE_VM_KIND_ATTESTED);

    // An OTA round, keyless (today's apps) or keyed, on a pending image or not:
    // Wi-Fi only. No tokens, no key, and no clearing of an earlier binding.
    for (int pending = 0; pending <= 1; pending++) {
        reset(pending);
        provision("https://fw.example/device.bin", NULL);
        expect_ota_round_stores_only_wifi("keyless OTA round");
        EXPECT(atomic_load(&s_ota_pending_verify) == (bool)pending, "OTA round leaves the image state");
        reset(pending);
        provision("https://fw.example/device.bin", &attested);
        expect_ota_round_stores_only_wifi("keyed OTA round");
    }

    // OTA compiled out: the URL is ignored and setup completes as usual.
    reset(false);
    g_ota_enabled = false;
    provision("https://fw.example/device.bin", &standard);
    EXPECT(!has("ota_start") && has("store_tokens") && has("setup_complete"), "OTA disabled");

    // The pairing round on the new (pending) image commits it before any
    // credential is written, so a rollback can never hand them to the old image.
    reset(true);
    provision("", &attested);
    EXPECT(has("commit_image"), "pending image committed");
    EXPECT(find("commit_image") < find("set_device_key"), "commit before the key");
    EXPECT(find("commit_image") < find("store_tokens"), "commit before the tokens");
    EXPECT(find("set_device_key") < find("store_tokens"), "key before the tokens");
#if !CONFIG_MUSE_GADGET_BLE_AUDIO
    // What the setup stores is staged once the image is committed (the update round is past), before the key, so a
    // boot never takes it for a pair from older firmware; what was set by hand stays until the commit (commit_setup,
    // test_link_token_refusal.py), so a setup that fails before it keeps that.
    EXPECT(find("commit_image") < find("stage_setup") && find("stage_setup") < find("set_device_key"),
           "the setup staged between the update round and the key");
    EXPECT(!has("forget_hand_set"), "nothing set by hand forgotten before the commit");
#endif
    EXPECT(has("setup_complete"), "keyed setup completes");
    EXPECT(!atomic_load(&s_ota_pending_verify), "no longer pending");
    // Server endpoints are saved only with this setup's stored credentials,
    // and only then made live.
    EXPECT(find("store_tokens") < find("set:api_url_v2")
           && find("store_tokens") < find("set:noise_host"), "endpoints after the tokens");
    EXPECT(find("set:noise_host") < find("noise_host_live"), "saved host goes live");
    // The VM setup named goes with them, before the VM step that uses it.
    EXPECT(find("store_tokens") < find("set:setup_vm"), "setup's VM after the tokens");
#if !PAIR_THEN_RESTART
    EXPECT(find("set:setup_vm") < find("connect_vm"), "setup's VM saved before the VM step");
#endif
#if PAIR_THEN_RESTART
    EXPECT(find("noise_host_live") < find("restart"), "saved host goes live before the restart");
#else
    EXPECT(find("noise_host_live") < find("connect_vm"), "saved host goes live before the VM");
#endif
#if PAIR_THEN_RESTART
    EXPECT(find("commit_image") < find("restart"), "committed before the restart");
#endif

    // A Bluetooth update's image SMP hasn't confirmed: the health-check flag
    // is clear, the bootloader can still roll it back. Committed the same way.
    reset(false);
    set_running_state(ESP_OTA_IMG_PENDING_VERIFY);
    provision("", &attested);
    EXPECT(has("commit_image") && find("commit_image") < find("set_device_key")
           && find("commit_image") < find("store_tokens"), "an SMP image committed before the credentials");
    EXPECT(!running_pending(), "no longer rollback-able");
    // A valid image: nothing to commit.
    reset(false);
    provision("", &attested);
    EXPECT(!has("commit_image") && has("store_tokens"), "a valid image is left alone");
    // A factory app, or a slot otadata has no state for (blank, as flashing
    // leaves it): nothing to roll back.
    reset(false);
    g_running.subtype = ESP_PARTITION_SUBTYPE_APP_FACTORY;
    set_running_state(ESP_OTA_IMG_PENDING_VERIFY);   /* another slot's, not the factory app's */
    provision("", &attested);
    EXPECT(!has("commit_image") && has("store_tokens"), "a factory app sets up");
    reset(false);
    set_running_state(-1);
    provision("", &attested);
    EXPECT(!has("commit_image") && has("store_tokens"), "a slot blank otadata has no state for sets up");
    // A commit that doesn't hold (the running image still reads pending): no credentials.
    reset(true);
    g_mark_holds = false;
    provision("", &attested);
    EXPECT(has("commit_image") && has("fail:auth:error_storage"), "a commit that doesn't hold fails setup");
    EXPECT(!has("set_device_key") && !has("store_tokens") && !has("clear_device_key"), "no credentials then");
    // otadata that can't be read: whether it could roll back is unknown, so
    // no credentials, even with the health-check flag clear.
    reset(false);
    set_running_state(ESP_OTA_IMG_PENDING_VERIFY);
    g_otadata_read_fails = true;
    provision("", &attested);
    EXPECT(has("fail:auth:error_storage"), "an unknown image state fails setup");
    EXPECT(!has("set_device_key") && !has("store_tokens") && !has("clear_device_key") && !has("commit_image"),
           "no credentials on an image that might roll back");

    // The commit fails: setup fails before storing anything.
    reset(true);
    g_commit_ok = false;
    provision(NULL, &standard);
    EXPECT(has("fail:auth:error_storage"), "commit failure fails setup");
    EXPECT(!has("set_device_key") && !has("store_tokens") && !has("clear_device_key"),
           "no credentials on an uncommitted image");
    EXPECT(atomic_load(&s_ota_pending_verify), "still pending");

    // Refused credentials bring in no new server endpoints.
    reset(false);
    g_tokens_ok = false;
    provision(NULL, &standard);
    EXPECT(has("fail:auth:auth_failed"), "token refusal fails setup");
    EXPECT(!has("set:api_url") && !has("set:api_url_v2") && !has("set:noise_host")
           && !has("api_url_live") && !has("noise_host_live"), "no endpoints without credentials");
    EXPECT(!has("set:setup_vm"), "no setup VM without credentials");

    // An endpoint that cannot be saved fails setup (which wipes the binding and
    // tokens) before any host goes live or the VM is reached.
    reset(false);
    g_endpoints_ok = false;
    provision(NULL, &standard);
    EXPECT(find("store_tokens") < find("fail:storage:error_storage"), "endpoint storage failure");
    EXPECT(!has("api_url_live") && !has("noise_host_live") && !has("connect_vm")
           && !has("setup_complete"), "nothing goes live after a failed endpoint save");

    // A normal boot: nothing to commit; keyless setup clears an older binding
    // before the tokens.
    reset(false);
    provision(NULL, NULL);
    EXPECT(!has("commit_image"), "nothing to commit");
    EXPECT(find("clear_device_key") >= 0 && find("clear_device_key") < find("store_tokens"),
           "keyless setup clears the old binding first");

    // A key for a VM that must attest, on a build that cannot check it:
    // refused untouched.
    reset(false);
    g_attestation_supported = false;
    provision(NULL, &attested);
    EXPECT(strcmp(g_status, "error_attestation_unsupported") == 0, "attested VM refused");
    EXPECT(!has("wifi_connect") && !has("set_device_key") && !has("store_tokens"),
           "nothing touched");
    reset(false);
    g_attestation_supported = false;
    provision(NULL, &standard);
    EXPECT(has("set_device_key") && has("setup_complete"), "a standard VM's key still works there");

    printf("setup OTA round: all checks passed\n");
    return 0;
}
'''


class SetupOtaRoundTest(unittest.TestCase):
    def compile_and_run(self, source: str, defines: list[str]) -> str:
        compiler = shlex.split(os.environ.get("CC", "cc"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("C compiler unavailable")
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "harness.c").write_text(source)
            binary = tmp / "harness"
            compiled = subprocess.run(
                [*compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", *defines,
                 "-I", str(ROOT / "main"),
                 "-I", str(ROOT / "components" / "network_proxy" / "include"),
                 "-I", str(ROOT / "tests" / "link_fakes"),
                 str(tmp / "harness.c"), "-o", str(binary)],
                capture_output=True, text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            return ran.stdout

    def test_ota_round_stores_nothing_and_pairing_commits_the_image_first(self) -> None:
        app = APP.read_text()
        functions = "\n".join(function_source(app, signature) for signature in FUNCTIONS)
        source = (FAKES + SCENARIOS).replace("@FUNCTIONS@", functions)
        for restart in ("0", "1"):  # control-only, and Muse (pairs then restarts)
            with self.subTest(pair_then_restart=restart):
                out = self.compile_and_run(source, [f"-DPAIR_THEN_RESTART={restart}"])
                self.assertIn("all checks passed", out)

    def test_boot_decision(self) -> None:
        cases = []
        for complete, provisioned, wifi, absent, override, muse, pending, skipped, gadget, staged in itertools.product(
                (0, 1), repeat=10):
            if staged:
                # A Wi-Fi setup that hadn't committed: never promoted. Beside the marker it went over a last owner's
                # setup whose unpair hadn't finished: that unpair is finished, the staged pair with it.
                expected = "SETUP_BOOT_FINISH_UNPAIR" if complete else "SETUP_BOOT_CLEAR_PARTIAL"
            elif not complete and provisioned and pending and not skipped:
                expected = "SETUP_BOOT_CLEAR_OTA_ROUND"   # a token-only setup never runs one
            elif complete and not provisioned and absent:
                expected = "SETUP_BOOT_FINISH_UNPAIR"   # whatever supplies Wi-Fi: the owner's networks go with it
            elif override:
                expected = ("SETUP_BOOT_MARK_COMPLETE" if not complete and provisioned
                            else "SETUP_BOOT_KEEP")
            elif not complete:
                if skipped:
                    expected = "SETUP_BOOT_CLEAR_UNFINISHED"   # a token-only setup cut short goes whole
                elif not provisioned:
                    expected = "SETUP_BOOT_KEEP"   # saved Wi-Fi alone (joined before pairing) is no pair
                else:
                    # A gadget's marker goes last, with its proof key: no legacy pair there.
                    expected = ("SETUP_BOOT_MARK_COMPLETE" if wifi and not gadget
                                else "SETUP_BOOT_CLEAR_PARTIAL")
            elif not wifi and muse and not skipped:
                expected = "SETUP_BOOT_CLEAR_NO_WIFI"
            else:
                expected = "SETUP_BOOT_KEEP"
            cases.append(
                f"    assert(setup_boot_action({complete}, {provisioned}, {wifi}, {absent}, "
                f"{override}, {muse}, {pending}, {skipped}, {gadget}, {staged}) == {expected});")
        # The two that matter most, spelled out.
        cases.append("    // A setup-time OTA round's tokens on the new image: never promoted.")
        cases.append("    assert(setup_boot_action(0, 1, 1, 0, 0, 0, 1, 0, 0, 0) == SETUP_BOOT_CLEAR_OTA_ROUND);")
        cases.append("    assert(setup_boot_action(0, 1, 1, 0, 0, 1, 1, 0, 0, 0) == SETUP_BOOT_CLEAR_OTA_ROUND);")
        cases.append("    // An online device.ota of a paired device keeps everything.")
        cases.append("    assert(setup_boot_action(1, 1, 1, 0, 0, 0, 1, 0, 0, 0) == SETUP_BOOT_KEEP);")
        cases.append("    // A Wi-Fi setup's staged tokens and network, cut short: dropped, never a legacy pair.")
        cases.append("    assert(setup_boot_action(0, 1, 1, 0, 0, 0, 0, 0, 0, 1) == SETUP_BOOT_CLEAR_PARTIAL);")
        cases.append("    assert(setup_boot_action(0, 1, 1, 0, 1, 0, 0, 0, 0, 1) == SETUP_BOOT_CLEAR_PARTIAL);")
        cases.append("    // The same staged over a last owner's setup (its marker still there): never kept with their data.")
        cases.append("    assert(setup_boot_action(1, 1, 1, 0, 0, 0, 0, 0, 0, 1) == SETUP_BOOT_FINISH_UNPAIR);")
        source = ("#include <assert.h>\n#include <stdio.h>\n#include \"setup_boot.h\"\n"
                  "int main(void) {\n" + "\n".join(cases)
                  + "\n    printf(\"boot decision: all checks passed\\n\");\n    return 0;\n}\n")
        self.assertIn("all checks passed", self.compile_and_run(source, []))

    def test_app_run_follows_the_boot_decision(self) -> None:
        run = function_source(APP.read_text(), "void app_run(void)")
        decide = run.index("setup_boot_action_t boot_action = setup_boot_action(setup_complete, provisioned, have_wifi,")
        self.assertIn("atomic_load(&s_ota_pending_verify), wifi_skipped, GADGET_PROOF,", run[decide:decide + 500])
        self.assertIn("setup_complete ? staged_over_owner", run[decide:decide + 600])
        self.assertIn(": staged == CONFIG_KEY_FOUND && !commit_owed);", run[decide:decide + 700])
        self.assertIn("switch (boot_action) {", run[decide:])
        self.assertLess(run.index("atomic_store(&s_ota_pending_verify, true);"), decide)
        ota_round = run[run.index("case SETUP_BOOT_CLEAR_OTA_ROUND:"):]
        ota_round = ota_round[:ota_round.index("break;")]
        self.assertIn("config_clear_pairing()", ota_round)   # a setup's: its network stays
        self.assertNotIn("config_mark_setup_complete", ota_round)
        # The rollback waits for a setup in progress and re-checks.
        verify = function_source(APP.read_text(), "static void ota_verify_task(")
        gate = verify.index('operation_gate_take(portMAX_DELAY, "OTA rollback")')
        recheck = verify.index("if (atomic_load(&s_ota_pending_verify)) {", gate)
        self.assertLess(recheck, verify.index("esp_ota_mark_app_invalid_rollback_and_reboot()"))


if __name__ == "__main__":
    unittest.main()
