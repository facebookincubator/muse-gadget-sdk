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

"""After a setup, unpair or reset, the next VM session uses the stored setup's
VM and token, never the last setup's: not after a nap (Muse resumes the
session it napped with, main/app.c muse_keep_vm_session()), and not by
keeping the old session running. The real app.c and noise_control.cpp code
runs on the host; the account API, Wi-Fi and the session task are fakes."""

from __future__ import annotations

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_link_unpair_storage_contract import _function_body  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]


def _between(source: str, start: str, end: str) -> str:
    i = source.index(start)
    return source[i:source.index(end, i)]


# The session's own state and its start, stop and resume (noise_control.cpp),
# with the task replaced: it "runs" on the VM and token it started with.
NOISE = r"""
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
typedef void *SemaphoreHandle_t;
typedef void *QueueHandle_t;
typedef void *TaskHandle_t;
#define portMAX_DELAY 0
#define pdTRUE 1
#define pdPASS 1
#define pdMS_TO_TICKS(ms) (ms)
#define tskNO_AFFINITY 0
#define NOISE_CTRL_STACK 1
#define TAG "noise"
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define cJSON_Delete(x) ((void)(x))
static int xSemaphoreTake(SemaphoreHandle_t, int) { return pdTRUE; }
static void xSemaphoreGive(SemaphoreHandle_t) {}
struct pending_result { char *request_id; void *result; };
static int xQueueReceive(QueueHandle_t, pending_result *, int) { return 0; }
static SemaphoreHandle_t s_connect_mutex = (SemaphoreHandle_t)1;
static QueueHandle_t s_result_q = nullptr;
static TaskHandle_t s_task = nullptr;
static volatile bool s_running = false;
static char s_vm_id[128];
static char *s_auth_token = nullptr;
static void store_wifi_ssid(const char *) {}
static size_t test_strlcpy(char *dst, const char *src, size_t cap) {
    size_t n = strlen(src);
    if (cap) { size_t k = n < cap - 1 ? n : cap - 1; memcpy(dst, src, k); dst[k] = '\0'; }
    return n;
}
#define strlcpy test_strlcpy
static void reserve_stack(void) {}
static void release_stack(void) {}
static __attribute__((unused)) void device_key_wipe(void *p, size_t n) { memset(p, 0, n); }
struct muse_task_slot_t { int unused; };
static muse_task_slot_t s_task_slot;
static void noise_ctrl_task(void *) {}
static char running[256];
extern "C" void session_started(const char *vm, const char *token);
static int muse_task_slot_run(muse_task_slot_t *, void (*)(void *), const char *, int, void *, int,
                              TaskHandle_t *task, int) {
    snprintf(running, sizeof(running), "%s|%s", s_vm_id, s_auth_token ? s_auth_token : "");
    session_started(s_vm_id, s_auth_token ? s_auth_token : "");
    *task = (TaskHandle_t)1;
    return pdPASS;
}
/* The task exits once told to. */
static void vTaskDelay(int) { if (!s_running) { s_task = nullptr; running[0] = '\0'; } }
extern "C" bool noise_ctrl_is_running(void) { return s_task != nullptr; }
extern "C" const char *noise_running_session(void) { return s_task ? running : ""; }
@NOISE@
"""

APP = r"""
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "link_pairing.h"
#define CONFIG_MUSE_GADGET_BLE_AUDIO 1
#define CONFIG_MUSE_GADGET_BLE_STANDALONE 0
#define TAG "app"
static void log_sink(const char *fmt, ...) { (void)fmt; }
#define ESP_LOGI(tag, ...) log_sink(__VA_ARGS__)
#define ESP_LOGW(tag, ...) log_sink(__VA_ARGS__)
#define ESP_LOGE(tag, ...) log_sink(__VA_ARGS__)
#define LED_STATE_WIFI_CONNECTED 0
#define LED_STATE_AUTH_OK 1
#define LED_STATE_ERROR 2
#define pdMS_TO_TICKS(ms) (ms)
#define MUSE_VM_RETRY_MIN_US (5LL * 1000 * 1000)
#define MUSE_VM_RETRY_MAX_US (60LL * 1000 * 1000)
#define PAIR_THEN_RESTART CONFIG_MUSE_ENABLED   /* app.c's: a Muse build restarts after a Wi-Fi setup */
typedef struct { int unused; } device_key_binding_t;
typedef struct wifi_known_list wifi_known_list_t;
static void wifi_known_drop(wifi_known_list_t *l) { (void)l; }
static void commit_setup_wifi(wifi_known_list_t **before, bool checked) { wifi_known_drop(*before); *before = NULL; (void)checked; }
static atomic_bool s_setup_credentials_on_trial;   /* the setup's own credentials, until its commit */

/* noise_control.cpp's, from the other unit. */
bool noise_ctrl_connect(const char *vm_id, const char *auth_token, const char *network_ssid);
void noise_ctrl_disconnect(void);
void noise_ctrl_forget(void);
bool noise_ctrl_reconnect(const char *network_ssid);
bool noise_ctrl_is_running(void);
const char *noise_running_session(void);

/* Every session start since the owner changed. */
static char starts[8][256];
static int nstarts;
void session_started(const char *vm, const char *token) {
    assert(nstarts < 8);
    snprintf(starts[nstarts++], sizeof(starts[0]), "%s|%s", vm, token);
}

/* The account each stored access token belongs to, and its VM as fetch_vms lists it. */
static char stored_access[32];
static bool wifi_up;
static char s_ui_wifi[33] = "home", s_ui_ws[8], s_ui_raw[8];
static bool wifi_mgr_is_connected(void) { return wifi_up; }
static void wifi_mgr_disconnect(void) { wifi_up = false; }
static bool config_is_provisioned(void) { return stored_access[0] != '\0'; }
static bool connect_preferred_vm_with_gate_held(uint32_t session_generation) {
    (void)session_generation;
    if (!wifi_up) return false;
    if (!strcmp(stored_access, "access-a")) return noise_ctrl_connect("vm-a", "vm-a-token", s_ui_wifi);
    if (!strcmp(stored_access, "access-b")) return noise_ctrl_connect("vm-b", "vm-b-token", s_ui_wifi);
    return false;
}
static bool ensure_access_token_ready_with_gate_held(bool force, bool allow) {
    (void)force; (void)allow;
    return config_is_provisioned();
}
static bool operation_gate_take(int wait, const char *why) { (void)wait; (void)why; return true; }
static void operation_gate_give(void) {}
static int64_t esp_timer_get_time(void) { static int64_t t; return t += 3600LL * 1000 * 1000; }
static int64_t jittered_us(int64_t us) { return us; }
static void tunnel_netif_set_link(bool up) { (void)up; }
static void ui_set_status(const char *s) { (void)s; }
static void ui_set_vm(const char *s) { (void)s; }
static void ui_set_wifi(const char *s) { (void)s; }
static void led_status_set_state(int s) { (void)s; }
static void vm_api_set_base_url(const char *url) { (void)url; }
static void noise_ctrl_set_host(const char *host) { (void)host; }
#if CONFIG_MUSE_ENABLED
static volatile bool s_muse_napping;
static volatile bool s_muse_resume_vm;
#endif

/* The token-only commit around it (tests/test_link_gadget_setup.py covers it on its own). */
static bool resetup;
static char pending_access[32];
static struct { bool attempted; bool have_key; } s_gadget_commit;
static uint32_t s_consumed_session;
link_wifi_mode_t link_pairing_wifi_mode(void) { return LINK_WIFI_OPTIONAL; }
bool link_pairing_commit_provisioning(uint32_t g, bool (*commit)(void)) { return g != 0 && commit(); }
static bool commit_setup(void) { snprintf(stored_access, sizeof(stored_access), "%s", pending_access); return true; }
static bool gadget_commit_prepare(bool token_only, const char *access_token, const char *refresh_token) {
    (void)token_only; (void)refresh_token;
    snprintf(pending_access, sizeof(pending_access), "%s", access_token);
    s_gadget_commit.attempted = true;
    return true;
}
static void gadget_commit_clear(void) {}
static bool config_reprovision_open(void) { return resetup; }
static void setup_stage_set(const char *s) { (void)s; }
static bool save_setup_endpoints(const char *a, const char *b, const char *c) { (void)a; (void)b; (void)c; return true; }
static char s_vm_url[64];   /* the VM device.set_vm chose, as kept */
static bool s_erase_fails;   /* NVS keeps the choice it was asked to erase */
static bool config_erase_key(const char *key) {
    if (s_erase_fails) return false;
    if (!strcmp(key, "vm_url")) s_vm_url[0] = '\0';
    return true;
}
static bool save_setup_vm(const char *preferred_vm_id) { (void)preferred_vm_id; return true; }
static void auth_lock_take(void) {}
static void auth_lock_give(void) {}
static void store_pairing_username_unlocked(const char *u) { (void)u; }
static bool require_provisioning_pairing_session(uint32_t g) { return g != 0; }
static bool commit_pending_image(const char *why) { (void)why; return true; }
static bool store_device_key_binding(const device_key_binding_t *k) { (void)k; return true; }
static void setup_fail_for_session(const char *stage, const char *status, const char *reason,
                                   uint32_t g) {
    (void)reason;
    fprintf(stderr, "setup failed at %s (%s, %u)\n", stage, status, (unsigned)g);
    abort();
}
static void note_access_token_fresh(void) {}
static void mg_glue_setup_changed(void) {}
static void session_tokens_release(void) {}
static void ble_server_send_pairing_status(const char *s, uint32_t g) { (void)s; (void)g; }
static void stop_setup_ble(const char *why) { (void)why; }
static bool owner_data_restart_owed(void) { return false; }
static void owner_data_sweep_before_answer(void) {}
static void vTaskDelay(int ticks) { (void)ticks; }
static void restart_after_setup_reset(void) {}

/* device.set_vm and device.reset_vm (app.c): the account's VMs, as fetch_vms lists them. */
#define LED_STATE_VM_SWITCHING 3
#define LED_STATE_VM_OK 4
#define VM_API_MAX_VMS 4
typedef struct { const char *vm_name, *vm_url; } vm_info_t;
static void ble_server_send_status(const char *s) { (void)s; }
static bool s_vm_url_refused;      /* NVS refuses the choice */
static bool s_vm_url_late_error;   /* NVS stores it, then fails (a remove of the old entry) */
static bool config_set_str(const char *key, const char *value) {
    if (!strcmp(key, "vm_url") && s_vm_url_refused) return false;
    if (!strcmp(key, "vm_url")) snprintf(s_vm_url, sizeof(s_vm_url), "%s", value);
    return !(s_vm_url_late_error && !strcmp(key, "vm_url"));
}
static bool config_get_str(const char *key, char *out, size_t cap) {
    if (strcmp(key, "vm_url") || !s_vm_url[0]) return false;
    snprintf(out, cap, "%s", s_vm_url);
    return true;
}
static bool s_fetch_fails;
static bool s_default_b;   /* the account's default is vm-b now (it lists it first) */
static int fetch_vms_with_refresh_with_gate_held(vm_info_t *vms, int max) {
    (void)max;
    if (s_fetch_fails) return 0;
    vms[0] = (vm_info_t){s_default_b ? "vm-b" : "vm-a", s_default_b ? "wss://vm-b/" : "wss://vm-a/"};
    vms[1] = (vm_info_t){s_default_b ? "vm-a" : "vm-b", s_default_b ? "wss://vm-a/" : "wss://vm-b/"};
    vms[2] = (vm_info_t){"vm-bare", "wss://vm-bare/"};   /* listed, with no id this device can use */
    return 3;
}
/* vm_connect.h: an entry that can't supply both an id and its token is refused. */
static bool vm_connect_params(const vm_info_t *vm, char *id, size_t cap, const char **token) {
    if (!strcmp(vm->vm_name, "vm-bare")) return false;
    snprintf(id, cap, "%s", vm->vm_name);
    *token = "vm-token";
    return true;
}
static const vm_info_t *vm_find_by_url(const vm_info_t *vms, int n, const char *url) {
    for (int i = 0; i < n; i++) if (!strcmp(vms[i].vm_url, url)) return &vms[i];
    return NULL;
}
static void vm_list_free(vm_info_t *vms, int n) { (void)vms; (void)n; }
/* Link's choice (vm_connect.h, its own vectors: test_vm_select_vectors.py): the VM picked by URL, else the account's
 * default, vm-a; a session asking for a VM by id (Muse's voice and chat) takes that one, else Link's. */
#define DEVICE_KEY_VM_ID_MAX 63
static void load_unbound_vm_choice(char *picked_url, size_t url_cap, char *setup_vm_id, size_t id_cap) {
    snprintf(picked_url, url_cap, "%s", s_vm_url);
    if (id_cap) setup_vm_id[0] = '\0';
}
static const vm_info_t *vm_select_unbound(const vm_info_t *vms, int n, const char *picked_url, const char *setup) {
    (void)setup;
    if (n <= 0) return NULL;
    for (int i = 0; picked_url && *picked_url && i < n; i++) if (!strcmp(vms[i].vm_url, picked_url)) return &vms[i];
    return &vms[0];
}
static const vm_info_t *vm_find_bound(const vm_info_t *vms, int n, const char *id) {   /* by id: the name here */
    for (int i = 0; vms && id && *id && i < n; i++) if (!strcmp(vms[i].vm_name, id)) return &vms[i];
    return NULL;
}
/* The VM Link's session is on (noise_control.cpp): the running session's, "" with none. */
static bool noise_ctrl_copy_vm_id(char *out, size_t cap) {
    if (!noise_ctrl_is_running()) return false;
    snprintf(out, cap, "%s", noise_running_session());
    char *bar = strchr(out, '|');
    if (bar) *bar = '\0';
    return out[0] != '\0';
}
/* What ran for the last VM: the running app (muse_apps.c), and Muse's voice and chat on the device's account
 * (muse_settings.c: its notes and reply, then its session's VM, as a hand-set VM change). */
static int s_apps_stops, s_muse_moves;
static void muse_apps_vm_changed(void) { s_apps_stops++; }
#define MUSE_VM_MAX 63
static const char *s_muse_want = "";   /* the VM Muse's own setting asks for */
static size_t s_muse_token_len;        /* a token of Muse's own */
static __attribute__((unused)) size_t muse_settings_hatch_token_len(void) { return s_muse_token_len; }
static __attribute__((unused)) void muse_settings_hatch_vm(char out[MUSE_VM_MAX + 1]) {
    snprintf(out, MUSE_VM_MAX + 1, "%s", s_muse_want);
}
static __attribute__((unused)) void muse_settings_device_vm_changed(void) { s_muse_moves++; }

@MOVED@
static bool connect_vm_target(const vm_info_t *vm) {
    return wifi_up && noise_ctrl_connect(vm->vm_name, "vm-token", s_ui_wifi);
}

@TRANSPORTS@

static void setup_disconnect_to_clean(void) {
@CLEAN@
}

static bool provision_token_only_with_gate_held(const char *access_token, const char *refresh_token,
                                                const char *username, const char *api_url,
                                                const char *api_url_v2, const char *noise_host,
                                                const device_key_binding_t *device_key,
                                                const char *preferred_vm_id,
                                                uint32_t session_generation) {
@TOKEN_ONLY@
}

/* The Wi-Fi path's commit on a gadget (on_provision), from the commit to auth_ok. */
static void wifi_commit(bool reprovisioning, uint32_t session_generation) {
    wifi_known_list_t *wifi_before = NULL;
    bool joined = true;
    bool vm_checked = false;
@WIFI_COMMIT@
    (void)wifi_before;
    (void)joined;
}

static void set_vm_with_gate_held(const char *url) {
@SETVM@
}

static void reset_default_vm_with_gate_held(void) {
@RESETVM@
}

#if CONFIG_MUSE_ENABLED
static void muse_keep_vm_session(void) {
@KEEP@
}

static bool app_wifi_nap(void) {
@NAP@
}
#endif

/* The heartbeat once Wi-Fi is back: Muse's session keeper, or Link's retry of a
 * session that isn't running (app_run paces it; here it's at once). */
static void heartbeat(void) {
    wifi_up = true;
#if CONFIG_MUSE_ENABLED
    muse_keep_vm_session();
#else
    if (!noise_ctrl_is_running()) connect_preferred_vm_with_gate_held(0);
#endif
}

static void set_up(const char *access) {
    snprintf(stored_access, sizeof(stored_access), "%s", access);
    wifi_up = true;
    assert(connect_preferred_vm_with_gate_held(0));
}

static void re_setup(const char *access) {
    resetup = config_is_provisioned();
    nstarts = 0;
    assert(!provision_token_only_with_gate_held(access, "refresh", "", "", "", "", NULL, "", 7));
    assert(!strcmp(stored_access, access));
}

/* Only the new account's VM and token from here on. */
static void expect_b(const char *when) {
    for (int i = 0; i < nstarts; i++) {
        if (strstr(starts[i], "vm-a")) {
            fprintf(stderr, "%s: a session started on the last owner's VM and token (%s)\n", when, starts[i]);
            exit(1);
        }
    }
    if (strcmp(noise_running_session(), "vm-b|vm-b-token")) {
        fprintf(stderr, "%s: the session is '%s', not the new account's\n", when, noise_running_session());
        exit(1);
    }
}

int main(void) {
    /* device.set_vm to a listed VM this device can't use: refused before anything changes, so the session on the VM
     * in use stays and the choice isn't kept. */
    set_up("access-a");
    s_vm_url[0] = '\0';
    set_vm_with_gate_held("wss://vm-bare/");
    if (!noise_ctrl_is_running() || !strstr(noise_running_session(), "vm-a") || s_vm_url[0]) {
        fprintf(stderr, "device.set_vm to an unusable VM: the session is '%s', the choice kept '%s'\n",
                noise_running_session(), s_vm_url);
        return 1;
    }
    noise_ctrl_disconnect();

    /* What ran for the last VM follows only a real move. A refused choice (above), or the VM already in use, stops
     * no app and leaves Muse's voice and chat where they are; another VM stops the app and moves them, once; so does
     * device.reset_vm back to the account's default, and one that can't fetch the list to tell. */
    /* The choice NVS refuses to keep: refused, nothing changes (one it stores before an error is kept, below). */
    set_up("access-a");
    s_vm_url[0] = '\0';
    s_vm_url_refused = true;
    set_vm_with_gate_held("wss://vm-b/");
    s_vm_url_refused = false;
    if (!strstr(noise_running_session(), "vm-a") || s_vm_url[0] || s_apps_stops || s_muse_moves) {
        fprintf(stderr, "device.set_vm not kept: the session is '%s', the choice '%s', %d app stops, %d Muse moves\n",
                noise_running_session(), s_vm_url, s_apps_stops, s_muse_moves);
        return 1;
    }
    noise_ctrl_disconnect();

    struct { const char *what; int stops, moves; } want[] = {
        {"refused", 0, 0}, {"the VM in use", 0, 0}, {"another VM", 1, 1}, {"that VM again", 1, 1},
        {"reset to the default", 2, 2}, {"reset while on it", 2, 2}, {"reset, no list", 3, 3},
    };
    set_up("access-a");
    s_vm_url[0] = '\0';
    for (int step = 0; step < 7; step++) {
        nstarts = 0;   /* the sessions themselves: the scenarios below */
        if (step == 1) set_vm_with_gate_held("wss://vm-a/");
        if (step == 2 || step == 3) set_vm_with_gate_held("wss://vm-b/");
        if (step == 4 || step == 5) reset_default_vm_with_gate_held();
        if (step == 6) {
            s_fetch_fails = true;
            reset_default_vm_with_gate_held();
            s_fetch_fails = false;
        }
        if (s_apps_stops != want[step].stops || s_muse_moves != want[step].moves * CONFIG_MUSE_ENABLED) {
            fprintf(stderr, "device VM change, %s: %d app stops, %d Muse moves\n", want[step].what, s_apps_stops,
                    s_muse_moves);
            return 1;
        }
    }
#if CONFIG_MUSE_ENABLED
    /* Muse asking for a listed VM of its own choosing (Settings), with no token of its own, stays there when Link
     * moves; a token of Muse's own: Muse never follows the device's VM. */
    s_apps_stops = s_muse_moves = 0;
    s_muse_want = "vm-b";
    set_vm_with_gate_held("wss://vm-b/");
    reset_default_vm_with_gate_held();
    s_muse_want = "";
    s_muse_token_len = 5;
    nstarts = 0;
    set_vm_with_gate_held("wss://vm-b/");
    s_muse_token_len = 0;
    if (s_apps_stops != 3 || s_muse_moves != 0) {
        fprintf(stderr, "device VM change, Muse on its own VM or token: %d app stops, %d Muse moves\n",
                s_apps_stops, s_muse_moves);
        return 1;
    }
    reset_default_vm_with_gate_held();
#endif
    /* The account's default changed under a running session (Link on vm-a, the default vm-b now): device.reset_vm
     * moves Link, so the app stops and Muse moves, as the VM the session is on, not the stored choice, says. */
    s_apps_stops = s_muse_moves = 0;
    noise_ctrl_disconnect();
    set_up("access-a");
    s_vm_url[0] = '\0';
    s_default_b = true;
    nstarts = 0;
    reset_default_vm_with_gate_held();
    s_default_b = false;
    if (s_apps_stops != 1 || s_muse_moves != CONFIG_MUSE_ENABLED || !strstr(noise_running_session(), "vm-b")) {
        fprintf(stderr, "device.reset_vm under a new default: %d app stops, %d Muse moves, the session '%s'\n",
                s_apps_stops, s_muse_moves, noise_running_session());
        return 1;
    }
    noise_ctrl_disconnect();

    /* A choice NVS stored before failing is kept: Link goes there and what ran for vm-a follows. A reset whose erase
     * fails goes where the choice still says (vm-b, where it is): nothing moves. */
    s_apps_stops = s_muse_moves = 0;
    set_up("access-a");
    s_vm_url[0] = '\0';
    s_vm_url_late_error = true;
    set_vm_with_gate_held("wss://vm-b/");
    s_vm_url_late_error = false;
    s_erase_fails = true;
    reset_default_vm_with_gate_held();
    s_erase_fails = false;
    if (strcmp(s_vm_url, "wss://vm-b/") || !strstr(noise_running_session(), "vm-b") || s_apps_stops != 1
        || s_muse_moves != CONFIG_MUSE_ENABLED) {
        fprintf(stderr, "device.set_vm stored before an error, then a reset that can't erase: the choice '%s', the "
                "session '%s', %d app stops, %d Muse moves\n", s_vm_url, noise_running_session(), s_apps_stops,
                s_muse_moves);
        return 1;
    }
    noise_ctrl_disconnect();
    s_vm_url[0] = '\0';
    nstarts = 0;

#if CONFIG_MUSE_ENABLED
    /* Napped with account A's session; a token-only re-setup hands over account B's tokens; Wi-Fi comes back. */
    set_up("access-a");
    assert(app_wifi_nap() && !noise_ctrl_is_running());
    re_setup("access-b");
    heartbeat();
    expect_b("token-only re-setup while napped");

    /* The same with the session up at the re-setup. */
    noise_ctrl_disconnect();
    set_up("access-a");
    re_setup("access-b");
    heartbeat();
    expect_b("token-only re-setup while connected");

    /* Napped, then unpaired: a nap's resume has nothing of A's left, and the next owner's setup gets B. */
    noise_ctrl_disconnect();
    set_up("access-a");
    assert(app_wifi_nap());
    setup_disconnect_to_clean();
    stored_access[0] = '\0';
    nstarts = 0;
    if (noise_ctrl_reconnect(s_ui_wifi)) {
        fprintf(stderr, "unpaired while napped: the last owner's session could still be resumed\n");
        return 1;
    }
    re_setup("access-b");
    heartbeat();
    expect_b("unpaired while napped, then set up by another account");

    /* A VM chosen (device.set_vm), or the account's default again (device.reset_vm), while napped: the nap's
     * resume never brings the last VM's session back over it. */
    for (int reset = 0; reset <= 1; reset++) {
        noise_ctrl_disconnect();
        set_up("access-a");
        assert(app_wifi_nap() && s_muse_resume_vm);
        if (reset) {
            reset_default_vm_with_gate_held();
        } else {
            set_vm_with_gate_held("wss://vm-b/");
        }
        if (s_muse_resume_vm || noise_ctrl_reconnect(s_ui_wifi)) {
            fprintf(stderr, "%s while napped: the last VM's session could still be resumed\n",
                    reset ? "device.reset_vm" : "device.set_vm");
            return 1;
        }
    }
#else
    /* Link without Muse: account A's session up; a token-only re-setup hands over B's tokens. */
    set_up("access-a");
    re_setup("access-b");
    heartbeat();
    expect_b("token-only re-setup on Link");
#endif

    /* A Wi-Fi re-setup by account B commits with A's session up: from the commit on, none of A's runs or can be
     * resumed, also on a Muse build, which restarts next. */
    noise_ctrl_disconnect();
    set_up("access-a");
    snprintf(stored_access, sizeof(stored_access), "access-b");   /* the commit stored B's */
    nstarts = 0;
    wifi_commit(true, 7);
    if (noise_ctrl_is_running() || noise_ctrl_reconnect(s_ui_wifi)) {
        fprintf(stderr, "Wi-Fi re-setup: the last owner's session went on after the commit (%s)\n",
                noise_running_session());
        return 1;
    }
#if !CONFIG_MUSE_ENABLED
    heartbeat();
    expect_b("Wi-Fi re-setup on Link");
#endif
    puts("PASS owner change session");
    return 0;
}
"""


class LinkOwnerChangeSessionTest(unittest.TestCase):
    def setUp(self) -> None:
        self.cc = shlex.split(os.environ.get("CC", "cc"))
        self.cxx = shlex.split(os.environ.get("CXX", "c++"))
        for tool in (self.cc, self.cxx):
            if not tool or shutil.which(tool[0]) is None:
                self.skipTest("C or C++ compiler not available")

    def run_harness(self, muse: bool) -> None:
        app = (ROOT / "main/app.c").read_text()
        noise = (ROOT / "main/noise_control.cpp").read_text()
        source = (APP
                  .replace("@TRANSPORTS@", _between(app, "static void end_vm_transports(bool forget) {",
                                                    "#if !CONFIG_MUSE_GADGET_BLE_STANDALONE\n// The server addresses"))
                  .replace("@WIFI_COMMIT@", _between(
                      app, "    commit_setup_wifi(&wifi_before, vm_checked);\n"
                           "    joined = false;\n    s_consumed_session = session_generation;",
                      '    ble_server_send_pairing_status("auth_ok", session_generation);\n    stop_setup_ble("provision");'))
                  .replace("@CLEAN@", _function_body(app, "static void setup_disconnect_to_clean(void) {"))
                  .replace("@TOKEN_ONLY@", _function_body(app, "static bool provision_token_only_with_gate_held("))
                  .replace("@KEEP@", _function_body(app, "static void muse_keep_vm_session(void) {"))
                  .replace("@SETVM@", _function_body(app, "static void set_vm_with_gate_held(const char *url) {"))
                  .replace("@RESETVM@", _function_body(app, "static void reset_default_vm_with_gate_held(void) {"))
                  .replace("@MOVED@", "".join(
                      sig + " {" + _function_body(app, sig + " {") + "}\n" for sig in (
                          "static const vm_info_t *link_vm_chosen(const vm_info_t *vms, int count, char *out, "
                          "size_t cap)",
                          "static void link_vm_now(const vm_info_t *vms, int count, char *out, size_t cap)",
                          "static void vm_choice_moved(const vm_info_t *vms, int count, const char *link_before, "
                          "const char *link_after)")))
                  .replace("@NAP@", _function_body(app, "bool app_wifi_nap(void) {")))
        session = NOISE.replace("@NOISE@", _between(noise, "// The cached VM token, wiped before it's freed.",
                                                    'extern "C" bool noise_ctrl_is_connected(void)'))
        with tempfile.TemporaryDirectory(prefix="owner-change-session-") as directory:
            d = Path(directory)
            (d / "app.c").write_text(source)
            (d / "noise.cpp").write_text(session)
            (d / "sdkconfig.h").write_text("#pragma once\n")
            incs = ["-I", str(d), "-I", str(ROOT / "main"), "-I", str(ROOT / "tests/link_fakes")]
            warn = ["-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-parameter"]
            steps = (
                [*self.cxx, "-std=c++17", *warn, "-c", str(d / "noise.cpp"), "-o", str(d / "noise.o")],
                [*self.cc, "-std=c11", *warn, f"-DCONFIG_MUSE_ENABLED={int(muse)}", "-DCONFIG_MUSE_WASM_APPS=1",
                 "-DCONFIG_HOMEHUB_VOICE=0", *incs,
                 "-c", str(d / "app.c"), "-o", str(d / "app.o")],
                [*self.cxx, str(d / "app.o"), str(d / "noise.o"), "-o", str(d / "harness")],
            )
            for step in steps:
                r = subprocess.run(step, capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = subprocess.run([str(d / "harness")], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("PASS owner change session", r.stdout)

    def test_muse_never_resumes_the_last_owners_session(self) -> None:
        self.run_harness(muse=True)

    def test_link_never_keeps_the_last_owners_session(self) -> None:
        self.run_harness(muse=False)


if __name__ == "__main__":
    unittest.main()
