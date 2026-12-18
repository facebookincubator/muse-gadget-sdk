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
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ota.h"

#define ESP_LOGI(...) ((void)0)
#define LED_STATE_ERROR 1
static bool gate, enabled, wifi, confirmed;
static uint32_t generation;
static int started, notified, shown, released, worker_calls;
static bool replace_at_gate, replace_at_status;
static int synchronous_result;
static ota_status_cb completion;
static void *completion_user;
static char status[64];

static bool operation_gate_take(int wait, const char *op) {
    (void)wait; (void)op;
    if (gate) return false;
    gate = true;
    if (replace_at_gate) generation++;
    return true;
}
static void operation_gate_give(void) { assert(gate); gate = false; released++; }
static void setup_window_lock_take(void) {}
static void setup_window_lock_give(void) {}
static bool link_pairing_session_is_current(uint32_t g) { return g && g == generation; }
static bool link_pairing_provisioning_session_valid(uint32_t g) {
    return confirmed && link_pairing_session_is_current(g);
}
static bool ble_server_send_pairing_status(const char *s, uint32_t g) {
    if (!link_pairing_session_is_current(g)) return false;
    snprintf(status, sizeof(status), "%s", s);
    notified++;
    if (replace_at_status) generation++;
    return true;
}
static void ui_set_status(const char *s) { (void)s; shown++; }
static void led_status_set_state(int s) { assert(s == LED_STATE_ERROR); }
static bool wifi_mgr_is_connected(void) { return wifi; }
bool ota_is_enabled(void) { return enabled; }
/* Not a Muse Gadget: no Wi-Fi OTA refusal (test_link_ota covers one). */
bool ota_wifi_refused(void) { return false; }
void ota_log_refusal(const char *via, const char *url, const char *offered_version) {
    (void)via; (void)url; (void)offered_version;
}
void ota_start(const char *url, bool force, ota_status_cb cb, void *user) {
    (void)force;
    assert(url && *url && gate && !completion);
    started++;
    if (synchronous_result >= 0) {
        ota_event_t event = {.result = (ota_result_t)synchronous_result};
        cb(&event, user);
    } else {
        completion = cb;
        completion_user = user;
    }
}
typedef struct wifi_known_list wifi_known_list_t;   /* a setup's copy of its saved networks: none here */
static void put_back_setup_wifi(wifi_known_list_t **before) { assert(!*before); }
static void wifi_known_drop(wifi_known_list_t *list) { assert(!list); }
static wifi_known_list_t *s_ota_wifi_before;   /* never set: no setup here */
/* A build without CONFIG_HOMEHUB_OTA_BOOT: the remote bridge's start is ota_start(). */
void ota_start_or_restart(const char *url, bool force, ota_status_cb cb, void *user) {
    ota_start(url, force, cb, user);
}
static void ble_ota_status(const ota_event_t *, void *);
#include "app_ota.inc"

static void recorded_on_ota(const char *url, bool force, uint32_t g) {
    worker_calls++;
    on_ble_ota(url, force, g);
}
static struct { void (*on_ota)(const char *, bool, uint32_t); } s_cb = {recorded_on_ota};
static void secure_free_str(char *s) { if (s) { memset(s, 0, strlen(s)); free(s); } }
static void stack_monitor_record(void *p) { (void)p; }
static void helper_task_delete(void *p) { assert(!p); }
#include "ble_ota.inc"

static int remote_callbacks, remote_live, remote_id;
static void remote_result(const ota_event_t *event, void *user) {
    assert(gate && event);
    assert(!s_remote_ota_cb && !s_remote_ota_user);
    remote_callbacks++;
    remote_id = *(int *)user;
    assert(remote_live == 1);
    free(user); remote_live--;
    // Caller context is gone. Reentrancy must not steal this attempt's gate
    // or replace the callback before the forwarding bridge finishes.
    assert(!app_start_remote_ota("https://example.invalid/again.bin", false, NULL, NULL));
    assert(!operation_gate_take(0, "reset from callback"));
}
static bool remote_start(int id) {
    int *request = malloc(sizeof(*request)); assert(request);
    *request = id; remote_live++;
    bool admitted = app_start_remote_ota("https://example.invalid/remote.bin", false,
                                         remote_result, request);
    if (!admitted) { free(request); remote_live--; }
    // On admission the callback may have already freed request. Do not touch.
    return admitted;
}

static void reset(void) {
    assert(remote_live == 0);
    remote_callbacks = remote_id = 0;
    gate = false; enabled = wifi = confirmed = true; generation = 7;
    started = notified = shown = released = worker_calls = 0;
    replace_at_gate = replace_at_status = false; synchronous_result = -1;
    completion = NULL; completion_user = NULL; status[0] = 0;
}
static ota_args_t *queued(void) {
    ota_args_t *args = calloc(1, sizeof(*args));
    assert(args);
    args->url = strdup("https://example.invalid/fw.bin");
    assert(args->url);
    args->session_generation = generation;
    return args;
}
static void finish(ota_result_t result) {
    assert(completion && gate);
    ota_status_cb cb = completion;
    void *user = completion_user;
    completion = NULL;
    ota_event_t event = {.result = result};
    cb(&event, user);
}

int main(void) {
    // Queued by a confirmed client; another pairing replaces it before the
    // worker gets CPU. Not even the app callback may run for that old request.
    reset(); ota_args_t *args = queued(); generation++;
    ble_ota_task(args);
    assert(!worker_calls && !started && !gate && !notified && !shown);

    // Replacement at the gate boundary, after the worker's first check.
    reset(); replace_at_gate = true;
    ble_ota_task(queued());
    assert(worker_calls == 1 && !started && !gate && released == 1 && !shown);

    // A reset/provision already owns the gate: reject without touching it.
    reset(); gate = true;
    ble_ota_task(queued());
    assert(!started && gate && !released);
    assert(strcmp(status, "error_operation_in_progress") == 0);

    // Losing confirmation after the queue operation is also a refusal.
    reset(); args = queued(); confirmed = false; ble_ota_task(args);
    assert(!started && !gate && !notified);
    on_ble_ota("https://example.invalid/fw.bin", false, 0);
    assert(!gate && !started);

    // Status delivery yields to a replacement session: do not update the new
    // client's UI or begin an update on its behalf.
    reset(); replace_at_status = true;
    ble_ota_task(queued());
    assert(!started && !shown && !gate && released == 1);

    // The worker returns, but the asynchronous update still excludes setup,
    // unpair/reset, another direct OTA, and pending-image rollback.
    reset(); ble_ota_task(queued());
    assert(started == 1 && gate && !released && completion);
    assert(!operation_gate_take(0, "provision"));
    assert(!operation_gate_take(0, "reset"));
    assert(!operation_gate_take(0, "rollback"));
    ble_ota_task(queued());
    assert(started == 1 && gate && !released);
    finish(OTA_RESULT_FAILED);
    assert(!gate && released == 1);
    assert(operation_gate_take(0, "provision")); operation_gate_give();

    // A delayed failure from an old connection frees its gate, but has no
    // status/UI side effects in a newly confirmed session.
    reset(); ble_ota_task(queued());
    int old_notified = notified, old_shown = shown;
    generation++; finish(OTA_RESULT_FAILED);
    assert(!gate && released == 1 && notified == old_notified && shown == old_shown);

    // Applied holds the gate during the status-flush delay and until reboot,
    // even if the original phone has disconnected.
    reset(); ble_ota_task(queued()); generation++; finish(OTA_RESULT_APPLIED);
    assert(gate && !released && !operation_gate_take(0, "new credentials"));

    // Inline completion (allocation/task-creation failure or version skip)
    // must release exactly once, never make a caller release the gate twice.
    for (int result = OTA_RESULT_SKIPPED; result <= OTA_RESULT_FAILED; result++) {
        reset(); synchronous_result = result; ble_ota_task(queued());
        assert(started == 1 && released == 1 && !gate && !completion);
        assert(operation_gate_take(0, "setup")); operation_gate_give();
    }
    reset(); ble_ota_task(queued()); finish(OTA_RESULT_SKIPPED);
    assert(!gate && released == 1);

    // The setup-time path already holds the gate. True transfers ownership;
    // false (disabled/no URL) leaves ownership with on_provision.
    reset(); gate = true;
    assert(start_wifi_join_ota_if_requested("https://example.invalid/fw.bin", false, generation, NULL));
    assert(gate && !released); finish(OTA_RESULT_FAILED);
    assert(!gate && released == 1);
    reset(); gate = true; enabled = false;
    assert(!start_wifi_join_ota_if_requested("https://example.invalid/fw.bin", false, generation, NULL));
    assert(gate && !released); operation_gate_give();
    reset(); gate = true;
    assert(!start_wifi_join_ota_if_requested("", false, generation, NULL));
    assert(gate && !released); operation_gate_give();

    reset(); enabled = false; ble_ota_task(queued());
    assert(!gate && !started && released == 1 && strcmp(status, "ota_skipped") == 0);
    reset(); wifi = false; ble_ota_task(queued());
    assert(!gate && !started && released == 1 && strcmp(status, "ota_wifi_required") == 0);
    reset(); on_ble_ota(NULL, false, generation);
    assert(!gate && !started && released == 1 && strcmp(status, "error_missing_url") == 0);
    // Remote admission holds the same gate, not a second updater lock. A
    // competing remote, BLE update, setup/reset and rollback are all refused.
    reset(); assert(remote_start(101));
    assert(started == 1 && gate && remote_live == 1 && !remote_callbacks);
    assert(!remote_start(202));
    assert(remote_live == 1 && !remote_callbacks && started == 1);
    ble_ota_task(queued());
    assert(started == 1 && !released);
    assert(!operation_gate_take(0, "setup"));
    assert(!operation_gate_take(0, "owner reset"));
    assert(!operation_gate_take(0, "rollback"));
    finish(OTA_RESULT_FAILED);
    assert(!gate && released == 1 && remote_callbacks == 1 && remote_id == 101 && !remote_live);
    assert(remote_start(303)); finish(OTA_RESULT_SKIPPED);
    assert(!gate && released == 2 && remote_callbacks == 2 && remote_id == 303);

    // The reverse ordering: shared BLE/setup or reset owns the gate first.
    reset(); ble_ota_task(queued());
    assert(!remote_start(404) && !remote_live && !remote_callbacks && started == 1);
    finish(OTA_RESULT_FAILED);
    assert(!gate && released == 1 && !remote_callbacks);
    reset(); gate = true;
    assert(!remote_start(505));
    assert(!started && !remote_callbacks && !remote_live && gate && !released);
    operation_gate_give();

    // Admission succeeds even when terminal failure/skip runs inline and frees
    // the caller's context before app_start_remote_ota returns. Release once.
    for (int result = OTA_RESULT_SKIPPED; result <= OTA_RESULT_FAILED; result++) {
        reset(); synchronous_result = result;
        assert(remote_start(606));
        assert(started == 1 && remote_callbacks == 1 && remote_id == 606 && !remote_live);
        assert(!gate && released == 1 && !completion);
    }
    reset(); assert(remote_start(707)); finish(OTA_RESULT_APPLIED);
    assert(gate && !released && remote_callbacks == 1 && !remote_live);
    assert(!remote_start(808) && !operation_gate_take(0, "reset before reboot"));
    assert(!remote_live && remote_callbacks == 1 && started == 1);

    // An optional caller callback still releases on failure; the bridge, not
    // the caller's callback, owns operation-gate completion.
    reset(); assert(app_start_remote_ota("https://example.invalid/fw.bin", false, NULL, NULL));
    finish(OTA_RESULT_FAILED);
    assert(!gate && released == 1 && !remote_callbacks);
    puts("BLE and remote OTA lifetime and generation tests passed");
    return 0;
}
