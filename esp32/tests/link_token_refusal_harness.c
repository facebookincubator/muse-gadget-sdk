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

// Runs app.c's token, unpair, reset, refresh-scheduler, Wi-Fi setup and
// boot-validation paths (extracted verbatim by test_link_token_refusal.py into
// app_token_paths.inc, app_heartbeat.inc and app_boot_setup.inc) against the
// real config_store.c. NVS, HTTP, BLE, tasks and the clock are fakes; a
// created task runs to completion inline. Build with -DMUSE_BUILD=0/1 (Link /
// Muse) and -DWIFI_WITHOUT_PAIRING.

#include <setjmp.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "config_store.h"
#include "setup_boot.h"
#include "vm_connect.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "vm_api.h"
#include "wifi_known_auth.h"

#define CHECK(cond, ...) do {                                                \
    if (!(cond)) {                                                           \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);               \
        fprintf(stderr, __VA_ARGS__);                                        \
        fputc('\n', stderr);                                                 \
        exit(1);                                                             \
    }                                                                        \
} while (0)

// ---- fake NVS (commits immediately) ----------------------------------------

#define MAX_KEYS 32
static struct { bool used; char key[16]; char value[256]; } s_nvs[MAX_KEYS];
static const char *s_nvs_fail_key;   // a key the store refuses to write
static int s_nvs_room;   /* entries the NVS holds; 0: no limit */

static int nvs_find(const char *key) {
    for (int i = 0; i < MAX_KEYS; i++) {
        if (s_nvs[i].used && strcmp(s_nvs[i].key, key) == 0) return i;
    }
    return -1;
}

static void nvs_put(const char *key, const char *value) {
    int i = nvs_find(key);
    for (int j = 0; i < 0 && j < MAX_KEYS; j++) {
        if (!s_nvs[j].used) i = j;
    }
    CHECK(i >= 0, "fake NVS full");
    s_nvs[i].used = true;
    snprintf(s_nvs[i].key, sizeof(s_nvs[i].key), "%s", key);
    snprintf(s_nvs[i].value, sizeof(s_nvs[i].value), "%s", value);
}

static bool has(const char *key) { return nvs_find(key) >= 0; }

static const char *value_of(const char *key) {
    int i = nvs_find(key);
    return i < 0 ? "" : s_nvs[i].value;
}

esp_err_t nvs_flash_init(void) { return ESP_OK; }
esp_err_t nvs_flash_init_partition(const char *part_name) { (void)part_name; return ESP_OK; }
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out) {
    (void)ns; (void)mode; *out = 1; return ESP_OK;
}
void nvs_close(nvs_handle_t h) { (void)h; }
static const char *s_read_fails;   // reading this key fails: it's there, but can't be read
static int s_read_fails_times;     // ...only this many reads, then it reads (0: every read fails)
static bool s_read_fails_value;    // ...only reading its value: it's found (its length reads), then can't be read
static int s_read_ok_first;        // ...only after this many reads of it went through
static bool s_read_fails_if_there; // ...only while it's there (erased, it reads as gone)
// Reads of `key` fail (NULL: none): mode 0 every read, 1 only the first, 2 only its value (found, then unreadable).
static void unreadable_reads(const char *key, int mode) {
    s_read_fails = key;
    s_read_fails_times = mode == 1;
    s_read_fails_value = mode == 2;
}
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len) {
    (void)h;
    if (s_read_fails && !strcmp(key, s_read_fails) && s_read_ok_first > 0) {
        s_read_ok_first--;
    } else if (s_read_fails && !strcmp(key, s_read_fails) && s_read_fails_times >= 0
               && (out || !s_read_fails_value) && (!s_read_fails_if_there || nvs_find(key) >= 0)) {
        if (s_read_fails_times > 0 && --s_read_fails_times == 0) s_read_fails_times = -1;
        return ESP_FAIL;
    }
    int i = nvs_find(key);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    size_t need = strlen(s_nvs[i].value) + 1;
    if (out) {
        if (*len < need) return ESP_ERR_NVS_INVALID_LENGTH;
        memcpy(out, s_nvs[i].value, need);
    }
    *len = need;
    return ESP_OK;
}
static int nvs_used(void) {
    int n = 0;
    for (int i = 0; i < MAX_KEYS; i++) n += s_nvs[i].used;
    return n;
}
// Runs once while a write of this key is under way (admitted, its NVS write not yet done).
static const char *s_on_set_key;
static void (*s_on_set)(void);
static const char *s_full_at_key;   /* NVS turns full at this key's write: it and every write after it need room freed */
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *value) {
    (void)h;
    if (s_on_set && s_on_set_key && strcmp(key, s_on_set_key) == 0) {
        void (*hook)(void) = s_on_set;
        s_on_set = NULL;
        hook();
    }
    if (s_nvs_fail_key && strcmp(key, s_nvs_fail_key) == 0) return ESP_FAIL;
    if (s_full_at_key && strcmp(key, s_full_at_key) == 0) {
        s_full_at_key = NULL;
        s_nvs_room = nvs_used();
    }
    if (s_nvs_room && nvs_used() >= s_nvs_room) return ESP_ERR_NVS_NOT_ENOUGH_SPACE;   /* a write needs an entry */
    nvs_put(key, value);
    return ESP_OK;
}
static const char *s_erase_fail_key;   // an erase of this key fails
static int s_erase_fail_times;         // ...only this many times (0: every time)
static bool s_erases_fail;             // every erase fails
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key) {
    (void)h;
    if (s_erases_fail) return ESP_FAIL;
    if (s_erase_fail_key && strcmp(key, s_erase_fail_key) == 0) {
        if (s_erase_fail_times > 0 && --s_erase_fail_times == 0) s_erase_fail_key = NULL;
        return ESP_FAIL;
    }
    int i = nvs_find(key);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    s_nvs[i].used = false;
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
const char *esp_err_to_name(esp_err_t err) { (void)err; return "err"; }

// ---- fake platform ---------------------------------------------------------

#define TAG "harness"
/* What app.c logged since reset_counters(): a boot's word on what it did is checked like what it did. */
static char s_log[8192];
static size_t s_log_len;
__attribute__((format(printf, 2, 3))) static void log_sink(const char *tag, const char *fmt, ...) {
    (void)tag;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(s_log + s_log_len, sizeof(s_log) - s_log_len, fmt, ap);
    va_end(ap);
    if (n > 0) s_log_len = s_log_len + (size_t)n + 1 < sizeof(s_log) ? s_log_len + (size_t)n + 1 : s_log_len;
    if (s_log_len) s_log[s_log_len - 1] = '\n';
}
static bool logged(const char *what) {
    s_log[s_log_len < sizeof(s_log) ? s_log_len : sizeof(s_log) - 1] = '\0';
    return strstr(s_log, what) != NULL;
}
static int times_logged(const char *what) {
    s_log[s_log_len < sizeof(s_log) ? s_log_len : sizeof(s_log) - 1] = '\0';
    int n = 0;
    for (const char *p = strstr(s_log, what); p; p = strstr(p + 1, what)) n++;
    return n;
}
#define ESP_LOGI(tag, ...) log_sink(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) log_sink(tag, __VA_ARGS__)
#define ESP_LOGE(tag, ...) log_sink(tag, __VA_ARGS__)

typedef void *SemaphoreHandle_t;
typedef uint32_t TickType_t;
#define pdTRUE 1
#define pdPASS 1
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) (ms)
/* A function, not a comma expression: app.c ignores the result as it may
 * with FreeRTOS's, and gcc -Werror would call a bare pdTRUE no effect. */
static int fake_semaphore_take(SemaphoreHandle_t s, TickType_t t)
{
    (void)s;
    (void)t;
    return pdTRUE;
}
#define xSemaphoreTake(s, t) fake_semaphore_take((s), (t))
#define xSemaphoreGive(s) ((void)(s))
// A created task runs to completion before xTaskCreate returns.
static bool s_task_create_fails;
static int s_tasks_started;
static int fake_task_create(void (*fn)(void *), void *arg) {
    if (s_task_create_fails) return 0;
    s_tasks_started++;
    fn(arg);
    return pdPASS;
}
#define xTaskCreate(fn, name, stack, arg, prio, handle) \
    ((void)(name), (void)(handle), fake_task_create((fn), (arg)))
static void vTaskDelay(uint32_t ticks) { (void)ticks; }
static void vTaskDelete(void *task) { (void)task; }
#define helper_task_create xTaskCreate   /* main/helper_task.h */
#define helper_task_delete vTaskDelete
static void stack_monitor_record(void *state) { (void)state; }

static int64_t s_now = 1000000;
static int64_t esp_timer_get_time(void) { return s_now; }
static uint32_t s_random;   // what esp_random() returns: 0 leaves each backoff at its interval
static uint32_t esp_random(void) { return s_random; }

#define LED_STATE_ERROR 0
static void led_status_set_state(int state) { (void)state; }
static char s_status[32];
static void ui_set_status(const char *status) { snprintf(s_status, sizeof(s_status), "%s", status); }
static void ui_set_ble(const char *s) { (void)s; }
static void ui_set_vm(const char *s) { (void)s; }
static void ble_server_send_status(const char *s) { (void)s; }
static void ble_server_stop_advertising(bool full) { (void)full; }
static void ble_server_set_companion_advertising(bool on) { (void)on; }
static void ble_coex_set_active(bool on) { (void)on; }
static void ble_server_full_shutdown(void) {}
static void shutdown_ble_task(void *arg) { (void)arg; }
static bool s_ble_connected;
static bool ble_server_has_connection(void) { return s_ble_connected; }
static int s_ble_disconnects;
static void ble_server_disconnect_client(void) { s_ble_disconnects++; }
static void setup_window_lock_take(void) {}
static void setup_window_lock_give(void) {}
/* The session a failed Wi-Fi join kept for a retry (app.c, run by test_link_pairing_handshake). */
static uint32_t s_retry_session;
static uint32_t advance_confirm_generation_locked(void) { return 0; }
static bool link_pairing_commit_provisioning(uint32_t generation, bool (*commit)(void)) {
    (void)generation; return commit();
}
static bool link_pairing_provisioning_session_valid(uint32_t generation) {
    (void)generation; return true;
}
static void identity_note_paired_sdk_token(void) {}
/* identity.c's id in RAM, what chat reads (never flash): "" while the stored one couldn't be read. */
static const char *s_ram_node_id = "node";
static const char *identity_node_id(void) { return s_ram_node_id; }
/* The id to mint, refresh or register with (identity.h): "" while there's none to use. Reading it again puts one
 * that reads now in RAM. */
static const char *s_paired_node_id = "node";
static int s_paired_id_asks;
static const char *identity_paired_node_id(void) {
    s_paired_id_asks++;
    if (!s_ram_node_id[0]) s_ram_node_id = s_paired_node_id;
    return s_paired_node_id;
}
/* The id a new setup offers and stores with its tokens (identity.h). */
static const char *identity_setup_node_id(void) { return "gadget-node"; }
static bool identity_refresh_node_id(void) { return false; }
/* A community build: credentials stored without a node id aren't its (identity.h). */
static bool s_unstored_usable;   /* a Home Link build (MUSE_NODE_ID_PREFIX "homelink") */
static bool identity_unstored_id_usable(void) { return s_unstored_usable; }
static void noise_ctrl_set_node_id(const char *node) { (void)node; }
static bool wifi_mgr_is_connected(void) { return true; }
static bool s_noise_running;
static bool noise_ctrl_is_running(void) { return s_noise_running; }
/* The VM the session was connecting to (noise_ctrl_copy_vm_id()). */
static char s_session_vm[16] = "vm-1";
static bool noise_ctrl_copy_vm_id(char *out, size_t capacity) {
    snprintf(out, capacity, "%s", s_session_vm);
    return true;
}
// muse_keep_vm_session()'s and the bound VM retry's: no session to resume, none up.
static volatile bool s_muse_resume_vm;
static char s_ui_wifi[48] = "down";
static bool noise_ctrl_reconnect(const char *ssid) { (void)ssid; return false; }
/* A setup's hold on its VM session's start (noise_control.h): nothing here waits on it. */
static __attribute__((unused)) void noise_ctrl_hold_start(void) {}
static __attribute__((unused)) void noise_ctrl_release_start(void) {}
static bool noise_ctrl_is_connected(void) { return false; }
#define LED_STATE_WIFI_CONNECTED 2
#define LED_STATE_AUTH_OK 3

static SemaphoreHandle_t s_operation_gate = (SemaphoreHandle_t)1;
static bool s_gate_busy;
static int s_gate_takes, s_gate_gives;
static bool operation_gate_take(TickType_t wait, const char *what) {
    (void)wait; (void)what;
    if (s_gate_busy) return false;
    s_gate_takes++;
    return true;
}
static void operation_gate_give(void) { s_gate_gives++; }

// A command's late answer (noise_control.h): the last one sent.
typedef uint64_t noise_ctrl_session_generation_t;
static cJSON *s_sent_result;
static char s_sent_request_id[64];
static noise_ctrl_session_generation_t s_sent_generation;
static void noise_ctrl_send_command_result(noise_ctrl_session_generation_t generation,
                                           const char *request_id, cJSON *result) {
    cJSON_Delete(s_sent_result);
    s_sent_result = result;
    snprintf(s_sent_request_id, sizeof(s_sent_request_id), "%s", request_id);
    s_sent_generation = generation;
}
static atomic_uint s_setup_gen;   /* reset_setup_checked's setup generation check */

static int s_windows_opened, s_restarts, s_disconnects, s_finished_resets;
/* app.c's own open_setup_window() decides; a window it opens is counted here, where it starts advertising. */
static bool open_setup_window(const char *reason);
static int s_ble_starts;   /* start_ble_setup_server_if_needed() calls since reset_counters() */
static void start_ble_setup_server_if_needed(void) { s_ble_starts++; }
static void enter_advertising_state(const char *reason) { (void)reason; s_windows_opened++; }
static bool schedule_scan_refresh(bool reply_requested, bool *joined) { (void)reply_requested; (void)joined; return true; }
static void restart_after_setup_reset(void) { s_restarts++; }
static void setup_disconnect_to_clean(void) { s_disconnects++; }
#define LED_STATE_UNPAIRED 1
static void link_pairing_reset(void) { s_finished_resets++; }   /* finish_setup_reset_with_gate_held(), once a reset */

static char s_base_url[128], s_noise_host[128];
void vm_api_set_base_url(const char *url) { snprintf(s_base_url, sizeof(s_base_url), "%s", url ? url : ""); }
static void noise_ctrl_set_host(const char *host) {
    snprintf(s_noise_host, sizeof(s_noise_host), "%s", host ? host : "");
}

// Server behaviour per call: 0 ok, VM_API_ERR_REVOKED (a 401 on a refresh or
// mint), VM_API_ERR_AUTH (a 403 on them, or a 401/403 from fetch_vms), or
// VM_API_ERR_FAILED (network or 5xx).
static int s_fetch_rc, s_refresh_rc, s_mint_rc;
static int s_fetch_vm_count = 1;  // VMs a successful fetch lists
static int s_fetches, s_refreshes, s_mints, s_connects;
static int64_t s_fetch_takes_us;   // how long a fetch runs (an outage's timeouts)
// The vm_api budget in force (vm_api_budget_begin(); 0: none), and at the last
// fetch and refresh.
static uint32_t s_budget_ms, s_fetch_budget_ms, s_refresh_budget_ms;
void vm_api_budget_begin(uint32_t ms) { s_budget_ms = ms; }
void vm_api_budget_end(void) { s_budget_ms = 0; }
static const char *s_issued_access = "access-2";
static const char *s_issued_refresh = "refresh-2";

static char *dup(const char *s) {
    char *out = malloc(strlen(s) + 1);
    CHECK(out != NULL, "oom");
    memcpy(out, s, strlen(s) + 1);
    return out;
}
static char s_vm_url[] = "wss://vm.example/";
static char s_vm_name[] = "vm";
static const char *s_setup_stage = "idle";
static atomic_bool s_stage_confirm;   // app.c's: the stage is "confirm" (setup_stage_set writes it; unread here)
static atomic_bool s_setup_credentials_on_trial;
static const char *s_stage_on_fetch;   // what the UI's stage becomes during a fetch (the phone disconnecting, say)
// An access token past its lifetime (none: NULL): every request with it is refused, as a 401.
static const char *s_expired_access;
// POST /vm/wake (vm_api_wake_vm()): its answer for a token that isn't expired, and the tokens the wakes took.
static int s_wake_rc, s_wakes;
static long s_wake_retry_after_s = -1;   // a limited wake's Retry-After (-1: none)
static bool s_wake_changes_pairing;      // the pairing changes while the wake is out (a setup, an unpair)
static char s_wake_tokens[4][32];
static uint32_t s_wake_budgets_ms[4];   // the vm_api budget each wake went under (0: none)
int vm_api_wake_vm(const char *access, const char *vm_id, long *retry_after_s) {
    CHECK(!strcmp(vm_id, s_session_vm), "woke %s, not the session's %s", vm_id, s_session_vm);
    CHECK(retry_after_s != NULL, "no room for a Retry-After");
    *retry_after_s = -1;
    if (s_wakes < 4) snprintf(s_wake_tokens[s_wakes], sizeof(s_wake_tokens[0]), "%s", access);
    if (s_wakes < 4) s_wake_budgets_ms[s_wakes] = s_budget_ms;
    s_wakes++;
    if (s_wake_changes_pairing) atomic_fetch_add(&s_setup_gen, 1);
    if (s_expired_access && !strcmp(access, s_expired_access)) return VM_API_ERR_AUTH;
    if (s_wake_rc == VM_API_ERR_LIMITED) *retry_after_s = s_wake_retry_after_s;
    return s_wake_rc;
}
int vm_api_fetch_vms(const char *access, vm_info_t *out, int max) {
    if (s_stage_on_fetch) s_setup_stage = s_stage_on_fetch;
    s_fetches++;
    s_now += s_fetch_takes_us;
    s_fetch_budget_ms = s_budget_ms;
    if (s_expired_access && !strcmp(access, s_expired_access)) return VM_API_ERR_AUTH;
    if (s_fetch_rc != 0) return s_fetch_rc;
    if (s_fetch_vm_count == 0) return 0;
    CHECK(max > 0, "fetch max");
    memset(out, 0, sizeof(*out));
    out->vm_url = s_vm_url;
    out->vm_name = s_vm_name;
    out->is_default = true;
    return 1;
}
void vm_list_free(vm_info_t *vms, int count) { (void)vms; (void)count; }
const vm_info_t *vm_find_by_url(const vm_info_t *vms, int count, const char *url) {
    (void)vms; (void)count; (void)url; return NULL;
}
const vm_info_t *vm_find_default(const vm_info_t *vms, int count) {
    return count > 0 ? &vms[0] : NULL;
}
static bool connect_vm_target(const vm_info_t *target) {
    (void)target; s_connects++; return true;
}
static int issue(int rc, vm_device_tokens_t *tokens) {
    if (rc == 0) {
        tokens->access_token = dup(s_issued_access);
        tokens->refresh_token = dup(s_issued_refresh);
    }
    return rc;
}
int vm_api_refresh_device_token(const char *access, const char *refresh, const char *node,
                                vm_device_tokens_t *tokens, vm_token_refresh_method_t *method) {
    (void)access; (void)refresh; (void)node;
    *method = VM_TOKEN_REFRESH_REFRESH_TOKEN;
    s_refreshes++;
    s_refresh_budget_ms = s_budget_ms;
    return issue(s_refresh_rc, tokens);
}
int vm_api_mint_device_token(const char *source, const char *node, vm_device_tokens_t *tokens) {
    (void)source; (void)node;
    s_mints++;
    return issue(s_mint_rc, tokens);
}
void vm_device_tokens_free(vm_device_tokens_t *tokens) {
    free(tokens->access_token);
    free(tokens->refresh_token);
    tokens->access_token = tokens->refresh_token = NULL;
}

// ---- app.c state and code under test ---------------------------------------

#define CONFIG_MUSE_ENABLED MUSE_BUILD
#ifndef GADGET_PROOF
#define GADGET_PROOF 0   /* app.c's: a Wi-Fi build (no token proof key), or a Muse Gadgets one (-DGADGET_PROOF=1) */
#endif
#define CONFIG_HOMEHUB_BLE_PERSISTENT 0
#define CONFIG_HOMEHUB_TOKEN_REFRESH_INTERVAL_DAYS 30
#define CONFIG_HOMEHUB_WIFI_SSID ""

#include "app_defines.inc"

static SemaphoreHandle_t s_auth_lock = NULL;
static int64_t s_last_vm_auth_refresh_attempt_us = 0;
static int64_t s_last_vm_auth_refusal_us = 0;
static int64_t s_last_link_session_retry_us = 0;
static int64_t s_link_session_retry_wait_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
static atomic_uint s_link_refresh_ended_s;
static int64_t s_last_periodic_token_refresh_us = 0;
static int64_t s_vm_auth_refresh_interval_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
static uint8_t s_vm_auth_refusals = 0;
static bool s_vm_auth_refresh_pending = false;
static atomic_bool s_token_rotation_in_flight;
static atomic_bool s_setup_reset_pending;
static atomic_bool s_unpair_pending;
static atomic_bool s_token_revoked_reset_pending;
static atomic_uint s_revoked_setup_gen;
static uint64_t s_refused_refresh_digest;
static atomic_bool s_boot_unpair_pending;
static atomic_bool s_ota_pending_verify;
/* The running image's commit (app.c commit_pending_image_on_this_stack(), run by test_setup_ota_round.py): an update
 * still to be verified, kept unless the commit fails. */
static bool s_image_pending, s_commit_fails;
static int s_ota_kept;
static bool commit_pending_image_on_this_stack(const char *reason) {
    (void)reason;
    if (!s_image_pending) return true;
    if (s_commit_fails) return false;
    s_ota_kept++;
    s_image_pending = false;
    atomic_store(&s_ota_pending_verify, false);
    return true;
}
static atomic_bool s_vm_wake_pending;
typedef struct {   /* app.c's */
    bool used;
    unsigned vm;
    int64_t due_us;
    int64_t backoff_us;
    bool refusal_logged, missing_logged;
} vm_wake_hold_t;
static int64_t s_vm_wake_due_us;
static vm_wake_hold_t s_vm_wake_holds[VM_WAKE_VMS];
static unsigned s_vm_wake_for_setup;
static atomic_uint s_vm_wake_vm;   // connect_vm_target()'s (a fake here)
static int64_t s_bound_vm_retry_at_us = 0;
static int64_t s_bound_vm_retry_interval_us = BOUND_VM_RETRY_MIN_INTERVAL_US;
static bool s_ble_started = false;

// The firmware's pieces the extracted paths call (the passcode, the boot
// guard's SAFE way out, a Wi-Fi gadget's token pair lock and expiry): not what this
// harness checks.
static void pair_lock_take(void) {}
static void pair_lock_give(void) {}
// The passcode, face and the rest of the owner wipe's late part go once the pairing's erase is verified
// (passcode_forget in app.c; their erase is owner_data_forget_late, tests/test_owner_data.py): counted here.
static int s_passcode_forgets;
static bool s_passcode_fails;
static bool passcode_forget(const char *why) { (void)why; s_passcode_forgets++; return !s_passcode_fails; }
// Every unpair and reset also clears the bonded phones and what the owner left in RAM (forget_owner_live in app.c,
// its own test test_link_reset_forgets_pairings.py): counted here.
// A setup keeps its own phone's bond (keep_phone); nothing else does.
static int s_owner_forgets;
static bool s_in_provision;   // on_provision runs (its VM check comes before the commit on a build that checks one)
// The connectivity history saved while offline (link_events.c, its own test test_link_events.py): every scenario
// starts with some, and forget_owner_live() erases it, as app.c's does.
static bool s_history_saved;
static bool link_events_forget_owner(void) { s_history_saved = false; return true; }
static bool forget_owner_live(bool keep_phone) {
    CHECK(!keep_phone || s_in_provision, "an unpair kept a phone");
    s_owner_forgets++;
    return link_events_forget_owner();
}
// And the owner's settings, apps, files and clips on every build (main/owner_data.c, its own test
// test_owner_data.py): asked for before the pairing's erase, so a power cut between them still wipes them, and again
// once the old session is gone, so nothing it asked for meanwhile stays. With the Wi-Fi copies only on a reset that
// forgets Wi-Fi (counted).
static int s_boot_copy_forgets;   // the Wi-Fi driver's and Muse's copies, forgotten by a boot finishing an unpair
static bool owner_data_forget_wifi_copies(void) { s_boot_copy_forgets++; return true; }
static int s_wifi_copy_forgets;
static int s_owner_wipes;
static bool s_wipe_asked_paired;       /* the first since the counters were reset: the pairing still there */
static char s_wipe_asked_beside[32];   /* the refresh token there at that first ask ("": none) */
static bool s_wipe_after_disconnect;   /* the last: the old session gone */
static bool s_wipe_unrecorded;         /* its NVS mark can't be written (NVS broken) */
static bool s_wipe_needs_room;         /* NVS full until the pairing's credentials free their entries */
static bool s_wipe_full;               /* NVS full whatever goes */
static void (*s_on_owner_wipe)(void);   // runs once inside the next wipe (a writer racing the reset)
static bool owner_data_forget(const char *why, bool forget_wifi) {
    (void)why;
    if (s_on_owner_wipe) {
        void (*hook)(void) = s_on_owner_wipe;
        s_on_owner_wipe = NULL;
        hook();
    }
    s_wifi_copy_forgets += forget_wifi;
    if (!s_owner_wipes++) {
        s_wipe_asked_paired = has("refresh_token");
        snprintf(s_wipe_asked_beside, sizeof(s_wipe_asked_beside), "%s", value_of("refresh_token"));
    }
    s_wipe_after_disconnect = s_disconnects > 0;
    return !s_wipe_unrecorded && !s_wipe_full && !(s_wipe_needs_room && has("refresh_token"));
}
// The late part once more after the old session is gone (finish_setup_reset_with_gate_held()).
static bool s_late_after_disconnect;
static bool owner_data_forget_late(bool bonds) { s_late_after_disconnect = bonds && s_disconnects > 0; return true; }
static bool owner_data_short_of_room(void) { return s_wipe_full || (s_wipe_needs_room && has("refresh_token")); }
// Any forget this run: a restart before a new owner (owner_data.h).
static bool s_restart_not_owed;   // the forget left nothing in RAM to restart for
static bool s_forget_closes_files, s_files_closed;   /* a first setup's wipe closed the avatar's files (owner_data.c) */
static bool owner_data_restart_owed(void) { return (s_owner_wipes > 0 && !s_restart_not_owed) || s_files_closed; }
// A late part a power cut stopped once the pairing had gone (owner_data_late_owed()).
static bool s_late_owed;
static bool owner_data_late_owed(void) { return s_late_owed; }
// What a component wrote back after the forget, before the cut, swept by the boot that finishes it.
static int s_early_sweeps;
static bool s_early_sweep_fails;
static bool owner_data_sweep_early(void) { s_early_sweeps++; return !s_early_sweep_fails; }
static bool s_sweep_fails;   // what was written back since the forget not all erased before auth_ok
static __attribute__((unused)) bool owner_data_sweep_before_answer(void) { return !s_sweep_fails; }
// A first Link setup forgets what was set by hand before it, on every image (owner_change_forget in app.c, its own
// test test_link_reset_forgets_pairings.py): here the hand-set Muse account is the "hand_token" key. On the Wi-Fi
// build, at the commit: its credentials staged and its VM checked, before its marker; no owner before it owes a
// restart.
static int s_first_setup_forgets;
static bool s_owner_forget_fails;
static jmp_buf s_power_cut;
static bool s_cut_after_forget;   // a power cut once what was set by hand is gone, before the setup marker
static bool owner_change_forget(const char *why, bool keep_phone, bool owned) {
    (void)why;
    CHECK(keep_phone && !owned, "a first setup dropped the setting-up phone's bond, or took it for an owner's");
    CHECK(has("ssid") && has("access_token") && has(SETUP_STAGED_KEY) && !has("setup_complete"),
          "forgot before the setup was staged, or after its commit");
    CHECK(!s_in_provision || PAIR_THEN_RESTART || s_fetches > 0, "forgot before the VM check");
    s_first_setup_forgets++;
    if (s_owner_forget_fails) return false;
    if (s_forget_closes_files) s_files_closed = true;
    int i = nvs_find("hand_token");
    if (i >= 0) s_nvs[i].used = false;
    if (s_cut_after_forget) longjmp(s_power_cut, 1);
    return true;
}

// on_provision's surroundings: the Wi-Fi join, the update, the restart and the
// pairing status the phone gets.
#define LED_STATE_WIFI_CONNECTING 0
// No background join to wait out here (app.c's provision_gate_take()).
static bool provision_gate_take(void) { return operation_gate_take(0, "BLE provision"); }
#define MUSE_RESTART_SETUP 4
typedef struct network_proxy_config network_proxy_config_t;
static bool s_join_fails;
static bool wifi_mgr_connect(const char *ssid, const char *password, wifi_known_auth_t auth, int timeout_ms) {
    (void)ssid; (void)password; (void)auth; (void)timeout_ms; return !s_join_fails;
}
static const char *wifi_mgr_last_join_failure(void) { return ""; }
static void ui_set_wifi(const char *ssid) { (void)ssid; }
// The network's kind and the trial: their own tests (test_link_open_wifi_setup, test_link_wifi_known).
#define WIFI_KNOWN_SSID_MAX 32
static wifi_known_auth_t wifi_mgr_network_auth(const char *ssid) { (void)ssid; return WIFI_KNOWN_AUTH_OPEN; }
static wifi_known_auth_t joined_kind(const char *ssid, wifi_known_auth_t kind) { (void)ssid; return kind; }
static wifi_known_auth_t owe_kept(wifi_known_auth_t saved, wifi_known_auth_t heard) {   // app.c's
    return saved == WIFI_KNOWN_AUTH_OWE && heard == WIFI_KNOWN_AUTH_OPEN ? WIFI_KNOWN_AUTH_OWE : heard;
}
static wifi_known_auth_t wifi_mgr_heard_network_auth(const char *ssid, bool with_password) { (void)ssid; (void)with_password; return WIFI_KNOWN_AUTH_UNKNOWN; }
static bool wifi_known_lookup(const char *ssid, bool *found, wifi_known_auth_t *auth) {
    (void)ssid; *found = false; *auth = WIFI_KNOWN_AUTH_UNKNOWN; return true;
}
int64_t vm_api_last_request_us(void) { return 0; }
static bool wifi_mgr_joins(wifi_known_auth_t auth) { return auth != WIFI_KNOWN_AUTH_UNKNOWN && auth != WIFI_KNOWN_AUTH_UNSUPPORTED; }
static bool wifi_known_trial_ssid(char *ssid, size_t cap) { (void)ssid; (void)cap; return false; }
static bool wifi_known_trial_rename(const char *ssid) { (void)ssid; return true; }
static bool wifi_known_trial_revert_owed(void) { return false; }
static bool s_trial_revert_due;   // app.c's: a cut-short re-setup's revert boot couldn't owe
static bool s_setup_wifi_out, s_setup_wifi_owed_before, s_setup_wifi_owed_now;   // app.c's: a setup's network out on trial
static bool wifi_known_trial_owe_clear(void) { return true; }
static bool wifi_known_trial_revert(void) { return true; }
int64_t vm_api_last_answer_us(void) { return 0; }
static void wifi_mgr_disconnect(void) {}
static atomic_bool s_link_wifi_left;
// The saved networks (app.c save_setup_wifi()): the network the setup joined is saved, and put back as it was if the
// setup doesn't commit.
struct wifi_known_list { bool had; char ssid[sizeof(s_nvs[0].value)], password[sizeof(s_nvs[0].value)]; };
typedef struct wifi_known_list wifi_known_list_t;
static wifi_known_list_t s_wifi_before;
static void put_saved(const char *key, const char *value, bool had) {
    if (had) nvs_put(key, value);
    else if (nvs_find(key) >= 0) s_nvs[nvs_find(key)].used = false;
}
static bool save_setup_wifi(const char *ssid, const char *password, wifi_known_auth_t auth,
                            const network_proxy_config_t *proxy, wifi_known_list_t **before, bool *on_trial) {
    (void)proxy; (void)auth;
    *on_trial = true;
    int i = nvs_find("ssid"), j = nvs_find("password");
    s_wifi_before.had = i >= 0;
    snprintf(s_wifi_before.ssid, sizeof(s_wifi_before.ssid), "%s", i >= 0 ? s_nvs[i].value : "");
    snprintf(s_wifi_before.password, sizeof(s_wifi_before.password), "%s", j >= 0 ? s_nvs[j].value : "");
    *before = &s_wifi_before;
    nvs_put("ssid", ssid);
    nvs_put("password", password);
    return true;
}
static void wifi_known_drop(wifi_known_list_t *list) { (void)list; }
/* Every saved network but ssid forgotten, and the trial that would bring them back (wifi_known.c, its own test
 * test_link_wifi_known): the first one stays, the others and the trial's copies go. False when ssid isn't saved. */
static int s_keep_only;
static bool wifi_known_keep_only(const char *ssid) {
    s_keep_only++;
    if (strcmp(value_of("ssid"), ssid) != 0) return false;
    static const char *const gone[] = {"wifi_others", "wifi_trial", "wifi_trial_f", "wifi_trial_o", "wifi_trial_r",
                                       "wifi_trial_n"};
    for (size_t i = 0; i < sizeof(gone) / sizeof(gone[0]); i++) {
        if (!config_erase_key(gone[i])) return false;
    }
    return true;
}
static bool wifi_known_trial_end(void) { return true; }
static void give_back_trial(const char *prior) { (void)(prior[0] ? wifi_known_trial_rename(prior) : wifi_known_trial_end()); }
static void commit_setup_wifi(wifi_known_list_t **before, bool checked) {
    (void)checked;
    wifi_known_drop(*before);
    *before = NULL;
}
static bool put_back_setup_wifi(wifi_known_list_t **before) {
    if (*before) {
        put_saved("ssid", (*before)->ssid, (*before)->had);
        put_saved("password", (*before)->password, (*before)->had);
    }
    *before = NULL;
    return true;
}
static void network_proxy_set_active(const network_proxy_config_t *proxy) { (void)proxy; }
// An update the setup asked for starts here; it restarts the device before the commit.
static bool start_wifi_join_ota_if_requested(const char *url, bool force, uint32_t session_generation,
                                             wifi_known_list_t **before) {
    (void)force; (void)session_generation; (void)before; return url && *url;
}
static int s_setup_restarts;
static void muse_restart_soon_after(int why, int delay_ms) { (void)why; (void)delay_ms; s_setup_restarts++; }
// No attestation verifier here, and no image waiting for its confirm.
static bool noise_ctrl_attestation_supported(void) { return false; }
// A setup commits the running image the boot's way (an update still to be verified, kept unless the commit fails).
static bool commit_pending_image(const char *reason) { return commit_pending_image_on_this_stack(reason); }
static int s_auth_oks;
static bool s_auth_ok_committed;   // the setup marker was stored when auth_ok went out
static char s_pairing_failure[32];
static int s_pairing_drops;   /* pairing sessions dropped (ble_server_disconnect_pairing_session) */
static void ble_server_disconnect_pairing_session(uint32_t session_generation) {
    (void)session_generation;
    s_pairing_drops++;
}
static void ble_server_send_pairing_status(const char *status, uint32_t session_generation) {
    (void)session_generation;
    if (strcmp(status, "auth_ok") == 0) {
        s_auth_oks++;
        s_auth_ok_committed = has("setup_complete");
    } else if (strncmp(status, "error_", 6) == 0 || strcmp(status, "auth_failed") == 0) {
        snprintf(s_pairing_failure, sizeof(s_pairing_failure), "%s", status);
    }
}
static bool setup_wipe_to_clean(setup_reset_scope_t scope);
// setup_fail_for_session()'s surroundings: the status the phone hears, the session it ends, the servers in RAM.
static void ble_server_send_pairing_status_reason(const char *status, const char *reason, uint32_t session_generation) {
    (void)reason;
    ble_server_send_pairing_status(status, session_generation);
}
static bool link_pairing_session_is_current(uint32_t generation) { (void)generation; return true; }
static bool link_pairing_extend_provisioning_deadline(uint32_t generation) { (void)generation; return false; }
/* A session past its window ends as the idle limit ends one (app.c; test_link_pairing_handshake runs it). */
static bool link_pairing_session_committed(uint32_t generation) { (void)generation; return false; }
static void confirmed_idle_end(uint32_t generation) { (void)generation; }
static uint32_t link_pairing_session_generation(void) { return 7; }
static void ble_server_delayed_disconnect(int ms) { (void)ms; }
static int start_confirm_timeout(confirm_to_t kind, uint32_t generation, uint32_t session_generation) {
    (void)kind; (void)generation; (void)session_generation; return pdPASS;
}
static void endpoints_from_store(void) {}
// A boot that left the last owner's unpair for later, and a setup that finished it (app.c).
static bool s_owner_unpair_deferred, s_setup_unpaired_owner;
// A power cut once the setup's tokens are stored: the next session check never returns.
static bool s_cut_after_tokens;
static bool require_provisioning_pairing_session(uint32_t session_generation) {
    (void)session_generation;
    if (s_cut_after_tokens && !strcmp(value_of("access_token"), "access-new")) longjmp(s_power_cut, 1);
    return true;
}
static bool muse_bootguard_leave_safe(const char *why) { (void)why; return false; }
static uint64_t access_expires_from(int64_t expires_in_s, int64_t server_date_s) {
    (void)expires_in_s; (void)server_date_s; return 0;
}
static __attribute__((unused)) void forget_vm_session(void) {}   // a failed setup left with no owner: no VM session
#include "app_token_paths.inc"

#if !MUSE_BUILD
// The heartbeat's Wi-Fi rejoin has its own test (test_link_wifi_rejoin.py).
static void link_keep_wifi(void) {}
#endif
// A network on trial: its own test (test_wifi_trial).
static void wifi_trial_tick(void) {}

// One heartbeat of app_run()'s loop: its deferred resets and, on Link
// builds, the paired-but-disconnected retry, verbatim.
static void app_tick(void) {
#include "app_heartbeat.inc"
}

static bool s_boot_setup_complete, s_boot_provisioned;
static void boot(void) {
    CHECK(resume_owner_reset_at_boot(), "boot owner-reset resume");
    s_owner_unpair_deferred = s_setup_unpaired_owner = false;   // RAM: each boot decides again
    s_vm_auth_refusals = 0;
    s_vm_auth_refresh_interval_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    s_last_vm_auth_refresh_attempt_us = 0;
    s_last_vm_auth_refusal_us = 0;
    s_vm_auth_refresh_pending = false;
    atomic_store(&s_setup_reset_pending, false);
    atomic_store(&s_unpair_pending, false);
    atomic_store(&s_token_revoked_reset_pending, false);
    atomic_store(&s_boot_unpair_pending, false);   // RAM: each boot starts without one
    s_base_url[0] = s_noise_host[0] = '\0';
#include "app_boot_setup.inc"
    s_boot_setup_complete = setup_complete;
    s_boot_provisioned = provisioned;
    s_setup_stage = setup_complete ? "done" : "idle";
    /* The boot's last word on setup: a setup window when unset, else BLE as when set up (a gadget's recovery tier,
     * which the boot guard needs reachable). */
#define CONFIG_MUSE_GADGET_BLE_AUDIO GADGET_PROOF
#include "app_boot_window.inc"
#undef CONFIG_MUSE_GADGET_BLE_AUDIO
}

// ---- scenarios --------------------------------------------------------------

static const char *const WIFI_KEYS[] = {
    "ssid", "password", "wifi_auth", "wifi_channel", "wifi_others", "wifi_hidden", "wifi_proxy",
    "wifi_trial", "wifi_trial_f", "wifi_trial_o",
};
static const char *const PAIRING_KEYS[] = {
    "access_token", "refresh_token", "api_url_v2", "noise_host", "username",
};

static void reset_counters(void) {
    s_log_len = 0;
    s_ble_starts = 0;
    s_fetches = s_refreshes = s_mints = s_connects = 0;
    s_windows_opened = s_restarts = s_disconnects = s_finished_resets = 0;
    s_ble_disconnects = s_tasks_started = 0;
    s_owner_forgets = s_owner_wipes = s_wifi_copy_forgets = s_passcode_forgets = 0;
    s_first_setup_forgets = 0;
    s_late_after_disconnect = false;
    s_history_saved = true;
}

// Every saved network's entries: its name and password, the other known ones, a Wi-Fi trial's records.
static void put_saved_wifi(void) {
    nvs_put("ssid", "home");
    nvs_put("password", "wifi-secret");
    nvs_put("wifi_auth", "psk");
    nvs_put("wifi_channel", "6");
    nvs_put("wifi_others", "[]");
    nvs_put("wifi_hidden", "0");
    nvs_put("wifi_proxy", "{}");
    nvs_put("wifi_trial", "1");
    nvs_put("wifi_trial_f", "[]");
    nvs_put("wifi_trial_o", "[]");
}

static void paired_device(void) {
    memset(s_nvs, 0, sizeof(s_nvs));
    CHECK(config_resume_owner_reset(), "fresh device boot");
    put_saved_wifi();
    nvs_put("access_token", "access-1");
    nvs_put("refresh_token", "refresh-1");
    nvs_put("api_url_v2", "https://api.example");
    nvs_put("noise_host", "noise.example");
    nvs_put("username", "user");
    nvs_put("node_id", "gadget-node");
#if GADGET_PROOF
    nvs_put("mg_proof_k", "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff");
#endif
    nvs_put("setup_complete", "1");
    s_fetch_rc = s_refresh_rc = s_mint_rc = 0;
    s_fetch_vm_count = 1;
    s_fetch_takes_us = 0;
    s_last_link_session_retry_us = 0;
    s_expired_access = NULL;
    s_wake_rc = s_wakes = 0;
    s_wake_retry_after_s = -1;
    s_vm_wake_due_us = 0;
    memset(s_vm_wake_holds, 0, sizeof(s_vm_wake_holds));
    s_wake_changes_pairing = false;
    s_vm_wake_for_setup = atomic_load(&s_setup_gen);
    snprintf(s_session_vm, sizeof(s_session_vm), "vm-1");
    atomic_store(&s_vm_wake_vm, vm_wake_hash("vm-1"));
    s_link_session_retry_wait_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    atomic_store(&s_link_refresh_ended_s, 0);
    s_random = 0;
    s_ble_connected = s_gate_busy = s_task_create_fails = false;
    s_noise_running = true;
    s_issued_access = "access-2";
    s_issued_refresh = "refresh-2";
    s_now += 1000000000LL;
    boot();
    CHECK(s_boot_setup_complete && !strcmp(s_setup_stage, "done"), "fixture not paired");
    reset_counters();
}

static void expect_wifi_kept(const char *when) {
    for (size_t i = 0; i < sizeof(WIFI_KEYS) / sizeof(WIFI_KEYS[0]); i++) {
        CHECK(has(WIFI_KEYS[i]), "%s: Wi-Fi key %s was erased", when, WIFI_KEYS[i]);
    }
    CHECK(!strcmp(value_of("password"), "wifi-secret"), "%s: Wi-Fi password changed", when);
}

static void expect_wifi_gone(const char *when) {
    for (size_t i = 0; i < sizeof(WIFI_KEYS) / sizeof(WIFI_KEYS[0]); i++) {
        CHECK(!has(WIFI_KEYS[i]), "%s: Wi-Fi key %s survived", when, WIFI_KEYS[i]);
    }
}

static void expect_pairing_kept(const char *when) {
    for (size_t i = 0; i < sizeof(PAIRING_KEYS) / sizeof(PAIRING_KEYS[0]); i++) {
        CHECK(has(PAIRING_KEYS[i]), "%s: pairing key %s was erased", when, PAIRING_KEYS[i]);
    }
    CHECK(!strcmp(value_of("refresh_token"), "refresh-1"), "%s: refresh token changed", when);
    CHECK(has("setup_complete"), "%s: setup marker cleared", when);
}

static void expect_pairing_gone(const char *when) {
    for (size_t i = 0; i < sizeof(PAIRING_KEYS) / sizeof(PAIRING_KEYS[0]); i++) {
        CHECK(!has(PAIRING_KEYS[i]), "%s: pairing key %s survived", when, PAIRING_KEYS[i]);
    }
    CHECK(!has("setup_complete"), "%s: setup marker survived", when);
}

// The VM fetch is refused, forcing a refresh the token service refuses with a
// 401: the credential is dead. Unpair, forgetting the saved Wi-Fi as every
// unpair does, and stop asking.
static void revoked_refresh_unpairs_and_forgets_wifi(void) {
    paired_device();
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    vm_info_t vms[1];
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    CHECK(s_refreshes == 1, "refresh not attempted");
    expect_pairing_gone("refresh revoked");
    expect_wifi_gone("refresh revoked");
    CHECK(atomic_load(&s_token_revoked_reset_pending), "unpair not handed to the app task");
    CHECK(!atomic_load(&s_setup_reset_pending) && !atomic_load(&s_unpair_pending),
          "a revoked token asked for a factory reset or an owner unpair");
    CHECK(!strcmp(s_status, "auth_failed"), "status=%s", s_status);
    CHECK(s_owner_wipes == 1 && s_wipe_asked_paired, "a revoked token's unpair kept the owner's apps and files");
    CHECK(s_wifi_copy_forgets == 1, "a revoked token's unpair kept the Wi-Fi driver's or Muse's copy");
    // Nothing writes a network back before the deferred unpair's restart (a save already under way, say).
    CHECK(!config_set_str("ssid", "home"), "a network saved after a revoked token's unpair");

    app_tick();
    CHECK(s_disconnects == 1 && s_finished_resets == 1 && s_restarts == 1,
          "deferred unpair did not reset and restart");
    CHECK(s_owner_forgets == 1 && !s_history_saved, "deferred unpair kept the bonds, Muse settings or saved history");
    CHECK(s_owner_wipes == 3 && s_wipe_after_disconnect, "deferred unpair kept the owner's apps and files");
    CHECK(s_wifi_copy_forgets == 3, "deferred unpair kept the Wi-Fi driver's or Muse's copy");
    expect_pairing_gone("deferred unpair");
    expect_wifi_gone("deferred unpair");

    // Next boot: unpaired with no network, pairing open, and nothing left to retry.
    reset_counters();
    boot();
    CHECK(!s_boot_setup_complete && !s_boot_provisioned, "revoked device still paired");
    CHECK(s_windows_opened == 1, "pairing not reopened");
    CHECK(!s_base_url[0] && !s_noise_host[0], "endpoints restored without pairing");
    expect_wifi_gone("reboot after revocation");
    for (int i = 0; i < 5; i++) {
        s_now += VM_AUTH_REFRESH_MAX_INTERVAL_US;
        CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_FAILED, "fetch");
        CHECK(!ensure_access_token_ready_with_gate_held(true, false), "ensure");
        s_noise_running = false;
        app_tick();
    }
    CHECK(s_refreshes == 0 && s_mints == 0 && s_fetches == 0 && s_restarts == 0,
          "a dead token kept being retried");

    // Re-pairing brings its own network with the setup, and keeps it.
    s_ble_connected = true;
    put_saved_wifi();
    CHECK(config_mark_setup_staged(), "re-pair staged, as on_provision stages it");
    CHECK(accept_pairing_credentials("access-new", "refresh-new", "user2"), "re-pair");
    CHECK(complete_setup_and_stop_ble("provision", 7), "complete");
    CHECK(!has(SETUP_STAGED_KEY), "the staged mark outlived the commit");
    CHECK(has("setup_complete") && !strcmp(value_of("refresh_token"), "refresh-new"),
          "re-pair did not take");
    expect_wifi_kept("re-pair after revocation");
}

// An owner change's setup (its restart owed) whose sweep of what was written back since the wipe fails: no auth_ok. The
// commit reports failure, so the caller fails the setup (the restart would sweep again, taking what the new owner's
// phone wrote after its answer).
static void a_setup_whose_last_sweep_fails_sends_no_auth_ok(void) {
    paired_device();
    reset_counters();
    s_ble_connected = true;
    CHECK(config_clear_setup_complete() && config_mark_setup_staged(), "a setup staged on the unset gadget");
    CHECK(accept_pairing_credentials("access-new", "refresh-new", "user2"), "its pair");
    s_files_closed = true;   // an owner change: the restart is owed
    s_sweep_fails = true;
    int oks = s_auth_oks;
    CHECK(!complete_setup_and_stop_ble("provision", 7), "the last sweep failed: reported complete");
    CHECK(s_auth_oks == oks, "auth_ok went out before the last sweep held");
    s_sweep_fails = s_files_closed = false;
    s_ble_connected = false;
}

// While a re-setup's prompt is open the stored token is still the committed pairing's: its refusal unpairs it as any
// revoked token does (its networks with it, writes held until the restart) and hands the rest to the app task, never
// to a setup that may not run.
static void revoked_behind_a_resetup_prompt(void) {
    vm_info_t vms[1];
    paired_device();
    s_setup_stage = "confirm";
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    expect_pairing_gone("refresh revoked behind a re-setup prompt");
    expect_wifi_gone("refresh revoked behind a re-setup prompt");
    CHECK(s_wifi_copy_forgets == 1, "a revoked pairing behind a prompt kept the Wi-Fi copies");
    CHECK(atomic_load(&s_token_revoked_reset_pending), "a revoked pairing behind a prompt left to a setup");
    CHECK(!config_set_str("ssid", "home"), "a network saved after a revoked token's unpair (prompt)");
    atomic_store(&s_token_revoked_reset_pending, false);
    s_setup_stage = "done";
}

// A revoked token's deferred unpair that didn't go through (a write done by the time it looked, a passing storage
// error) stays queued and goes through on a later tick; one that never does stops retrying, the hold kept for the
// restart (whose boot refuses the token again).
static void a_revoked_tokens_unpair_is_tried_again(void) {
    vm_info_t vms[1];
    paired_device();
    reset_counters();
    s_wipe_unrecorded = true;   // nothing can be recorded for now: no erase
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    s_fetch_rc = s_refresh_rc = 0;
    CHECK(atomic_load(&s_token_revoked_reset_pending), "unpair not handed to the app task");
    app_tick();
    CHECK(has("access_token") && atomic_load(&s_token_revoked_reset_pending), "a deferred unpair that failed was dropped");
    s_wipe_unrecorded = false;
    app_tick();
    expect_pairing_gone("a revoked token's unpair, tried again");
    expect_wifi_gone("a revoked token's unpair, tried again");
    CHECK(s_restarts == 1 && !atomic_load(&s_token_revoked_reset_pending), "the retried unpair didn't finish");
    CHECK(config_resume_owner_reset(), "restart");

    paired_device();
    reset_counters();
    s_wipe_unrecorded = true;
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    s_fetch_rc = s_refresh_rc = 0;
    for (int i = 0; i < 200; i++) app_tick();   // past the longest wait, several times
    CHECK(has("access_token") && s_restarts == 0, "a deferred unpair that can't go through erased or restarted");
    CHECK(atomic_load(&s_token_revoked_reset_pending), "a deferred unpair that can't go through yet was given up");
    CHECK(!config_set_str("ssid", "home"), "writes open while a revoked pair waits for its unpair");
    s_wipe_unrecorded = false;
    for (int i = 0; i < 70 && s_restarts == 0; i++) app_tick();   // within the longest wait
    expect_pairing_gone("a deferred unpair, once it can");
    CHECK(s_restarts == 1, "the deferred unpair didn't finish once it could");
    CHECK(config_resume_owner_reset(), "restart");
}

// A revoked token's deferred unpair that couldn't run yet (the owner wipe not recorded), then a re-setup committing a
// newer pair: the unpair is for the pair that was refused, so the newer one stays.
static void a_revoked_unpair_never_erases_a_newer_pair(void) {
    vm_info_t vms[1];
    paired_device();
    reset_counters();
    s_wipe_unrecorded = true;
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    s_fetch_rc = s_refresh_rc = 0;
    s_wipe_unrecorded = false;
    CHECK(has("access_token") && atomic_load(&s_token_revoked_reset_pending), "fixture: unpair deferred, pair kept");
    s_refused_refresh_digest = 0;   // the setup generation alone tells (no refused token noted, as after a mint's)
    s_ble_connected = true;
    // As a setup over the old marker stages itself here (the staged commit's first-setup path).
    CHECK(config_clear_setup_complete() && config_mark_setup_staged(), "re-setup staged");
    CHECK(accept_pairing_credentials("access-newer", "refresh-newer", "user2"), "re-setup stores its pair");
    CHECK(complete_setup_and_stop_ble("provision", 7), "re-setup commits");
    app_tick();
    CHECK(!strcmp(value_of("refresh_token"), "refresh-newer") && has("setup_complete"),
          "a revoked token's unpair erased the newer pair a re-setup committed");
    CHECK(s_restarts == 0 && !atomic_load(&s_token_revoked_reset_pending), "the stale unpair ran or stayed queued");
    s_ble_connected = false;
}

// A reset whose last step (its record's own erase) fails: the pairing and networks are gone and writes held, so the
// gadget restarts, and boot finishes the rest.
static void a_reset_whose_record_stays_restarts(void) {
    paired_device();
    reset_counters();
    s_erase_fail_key = "owner_reset";
    on_unpair();
    s_erase_fail_key = NULL;
    CHECK(!strcmp(s_status, "error_storage"), "the late failure not reported: %s", s_status);
    CHECK(s_restarts == 1, "gone but not all of it, and no restart");
    boot();
    CHECK(!has("owner_reset") && !s_boot_setup_complete, "boot didn't finish the reset");
    expect_wifi_gone("a reset whose record stayed");
    // Its record stored, then every erase failed (the tokens still there): boot finishes it all the same.
    paired_device();
    reset_counters();
    s_erases_fail = true;
    on_unpair();
    s_erases_fail = false;
    CHECK(has("owner_reset") && has("access_token") && s_restarts == 1, "a reset with its record stored didn't restart");
    boot();
    CHECK(!has("owner_reset") && !s_boot_setup_complete, "boot didn't finish the recorded reset");
    expect_pairing_gone("a recorded reset, finished at boot");
}

// A boot finishing an unpair holds config writes until its restart: a writer already running at boot (the SDK-token
// console's network save, say) can't put a network back after the erase.
static void a_boot_unpair_holds_writes_until_its_restart(void) {
    paired_device();
    CHECK(config_erase_key("access_token") && config_erase_key("refresh_token"), "fixture");   // an unpair cut short
    reset_counters();
    s_restart_not_owed = true;   // nothing in RAM to restart for: the held writes are reason enough
    boot();
    s_restart_not_owed = false;
    expect_pairing_gone("a boot finishing an unpair");
    expect_wifi_gone("a boot finishing an unpair");
    CHECK(!config_set_str("ssid", "home"), "a network saved after a boot's unpair, before its restart");
    CHECK(s_restarts == 1, "a boot's unpair didn't restart");
    CHECK(config_resume_owner_reset(), "restart");
}

// A server unpair (node.unpaired) that couldn't erase yet is handed to the app task, never dropped.
static void a_server_unpair_that_failed_is_tried_again(void) {
    paired_device();
    reset_counters();
    s_wipe_unrecorded = true;
    ws_unpaired_task(NULL);
    s_wipe_unrecorded = false;
    CHECK(has("setup_complete") && atomic_load(&s_unpair_pending), "a failed server unpair was dropped");
    app_tick();
    expect_pairing_gone("a server unpair, tried again");
    expect_wifi_gone("a server unpair, tried again");
    CHECK(s_restarts == 1, "the retried server unpair didn't restart");
    CHECK(config_resume_owner_reset(), "restart");
}

// A revoked token's unpair whose networks' erase keeps failing: no record stored and not finished, so no restart; it
// stays queued with writes held. After a power cut, the boot's unpair fails the same way: it keeps running with writes
// held and no saved network joined, never restarting for it (no loop); the app task tries the erase again, and once
// it goes through, the one restart.
static void a_boot_whose_unpair_keeps_failing_never_loops(void) {
    vm_info_t vms[1];
    paired_device();
    reset_counters();
    s_erase_fail_key = "ssid";
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    s_fetch_rc = s_refresh_rc = 0;
    CHECK(!has("access_token") && !has("refresh_token") && has("setup_complete"), "fixture: tokens gone, marker left");
    for (int i = 0; i < 200; i++) app_tick();
    CHECK(s_restarts == 0 && atomic_load(&s_token_revoked_reset_pending), "a revoked unpair that can't finish restarted or was dropped");
    // A power cut; the boot after it: the same erase fails.
    atomic_store(&s_token_revoked_reset_pending, false);
    CHECK(config_resume_owner_reset(), "power cut");
    reset_counters();
    boot();
    CHECK(s_restarts == 0, "a boot whose unpair failed restarted (a loop)");
    CHECK(!config_set_str("ssid", "home"), "writes open after a boot's unpair that didn't finish");
    CHECK(atomic_load(&s_boot_unpair_pending), "the boot's unpair not handed to the app task");
    for (int i = 0; i < 200; i++) app_tick();
    CHECK(s_restarts == 0, "the app task restarted for an erase that keeps failing");
    s_erase_fail_key = NULL;
    for (int i = 0; i < 70 && s_restarts == 0; i++) app_tick();
    expect_wifi_gone("a boot's unpair, once the erase goes through");
    CHECK(!has("setup_complete") && s_restarts == 1 && !atomic_load(&s_boot_unpair_pending), "the boot's unpair didn't finish");
    CHECK(config_resume_owner_reset(), "restart");
}

// A boot's unpair (here of credentials with no node id) that fails, every erase or only its first: neither guessed
// at; writes stay held, no saved network is joined, nothing restarts, and the app task finishes it once it can.
static void a_boot_unpair_that_fails_is_held_and_finished(void) {
    for (int all = 0; all < 2; all++) {
        paired_device();
        CHECK(config_erase_key("node_id"), "fixture: set up before ids were stored");   // a boot unpair (#575's)
        CHECK(config_resume_owner_reset(), "fixture boot");
        reset_counters();
        if (all) s_erases_fail = true; else s_erase_fail_key = "access_token";
        boot();
        CHECK(has("access_token"), "fixture: its erase failed");
        CHECK(s_restarts == 0 && atomic_load(&s_boot_unpair_pending), "a boot's unpair that failed not handed on");
        CHECK(!config_set_str("username", "held"), "writes open after a boot's unpair that failed");
        s_erases_fail = false;
        s_erase_fail_key = NULL;
        for (int i = 0; i < 70 && s_restarts == 0; i++) app_tick();
        expect_pairing_gone("a boot's unpair that failed, finished");
        CHECK(s_restarts == 1 && !atomic_load(&s_boot_unpair_pending), "the boot's unpair didn't finish once it could");
        CHECK(config_resume_owner_reset(), "restart");
    }
}

// A factory reset on an unpaired gadget (its tokens long gone) whose record can't be written: nothing of it took, so
// it's tried again, never a restart that would lose it (the next boot would keep the networks).
static void a_reset_that_took_nothing_on_an_unpaired_gadget_is_never_lost(void) {
    paired_device();
    CHECK(config_erase_key("access_token") && config_erase_key("refresh_token") && config_erase_key("setup_complete"),
          "fixture: unpaired, its networks saved");
    CHECK(config_resume_owner_reset(), "fixture boot");
    reset_counters();
    atomic_store(&s_setup_reset_pending, true);
    s_nvs_fail_key = "owner_reset";
    app_tick();
    CHECK(s_restarts == 0 && atomic_load(&s_setup_reset_pending), "a factory reset that took nothing restarted (lost)");
    s_nvs_fail_key = NULL;
    for (int i = 0; i < 70 && s_restarts == 0; i++) app_tick();
    expect_wifi_gone("a factory reset, tried again");
    CHECK(s_restarts == 1, "the retried factory reset didn't finish");
    CHECK(config_resume_owner_reset(), "restart");
}

// A revoked token's deferred unpair whose check of the pair stored now can't read it: never an erase it can't check;
// tried again, and the pair refreshed since stays.
static void a_revoked_unpair_never_erases_a_pair_it_cant_read(void) {
    vm_info_t vms[1];
    paired_device();
    reset_counters();
    s_wipe_unrecorded = true;
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    s_fetch_rc = s_refresh_rc = 0;
    s_wipe_unrecorded = false;
    CHECK(config_set_token_pair("access-session", "refresh-session", 0), "the device session stores a refreshed pair");
    s_read_fails = "refresh_token";
    s_read_fails_times = 1;
    app_tick();
    s_read_fails = NULL;
    s_read_fails_times = 0;
    CHECK(!strcmp(value_of("refresh_token"), "refresh-session"), "a pair the unpair couldn't read was erased");
    CHECK(s_restarts == 0 && atomic_load(&s_token_revoked_reset_pending), "an unpair it couldn't check not tried again");
    for (int i = 0; i < 70 && atomic_load(&s_token_revoked_reset_pending); i++) app_tick();
    CHECK(!strcmp(value_of("refresh_token"), "refresh-session") && s_restarts == 0, "the refreshed pair erased");
    CHECK(config_set_str("username", "still-open"), "writes held for a pair that stays");

    // Nor one whose journal marker doesn't read: which pair is committed is unknown then, never the absent kept-aside
    // one (config_get_refresh_token(), as config_read_node_id()); tried again, and the pair refreshed since stays.
    paired_device();
    reset_counters();
    s_wipe_unrecorded = true;
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    s_fetch_rc = s_refresh_rc = 0;
    s_wipe_unrecorded = false;
    CHECK(config_set_token_pair("access-session", "refresh-session", 0), "the device session stores a refreshed pair");
    s_read_fails = "rp_open";
    s_read_fails_times = 1;
    app_tick();
    s_read_fails = NULL;
    s_read_fails_times = 0;
    for (int i = 0; i < 70 && atomic_load(&s_token_revoked_reset_pending); i++) app_tick();
    CHECK(!strcmp(value_of("refresh_token"), "refresh-session") && s_restarts == 0,
          "a refreshed pair erased behind a journal marker that didn't read");
    CHECK(config_set_str("username", "still-open"), "writes held for a pair that stays");

    // One that never reads it: a bounded number of tries, then writes held and the request dropped; no erase, no
    // restart, no loop.
    paired_device();
    reset_counters();
    s_wipe_unrecorded = true;
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    s_fetch_rc = s_refresh_rc = 0;
    s_wipe_unrecorded = false;
    s_read_fails = "refresh_token";
    s_read_fails_times = 0;   // every read
    for (int i = 0; i < 400; i++) app_tick();
    s_read_fails = NULL;
    CHECK(has("refresh_token") && s_restarts == 0, "a pair it never read was erased, or it restarted");
    CHECK(!atomic_load(&s_token_revoked_reset_pending), "an unpair that never reads the pair kept trying");
    CHECK(!config_set_str("username", "held"), "writes open after an unpair that never read the pair");
    CHECK(config_resume_owner_reset(), "restart");
}

static void put_device_key(void);

// A BLE unpair whose owner-data record can't be written: nothing erased, so no restart; writes held (nothing a phone
// or component saves meanwhile stays for the next owner) and the whole unpair queued until it goes through.
static void an_unpair_that_cant_record_is_held_and_queued(void) {
    paired_device();
    reset_counters();
    s_wipe_unrecorded = true;
    on_unpair();
    s_wipe_unrecorded = false;
    CHECK(has("access_token") && s_restarts == 0, "an unpair that couldn't record erased or restarted");
    CHECK(atomic_load(&s_unpair_pending), "an unpair that couldn't record was dropped");
    CHECK(!config_set_str("ssid", "saved-meanwhile"), "writes open after an unpair that couldn't record");
    for (int i = 0; i < 70 && s_restarts == 0; i++) app_tick();
    expect_pairing_gone("an unpair that couldn't record, queued and finished");
    expect_wifi_gone("an unpair that couldn't record, queued and finished");
    CHECK(s_restarts == 1, "the queued unpair didn't finish");
    CHECK(config_resume_owner_reset(), "restart");
}

// A revoked token's deferred unpair that found the refused pair: writes are held from that check, so a pair the
// device session tries to store while the erase runs is refused rather than erased with it.
static bool s_racing_pair_stored;
static void store_a_racing_pair(void) { s_racing_pair_stored = config_set_token_pair("access-race", "refresh-race", 0); }
static void a_revoked_unpair_holds_writes_from_its_check(void) {
    vm_info_t vms[1];
    paired_device();
    reset_counters();
    s_wipe_unrecorded = true;   // the immediate part can't run: writes stay open until the deferred check
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    s_fetch_rc = s_refresh_rc = 0;
    s_wipe_unrecorded = false;
    s_racing_pair_stored = false;
    s_on_owner_wipe = store_a_racing_pair;
    app_tick();
    s_on_owner_wipe = NULL;
    CHECK(!s_racing_pair_stored, "a pair stored between the deferred check and its erase");
    expect_pairing_gone("a revoked token's deferred unpair");
    CHECK(s_restarts == 1, "the deferred unpair didn't finish");
    CHECK(config_resume_owner_reset(), "restart");
}

// A failed setup's clean-up that finished earlier this boot, then an unpair whose record can't be written: nothing
// of the first counts for the second (no progress is guessed at), so it's queued again with writes held, never a
// restart that would lose it.
static void a_finished_reset_never_counts_for_the_next(void) {
    paired_device();
    CHECK(config_clear_failed_setup(), "a failed setup's clean-up, finished");
    nvs_put("access_token", "access-1");   // set up again since, as the fixture had it
    nvs_put("refresh_token", "refresh-1");
    nvs_put("setup_complete", "1");
    reset_counters();
    s_nvs_fail_key = "owner_reset";
    on_unpair();
    s_nvs_fail_key = NULL;
    CHECK(s_restarts == 0 && atomic_load(&s_unpair_pending), "an unpair with no record stored restarted (lost)");
    CHECK(!config_set_str("username", "held"), "writes open after an unpair that failed");
    for (int i = 0; i < 70 && s_restarts == 0; i++) app_tick();
    expect_pairing_gone("an unpair queued again");
    CHECK(s_restarts == 1, "the queued unpair didn't finish");
    CHECK(config_resume_owner_reset(), "restart");
}

// A revoked token's immediate erase that removed the access token but not (once) the refresh token: the deferred
// unpair compares the refresh token alone, finds the refused one, and finishes.
static void a_half_erased_revoked_pair_still_finishes(void) {
    vm_info_t vms[1];
    paired_device();
    reset_counters();
    s_erase_fail_key = "refresh_token";
    s_erase_fail_times = 1;
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    s_fetch_rc = s_refresh_rc = 0;
    CHECK(!has("access_token") && has("refresh_token"), "fixture: half erased");
    for (int i = 0; i < 70 && s_restarts == 0; i++) app_tick();
    expect_pairing_gone("a half-erased revoked pair");
    expect_wifi_gone("a half-erased revoked pair");
    CHECK(s_restarts == 1, "a half-erased revoked pair never finished");
    CHECK(config_resume_owner_reset(), "restart");
}

// A revoked token's unpair whose erase got through the endpoints but not the credentials: no record, not finished,
// so no restart (its boot would keep the pairing); queued with writes held until it finishes.
static void a_revoked_unpair_short_of_its_credentials_never_restarts(void) {
    vm_info_t vms[1];
    paired_device();
    reset_counters();
    s_erase_fail_key = "api_url_v2";
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    s_fetch_rc = s_refresh_rc = 0;
    for (int i = 0; i < 200; i++) app_tick();
    CHECK(has("access_token") && s_restarts == 0, "an unpair short of its credentials restarted");
    CHECK(atomic_load(&s_token_revoked_reset_pending), "an unpair short of its credentials dropped");
    s_erase_fail_key = NULL;
    for (int i = 0; i < 70 && s_restarts == 0; i++) app_tick();
    expect_pairing_gone("an unpair short of its credentials, finished");
    CHECK(s_restarts == 1, "it didn't finish once it could");
    CHECK(config_resume_owner_reset(), "restart");
}

// A boot finishing an unpair whose owner-data record can't be written: held and handed to the app task like any
// other failure (no saved network joined meanwhile), never left to run as set up.
static void a_boot_unpair_that_cant_record_is_held(void) {
    paired_device();
    CHECK(config_erase_key("access_token") && config_erase_key("refresh_token"), "fixture: an unpair cut short");
    CHECK(config_resume_owner_reset(), "fixture boot");
    reset_counters();
    s_wipe_unrecorded = true;
    boot();
    s_wipe_unrecorded = false;
    CHECK(s_restarts == 0 && atomic_load(&s_boot_unpair_pending), "a boot's unpair that can't record not handed on");
    CHECK(!config_set_str("ssid", "home"), "writes open after a boot's unpair that couldn't record");
    for (int i = 0; i < 70 && s_restarts == 0; i++) app_tick();
    expect_wifi_gone("a boot's unpair, recorded and finished");
    CHECK(s_restarts == 1, "the boot's unpair didn't finish");
    CHECK(config_resume_owner_reset(), "restart");
}

// A factory reset queued while a boot's unpair waits: the factory reset goes first (it covers the unpair), its
// device key with it.
static void a_queued_factory_reset_covers_a_boot_unpair(void) {
    paired_device();
    put_device_key();
    reset_counters();
    atomic_store(&s_boot_unpair_pending, true);
    atomic_store(&s_setup_reset_pending, true);
    app_tick();
    expect_pairing_gone("a factory reset over a boot's unpair");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_ABSENT, "a queued factory reset left the device key");
    CHECK(s_restarts == 1 && !atomic_load(&s_setup_reset_pending), "the factory reset didn't finish");
    atomic_store(&s_boot_unpair_pending, false);
    CHECK(config_resume_owner_reset(), "restart");
}

// A server unpair whose reset record can't be written: nothing of it took, so it's tried again, never a restart that
// would lose it (the next boot would keep the pairing and its networks).
static void a_server_unpair_that_took_nothing_is_never_lost(void) {
    paired_device();
    reset_counters();
    s_nvs_fail_key = "owner_reset";
    ws_unpaired_task(NULL);
    CHECK(s_restarts == 0, "a server unpair that took nothing restarted (lost)");
    CHECK(has("access_token") && atomic_load(&s_unpair_pending), "the server unpair dropped");
    s_nvs_fail_key = NULL;
    for (int i = 0; i < 70 && s_restarts == 0; i++) app_tick();
    expect_pairing_gone("a server unpair, tried again");
    expect_wifi_gone("a server unpair, tried again");
    CHECK(s_restarts == 1, "the retried server unpair didn't finish");
    CHECK(config_resume_owner_reset(), "restart");
}

// A revoked token's deferred unpair that couldn't run yet, then a refreshed pair stored without a setup (the device
// session's): not the refused pair, so it stays.
static void a_revoked_unpair_leaves_a_refreshed_pair(void) {
    vm_info_t vms[1];
    paired_device();
    reset_counters();
    s_wipe_unrecorded = true;
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    s_fetch_rc = s_refresh_rc = 0;
    s_wipe_unrecorded = false;
    CHECK(atomic_load(&s_token_revoked_reset_pending), "fixture: unpair deferred");
    CHECK(config_set_token_pair("access-session", "refresh-session", 0), "the device session stores a refreshed pair");
    app_tick();
    CHECK(!strcmp(value_of("refresh_token"), "refresh-session") && has("setup_complete"),
          "a revoked token's unpair erased a pair refreshed since");
    CHECK(s_restarts == 0 && !atomic_load(&s_token_revoked_reset_pending), "the stale unpair ran or stayed queued");
    CHECK(config_set_str("username", "still-open"), "writes held for a pair that stays");
}

// A revoked token's unpair that a write held off (its writes held, its tokens still there), whose deferred part then
// keeps failing: it's tried again with a growing wait, never given up and never a restart for the failure, and goes
// through once it can.
static void revoke_during_a_write(void) {
    vm_info_t vms[1];
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    s_fetch_rc = s_refresh_rc = 0;
}
static void a_held_gadgets_deferred_unpair_keeps_trying(void) {
    paired_device();
    reset_counters();
    s_on_set_key = "wifi_others";
    s_on_set = revoke_during_a_write;
    CHECK(config_set_str("wifi_others", "[]"), "the write admitted before the hold lands");
    CHECK(has("access_token") && !config_set_str("ssid", "home"), "fixture: tokens kept, writes held");
    s_wipe_unrecorded = true;   // the deferred part keeps failing: tried again, never given up
    for (int i = 0; i < 200; i++) app_tick();
    CHECK(s_restarts == 0 && atomic_load(&s_token_revoked_reset_pending), "a failing deferred unpair given up or restarted");
    s_wipe_unrecorded = false;
    for (int i = 0; i < 70 && s_restarts == 0; i++) app_tick();
    expect_pairing_gone("a held gadget's deferred unpair, once it can");
    CHECK(s_restarts == 1, "writes held, and the unpair never finished: %d", s_restarts);
    CHECK(config_resume_owner_reset(), "restart");
}

// A deferred unpair that fails is queued again, not dropped; one that keeps failing once the pairing is gone (a
// revoked token's, erased at once) restarts, since writes stay held until a restart and nothing else would ask again.
static void a_deferred_reset_is_never_lost(void) {
    paired_device();
    reset_counters();
    atomic_store(&s_setup_reset_pending, true);
    atomic_store(&s_unpair_pending, true);
    s_wipe_unrecorded = true;
    app_tick();
    CHECK(has("setup_complete") && atomic_load(&s_setup_reset_pending) && atomic_load(&s_unpair_pending),
          "a deferred reset that failed was dropped, or what it covered");
    s_wipe_unrecorded = false;
    app_tick();
    expect_pairing_gone("a deferred reset, tried again");
    CHECK(s_restarts == 1 && !atomic_load(&s_setup_reset_pending), "the deferred reset didn't finish");
    atomic_store(&s_unpair_pending, false);   // covered by the reset (the restart ends the loop)
    CHECK(config_resume_owner_reset(), "restart");

    vm_info_t vms[1];
    paired_device();
    reset_counters();
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    s_fetch_rc = s_refresh_rc = 0;
    expect_pairing_gone("revoked, erased at once");
    s_wipe_unrecorded = true;   // the deferred part keeps failing: tried again, never given up, never a restart
    for (int i = 0; i < 200; i++) app_tick();
    CHECK(s_restarts == 0 && atomic_load(&s_token_revoked_reset_pending), "a failing deferred unpair given up or restarted");
    s_wipe_unrecorded = false;
    for (int i = 0; i < 70 && s_restarts == 0; i++) app_tick();
    CHECK(s_restarts == 1, "the deferred unpair didn't finish once it could: %d", s_restarts);
    CHECK(config_resume_owner_reset(), "restart");
}

// An unpair a power cut stopped, from firmware before every unpair forgot Wi-Fi (its record says "keep_wifi"): boot
// finishes it with the networks too, the Wi-Fi driver's and Muse's copies first.
static void an_older_firmwares_unpair_cut_short_forgets_wifi(void) {
    paired_device();
    nvs_put("owner_reset", "keep_wifi");
    reset_counters();
    s_boot_copy_forgets = 0;
    boot();
    CHECK(s_boot_copy_forgets == 1, "the Wi-Fi driver's or Muse's copies kept");
    expect_pairing_gone("an older firmware's unpair cut short");
    expect_wifi_gone("an older firmware's unpair cut short");
    CHECK(!has("owner_reset"), "its record kept");
    // A boot with nothing to finish leaves the copies alone.
    paired_device();
    s_boot_copy_forgets = 0;
    boot();
    CHECK(s_boot_copy_forgets == 0, "a boot with no unpair to finish forgot the Wi-Fi copies");
}

// A Wi-Fi write already under way (a proxy save, outside the setup gate) when the token is revoked: nothing is erased
// under it, the deferred unpair waits for it (a later tick), then erases everything, what it wrote included.
static void revoke_and_tick_during_a_write(void) {
    vm_info_t vms[1];
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    CHECK(has("access_token") && has("setup_complete"), "a revoked token's unpair erased under a write");
    app_tick();
    CHECK(has("access_token") && has("setup_complete"), "the deferred unpair erased under a write");
    CHECK(atomic_load(&s_token_revoked_reset_pending), "the deferred unpair gave up while a write was under way");
}
static void revoked_while_a_wifi_write_is_under_way(void) {
    paired_device();
    reset_counters();
    s_on_set_key = "wifi_others";
    s_on_set = revoke_and_tick_during_a_write;
    CHECK(config_set_str("wifi_others", "[{\"ssid\":\"office\"}]"), "the write admitted before the hold lands");
    CHECK(!s_on_set, "the write never reached NVS");
    CHECK(has("wifi_others") && !config_set_str("ssid", "home"), "writes not held after the revocation");
    app_tick();
    expect_pairing_gone("revoked during a write");
    expect_wifi_gone("revoked during a write");
    CHECK(s_restarts == 1 && !atomic_load(&s_token_revoked_reset_pending), "the deferred unpair didn't finish");
    CHECK(config_device_key_state() != CONFIG_DEVICE_KEY_UNUSABLE, "the deferred unpair broke the device key");
    s_fetch_rc = s_refresh_rc = 0;
    CHECK(config_resume_owner_reset(), "restart");
}

static void revoked_mint_unpairs_and_forgets_wifi(void) {
    // An access token stored without a refresh token is minted into a pair.
    paired_device();
    CHECK(config_erase_key("refresh_token"), "fixture");
    s_mint_rc = VM_API_ERR_REVOKED;
    CHECK(!ensure_access_token_ready_with_gate_held(false, true), "mint reported ok");
    CHECK(s_mints == 1 && !has("access_token") && !has("setup_complete"),
          "revoked mint source kept");
    expect_wifi_gone("mint revoked");
    CHECK(atomic_load(&s_token_revoked_reset_pending), "unpair not handed to the app task");

    // A legacy auth_token is migrated the same way.
    paired_device();
    CHECK(config_erase_key("access_token") && config_erase_key("refresh_token"), "fixture");
    nvs_put("auth_token", "legacy");
    s_mint_rc = VM_API_ERR_REVOKED;
    CHECK(!ensure_access_token_ready_with_gate_held(false, true), "mint reported ok");
    CHECK(!has("auth_token") && !has("setup_complete"), "revoked legacy token kept");
    expect_wifi_gone("legacy mint revoked");
    CHECK(atomic_load(&s_token_revoked_reset_pending), "unpair not handed to the app task");
}

// A 403 on the refresh does not prove the credential is dead: keep everything
// and back off, on the refusal's own clock.
static void refused_refresh_keeps_everything_and_backs_off(void) {
    paired_device();
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_AUTH;
    vm_info_t vms[1];
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    CHECK(s_refreshes == 1, "refresh not attempted");
    expect_pairing_kept("refresh refused");
    expect_wifi_kept("refresh refused");
    CHECK(!atomic_load(&s_unpair_pending) && !atomic_load(&s_setup_reset_pending)
          && !atomic_load(&s_token_revoked_reset_pending), "a 403 asked for a reset");
    CHECK(s_vm_auth_refusals == 1, "refusal not counted for backoff");
    app_tick();
    CHECK(s_restarts == 0 && s_disconnects == 0, "a 403 reset the device");

    // Inside the backoff (Muse reconnects at least every minute) the refresh
    // endpoint isn't asked again...
    s_now += 30 * 1000000LL;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    CHECK(s_refreshes == 1, "refresh not paced by the backoff");
    // ...and once it has passed, a second refusal widens it.
    s_now += VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    fetch_vms_with_refresh_with_gate_held(vms, 1);
    CHECK(s_refreshes == 2, "refresh not retried after the backoff");
    CHECK(s_vm_auth_refusals == 2
          && s_vm_auth_refresh_interval_us == 2 * VM_AUTH_REFRESH_RETRY_INTERVAL_US,
          "backoff did not widen");
    expect_pairing_kept("refused twice");

    // The service recovers: the token is accepted and the backoff resets.
    s_now += 2 * VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    s_refresh_rc = 0;
    s_fetch_rc = 0;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == 1, "fetch");
    CHECK(s_vm_auth_refusals == 0 && !s_last_vm_auth_refusal_us, "backoff not reset");
    expect_wifi_kept("recovered");
}

// A refresh the token service may have used with no answer kept (VM_API_ERR_UNANSWERED): it takes that refresh
// token once more, never twice, so the pair stays as it is, nothing unpairs, and the token goes again only after the
// refusal backoff, even for a rejected access token (sent again at once, on the link that just lost an answer, a
// second lost answer would end the pairing).
static void an_unanswered_refresh_keeps_the_pair_and_goes_again_later(void) {
    paired_device();
    s_vm_auth_refusals = 0;
    s_last_vm_auth_refusal_us = 0;
    s_vm_auth_refresh_interval_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    vm_info_t vms[1];
    int before = s_refreshes;
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_UNANSWERED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    CHECK(s_refreshes == before + 1, "refresh not attempted");
    CHECK(!atomic_load(&s_token_rotation_in_flight), "the refresh still counts as under way");
    expect_pairing_kept("unanswered refresh");
    expect_wifi_kept("unanswered refresh");
    CHECK(!atomic_load(&s_unpair_pending) && !atomic_load(&s_token_revoked_reset_pending)
          && !atomic_load(&s_setup_reset_pending), "an unanswered refresh asked for a reset");

    // The heartbeat comes back within seconds: the same refresh token doesn't go again yet.
    s_now += 5 * 1000000LL;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    CHECK(s_refreshes == before + 1, "an unanswered refresh was sent again at once");
    expect_pairing_kept("held");

    // Past the backoff it goes once more, which the token service takes: the new pair is stored.
    s_now += VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    s_refresh_rc = 0;
    s_issued_access = "access-u";
    s_issued_refresh = "refresh-u";
    CHECK(ensure_access_token_ready_with_gate_held(true, false), "the later refresh");
    CHECK(s_refreshes == before + 2, "not sent after the backoff");
    CHECK(!strcmp(value_of("refresh_token"), "refresh-u") && !strcmp(value_of("access_token"), "access-u"),
          "the rotated pair wasn't stored");
    CHECK(!atomic_load(&s_token_rotation_in_flight), "the stored refresh still counts as under way");
    s_issued_access = "access-2";
    s_issued_refresh = "refresh-2";
    s_fetch_rc = s_refresh_rc = 0;
}

// The token service has taken the refresh token a refreshed pair replaces: a write of the new pair that fails never
// erases what's stored. The refresh token goes first, so what's left is the old pair (its token taken once more), or
// the new refresh token beside the old access token, which the next refresh replaces; never neither.
static void a_refreshed_pair_that_cant_be_stored_keeps_what_still_works(void) {
    for (int fail_refresh = 0; fail_refresh < 2; fail_refresh++) {
        paired_device();
        s_vm_auth_refusals = 0;
        s_last_vm_auth_refusal_us = 0;
        s_refresh_rc = 0;
        s_issued_access = "access-n";
        s_issued_refresh = "refresh-n";
        s_nvs_fail_key = fail_refresh ? "refresh_token" : "access_token";
        CHECK(!ensure_access_token_ready_with_gate_held(true, false), "a pair not stored reported stored");
        s_nvs_fail_key = NULL;
        CHECK(has("refresh_token") && has("access_token"), "%s refused: the stored pair was erased",
              fail_refresh ? "refresh_token" : "access_token");
        CHECK(!strcmp(value_of("refresh_token"), fail_refresh ? "refresh-1" : "refresh-n"),
              "refresh token kept: %s", value_of("refresh_token"));
        CHECK(!strcmp(value_of("access_token"), "access-1"), "access token kept: %s", value_of("access_token"));
        CHECK(has("setup_complete") && !atomic_load(&s_unpair_pending), "a failed write unpaired");
        expect_wifi_kept("refreshed pair not stored");
    }
    s_issued_access = "access-2";
    s_issued_refresh = "refresh-2";
}

static void transient_failures_change_nothing(void) {
    paired_device();
    vm_info_t vms[1];
    s_fetch_rc = VM_API_ERR_FAILED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_FAILED, "fetch rc");
    CHECK(s_refreshes == 0, "a network failure must not force a refresh");

    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_FAILED;
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    CHECK(s_refreshes == 1, "refresh not attempted");
    CHECK(s_vm_auth_refusals == 0, "a 5xx counted as a refusal");
    CHECK(!atomic_load(&s_unpair_pending) && !atomic_load(&s_token_revoked_reset_pending), "a 5xx asked for an unpair");
    expect_pairing_kept("refresh network failure");
    expect_wifi_kept("refresh network failure");

    // The heartbeat's proactive refresh keeps the working token whatever the
    // refresh says, a 401 included: nothing has refused the access token.
    int results[] = {VM_API_ERR_AUTH, VM_API_ERR_REVOKED, VM_API_ERR_FAILED};
    for (size_t i = 0; i < sizeof(results) / sizeof(results[0]); i++) {
        s_now += (int64_t)CONFIG_HOMEHUB_TOKEN_REFRESH_INTERVAL_DAYS * 24 * 3600 * 1000000LL;
        s_refresh_rc = results[i];
        int before = s_refreshes;
        CHECK(ensure_access_token_ready_with_gate_held(false, true), "stale token not kept");
        CHECK(s_refreshes == before + 1, "proactive refresh not attempted");
        CHECK(!atomic_load(&s_unpair_pending) && !atomic_load(&s_token_revoked_reset_pending), "proactive refresh asked for an unpair");
        expect_pairing_kept("proactive refresh refused");
    }
}

static void refused_mint_keeps_its_token_and_backs_off(void) {
    paired_device();
    CHECK(config_erase_key("refresh_token"), "fixture");
    s_mint_rc = VM_API_ERR_AUTH;
    CHECK(!ensure_access_token_ready_with_gate_held(false, true), "mint reported ok");
    CHECK(s_mints == 1 && has("access_token") && has("setup_complete"),
          "a 403 mint erased its source token");
    CHECK(!atomic_load(&s_unpair_pending) && !atomic_load(&s_token_revoked_reset_pending), "a 403 mint asked for an unpair");
    // The heartbeat calls back within seconds: no new mint until the backoff ends.
    s_now += 5 * 1000000LL;
    CHECK(!ensure_access_token_ready_with_gate_held(false, true), "backoff");
    CHECK(s_mints == 1, "mint retried inside the refusal backoff");
    s_now += VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    s_mint_rc = 0;
    CHECK(ensure_access_token_ready_with_gate_held(false, true), "mint after backoff");
    CHECK(s_mints == 2 && !strcmp(value_of("refresh_token"), "refresh-2"), "minted pair");
    expect_wifi_kept("mint");
}

// The refresh scheduler (the tunnel's auth-failure path, and Link's retry
// while disconnected) stamps its attempt just before its worker runs. The
// refusal backoff must not read that stamp as a refusal, or every scheduled
// refresh would skip itself once one refusal had been counted.
static void scheduled_refresh_is_not_blocked_by_its_own_stamp(void) {
    paired_device();
    // The refresh succeeds but returns a token every endpoint rejects.
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = 0;
    schedule_vm_auth_refresh();
    CHECK(s_tasks_started == 1 && s_fetches == 2 && s_refreshes == 1,
          "first scheduled refresh: tasks=%d fetches=%d refreshes=%d",
          s_tasks_started, s_fetches, s_refreshes);
    CHECK(s_vm_auth_refusals == 1, "dead token not counted");

    // Too soon: the scheduler's floor holds it back.
    s_now += VM_AUTH_REFRESH_RETRY_INTERVAL_US / 2;
    schedule_vm_auth_refresh();
    CHECK(s_tasks_started == 1, "refresh not paced");

    // Once the floor has passed, the worker refreshes again.
    s_now += VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    schedule_vm_auth_refresh();
    CHECK(s_tasks_started == 2, "refresh not scheduled after the floor");
    CHECK(s_refreshes == 2, "scheduled refresh skipped by its own attempt stamp");
    CHECK(s_vm_auth_refusals == 2, "second dead token not counted");

    // The token service mends: the next scheduled refresh recovers.
    s_now += 2 * VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    s_issued_access = "access-3";
    int fetches = s_fetches;
    s_fetch_rc = 0;
    schedule_vm_auth_refresh();
    CHECK(s_tasks_started == 3 && s_fetches == fetches + 1 && s_connects == 1,
          "recovered fetch did not connect");
    CHECK(s_vm_auth_refusals == 0, "backoff not reset");
    expect_wifi_kept("scheduled refresh");
}

// The same through a 403: refused, then refused again once the backoff ends,
// then accepted, all driven by schedule_vm_auth_refresh().
static void scheduled_refresh_retries_a_refusal_after_its_backoff(void) {
    paired_device();
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_AUTH;
    schedule_vm_auth_refresh();
    CHECK(s_refreshes == 1 && s_vm_auth_refusals == 1, "first refusal");
    s_now += VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    schedule_vm_auth_refresh();
    CHECK(s_tasks_started == 2 && s_refreshes == 2, "refusal not retried after its backoff");
    CHECK(s_vm_auth_refusals == 2, "second refusal not counted");
    s_now += s_vm_auth_refresh_interval_us;
    s_refresh_rc = 0;
    s_fetch_rc = 0;
    schedule_vm_auth_refresh();
    CHECK(s_tasks_started == 3 && s_connects == 1 && s_vm_auth_refusals == 0, "recovery");
    expect_wifi_kept("scheduled 403");
}

// Link builds retry a paired device's VM session from the heartbeat when it
// isn't running (Muse keeps its own session), paced by the scheduler.
static void link_heartbeat_retries_a_disconnected_pairing(void) {
    paired_device();
    s_noise_running = false;
    s_fetch_rc = VM_API_ERR_FAILED;
    app_tick();
    app_tick();
#if MUSE_BUILD
    CHECK(s_tasks_started == 0, "Muse heartbeat scheduled a Link refresh");
#else
    CHECK(s_tasks_started == 1 && s_fetches == 1, "heartbeat retry: tasks=%d fetches=%d",
          s_tasks_started, s_fetches);
    // A fetch that succeeds but lists no VM accepts the credentials, which
    // clears the scheduler's floor: the retry keeps its own.
    s_now += VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    s_fetch_rc = 0;
    s_fetch_vm_count = 0;
    app_tick();
    CHECK(s_tasks_started == 2 && s_fetches == 2 && s_connects == 0, "empty list retry");
    for (int i = 0; i < 6; i++) {
        s_now += 5 * 1000000LL;
        app_tick();
    }
    CHECK(s_fetches == 2, "heartbeat refetched every tick after an empty list: %d", s_fetches);
    s_now += VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    s_fetch_vm_count = 1;
    app_tick();
    CHECK(s_tasks_started == 3 && s_connects == 1, "heartbeat retry did not reconnect");
    // Not while unpaired: nothing to retry.
    CHECK(clear_setup_credentials(SETUP_RESET_UNPAIR), "unpair");
    s_now += VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    app_tick();
    CHECK(s_tasks_started == 3, "heartbeat retried an unpaired device");
#endif
}

// Devices that lose a server together don't come back together: each backoff
// that reaches Muse's servers is its interval plus a random part of its
// quarter, never shorter.
static void server_backoffs_are_spread(void) {
    paired_device();
    s_random = 7000;   // ms, under a quarter of each interval below
    note_vm_credentials_refused();
    CHECK(s_vm_auth_refresh_interval_us == VM_AUTH_REFRESH_RETRY_INTERVAL_US + 7000000LL,
          "refusal backoff: %lld", (long long)s_vm_auth_refresh_interval_us);
    note_vm_credentials_refused();   // the step doubles; the spread is drawn again
    CHECK(s_vm_auth_refresh_interval_us == 2 * VM_AUTH_REFRESH_RETRY_INTERVAL_US + 7000000LL,
          "second refusal backoff: %lld", (long long)s_vm_auth_refresh_interval_us);
    note_vm_credentials_accepted();

    note_bound_vm_unavailable_with_gate_held();
    CHECK(s_bound_vm_retry_at_us == s_now + BOUND_VM_RETRY_MIN_INTERVAL_US + 7000000LL,
          "bound VM retry: %lld", (long long)(s_bound_vm_retry_at_us - s_now));
    CHECK(s_bound_vm_retry_interval_us == 2 * BOUND_VM_RETRY_MIN_INTERVAL_US, "the step itself is not spread");
    note_bound_vm_connected_with_gate_held();

    // Whatever is drawn, a wait is its interval at least and a quarter more at most.
    static const uint32_t draws[] = {0, 1, 14999, 15000, 15001, 123456789u, UINT32_MAX};
    for (size_t i = 0; i < sizeof(draws) / sizeof(draws[0]); i++) {
        s_random = draws[i];
        int64_t wait = jittered_us(VM_AUTH_REFRESH_RETRY_INTERVAL_US);
        CHECK(wait >= VM_AUTH_REFRESH_RETRY_INTERVAL_US
              && wait <= VM_AUTH_REFRESH_RETRY_INTERVAL_US * 5 / 4, "draw %zu: %lld", i, (long long)wait);
    }
    CHECK(jittered_us(VM_AUTH_REFRESH_MAX_INTERVAL_US) <= VM_AUTH_REFRESH_MAX_INTERVAL_US * 5 / 4, "the longest");

#if !MUSE_BUILD
    // Link's heartbeat retry of a missing session draws its next wait the same way.
    paired_device();
    s_noise_running = false;
    s_fetch_rc = VM_API_ERR_FAILED;
    s_random = 7000;
    app_tick();
    int started = s_tasks_started;
    s_now += VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    app_tick();
    CHECK(s_tasks_started == started, "heartbeat retried inside its spread wait");
    s_now += 7000000LL;
    app_tick();
    CHECK(s_tasks_started == started + 1, "heartbeat did not retry after its spread wait");
#endif
    s_random = 0;
}

// In an outage a failing attempt (fetch timeouts) can outlast its backoff: the
// next retry waits from the attempt's end, or the spread is lost and the next
// heartbeat retries at once.
static void put_device_key(void);
static void retries_wait_from_a_slow_attempts_end(void) {
    paired_device();
    put_device_key();   // the bound VM retry is a keyed device's
    s_fetch_rc = VM_API_ERR_FAILED;
    s_fetch_takes_us = 4 * 15 * 1000000LL;   // four timed-out fetches

    // A keyed device's bound VM retry, on both builds.
    s_bound_vm_retry_interval_us = BOUND_VM_RETRY_MIN_INTERVAL_US;
    s_bound_vm_retry_at_us = s_now;
    retry_bound_vm_if_due_with_gate_held();
    int fetched = s_fetches;
    CHECK(fetched > 0, "bound VM retry did not fetch");
    s_now += 1000000LL;
    retry_bound_vm_if_due_with_gate_held();
    CHECK(s_fetches == fetched, "bound VM retried right after a slow failing attempt");
    s_now += BOUND_VM_RETRY_MIN_INTERVAL_US;
    retry_bound_vm_if_due_with_gate_held();
    CHECK(s_fetches > fetched, "bound VM never retried");
    note_bound_vm_connected_with_gate_held();

#if MUSE_BUILD
    // Muse keeps its own session from the heartbeat.
    s_noise_running = true;
    app_tick();   // a running session resets the keeper's backoff
    s_noise_running = false;
    fetched = s_fetches;
    app_tick();
    CHECK(s_fetches > fetched, "Muse did not try its VM session");
    fetched = s_fetches;
    s_now += 1000000LL;
    app_tick();
    CHECK(s_fetches == fetched, "Muse retried at once after a slow failing attempt");
    s_now += MUSE_VM_RETRY_MIN_US;
    app_tick();
    CHECK(s_fetches > fetched, "Muse never retried");
#else
    // Link's heartbeat asks for a refresh, which fails slowly.
    s_noise_running = false;
    int started = s_tasks_started;
    app_tick();
    CHECK(s_tasks_started == started + 1, "Link heartbeat did not retry");
    s_now += 1000000LL;
    app_tick();
    CHECK(s_tasks_started == started + 1, "Link retried at once after a slow failing refresh");
    s_now += VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    app_tick();
    CHECK(s_tasks_started == started + 2, "Link never retried");
#endif
    s_fetch_takes_us = 0;
}

// device.list_vms answers from a task of its own, never on the Link session's
// task, where commands arrive and which a 15 s watchdog panics on the gadget
// profiles: a request's timeout bounds each read, not the request. Its fetch,
// and the refresh a refused token needs, share a budget so it answers promptly.
static void list_vms_answers_off_the_session_task(void) {
    paired_device();
    s_fetch_budget_ms = s_refresh_budget_ms = 0;
    int takes = s_gate_takes, gives = s_gate_gives;
    cJSON *answer = list_vms_command("req-1", 7);
    CHECK(answer && cJSON_IsTrue(cJSON_GetObjectItem(answer, "_async")), "list_vms answered on the session task");
    cJSON_Delete(answer);
    CHECK(s_tasks_started == 1, "no task of its own: %d", s_tasks_started);
    cJSON *payload = s_sent_result ? cJSON_GetObjectItem(s_sent_result, "payload") : NULL;
    cJSON *vms = payload ? cJSON_GetObjectItem(payload, "vms") : NULL;   // link.result carries only the payload
    CHECK(s_sent_result && cJSON_IsTrue(cJSON_GetObjectItem(s_sent_result, "ok"))
          && vms && vms->child && !vms->child->next, "the late answer has no VMs");
    CHECK(!strcmp(s_sent_request_id, "req-1") && s_sent_generation == 7, "answered %s/%llu",
          s_sent_request_id, (unsigned long long)s_sent_generation);
    CHECK(s_gate_takes - takes == 1 && s_gate_gives - gives == 1, "the operation gate kept");
    CHECK(s_fetch_budget_ms > 0, "the fetch ran without a budget");
    CHECK(s_budget_ms == 0, "the budget outlived the command");

    // A refused token: the refresh and the second fetch share it.
    paired_device();
    s_fetch_budget_ms = s_refresh_budget_ms = 0;
    s_fetch_rc = VM_API_ERR_AUTH;
    answer = list_vms_command("req-2", 8);
    cJSON_Delete(answer);
    CHECK(s_sent_result && !cJSON_IsTrue(cJSON_GetObjectItem(s_sent_result, "ok")), "a refused fetch listed VMs");
    CHECK(s_refreshes == 1 && s_refresh_budget_ms == s_fetch_budget_ms && s_fetch_budget_ms > 0,
          "refresh budget %u ms, fetch %u ms", (unsigned)s_refresh_budget_ms, (unsigned)s_fetch_budget_ms);

    // No memory for a task: it says so, and fetches nothing on the session's task.
    paired_device();
    s_task_create_fails = true;
    takes = s_gate_takes; gives = s_gate_gives;
    answer = list_vms_command("req-3", 9);
    cJSON *error = answer ? cJSON_GetObjectItem(answer, "error") : NULL;
    cJSON *code = error ? cJSON_GetObjectItem(error, "code") : NULL;
    CHECK(answer && !cJSON_IsTrue(cJSON_GetObjectItem(answer, "ok")) && cJSON_IsString(code)
          && !strcmp(code->valuestring, "out_of_memory"), "no task, yet an answer other than out_of_memory");
    cJSON_Delete(answer);
    CHECK(s_fetches == 0 && s_refreshes == 0, "fetched on the session's task: %d", s_fetches);
    CHECK(s_gate_takes - takes == 1 && s_gate_gives - gives == 1, "the operation gate kept");
    s_task_create_fails = false;

    // Busy: says so at once.
    s_gate_busy = true;
    answer = list_vms_command("req-4", 10);
    CHECK(answer && !cJSON_IsTrue(cJSON_GetObjectItem(answer, "ok")), "busy listed VMs");
    cJSON_Delete(answer);
    s_gate_busy = false;
    cJSON_Delete(s_sent_result);
    s_sent_result = NULL;
}

// The device key and its VM binding: an owner unpair or factory reset clears
// them; a revoked token, an unauthenticated server signal, never does.
static void put_device_key(void) {
    device_key_binding_t binding;
    memset(&binding, 0x11, sizeof(binding));
    snprintf(binding.vm_id, sizeof(binding.vm_id), "%s", "vm-1");
    binding.vm_kind = DEVICE_VM_KIND_ATTESTED;
    snprintf(binding.vm_kind_name, sizeof(binding.vm_kind_name), "%s", "attested");
    CHECK(config_set_device_key(&binding), "device key fixture");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT, "device key fixture");
}

static void device_key_follows_only_owner_resets(void) {
    paired_device();
    put_device_key();
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    vm_info_t vms[1];
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) == VM_API_ERR_AUTH, "fetch rc");
    app_tick();
    expect_pairing_gone("revoked token with a device key");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT,
          "a revoked token erased the device key");

    paired_device();
    put_device_key();
    on_unpair();
    expect_wifi_gone("BLE unpair with a device key");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_ABSENT,
          "BLE unpair kept the device key");

    paired_device();
    put_device_key();
    on_button_long_press();
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_ABSENT,
          "factory reset kept the device key");

    // Boot cleanup is housekeeping, not an owner reset.
    paired_device();
    put_device_key();
    CHECK(config_erase_key("ssid"), "fixture");
    CHECK(config_erase_key("setup_complete"), "fixture");
    reset_counters();
    boot();
    CHECK(!s_boot_provisioned, "partial setup kept");
    CHECK(config_device_key_state() == CONFIG_DEVICE_KEY_PRESENT,
          "boot cleanup erased the device key");
}

// Every unpair forgets the saved Wi-Fi with the pairing, whichever path asks: the owner's networks never stay for
// whoever has the device next. Only a failed setup's clean-up keeps the network that setup saved.
static void explicit_unpairs_forget_wifi(void) {
    paired_device();
    on_unpair();
    CHECK(s_disconnects == 1 && s_finished_resets == 1, "BLE unpair did not reset");
    CHECK(s_owner_forgets == 1 && !s_history_saved, "BLE unpair kept the bonds or saved history");
    CHECK(s_wifi_copy_forgets == 2, "BLE unpair kept the Wi-Fi driver's or Muse's copy");
    // Nothing the last owner's settings left in RAM for a new one: a restart before one can set the gadget up.
    CHECK(s_restarts == 1 && s_windows_opened == 0, "BLE unpair took a new owner without a restart");
    CHECK(s_owner_wipes == 2 && s_wipe_asked_paired && s_wipe_after_disconnect && s_late_after_disconnect,
          "BLE unpair kept the owner's apps and files");
    expect_pairing_gone("BLE unpair");
    expect_wifi_gone("BLE unpair");

    // The passcode, face or bonds not erased once the pairing has gone: an error, and a restart all the same (writes
    // are held until then), so the gadget comes back unpaired, ready to be set up, and that boot finishes the rest.
    paired_device();
    s_passcode_fails = true;
    on_unpair();
    s_passcode_fails = false;
    CHECK(!strcmp(s_status, "error_storage") && s_restarts == 1, "a late clean-up error left the gadget frozen");
    expect_pairing_gone("BLE unpair, late clean-up error");

    // A token-only gadget's mark that it skipped Wi-Fi goes with the pairing and the Wi-Fi saved since, and the boot
    // after its restart opens pairing with nothing left.
    paired_device();
    CHECK(config_mark_wifi_skipped(), "fixture");
    on_unpair();
    CHECK(!config_wifi_skipped(), "an unpair kept a token-only setup's Wi-Fi mark");
    boot();
    expect_wifi_gone("token-only unpair, then boot");

    paired_device();
    ws_unpaired_task(NULL);
    CHECK(s_restarts == 1, "node.unpaired did not restart");
    CHECK(s_owner_forgets == 1 && !s_history_saved, "node.unpaired kept the bonds or saved history");
    CHECK(s_owner_wipes == 2 && s_wipe_asked_paired && s_wipe_after_disconnect,
          "node.unpaired kept the owner's apps and files");
    CHECK(s_wifi_copy_forgets == 2, "node.unpaired kept the Wi-Fi driver's or Muse's copy");
    expect_pairing_gone("node.unpaired");
    expect_wifi_gone("node.unpaired");

    // NVS too full for the wipe's mark: the last owner's entries a set-up gadget can do without (the refresh token
    // among them) make room, and the unpair goes ahead.
    paired_device();
    s_wipe_needs_room = true;
    on_unpair();
    s_wipe_needs_room = false;
    CHECK(s_finished_resets == 1 && s_owner_forgets == 1, "a full NVS stopped the unpair");
    expect_pairing_gone("full NVS");
    expect_wifi_gone("full NVS");

    // Still no room even so: the unpair stops, and the gadget stays set up as boot sees it (the setup marker, the
    // access token and the network's name kept; the rest of its Wi-Fi, which the unpair forgets anyway, made room), so
    // the owner resets again; boot never unpairs it with their data left.
    paired_device();
    s_wipe_full = true;
    on_unpair();
    s_wipe_full = false;
    CHECK(s_finished_resets == 0 && !strcmp(s_status, "error_storage"), "a full NVS's unrecorded wipe let the unpair go ahead");
    CHECK(has("setup_complete") && has("access_token"), "a full NVS's refused unpair left the gadget half unpaired");
    CHECK(has("ssid"), "a full NVS's refused unpair left boot a gadget with no network");
    boot();
    CHECK(s_boot_setup_complete, "boot unpaired a gadget whose reset was refused");

    // A full NVS with nothing to mark (a table without the owner partitions, a WG1200's): the reset's own record
    // finds room among the last owner's entries, and the unpair goes ahead.
    paired_device();
    s_nvs_room = nvs_used();
    on_unpair();
    s_nvs_room = 0;
    CHECK(s_finished_resets == 1 && strcmp(s_status, "error_storage"), "a full NVS stopped the unpair");
    expect_pairing_gone("full NVS, nothing to mark");
    expect_wifi_gone("full NVS, nothing to mark");

    // Any other wipe that can't be recorded stops the unpair: the pairing stays, as when its erase fails.
    paired_device();
    s_wipe_unrecorded = true;
    on_unpair();
    s_wipe_unrecorded = false;
    CHECK(s_finished_resets == 0 && !strcmp(s_status, "error_storage"), "an unrecorded wipe let the unpair go ahead");
    expect_pairing_kept("unrecorded wipe");

    // device.unpair clears before acknowledging, through the same helper.
    paired_device();
    CHECK(clear_setup_credentials(SETUP_RESET_UNPAIR), "server unpair pre-clear");
    expect_pairing_gone("device.unpair");
    expect_wifi_gone("device.unpair");

    // A failed setup's clean-up isn't an unpair: the network that setup saved stays (setup rules).
    paired_device();
    CHECK(setup_wipe_to_clean(SETUP_RESET_FAILED_SETUP), "setup failure cleanup");
    CHECK(s_owner_forgets == 0, "a failed setup's clean-up forgot the bonds");
    CHECK(s_owner_wipes == 0, "a failed setup's clean-up wiped the owner's apps and files");
    expect_pairing_gone("setup failure");
    expect_wifi_kept("setup failure");
}

// The user's own factory reset on the device forgets Wi-Fi too.
static void user_factory_reset_forgets_wifi(void) {
    paired_device();
    on_button_long_press();
    CHECK(s_restarts == 1 && s_finished_resets == 1, "5 s hold did not reset");
    CHECK(s_owner_forgets == 1 && !s_history_saved, "5 s hold kept the bonds, Muse settings or saved history");
    CHECK(s_wifi_copy_forgets == 2, "5 s hold kept Muse's Wi-Fi copy");
    CHECK(s_owner_wipes == 2 && s_wipe_asked_paired && s_wipe_after_disconnect,
          "5 s hold kept the owner's apps and files");
    expect_pairing_gone("5 s hold");
    expect_wifi_gone("5 s hold");

    paired_device();
    app_reset_setup_async();
    CHECK(s_restarts == 1, "Muse menu reset did not restart");
    CHECK(s_owner_forgets == 1 && !s_history_saved, "Muse menu reset kept the bonds, Muse settings or saved history");
    CHECK(s_owner_wipes == 2 && s_wipe_after_disconnect, "Muse menu reset kept the owner's apps and files");
    expect_pairing_gone("Muse menu reset");
    expect_wifi_gone("Muse menu reset");

    // Deferred to the app task when its own task can't start.
    paired_device();
    s_task_create_fails = true;
    app_reset_setup_async();
    CHECK(atomic_load(&s_setup_reset_pending) && has("ssid"), "reset not deferred");
    s_task_create_fails = false;
    app_tick();
    CHECK(s_restarts == 1, "deferred reset did not restart");
    CHECK(s_owner_forgets == 1 && !s_history_saved, "deferred reset kept the bonds, Muse settings or saved history");
    CHECK(s_owner_wipes == 2 && s_wipe_after_disconnect, "deferred reset kept the owner's apps and files");
    expect_pairing_gone("deferred Muse menu reset");
    expect_wifi_gone("deferred Muse menu reset");

    // A factory reset queued beside an unpair wins.
    paired_device();
    atomic_store(&s_unpair_pending, true);
    atomic_store(&s_token_revoked_reset_pending, true);
    atomic_store(&s_setup_reset_pending, true);
    app_tick();
    CHECK(s_restarts == 1 && !atomic_load(&s_unpair_pending)
          && !atomic_load(&s_token_revoked_reset_pending), "both resets ran");
    expect_wifi_gone("factory reset beside an unpair");

    // After it, the device boots unprovisioned.
    reset_counters();
    boot();
    CHECK(!s_boot_setup_complete && !s_boot_provisioned && s_windows_opened == 1,
          "factory reset boot state");
}

// A setup boot couldn't clear (an update to verify it couldn't keep): NVS keeps it whole for the next boot, nothing
// erased and no restart, and this boot runs unset, its tokens withheld: nothing refreshes, mints, fetches VMs or
// connects with them, and their endpoints stay unused.
static void expect_setup_kept_for_the_next_boot(const char *when) {
    CHECK(!s_boot_setup_complete && !s_boot_provisioned, "%s: ran set up", when);
    // No setup window opens over the kept setup (its unpair waits), and the boot doesn't say one did.
    CHECK(s_windows_opened == 0 && !logged("advertising"), "%s: a setup window said or opened", when);
    CHECK(has("access_token") && has("refresh_token") && has("setup_complete") && has("api_url_v2")
          && has("noise_host") && s_owner_wipes == 0 && s_restarts == 0, "%s: erased or restarted", when);
    expect_wifi_kept(when);
    CHECK(config_credentials_withheld() && !config_is_provisioned() && config_set_up_or_unreadable(),
          "%s: its tokens not withheld", when);
    CHECK(!s_base_url[0] && !s_noise_host[0], "%s: its endpoints in use", when);
    vm_info_t vms[1];
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) <= 0, "%s: VMs fetched", when);
    CHECK(!ensure_access_token_ready_with_gate_held(true, false), "%s: a token readied", when);
    app_tick();
    CHECK(s_fetches == 0 && s_refreshes == 0 && s_mints == 0 && s_connects == 0, "%s: withheld tokens used", when);
}

static void reboot_handles_each_state(void) {
#if !GADGET_PROOF   /* a gadget's setup always wrote its marker: setup_boot.h clears one without it */
    // A legacy pair (tokens and Wi-Fi, no marker) is marked complete.
    paired_device();
    CHECK(config_clear_setup_complete(), "fixture");
    boot();
    CHECK(s_boot_setup_complete && has("setup_complete") && s_boot_provisioned,
          "legacy pair not migrated");
    CHECK(!strcmp(s_base_url, "https://api.example") && !strcmp(s_noise_host, "noise.example"),
          "legacy pair lost its endpoints");
    expect_pairing_kept("legacy pair");
#endif

    // Credentials without a stored node id (set up before ids were stored, for homelink-) aren't this build's: boot
    // unpairs as an unpair does (the owner's data recorded while the pairing is still there, then its erase, their
    // passcode, face and bonded phones, and a restart), forgets its saved Wi-Fi as every unpair does, and opens
    // pairing.
    paired_device();
    CHECK(config_erase_key("node_id"), "fixture");
    reset_counters();
    boot();
    CHECK(!s_boot_setup_complete && !s_boot_provisioned && s_windows_opened == 1,
          "credentials without their node id kept");
    CHECK(!has("access_token") && !has("setup_complete"), "credentials without their node id kept");
    expect_wifi_gone("credentials without a node id");
    CHECK(s_owner_wipes == 1 && s_wipe_asked_paired && s_wifi_copy_forgets == 1, "the owner's data or networks kept");
    CHECK(s_passcode_forgets == 1 && s_owner_forgets == 1, "the owner's passcode or bonds kept");
    CHECK(s_restarts == 1 && s_ota_kept == 0 && !atomic_load(&s_unpair_pending), "no restart for the next owner");
    // An update still to be verified is kept: unpaired, nothing could verify it, and the restart would roll it back.
    paired_device();
    CHECK(config_erase_key("node_id"), "fixture");
    reset_counters();
    atomic_store(&s_ota_pending_verify, true);
    s_image_pending = true;
    boot();
    CHECK(!atomic_load(&s_ota_pending_verify) && !s_image_pending && s_ota_kept == 1 && !s_boot_setup_complete,
          "unverifiable update rolled back");
    s_ota_kept = 0;
    // One that can't be kept leaves the unpair to the next boot: nothing erased, no restart into the old image.
    paired_device();
    CHECK(config_erase_key("node_id"), "fixture");
    reset_counters();
    atomic_store(&s_ota_pending_verify, true);
    s_image_pending = s_commit_fails = true;
    boot();
    expect_setup_kept_for_the_next_boot("credentials without a node id, the update not kept");
    // A new setup on that boot uses its own pair; one that fails puts the withheld pair back, still withheld.
    CHECK(config_reprovision_begin() && config_set_str("access_token", "access-2") && !config_credentials_withheld(),
          "a new setup's own pair withheld");
    char at[32], rt[32];
    CHECK(!config_get_token_pair(at, sizeof(at), rt, sizeof(rt)), "the withheld pair read as the committed one");
    CHECK(config_reprovision_rollback() && config_credentials_withheld() && !strcmp(value_of("access_token"), "access-1"),
          "a failed setup released the withheld pair");
    // One that commits: its pair is the committed one.
    CHECK(config_reprovision_begin() && config_set_str("refresh_token", "refresh-2")
          && config_set_str("access_token", "access-2") && config_reprovision_commit(), "fixture");
    CHECK(config_get_token_pair(at, sizeof(at), rt, sizeof(rt)) && !strcmp(at, "access-2") && !strcmp(rt, "refresh-2"),
          "a committed setup's pair not read");
    // The next boot (the update kept by then, or rolled back) decides again: the unpair.
    s_image_pending = s_commit_fails = false;
    atomic_store(&s_ota_pending_verify, false);
    reset_counters();
    boot();
    CHECK(!s_boot_setup_complete && !has("access_token") && s_restarts == 1, "the next boot didn't unpair");
    // A Home Link build keeps them: they were issued for its homelink- id.
    paired_device();
    CHECK(config_erase_key("node_id"), "fixture");
    reset_counters();
    s_unstored_usable = true;
    boot();
    s_unstored_usable = false;
    CHECK(s_boot_setup_complete && s_boot_provisioned && has("access_token")
          && s_owner_wipes == 0 && s_owner_forgets == 0 && s_restarts == 0,
          "a Home Link build dropped its credentials");
    expect_pairing_kept("Home Link credentials without a node id");

    // After an unpair: nothing. Boot opens pairing.
    paired_device();
    CHECK(clear_setup_credentials(SETUP_RESET_UNPAIR), "unpair");
    s_owner_wipes = 0;
    boot();
    CHECK(!s_boot_setup_complete && !s_boot_provisioned && s_windows_opened == 1,
          "unpaired boot state");
    CHECK(s_owner_wipes == 0, "an unpaired boot asked for another wipe");
    expect_wifi_gone("reboot after unpair");
    CHECK(!s_base_url[0], "endpoints restored without pairing");

    // An unpair cut short by power loss after erasing the credentials leaves
    // only the marker: boot finishes the unpair as a reset does, so pairing is possible again: the owner's data
    // recorded first, then their passcode, face and bonded phones, and a restart.
    paired_device();
    CHECK(config_clear_pairing(), "fixture");
    s_owner_wipes = s_passcode_forgets = s_owner_forgets = s_restarts = 0;
    s_history_saved = true;
    boot();
    CHECK(!s_boot_setup_complete && !has("setup_complete"), "stuck paired without credentials");
    CHECK(s_owner_wipes == 1, "an unpair cut short kept the owner's apps and files");
    CHECK(s_passcode_forgets == 1 && s_owner_forgets == 1 && !s_history_saved,
          "an unpair cut short kept the owner's passcode, bonds or saved history");
    CHECK(s_restarts == 1, "an unpair cut short didn't restart");
    CHECK(s_wifi_copy_forgets == 1, "an unpair cut short kept the Wi-Fi driver's or Muse's copy");
    expect_wifi_gone("interrupted unpair");
    // An update still to be verified is kept first; one that can't be kept leaves the unpair to the next boot, never
    // finished (and restarted) under the update.
    paired_device();
    CHECK(config_clear_pairing(), "fixture");
    reset_counters();
    atomic_store(&s_ota_pending_verify, true);
    s_image_pending = s_commit_fails = true;
    boot();
    CHECK(!s_boot_setup_complete && has("setup_complete") && s_owner_wipes == 0 && s_restarts == 0 && s_image_pending,
          "an unpair cut short finished under an update to verify");
    s_commit_fails = false;
    reset_counters();
    boot();
    CHECK(!s_image_pending && s_ota_kept == 1 && !has("setup_complete") && s_restarts == 1,
          "an unpair cut short finished before keeping the update");
    expect_wifi_gone("interrupted unpair, the update kept first");
    s_ota_kept = 0;
    atomic_store(&s_ota_pending_verify, false);

    // A power cut once the pairing had gone but before its late part (the lock, the face): a boot finds the gadget
    // unpaired and finishes it. One still set up (a reset that failed) keeps its owner's lock.
    reset_counters();
    s_passcode_forgets = 0;
    s_early_sweeps = 0;
    s_late_owed = true;
    boot();
    CHECK(!s_boot_setup_complete && s_passcode_forgets == 1, "an unpaired boot left the last owner's lock");
    CHECK(s_early_sweeps == 1, "an unpaired boot left what was written back before the cut");
    // That sweep failing: the late part stays owed (its mark retires with it), so the next boot tries both again.
    s_passcode_forgets = 0;
    s_early_sweep_fails = true;
    boot_finish_late(false);
    s_early_sweep_fails = false;
    CHECK(s_passcode_forgets == 0, "a failed early sweep let the late part retire its mark");
    paired_device();
    s_passcode_forgets = 0;
    boot();
    CHECK(s_boot_setup_complete && s_passcode_forgets == 0, "a set-up boot erased its owner's lock");
    // A setup marker that can't be read counts as set up: a still-paired owner keeps their lock.
    s_read_fails = "setup_complete";
    boot_finish_late(false);
    s_read_fails = NULL;
    CHECK(s_passcode_forgets == 0, "an unreadable setup marker erased a still-paired owner's lock");
    s_late_owed = false;

    // One whose wipe can't be recorded keeps the setup for the next boot: never unpaired with the owner's data left.
    paired_device();
    CHECK(config_clear_pairing(), "fixture");
    s_wipe_unrecorded = true;
    s_passcode_forgets = 0;
    boot();
    CHECK(s_boot_setup_complete && has("setup_complete") && s_passcode_forgets == 0,
          "an unpair cut short finished with the owner data wipe unrecorded");
    s_wipe_unrecorded = false;

    // A half-written pair (tokens, no Wi-Fi, no marker) is cleared.
    paired_device();
    for (size_t i = 0; i < sizeof(WIFI_KEYS) / sizeof(WIFI_KEYS[0]); i++) {
        config_erase_key(WIFI_KEYS[i]);
    }
    CHECK(config_clear_setup_complete(), "fixture");
    s_owner_wipes = 0;
    boot();
    CHECK(!s_boot_provisioned && !has("access_token"), "half-written pair kept");
    CHECK(s_owner_wipes == 0, "a setup that never finished had no owner to wipe for");

    // Muse forgot its only network after pairing: unpair so it can pair again, its other networks with it.
    paired_device();
    CHECK(config_erase_key("ssid"), "fixture");
    s_owner_wipes = s_passcode_forgets = s_wifi_copy_forgets = 0;
    boot();
#if WIFI_WITHOUT_PAIRING
    CHECK(!s_boot_setup_complete && !has("access_token") && !has("setup_complete"),
          "Muse without Wi-Fi stays stuck paired");
    expect_wifi_gone("unpaired without Wi-Fi");
    CHECK(s_wifi_copy_forgets == 1, "unpaired without Wi-Fi, the Wi-Fi driver's or Muse's copy kept");
    CHECK(s_owner_wipes == 1 && s_wipe_asked_paired, "unpaired without Wi-Fi, the owner's apps and files kept");
    CHECK(s_passcode_forgets == 1, "unpaired without Wi-Fi, the owner's passcode kept");
    // A network that can't be read isn't one that's gone, nor one that reads only on a second try: the owner keeps
    // the setup and its networks.
    for (int times = 0; times <= 1; times++) {
        paired_device();
        s_owner_wipes = s_wifi_copy_forgets = 0;
        s_read_fails = "ssid";
        s_read_fails_times = times;
        boot();
        s_read_fails = NULL;
        s_read_fails_times = 0;
        CHECK(s_boot_setup_complete && has("access_token") && s_owner_wipes == 0,
              "a network that didn't read unpaired the owner (%d)", times);
        expect_wifi_kept("a network that didn't read");
    }
    // With an update still to be verified: kept first; one that can't be kept leaves the setup whole for the next
    // boot, this one unset with its tokens withheld.
    paired_device();
    CHECK(config_erase_key("ssid"), "fixture");
    reset_counters();
    atomic_store(&s_ota_pending_verify, true);
    s_image_pending = s_commit_fails = true;
    boot();
    CHECK(!s_boot_setup_complete && !s_boot_provisioned && has("access_token") && has("setup_complete")
          && s_owner_wipes == 0 && s_restarts == 0 && s_image_pending && config_credentials_withheld(),
          "Muse without Wi-Fi unpaired under an update to verify");
    s_commit_fails = false;
    reset_counters();
    boot();
    CHECK(!s_image_pending && s_ota_kept == 1 && !has("access_token") && !has("setup_complete"),
          "Muse without Wi-Fi unpaired before keeping the update");
    s_ota_kept = 0;
    atomic_store(&s_ota_pending_verify, false);
#else
    CHECK(s_boot_setup_complete && has("access_token"), "Link without saved Wi-Fi unpaired");
    CHECK(s_owner_wipes == 0, "a gadget kept paired wiped its owner's apps and files");
#endif

#if WIFI_WITHOUT_PAIRING
    // A network read back empty is none, as a missing one is.
    paired_device();
    nvs_put("ssid", "");
    reset_counters();
    boot();
    CHECK(!s_boot_setup_complete && !has("access_token") && !has("setup_complete"),
          "Muse with an empty saved network stays stuck paired");
#endif

    // Nothing is decided on a read error (every read, only the first, or found but its value unreadable).
    for (int times = 0; times <= 2; times++) {
        // A saved network, or a Wi-Fi skip mark, that can't be read: the owner keeps the setup, set up, and its
        // networks.
        static const char *const unreadable[] = {"ssid", "setup_wifi"};
        for (size_t k = 0; k < sizeof(unreadable) / sizeof(unreadable[0]); k++) {
            paired_device();
            if (k == 1) {   // a token-only setup: no network, on purpose
                CHECK(config_erase_key("ssid") && config_set_str("setup_wifi", "skipped"), "fixture");
            }
            reset_counters();
            unreadable_reads(unreadable[k], times);
            boot();
            unreadable_reads(NULL, 0);
            CHECK(s_boot_setup_complete && s_boot_provisioned && has("access_token") && has("setup_complete")
                  && s_owner_wipes == 0 && s_restarts == 0 && !config_credentials_withheld(),
                  "an unreadable %s (%d, case %zu) cleared the owner's setup", unreadable[k], times, k);
            if (k != 1) expect_wifi_kept(unreadable[k]);
            else CHECK(has("setup_wifi"), "a token-only setup's skip mark was erased");
        }
    }
#if !GADGET_PROOF
    // A pair from before the marker (a gadget's setup always wrote it: setup_boot.h) whose network can't be read: no
    // marker is written on a read that didn't happen, and nothing is cleared. That boot holds the setup as an
    // unreadable marker does: its tokens withheld, no setup window and no first setup over the pair it keeps. The next
    // boot reads the network again: there, the pair is taken as set up; verifiably gone, it's a half-written pair and
    // only its credentials go. With tokens from before node ids, being taken as set up would unpair it whole, its
    // owner's data with it, for a network that was never there.
    for (int times = 0; times <= 2; times++) {
        for (int network = 0; network <= 1; network++) {
            for (int node = 0; node <= 1; node++) {
                if (!network && times == 2) continue;   // a value that doesn't read needs an entry
                paired_device();
                CHECK(config_clear_setup_complete(), "fixture");   // a pair from before the marker
                if (!network) CHECK(config_erase_key("ssid"), "fixture");
                if (!node) CHECK(config_erase_key("node_id"), "fixture");   // and before node ids
                reset_counters();
                unreadable_reads("ssid", times);
                boot();
                unreadable_reads(NULL, 0);
                CHECK(!s_boot_setup_complete && !s_boot_provisioned && !has("setup_complete") && has("access_token")
                      && has("refresh_token") && s_owner_wipes == 0 && s_restarts == 0 && config_credentials_withheld(),
                      "a pair from before the marker decided on a network that didn't read (%d, network %d, node %d)",
                      times, network, node);
                CHECK(config_setup_held() && config_setup_state() == CONFIG_SETUP_UNKNOWN && s_windows_opened == 0,
                      "a pair from before the marker, its network unread, left open to a first setup (%d, network %d, "
                      "node %d)", times, network, node);
                reset_counters();
                boot();   // the next boot reads it
                if (network && node) {
                    CHECK(s_boot_setup_complete && s_boot_provisioned && has("setup_complete") && s_owner_wipes == 0,
                          "a pair from before the marker, its network read, not taken as set up (%d)", times);
                } else if (!network) {
                    CHECK(!s_boot_setup_complete && !has("access_token") && !has("setup_complete") && s_owner_wipes == 0
                          && s_restarts == 0, "a half-written pair, its network verifiably gone, not cleared as one "
                          "(%d, node %d)", times, node);
                }
            }
        }
    }
#endif
}

// A first Wi-Fi setup forgets the Muse account set by hand, on every image (a
// Link image's left for a later Muse one, which would prefer it), at its
// commit: what it stores before is staged, so a cut before the commit drops
// it at boot and keeps that account, never the two side by side; a setup that
// stops (an update round, a VM check that fails) keeps it. auth_ok goes out
// only once the commit holds.
static void unset_device_with_a_hand_set_account(void) {
    memset(s_nvs, 0, sizeof(s_nvs));
    CHECK(config_resume_owner_reset(), "fresh device boot");   // an unpair before it restarted
    nvs_put("hand_token", "theirs");
    s_fetch_rc = s_refresh_rc = s_mint_rc = 0;
    s_fetch_vm_count = 1;
    s_ble_connected = s_gate_busy = s_task_create_fails = false;
    s_cut_after_tokens = s_owner_forget_fails = false;
    s_nvs_fail_key = NULL;
    s_auth_oks = s_setup_restarts = 0;
    s_auth_ok_committed = false;
    s_pairing_failure[0] = '\0';
    reset_counters();
}

static void provision_on(const char *ssid, const char *password, const char *ota_url) {
    s_in_provision = true;
    on_provision(ssid, password, WIFI_KNOWN_AUTH_PSK, "access-new", "refresh-new", "user2", ota_url, false,
                 NULL, "https://api.example", "noise.example", NULL, NULL, "", 7);
    s_in_provision = false;
}

static void provision(const char *ota_url) {
    provision_on("home", "wifi-secret", ota_url);
}

// A setup marker that can't be read decides nothing (config_setup_t). The boot holds the setup: everything kept, its
// tokens withheld, no setup window (and no word of one), on a gadget its BLE up as when set up (the boot guard's
// recovery tier); the next boot decides. Set up over Wi-Fi, set up token-only, then unpaired with an owner's data (no
// marker, no tokens: an unpair to finish would wipe it); the marker failing every read, only the first, or only its
// value. While held no setup lands, and the owner's reset still goes through.
static void held_fixture(int kind) {
    paired_device();
    if (kind == 1) CHECK(config_erase_key("ssid") && config_set_str("setup_wifi", "skipped"), "fixture");
    if (kind == 2) {
        CHECK(config_clear_setup_complete() && config_erase_key("access_token") && config_erase_key("refresh_token"),
              "fixture");
    }
}

static void held_boot(int times) {   /* times < 0: every read goes through (the marker reads, but says nothing) */
    reset_counters();
    if (times >= 0) unreadable_reads("setup_complete", times);
    boot();
    unreadable_reads(NULL, 0);
}

static void an_unreadable_marker_decides_nothing(void) {
    for (int times = 0; times <= 2; times++) {
        for (int kind = 0; kind < 3; kind++) {
            if (kind == 2 && times == 2) continue;   // no marker there to find
            held_fixture(kind);
            int keys = nvs_used();
            held_boot(times);
            CHECK(!s_boot_setup_complete && !s_boot_provisioned && nvs_used() == keys && s_owner_wipes == 0
                  && s_passcode_forgets == 0 && s_restarts == 0 && config_setup_held()
                  && config_credentials_withheld(), "an unreadable marker (%d, kind %d) was decided on", times, kind);
            CHECK(s_windows_opened == 0 && !logged("advertising"), "an unreadable marker opened a setup window");
            CHECK(!logged("clearing") && !logged("could not be verified"),
                  "a held boot (%d, kind %d) reported a clear of the setup it keeps", times, kind);
            CHECK(s_ble_starts == GADGET_PROOF, "a held boot's BLE: %d starts", s_ble_starts);
            // Held, whatever a later read says.
            CHECK(config_setup_state() == CONFIG_SETUP_UNKNOWN && !open_setup_window("test"), "held, then not");
            reset_counters();
            boot();   // it reads now
            CHECK(s_boot_setup_complete == (kind < 2) && !config_setup_held() && !config_credentials_withheld()
                  && s_owner_wipes == 0, "the next boot didn't decide (kind %d)", kind);
        }
    }
    // A marker that reads back as anything but the "1" ever written says nothing either: held, nothing erased.
    static const char *const odd[] = {"?", ""};
    for (size_t i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) {
        held_fixture(0);
        nvs_put("setup_complete", odd[i]);
        int odd_keys = nvs_used();
        held_boot(-1);
        CHECK(!s_boot_setup_complete && nvs_used() == odd_keys && s_owner_wipes == 0 && config_setup_held(),
              "a marker reading \"%s\" was decided on", odd[i]);
    }
    // A revocation while the marker can't be read: an owner's, or a staged setup's refusal, there's no telling, so
    // nothing goes and no unpair is queued; held, the next boot decides.
    for (int staged = 0; staged < 2; staged++) {
        if (staged) {
            unset_device_with_a_hand_set_account();
            nvs_put("access_token", "access-1");
            nvs_put("refresh_token", "refresh-1");
            nvs_put(SETUP_STAGED_KEY, "1");
            s_setup_stage = "auth";
        } else {
            paired_device();
        }
        int revoked_keys = nvs_used();
        reset_counters();
        unreadable_reads("setup_complete", 0);
        handle_device_token_revoked_unlocked("test");
        defer_unpair_after_revocation();
        if (!staged) app_tick();   // its deferred unpair: refused on a held setup, a revocation's never lifts it
        unreadable_reads(NULL, 0);
        CHECK(nvs_used() == revoked_keys && s_owner_wipes == 0 && s_restarts == 0 && config_setup_held(),
              "a revocation on an unreadable marker (staged %d)", staged);
        if (staged) CHECK(has("hand_token"), "a staged setup's revocation took what predates it");
    }
#if !GADGET_PROOF   /* a gadget sets up through its own token-only path (test_link_gadget_setup.py) */
    // A Wi-Fi setup's commit cut short (its staged mark says "commit"), the marker unreadable: a held boot doesn't
    // finish it (that forgets the last owner's data and writes the marker); the next boot that reads it does.
    held_fixture(0);
    CHECK(config_clear_setup_complete() && config_set_str(SETUP_STAGED_KEY, SETUP_STAGED_COMMITTING), "fixture");
    int staged_keys = nvs_used();
    held_boot(0);
    CHECK(nvs_used() == staged_keys && has(SETUP_STAGED_KEY) && !has("setup_complete") && s_restarts == 0
          && s_owner_wipes == 0 && s_first_setup_forgets == 0 && config_setup_held(),
          "a held boot finished a cut-short commit (its owner change, bonds and all)");
    reset_counters();
    boot();
    CHECK(has("setup_complete") && !has(SETUP_STAGED_KEY), "the next boot didn't finish the cut-short commit");
    // No setup lands on a held boot: refused before anything is touched.
    held_fixture(0);
    held_boot(0);
    int keys = nvs_used();
    s_pairing_failure[0] = '\0';
    s_auth_oks = s_pairing_drops = 0;
    provision(NULL);
    CHECK(!strcmp(s_pairing_failure, "error_storage") && s_pairing_drops == 1 && s_auth_oks == 0
          && nvs_used() == keys && !strcmp(value_of("access_token"), "access-1"), "a setup landed on a held boot");
#endif
    // The owner's reset still goes through, and restarts.
    held_fixture(0);
    held_boot(0);
    on_unpair();
    CHECK(!has("access_token") && !has("setup_complete") && s_restarts == 1, "the owner's reset of a held setup");
}

static void first_setup_never_keeps_a_hand_set_account(void) {
    unset_device_with_a_hand_set_account();
    provision(NULL);
    CHECK(s_auth_oks == 1 && s_auth_ok_committed, "auth_ok before the commit");
    CHECK(has("setup_complete") && !strcmp(value_of("refresh_token"), "refresh-new"), "setup did not take");
    CHECK(s_restarts + s_setup_restarts == PAIR_THEN_RESTART, "restart after pairing");   // no owner before it owes none
    CHECK(!has("hand_token") && s_first_setup_forgets == 1, "a first setup kept the hand-set account");

    // A setup that takes an update stops with only Wi-Fi saved (the phone pairs again on the new image): it set
    // nobody up, so the hand-set account stays.
    unset_device_with_a_hand_set_account();
    provision("https://ota.example/fw.bin");
    CHECK(!has("setup_complete") && !has("access_token") && s_auth_oks == 0, "update: setup committed");
    boot();
    CHECK(!s_boot_setup_complete, "update: boot took a setup the update never finished");
    CHECK(has("hand_token") && s_first_setup_forgets == 0, "update: a setup that stopped forgot the hand-set account");

    // Power lost once the tokens are stored, before the commit: staged, so boot drops them and keeps what was set by
    // hand (the face picked by hand too), never promoting them to a pair from older firmware beside it.
    unset_device_with_a_hand_set_account();
    nvs_put("pick", "2");   // mg_face's pick, set by hand
    s_cut_after_tokens = true;
    if (!setjmp(s_power_cut)) {
        provision(NULL);
        CHECK(false, "no cut");
    }
    s_cut_after_tokens = false;
    s_in_provision = false;
    CHECK(!has("setup_complete") && s_auth_oks == 0, "cut: setup committed");
    boot();
    CHECK(!s_boot_setup_complete && !has("access_token") && !has(SETUP_STAGED_KEY), "cut: boot took a staged setup");
    CHECK(has("hand_token") && s_first_setup_forgets == 0, "cut: the hand-set account went with no setup");
    CHECK(has("pick"), "cut: the face picked by hand went with no setup");

    // The same cut, its staged mark unreadable at the next boot: neither taken nor dropped (it may be a pair from
    // older firmware), and its tokens unused until a boot reads the mark: nothing connects with them, and their
    // endpoints stay for that boot.
    unset_device_with_a_hand_set_account();
    nvs_put("pick", "2");
    s_cut_after_tokens = true;
    if (!setjmp(s_power_cut)) {
        provision(NULL);
        CHECK(false, "no cut");
    }
    s_cut_after_tokens = false;
    s_in_provision = false;
    s_read_fails = SETUP_STAGED_KEY;
    boot();
    s_read_fails = NULL;
    CHECK(!s_boot_setup_complete && has("access_token") && has("noise_host"),
          "unreadable mark: a staged setup taken or dropped, or its endpoints lost");
    CHECK(!s_boot_provisioned && !config_is_provisioned() && config_set_up_or_unreadable(),
          "unreadable mark: its tokens read as usable");
    reset_counters();
    app_tick();
    CHECK(s_fetches == 0 && s_refreshes == 0 && s_connects == 0, "unreadable mark: a session on staged tokens");
    boot();
    CHECK(!s_boot_setup_complete && !has("access_token") && !has(SETUP_STAGED_KEY),
          "the mark read: boot took a staged setup");
    CHECK(has("hand_token") && has("pick") && s_first_setup_forgets == 0, "the mark read: what was set by hand went");

    // Power lost once the commit began, after what was set by hand went and before the setup marker: the boot
    // finishes the setup, never dropping it with what was set by hand already gone.
    unset_device_with_a_hand_set_account();
    s_cut_after_forget = true;
    if (!setjmp(s_power_cut)) {
        provision(NULL);
        CHECK(false, "no cut");
    }
    s_cut_after_forget = false;
    s_in_provision = false;
    CHECK(!has("setup_complete") && !has("hand_token") && has("access_token"), "commit cut: fixture");
    boot();
    CHECK(s_boot_setup_complete && s_boot_provisioned && has("setup_complete") && has("access_token")
          && !has(SETUP_STAGED_KEY), "commit cut: boot dropped a setup whose commit began");
    CHECK(s_restarts == 0, "commit cut: a restart nothing owed");
    // Its wipe closing the avatar's files until a restart (an avatar build): the boot that finishes it restarts, as
    // the setup's own restart would have, before anyone uses the gadget.
    unset_device_with_a_hand_set_account();
    s_cut_after_forget = true;
    if (!setjmp(s_power_cut)) {
        provision(NULL);
        CHECK(false, "no cut");
    }
    s_cut_after_forget = false;
    s_in_provision = false;
    s_files_closed = false;   // RAM: gone with the cut
    s_forget_closes_files = true;
    boot();
    s_forget_closes_files = s_files_closed = false;
    CHECK(has("setup_complete") && !has(SETUP_STAGED_KEY) && s_restarts == 1,
          "commit cut: the boot that finished it left the avatar's files closed");
    // Its erase failing at that boot: neither finished nor dropped, and its tokens unused; the next boot finishes it.
    unset_device_with_a_hand_set_account();
    s_cut_after_forget = true;
    if (!setjmp(s_power_cut)) {
        provision(NULL);
        CHECK(false, "no cut");
    }
    s_cut_after_forget = false;
    s_in_provision = false;
    s_owner_forget_fails = true;
    boot();
    s_owner_forget_fails = false;
    CHECK(!s_boot_setup_complete && has("access_token") && has(SETUP_STAGED_KEY),
          "commit cut, erase failing: the setup dropped");
    CHECK(!s_boot_provisioned && !config_is_provisioned(), "commit cut, erase failing: its tokens used");
    boot();
    CHECK(s_boot_setup_complete && has("setup_complete") && !has(SETUP_STAGED_KEY),
          "commit cut: the next boot didn't finish it");

#if !PAIR_THEN_RESTART
    // The VM check fails (no VM it can use, Muse refusing the tokens, a captive portal): nothing was set up, so nothing
    // set by hand goes.
    unset_device_with_a_hand_set_account();
    nvs_put("pick", "2");
    s_fetch_vm_count = 0;   // the account lists no VM it can use
    provision(NULL);
    s_fetch_vm_count = 1;
    CHECK(s_auth_oks == 0 && !has("setup_complete") && !has("access_token"), "VM refused: setup stored");
    CHECK(has("hand_token") && s_first_setup_forgets == 0, "VM refused: the hand-set account went");
    CHECK(has("pick"), "VM refused: the face picked by hand went");

    // A pair from older firmware (tokens and Wi-Fi, no marker) whose staged mark can't be read: neither promoted (it
    // may be staged) nor cleared (it may be that pair); the next boot that reads the mark takes it. Such a pair has no
    // stored node id, so it's a Home Link build's to keep (a community build unpairs it once it's taken).
    memset(s_nvs, 0, sizeof(s_nvs));
    nvs_put("access_token", "access-old");
    nvs_put("refresh_token", "refresh-old");
    nvs_put("ssid", "home");
    nvs_put("password", "wifi-secret");
    nvs_put("api_url_v2", "https://api.example");
    nvs_put("noise_host", "noise.example");
    s_unstored_usable = true;
    s_read_fails = SETUP_STAGED_KEY;
    boot();
    s_read_fails = NULL;
    CHECK(!s_boot_setup_complete && has("access_token") && !has("setup_complete"),
          "an unreadable staged mark promoted or cleared a pair");
    CHECK(!s_boot_provisioned && !config_is_provisioned(), "a pair an unreadable staged mark left undecided was used");
    CHECK(has("api_url_v2") && has("noise_host"), "a pair an unreadable staged mark left undecided lost its endpoints");
    boot();
    s_unstored_usable = false;
    CHECK(s_boot_setup_complete && has("access_token"), "a pair from older firmware not taken once the mark reads");
    CHECK(s_boot_provisioned && !strcmp(s_noise_host, "noise.example"),
          "a pair from older firmware taken without its endpoints");

    // Muse calls the staged token dead (a 401 on its refresh): still nobody set up, so nothing set by hand goes, and
    // no owner wipe runs for it.
    unset_device_with_a_hand_set_account();
    nvs_put("pick", "2");
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    provision(NULL);
    s_fetch_rc = s_refresh_rc = 0;
    CHECK(s_auth_oks == 0 && !has("setup_complete") && !has("access_token") && !has(SETUP_STAGED_KEY),
          "revoked staged token: setup stored");
    CHECK(has("hand_token") && has("pick") && s_owner_wipes == 0, "revoked staged token: what was set by hand went");
    // The same, its marker unreadable from the revocation on (read once before it): one reading decides (staged:
    // only what it staged goes), and a marker that can't be read for the setup's failure wipes nothing and records
    // no reset; the next boot decides.
    for (int from_start = 0; from_start < 2; from_start++) {
        unset_device_with_a_hand_set_account();
        nvs_put("pick", "2");
        s_fetch_rc = VM_API_ERR_AUTH;
        s_refresh_rc = VM_API_ERR_REVOKED;
        s_read_fails = "setup_complete";
        s_read_ok_first = from_start ? 1 : 0;   // the provisioning gate's reading goes through
        s_read_fails_if_there = false;
        if (!from_start) {
            // Revocation's own reading goes through, its second wouldn't (HEAD reads once).
            s_read_fails = NULL;
            CHECK(config_set_str("access_token", "staged-a") && config_set_str(SETUP_STAGED_KEY, "1"), "fixture");
            s_read_fails = "setup_complete";
            s_read_ok_first = 1;
            handle_device_token_revoked_unlocked("test");
            s_read_fails = NULL;
            s_read_ok_first = 0;
            // (Its staged pair's erase reads the marker itself and erases nothing it can't read: kept for the boot.)
            CHECK(has("hand_token") && has("pick") && s_owner_wipes == 0, "a revocation read the marker twice");
            s_fetch_rc = s_refresh_rc = 0;
            continue;
        }
        provision(NULL);
        s_read_fails = NULL;
        s_read_ok_first = 0;
        s_fetch_rc = s_refresh_rc = 0;
        CHECK(s_auth_oks == 0 && !has("setup_complete") && has("hand_token") && has("pick") && s_owner_wipes == 0
              && !has("owner_reset") && config_setup_held(), "a held setup's failure wiped or recorded a reset");
        reset_counters();
        boot();   // it reads now: the staged setup goes, what was set by hand stays
        CHECK(!has("access_token") && !has(SETUP_STAGED_KEY) && has("hand_token") && has("pick"),
              "the next boot didn't drop the staged setup");
    }

    // NVS full partway (at the setup's endpoints, its tokens stored): the failure's clean-up makes room for its
    // records with what the setup stored, never the face set by hand on a gadget nobody set up.
    unset_device_with_a_hand_set_account();
    nvs_put("pick", "2");
    s_full_at_key = "noise_host";
    provision(NULL);
    s_full_at_key = NULL;
    s_nvs_room = 0;
    CHECK(s_auth_oks == 0 && !has("setup_complete") && !has("access_token"), "NVS full: setup stored");
    CHECK(has("hand_token") && has("pick"), "NVS full: the failed setup's clean-up took what was set by hand");
#endif

    // The hand-set account can't be erased: the setup fails before storing its tokens, its Wi-Fi put back.
    unset_device_with_a_hand_set_account();
    s_owner_forget_fails = true;
    provision(NULL);
    CHECK(s_auth_oks == 0 && !strcmp(s_pairing_failure, "error_storage"), "erase failed: %s", s_pairing_failure);
    CHECK(!has("access_token") && !has("setup_complete") && !has("ssid") && has("hand_token"),
          "erase failed: setup stored");

    // The commit fails (its marker not stored): the failure goes out, never auth_ok first.
    unset_device_with_a_hand_set_account();
    s_nvs_fail_key = "setup_complete";
    provision(NULL);
    s_nvs_fail_key = NULL;
    CHECK(s_auth_oks == 0 && !strcmp(s_pairing_failure, "error_storage"), "commit failed: %s", s_pairing_failure);
    CHECK(!has("access_token") && !has("setup_complete"), "commit failed: setup kept");

#if !PAIR_THEN_RESTART
    // The phone disconnects during the setup's VM check (the stage the UI shows moves on) and the token service then
    // calls the setup's new token dead: still that setup's own, its failure's to clean up. The Wi-Fi driver's and
    // Muse's copies stay, nothing is held from writing, and no unpair is left pending.
    unset_device_with_a_hand_set_account();
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    s_stage_on_fetch = "advertising";
    provision(NULL);
    s_stage_on_fetch = NULL;
    s_fetch_rc = s_refresh_rc = 0;
    CHECK(s_auth_oks == 0 && !has("access_token") && !has("setup_complete"), "refused setup: setup stored");
    CHECK(s_wifi_copy_forgets == 0, "a setup's refused token forgot the Wi-Fi driver's or Muse's copy");
    CHECK(!atomic_load(&s_token_revoked_reset_pending), "a setup's refused token left an unpair pending");
    CHECK(config_set_str("username", "next"), "a setup's refused token held writes");
    CHECK(!atomic_load(&s_setup_credentials_on_trial), "the setup's credentials still on trial after it");
#endif
}

// A setup's own credentials refused while it runs: its failure cleans up, by the setup's rules. The networks (and a
// trial's records, to give back) stay for it to put back; only the pairing goes.
static void revoked_mint_while_pairing_leaves_cleanup_to_setup_failure(void) {
    paired_device();
    CHECK(clear_setup_credentials(SETUP_RESET_UNPAIR), "unpair");
    CHECK(config_resume_owner_reset(), "the unpair's restart");
    put_saved_wifi();   // the networks the setup started with
    reset_counters();
    s_mint_rc = VM_API_ERR_REVOKED;
    s_setup_stage = "auth";
    atomic_store(&s_setup_credentials_on_trial, true);   // as on_provision does before its credentials
    CHECK(!accept_pairing_credentials("sdk-token", NULL, "user2"), "mint refused");
    atomic_store(&s_setup_credentials_on_trial, false);
    CHECK(s_mints == 1, "the refused mint never ran");
    CHECK(!atomic_load(&s_unpair_pending) && !atomic_load(&s_token_revoked_reset_pending), "pairing session asked for an unpair");
    expect_wifi_kept("refused mint while pairing");
    CHECK(s_wifi_copy_forgets == 0, "a setup's refused mint forgot the Wi-Fi driver's or Muse's copy");
    CHECK(config_set_str("username", "next"), "a setup's refused mint held writes it needs to roll back");
    CHECK(setup_wipe_to_clean(SETUP_RESET_FAILED_SETUP), "setup failure");
    expect_wifi_kept("refused mint while pairing, cleaned up");
}

// No id the stored tokens are for (identity_paired_node_id() "": one there but unreadable, or credentials stored
// with none): nothing mints, refreshes or registers under another; each attempt asks for the id again, and once it
// reads, the tokens are used as before.
static void no_node_id_no_token_goes_out(void) {
    vm_info_t vms[1];
    paired_device();
    reset_counters();
    s_paired_node_id = "";
    s_paired_id_asks = 0;
    s_fetch_rc = VM_API_ERR_AUTH;   // the access token refused: a refresh is due
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) <= 0, "fetch with no id");
    CHECK(s_fetches == 0, "the VM list asked for, its bearer sent, with no node id");
    CHECK(s_refreshes == 0 && s_paired_id_asks > 0, "a refresh went out with no node id");
    // Nor a refresh asked for directly (the access token refused elsewhere).
    CHECK(!ensure_access_token_ready_with_gate_held(true, false) && s_refreshes == 0,
          "a refresh went out with no node id (asked directly)");
    expect_pairing_kept("a refresh with no node id");   // not taken for a revocation
    CHECK(!atomic_load(&s_token_revoked_reset_pending), "no node id taken for a revocation");
    // An access token with no refresh token: no mint either.
    CHECK(config_erase_key("refresh_token"), "fixture");
    s_fetch_rc = 0;
    reset_counters();
    CHECK(!ensure_access_token_ready_with_gate_held(true, false), "minted with no node id");
    CHECK(s_mints == 0, "a mint went out with no node id");
    // Nor a legacy auth_token's migration.
    CHECK(config_erase_key("access_token"), "fixture");
    nvs_put("auth_token", "legacy");
    reset_counters();
    CHECK(!ensure_access_token_ready_with_gate_held(true, false) && s_mints == 0,
          "a legacy token migrated with no node id");
    CHECK(config_erase_key("auth_token"), "fixture");
    nvs_put("access_token", "access");
    // Read again: the stored id now reads, and the pair is minted for it, and the VM list asked for.
    s_paired_node_id = "node";
    reset_counters();
    CHECK(ensure_access_token_ready_with_gate_held(true, false) && s_mints == 1, "the id read again, no mint");
    CHECK(fetch_vms_with_refresh_with_gate_held(vms, 1) > 0 && s_fetches == 1, "the id read again, no VM list");

    // The id in RAM that what can't read flash (chat) uses: none while the stored id doesn't read, the heartbeat
    // reading it again, and it once it reads (paired or not: a Muse token set by hand chats too).
    for (int paired = 1; paired >= 0; paired--) {
        if (paired) paired_device();
        else memset(s_nvs, 0, sizeof(s_nvs));
        s_ram_node_id = s_paired_node_id = "";
        app_tick();
        CHECK(!s_ram_node_id[0], "an id in RAM that never read (paired %d)", paired);
        s_paired_node_id = "gadget-1";
        app_tick();
        CHECK(!strcmp(s_ram_node_id, "gadget-1"), "the heartbeat never read the id again (paired %d)", paired);
    }
    s_ram_node_id = s_paired_node_id = "node";
}

#if GADGET_PROOF
// A Muse Gadgets build: a setup with no proof key (or, from before ids were stored, neither field) goes the one way
// a setup with no node id does: an update to verify is kept first, then the unpair (the whole setup, Wi-Fi with
// it); one that can't be kept leaves it for the next boot, never erased under the update.
static void a_setup_with_no_proof_key(void) {
    for (int no_id = 0; no_id < 2; no_id++) {
        // The update can't be kept: nothing erased, no restart into the old image, unset for this boot.
        paired_device();
        CHECK(config_erase_key("mg_proof_k") && (!no_id || config_erase_key("node_id")), "fixture");
        reset_counters();
        atomic_store(&s_ota_pending_verify, true);
        s_image_pending = s_commit_fails = true;
        boot();
        expect_setup_kept_for_the_next_boot(no_id ? "no node id or proof key, the update not kept"
                                                  : "no proof key, the update not kept");
        CHECK(s_image_pending, "the update dropped");
        s_commit_fails = false;
        // It can be kept: kept first, then the unpair, the whole setup with its Wi-Fi.
        reset_counters();
        boot();
        CHECK(!s_image_pending && s_ota_kept == 1, "an update to verify not kept before the unpair");
        CHECK(!s_boot_setup_complete && !has("access_token") && !has("setup_complete") && s_restarts == 1,
              "a setup with no proof key kept");
        expect_wifi_gone(no_id ? "no node id or proof key" : "no proof key");
        s_ota_kept = 0;
        atomic_store(&s_ota_pending_verify, false);
    }
#if WIFI_WITHOUT_PAIRING
    // One scope per boot, from what it read once. No proof key and no network either (the "no saved Wi-Fi" clear
    // decides first): still the whole setup, its other networks with it.
    paired_device();
    CHECK(config_erase_key("mg_proof_k") && config_erase_key("ssid"), "fixture");
    reset_counters();
    boot();
    CHECK(!s_boot_setup_complete && !has("access_token") && !has("setup_complete"), "no proof key or network: kept");
    CHECK(!has("wifi_others") && !has("password"), "no proof key or network: its other networks kept");
#endif
    // A token-only setup with no node id and a network saved since goes whole, by the skip mark as boot read it
    // (here it reads once, then fails).
    paired_device();
    CHECK(config_set_str("setup_wifi", "skipped") && config_erase_key("node_id"), "fixture");
    reset_counters();
    s_read_fails = "setup_wifi";
    s_read_ok_first = 2;   // its lookup and its value
    s_read_fails_if_there = true;
    boot();
    s_read_fails = NULL;
    s_read_ok_first = 0;
    s_read_fails_if_there = false;
    CHECK(!s_boot_setup_complete && !has("access_token") && !has("ssid") && !has("wifi_others"),
          "a token-only setup with no node id kept its networks");
    // Its skip mark unreadable from the first read: the scope can't be told, so nothing goes; held, and the next boot
    // takes it whole.
    paired_device();
    CHECK(config_set_str("setup_wifi", "skipped") && config_erase_key("node_id"), "fixture");
    int keys = nvs_used();
    reset_counters();
    s_read_fails = "setup_wifi";
    s_read_fails_times = 1;
    boot();
    s_read_fails = NULL;
    s_read_fails_times = 0;
    CHECK(!s_boot_setup_complete && nvs_used() == keys && s_owner_wipes == 0 && config_setup_held(),
          "a token-only setup with no node id went on an unreadable skip mark");
    reset_counters();
    boot();
    CHECK(!has("access_token") && !has("ssid") && !has("wifi_others"), "the next boot didn't take it whole");
#if WIFI_WITHOUT_PAIRING
    // No network and a proof key whose lookup fails: the unpair's scope (the whole setup, or the tokens with Wi-Fi
    // kept) can't be told, so nothing goes; the next boot, reading it, takes the whole setup.
    paired_device();
    CHECK(config_erase_key("mg_proof_k") && config_erase_key("ssid"), "fixture");
    reset_counters();
    s_read_fails = "mg_proof_k";
    boot();
    s_read_fails = NULL;
    CHECK(has("access_token") && has("setup_complete") && has("wifi_others") && s_owner_wipes == 0,
          "no network, proof key unreadable: unpaired on a guess");
    reset_counters();
    boot();
    CHECK(!has("access_token") && !has("setup_complete") && !has("wifi_others"), "the next boot didn't take it whole");
#endif
    // One whose proof key can't be read keeps its setup: a read error never clears an owner's.
    paired_device();
    reset_counters();
    s_read_fails = "mg_proof_k";
    boot();
    s_read_fails = NULL;
    CHECK(s_boot_setup_complete && has("access_token") && s_owner_wipes == 0, "an unreadable proof key cleared");
}
#endif


#if !GADGET_PROOF
// A boot that left the last owner's unpair for later: their setup from before ids were stored (unpaired at boot),
// with an update to verify it couldn't keep. It runs unset, their setup whole in NVS, its tokens withheld.
static void deferred_unpair_boot(void) {
    paired_device();
    CHECK(config_erase_key("node_id"), "fixture");
    reset_counters();
    atomic_store(&s_ota_pending_verify, true);
    s_image_pending = s_commit_fails = true;
    boot();
    CHECK(!s_boot_setup_complete && has("setup_complete") && !strcmp(value_of("refresh_token"), "refresh-1")
          && s_owner_wipes == 0 && config_credentials_withheld(), "fixture: the unpair not left for later");
    s_commit_fails = false;   // a setup's commit of the update holds
    s_ota_kept = 0;
    s_fetch_rc = s_refresh_rc = s_mint_rc = 0;
    s_fetch_vm_count = 1;
    s_cut_after_tokens = s_owner_forget_fails = s_join_fails = s_wipe_unrecorded = false;
    s_nvs_fail_key = NULL;
    s_auth_oks = s_setup_restarts = 0;
    s_auth_ok_committed = false;
    s_pairing_failure[0] = s_wipe_asked_beside[0] = '\0';
    reset_counters();
}

// Ended with no setup and nothing of the last owner's: their data recorded while their own pairing was still there,
// before the new setup stored anything; then their pairing, the new one and its staged mark gone; their passcode,
// face and phones too, and a restart before anyone sets it up.
static void expect_owner_unpaired_by_failed_setup(const char *when) {
    CHECK(s_auth_oks == 0 && !has("setup_complete") && !has("access_token") && !has(SETUP_STAGED_KEY),
          "%s: a setup kept", when);
    CHECK(!strcmp(s_wipe_asked_beside, "refresh-1"), "%s: the last owner's data not recorded beside their pairing (%s)",
          when, s_wipe_asked_beside);
    CHECK(s_passcode_forgets >= 1 && s_owner_forgets >= 1 && s_restarts == 1,
          "%s: the last owner's passcode or phones kept, or no restart", when);
    expect_wifi_gone(when);   // an unpair: no network of theirs put back, nor this setup's
}

// A phone sets the gadget up on that boot: the setup commits the update, then finishes the last owner's unpair
// before it stores anything of its own, so a cut, a failed step or a refused token never leaves its pair beside
// the last owner's setup or data; and a setup that commits is an owner change, restarting once auth_ok is out.
static void a_setup_finishes_a_deferred_unpair(void) {
    deferred_unpair_boot();
    provision(NULL);
    CHECK(s_ota_kept == 1 && !s_image_pending, "setup: the update not kept");
    CHECK(!strcmp(s_wipe_asked_beside, "refresh-1"), "setup: the last owner's data not recorded beside their pairing");
    CHECK(s_auth_oks == 1 && s_auth_ok_committed && has("setup_complete") && !has(SETUP_STAGED_KEY)
          && !strcmp(value_of("refresh_token"), "refresh-new"), "setup: not committed");
    CHECK(s_owner_forgets >= 1 && s_first_setup_forgets == 1, "setup: the last owner's phones or hand-set data kept");
    CHECK(s_restarts == 1, "setup: an owner change with no restart once auth_ok was out");
    boot();
    CHECK(s_boot_setup_complete && s_boot_provisioned, "setup: the next boot dropped it");

    // Its own network is another one than the last owner's (theirs: "home", others and a trial): the unpair takes
    // every network of theirs, with the trial that would bring them back and the other copies of them, and keeps the
    // one this setup joined, which the next boot connects with.
    deferred_unpair_boot();
    s_keep_only = s_boot_copy_forgets = 0;
    provision_on("new-net", "new-secret", NULL);
    CHECK(s_auth_oks == 1 && has("setup_complete") && !strcmp(value_of("refresh_token"), "refresh-new"),
          "another network: not committed");
    CHECK(!strcmp(value_of("ssid"), "new-net") && !strcmp(value_of("password"), "new-secret"),
          "another network: the setup's own network not kept (%s)", value_of("ssid"));
    CHECK(!has("wifi_others") && !has("wifi_trial") && !has("wifi_trial_f") && !has("wifi_trial_o"),
          "another network: the last owner's other networks or their trial kept");
    CHECK(s_keep_only == 1 && s_boot_copy_forgets == 1, "another network: the other copies of theirs kept");
    reset_counters();
    boot();
    CHECK(s_boot_setup_complete && s_boot_provisioned && !strcmp(value_of("ssid"), "new-net") && s_owner_wipes == 0,
          "another network: the next boot didn't keep the setup on its network");

    // Power lost once its pair is stored, before its commit: the last owner's data went first, and the boot drops
    // the staged pair; nobody's setup is kept, and none of their networks: only this setup's, as a first setup's.
    deferred_unpair_boot();
    s_cut_after_tokens = true;
    if (!setjmp(s_power_cut)) {
        provision_on("new-net", "new-secret", NULL);
        CHECK(false, "no cut");
    }
    s_cut_after_tokens = false;
    s_in_provision = false;
    CHECK(!strcmp(s_wipe_asked_beside, "refresh-1"), "cut: the new pair stored before the last owner's data was recorded");
    reset_counters();
    boot();
    CHECK(!s_boot_setup_complete && !s_boot_provisioned && !has("setup_complete") && !has("access_token")
          && !has(SETUP_STAGED_KEY), "cut: boot kept a setup staged over the last owner's");
    CHECK(!strcmp(value_of("ssid"), "new-net") && !has("wifi_others") && !has("wifi_trial"),
          "cut: the last owner's networks kept, or the setup's own lost (%s)", value_of("ssid"));

    // A failure once it stored its pair (here NVS refusing its servers): the unpair ends as at boot.
    deferred_unpair_boot();
    s_nvs_fail_key = "noise_host";
    provision(NULL);
    s_nvs_fail_key = NULL;
    expect_owner_unpaired_by_failed_setup("storage failure after a deferred unpair");
#if !PAIR_THEN_RESTART
    // Its VM check failing (no VM it can use, a captive portal).
    deferred_unpair_boot();
    s_fetch_vm_count = 0;
    provision(NULL);
    s_fetch_vm_count = 1;
    expect_owner_unpaired_by_failed_setup("VM check failed after a deferred unpair");
    // Muse calling its staged token dead (a 401 on the refresh).
    deferred_unpair_boot();
    s_fetch_rc = VM_API_ERR_AUTH;
    s_refresh_rc = VM_API_ERR_REVOKED;
    provision(NULL);
    s_fetch_rc = s_refresh_rc = 0;
    expect_owner_unpaired_by_failed_setup("revoked staged token after a deferred unpair");
#endif

    // A failure before then (the network not joined, the update not committed yet): the last owner's setup stays
    // whole, its tokens withheld, for the next boot's unpair; nothing is wiped under the update.
    deferred_unpair_boot();
    s_join_fails = true;
    provision(NULL);
    s_join_fails = false;
    CHECK(s_auth_oks == 0 && has("setup_complete") && !strcmp(value_of("refresh_token"), "refresh-1")
          && s_owner_wipes == 0 && s_restarts == 0 && s_image_pending, "join failed: the last owner's setup touched");
    CHECK(config_credentials_withheld() && !config_is_provisioned(), "join failed: their tokens no longer withheld");
    expect_wifi_kept("join failed before a deferred unpair");   // their setup whole, networks included
    // The unpair's wipe can't be recorded: the setup fails and stores nothing; their setup stays for the next boot.
    deferred_unpair_boot();
    s_wipe_unrecorded = true;
    provision(NULL);
    s_wipe_unrecorded = false;
    CHECK(s_auth_oks == 0 && !strcmp(s_pairing_failure, "error_storage"), "wipe unrecorded: %s", s_pairing_failure);
    CHECK(has("setup_complete") && !strcmp(value_of("refresh_token"), "refresh-1") && !has(SETUP_STAGED_KEY)
          && s_restarts == 0, "wipe unrecorded: the last owner's setup erased, or a pair staged beside it");
    expect_wifi_kept("wipe unrecorded");   // nothing erased: their networks put back as they were
    // The setup marker can't be read when the setup asks (config_setup_t): refused before anything is touched, as on
    // any boot, so no unpair or commit runs on a reading that says nothing; their setup stays whole, still left for
    // later, and a setup on that boot whose reading holds finishes the unpair.
    deferred_unpair_boot();
    int deferred_keys = nvs_used();
    s_pairing_drops = s_keep_only = 0;
    unreadable_reads("setup_complete", 0);
    provision_on("new-net", "new-secret", NULL);
    unreadable_reads(NULL, 0);
    CHECK(s_auth_oks == 0 && !strcmp(s_pairing_failure, "error_storage") && s_pairing_drops == 1,
          "marker unreadable at the setup: not refused (%s)", s_pairing_failure);
    CHECK(nvs_used() == deferred_keys && has("setup_complete") && !strcmp(value_of("refresh_token"), "refresh-1")
          && s_owner_wipes == 0 && s_keep_only == 0 && s_restarts == 0 && s_image_pending,
          "marker unreadable at the setup: the last owner's setup touched");
    expect_wifi_kept("marker unreadable at the setup after a deferred unpair");
    provision_on("new-net", "new-secret", NULL);
    CHECK(s_auth_oks == 1 && has("setup_complete") && !strcmp(value_of("refresh_token"), "refresh-new")
          && !strcmp(value_of("ssid"), "new-net") && !has("wifi_others") && s_restarts == 1,
          "marker unreadable at the setup: the next setup didn't finish the unpair");
    atomic_store(&s_ota_pending_verify, false);
    s_image_pending = false;

    // What firmware that didn't finish that unpair first left after such a cut: the marker, the staged mark and the
    // new pair beside the last owner's data. Boot unpairs as an unpair does, the staged pair with it.
    paired_device();
    nvs_put(SETUP_STAGED_KEY, "1");
    nvs_put("access_token", "access-new");
    nvs_put("refresh_token", "refresh-new");
    reset_counters();
    boot();
    CHECK(!s_boot_setup_complete && !s_boot_provisioned && !has("setup_complete") && !has("access_token")
          && !has(SETUP_STAGED_KEY), "staged beside the marker: kept");
    CHECK(s_owner_wipes == 1 && s_wipe_asked_paired && s_passcode_forgets == 1 && s_owner_forgets == 1
          && s_restarts == 1, "staged beside the marker: unpaired without the last owner's data, passcode or restart");
    expect_wifi_gone("staged beside the marker");
    // That unpair can't finish this boot (its wipe can't be recorded): the setup stays for the next boot to try
    // again, and the pair staged beside it is still never used.
    paired_device();
    nvs_put(SETUP_STAGED_KEY, "1");
    nvs_put("access_token", "access-new");
    nvs_put("refresh_token", "refresh-new");
    reset_counters();
    s_wipe_unrecorded = true;
    boot();
    s_wipe_unrecorded = false;
    CHECK(has("setup_complete") && !strcmp(value_of("refresh_token"), "refresh-new") && s_restarts == 0,
          "staged beside the marker, unpair kept: fixture");
    CHECK(!s_boot_provisioned && config_credentials_withheld(), "staged beside the marker, unpair kept: its pair used");
    // Its commit's mark beside the marker is that commit cut before the mark's erase: committed, kept.
    paired_device();
    nvs_put(SETUP_STAGED_KEY, SETUP_STAGED_COMMITTING);
    reset_counters();
    boot();
    CHECK(s_boot_setup_complete && s_boot_provisioned && s_owner_wipes == 0, "a committed setup's mark unpaired it");

    // Either mark beside a setup marker that can't be read: the boot holds the setup (config_hold_setup()) and decides
    // neither, so it neither unpairs the last owner (a setup staged over them) nor finishes a commit (that forgets the
    // last owner's data and writes the marker); the staged pair stays unused. The next boot that reads the marker
    // decides as above.
    static const char *const marks[] = {"1", SETUP_STAGED_COMMITTING};
    for (size_t i = 0; i < sizeof(marks) / sizeof(marks[0]); i++) {
        paired_device();
        nvs_put(SETUP_STAGED_KEY, marks[i]);
        nvs_put("access_token", "access-new");
        nvs_put("refresh_token", "refresh-new");
        int held_keys = nvs_used();
        reset_counters();
        s_first_setup_forgets = 0;
        unreadable_reads("setup_complete", 0);
        boot();
        unreadable_reads(NULL, 0);
        CHECK(nvs_used() == held_keys && has("setup_complete") && has(SETUP_STAGED_KEY) && s_owner_wipes == 0
              && s_first_setup_forgets == 0 && s_restarts == 0 && config_setup_held(),
              "a held boot decided a staged mark (\"%s\") beside the marker", marks[i]);
        CHECK(!s_boot_provisioned && config_credentials_withheld(), "a held boot used a staged pair (\"%s\")", marks[i]);
        expect_wifi_kept("a held boot with a staged mark");
        reset_counters();
        boot();
        if (i == 0) {
            CHECK(!s_boot_setup_complete && !has("setup_complete") && !has("access_token") && s_owner_wipes == 1
                  && s_restarts == 1, "the next boot didn't finish the unpair a setup was staged over");
        } else {
            CHECK(s_boot_setup_complete && s_boot_provisioned && s_owner_wipes == 0,
                  "the next boot didn't keep the committed setup");
        }
    }
}
#endif

// The current VM's wake hold, and when its next wake may go (the floor or its hold, the later).
static vm_wake_hold_t *cur_hold(void) { return vm_wake_hold(atomic_load(&s_vm_wake_vm), s_now); }
// The session moves to another VM (connect_vm_target()).
static void session_on(const char *vm_id) {
    snprintf(s_session_vm, sizeof(s_session_vm), "%s", vm_id);
    atomic_store(&s_vm_wake_vm, vm_wake_hash(vm_id));
}
static int64_t wake_due(void) {
    int64_t held = cur_hold()->due_us;
    return held > s_vm_wake_due_us ? held : s_vm_wake_due_us;
}

// The edge couldn't reach the session's VM (on_vm_unreachable(), vm_wake_task()): the device asks the API to wake
// it. The stored access token is refreshed only when a request is refused, so the first wake after a long session
// often carries an expired one: fetch_vms then refreshes it and the wake goes once more. Only a token fetch_vms has
// just accepted being refused holds the next wake off for the long interval.
static void a_wake_refused_for_an_expired_token_goes_again_with_a_fresh_one(void) {
    paired_device();
    s_expired_access = "access-1";
    int takes = s_gate_takes, gives = s_gate_gives;
    on_vm_unreachable();
    CHECK(s_wakes == 2 && !strcmp(s_wake_tokens[0], "access-1") && !strcmp(s_wake_tokens[1], "access-2"),
          "expired: %d wakes (%s, %s)", s_wakes, s_wake_tokens[0], s_wakes > 1 ? s_wake_tokens[1] : "-");
    CHECK(s_refreshes == 1 && !strcmp(value_of("access_token"), "access-2"), "expired: the token wasn't refreshed");
    // The first wake goes under no budget, so however slowly its refusal comes, the check after it (fetch_vms, a
    // refresh, the second wake) has the whole budget, ended with it.
    CHECK(s_wake_budgets_ms[0] == 0 && s_wake_budgets_ms[1] == VM_WAKE_BUDGET_MS
          && s_fetch_budget_ms == VM_WAKE_BUDGET_MS && s_budget_ms == 0,
          "expired: budgets %u, %u, fetch %u, after %u", (unsigned)s_wake_budgets_ms[0],
          (unsigned)s_wake_budgets_ms[1], (unsigned)s_fetch_budget_ms, (unsigned)s_budget_ms);
    CHECK(wake_due() == s_now + VM_WAKE_INTERVAL_US && !cur_hold()->refusal_logged
          && !logged("refused to wake"), "expired: held off as a refusal");
    CHECK(s_gate_takes - takes == 1 && s_gate_gives - gives == 1, "expired: the operation gate kept");
    CHECK(!atomic_load(&s_vm_wake_pending), "expired: the wake stays claimed");
    on_vm_unreachable();   // the next unreachable connect, within the interval: nothing
    CHECK(s_wakes == 2, "a wake within the interval");

    // The fresh token refused too: a refusal.
    paired_device();
    s_expired_access = "access-1";
    s_wake_rc = VM_API_ERR_AUTH;
    on_vm_unreachable();
    CHECK(s_wakes == 2 && s_refreshes == 1, "fresh refused: %d wakes, %d refreshes", s_wakes, s_refreshes);
    CHECK(wake_due() == s_now + VM_WAKE_REFUSED_INTERVAL_US && cur_hold()->refusal_logged
          && logged("refused to wake"), "fresh refused: not held off");

    // A working token refused: a refusal, without a refresh or a second wake. The fetch_vms the refusal runs is under
    // the wake's vm_api budget from the refusal on, ended with it; the wake itself wasn't, so a slow refusal still
    // gets its check, and its hold.
    paired_device();
    s_wake_rc = VM_API_ERR_AUTH;
    s_fetch_budget_ms = 0;
    on_vm_unreachable();
    CHECK(s_wake_budgets_ms[0] == 0 && s_fetch_budget_ms == VM_WAKE_BUDGET_MS && s_budget_ms == 0,
          "refused: budget %u for the wake, %u for its check, %u after", (unsigned)s_wake_budgets_ms[0],
          (unsigned)s_fetch_budget_ms, (unsigned)s_budget_ms);
    CHECK(s_wakes == 1 && s_fetches == 1 && s_refreshes == 0,
          "working refused: %d wakes, %d fetches, %d refreshes", s_wakes, s_fetches, s_refreshes);
    CHECK(wake_due() == s_now + VM_WAKE_REFUSED_INTERVAL_US && cur_hold()->refusal_logged,
          "working refused: not held off");

    // fetch_vms without an answer says nothing of the token: the usual interval.
    paired_device();
    s_wake_rc = VM_API_ERR_AUTH;
    s_fetch_rc = VM_API_ERR_FAILED;
    on_vm_unreachable();
    CHECK(s_wakes == 1 && wake_due() == s_now + VM_WAKE_INTERVAL_US && !cur_hold()->refusal_logged,
          "no fetch answer: held off as a refusal");
}

// A wake the API limits (429) waits its Retry-After (at least the 30 s floor, at most an hour), else twice the
// last such wait; a 404 holds the next off like a refusal, logged once. Neither runs fetch_vms or touches the
// token, and any other answer starts the backoff over.
static void a_limited_or_missing_wake_backs_off(void) {
    static const struct { long retry_after_s; int64_t want_us; } limited[] = {
        {120, 120 * 1000000LL}, {5, VM_WAKE_INTERVAL_US}, {0, VM_WAKE_INTERVAL_US},
        {86400, VM_WAKE_LIMITED_MAX_US},
    };
    for (size_t i = 0; i < sizeof(limited) / sizeof(limited[0]); i++) {
        paired_device();
        s_wake_rc = VM_API_ERR_LIMITED;
        s_wake_retry_after_s = limited[i].retry_after_s;
        on_vm_unreachable();
        CHECK(s_wakes == 1 && s_fetches == 0 && s_refreshes == 0, "limited %ld: %d wakes, %d fetches, %d refreshes",
              limited[i].retry_after_s, s_wakes, s_fetches, s_refreshes);
        CHECK(wake_due() == s_now + limited[i].want_us, "limited %ld: due in %lld us",
              limited[i].retry_after_s, (long long)(wake_due() - s_now));
        CHECK(!atomic_load(&s_vm_wake_pending) && !cur_hold()->refusal_logged, "limited %ld: claimed or a refusal",
              limited[i].retry_after_s);
    }

    // Without a Retry-After: 60 s, 120 s, ... up to an hour; a working wake starts it over. The edge's unreachable
    // connects meanwhile (one every few seconds behind a 502) send nothing until the wait is over.
    paired_device();
    s_wake_rc = VM_API_ERR_LIMITED;
    int64_t want = VM_WAKE_INTERVAL_US;
    for (int i = 0; i < 9; i++) {
        want = want * 2 > VM_WAKE_LIMITED_MAX_US ? VM_WAKE_LIMITED_MAX_US : want * 2;
        s_now = wake_due();
        on_vm_unreachable();
        CHECK(s_wakes == i + 1 && wake_due() == s_now + want, "backoff %d: due in %lld us, want %lld", i,
              (long long)(wake_due() - s_now), (long long)want);
        int64_t due = wake_due();
        for (s_now += 2000000; s_now < due; s_now += 2000000) on_vm_unreachable();
        CHECK(s_wakes == i + 1, "backoff %d: a wake before its time", i);
    }
    s_wake_rc = 0;
    s_now = wake_due();
    on_vm_unreachable();
    CHECK(wake_due() == s_now + VM_WAKE_INTERVAL_US, "after a working wake");
    s_wake_rc = VM_API_ERR_LIMITED;
    s_now = wake_due();
    on_vm_unreachable();
    CHECK(wake_due() == s_now + 2 * VM_WAKE_INTERVAL_US, "the backoff didn't start over");
    // No answer, or one that isn't a limit's or a refusal's (a 5xx: the API's own trouble, VM_API_ERR_FAILED), says
    // nothing of the budget: the floor for it, and the backoff carries on from where it was.
    s_wake_rc = VM_API_ERR_FAILED;
    s_now = wake_due();
    on_vm_unreachable();
    CHECK(wake_due() == s_now + VM_WAKE_INTERVAL_US, "no answer: the floor");
    s_wake_rc = VM_API_ERR_LIMITED;
    s_now = wake_due();
    on_vm_unreachable();
    CHECK(wake_due() == s_now + 4 * VM_WAKE_INTERVAL_US, "no answer reset the backoff");

    // A 404: the refusal's hold, logged once, no fetch_vms.
    paired_device();
    s_wake_rc = VM_API_ERR_NOT_FOUND;
    on_vm_unreachable();
    CHECK(s_wakes == 1 && s_fetches == 0 && s_refreshes == 0, "404: %d wakes, %d fetches", s_wakes, s_fetches);
    CHECK(wake_due() == s_now + VM_WAKE_REFUSED_INTERVAL_US && cur_hold()->missing_logged
          && logged("has no wake for the VM"), "404: not held off");
    s_now = wake_due();
    on_vm_unreachable();
    CHECK(s_wakes == 2 && times_logged("has no wake for the VM") == 1, "404 logged again");

    // The floor and the holds are one pairing's: a new pairing (a setup, an unpair) wakes at once, and logs a 404
    // again. Each hold is one VM's: another VM wakes once the floor allows, and going back to the first finds its
    // hold still there.
    paired_device();
    s_wake_rc = VM_API_ERR_NOT_FOUND;
    on_vm_unreachable();
    CHECK(s_wakes == 1 && wake_due() == s_now + VM_WAKE_REFUSED_INTERVAL_US, "pairing: not held off");
    atomic_fetch_add(&s_setup_gen, 1);
    s_now += 1000000;
    on_vm_unreachable();
    CHECK(s_wakes == 2 && times_logged("has no wake for the VM") == 2, "a new pairing held off by the last one's 404");
    int64_t first_held = wake_due();
    s_wake_rc = VM_API_ERR_LIMITED;
    s_wake_retry_after_s = 3600;
    session_on("vm-2");
    s_now += 1000000;
    on_vm_unreachable();   // the floor, whichever VM
    CHECK(s_wakes == 2 && wake_due() == s_now - 1000000 + VM_WAKE_INTERVAL_US, "another VM inside the floor");
    s_now = wake_due();
    on_vm_unreachable();
    CHECK(s_wakes == 3 && wake_due() == s_now + 3600 * 1000000LL, "another VM held off by the first one's hold");
    session_on("vm-1");
    s_now += VM_WAKE_INTERVAL_US;
    s_wake_rc = 0;
    on_vm_unreachable();
    CHECK(s_wakes == 3 && wake_due() == first_held, "back on the first VM: its hold went");
    session_on("vm-2");
    s_now += VM_WAKE_INTERVAL_US;
    on_vm_unreachable();
    CHECK(s_wakes == 3, "back on the second VM: its limit went");

    // A VM's backoff stays while the session is on another: 429, no answer, the other VM, then 429 again waits
    // twice the first 429's wait.
    paired_device();
    s_wake_rc = VM_API_ERR_LIMITED;
    on_vm_unreachable();
    s_wake_rc = VM_API_ERR_FAILED;
    s_now = wake_due();
    on_vm_unreachable();
    session_on("vm-2");
    s_wake_rc = 0;
    s_now = wake_due();
    on_vm_unreachable();
    session_on("vm-1");
    s_wake_rc = VM_API_ERR_LIMITED;
    s_now = wake_due();
    on_vm_unreachable();
    CHECK(s_wakes == 4 && wake_due() == s_now + 4 * VM_WAKE_INTERVAL_US,
          "the backoff went with the switch: due in %lld s", (long long)((wake_due() - s_now) / 1000000));

    // A hold is kept for every VM a pairing lists; past them, a VM's wake waits for one to end, never taking a hold
    // that hasn't.
    paired_device();
    s_wake_rc = VM_API_ERR_NOT_FOUND;
    char id[16];
    for (int i = 0; i < VM_WAKE_VMS; i++) {
        snprintf(id, sizeof(id), "vm-%d", i + 1);
        session_on(id);
        s_now += VM_WAKE_INTERVAL_US;
        on_vm_unreachable();
    }
    CHECK(s_wakes == VM_WAKE_VMS, "%d VMs: %d wakes", VM_WAKE_VMS, s_wakes);
    session_on("vm-extra");
    s_now += VM_WAKE_INTERVAL_US;
    on_vm_unreachable();
    CHECK(s_wakes == VM_WAKE_VMS, "a VM past the table took a hold that hadn't ended");
    session_on("vm-1");
    s_now += VM_WAKE_INTERVAL_US;
    on_vm_unreachable();
    CHECK(s_wakes == VM_WAKE_VMS, "vm-1's hold was dropped");
    s_now += VM_WAKE_REFUSED_INTERVAL_US;   // every hold has ended
    session_on("vm-extra");
    on_vm_unreachable();
    CHECK(s_wakes == VM_WAKE_VMS + 1, "no room once the holds ended");

    // The wake goes to the session's VM under the gate, and checks its hold there: a session that moved to a VM still
    // held off sends nothing, and the answer is never charged to the VM it left.
    paired_device();
    s_wake_rc = VM_API_ERR_LIMITED;
    s_wake_retry_after_s = 3600;
    session_on("vm-2");
    on_vm_unreachable();
    CHECK(s_wakes == 1, "vm-2's wake");
    session_on("vm-1");
    snprintf(s_session_vm, sizeof(s_session_vm), "vm-2");   // the session moves back once the wake is on its way
    s_now += VM_WAKE_INTERVAL_US;
    on_vm_unreachable();
    CHECK(s_wakes == 1 && !atomic_load(&s_vm_wake_pending), "a wake went to vm-2 inside its limit");
    CHECK(cur_hold()->due_us == 0, "vm-1 charged with an answer it never got");

    // An answer that comes back once the pairing has changed holds nothing off for the new one.
    paired_device();
    s_wake_rc = VM_API_ERR_NOT_FOUND;
    s_wake_changes_pairing = true;
    on_vm_unreachable();
    CHECK(s_wakes == 1 && wake_due() == s_now + VM_WAKE_INTERVAL_US && !cur_hold()->missing_logged,
          "a late 404 held the new pairing off");
    s_wake_rc = VM_API_ERR_LIMITED;
    s_wake_retry_after_s = 3600;
    s_now = wake_due();
    on_vm_unreachable();
    CHECK(s_wakes == 2 && wake_due() == s_now + VM_WAKE_INTERVAL_US && cur_hold()->backoff_us == 0,
          "a late 429 held the new pairing off");

    // A limit after the token's own refusal and refresh: the limit's wait, not the refusal's hold.
    paired_device();
    s_expired_access = "access-1";
    s_wake_rc = VM_API_ERR_LIMITED;
    s_wake_retry_after_s = 300;
    on_vm_unreachable();
    CHECK(s_wakes == 2 && s_refreshes == 1 && wake_due() == s_now + 300 * 1000000LL && !cur_hold()->refusal_logged,
          "refresh then limit: %d wakes, due in %lld us", s_wakes, (long long)(wake_due() - s_now));
}

int main(void) {
    // Fakes only one build profile's code paths reach.
    (void)ble_server_stop_advertising;
    (void)ble_server_set_companion_advertising;
    (void)ble_coex_set_active;
    (void)ble_server_full_shutdown;
    (void)muse_keep_vm_session;
    (void)noise_ctrl_is_running;
    (void)muse_restart_soon_after;
    revoked_refresh_unpairs_and_forgets_wifi();
    a_setup_whose_last_sweep_fails_sends_no_auth_ok();
    revoked_behind_a_resetup_prompt();
    revoked_while_a_wifi_write_is_under_way();
    a_revoked_tokens_unpair_is_tried_again();
    a_revoked_unpair_never_erases_a_newer_pair();
    a_reset_whose_record_stays_restarts();
    a_deferred_reset_is_never_lost();
    a_boot_unpair_holds_writes_until_its_restart();
    a_server_unpair_that_failed_is_tried_again();
    a_boot_whose_unpair_keeps_failing_never_loops();
    a_server_unpair_that_took_nothing_is_never_lost();
    a_boot_unpair_that_fails_is_held_and_finished();
    a_finished_reset_never_counts_for_the_next();
    an_unpair_that_cant_record_is_held_and_queued();
    a_revoked_unpair_holds_writes_from_its_check();
    a_half_erased_revoked_pair_still_finishes();
    a_revoked_unpair_short_of_its_credentials_never_restarts();
    a_boot_unpair_that_cant_record_is_held();
    a_queued_factory_reset_covers_a_boot_unpair();
    a_reset_that_took_nothing_on_an_unpaired_gadget_is_never_lost();
    a_revoked_unpair_never_erases_a_pair_it_cant_read();
    a_revoked_unpair_leaves_a_refreshed_pair();
    a_held_gadgets_deferred_unpair_keeps_trying();
    an_older_firmwares_unpair_cut_short_forgets_wifi();
    revoked_mint_unpairs_and_forgets_wifi();
    refused_refresh_keeps_everything_and_backs_off();
    transient_failures_change_nothing();
    an_unanswered_refresh_keeps_the_pair_and_goes_again_later();
    a_refreshed_pair_that_cant_be_stored_keeps_what_still_works();
    refused_mint_keeps_its_token_and_backs_off();
    scheduled_refresh_is_not_blocked_by_its_own_stamp();
    scheduled_refresh_retries_a_refusal_after_its_backoff();
    link_heartbeat_retries_a_disconnected_pairing();
    server_backoffs_are_spread();
    retries_wait_from_a_slow_attempts_end();
    list_vms_answers_off_the_session_task();
    a_wake_refused_for_an_expired_token_goes_again_with_a_fresh_one();
    a_limited_or_missing_wake_backs_off();
    explicit_unpairs_forget_wifi();
    user_factory_reset_forgets_wifi();
    device_key_follows_only_owner_resets();
    reboot_handles_each_state();
#if GADGET_PROOF
    // A Muse Gadgets build's boot: the Wi-Fi setup paths below are a Wi-Fi build's (its setup stores no proof key).
    a_setup_with_no_proof_key();
    (void)revoked_mint_while_pairing_leaves_cleanup_to_setup_failure;
    (void)first_setup_never_keeps_a_hand_set_account;
#else
    revoked_mint_while_pairing_leaves_cleanup_to_setup_failure();
    first_setup_never_keeps_a_hand_set_account();
    a_setup_finishes_a_deferred_unpair();
#endif
    no_node_id_no_token_goes_out();
    an_unreadable_marker_decides_nothing();
    puts("token refusal harness: PASS");
    return 0;
}
