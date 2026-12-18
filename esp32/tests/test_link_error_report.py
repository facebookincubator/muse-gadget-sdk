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

import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]

# The link.error_report example every implementation and the VM test against.
DOCUMENTED_EXAMPLE = {
    "method": "link.error_report",
    "report": {
        "schema_version": 1,
        "kind": "crash",
        "reason": "panic",
        "consecutive_count": 1,
        "version": "1.0.9",
        "build_sha": "a1b2c3d4e5f60718",
        "uptime_seconds": 5321,
        "fault": {"address": "0x42012345", "return_address": "0x4200a1b2",
                  "cause": "Load access fault"},
    },
}


# The section the harness keeps across its simulated resets, as RTC memory
# does on the chip (see link_error_report_harness.c).
RETAINED_SECTION = (
    "__DATA,__err_retained" if sys.platform == "darwin" else "error_report_retained"
)


class LinkErrorReportHarnessTest(unittest.TestCase):
    # A product with its own crash-report component subclasses this test and
    # names that component's source here.
    IMPLEMENTATION = ROOT / "main" / "error_report.c"

    def test_crash_summary_across_boots(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        with tempfile.TemporaryDirectory() as tmpdir:
            binary = Path(tmpdir) / "link_error_report_harness"
            compiled = subprocess.run(
                [
                    *cc, "-std=c11", "-D_GNU_SOURCE", "-DLINK_FAKE_CUSTOM_TIMER=1",
                    f'-DRETAINED_ATTR=__attribute__((section("{RETAINED_SECTION}")))',
                    "-Wall", "-Wextra", "-Werror", "-g",
                    *sanitizer_flags(),
                    "-I", str(ROOT / "tests" / "link_fakes"),
                    "-I", str(ROOT / "main"),
                    str(ROOT / "tests" / "link_error_report_harness.c"),
                    str(self.IMPLEMENTATION),
                    str(ROOT / "tests" / "link_fakes" / "cJSON.c"),
                    "-o", str(binary),
                ],
                text=True, capture_output=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            env = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                   "UBSAN_OPTIONS": "halt_on_error=1"}
            ran = subprocess.run([str(binary)], text=True, capture_output=True, env=env)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

        reports: dict[str, list[dict]] = {}
        for line in ran.stdout.splitlines():
            label, _, payload = line.partition("=")
            self.assertLess(len(payload), 512)
            message = json.loads(payload)
            self.assertEqual(set(message), {"method", "report"})
            self.assertEqual(message["method"], "link.error_report")
            reports.setdefault(label, []).append(message["report"])

        # The crashed version and binary survive a rollback to 1.0.8, uptime
        # rounds down, and the first of two nested panics is the one reported.
        self.assertEqual(
            {"method": "link.error_report", "report": reports["panic"][0]},
            DOCUMENTED_EXAMPLE,
        )
        self.assertEqual(
            reports["after_panic"],
            [{"schema_version": 1, "kind": "crash", "reason": "watchdog",
              "consecutive_count": 2, "version": "1.0.8",
              "build_sha": "0fb2c3d4e5f60718"}],
        )
        self.assertEqual(
            reports["no_record"],
            [{"schema_version": 1, "kind": "crash", "reason": "brownout",
              "consecutive_count": 1}],
        )
        self.assertEqual(
            [(r["reason"], r["consecutive_count"]) for r in reports["in_a_row"]],
            [("panic", 1), ("interrupt_watchdog", 2), ("task_watchdog", 3),
             ("watchdog", 4), ("brownout", 5), ("efuse", 6),
             ("power_glitch", 7), ("cpu_lockup", 8)],
        )
        self.assertEqual(reports["after_normal_reset"][0]["consecutive_count"], 1)

        (abort,) = reports["abort"]
        self.assertEqual(abort["uptime_seconds"], 7)
        self.assertEqual(set(abort["fault"]), {"cause", "detail"})
        self.assertEqual(abort["fault"]["cause"], "abort")
        self.assertEqual(abort["fault"]["detail"], 'assert "a"    ' + "x" * 81)

        # A panic before error_report_init() in its boot isn't pinned on the
        # previous boot's record: the reset is reported, with nothing about a
        # build or fault the record can't vouch for.
        for label in ("early_abort", "startup_panic"):
            self.assertEqual(
                reports[label],
                [{"schema_version": 1, "kind": "crash", "reason": "panic",
                  "consecutive_count": 1}],
                label,
            )
        # It still counts toward a run of crashes, without the details of the
        # earlier crash it replaces.
        self.assertEqual(
            [(r["consecutive_count"], set(r)) for r in
             reports["crash_then_early"] + reports["crash_then_two_early"]],
            [(n, {"schema_version", "kind", "reason", "consecutive_count"})
             for n in (2, 3)],
        )

        # Restarts before registering (pairing, a deep-sleep wake) keep the
        # report until it is sent, and still end the run of crashes.
        self.assertEqual(
            reports["unsent"],
            [{"schema_version": 1, "kind": "crash", "reason": "panic",
              "consecutive_count": 1, "version": "1.0.9",
              "build_sha": "123456789abcdef0", "uptime_seconds": 42,
              "fault": {"address": "0x42002000", "cause": "Store access fault"}}],
        )
        (replaced,) = reports["replaced"]
        self.assertEqual(replaced["consecutive_count"], 1)
        self.assertEqual(replaced["fault"],
                         {"address": "0x42004000", "cause": "Illegal instruction"})


def _function(source: str, signature: str) -> str:
    start = source.index(signature)
    return source[start : source.index("\n}\n", start) + 3]


# Fakes for the reset paths: a waiting report is s_report, and each step's
# result is set per case.
RESET_FAKES = r"""
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#define CONFIG_HOMEHUB_ERROR_REPORT 1
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
#define LED_STATE_ERROR 0
#define pdPASS 1
typedef enum { SETUP_RESET_UNPAIR, SETUP_RESET_KEEP_DEVICE_KEY, SETUP_RESET_FAILED_SETUP } setup_reset_scope_t;
typedef enum { WS_CONTROL_SET_VM, WS_CONTROL_RESET_VM, WS_CONTROL_UNPAIR } ws_control_action_t;
typedef struct { ws_control_action_t action; char *url; bool setup_credentials_cleared; } ws_control_args_t;
typedef struct cJSON cJSON;
static const char *TAG = "test";
static bool s_report, s_wipe_ok, s_links_ok, s_task_ok;
static int s_restarts;
/* A failed erase left its record stored (s_recorded: boot finishes it), or not (queued again). */
static bool s_recorded;
static bool config_owner_reset_recorded(void) { return s_recorded; }
static atomic_bool s_unpair_pending;   /* a failed unpair handed to the app task */
static void queue_failed_reset(setup_reset_scope_t scope) {
    if (scope == SETUP_RESET_UNPAIR) atomic_store(&s_unpair_pending, true);
}
static void setup_stage_set(const char *s) { (void)s; }
static void config_release_setup_hold(void) {}   /* config_store.c's: no hold here */
/* Every unpair forgets the Wi-Fi driver's and Muse's copies of the network too (forget_wifi). */
static bool owner_data_forget_making_room(const char *s, bool forget_wifi, bool b) { (void)s; (void)b; assert(forget_wifi); return true; }
static void ui_set_status(const char *s) { (void)s; }
static void led_status_set_state(int s) { (void)s; }
static void ble_server_send_status(const char *s) { (void)s; }
static bool setup_wipe_to_clean(setup_reset_scope_t s) { (void)s; return s_wipe_ok; }
static bool clear_setup_credentials(setup_reset_scope_t s) { (void)s; return s_wipe_ok; }
static bool passcode_forget(const char *s) { (void)s; return true; }
static bool forget_owner_live(bool keep_phone) { (void)keep_phone; return s_links_ok; }
static void error_report_discard(void) { s_report = false; }
static bool link_events_forget_owner(void) { return true; }   /* its own test: test_link_events.py */
static void finish_setup_reset_with_gate_held(void) {}
static bool operation_gate_take(int ms, const char *who) { (void)ms; (void)who; return true; }
static void operation_gate_give(void) {}
static const char *ws_control_action_name(ws_control_action_t a) { (void)a; return "test"; }
static cJSON *command_error(const char *code, const char *msg) { (void)code; (void)msg; return NULL; }
static cJSON *command_ok_accepted(void) { return NULL; }
static void free_ws_control_args(ws_control_args_t *a) { free(a); }
static void restart_after_setup_reset(void) { s_restarts++; }
static void ws_control_task(void *a) { free_ws_control_args(a); }
static int xTaskCreate(void (*fn)(void *), const char *n, int stack, void *arg, int prio, void *handle) {
    (void)n; (void)stack; (void)prio; (void)handle;
    if (!s_task_ok) return 0;
    fn(arg);   /* the worker: what it does after the answer doesn't count here */
    return pdPASS;
}
"""


class LinkErrorReportResetTest(unittest.TestCase):
    """A waiting crash report goes once the pairing is erased, so it never
    reaches whoever pairs the device next, whatever fails after the erase."""

    def run_harness(self, functions: list[str], main: str) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        source = (ROOT / "main" / "app.c").read_text()
        harness = RESET_FAKES + "".join(_function(source, f) for f in functions) + main
        with tempfile.TemporaryDirectory() as tmpdir:
            src = Path(tmpdir) / "reset_report.c"
            binary = Path(tmpdir) / "reset_report"
            src.write_text(harness)
            compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Werror", "-Wno-unused-function",
                                       str(src), "-o", str(binary)], capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_reset_and_unpair_drop_a_waiting_report(self) -> None:
        self.run_harness(["static bool reset_setup_with_gate_held("], r"""
static bool kept(setup_reset_scope_t scope, bool wipe_ok, bool links_ok) {
    s_report = true; s_wipe_ok = wipe_ok; s_links_ok = links_ok;
    (void)reset_setup_with_gate_held("test", scope, NULL);
    return s_report;
}
int main(void) {
    assert(!kept(SETUP_RESET_UNPAIR, true, true));           /* a factory reset or an unpair */
    assert(!kept(SETUP_RESET_UNPAIR, true, false));          /* an unpair whose bonds weren't erased */
    assert(!kept(SETUP_RESET_KEEP_DEVICE_KEY, true, true));  /* a refused token: its owner's data goes too */
    assert(kept(SETUP_RESET_UNPAIR, false, true));           /* nothing erased: still paired */
    /* Its record stored, a later step failed: gone before the restart (boot finishes it). */
    s_recorded = true;
    assert(!kept(SETUP_RESET_UNPAIR, false, true));
    assert(kept(SETUP_RESET_KEEP_DEVICE_KEY, false, true));  /* a refused token's: the same owner */
    s_recorded = false;
    return 0;
}
""")

    def test_a_first_setups_vm_check_never_carries_a_report_from_before_it(self) -> None:
        # The VM check opens the new owner's session, which sends a waiting report once registered: on every build that
        # checks (a Wi-Fi gadget with BLE audio too), the report from before the setup is gone when the session opens.
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        source = (ROOT / "main" / "app.c").read_text()
        body = source[source.index("static void on_provision("):]
        start = body.index("    if (check_vm) {")
        block = body[start:body.index("vm_checked = true;\n    }", start) + len("vm_checked = true;\n    }")]
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#define CONFIG_HOMEHUB_ERROR_REPORT 1
#define CONFIG_MUSE_GADGET_BLE_AUDIO @AUDIO@
static bool s_report, s_opened_with_report;
static void error_report_discard(void) { s_report = false; }
static void setup_stage_set(const char *s) { (void)s; }
static void noise_ctrl_set_node_id(const char *s) { (void)s; }
static const char *identity_setup_node_id(void) { return "gadget-000001"; }
static int64_t esp_timer_get_time(void) { return 1; }
static int64_t vm_api_last_request_us(void) { return 0; }
static int64_t vm_api_last_answer_us(void) { return 0; }
/* The new owner's session: registered, it sends a report still waiting (noise_control.cpp). */
static bool connect_preferred_vm_with_gate_held(uint32_t g) { (void)g; s_opened_with_report = s_report; return true; }
static void setup_fail_for_session(const char *a, const char *b, const char *c, uint32_t g) {
    (void)a; (void)b; (void)c; (void)g;
}
static bool check(bool check_vm) {
    uint32_t session_generation = 7;
    bool vm_checked = false;
@BLOCK@
done:
    return vm_checked;
}
int main(void) {
    s_report = true;
    s_opened_with_report = false;
    assert(check(true) && !s_opened_with_report);
    return 0;
}
""".replace("@BLOCK@", block)
        for audio in (0, 1):
            with self.subTest(ble_audio=audio), tempfile.TemporaryDirectory() as tmpdir:
                src, binary = Path(tmpdir) / "vm_check.c", Path(tmpdir) / "vm_check"
                src.write_text(harness.replace("@AUDIO@", str(audio)))
                compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Werror", "-Wno-unused-function",
                                           "-Wno-unused-label", str(src), "-o", str(binary)],
                                          capture_output=True, text=True)
                self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
                ran = subprocess.run([str(binary)], capture_output=True, text=True)
                self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_server_unpair_drops_a_waiting_report_before_answering(self) -> None:
        self.run_harness(["static cJSON *queue_ws_control("], r"""
static bool kept(ws_control_action_t action, bool wipe_ok, bool links_ok, bool task_ok) {
    s_report = true; s_wipe_ok = wipe_ok; s_links_ok = links_ok; s_task_ok = task_ok; s_restarts = 0;
    (void)queue_ws_control(action, NULL);
    return s_report;
}
int main(void) {
    assert(!kept(WS_CONTROL_UNPAIR, true, true, true));      /* device.unpair accepted */
    assert(!kept(WS_CONTROL_UNPAIR, true, false, true));     /* bonds not erased: an error, still unpaired */
    assert(s_restarts == 1);   /* and restarted: writes are held until then, so it comes back ready to set up */
    assert(!kept(WS_CONTROL_UNPAIR, true, true, false));     /* no worker: restarts */
    assert(s_restarts == 1);
    assert(kept(WS_CONTROL_UNPAIR, false, true, true));      /* nothing erased: still paired */
    assert(s_restarts == 0 && atomic_load(&s_unpair_pending));   /* the app task tries it again */
    atomic_store(&s_unpair_pending, false);
    /* Its record stored, a later step failed: gone before the restart (writes are held until it). */
    s_recorded = true;
    assert(!kept(WS_CONTROL_UNPAIR, false, true, true));
    assert(s_restarts == 1 && !atomic_load(&s_unpair_pending));
    s_recorded = false;
    assert(kept(WS_CONTROL_SET_VM, true, true, true));       /* not an unpair */
    return 0;
}
""")


if __name__ == "__main__":
    unittest.main()
