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
  WIFI_TRIAL_JOINS joins of it without one (each connection wifi_mgr saw,
  however the ticks fall), no finished setup, or a revert owed (a re-setup cut
  short; nothing keeps the network then) put the networks from before back;
  the device leaves the network on trial for them. A setup's trial is timed
  from the setup.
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
static bool s_trial_revert_due;    /* app.c's, beside the setup path */
/* wifi_mgr's counts of the networks last connected to, each its own whichever
 * were joined in between: connections, the time connected over those that
 * ended, when the one in use began, and the last answer noted over one
 * (wifi_mgr_note_answer()). */
typedef struct { char ssid[33]; uint32_t links, epoch; int64_t closed_us, open_us, answered_us; } fake_net_t;
static fake_net_t g_nets[4];
static fake_net_t *g_cur;          /* the connection in use's, or the last one's */
static uint32_t g_epochs;
static int g_joins;                /* joins of the network on trial, as stored */
static bool g_owed;                /* a revert owed (a re-setup cut short) */
int wifi_known_trial_joins(int added) { return g_joins += added; }
static bool g_count_fails;         /* the stored count can't be read or written */
int wifi_known_trial_count_joins(const char *ssid, int added) {
    if (!g_trial[0] || strcmp(ssid, g_trial)) return -1;   /* another trial's, or none */
    if (g_count_fails) return WIFI_KNOWN_TRIAL_UNSTORED;
    return g_joins += added;
}
/* FreeRTOS: one task, nothing waits; g_on_lock, armed, runs once as a lock is
 * asked for (another task's work done just before it's had). */
typedef int *SemaphoreHandle_t;
#define portMAX_DELAY 0
static void (*g_on_lock)(void);
static int xSemaphoreTake(SemaphoreHandle_t m, int wait) {
    (void)m; (void)wait;
    void (*hook)(void) = g_on_lock;
    g_on_lock = NULL;
    if (hook) hook();
    return 1;
}
static int xSemaphoreGive(SemaphoreHandle_t m) { (void)m; return 1; }
static bool g_owe_fails;           /* the owed marker can't be written */
bool wifi_known_trial_owe_revert(void) { ev("owe"); if (g_owe_fails) return false; g_owed = true; return true; }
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
static const char *g_on_after_revert;   /* the network the driver's own reconnect takes during the restore */
bool wifi_known_trial_revert(void) {
    ev("revert");
    if (g_on_after_revert) snprintf(g_on, sizeof(g_on), "%s", g_on_after_revert);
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
static fake_net_t *net_of(const char *ssid) {
    for (int i = 0; i < 4; i++) if (g_nets[i].links && !strcmp(g_nets[i].ssid, ssid)) return &g_nets[i];
    return NULL;
}
static bool wifi_mgr_link_stats(const char *ssid, uint32_t *links, int64_t *on_us, uint32_t *epoch) {
    fake_net_t *n = net_of(ssid);
    *epoch = n ? n->epoch : 0;
    *links = n ? n->links : 0;
    *on_us = n ? n->closed_us + (n->open_us ? esp_timer_get_time() - n->open_us : 0) : 0;
    return n != NULL;
}
static int64_t wifi_mgr_link_answered_us(const char *ssid) {
    fake_net_t *n = net_of(ssid);
    return n ? n->answered_us : 0;
}
static int64_t vm_api_last_answer_us(void) { return g_answer_us; }
static bool noise_ctrl_is_connected(void) { return g_session; }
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
static void wifi_mgr_disconnect(void) { ev("disconnect"); g_on[0] = '\0'; }
static __attribute__((unused)) bool wifi_mgr_is_connected(void) { return g_on[0] != '\0'; }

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
    memset(g_nets, 0, sizeof(g_nets));
    g_cur = &g_nets[0];
    snprintf(g_cur->ssid, sizeof(g_cur->ssid), "%s", g_trial);
    g_cur->epoch = ++g_epochs;
    g_cur->links = 1;
    g_cur->open_us = 100 * SEC;
    snprintf(g_on, sizeof(g_on), "%s", g_trial);
    g_joined_us = 100 * SEC;
    g_now_us = 101 * SEC;
    g_answer_us = 0;
    g_session = false;
    g_set_up = true;
    atomic_store(&s_link_wifi_left, false);
    g_joins = 0;
    g_owed = false;
    g_owe_fails = false;
    g_count_fails = false;
    g_on_after_revert = NULL;
    s_trial_revert_due = false;
}

/* The connection in use ends at `at` seconds. */
static void drop(int at) {
    if (g_cur && g_cur->open_us) g_cur->closed_us += at * SEC - g_cur->open_us;
    if (g_cur) g_cur->open_us = 0;
    g_on[0] = '\0';
}

/* The device joins network `name` at `at` seconds, after `between` connections
 * to it of a second each, too short for a tick to see. */
static void join_net(const char *name, int at, int between) {
    drop(at);
    fake_net_t *n = net_of(name);
    if (!n) {   /* counted afresh in a free entry (none of these cases fills all four) */
        for (int i = 0; i < 4 && !n; i++) if (!g_nets[i].links) n = &g_nets[i];
        memset(n, 0, sizeof(*n));
        snprintf(n->ssid, sizeof(n->ssid), "%s", name);
        n->epoch = ++g_epochs;
    }
    n->links += between + 1;
    n->closed_us += between * SEC;
    n->open_us = at * SEC;
    g_cur = n;
    snprintf(g_on, sizeof(g_on), "%s", name);
    g_joined_us = at * SEC;
}

/* Muse's API answers at `at` seconds: noted against the connection in use. */
static void answer(int at) {
    g_answer_us = at * SEC;
    if (g_on[0] && g_cur) g_cur->answered_us = at * SEC;
}

/* The network on trial again. */
static void rejoin(int at, int between) { join_net(g_trial, at, between); }

static void tick(void) { wifi_trial_tick(); }

/* A setup taking the trial over for Home, as save_setup_wifi() does: under the
 * clock's lock, the clock kept, the trial renamed, its clock started. */
static void setup_takes_over_for_home(void) {
    trial_clock_take();
    wifi_trial_clock_take_over(g_joins);
    snprintf(g_trial, sizeof(g_trial), "Home");
    g_joins = 0;
    wifi_trial_clock_start("Home");
    trial_clock_give();
}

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

    // A nap's time off Wi-Fi isn't counted against it.
    reset();
    drop(110);
    rejoin(450, 0);
    g_now_us = 500 * SEC;
    tick();
    EXPECT(!has("revert"), "10 s, then joined again 50 s ago: waits");

    // On another network (an older saved one won the join): the network on
    // trial was never tried, so nothing is decided, however long; and Muse
    // answering over that one says nothing of it.
    reset();
    join_net("Home", 100, 0);
    g_answer_us = 101 * SEC;
    g_now_us = 10000 * SEC;
    tick();
    EXPECT(!has("revert") && !has("keep") && !has("disconnect") && has("ungate"), "on another network: nothing");

    // The link dropping between reading its network and its join time: no
    // connection to take an answer from, even with no answer ever (0 >= 0);
    // its time on the network still counts.
    reset();
    g_answer_us = 0;
    g_drops_between = true;
    tick();
    EXPECT(!has("keep") && !has("revert"), "dropped between reads: not kept");
    reset();
    g_drops_between = true;
    g_now_us = g_joined_us + 600 * SEC;
    tick();
    EXPECT(!has("keep") && has("revert"), "ten minutes on it: reverted");

    // The trial ended (a person's edit) while the tick waited for the gate:
    // nothing to revert, and the device stays on its network.
    reset();
    g_ends_under_gate = true;
    g_now_us = g_joined_us + 600 * SEC;
    tick();
    EXPECT(!has("revert") && !has("disconnect") && has("ungate"), "ended meanwhile: nothing");

    // Off Wi-Fi, nothing is decided, however long.
    reset();
    drop(100);
    g_now_us = 10000 * SEC;
    tick();
    EXPECT(!has("revert") && !has("keep") && has("ungate"), "off Wi-Fi: nothing");

    // The setup that saved it never finished (a power cut before its commit,
    // or unpaired since): back to the networks from before.
    reset();
    g_set_up = false;
    drop(100);
    tick();
    EXPECT(has("revert") && has("disconnect") && atomic_load(&s_link_wifi_left),
           "no setup, off Wi-Fi: reverted, and the driver's own reconnect to it stopped");
    // On another network, that one stays.
    reset();
    g_set_up = false;
    join_net("Home", 100, 0);
    tick();
    EXPECT(has("revert") && !has("disconnect"), "no setup, on another network: reverted, that one kept");
    // The driver's own reconnect takes the network on trial while the
    // networks are put back: it's left all the same.
    {
        reset();
        char name[33];
        snprintf(name, sizeof(name), "%s", g_trial);
        g_set_up = false;
        drop(100);
        g_on_after_revert = name;
        tick();
        EXPECT(has("revert") && has("disconnect") && atomic_load(&s_link_wifi_left),
               "taken again during the restore: left");
        // Another network taken meanwhile stays.
        reset();
        g_set_up = false;
        drop(100);
        g_on_after_revert = "Home";
        tick();
        EXPECT(has("revert") && !has("disconnect"), "another taken during the restore: kept");
    }
    reset();
    g_set_up = false;
    g_answer_us = 101 * SEC;
    tick();
    EXPECT(has("revert") && has("disconnect") && !has("keep"), "no setup, on it: reverted and left");

    // A setup marker that can't be read (config_setup_t) is neither finished nor not: nothing decided, on the
    // network or off it, however long, until it reads; nor a trial whose network is no longer saved (its backup
    // stays).
    reset();
    marker_unknown = true;
    g_saved = false;
    g_now_us = g_joined_us + 600 * SEC;
    tick();
    marker_unknown = false;
    EXPECT(!has("keep") && !has("revert") && has("ungate"), "unknown marker, not saved: trial ended");
    for (int on_it = 0; on_it < 2; on_it++) {
        reset();
        marker_unknown = true;
        if (!on_it) g_on[0] = '\0';
        g_now_us = g_joined_us + 600 * SEC;
        tick();
        marker_unknown = false;
        EXPECT(!has("revert") && !has("keep") && !has("disconnect") && has("ungate"), "unknown marker: decided");
    }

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
    tick();                                    // 119 s
    EXPECT(!has("revert"), "119 s over two connections: waits");
    rejoin(220, 0);
    g_now_us = 223 * SEC;
    tick();                                    // 123 s
    EXPECT(has("revert") && has("disconnect"), "123 s over three connections: reverted");
    // Time off it isn't counted.
    reset();
    g_now_us = 160 * SEC;
    tick();                                    // 60 s
    drop(160);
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
    // Counted however the ticks fall: connections that all came and went
    // between ticks seeing it off Wi-Fi.
    reset();
    tick();                                    // join 1
    drop(102);
    g_now_us = 105 * SEC;
    tick();
    EXPECT(!has("revert") && g_joins == 1, "off Wi-Fi: one join so far");
    rejoin(106, 4);
    drop(112);
    g_now_us = 115 * SEC;
    tick();                                    // joins 2-6, none seen by a tick
    EXPECT(has("revert") && g_joins == 6, "six joins, none at a tick: reverted");
    // Another network and back between two ticks: this join counts.
    reset();
    tick();                                    // join 1
    join_net("Home", 110, 0);
    rejoin(112, 0);                            // 1 connection again, a new count
    g_now_us = 115 * SEC;
    tick();
    EXPECT(g_joins == 2, "away and back between ticks: counted");
    // A network joined in between: the trial's joins go on from where they
    // were.
    reset();
    tick();                                    // join 1
    join_net("Home", 110, 0);
    g_now_us = 115 * SEC;
    tick();
    rejoin(120, 1);
    g_now_us = 125 * SEC;
    tick();                                    // joins 2, 3
    EXPECT(!has("revert") && g_joins == 3, "Home between: joins 2 and 3 counted, not lost");
    // A trial that ended (an edit, here) and a later setup of the same
    // network: the new trial is timed from its setup (wifi_trial_clock_start()).
    reset();
    g_now_us = 200 * SEC;
    tick();                                    // 100 s
    char name[33];
    snprintf(name, sizeof(name), "%s", g_trial);
    g_trial[0] = '\0';
    tick();                                    // no trial
    g_now_us = 300 * SEC;                      // the setup, on the same connection
    snprintf(g_trial, sizeof(g_trial), "%s", name);
    g_joins = 0;                               // a new trial's joins start at 0 (wifi_known)
    wifi_trial_clock_take_over(0);
    wifi_trial_clock_start(name);
    g_now_us = 330 * SEC;
    tick();                                    // 30 s of its own
    EXPECT(!has("revert") && g_joins == 0, "the same network again: timed from its setup");

    // A setup that takes the trial over (another network) and fails gives
    // it back with the joins and time it had used up: no fresh budget.
    reset();
    g_now_us = 200 * SEC;
    tick();                                    // 100 s, join 1
    {
        char name[33];
        snprintf(name, sizeof(name), "%s", g_trial);
        int joins = g_joins;
        wifi_trial_clock_take_over(joins);     // the setup
        g_joins = 0;                           // (wifi_known renamed it: joins 0)
        wifi_trial_clock_start("Other");
        snprintf(g_trial, sizeof(g_trial), "Other");
        join_net("Other", 202, 0);             // it joins Other, then fails
        snprintf(g_trial, sizeof(g_trial), "%s", name);
        wifi_trial_clock_give_back(name);      // renamed back (joins 0), then given back
        EXPECT(g_joins == joins, "its joins given back");
        join_net(name, 206, 0);                // back on the first one
        g_n = 0;
        g_now_us = 215 * SEC;
        tick();                                // 100 s + 9 s
        EXPECT(!has("revert"), "109 s: waits");
        g_now_us = 228 * SEC;
        tick();                                // 100 s + 22 s (Other's time not counted)
        EXPECT(has("revert"), "its time given back: 122 s in all, reverted");
    }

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
    EXPECT(!has("keep") && g_trial[0], "Muse answering doesn't keep it");
    g_n = 0;
    g_now_us = 162 * SEC;
    tick();
    EXPECT(has("revert") && !has("keep") && g_trial[0], "a minute on: tried again");
    g_n = 0;
    g_revert_ok = true;
    g_now_us = 223 * SEC;
    tick();
    EXPECT(has("revert") && !g_trial[0], "tried again: reverted");

    // Another setup operation holding the gate: nothing decided now.
    reset();
    g_gate_free = false;
    g_now_us = g_joined_us + 600 * SEC;
    tick();
    EXPECT(has("gate") && !has("revert") && !has("keep") && !has("ungate"), "gate busy: nothing, quietly");

    // A revert that doesn't hold leaves the device where it is, owed, and is
    // tried again a minute later (not at every tick); Muse answering
    // meanwhile keeps nothing.
    reset();
    g_revert_ok = false;
    g_now_us = g_joined_us + 120 * SEC;
    tick();
    EXPECT(has("revert") && has("owe") && !has("disconnect") && g_trial[0], "revert failed: stays, owed now");
    g_n = 0;
    g_answer_us = 230 * SEC;                   // Muse answering now keeps nothing: it's owed
    g_now_us = 231 * SEC;
    tick();
    EXPECT(!has("revert") && !has("keep") && g_trial[0], "owed, the next tick: neither kept nor tried yet");
    g_n = 0;
    g_now_us = 281 * SEC;                      // a minute after the one that didn't hold
    tick();
    EXPECT(has("revert") && !has("keep") && g_trial[0], "a minute on: tried again, not kept");
    g_n = 0;
    g_revert_ok = true;
    g_now_us = 342 * SEC;
    tick();
    EXPECT(has("revert") && has("disconnect") && !g_trial[0], "tried again: reverted");
    // A half-done revert (a save stopped partway) can take the network out
    // first: owed, it's finished, not taken for a forget.
    reset();
    g_owed = true;
    g_saved = false;
    tick();
    EXPECT(has("revert") && !has("keep"), "owed, network gone: finished, not ended");

    // Muse answering over it keeps it however the link fares before the
    // next tick: here at 119 s on it, the link dropping at 121 s, and the
    // tick after that (off Wi-Fi, or on another network that has answered
    // since) still keeps it.
    for (int then_home = 0; then_home < 2; then_home++) {
        reset();
        tick();
        answer(219);
        drop(221);
        if (then_home) {
            join_net("Home", 223, 0);
            answer(224);
        }
        g_now_us = 225 * SEC;
        tick();
        EXPECT(has("keep") && !has("revert"), "an answer over it, then a drop before the tick: kept");
    }
    // An answer over an earlier connection to it, from before its setup this
    // boot, says nothing of it.
    reset();
    answer(150);
    drop(160);
    g_now_us = 200 * SEC;
    {
        char name[33];
        snprintf(name, sizeof(name), "%s", g_trial);
        g_joins = 0;
        wifi_trial_clock_take_over(0);         // the setup, off Wi-Fi now
        wifi_trial_clock_start(name);
    }
    g_now_us = 210 * SEC;
    tick();
    EXPECT(!has("keep"), "an answer from before its setup: not kept");

    // A join is counted while another setup operation holds the gate (a
    // restart then doesn't lose it), and to the trial of that name alone.
    reset();
    g_gate_free = false;
    tick();
    EXPECT(g_joins == 1 && !has("ungate"), "gate busy: the join counted all the same");
    // The sixth join, then another network before the next tick: counted.
    reset();
    tick();                                    // join 1
    rejoin(110, 3);
    g_now_us = 111 * SEC;
    tick();                                    // joins 2-5
    EXPECT(!has("revert") && g_joins == 5, "five joins: waits");
    rejoin(130, 0);                            // the sixth
    join_net("Home", 132, 0);
    g_now_us = 135 * SEC;
    tick();
    EXPECT(has("revert") && g_joins == 6, "the sixth, then Home before the tick: counted, reverted");

    // A cut-short re-setup's revert that couldn't be owed (s_trial_revert_due):
    // done as an owed one, and Muse answering doesn't keep the network.
    reset();
    s_trial_revert_due = true;
    g_revert_ok = false;
    answer(101);
    tick();
    EXPECT(has("revert") && !has("keep") && g_trial[0], "due, the revert doesn't hold: not kept");
    g_n = 0;
    g_revert_ok = true;
    g_now_us = 162 * SEC;
    tick();
    EXPECT(has("revert") && !g_trial[0] && !s_trial_revert_due, "tried again: reverted, no longer due");

    // A revert that doesn't hold, its owed marker not stored either: owed
    // this boot all the same, so Muse answering doesn't keep the network,
    // and the network gone from the saved ones doesn't end the trial.
    reset();
    g_revert_ok = false;
    g_owe_fails = true;
    g_now_us = g_joined_us + 120 * SEC;
    tick();
    EXPECT(has("revert") && g_trial[0] && s_trial_revert_due, "revert and marker failed: due");
    g_n = 0;
    answer(231);
    g_now_us = 232 * SEC;
    tick();
    EXPECT(!has("keep") && g_trial[0], "due: an answer doesn't keep it");
    g_n = 0;
    g_saved = false;
    g_now_us = 233 * SEC;
    tick();
    EXPECT(!has("keep") && g_trial[0], "due: gone from the saved ones, not ended");
    // A join of the network on trial counted at once, as a join of a saved
    // network returns (join_saved_network()), before any tick: a restart
    // during what follows (the boot's VM fetch) doesn't lose it.
    reset();
    wifi_trial_count_join();
    EXPECT(g_joins == 1 && g_n == 0, "a join counted at once, nothing decided");
    rejoin(110, 0);
    wifi_trial_count_join();
    EXPECT(g_joins == 2, "the next one too");
    g_trial[0] = '\0';
    wifi_trial_count_join();
    EXPECT(g_joins == 2, "no trial: nothing");
    // A join whose count couldn't be stored is counted the next time.
    reset();
    g_count_fails = true;
    tick();
    EXPECT(g_joins == 0, "not stored");
    g_count_fails = false;
    g_now_us = 106 * SEC;
    tick();
    EXPECT(g_joins == 1, "stored the next time");
    // A setup taking the trial over just as the heartbeat's count asks for the
    // clock's lock (the count waits for the setup): the count reads the
    // trial's name with the lock, so it never resets the new trial's clock to
    // the old one's and then charges the new one its network's time from
    // before the setup.
    {
        static int clock_lock;
        s_trial_clock_lock = &clock_lock;      // the clock's lock taken for real from here
        reset();
        tick();                                // the earlier trial, timed
        join_net("Home", 110, 0);              // the network the setup is for, joined at 110 s
        g_now_us = 400 * SEC;                  // 290 s on Home later
        g_n = 0;
        g_on_lock = setup_takes_over_for_home;
        tick();
        EXPECT(!strcmp(g_trial, "Home") && !has("revert"), "the setup as the count waits: no revert");
        g_n = 0;
        g_now_us = 410 * SEC;
        tick();
        EXPECT(!has("revert"), "the setup as the count waits: 10 s of its own, not 300 s");
        s_trial_clock_lock = NULL;
    }
    // A setup taking an earlier trial over: the heartbeat's count of the old
    // trial while it does (before the rename) leaves the new one timed from
    // its setup, not charged with time on its network from before.
    reset();
    tick();                                    // the earlier trial, timed
    join_net("Home", 110, 0);                  // the network the setup is for, joined at 110 s
    g_now_us = 400 * SEC;                      // the setup, 290 s on Home later
    wifi_trial_clock_take_over(g_joins);
    tick();                                    // the heartbeat, before the rename
    snprintf(g_trial, sizeof(g_trial), "Home");
    g_joins = 0;
    wifi_trial_clock_start("Home");
    g_n = 0;
    g_now_us = 410 * SEC;
    tick();
    EXPECT(!has("revert"), "the new trial: 10 s of its own, not 300 s");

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
#define ESP_LOGE ESP_LOGI
static const char *TAG = "test";
/* A trial running (g_running): a revert puts the networks back unless it
 * fails or its name can't be read; none running, there's nothing to do. */
static int g_reverts;
static bool g_revert_ok = true, g_owed, g_running, g_name_unread;
static bool owe(void);
bool wifi_known_trial_owe_revert(void) { return owe(); }
bool wifi_known_trial_revert_owed(void) { return g_running && g_owed; }
bool wifi_known_trial_ssid(char *ssid, size_t cap) {
    if (!g_running || g_name_unread) return false;
    snprintf(ssid, cap, "Cafe");
    return true;
}
bool wifi_known_trial_revert(void) {
    if (!g_running) return true;
    g_reverts++;
    if (g_revert_ok && !g_name_unread) {
        g_running = false;
        g_owed = false;
        return true;
    }
    return false;
}
static bool g_owe_fails;   /* the owed marker can't be written */
static bool owe(void) { if (g_running && !g_owe_fails) g_owed = true; return g_running && !g_owe_fails; }
bool wifi_known_trial_owe_clear(void) { g_owed = false; return true; }
/* The re-provisioning journal (config_store.h), and the boot's recovery of it:
 * restored if one was open (the old setup back, the journal closed). */
typedef enum { CONFIG_JOURNAL_CLOSED, CONFIG_JOURNAL_OPEN, CONFIG_JOURNAL_UNKNOWN } config_journal_t;
typedef enum { CONFIG_RECOVER_NONE, CONFIG_RECOVER_RESTORED, CONFIG_RECOVER_FAILED } config_recover_t;
static config_journal_t g_journal;
static int g_recovers;
/* What the recovery's own read of a journal boot couldn't read finds. */
static config_recover_t g_unknown_is = CONFIG_RECOVER_FAILED;
static config_journal_t config_reprovision_state(void) { return g_journal; }
static config_recover_t config_reprovision_recover(void) {
    g_recovers++;
    if (g_journal == CONFIG_JOURNAL_UNKNOWN) {
        if (g_unknown_is != CONFIG_RECOVER_FAILED) g_journal = CONFIG_JOURNAL_CLOSED;
        return g_unknown_is;
    }
    if (g_journal == CONFIG_JOURNAL_CLOSED) return CONFIG_RECOVER_NONE;
    g_journal = CONFIG_JOURNAL_CLOSED;
    return CONFIG_RECOVER_RESTORED;
}
static bool s_trial_revert_due, s_trial_undecided;

@FUNCTION@

#define EXPECT(cond, what) do { if (!(cond)) { fprintf(stderr, "FAILED: %s\n", what); exit(1); } } while (0)

static void again(void) {
    g_reverts = g_recovers = 0;
    g_running = true;
    g_revert_ok = true;
    g_owed = g_owe_fails = g_name_unread = false;
    s_trial_revert_due = s_trial_undecided = false;
}

int main(void) {
    bool rolled_back;
    // Boot puts back the old setup of a re-provisioning a power cut stopped:
    // the network it began a trial for goes too, first.
    again();
    g_journal = CONFIG_JOURNAL_OPEN;
    EXPECT(recover_cut_resetup(&rolled_back) && rolled_back, "cut short: the old setup back");
    EXPECT(g_reverts == 1 && !g_running && g_recovers == 1, "cut short: back to the networks from before");
    // No re-provisioning cut short: a trial (an earlier setup's) runs on.
    again();
    g_journal = CONFIG_JOURNAL_CLOSED;
    EXPECT(!recover_cut_resetup(&rolled_back) && !rolled_back, "nothing cut short: nothing restored");
    EXPECT(g_reverts == 0 && g_running && !g_owed && g_recovers == 1, "nothing cut short: the trial stays");
    // No trial: nothing to put back, the old setup back all the same.
    again();
    g_running = false;
    g_journal = CONFIG_JOURNAL_OPEN;
    EXPECT(recover_cut_resetup(&rolled_back) && g_reverts == 0 && !g_owed, "no trial: nothing");
    // A revert that doesn't hold stays owed, for the heartbeat: nothing keeps
    // the network meanwhile, and the journal closes.
    again();
    g_revert_ok = false;
    g_journal = CONFIG_JOURNAL_OPEN;
    EXPECT(recover_cut_resetup(&rolled_back) && g_recovers == 1, "revert failed, owed: the old setup back");
    EXPECT(g_reverts == 1 && g_running && g_owed && !s_trial_revert_due, "revert failed: still on trial, the revert owed");
    // A trial whose name can't be read now is owed all the same.
    again();
    g_name_unread = true;
    g_journal = CONFIG_JOURNAL_OPEN;
    (void)recover_cut_resetup(&rolled_back);
    EXPECT(g_running && g_owed, "name unread: owed");
    // Neither put back nor owed: the journal stays open (for the next boot to
    // do it all again), and this boot does it as an owed one.
    again();
    g_revert_ok = false;
    g_owe_fails = true;
    g_journal = CONFIG_JOURNAL_OPEN;
    EXPECT(!recover_cut_resetup(&rolled_back) && rolled_back, "neither: not restored");
    EXPECT(g_recovers == 0 && g_journal == CONFIG_JOURNAL_OPEN, "neither: the journal stays open");
    EXPECT(s_trial_revert_due && g_running, "neither: due this boot");
    // A marker this boot couldn't write, whatever a read of it says (one from
    // before, or one it can't read): not settled, the journal stays open.
    again();
    g_revert_ok = false;
    g_owed = true;
    g_owe_fails = true;
    g_journal = CONFIG_JOURNAL_OPEN;
    EXPECT(!recover_cut_resetup(&rolled_back) && g_recovers == 0 && s_trial_revert_due,
           "a marker not written this boot: the journal stays open");
    // A journal boot can't read: its trial's revert owed before the recovery
    // (reading it again) can close it, so a power cut after never leaves the
    // network kept. The recovery finding it open: the old setup back and its
    // network with it.
    again();
    g_journal = CONFIG_JOURNAL_UNKNOWN;
    g_unknown_is = CONFIG_RECOVER_RESTORED;
    EXPECT(recover_cut_resetup(&rolled_back) && rolled_back && g_recovers == 1, "unknown, open: the old setup back");
    EXPECT(g_reverts == 1 && !g_running, "unknown, open: back to the networks from before");
    // Finding it closed (the setup had committed): the trial runs on, the
    // revert taken back, and the setup counts as committed (rolled_back
    // false: an owner change's cleanup and the last owner's clips go).
    again();
    g_journal = CONFIG_JOURNAL_UNKNOWN;
    g_unknown_is = CONFIG_RECOVER_NONE;
    EXPECT(!recover_cut_resetup(&rolled_back) && !rolled_back && g_recovers == 1, "unknown, closed: nothing restored");
    EXPECT(g_reverts == 0 && g_running && !g_owed && !s_trial_undecided, "unknown, closed: the trial runs on");
    // ...one owed before stays owed.
    again();
    g_owed = true;
    g_journal = CONFIG_JOURNAL_UNKNOWN;
    EXPECT(!recover_cut_resetup(&rolled_back) && g_owed, "unknown, closed: a revert owed before stays");
    // Still unread or not put back: the old setup stays the one kept aside,
    // and the revert stays owed.
    again();
    g_journal = CONFIG_JOURNAL_UNKNOWN;
    g_unknown_is = CONFIG_RECOVER_FAILED;
    EXPECT(!recover_cut_resetup(&rolled_back) && rolled_back && g_recovers == 1, "unknown, failed: open still");
    EXPECT(g_owed && g_running && g_reverts == 0, "unknown, failed: the revert owed");
    // A trial whose revert can't be owed: the journal left alone, nothing of
    // the Wi-Fi decided this boot.
    again();
    g_owe_fails = true;
    g_journal = CONFIG_JOURNAL_UNKNOWN;
    EXPECT(!recover_cut_resetup(&rolled_back) && rolled_back && g_recovers == 0, "unknown, not owed: left alone");
    EXPECT(g_reverts == 0 && g_running && s_trial_undecided, "unknown, not owed: nothing decided");
    // No trial: nothing to owe, recovered as ever.
    again();
    g_running = false;
    g_journal = CONFIG_JOURNAL_UNKNOWN;
    g_unknown_is = CONFIG_RECOVER_RESTORED;
    EXPECT(recover_cut_resetup(&rolled_back) && g_recovers == 1, "unknown, no trial: recovered");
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

    def test_a_boot_decides_the_trial_before_its_vm_fetch(self) -> None:
        # A network on trial past its joins (each boot's join stored as it
        # returns) goes before the boot's VM fetch: a device that restarts in
        # that fetch every boot never keeps it by never reaching a heartbeat.
        app = APP.read_text()
        run = function_source(app, "void app_run(void) {")
        join = run.index('operation_gate_take(portMAX_DELAY, "boot Wi-Fi join")')
        fetch = run.index('operation_gate_take(portMAX_DELAY, "boot VM connect")')
        decided = run.find("wifi_trial_tick();", join)
        self.assertTrue(join < decided < fetch, "the trial's decision between the boot's join and its VM fetch")
        # A revert there leaves the network: no VM fetch offline after it.
        still = run.find("wifi_joined = wifi_mgr_is_connected();", decided)
        self.assertTrue(decided < still < fetch, "the join counted again after the decision, before the fetch")

    def test_a_resetup_cut_short_puts_the_networks_back(self) -> None:
        compiler = shlex.split(os.environ.get("CC", "cc"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("C compiler unavailable")
        app = APP.read_text()
        source = CUT_RESETUP.replace("@FUNCTION@", function_source(
            app, "static bool put_back_cut_resetup_wifi(bool cut_short) {") + "\n" + function_source(
            app, "static bool recover_cut_resetup(bool *rolled_back) {"))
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
