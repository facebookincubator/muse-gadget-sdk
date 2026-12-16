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

// Runs app.c's sealed clear (gadget_clear_run, with the shared
// reset_setup_checked and restart_after_setup_reset, extracted verbatim by
// test_gadget_clear.py into app_clear.inc) against fakes: the erase, the
// answer to the phone, the restart and a fake clock that only vTaskDelay
// moves. Each fake notes what ran and when. Built with REAL_RESET, the reset
// itself is app.c's too (reset_setup_with_gate_held and forget_owner_live,
// app_reset.inc), its storage faked: the hand-set Muse token's erase decides
// the answer.

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do {                                                     \
    if (!(cond)) {                                                           \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);           \
        exit(1);                                                             \
    }                                                                        \
} while (0)

#define CONFIG_MUSE_GADGET_BLE_AUDIO 1
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
typedef uint32_t TickType_t;
#define portMAX_DELAY ((TickType_t)-1)
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))   // a 1 ms tick
typedef struct stack_monitor stack_monitor_t;
typedef enum { MUSE_RESTART_OTHER = 1, MUSE_RESTART_SETUP } muse_restart_why_t;

#include "app_clear_defines.inc"

enum { ERASE, ANSWER_ERASED, ANSWER_NOT_ERASED, RESTART, TOKEN_FORGET };
static struct { int what; int64_t at; } s_events[64];
static int s_count;
static int64_t s_now;          // the fake clock, in us
static int64_t s_longest;      // the longest single vTaskDelay
static int64_t s_out_after;    // how long the answer takes to go out; <0: never
static int64_t s_answered_at = -1;
static bool s_erase_ok = true;
static atomic_uint s_setup_gen;

static void note(int what) {
    CHECK(s_count < (int)(sizeof(s_events) / sizeof(s_events[0])));
    s_events[s_count].what = what;
    s_events[s_count].at = s_now;
    s_count++;
}

static int64_t esp_timer_get_time(void) { return s_now; }

static void vTaskDelay(TickType_t ticks) {
    CHECK(ticks > 0);
    int64_t us = (int64_t)ticks * 1000;
    s_now += us;
    if (us > s_longest) s_longest = us;
    // An hour of fake time: a wait that never ends.
    CHECK(s_now < 3600LL * 1000 * 1000);
}

static bool operation_gate_take(TickType_t wait, const char *source) {
    (void)wait;
    (void)source;
    return true;
}
static void operation_gate_give(void) {}

#if REAL_RESET
#define CONFIG_MUSE_ENABLED 1
static bool s_token_forget_ok = true;
typedef enum { LED_STATE_ERROR = 1 } led_state_t;
static void setup_stage_set(const char *stage) { (void)stage; }
static void config_release_setup_hold(void) {}   /* config_store.c's: no hold here */
static bool owner_data_forget_making_room(const char *source, bool forget_wifi, bool locks_held) {
    (void)source;
    (void)forget_wifi;
    (void)locks_held;
    note(TOKEN_FORGET);   /* the hand-set Muse token's record goes with the owner's data (owner_data_forget()) */
    return s_token_forget_ok;
}
static bool setup_wipe_to_clean(setup_reset_scope_t scope) {
    (void)scope;
    note(ERASE);
    return s_erase_ok;
}
static bool s_passcode_ok = true;
static bool passcode_forget(const char *why) { (void)why; return s_passcode_ok; }
static bool ble_server_forget_bonds(void) { return true; }
static bool ble_server_forget_bonds_but_connected(void) { return true; }
static void muse_settings_forget_owner(void) {}
static void muse_account_forget(void) {}
static void muse_clock_forget_owner(void) {}
static void mg_glue_owner_forget(void) {}
static bool link_events_forget_owner(void) { return true; }   /* its own test: test_link_events.py */
static void ui_set_status(const char *status) { (void)status; }
static void led_status_set_state(led_state_t state) { (void)state; }
static void ble_server_send_status(const char *status) { (void)status; }
static void finish_setup_reset_with_gate_held(void) {}
static void muse_settings_factory_reset(void) {}
static bool config_owner_reset_recorded(void) { return false; }   /* a failed erase stored no record */
static int s_queued;
static void queue_failed_reset(setup_reset_scope_t scope) { (void)scope; s_queued++; }
#include "app_reset.inc"
#else
static bool reset_setup_with_gate_held(const char *source, setup_reset_scope_t scope, bool *erased) {
    (void)source;
    (void)scope;
    note(ERASE);
    if (erased) *erased = s_erase_ok;
    return s_erase_ok;
}
#endif

// The device session: the answer is owed from when it's given until it's out.
static void mg_ble_proof_clear_done(bool erased) {
    note(erased ? ANSWER_ERASED : ANSWER_NOT_ERASED);
    s_answered_at = s_now;
}
static bool mg_ble_proof_clear_owed(void) {
    if (s_answered_at < 0) return false;
    return s_out_after < 0 || s_now < s_answered_at + s_out_after;
}

static void stack_monitor_record(stack_monitor_t *state) { (void)state; }
static void owner_data_sweep_at_restart(void) {}   /* main/owner_data.c: arms the restart's last sweep */
static void muse_restart_soon_after(muse_restart_why_t why, uint32_t delay_ms) {
    (void)why;
    (void)delay_ms;
    note(RESTART);
}

#include "app_clear.inc"

static void run(bool erase_ok, int64_t out_after_us) {
    s_count = 0;
    s_now = 1000000;
    s_longest = 0;
    s_answered_at = -1;
    s_erase_ok = erase_ok;
    s_out_after = out_after_us;
    gadget_clear_run(atomic_load(&s_setup_gen));
}

static int count(int what) {
    int n = 0;
    for (int i = 0; i < s_count; i++) n += s_events[i].what == what;
    return n;
}

// The phone hears the erase's own result, after the erase.
static void answer_is_the_erase_result(void) {
    run(true, 0);
    CHECK(s_count >= 2 && s_events[0].what == ERASE && s_events[1].what == ANSWER_ERASED);
    CHECK(count(ANSWER_ERASED) == 1 && count(ANSWER_NOT_ERASED) == 0);

    run(false, 0);
    CHECK(s_count == 2 && s_events[0].what == ERASE && s_events[1].what == ANSWER_NOT_ERASED);

    // Set up again since the clear was asked for: nothing erased, and it says so.
    unsigned asked = atomic_load(&s_setup_gen);
    atomic_fetch_add(&s_setup_gen, 1);
    s_count = 0;
    s_answered_at = -1;
    s_erase_ok = true;
    gadget_clear_run(asked);
    CHECK(s_count == 1 && s_events[0].what == ANSWER_NOT_ERASED);
}

// A success restarts once the answer is out, at the first look after it,
// and the restart is the last thing the clear does.
static void restart_follows_the_answer_out(void) {
    const int64_t outs[] = {0, 1000, 120000, (int64_t)CLEAR_ANSWER_WAIT_MS * 1000 / 2};
    for (size_t i = 0; i < sizeof(outs) / sizeof(outs[0]); i++) {
        run(true, outs[i]);
        CHECK(count(RESTART) == 1 && s_events[s_count - 1].what == RESTART);
        CHECK(s_events[s_count - 2].what == ANSWER_ERASED);
        int64_t waited = s_events[s_count - 1].at - s_answered_at;
        CHECK(waited >= outs[i]);
        CHECK(waited <= outs[i] + s_longest);
    }
}

// An answer that never goes out holds the restart for the bound, no longer.
static void restart_is_bounded(void) {
    run(true, -1);
    CHECK(count(RESTART) == 1 && s_events[s_count - 1].what == RESTART);
    CHECK(s_events[s_count - 2].what == ANSWER_ERASED);
    int64_t waited = s_events[s_count - 1].at - s_events[0].at;
    CHECK(waited >= (int64_t)CLEAR_ANSWER_WAIT_MS * 1000);
    CHECK(waited <= (int64_t)CLEAR_ANSWER_WAIT_MS * 1000 + s_longest);
}

#if REAL_RESET
// Through app.c's own reset: the owner's data, the hand-set Muse token's record with it, is wiped before the
// pairing's erase, and the clear answers [1] after both and restarts once that is out; that wipe failing, the clear
// answers [0], nothing is erased and nothing restarts.
static void hand_set_token_decides(void) {
    s_token_forget_ok = true;
    run(true, 1000);
    CHECK(s_count == 4 && s_events[0].what == TOKEN_FORGET && s_events[1].what == ERASE);
    CHECK(s_events[2].what == ANSWER_ERASED && s_events[3].what == RESTART && s_events[3].at >= s_answered_at + 1000);
    s_token_forget_ok = false;
    run(true, 1000);
    CHECK(s_count == 2 && s_events[0].what == TOKEN_FORGET && s_events[1].what == ANSWER_NOT_ERASED);
    CHECK(count(ERASE) == 0 && count(RESTART) == 0);
    s_token_forget_ok = true;
    // The pairing erased but its passcode or bonds not: the clear answers [0], and the restart still follows that
    // answer out (writes are held until then), so the gadget comes back unpaired, never left frozen.
    s_passcode_ok = false;
    run(true, 1000);
    s_passcode_ok = true;
    CHECK(s_count == 4 && s_events[0].what == TOKEN_FORGET && s_events[1].what == ERASE);
    CHECK(s_events[2].what == ANSWER_NOT_ERASED && s_events[3].what == RESTART && s_events[3].at >= s_answered_at + 1000);
}
#endif

int main(int argc, char **argv) {
    static const struct { const char *name; void (*fn)(void); } cases[] = {
        {"answer", answer_is_the_erase_result},
        {"restart", restart_follows_the_answer_out},
        {"bounded", restart_is_bounded},
#if REAL_RESET
        {"hand_set_token", hand_set_token_decides},
#endif
    };
    CHECK(argc == 2);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (!strcmp(argv[1], cases[i].name)) {
            cases[i].fn();
            printf("%s ok\n", cases[i].name);
            return 0;
        }
    }
    fprintf(stderr, "unknown case %s\n", argv[1]);
    return 2;
}
