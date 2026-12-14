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

"""join_saved_networks()'s rejoin shortcut on the host: the production join
and wifi_mgr_has_cached_ap() against a fake radio. Also setup taking the
operation gate from a background rejoin (provision_gate_take()), and the
rejoin stopping when setup cancels it."""

import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_link_ota import function_source

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define portENTER_CRITICAL(l) ((void)(l))
#define portEXIT_CRITICAL(l) ((void)(l))
#define pdMS_TO_TICKS(x) (x)
#define LED_STATE_WIFI_CONNECTING 0
#define WIFI_KNOWN_MAX 4
#define WIFI_KNOWN_SSID_MAX 32
#define MAX_CACHED_SCANS 25
enum { APP_WIFI_JOINED, APP_WIFI_NOT_NEARBY, APP_WIFI_FAILED, APP_WIFI_BUSY };
typedef int app_wifi_join_t;
#include "wifi_known_auth.h"
typedef struct { char ssid[33]; char password[65]; wifi_known_auth_t auth; bool hidden; bool hidden_unknown; } wifi_known_net_t;
typedef struct { int count; wifi_known_net_t nets[WIFI_KNOWN_MAX]; } wifi_known_list_t;
typedef struct { char ssid[33]; int8_t rssi; uint8_t auth_mode; } wifi_scan_entry_t;
typedef struct { char ssid[33]; uint8_t bssid[6]; int8_t rssi; uint8_t channel; uint8_t authmode; } bssid_cache_entry_t;
enum { WIFI_AUTH_OPEN = 0, WIFI_AUTH_WEP, WIFI_AUTH_WPA_PSK, WIFI_AUTH_WPA2_PSK, WIFI_AUTH_WPA_WPA2_PSK,
       WIFI_AUTH_ENTERPRISE, WIFI_AUTH_WPA3_PSK, WIFI_AUTH_WPA2_WPA3_PSK, WIFI_AUTH_WAPI_PSK, WIFI_AUTH_OWE };
typedef struct { uint8_t bssid[6]; uint8_t reason; int8_t rssi; } wifi_event_sta_disconnected_t;
static bssid_cache_entry_t s_bssid_cache[MAX_CACHED_SCANS];
static int s_bssid_cache_count, s_bssid_lock;
static int64_t s_now;
static bool s_ap_here, s_password_ok;
static uint8_t s_ap_channel;   /* 0: whatever channel is asked */
static int s_remembered_hidden = -1;
static wifi_known_auth_t s_remembered_auth = WIFI_KNOWN_AUTH_UNKNOWN;
/* home's visibility isn't known (set up by older firmware); the AP joined
 * speaks WPA3 alone; the kind the scan list gives home. */
static bool s_home_unknown, s_wpa3_only;
static wifi_known_auth_t s_listed = WIFI_KNOWN_AUTH_UNKNOWN;
static int s_named_any;   /* scans that named a network, on one channel or all */
static bool s_required, s_require_fails, s_lookalike;   /* held to WPA3 (or not); a visible lookalike of a hidden home */
static bool wifi_mgr_connected_wpa3_only(void) { return s_wpa3_only; }
static wifi_known_auth_t wifi_mgr_heard_network_auth(const char *ssid, bool with_password) { (void)ssid; (void)with_password; return s_listed; }
static bool wifi_mgr_require_wpa3(void) { s_required = !s_require_fails; return !s_require_fails; }
static bool s_ap_hidden;
static int s_trial_counts;   /* joins handed to the trial's count (wifi_trial_count_join()) */
static void wifi_trial_count_join(void) { s_trial_counts++; }
/* The AP joined broadcasts its name unless it's the hidden one. */
static bool wifi_mgr_joined_ap_broadcasts(void) { return !s_ap_hidden; }
/* A second saved network, "office", hidden, and the boot scan's cache holding
 * only a neighbour's network. The names probed for on every channel, in order. */
static bool s_two_nets, s_office_here, s_cached_neighbour;
/* The boot scan's cache holding office instead (s_cached_office), whose password the AP now refuses at once
 * (s_office_refuses). */
static bool s_cached_office, s_office_refuses;
static char s_named[4][33];
static int s_named_count;
static int s_scans, s_connects, s_pinned_connects, s_scans_before_connect = -1;
static int8_t s_ap_rssi, s_drop_rssi;
static int64_t esp_timer_get_time(void) { return s_now; }
static void vTaskDelay(int ms) { s_now += ms * 1000LL; }
/* The operation gate: held until the rejoin holding it has been told to stop
   s_gate_yields_after times (never, if that's negative). */
typedef int *SemaphoreHandle_t;
#define pdTRUE 1
#define pdFALSE 0
static int s_gate_storage;
static SemaphoreHandle_t s_operation_gate = &s_gate_storage;
static bool s_gate_held;
static int s_gate_yields_after = -1, s_cancel_calls, s_gate_waits;
static int s_other_takes_over_after = -1;   /* cancels after which another operation has the gate */
static bool s_cancel_seen_set;
static atomic_int s_join_cancels;
static atomic_bool s_boot_unpair_pending;   /* a boot's unpair that couldn't finish yet */
static atomic_bool s_setup_reset_pending, s_unpair_pending, s_token_revoked_reset_pending;   /* resets queued */
static atomic_bool s_background_join;
static void wifi_mgr_cancel_join(void) {
    s_cancel_calls++;
    s_cancel_seen_set = s_cancel_seen_set || atomic_load(&s_join_cancels) > 0;
    if (s_gate_yields_after >= 0 && s_cancel_calls >= s_gate_yields_after) s_gate_held = false;
    if (s_other_takes_over_after >= 0 && s_cancel_calls >= s_other_takes_over_after) {
        atomic_store(&s_background_join, false);   /* the rejoin let go, and another has it */
    }
}
static int xSemaphoreTake(SemaphoreHandle_t gate, int ticks) {
    assert(gate == s_operation_gate);
    if (!s_gate_held) { s_gate_held = true; return pdTRUE; }
    if (ticks) s_gate_waits++;
    s_now += ticks * 1000LL;
    return pdFALSE;
}
/* Setup cancelling the rejoin while it scans or joins. */
static bool s_cancel_in_scan, s_cancel_in_connect;
static void ui_set_status(const char *s) { (void)s; }
static void led_status_set_state(int s) { (void)s; }
static void restore_wifi_channel_hint(const char *s) { (void)s; }
static uint8_t saved_wifi_channel(const char *s) { (void)s; return 6; }
static bool wifi_mgr_is_connected(void) { return false; }
static void wifi_mgr_disconnect(void) {}
static int wifi_mgr_get_cached_scan(wifi_scan_entry_t *o, int m) {
    (void)m;
    if (!s_cached_neighbour && !s_cached_office) return 0;
    memset(o, 0, sizeof(*o));
    strcpy(o->ssid, s_cached_office ? "office" : "neighbour");
    o->rssi = -60;
    return 1;
}
static void wifi_known_wipe(wifi_known_list_t *l) { memset(l, 0, sizeof(*l)); }
static bool wifi_known_remember(const char *s, const char *p, wifi_known_auth_t a, int h) {
    (void)s; (void)p; s_remembered_hidden = h; s_remembered_auth = a; return true;
}
static int wifi_known_load(wifi_known_list_t *l) {
    memset(l, 0, sizeof(*l));
    l->count = 1;
    strcpy(l->nets[0].ssid, "home");
    strcpy(l->nets[0].password, "pw");
    l->nets[0].auth = WIFI_KNOWN_AUTH_PSK;
    l->nets[0].hidden_unknown = s_home_unknown;
    if (s_two_nets) {
        l->count = 2;
        strcpy(l->nets[1].ssid, "office");
        strcpy(l->nets[1].password, "pw2");
        l->nets[1].hidden = true;
        l->nets[1].auth = WIFI_KNOWN_AUTH_PSK;
    }
    return l->count;
}
/* A crowded place (s_crowded): more, stronger networks than a scan's cap, so a
 * scan naming no network shows home only if the caller keeps it. */
static bool s_crowded;
static int wifi_mgr_scan_keeping(wifi_scan_entry_t *out, int max, uint8_t ch, const char *ssid,
                                 const char *const *keep, int n_keep);
static int wifi_mgr_scan(wifi_scan_entry_t *out, int max, uint8_t ch, const char *ssid) {
    return wifi_mgr_scan_keeping(out, max, ch, ssid, NULL, 0);
}
static int wifi_mgr_scan_keeping(wifi_scan_entry_t *out, int max, uint8_t ch, const char *ssid,
                                 const char *const *keep, int n_keep) {
    (void)max; (void)ch; (void)ssid;
    bool kept = false;
    for (int i = 0; i < n_keep; i++) kept = kept || !strcmp(keep[i], "home");
    if (s_crowded && !ssid && !kept) { s_scans++; s_now += 2000 * 1000LL; return 0; }
    s_scans++;
    s_now += 2000 * 1000LL;
    if (s_cancel_in_scan) atomic_store(&s_join_cancels, 1);
    if (ssid && !ch && s_named_count < 4) strcpy(s_named[s_named_count++], ssid);
    if (ssid) s_named_any++;
    if (ssid && strcmp(ssid, "home") != 0) {   /* "office" answers only a probe for its name */
        if (!s_office_here || strcmp(ssid, "office") != 0) return 0;
        memset(out, 0, sizeof(*out));
        strcpy(out->ssid, "office");
        out->rssi = -55;
        return 1;
    }
    if (!s_ap_here) return 0;
    if (ch && s_ap_channel && ch != s_ap_channel) return 0;   /* the saved channel went stale */
    memset(out, 0, sizeof(*out));
    if (s_ap_hidden && !ssid && !s_lookalike) {   /* a hidden AP answers only a probe for its name */
        out->rssi = s_ap_rssi;
        return 1;
    }
    strcpy(out->ssid, "home");
    out->rssi = s_ap_rssi;
    return 1;
}
static bool wifi_mgr_connect(const char *ssid, const char *pass, wifi_known_auth_t auth, int timeout_ms) {
    (void)pass; (void)auth;
    if (s_scans_before_connect < 0) s_scans_before_connect = s_scans;
    s_connects++;
    bool pinned = s_bssid_cache_count > 0;
    s_pinned_connects += pinned;
    if (s_cancel_in_connect) {   /* wifi_mgr_cancel_join(): it returns at once, the cache kept */
        atomic_store(&s_join_cancels, 1);
        return false;
    }
    if (s_office_refuses && strcmp(ssid, "office") == 0) { s_now += 500 * 1000LL; return false; }
    bool there = strcmp(ssid, "office") == 0 ? s_office_here : s_ap_here;
    if (there && s_password_ok) { s_now += 1000 * 1000LL; return true; }
    s_now += (int64_t)timeout_ms * 1000;
    if (pinned) s_bssid_cache_count = 0;   /* a miss drops the cache */
    return false;
}
@@WIFI_MGR@@
@@APP@@
/* A boot (no access point cached) with the saved channel hint on 6: the AP
 * hidden or not, and on ap_channel (0: on 6). */
static int run_boot(bool here, bool hidden, uint8_t ap_channel) {
    s_now = 0; s_scans = s_connects = s_pinned_connects = 0; s_scans_before_connect = -1;
    s_ap_here = here; s_ap_rssi = -55; s_password_ok = true;
    s_ap_hidden = hidden; s_ap_channel = ap_channel; s_remembered_hidden = -1;
    s_bssid_cache_count = 0; s_named_any = 0; s_named_count = 0;
    char joined[WIFI_KNOWN_SSID_MAX + 1];
    return join_saved_networks(20000, JOIN_ANY, false, joined);
}
/* Two saved networks, home (joined last, saved visible) and office (hidden),
 * neither cached: a join of timeout_ms in mode. */
static int run_two(bool home_here, bool office_here, int timeout_ms, join_mode_t mode, char *joined) {
    s_now = 0; s_scans = s_connects = s_pinned_connects = 0; s_scans_before_connect = -1;
    s_ap_here = home_here; s_ap_rssi = -55; s_password_ok = true;
    s_ap_hidden = false; s_ap_channel = 0; s_remembered_hidden = -1;
    s_two_nets = true; s_office_here = office_here; s_named_count = 0;
    s_bssid_cache_count = 0;
    return join_saved_networks(timeout_ms, mode, false, joined);
}
static int run(int cached_rssi, bool here, int8_t rssi, bool password_ok) {
    s_now = 0; s_scans = s_connects = s_pinned_connects = 0; s_scans_before_connect = -1;
    s_ap_hidden = false; s_ap_channel = 0; s_remembered_hidden = -1;
    s_ap_here = here; s_ap_rssi = rssi; s_password_ok = password_ok;
    s_bssid_cache_count = 1;
    strcpy(s_bssid_cache[0].ssid, "home");
    memcpy(s_bssid_cache[0].bssid, "\x02\x11\x22\x33\x44\x55", 6);
    s_bssid_cache[0].rssi = (int8_t)cached_rssi;
    s_bssid_cache[0].authmode = WIFI_AUTH_WPA2_PSK;   /* the saved network has a password */
    if (s_drop_rssi) {   /* the link dropped from that AP at this signal */
        wifi_event_sta_disconnected_t ev = { .reason = 200, .rssi = s_drop_rssi };
        memcpy(ev.bssid, s_bssid_cache[0].bssid, 6);
        cache_disconnect_rssi(&ev);
    }
    char joined[WIFI_KNOWN_SSID_MAX + 1];
    return join_saved_networks(20000, JOIN_ANY, false, joined);
}
int main(int argc, char **argv) {
    switch (argc > 1 ? atoi(argv[1]) : -1) {
    case 0:   /* near cached AP: joined straight away, no probe first */
        assert(run(-60, true, -60, true) == APP_WIFI_JOINED);
        assert(s_scans_before_connect == 0 && s_connects == 1 && s_pinned_connects == 1);
        break;
    case 1:   /* weak cached AP (a far mesh node): probe first */
        assert(run(-80, true, -55, true) == APP_WIFI_JOINED);
        assert(s_scans_before_connect == 1);
        break;
    case 2:   /* away from home: the shortcut's miss is still "not nearby" */
        assert(run(-60, false, 0, true) == APP_WIFI_NOT_NEARBY);
        assert(s_pinned_connects == 1 && s_scans >= 1);
        break;
    case 3:   /* in range but the join fails: a failure */
        assert(run(-60, true, -60, false) == APP_WIFI_FAILED);
        break;
    case 4:   /* joined near, dropped far from it: probe first */
        s_drop_rssi = -84;
        assert(run(-60, true, -55, true) == APP_WIFI_JOINED);
        assert(s_scans_before_connect == 1);
        break;
    case 5:   /* setup already waiting: nothing is scanned or tried */
        atomic_store(&s_join_cancels, 1);
        assert(run(-60, true, -60, true) == APP_WIFI_BUSY);
        assert(s_scans == 0 && s_connects == 0);
        break;
    case 6:   /* cancelled during the first attempt: no scan, no second attempt, and not a failure */
        s_cancel_in_connect = true;
        assert(run(-60, true, -60, false) == APP_WIFI_BUSY);
        assert(s_connects == 1 && s_scans == 0);
        break;
    case 7:   /* cancelled during the probe: no attempt after it */
        s_cancel_in_scan = true;
        assert(run(-80, true, -55, true) == APP_WIFI_BUSY);
        assert(s_scans == 1 && s_connects == 0);
        break;
    case 8:   /* a free gate is setup's at once, and nothing is cancelled */
        assert(provision_gate_take() && s_gate_held);
        assert(s_cancel_calls == 0 && atomic_load(&s_join_cancels) == 0);
        break;
    case 9:   /* a background rejoin has it: cancelled, and setup takes the gate when it lets go */
        s_gate_held = true;
        atomic_store(&s_background_join, true);
        s_gate_yields_after = 3;
        assert(provision_gate_take());
        assert(s_cancel_calls == 3 && s_cancel_seen_set && s_gate_waits == 2);
        assert(atomic_load(&s_join_cancels) == 0);   /* the next rejoin isn't cancelled */
        break;
    case 10:  /* another setup operation has it: refused at once, as before */
        s_gate_held = true;
        assert(!provision_gate_take());
        assert(s_cancel_calls == 0 && s_gate_waits == 0 && !s_cancel_seen_set && s_now == 0);
        break;
    case 11:  /* a rejoin that never lets go: refused after the wait, and no longer cancelled */
        s_gate_held = true;
        atomic_store(&s_background_join, true);
        assert(!provision_gate_take());
        assert(s_now == PROVISION_GATE_WAIT_MS * 1000LL && s_cancel_calls == PROVISION_GATE_WAIT_MS / 100);
        assert(atomic_load(&s_join_cancels) == 0);
        break;
    case 12:  /* the rejoin let go and another setup request has the gate: its join is left alone */
        s_gate_held = true;
        atomic_store(&s_background_join, true);
        s_other_takes_over_after = 2;
        assert(!provision_gate_take());
        assert(s_cancel_calls == 2 && s_now == PROVISION_GATE_WAIT_MS * 1000LL);
        break;
    case 13:  /* two requests waiting: the join stays cancelled until both are done */
        atomic_store(&s_join_cancels, 2);
        atomic_fetch_sub(&s_join_cancels, 1);
        assert(run(-60, true, -60, true) == APP_WIFI_BUSY && s_connects == 0);
        break;
    case 14:   /* a hidden network saved without its visibility (older firmware), moved channel:
                 the hint's probes (without its name, then with) and the scan miss it, a probe
                 for its name finds it, and its visibility stays unknown: one miss saves nothing */
        s_home_unknown = true;
        assert(run_boot(true, true, 11) == APP_WIFI_JOINED);
        assert(s_scans == 4 && s_connects == 1 && s_remembered_hidden == -1);
        break;
    case 15:   /* a visible network that moved channel: the scan finds it, no probe for its name */
        assert(run_boot(true, false, 11) == APP_WIFI_JOINED);
        assert(s_scans == 2 && s_connects == 1 && s_remembered_hidden == -1);
        break;
    case 16:   /* away from home, a network known not to be hidden: the hint's probe and the
                  scan, and no probe ever names it */
        assert(run_boot(false, false, 0) == APP_WIFI_NOT_NEARBY);
        assert(s_scans == 2 && s_connects == 0 && s_named_any == 0);
        break;
    case 19:   /* away from home, one whose visibility isn't known: asked for by name (the
                  hint's channel, then all) */
        s_home_unknown = true;
        assert(run_boot(false, false, 0) == APP_WIFI_NOT_NEARBY);
        assert(s_scans == 4 && s_connects == 0 && s_named_any == 2);
        break;
    case 20:   /* one whose visibility isn't known, seen on its channel without its name: joined,
                  no probe named it, and saved as not hidden */
        s_home_unknown = true;
        assert(run_boot(true, false, 0) == APP_WIFI_JOINED);
        assert(s_named_any == 0 && s_remembered_hidden == 0);
        break;
    case 21:   /* joined at an AP that speaks WPA3 alone, heard asking for a password only that
                  way: saved as WPA3 (still not hidden), the connection held to it; not where an
                  AP of its name was heard taking WPA2, nor with no word of how it's heard, nor if
                  the connection can't be held to WPA3 */
        s_wpa3_only = true;
        s_listed = WIFI_KNOWN_AUTH_SAE;
        assert(run_boot(true, false, 0) == APP_WIFI_JOINED);
        assert(s_remembered_auth == WIFI_KNOWN_AUTH_SAE && s_remembered_hidden == 0 && s_required);
        const wifi_known_auth_t heard[] = { WIFI_KNOWN_AUTH_PSK, WIFI_KNOWN_AUTH_UNKNOWN };
        for (int i = 0; i < 2; i++) {
            s_remembered_auth = WIFI_KNOWN_AUTH_UNKNOWN;
            s_required = false;
            s_listed = heard[i];
            assert(run_boot(true, false, 0) == APP_WIFI_JOINED);
            assert(s_remembered_auth == WIFI_KNOWN_AUTH_UNKNOWN && !s_required);
        }
        s_listed = WIFI_KNOWN_AUTH_SAE;
        s_require_fails = true;
        s_remembered_auth = WIFI_KNOWN_AUTH_UNKNOWN;
        assert(run_boot(true, false, 0) == APP_WIFI_JOINED);
        assert(s_remembered_auth == WIFI_KNOWN_AUTH_UNKNOWN);
        break;
    case 23:   /* a crowded place, home (visible) moved channel: the scan keeps the saved
                  network past its cap, so home is found and joined without a probe naming it */
        s_crowded = true;
        assert(run_boot(true, false, 11) == APP_WIFI_JOINED);
        assert(s_named_any == 0 && s_connects == 1);
        break;
    case 22:   /* a hidden home whose visibility isn't known, a neighbour beaconing its name: the
                  scan shows the name and the join takes the hidden AP, which broadcasts nothing,
                  so its visibility stays unknown (asked for by name next time) */
        s_home_unknown = true;
        s_lookalike = true;
        assert(run_boot(true, true, 0) == APP_WIFI_JOINED);
        assert(s_remembered_hidden == -1);
        break;
    case 17: {   /* at the hidden office, home (joined last) away, 9 s left after the hint's
                    probe and the scan: the office is asked for by name before home */
        char joined[WIFI_KNOWN_SSID_MAX + 1];
        assert(run_two(false, true, 13000, JOIN_ANY, joined) == APP_WIFI_JOINED);
        assert(strcmp(joined, "office") == 0 && s_connects == 1);
        assert(s_named_count == 1 && strcmp(s_named[0], "office") == 0);
        break;
    }
    case 18: {   /* the boot scan's cache missed home (the router came up later): a scan of its
                    own finds it, joined without a probe naming it, and still saved visible */
        char joined[WIFI_KNOWN_SSID_MAX + 1];
        s_cached_neighbour = true;
        s_named_any = 0;
        assert(run_two(true, false, 20000, JOIN_ANY_CACHED, joined) == APP_WIFI_JOINED);
        assert(strcmp(joined, "home") == 0 && s_remembered_hidden == -1);
        assert(s_named_any == 0 && s_named_count == 0);
        break;
    }
    case 25: {   /* the boot scan's cache shows office (saved, its password refused at once) but
                    not home (saved first, known visible: its router came up after the scan): a
                    scan of its own still follows and finds home, joined without a probe naming
                    it */
        char joined[WIFI_KNOWN_SSID_MAX + 1];
        s_cached_office = s_office_refuses = true;
        s_named_any = 0;
        assert(run_two(true, true, 20000, JOIN_ANY_CACHED, joined) == APP_WIFI_JOINED);
        assert(strcmp(joined, "home") == 0);
        assert(s_named_any == 0);
        break;
    }
    case 24: {   /* a network whose visibility isn't known, joined first-only (Settings: the
                    network just typed in, no scan of its own): at an AP that broadcasts its name,
                    saved not hidden, so a rejoin away from it never names it; at a hidden one,
                    still unknown */
        char joined[WIFI_KNOWN_SSID_MAX + 1];
        s_home_unknown = true;
        s_now = 0; s_ap_here = true; s_ap_rssi = -55; s_password_ok = true; s_ap_channel = 0;
        s_bssid_cache_count = 0;
        s_ap_hidden = false;
        s_remembered_hidden = -1;
        s_trial_counts = 0;
        assert(join_saved_networks(20000, JOIN_FIRST, false, joined) == APP_WIFI_JOINED);
        assert(s_remembered_hidden == 0);
        assert(s_trial_counts == 1);   /* counted at once, before anything goes over it */
        s_ap_hidden = true;
        s_remembered_hidden = -1;
        assert(join_saved_networks(20000, JOIN_FIRST, false, joined) == APP_WIFI_JOINED);
        assert(s_remembered_hidden == -1);
        break;
    }
    case 26:   /* a boot's unpair still to finish: none of the last owner's networks is scanned for or joined */
        atomic_store(&s_boot_unpair_pending, true);
        assert(run(-60, true, -60, true) == APP_WIFI_BUSY);
        assert(s_scans == 0 && s_connects == 0);
        break;
    case 27:   /* an unpair queued again (it failed): nor while it waits */
        atomic_store(&s_unpair_pending, true);
        assert(run(-60, true, -60, true) == APP_WIFI_BUSY);
        assert(s_scans == 0 && s_connects == 0);
        break;
    default: return 2;
    }
    return 0;
}
'''


class WifiRejoinShortcut(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        app = (ROOT / "main/app.c").read_text()
        wifi = (ROOT / "main/wifi_mgr.c").read_text()
        defines = "\n".join(re.findall(r"^#define WIFI_(?:JOIN_\w+|QUICK_MIN_RSSI|REJOIN_MS)\b.*$", app, re.M))
        join = app[app.index("static int64_t s_none_nearby_us;"):app.index("// A network the phone set up")]
        cache = "\n".join(function_source(wifi, signature) for signature in (
            "static wifi_known_auth_t ap_kind(",
            "static bool ap_fits_join(", "static int cached_ap_locked(",
            "static void cache_disconnect_rssi(", "bool wifi_mgr_has_cached_ap("))
        code = HARNESS.replace("@@WIFI_MGR@@", cache).replace(
            "@@APP@@", defines + "\n" + join)
        source = out / "rejoin.c"
        source.write_text(code)
        cls.binary = out / "rejoin"
        command = [*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall", "-Wextra", "-Werror",
                   "-Wno-unused-function", "-I", str(ROOT / "main"), str(source), "-o", str(cls.binary)]
        compiled = subprocess.run(command, capture_output=True, text=True)
        if compiled.returncode:
            raise AssertionError(compiled.stdout + compiled.stderr)

    def run_case(self, case):
        result = subprocess.run([str(self.binary), str(case)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_near_cached_ap_joins_without_probe(self):
        self.run_case(0)

    def test_weak_cached_ap_probes_first(self):
        self.run_case(1)

    def test_miss_away_from_home_is_not_nearby(self):
        self.run_case(2)

    def test_failed_join_in_range_is_failure(self):
        self.run_case(3)

    def test_drop_far_from_cached_ap_probes_first(self):
        self.run_case(4)

    def test_rejoin_does_not_start_while_setup_waits(self):
        self.run_case(5)

    def test_rejoin_cancelled_mid_attempt_stops(self):
        self.run_case(6)

    def test_rejoin_cancelled_mid_scan_stops(self):
        self.run_case(7)

    def test_setup_takes_a_free_gate(self):
        self.run_case(8)

    def test_setup_takes_the_gate_from_a_background_rejoin(self):
        self.run_case(9)

    def test_setup_is_refused_by_another_operation(self):
        self.run_case(10)

    def test_setup_gives_up_on_a_rejoin_that_never_lets_go(self):
        self.run_case(11)

    def test_setup_does_not_cancel_another_requests_join(self):
        self.run_case(12)

    def test_rejoin_stays_cancelled_while_any_request_waits(self):
        self.run_case(13)

    def test_unmarked_hidden_network_found_by_name_stays_unknown(self):
        self.run_case(14)

    def test_visible_network_that_moved_needs_no_named_probe(self):
        self.run_case(15)

    def test_away_from_home_a_visible_network_is_never_named(self):
        self.run_case(16)

    def test_away_from_home_an_unknown_network_is_asked_for_by_name(self):
        self.run_case(19)

    def test_an_unknown_network_seen_in_a_scan_is_saved_visible(self):
        self.run_case(20)

    def test_a_wpa3_join_saves_the_network_as_wpa3(self):
        self.run_case(21)

    def test_a_lookalike_of_a_hidden_network_never_makes_it_visible(self):
        self.run_case(22)

    def test_a_crowded_place_never_hides_a_saved_network(self):
        self.run_case(23)

    def test_known_hidden_network_asked_for_before_the_last_one(self):
        self.run_case(17)

    def test_network_missing_from_the_boot_scan_gets_a_scan_not_a_named_probe(self):
        self.run_case(18)

    def test_an_unknown_network_joined_at_a_broadcasting_ap_is_saved_visible(self):
        self.run_case(24)

    def test_a_saved_network_the_boot_scan_missed_is_still_scanned_for_after_another_fails(self):
        self.run_case(25)

    def test_no_join_while_a_boot_unpair_is_still_to_finish(self):
        self.run_case(26)

    def test_no_join_while_a_reset_is_queued(self):
        self.run_case(27)


if __name__ == "__main__":
    unittest.main()
