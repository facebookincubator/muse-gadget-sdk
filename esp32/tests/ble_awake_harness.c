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

// main/ble_awake.c against a fake BLE controller (tests/test_ble_awake.py):
// holds nest, the controller stays out of modem sleep while any is held and
// wakes at once if it was asleep, and a hold taken before the controller is
// up applies when it comes up.

#define _GNU_SOURCE   // PTHREAD_MUTEX_RECURSIVE
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include "ble_awake.h"
#include "esp_bt.h"
#include "sys/lock.h"

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

void _lock_acquire(_lock_t *lock) {
    static pthread_mutex_t made = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&made);
    if (!*lock) {
        pthread_mutexattr_t a;
        pthread_mutexattr_init(&a);
        pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
        *lock = malloc(sizeof(**lock));
        pthread_mutex_init(*lock, &a);
    }
    pthread_mutex_unlock(&made);
    pthread_mutex_lock(*lock);
}
void _lock_release(_lock_t *lock) { pthread_mutex_unlock(*lock); }

// The controller: enabled or not, modem sleep allowed or not (it starts
// allowed, as esp_bt_controller_enable() leaves it), asleep or not.
static bool s_enabled, s_asleep;
static _Atomic bool s_sleep_ok = true;   // read by the two tasks below, outside the lock
static int s_wakeups, s_disables, s_enables;
const char *esp_err_to_name(esp_err_t err) { (void)err; return "error"; }
esp_err_t esp_bt_sleep_disable(void) {
    if (!s_enabled) return ESP_ERR_INVALID_STATE;
    s_disables++;
    s_sleep_ok = false;   // stays asleep until its next event or a wakeup request
    return ESP_OK;
}
esp_err_t esp_bt_sleep_enable(void) {
    if (!s_enabled) return ESP_ERR_INVALID_STATE;
    s_enables++;
    s_sleep_ok = true;
    return ESP_OK;
}
bool esp_bt_controller_is_sleeping(void) { return s_enabled && s_asleep; }
void esp_bt_controller_wakeup_request(void) { s_wakeups++; s_asleep = false; }

static void enable_controller(void) {
    s_enabled = true;
    s_sleep_ok = true;
    s_asleep = false;
}

static void *hold_release(void *arg) {
    for (int i = 0; i < 2000; i++) {
        ble_awake_hold();
        CHECK(!s_sleep_ok);
        ble_awake_release();
    }
    return arg;
}

int main(void) {
    enable_controller();
    // Asleep between advertisements: a hold keeps it out of modem sleep and
    // wakes it now, not at its next event.
    s_asleep = true;
    ble_awake_hold();
    CHECK(!s_sleep_ok && !s_asleep && s_wakeups == 1);
    // Holds nest: only the outer ones reach the controller.
    ble_awake_hold();
    CHECK(s_disables == 1 && s_wakeups == 1);
    ble_awake_release();
    CHECK(!s_sleep_ok && s_enables == 0);
    ble_awake_release();
    CHECK(s_sleep_ok && s_enables == 1);
    // A release with nothing held changes nothing.
    ble_awake_release();
    CHECK(s_sleep_ok && s_enables == 1);
    // Awake already: no wakeup request.
    ble_awake_hold();
    CHECK(!s_sleep_ok && s_wakeups == 1);
    ble_awake_release();
    CHECK(s_sleep_ok);

    // BLE off (shut down after setup, or not started yet): the hold counts,
    // and applies once the controller is up, which starts with sleep on.
    s_enabled = false;
    ble_awake_hold();
    CHECK(s_disables == 2);
    enable_controller();
    ble_awake_controller_up();
    CHECK(!s_sleep_ok && s_disables == 3);
    ble_awake_release();
    CHECK(s_sleep_ok);
    // Up with no hold: left as it is.
    enable_controller();
    ble_awake_controller_up();
    CHECK(s_sleep_ok && s_disables == 3);
    // Released while off: nothing to tell; up again, it sleeps as it starts.
    ble_awake_hold();
    s_enabled = false;
    ble_awake_release();
    enable_controller();
    ble_awake_controller_up();
    CHECK(s_sleep_ok);

    // Two tasks holding and releasing at once (a scan and a join): never
    // allowed to sleep while either holds, and allowed again after both.
    pthread_t a, b;
    CHECK(pthread_create(&a, NULL, hold_release, NULL) == 0);
    CHECK(pthread_create(&b, NULL, hold_release, NULL) == 0);
    CHECK(pthread_join(a, NULL) == 0 && pthread_join(b, NULL) == 0);
    CHECK(s_sleep_ok);
    printf("ok\n");
    return 0;
}
