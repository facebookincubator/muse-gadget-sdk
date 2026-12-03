# Copyright (c) Meta Platforms, Inc. and affiliates.
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Planned restarts run on a stack sized for them.

muse_restart() runs its pre step (mg_ble's link close), a log line and
esp_restart()'s shutdown handlers on its caller's stack, about 2.8 KB on the
S3 gadget builds. Only the restart tasks are sized for that
(MUSE_RESTART_TASK_STACK). A timer callback (the esp_timer task's 3.5 KB),
NimBLE's host (4 KB, its own frames beneath the event), a console's, a key
watch's or the UI's task hands the restart to the restart task with
muse_restart_soon(). This compiles that hand-off and the sites that use it,
and checks that nothing else calls muse_restart() itself.
"""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
FIRMWARE = (ROOT / "main", ROOT / "components", ROOT / "components_mosaico")

# Where muse_restart() itself may run: a task sized for it, or the fallback
# when no restart task can start.
DIRECT = {
    ("components/muse_restart/muse_restart.c", "later_task"): "the restart task, MUSE_RESTART_TASK_STACK",
    ("components/muse_restart/muse_restart.c", "muse_restart_soon_after"): "no restart task: on the caller's stack",
    ("main/ota.c", "ota_task"): "the OTA task's own 16 KB",
}
# Where a plain esp_restart() may stay: restarts out of a failure, unmarked on purpose so a loop of them still
# counts (muse_restart.h), and muse_restart()'s own. Every planned restart goes through muse_restart(); a failure
# restart off a small stack goes through muse_restart_failure_soon().
BARE = {
    ("components/muse_restart/muse_restart.c", "muse_restart"): "the marked restart's own (but on the S31)",
    ("components/muse_restart/muse_restart.c", "restart_failure"): "a failure restart, on the restart task",
    ("components/muse_restart/muse_restart.c", "muse_restart_failure_soon"): "no restart task: on the caller's stack",
    ("components/muse_restart/muse_restart.c", "failure_task"): "bench: a plain restart on purpose (its own task)",
    ("components/muse_restart/muse_bootguard.c", "muse_bootguard_begin"): "into ROM download mode, at boot",
    ("components/muse_restart/muse_bootguard.c", "on_healthy"): "the guard's failed boot: no link to close",
    ("components/muse_restart/muse_bootguard.c", "muse_bootguard_tick_reachable"): "the guard's lost link: none to close",
    ("main/ble_server.c", "shutdown_stack"): "a BLE stack that won't stop",
}
# Callers on someone else's stack, each through muse_restart_soon() (or _after()).
HANDED_OFF = {
    "main/app.c": ("on_provision", "restart_after_setup_reset"),
    "components/muse/muse_settings.c": ("muse_settings_set_apps_on",),
    "components/muse_gadget_ble/mg_ble.c": ("restart_after", "restart_fire", "mg_ble_gap_event"),
    "main/ble_server.c": ("safeid_back",),
    "components/muse/muse_f2.c": ("restart_now",),
    "main/sdk_token_console.c": ("sdk_token_console_command",),
    "main/muse_glue.c": ("op_sdk_token_set",),
    "components/muse/muse_input.c": ("restart", "console_command", "safe_console_line"),
    "components/muse/muse_settings_ui.c": ("muse_settings_ui_restart",),
    "components/muse_restart/muse_bootguard.c": ("muse_bootguard_enter_safe", "muse_bootguard_leave_safe"),
}


def function(source, name):
    """The definition of name (its first line at column 0), braces included."""
    m = re.search(r"^[A-Za-z_][^\n;]*\b" + re.escape(name) + r"\s*\([^;{]*\)\s*\{", source, re.M)
    if not m:
        raise AssertionError(f"no definition of {name}")
    depth, end = 1, m.end()
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[m.start():end]


def code_only(source):
    """Comments and string literals blanked, newlines kept (so offsets and lines stay)."""
    def blank(m):
        return re.sub(r"[^\n]", " ", m.group())
    return re.sub(r'/\*.*?\*/|//[^\n]*|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'', blank, source, flags=re.S)


HEADER = re.compile(r"^(?!(?:if|for|while|switch|return|else|do|case|typedef|struct|enum|union)\b)"
                    r"[A-Za-z_][\w \t*]*?\b([A-Za-z_]\w*)\s*\(")


def enclosing(code, pos):
    """The function a position is in: the nearest definition line above it, at column 0."""
    for line in reversed(code[:pos].split("\n")):
        line = re.sub(r"__attribute__\(\(\w+\)\)\s*", "", line)
        m = HEADER.match(line)
        if m and not line.rstrip().endswith(";"):
            return m.group(1)
    return None


HARNESS = r'''
#include <assert.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "token_fp.h"
typedef enum { MUSE_RESTART_OTHER = 1, MUSE_RESTART_CONSOLE, MUSE_RESTART_OTA, MUSE_RESTART_SETUP } muse_restart_why_t;
/* The restart task, and muse_restart() on the caller's stack (noreturn: back to the scenario). */
static bool task_starts = true;
static int tasks, task_why = -1, task_core = 99, restarts, restart_why = -1;
static uint32_t task_delay = 99;
static jmp_buf restarted;
static bool muse_restart_later(muse_restart_why_t why, int core, uint32_t delay_ms) {
    if (!task_starts) return false;
    tasks++, task_why = why, task_core = core, task_delay = delay_ms;
    return true;
}
static void muse_restart(muse_restart_why_t why) { restarts++, restart_why = why; longjmp(restarted, 1); }
#include <stdarg.h>
static void log_args(const char *fmt, ...) { (void)fmt; }   /* evaluated, not printed */
#define ESP_LOGI(tag, ...) ((void)(tag), log_args(__VA_ARGS__))
#define ESP_LOGW(tag, ...) ((void)(tag), log_args(__VA_ARGS__))
#define ESP_LOGE(tag, ...) ((void)(tag), log_args(__VA_ARGS__))
static const char *TAG = "test";
/* mg_ble.c's timer and link */
#define CONFIG_MUSE_GADGET_BLE_SMP 0
#define ESP_OK 0
#define BLE_HS_CONN_HANDLE_NONE 0xffff
#define BLE_ERR_REM_USER_CONN_TERM 0x13
typedef struct esp_timer { int unused; } *esp_timer_handle_t;
typedef struct { void (*callback)(void *); const char *name; } esp_timer_create_args_t;
static struct esp_timer the_timer;
static bool timer_creates = true;
static int arms, terminates, terminate_rc;
static uint64_t armed_us;
static int esp_timer_create(const esp_timer_create_args_t *a, esp_timer_handle_t *h) {
    (void)a;
    if (!timer_creates) return -1;
    *h = &the_timer;
    return ESP_OK;
}
static int esp_timer_start_once(esp_timer_handle_t t, uint64_t us) { assert(t); arms++, armed_us = us; return ESP_OK; }
static int esp_timer_stop(esp_timer_handle_t t) { assert(t); return ESP_OK; }
static int ble_gap_terminate(uint16_t conn, uint8_t why) { (void)conn, (void)why; terminates++; return terminate_rc; }
static void host_close_check(int reason) { (void)reason; }
static volatile uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static esp_timer_handle_t s_restart_timer;
static volatile int s_restart_why;
static volatile bool s_restart_on_disc, s_restart_closing;
static void restart_fire(void *arg);
/* sdk_token_console.c's command */
static uint32_t delayed_ms;
#define pdMS_TO_TICKS(ms) (ms)
static void vTaskDelay(uint32_t ms) { delayed_ms += ms; }
static bool proxy_command(const char *line) { (void)line; return false; }
static bool muse_restart_hang_word(const char *line, char *out, size_t n) { (void)line, (void)out, (void)n; return false; }
static bool muse_bootguard_console_word(const char *line, char *out, size_t n) { (void)line, (void)out, (void)n; return false; }
static bool identity_sdk_token_valid(const char *t) { return !strncmp(t, "mgst_", 5); }
static bool identity_set_sdk_token(const char *t) { (void)t; return true; }
const char *token_fp_text(const char *secret, char out[TOKEN_FP_TEXT_LEN]) { (void)secret; strcpy(out, "fp"); return out; }
typedef struct { const char *version; } esp_app_desc_t;
static const esp_app_desc_t s_desc = { "test" };
static const esp_app_desc_t *esp_app_get_description(void) { return &s_desc; }
'''

MAIN = r'''
static void disconnect(int reason) {
    struct { struct { int reason; } disconnect; } event = { { reason } }, *ev = &event;
    @DISCONNECT@
}
int main(int argc, char **argv) {
    assert(argc == 2);
    const char *s = argv[1];
    if (setjmp(restarted)) {
        printf("restarted here why=%d tasks=%d\n", restart_why, tasks);
        return 0;
    }
    if (!strcmp(s, "soon")) {
        muse_restart_soon(MUSE_RESTART_SETUP);
        muse_restart_soon(MUSE_RESTART_CONSOLE);   /* one on its way: nothing more */
    } else if (!strcmp(s, "soon_no_task")) {
        task_starts = false;
        muse_restart_soon(MUSE_RESTART_OTA);
    } else if (!strcmp(s, "soon_after")) {
        muse_restart_soon_after(MUSE_RESTART_SETUP, 500);
        muse_restart_soon(MUSE_RESTART_CONSOLE);   /* one on its way: nothing more */
    } else if (!strcmp(s, "soon_after_no_task")) {
        task_starts = false;
        muse_restart_soon_after(MUSE_RESTART_SETUP, 500);   /* at once, on this stack */
    } else if (!strcmp(s, "fire_no_link")) {
        s_restart_why = MUSE_RESTART_OTA;
        restart_fire(NULL);
    } else if (!strcmp(s, "fire_link_disconnect")) {
        s_restart_why = MUSE_RESTART_CONSOLE;
        s_restart_timer = &the_timer;
        s_conn = 7;
        restart_fire(NULL);   /* LL terminate, the 300 ms backstop armed */
        printf("terminates=%d arms=%d armed_ms=%u tasks=%d\n", terminates, arms, (unsigned)(armed_us / 1000), tasks);
        disconnect(0x16);   /* NimBLE's host, in the disconnect event */
        restart_fire(NULL);   /* the backstop after all */
    } else if (!strcmp(s, "fire_link_backstop")) {
        s_restart_why = MUSE_RESTART_CONSOLE;
        s_restart_timer = &the_timer;
        s_conn = 7;
        restart_fire(NULL);
        restart_fire(NULL);   /* no disconnect event in 300 ms */
    } else if (!strcmp(s, "after_no_timer")) {
        timer_creates = false;
        restart_after(200, MUSE_RESTART_OTA);
        printf("arms=%d\n", arms);
    } else if (!strcmp(s, "safeid_back")) {
        safeid_back(NULL);
    } else if (!strcmp(s, "f2_restart_now")) {
        restart_now(NULL);
    } else if (!strcmp(s, "sdk_token")) {
        bool taken = sdk_token_console_command("sdk_token=mgst_abc");
        printf("taken=%d delayed_ms=%u\n", taken, (unsigned)delayed_ms);
    } else {
        return 2;
    }
    printf("returned tasks=%d why=%d core=%d delay=%u restarts=%d\n", tasks, task_why, task_core, (unsigned)task_delay,
           restarts);
    return 0;
}
'''


LATER = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
typedef enum { MUSE_RESTART_OTHER = 1, MUSE_RESTART_CONSOLE, MUSE_RESTART_OTA, MUSE_RESTART_SETUP,
               MUSE_RESTART_SAFE_OFF, MUSE_RESTART_SAFE_ON, MUSE_RESTART_WHY_COUNT } muse_restart_why_t;
typedef int BaseType_t;
typedef void (*TaskFunction_t)(void *);
#define pdPASS 1
#define portNUM_PROCESSORS 2
#define tskNO_AFFINITY 0x7fffffff
#define configMAX_PRIORITIES 25
#define MUSE_RESTART_TASK_STACK 4096
#define pdMS_TO_TICKS(ms) (ms)
static struct { TaskFunction_t fn; void *arg; int core; unsigned stack; } tasks[4];
static int ntasks;
static BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, unsigned stack, void *arg, unsigned prio,
                                          void *handle, BaseType_t core) {
    (void)name, (void)prio, (void)handle;
    tasks[ntasks].fn = fn, tasks[ntasks].arg = arg, tasks[ntasks].core = core, tasks[ntasks].stack = stack;
    ntasks++;
    return pdPASS;
}
static uint32_t delayed;
static void vTaskDelay(uint32_t ms) { delayed = ms; }
static void muse_restart(muse_restart_why_t why) { printf("restart why=%d after=%u\n", why, (unsigned)delayed); }
@SOURCES@
int main(void) {
    /* Two requests before either task runs (an OTA's disconnect, a console's restart=0): each keeps its own. */
    assert(muse_restart_later(MUSE_RESTART_OTA, -1, 0) && muse_restart_later(MUSE_RESTART_CONSOLE, 0, 300));
    assert(!muse_restart_later(MUSE_RESTART_CONSOLE, -1, 7u * 24 * 3600 * 1000) && ntasks == 2);   /* refused, not cut short */
    assert(!muse_restart_later((muse_restart_why_t)0, -1, 0) && !muse_restart_later(MUSE_RESTART_WHY_COUNT, -1, 0) && ntasks == 2);
    for (int i = 0; i < ntasks; i++) {
        printf("task core=%d stack=%u: ", tasks[i].core, tasks[i].stack);
        tasks[i].fn(tasks[i].arg);
    }
    return 0;
}
'''


class RestartStack(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        restart = (ROOT / "components/muse_restart/muse_restart.c").read_text()
        ble = (ROOT / "components/muse_gadget_ble/mg_ble.c").read_text()
        disc = re.search(r"case BLE_GAP_EVENT_DISCONNECT:\n(.*?)#if CONFIG_MUSE_GADGET_BLE_SMP", ble, re.S)
        assert disc, "mg_ble.c's disconnect event"
        sources = "\n".join([
            function(restart, "muse_restart_soon_after"), function(restart, "muse_restart_soon"),
            function(ble, "restart_after"), function(ble, "restart_fire"),
            function((ROOT / "main/ble_server.c").read_text(), "safeid_back"),
            function((ROOT / "components/muse/muse_f2.c").read_text(), "restart_now"),
            re.search(r'^#define COMMAND "[^"]*"$', (ROOT / "main/sdk_token_console.c").read_text(), re.M).group(),
            function((ROOT / "main/sdk_token_console.c").read_text(), "sdk_token_console_command"),
        ])
        cls.tmp = tempfile.TemporaryDirectory()
        stage = Path(cls.tmp.name)
        (stage / "restart.c").write_text(HARNESS + sources + MAIN.replace("@DISCONNECT@", disc.group(1)))
        cls.exe = str(stage / "restart")
        subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-Wno-unused-function", "-fsanitize=address,undefined", "-I", str(ROOT / "main"),
                        str(stage / "restart.c"), "-o", cls.exe], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_scenario(self, name):
        out = subprocess.run([self.exe, name], check=True, capture_output=True, text=True).stdout
        return out.strip().splitlines()

    def test_soon_hands_off_to_the_restart_task(self):
        # The restart task at once, from any core; the caller returns; a second call adds nothing.
        self.assertEqual(self.run_scenario("soon"), ["returned tasks=1 why=4 core=-1 delay=0 restarts=0"])

    def test_soon_restarts_on_the_callers_stack_without_a_task(self):
        self.assertEqual(self.run_scenario("soon_no_task"), ["restarted here why=3 tasks=0"])

    def test_soon_after_waits_on_the_restart_task(self):
        # Link's setup restarts: the restart task waits the delay; without one, at once on this stack.
        self.assertEqual(self.run_scenario("soon_after"), ["returned tasks=1 why=4 core=-1 delay=500 restarts=0"])
        self.assertEqual(self.run_scenario("soon_after_no_task"), ["restarted here why=4 tasks=0"])

    def test_timer_and_ble_host_restarts_leave_their_stacks(self):
        # mg_ble's esp_timer callback (no link, or after the 300 ms backstop) and its disconnect event on
        # NimBLE's host: the restart task does the restart; the link close and the backstop stay.
        self.assertEqual(self.run_scenario("fire_no_link"), ["returned tasks=1 why=3 core=-1 delay=0 restarts=0"])
        self.assertEqual(self.run_scenario("fire_link_disconnect"),
                         ["terminates=1 arms=1 armed_ms=300 tasks=0",
                          "returned tasks=1 why=2 core=-1 delay=0 restarts=0"])
        self.assertEqual(self.run_scenario("fire_link_backstop"),
                         ["returned tasks=1 why=2 core=-1 delay=0 restarts=0"])
        # No timer for the delay: at once, and the missing timer never armed.
        self.assertEqual(self.run_scenario("after_no_timer"),
                         ["arms=0", "returned tasks=1 why=3 core=-1 delay=0 restarts=0"])

    def test_other_timer_callbacks_and_the_console_leave_their_stacks(self):
        for scenario in ("safeid_back", "f2_restart_now"):
            with self.subTest(scenario):
                self.assertEqual(self.run_scenario(scenario), ["returned tasks=1 why=2 core=-1 delay=0 restarts=0"])
        # Link's console (4 KB UART / USB tasks): its answer still gets its 500 ms first.
        self.assertEqual(self.run_scenario("sdk_token"),
                         ["@sdk_token ok", "taken=1 delayed_ms=500", "returned tasks=1 why=4 core=-1 delay=0 restarts=0"])

    def test_each_restart_task_owns_its_request(self):
        restart = (ROOT / "components/muse_restart/muse_restart.c").read_text()
        sources = "\n".join([re.search(r"^_Static_assert\(MUSE_RESTART_WHY_COUNT[^\n]*$", restart, re.M).group(),
                             function(restart, "later_task"), function(restart, "muse_restart_later")])
        with tempfile.TemporaryDirectory() as tmp:
            src, exe = Path(tmp) / "later.c", str(Path(tmp) / "later")
            src.write_text(LATER.replace("@SOURCES@", sources))
            subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", str(src), "-o", exe], check=True)
            out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout.splitlines()
        self.assertEqual(out, ["task core=2147483647 stack=4096: restart why=3 after=0",
                               "task core=0 stack=4096: restart why=2 after=300"])

    def test_only_sized_tasks_call_muse_restart(self):
        found = set()
        for top in FIRMWARE:
            for path in sorted(top.rglob("*.c")) + sorted(top.rglob("*.cpp")):
                rel = path.relative_to(ROOT).as_posix()
                if "/tests/" in rel or "managed_components" in rel:
                    continue
                code = code_only(path.read_text(errors="replace"))
                for m in re.finditer(r"\bmuse_restart\s*\(", code):
                    line = code[code.rfind("\n", 0, m.start()) + 1:code.find("\n", m.start())]
                    if line.startswith("void muse_restart("):
                        continue   # its definition
                    found.add((rel, enclosing(code, m.start())))
        unexpected = sorted(found - set(DIRECT))
        self.assertFalse(unexpected, f"muse_restart() on a stack not sized for it (use muse_restart_soon()): {unexpected}")
        self.assertEqual(found, set(DIRECT), "a sized caller moved or went: update DIRECT")

    def test_plain_esp_restart_only_out_of_failures(self):
        found = set()
        for top in FIRMWARE:
            for path in sorted(top.rglob("*.c")) + sorted(top.rglob("*.cpp")):
                rel = path.relative_to(ROOT).as_posix()
                if "/tests/" in rel or "managed_components" in rel:
                    continue
                code = code_only(path.read_text(errors="replace"))
                for m in re.finditer(r"\besp_restart\s*\(", code):
                    found.add((rel, enclosing(code, m.start())))
        unexpected = sorted(found - set(BARE))
        self.assertFalse(unexpected, "a plain esp_restart() (a planned restart: muse_restart() or muse_restart_soon(); "
                                     f"a failure off a small stack: muse_restart_failure_soon()): {unexpected}")
        self.assertEqual(found, set(BARE), "an allowed esp_restart() moved or went: update BARE")
        # The video watch's stuck panel, on the esp_timer task: off its stack, unmarked.
        stuck = function(code_only((ROOT / "components/muse/muse_video.c").read_text()), "stuck_check")
        self.assertIn("muse_restart_failure_soon();", stuck)

    def test_failure_restart_leaves_the_callers_stack(self):
        restart = (ROOT / "components/muse_restart/muse_restart.c").read_text()
        sources = "\n".join([function(restart, "run_pre"), function(restart, "restart_failure"),
                             function(restart, "failure_restart_task"),
                             function(restart, "muse_restart_failure_soon")])
        harness = r"""
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef int BaseType_t;
typedef void (*TaskFunction_t)(void *);
#define pdPASS 1
#define tskNO_AFFINITY 0x7fffffff
#define configMAX_PRIORITIES 25
#define MUSE_RESTART_TASK_STACK 4096
#define ESP_LOGW(tag, ...) ((void)(tag))
static const char *TAG = "test";
static bool task_starts = true;
static int tasks, restarts, pres;
static unsigned task_stack;
static TaskFunction_t task_fn;
static BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, unsigned stack, void *arg,
                                          unsigned prio, void *handle, BaseType_t core) {
    (void)name, (void)arg, (void)prio, (void)handle, (void)core;
    if (!task_starts) return 0;
    tasks++, task_stack = stack, task_fn = fn;
    return pdPASS;
}
static void esp_restart(void) { restarts++; }
static void pre(void) { pres++; }
static void (*s_pre)(void) = pre;
static volatile bool s_pre_ran;
@SOURCES@
int main(int argc, char **argv) {
    assert(argc == 2);
    if (!strcmp(argv[1], "soon")) {
        muse_restart_failure_soon();
        muse_restart_failure_soon();   /* one on its way: nothing more */
        printf("tasks=%d stack=%u restarts=%d\n", tasks, task_stack, restarts);
        task_fn(NULL);                 /* the restart task: the links closed, then the restart */
        printf("pres=%d restarts=%d\n", pres, restarts);
    } else {
        task_starts = false;
        muse_restart_failure_soon();
        printf("tasks=%d pres=%d restarts=%d\n", tasks, pres, restarts);
    }
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            src, exe = Path(tmp) / "failure.c", str(Path(tmp) / "failure")
            src.write_text(harness.replace("@SOURCES@", sources))
            subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", str(src), "-o", exe], check=True)
            soon = subprocess.run([exe, "soon"], check=True, capture_output=True, text=True).stdout.splitlines()
            alone = subprocess.run([exe, "no_task"], check=True, capture_output=True, text=True).stdout.splitlines()
        self.assertEqual(soon, ["tasks=1 stack=4096 restarts=0", "pres=1 restarts=1"])
        self.assertEqual(alone, ["tasks=0 pres=0 restarts=1"])   # no task: here at once, without the pre step

    def test_borrowed_stacks_hand_off(self):
        for rel, names in HANDED_OFF.items():
            source = code_only((ROOT / rel).read_text())
            for name in names:
                with self.subTest(f"{rel}: {name}"):
                    self.assertRegex(function(source, name), r"\bmuse_restart_soon(_after)?\(")

    def test_the_restart_task_is_sized_for_it(self):
        header = (ROOT / "components/muse_restart/include/muse_restart.h").read_text()
        self.assertRegex(header, r"#define MUSE_RESTART_TASK_STACK 4096\b")
        later = function((ROOT / "components/muse_restart/muse_restart.c").read_text(), "muse_restart_later")
        self.assertIn("MUSE_RESTART_TASK_STACK", later)


if __name__ == "__main__":
    unittest.main()
