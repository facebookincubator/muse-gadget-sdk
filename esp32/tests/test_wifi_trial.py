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

"""A network a setup committed without hearing from Muse over it (wifi_trial_tick).

Boards that restart to reach Muse (BLE, Wi-Fi and TLS don't fit in their RAM at
once) and gadgets set up again commit a setup's network before Muse is reached
over it (test_link_open_wifi_setup). Runs app.c's real wifi_trial_tick() against
fakes of the trial (test_link_wifi_known tests the real one), the radio and the
clock:

- Muse answering over the network on trial keeps it: any answer from the API
  since the device joined it, or the VM session running. An answer from before
  that join (another network's) doesn't count.
- Two minutes on it without one (a captive portal's), summed over its
  connections (a network that keeps dropping goes all the same), more than
  WIFI_TRIAL_JOINS joins of it without one, no finished setup, or a revert
  owed (a re-setup cut short; nothing keeps the network then) put the networks
  from before back; the device leaves the network on trial for them.
- On another network or none, nothing is decided (it was never tried); nor
  when the link drops between reads, nor while another setup operation holds
  the gate, nor once the trial ended meanwhile; a revert that doesn't hold is
  tried again. A trial whose network is no longer saved just ends.
- A gadget's re-setup a power cut stopped (boot put its old setup back) puts
  the networks back too, from its trial (put_back_cut_resetup_wifi).
"""

from __future__ import annotations

import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402
from test_setup_ota_round import APP, ROOT, function_source  # noqa: E402


HARNESS = r'''
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wifi_known.h"

#define ESP_LOGI(tag, ...) ((void)(tag), (void)sizeof(printf(__VA_ARGS__)))
#define ESP_LOGW ESP_LOGI
static const char *TAG = "test";

static char g_events[32][32];
static int g_n;
static void ev(const char *e) { if (g_n < 32) snprintf(g_events[g_n++], sizeof(g_events[0]), "%s", e); }
static bool has(const char *e) {
    for (int i = 0; i < g_n; i++) if (!strcmp(g_events[i], e)) return true;
    return false;
}

static char g_trial[33];           /* the network on trial; "" for none */
static bool g_revert_ok = true;
static bool g_gate_free = true;
static bool g_ends_under_gate;     /* an edit ends the trial while the tick waits for the gate */
static bool g_saved = true;        /* the network on trial is among the saved ones */
static bool g_lookup_ok = true;    /* the saved networks could be read to tell */
static bool g_drops_between;       /* the link drops between reading its network and its join time */
static char g_on[33];              /* the network the device is on; "" off Wi-Fi */
static int64_t g_joined_us;        /* when it got its address there */
static int64_t g_now_us;
static int64_t g_answer_us;        /* when Muse's API last answered */
static bool g_session;             /* the VM session runs */
static bool g_set_up = true;
static atomic_bool s_link_wifi_left;
static uint32_t g_links;           /* connections that got an address since boot */
static int g_joins;                /* joins of the network on trial, as stored */
static bool g_owed;                /* a revert owed (a re-setup cut short) */
static __attribute__((unused)) uint32_t wifi_mgr_link_count(void) { return g_links; }
int wifi_known_trial_joins(int added) { return g_joins += added; }
bool wifi_known_trial_revert_owed(void) { return g_owed && g_trial[0]; }

bool wifi_known_trial_ssid(char *ssid, size_t cap) {
    if (!g_trial[0]) return false;
    snprintf(ssid, cap, "%s", g_trial);
    return true;
}
bool wifi_known_trial_end(void) { ev("keep"); g_trial[0] = '\0'; return true; }
bool wifi_known_lookup(const char *ssid, bool *found, wifi_known_auth_t *auth) {
    (void)ssid;
    *found = g_saved;
    *auth = WIFI_KNOWN_AUTH_OPEN;
    return g_lookup_ok;
}
bool wifi_known_trial_revert(void) {
    ev("revert");
    if (g_revert_ok) {
        g_trial[0] = '\0';
        g_owed = false;
    }
    return g_revert_ok;
}
static bool operation_gate_try(void) {
    ev("gate");
    if (g_gate_free && g_ends_under_gate) g_trial[0] = '\0';
    return g_gate_free;
}
static void operation_gate_give(void) { ev("ungate"); }
static bool wifi_mgr_connected_ssid(char *ssid, size_t cap) {
    if (!g_on[0]) return false;
    snprintf(ssid, cap, "%s", g_on);
    return true;
}
static int64_t wifi_mgr_connected_at_us(void) {
    if (g_drops_between) g_on[0] = '\0';
    return g_on[0] ? g_joined_us : 0;
}
static int64_t esp_timer_get_time(void) { return g_now_us; }
static int64_t vm_api_last_answer_us(void) { return g_answer_us; }
static bool noise_ctrl_is_connected(void) { return g_session; }
static bool config_setup_complete(void) { return g_set_up; }
static void wifi_mgr_disconnect(void) { ev("disconnect"); g_on[0] = '\0'; }

@DEFINE@
@FUNCTION@

#define EXPECT(cond, what) do { if (!(cond)) { \
    fprintf(stderr, "FAILED: %s\n  events:", what); \
    for (int i_ = 0; i_ < g_n; i_++) fprintf(stderr, " %s", g_events[i_]); \
    fprintf(stderr, "\n"); exit(1); } } while (0)

#define SEC 1000000LL

/* A new network on trial (Cafe1, Cafe2, ...: a trial of its own, its time at
 * 0); the device joined it at 100 s, now 101 s. */
static void reset(void) {
    static int trials;
    g_n = 0;
    snprintf(g_trial, sizeof(g_trial), "Cafe%d", ++trials);
    g_revert_ok = true;
    g_gate_free = true;
    g_ends_under_gate = false;
    g_drops_between = false;
    g_saved = true;
    g_lookup_ok = true;
    snprintf(g_on, sizeof(g_on), "%s", g_trial);
    g_joined_us = 100 * SEC;
    g_now_us = 101 * SEC;
    g_answer_us = 0;
    g_session = false;
    g_set_up = true;
    atomic_store(&s_link_wifi_left, false);
    g_links = 1;
    g_joins = 0;
    g_owed = false;
}

/* The device joins the network on trial again at `at` seconds (the
 * connections before, `between` of them, too short for a tick to see). */
static void rejoin(int at, int between) {
    snprintf(g_on, sizeof(g_on), "%s", g_trial);
    g_joined_us = at * SEC;
    g_links += 1 + between;
}

static void tick(void) { wifi_trial_tick(); }

int main(void) {
    // No trial: nothing to do, the gate untouched.
    reset();
    g_trial[0] = '\0';
    tick();
    EXPECT(g_n == 0, "no trial: nothing");

    // Muse's API answering over it since the join keeps it.
    reset();
    g_answer_us = 101 * SEC;
    tick();
    EXPECT(has("keep") && !has("revert") && !has("disconnect") && has("ungate"), "an answer keeps it");
    // So does the VM session running (back from a nap, no API call made).
    reset();
    g_session = true;
    tick();
    EXPECT(has("keep") && !has("revert"), "the VM session keeps it");

    // An answer from before this join (over the network the device was on
    // before) says nothing of this one.
    reset();
    g_answer_us = 99 * SEC;
    tick();
    EXPECT(!has("keep") && !has("revert"), "an earlier answer: still on trial");
    // Short of two minutes on it, it waits; at two minutes with no answer
    // (a captive portal's), the networks from before come back and the device
    // leaves it for them.
    g_now_us = g_joined_us + 119 * SEC;
    tick();
    EXPECT(!has("keep") && !has("revert"), "under two minutes: waits");
    g_now_us = g_joined_us + 120 * SEC;
    tick();
    EXPECT(has("revert") && has("disconnect") && atomic_load(&s_link_wifi_left), "two minutes, no answer: reverted");
    EXPECT(!has("keep"), "and not kept");

    // A new join of it starts the wait again: a nap's time off Wi-Fi isn't
    // counted against it.
    reset();
    g_now_us = 500 * SEC;
    g_joined_us = 450 * SEC;
    tick();
    EXPECT(!has("revert"), "joined again 50 s ago: waits");

    // On another network (an older saved one won the join): the network on
    // trial was never tried, so nothing is decided, however long; and Muse
    // answering over that one says nothing of it.
    reset();
    snprintf(g_on, sizeof(g_on), "Home");
    g_answer_us = 101 * SEC;
    g_now_us = 10000 * SEC;
    tick();
    EXPECT(!has("revert") && !has("keep") && !has("disconnect") && has("ungate"), "on another network: nothing");

    // The link dropping between reading its network and its join time: no
    // connection to judge, so nothing, even with no answer ever (0 >= 0).
    reset();
    g_answer_us = 0;
    g_drops_between = true;
    tick();
    EXPECT(!has("keep") && !has("revert"), "dropped between reads: nothing");
    reset();
    g_drops_between = true;
    g_now_us = g_joined_us + 600 * SEC;
    tick();
    EXPECT(!has("keep") && !has("revert"), "nor a revert");

    // The trial ended (a person's edit) while the tick waited for the gate:
    // nothing to revert, and the device stays on its network.
    reset();
    g_ends_under_gate = true;
    g_now_us = g_joined_us + 600 * SEC;
    tick();
    EXPECT(!has("revert") && !has("disconnect") && has("ungate"), "ended meanwhile: nothing");

    // Off Wi-Fi, nothing is decided, however long.
    reset();
    g_on[0] = '\0';
    g_now_us = 10000 * SEC;
    tick();
    EXPECT(!has("revert") && !has("keep") && has("ungate"), "off Wi-Fi: nothing");

    // The setup that saved it never finished (a power cut before its commit,
    // or unpaired since): back to the networks from before.
    reset();
    g_set_up = false;
    g_on[0] = '\0';
    tick();
    EXPECT(has("revert") && !has("disconnect"), "no setup: reverted");
    reset();
    g_set_up = false;
    g_answer_us = 101 * SEC;
    tick();
    EXPECT(has("revert") && has("disconnect") && !has("keep"), "no setup, on it: reverted and left");

    // The network on trial no longer saved (forgotten by firmware that knows
    // nothing of trials, a factory reset there): the trial ends, and nothing
    // it kept comes back, set up or not.
    for (int set_up = 0; set_up < 2; set_up++) {
        reset();
        g_saved = false;
        g_set_up = set_up;
        g_now_us = g_joined_us + 600 * SEC;
        tick();
        EXPECT(has("keep") && !has("revert") && !has("disconnect"), "not saved: trial over, nothing back");
    }
    // Saved networks that can't be read can't say it's gone: decided as ever.
    reset();
    g_saved = false;
    g_lookup_ok = false;
    g_now_us = g_joined_us + 120 * SEC;
    tick();
    EXPECT(has("revert"), "unreadable: decided as ever");

    // Time on it adds up over its connections: a network that keeps dropping
    // (here every minute, Muse never answering) goes once it has had two
    // minutes in all.
    reset();
    g_now_us = 159 * SEC;
    tick();                                    // 59 s
    rejoin(160, 0);
    g_now_us = 219 * SEC;
    tick();                                    // 118 s
    EXPECT(!has("revert"), "118 s over two connections: waits");
    rejoin(220, 0);
    g_now_us = 223 * SEC;
    tick();                                    // 121 s
    EXPECT(has("revert") && has("disconnect"), "121 s over three connections: reverted");
    // Time off it isn't counted.
    reset();
    g_now_us = 160 * SEC;
    tick();                                    // 60 s
    g_on[0] = '\0';
    g_now_us = 900 * SEC;
    tick();
    rejoin(1000, 0);
    g_now_us = 1059 * SEC;
    tick();                                    // 119 s
    EXPECT(!has("revert"), "time off it isn't counted");
    g_now_us = 1061 * SEC;
    tick();                                    // 121 s
    EXPECT(has("revert"), "two minutes on it in all: reverted");
    // Joins add up too, those too short for a tick to see included: past
    // WIFI_TRIAL_JOINS without an answer, it goes, however little time.
    reset();
    tick();                                    // join 1
    rejoin(110, 2);
    g_now_us = 111 * SEC;
    tick();                                    // joins 2-4
    EXPECT(!has("revert") && g_joins == 4, "four joins: waits");
    rejoin(120, 1);
    g_now_us = 121 * SEC;
    tick();                                    // joins 5, 6
    EXPECT(has("revert") && has("disconnect") && g_joins == 6, "six joins without an answer: reverted");
    // A trial that ended (an edit, here) and a later one by the same name:
    // the later one's time is its own.
    reset();
    g_now_us = 200 * SEC;
    tick();                                    // 100 s
    char name[33];
    snprintf(name, sizeof(name), "%s", g_trial);
    g_trial[0] = '\0';
    tick();                                    // no trial
    snprintf(g_trial, sizeof(g_trial), "%s", name);
    rejoin(300, 0);
    g_now_us = 330 * SEC;
    tick();                                    // 30 s of its own
    EXPECT(!has("revert"), "the same name again: its own time");

    // An answer over a later connection keeps it.
    reset();
    tick();
    rejoin(200, 3);
    g_answer_us = 201 * SEC;
    g_now_us = 202 * SEC;
    tick();
    EXPECT(has("keep") && !has("revert"), "an answer on a later join keeps it");

    // A revert owed (a re-setup a power cut stopped): done, whatever Muse
    // says over the network, and tried again until it holds.
    reset();
    g_owed = true;
    g_answer_us = 101 * SEC;
    g_session = true;
    tick();
    EXPECT(has("revert") && has("disconnect") && !has("keep"), "owed: reverted, not kept");
    reset();
    g_owed = true;
    g_revert_ok = false;
    g_answer_us = 101 * SEC;
    tick();
    EXPECT(has("revert") && !has("keep") && g_trial[0], "owed, the revert doesn't hold: still owed");
    g_n = 0;
    g_now_us = 102 * SEC;
    g_answer_us = 102 * SEC;
    tick();
    EXPECT(has("revert") && !has("keep") && g_trial[0], "Muse answering doesn't keep it");
    g_n = 0;
    g_revert_ok = true;
    tick();
    EXPECT(has("revert") && !g_trial[0], "tried again: reverted");

    // Another setup operation holding the gate: nothing decided now.
    reset();
    g_gate_free = false;
    g_now_us = g_joined_us + 600 * SEC;
    tick();
    EXPECT(has("gate") && !has("revert") && !has("keep") && !has("ungate"), "gate busy: nothing, quietly");

    // A revert that doesn't hold leaves the device where it is, and is tried
    // again at the next tick.
    reset();
    g_revert_ok = false;
    g_now_us = g_joined_us + 120 * SEC;
    tick();
    EXPECT(has("revert") && !has("disconnect") && g_trial[0], "revert failed: stays, still on trial");
    g_n = 0;
    g_revert_ok = true;
    tick();
    EXPECT(has("revert") && has("disconnect") && !g_trial[0], "tried again: reverted");

    puts("PASS wifi trial");
    return 0;
}
'''


CUT_RESETUP = r'''
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wifi_known.h"

#define ESP_LOGI(tag, ...) ((void)(tag), (void)sizeof(printf(__VA_ARGS__)))
#define ESP_LOGW ESP_LOGI
static const char *TAG = "test";
static char g_trial[33];
static int g_reverts;
static bool g_revert_ok = true;
bool wifi_known_trial_ssid(char *ssid, size_t cap) {
    if (!g_trial[0]) return false;
    snprintf(ssid, cap, "%s", g_trial);
    return true;
}
static bool g_owed;
bool wifi_known_trial_owe_revert(void) { if (g_trial[0]) g_owed = true; return g_trial[0]; }
bool wifi_known_trial_revert(void) {
    g_reverts++;
    if (g_revert_ok) {
        g_trial[0] = '\0';
        g_owed = false;
    }
    return g_revert_ok;
}

@FUNCTION@

#define EXPECT(cond, what) do { if (!(cond)) { fprintf(stderr, "FAILED: %s\n", what); exit(1); } } while (0)

int main(void) {
    // Boot put back the old setup of a re-provisioning a power cut stopped:
    // the network it began a trial for goes too.
    snprintf(g_trial, sizeof(g_trial), "Cafe");
    put_back_cut_resetup_wifi(true);
    EXPECT(g_reverts == 1 && !g_trial[0], "cut short: back to the networks from before");
    // No re-provisioning put back: a trial (an earlier setup's) runs on.
    snprintf(g_trial, sizeof(g_trial), "Cafe");
    g_reverts = 0;
    put_back_cut_resetup_wifi(false);
    EXPECT(g_reverts == 0 && g_trial[0], "nothing cut short: the trial stays");
    // No trial: nothing to put back.
    g_trial[0] = '\0';
    put_back_cut_resetup_wifi(true);
    EXPECT(g_reverts == 0, "no trial: nothing");
    // A revert that doesn't hold stays owed, for the heartbeat: nothing keeps
    // the network meanwhile.
    snprintf(g_trial, sizeof(g_trial), "Cafe");
    g_revert_ok = false;
    put_back_cut_resetup_wifi(true);
    EXPECT(g_reverts == 1 && g_trial[0] && g_owed, "revert failed: still on trial, the revert owed");
    puts("PASS cut resetup");
    return 0;
}
'''


class WifiTrialTest(unittest.TestCase):
    def test_a_network_on_trial_is_kept_only_once_muse_answers_over_it(self) -> None:
        compiler = shlex.split(os.environ.get("CC", "cc"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("C compiler unavailable")
        app = APP.read_text()
        # WIFI_TRIAL_US and what follows it, up to the comment before the function.
        define = re.search(r"^#define WIFI_TRIAL_US .*?(?=^// A network a setup committed)", app, re.M | re.S)
        self.assertIsNotNone(define, "app.c's WIFI_TRIAL_US")
        source = HARNESS.replace("@DEFINE@", define.group(0)).replace(
            "@FUNCTION@", function_source(app, "static void wifi_trial_tick(void) {"))
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "harness.c").write_text(source)
            binary = tmp / "harness"
            compiled = subprocess.run(
                [*compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", *sanitizer_flags(),
                 "-I", str(ROOT / "main"),
                 "-I", str(ROOT / "components" / "network_proxy" / "include"),
                 "-I", str(ROOT / "tests" / "link_fakes"),
                 str(tmp / "harness.c"), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn("PASS wifi trial", ran.stdout)

    def test_a_resetup_cut_short_puts_the_networks_back(self) -> None:
        compiler = shlex.split(os.environ.get("CC", "cc"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("C compiler unavailable")
        source = CUT_RESETUP.replace("@FUNCTION@", function_source(
            APP.read_text(), "static void put_back_cut_resetup_wifi(bool restored) {"))
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "cut.c").write_text(source)
            binary = tmp / "cut"
            compiled = subprocess.run(
                [*compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", *sanitizer_flags(),
                 "-I", str(ROOT / "main"), "-I", str(ROOT / "components" / "network_proxy" / "include"),
                 "-I", str(ROOT / "tests" / "link_fakes"),
                 str(tmp / "cut.c"), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn("PASS cut resetup", ran.stdout)


if __name__ == "__main__":
    unittest.main()
