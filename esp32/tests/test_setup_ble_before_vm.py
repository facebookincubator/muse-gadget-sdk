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

"""A Link setup's VM session starts only once setup has stopped BLE (app.c, shutdown_ble_task; noise_control.cpp,
noise_ctrl_hold_start()): the BLE stack and the session's TLS, WebSocket and Noise buffers don't fit in internal RAM
together. Before this, the session's TLS handshake ran beside BLE for the 1 s BLE was kept after auth_ok, which took a
Link's internal heap to under 5 KB and left it fragmented (a largest block of 8 to 11 KB) until the next restart: the
session task's 12 KB stack, created as the VM step started the session, was the largest part.

The firmware's own functions run against fakes with a simulated clock: a held session starts no task (its 12 KB stack,
then TLS) until it's let go, the BLE teardown lets it go only once BLE is down, and setup holds the session before its
VM step starts it."""

from __future__ import annotations

import os
import re
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
APP = (ROOT / "main/app.c").read_text()
NOISE = (ROOT / "main/noise_control.cpp").read_text()
NOISE_H = (ROOT / "main/noise_control.h").read_text()


def body(source: str, signature: str) -> str:
    """The function `signature` opens, through its closing brace."""
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]


def build_and_run(test: unittest.TestCase, source: str, cxx: bool, *defines: str) -> str:
    with tempfile.TemporaryDirectory(prefix="ble-before-vm-") as name:
        src = Path(name) / ("t.cpp" if cxx else "t.c")
        exe = Path(name) / "t"
        src.write_text(source)
        tool = shlex.split(os.environ.get("CXX" if cxx else "CC", "c++" if cxx else "cc"))
        std = "-std=c++17" if cxx else "-std=c11"
        r = subprocess.run([*tool, std, "-Wall", "-Wextra", "-Werror", *sanitizer_flags(), "-g",
                            *[f"-D{d}" for d in defines], str(src), "-o", str(exe)], text=True, capture_output=True)
        test.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        r = subprocess.run([str(exe)], text=True, capture_output=True)
        test.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r.stdout


class SessionStartsOnlyOnceReleased(unittest.TestCase):
    """noise_ctrl_connect() under a setup's hold records the session and starts no task (no 12 KB stack, no TLS)
    until noise_ctrl_release_start(), or the hold's deadline, starts it."""

    HARNESS = r'''
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#define TAG "t"
#define ESP_LOGI(tag, fmt, ...) printf("log: " fmt "\n", ##__VA_ARGS__)
#define ESP_LOGW ESP_LOGI
#define ESP_LOGE ESP_LOGI
#define pdMS_TO_TICKS(ms) (ms)
#define portMAX_DELAY 0xffffffffu
#define pdPASS 1
#define tskNO_AFFINITY 0x7fffffff
#define ESP_OK 0
typedef int esp_err_t;
typedef void *TaskHandle_t;
typedef void *SemaphoreHandle_t;
struct fake_timer { int unused; };
typedef fake_timer *esp_timer_handle_t;
typedef void (*esp_timer_cb_t)(void *);
typedef enum { ESP_TIMER_TASK } esp_timer_dispatch_t;
typedef struct {
    esp_timer_cb_t callback; void *arg; esp_timer_dispatch_t dispatch_method; const char *name; bool skip_unhandled_events;
} esp_timer_create_args_t;
static int64_t now_us = 1000000, timer_due_us = -1, task_started_us = -1;
static int tasks_started, mutex_depth;
static fake_timer the_timer;
static esp_timer_cb_t timer_cb;
static int64_t esp_timer_get_time(void) { return now_us; }
static esp_err_t esp_timer_create(const esp_timer_create_args_t *a, esp_timer_handle_t *out) {
    timer_cb = a->callback; *out = &the_timer; return ESP_OK;
}
static esp_err_t esp_timer_start_once(esp_timer_handle_t, uint64_t us) { timer_due_us = now_us + (int64_t)us; return ESP_OK; }
static esp_err_t esp_timer_stop(esp_timer_handle_t) { timer_due_us = -1; return ESP_OK; }
static int xSemaphoreTake(SemaphoreHandle_t, uint32_t) { mutex_depth++; return 1; }
static int xSemaphoreGive(SemaphoreHandle_t) { mutex_depth--; return 1; }
static void vTaskDelay(int ms) { now_us += (int64_t)ms * 1000; }
static void vTaskDelete(void *) {}
static SemaphoreHandle_t s_connect_mutex = (SemaphoreHandle_t)&the_timer;
static TaskHandle_t s_task = nullptr;
static std::atomic<bool> s_running{false};
static char s_vm_id[128];
static char *s_auth_token = nullptr;
static void store_wifi_ssid(const char *) {}
static void drop_auth_token(void) { free(s_auth_token); s_auth_token = nullptr; }
static void release_stack(void) {}
static void reserve_stack(void) {}
struct muse_task_slot_t { int unused; };
static muse_task_slot_t s_task_slot;
static void noise_ctrl_task(void *) {}
static int muse_task_slot_run(muse_task_slot_t *, void (*)(void *), const char *, int, void *, int, TaskHandle_t *out, int) {
    task_started_us = now_us; tasks_started++; *out = (TaskHandle_t)&s_task_slot; return pdPASS;
}
// The deadline's helper task runs at once.
static int xTaskCreate(void (*fn)(void *), const char *, int, void *arg, int, TaskHandle_t *) { fn(arg); return pdPASS; }
#define NOISE_CTRL_STACK 12288
@HOLD_MAX@
@GLOBALS@
@START@
@RELEASE@
@EXPIRED_TASK@
@EXPIRED@
@HOLD@
@CONNECT@
@RUNNING@
static void advance(int64_t ms) {
    for (int64_t i = 0; i < ms; i++) {
        now_us += 1000;
        if (timer_due_us >= 0 && now_us >= timer_due_us) { timer_due_us = -1; timer_cb(nullptr); }
    }
}
static void reset(void) {
    if (s_task) { s_task = nullptr; }
    s_running = false; tasks_started = 0; task_started_us = -1;
}
static void report(const char *name, int64_t from) {
    printf("%s %lld %d %d %lld\n", name, task_started_us < 0 ? -1LL : (long long)((task_started_us - from) / 1000),
           tasks_started, mutex_depth, (long long)timer_due_us);
    free(s_auth_token); s_auth_token = nullptr;
}
int main(void) {
    int64_t t;
    reset(); t = now_us; noise_ctrl_connect("vm", "tok", nullptr); report("unheld", t);
    /* A slow VM check (2.5 s) between the hold and its connect: the deadline counts from the connect. */
    reset(); noise_ctrl_hold_start(); advance(2500); t = now_us; noise_ctrl_connect("vm", "tok", nullptr);
    printf("running_while_held %d\n", noise_ctrl_is_running() ? 1 : 0);
    advance(200); printf("held_before_release %d\n", tasks_started); noise_ctrl_release_start(); report("released", t);
    reset(); noise_ctrl_hold_start(); advance(2500); t = now_us; noise_ctrl_connect("vm", "tok", nullptr); advance(3500);
    report("deadline", t);
    reset(); t = now_us; noise_ctrl_hold_start(); noise_ctrl_connect("vm", "tok", nullptr);
    s_running = false; s_start_deferred = false;   /* end_session(): the session ended while held */
    noise_ctrl_release_start(); report("ended", t);
    /* An older hold's deadline helper, already on its way, lets go of nothing newer. */
    reset(); noise_ctrl_hold_start(); uint32_t old = s_hold_generation.load(); noise_ctrl_hold_start();
    t = now_us; noise_ctrl_connect("vm", "tok", nullptr); hold_expired_task((void *)(uintptr_t)old);
    printf("stale_expiry %d\n", tasks_started); noise_ctrl_release_start(); report("after_stale", t);
    return 0;
}
'''

    def test_the_hold(self) -> None:
        hold_max = re.search(r"#define NOISE_CTRL_START_HOLD_MAX_MS \d+", NOISE_H)
        self.assertIsNotNone(hold_max, "noise_control.h defines no NOISE_CTRL_START_HOLD_MAX_MS")
        g0 = NOISE.index("static std::atomic<bool> s_start_held{false};")
        last = "static esp_timer_handle_t s_hold_timer = nullptr;"
        globals_ = NOISE[g0:NOISE.index(last, g0) + len(last)]
        parts = {"@HOLD_MAX@": hold_max.group(0), "@GLOBALS@": globals_,
                 "@START@": body(NOISE, "static bool start_session_task_locked(void) {"),
                 "@RELEASE@": body(NOISE, 'extern "C" void noise_ctrl_release_start(void) {'),
                 "@EXPIRED_TASK@": body(NOISE, "static void hold_expired_task(void *arg) {"),
                 "@EXPIRED@": body(NOISE, "static void hold_expired(void *arg) {"),
                 "@HOLD@": body(NOISE, 'extern "C" void noise_ctrl_hold_start(void) {'),
                 "@CONNECT@": body(NOISE, 'extern "C" bool noise_ctrl_connect(const char *vm_id, const char *auth_token,'),
                 "@RUNNING@": body(NOISE, 'extern "C" bool noise_ctrl_is_running(void) {')}
        source = self.HARNESS
        for key, text in parts.items():
            source = source.replace(key, text)
        lines = [l.split() for l in build_and_run(self, source, True).splitlines() if not l.startswith("log:")]
        out = {l[0]: [int(v) for v in l[1:]] for l in lines}
        self.assertEqual(out["unheld"][:3], [0, 1, 0], "no hold: the session starts at once")
        self.assertEqual(out["running_while_held"], [1], "a held start counts as a running session")
        self.assertEqual(out["held_before_release"], [0], "held: no task, no stack, no TLS")
        self.assertEqual(out["released"], [200, 1, 0, -1], "starts as the hold is let go; its deadline is off")
        limit = int(hold_max.group(0).split()[-1])
        self.assertEqual(out["deadline"][:3], [limit, 1, 0],
                         "a held start nobody lets go starts by itself, the deadline counted from its connect")
        self.assertEqual(out["ended"][:3], [-1, 0, 0], "a session ended while held never starts")
        self.assertEqual(out["stale_expiry"], [0], "an older hold's deadline lets go of nothing newer")
        self.assertEqual(out["after_stale"][:3], [0, 1, 0])

    def test_ending_a_session_drops_its_held_start(self) -> None:
        end = body(NOISE, "static void end_session(bool forget) {")
        self.assertIn("s_start_deferred = false;", end[:end.index("while (s_task != nullptr)")])


class BleStopsBeforeTheSession(unittest.TestCase):
    """shutdown_ble_task: on a setup that stops BLE, BLE goes once the phone has left (at most 1 s after auth_ok),
    and only then may the VM session start. Boards that keep BLE behave as before."""

    HARNESS = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define pdMS_TO_TICKS(ms) (ms)
static int64_t now_ms, phone_leaves_ms;
static int64_t ble_down_ms = -1, vm_go_ms = -1, advertising_stopped_ms = -1;
__attribute__((unused)) static bool ble_server_has_connection(void) { return now_ms < phone_leaves_ms; }
__attribute__((unused)) static void vTaskDelay(int ms) { now_ms += ms; }
__attribute__((unused)) static void ui_set_ble(const char *s) { (void)s; }
__attribute__((unused)) static void ble_server_full_shutdown(void) { ble_down_ms = now_ms; }
__attribute__((unused)) static void noise_ctrl_release_start(void) { vm_go_ms = now_ms; }
__attribute__((unused)) static void ble_server_stop_advertising(bool b) { (void)b; advertising_stopped_ms = now_ms; }
__attribute__((unused)) static void ble_server_set_companion_advertising(bool b) { (void)b; }
__attribute__((unused)) static void ble_coex_set_active(bool b) { (void)b; }
__attribute__((unused)) static void stack_monitor_record(void *p) { (void)p; }
__attribute__((unused)) static void vTaskDelete(void *p) { (void)p; }
@MACRO@
@TASK@
static void run(int64_t phone_leaves) {
    now_ms = 0; phone_leaves_ms = phone_leaves; ble_down_ms = vm_go_ms = advertising_stopped_ms = -1;
    shutdown_ble_task(NULL);
    printf("%lld %lld %lld\n", (long long)ble_down_ms, (long long)vm_go_ms, (long long)advertising_stopped_ms);
}
int main(void) {
    run(50);      /* the phone leaves 50 ms after auth_ok, as the app does */
    run(100000);  /* it stays */
    run(0);       /* it's gone already */
    return 0;
}
'''

    def run_task(self, *config: str) -> list[list[int]]:
        macro = re.search(r"#define SETUP_STOPS_BLE .*", APP)
        self.assertIsNotNone(macro, "app.c defines no SETUP_STOPS_BLE")
        source = (self.HARNESS.replace("@MACRO@", macro.group(0))
                  .replace("@TASK@", body(APP, "static void shutdown_ble_task(void *arg) {")))
        out = build_and_run(self, source, False, *config)
        return [[int(v) for v in line.split()] for line in out.splitlines()]

    def test_a_link_setup_stops_ble_first(self) -> None:
        left, stays, gone = self.run_task("CONFIG_MUSE_ENABLED=0", "CONFIG_HOMEHUB_BLE_PERSISTENT=0",
                                          "CONFIG_MUSE_GADGET_BLE_AUDIO=0")
        for down, go, _ in (left, stays, gone):
            self.assertGreaterEqual(down, 0, "BLE is shut down")
            self.assertGreaterEqual(go, down, "the VM session may start only once BLE is down")
        self.assertTrue(50 <= left[0] <= 60, f"BLE goes as the phone leaves, not 1 s later: {left}")
        self.assertEqual(stays[0], 1000, "a phone that stays has 1 s, as before")
        self.assertEqual(gone[0], 0)

    def test_boards_that_keep_ble_are_unchanged(self) -> None:
        for config in (("CONFIG_MUSE_ENABLED=0", "CONFIG_HOMEHUB_BLE_PERSISTENT=1", "CONFIG_MUSE_GADGET_BLE_AUDIO=0"),
                       ("CONFIG_MUSE_ENABLED=0", "CONFIG_HOMEHUB_BLE_PERSISTENT=0", "CONFIG_MUSE_GADGET_BLE_AUDIO=1"),
                       ("CONFIG_MUSE_ENABLED=1", "CONFIG_HOMEHUB_BLE_PERSISTENT=0", "CONFIG_MUSE_GADGET_BLE_AUDIO=0")):
            for down, go, adv in self.run_task(*config):
                self.assertEqual((down, go, adv), (-1, -1, 1000), config)


class SetupHoldsItsSession(unittest.TestCase):
    """on_provision holds the session its VM step starts, and every way out of the setup lets it go."""

    def test_the_vm_step_holds_the_session_it_starts(self) -> None:
        provision = body(APP, "static void on_provision(")
        hold = provision.index("noise_ctrl_hold_start();")
        self.assertLess(hold, provision.index("connect_preferred_vm_with_gate_held(session_generation)"),
                        "held before the VM step starts the session")
        opened = [line.strip() for line in provision[:hold].splitlines() if line.lstrip().startswith("#if")]
        closes = provision[provision.rindex(opened[-1]) if opened else 0:hold].count("#endif")
        self.assertEqual((opened[-1] if opened else None, closes), ("#if SETUP_STOPS_BLE", 0),
                         "only setups that stop BLE hold the session")
        handed = provision.index("\n    vm_held = false;")   # the hand-off, not the declaration
        self.assertLess(provision.index('complete_setup_and_stop_ble("provision", session_generation)'), handed,
                        "handed to the BLE teardown only once the setup is complete")
        done = provision.index("\ndone:\n")
        self.assertIn("if (vm_held) noise_ctrl_release_start();", provision[done:done + 200],
                      "a setup that fails lets its session go")

    def test_every_teardown_lets_it_go(self) -> None:
        stop = body(APP, "static void stop_setup_ble(const char *reason) {")
        early = stop[stop.index("if (!s_ble_started)"):stop.index('ESP_LOGI(TAG, "setup complete via')]
        self.assertIn("noise_ctrl_release_start();", early, "no BLE to stop: nothing to wait for")
        fallback = stop[stop.index("failed to start BLE stop task"):]
        self.assertLess(fallback.index("ble_server_full_shutdown();"), fallback.index("noise_ctrl_release_start();"))


if __name__ == "__main__":
    unittest.main()
