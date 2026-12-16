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

"""The Wi-Fi network a setup joins, and when it is saved.

Runs app.c's real on_provision() against test_setup_ota_round's recording fakes:

- A setup saves the network it joined once the join holds and puts the saved
  networks back if it doesn't commit: credentials refused or a VM that can't
  be reached leave them as they were, and a join that fails saves nothing.
- The network's kind (open, OWE, secured) is the app's when it sends one,
  else the device's scan with no password and secured with one; a password
  that doesn't fit the kind, or no password for a network the scan doesn't
  show open, is refused, and the phone hears this attempt's own reason.
- An open network goes through the same steps as a secured one. One that
  doesn't reach Muse (a captive portal's) fails the setup's own VM check where
  the board has one, as a network the phone can replace (wifi_failed,
  muse_unreachable), and isn't kept.
- Every setup's network is on trial from before it's saved: the setup's own
  VM check ends the trial at the commit; where there's none (the board
  restarts to reach Muse, a gadget set up again) it runs on after the commit
  (wifi_trial_tick, test_wifi_trial). A setup that fails gives back the trial
  it found. A network saved as secured is never joined without a password
  unless the app names another kind.
"""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_setup_ota_round import APP, FAKES, FUNCTIONS, ROOT, function_source  # noqa: E402


SCENARIOS = r'''
#define EXPECT(cond, what) do { if (!(cond)) { \
    fprintf(stderr, "FAILED: %s\n  events:", what); \
    for (int i_ = 0; i_ < g_n; i_++) fprintf(stderr, " %s", g_events[i_]); \
    fprintf(stderr, "\n"); exit(1); } } while (0)

static void reset(void) {
    g_n = 0;
    g_status[0] = '\0';
    g_ota_enabled = true;
    g_attestation_supported = true;
    g_commit_ok = true;
    g_tokens_ok = true;
    g_endpoints_ok = true;
    g_complete_ok = true;
    g_vm_ok = true;
    g_answered = false;
    g_connected = true;
    g_set_up = false;
    g_join_ok = true;
    g_ota_result = -1;
    atomic_store(&s_link_wifi_left, false);
    g_remember_ok = true;
    g_network_auth = WIFI_KNOWN_AUTH_OPEN;
    g_last_join_failure = "";
    g_trial_ok = true;
    g_join_kind = WIFI_KNOWN_AUTH_UNKNOWN;
    g_saved_kind = WIFI_KNOWN_AUTH_UNKNOWN;
    g_prior_trial = "";
    g_saved_auth = WIFI_KNOWN_AUTH_UNKNOWN;
    g_lookup_ok = true;
    g_owe_joins = true;
    g_asks = true;
    g_wpa3_only = false;
    g_listed = WIFI_KNOWN_AUTH_UNKNOWN;
    g_revert_owed = false;
    g_revert_fails = false;
    g_require_fails = false;
    g_trial_joins = 0;
    g_joins_unread = false;
    g_clock_joins = -1;
    atomic_store(&s_ota_pending_verify, false);
    set_running_state(ESP_OTA_IMG_VALID);
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    s_consumed_session = 0;
    memset(&s_gadget_commit, 0, sizeof(s_gadget_commit));
#endif
}

static void provision_as(const char *password, wifi_known_auth_t auth, const char *ota_url,
                         const network_proxy_config_t *proxy) {
    on_provision("home", password, auth, "access", "refresh", "user", ota_url, false,
                 "https://api.example", "https://api-v2.example", "noise.example", proxy, NULL, "", 7);
}

/* As today's apps send it: no kind. */
static void provision(const char *password, const char *ota_url, const network_proxy_config_t *proxy) {
    provision_as(password, WIFI_KNOWN_AUTH_UNKNOWN, ota_url, proxy);
}

static char g_secured_events[64][48];
static int g_secured_n;

static void expect_saved_networks_untouched(const char *what) {
    EXPECT(!has("set:ssid") && !has("set:password") && !has("set:proxy") && !has("set:wifi_channel"), what);
    EXPECT(!has("put_back"), what);   /* nothing to put back */
}

static int staging(void) {
    // A setup that completes keeps the network it joined: saved once the
    // join holds, ahead of the tokens as before, and kept at the commit.
    reset();
    provision("pw", NULL, NULL);
    EXPECT(has("setup_complete") && has("set:ssid"), "a setup saves its network");
    EXPECT(find("wifi_connect") < find("snapshot") && find("snapshot") < find("set:ssid"), "after the join");
    EXPECT(find("set:ssid") < find("store_tokens"), "ahead of the tokens (setup_boot.h)");
    EXPECT(find("setup_complete") < find("drop") && !has("put_back"), "the commit keeps it");
#if PAIR_THEN_RESTART
    EXPECT(find("set:ssid") < find("restart"), "saved before the restart that joins it");
#endif

    // A setup that fails after it saved the network puts the saved networks
    // back as they were.
    reset();
    g_tokens_ok = false;
    provision("pw", NULL, NULL);
    EXPECT(has("fail:auth:auth_failed"), "credentials refused");
    EXPECT(has("set:ssid") && find("fail:auth:auth_failed") < find("put_back") && !has("drop"),
           "credentials refused: the saved networks go back");
    reset();
    g_endpoints_ok = false;
    provision("pw", NULL, NULL);
    EXPECT(has("fail:storage:error_storage") && has("put_back") && !has("drop"), "servers not saved: put back");
#if !PAIR_THEN_RESTART
    reset();
    g_vm_ok = false;
    provision("pw", NULL, NULL);
    EXPECT(has("fail:wifi:wifi_failed") && has("put_back") && !has("drop"), "the VM doesn't answer: put back");
#endif
    reset();
    g_complete_ok = false;
    provision("pw", NULL, NULL);
    EXPECT(has("fail:storage:error_storage") && has("put_back") && !has("drop"), "the commit fails: put back");
    // The network can't be saved: the setup stops there, and what was saved goes back.
    reset();
    g_remember_ok = false;
    provision("pw", NULL, NULL);
    EXPECT(has("fail:storage:error_storage") && has("put_back"), "saving fails: put back");
    EXPECT(!has("store_tokens") && !has("setup_complete"), "and the setup goes no further");

    // A setup-time update round keeps the network the new image joins: the
    // copy waits for the update, and goes once the image installs.
    reset();
    provision("pw", "https://fw.example/device.bin", NULL);
    EXPECT(has("set:ssid") && find("set:ssid") < find("ota_start"), "an update round saves its network");
    EXPECT(!has("drop") && !has("put_back"), "the copy waits for the update");
    // Its outcome keeps or puts back the network, as before: no trial.
    EXPECT(find("ota_start") < find("trial_end"), "the update's network: no trial");
    // In this session, the OTA boot (#605) on or off: no restart before the
    // update, so the copy is still here for its outcome.
    EXPECT(!has("ota_boot_restart"), "a setup's update runs in the session");
    ota_finish(OTA_RESULT_APPLIED);
    EXPECT(has("drop") && !has("put_back") && has("status:ota_applied") && !has("ungate"),
           "an image that installs joins it (the gate held into its restart)");
    // One that doesn't install, the OTA task unable to start included (as
    // after BLE leaves too little memory), puts the saved networks back
    // before the phone hears, and the gate goes after.
    reset();
    g_ota_result = OTA_RESULT_FAILED;
    provision("pw", "https://fw.example/device.bin", NULL);
    EXPECT(find("ota_start") < find("put_back") && find("put_back") < find("status:ota_failed")
           && find("status:ota_failed") < find("ungate") && !has("drop"),
           "an update that fails at once: the saved networks go back");
    reset();
    provision("pw", "https://fw.example/device.bin", NULL);
    ota_finish(OTA_RESULT_REFUSED);
    EXPECT(has("put_back") && !has("drop") && has("ungate"), "so does an image refused later");
    reset();
    g_ota_result = OTA_RESULT_APPLIED;
    provision("pw", "https://fw.example/device.bin", NULL);
    EXPECT(has("drop") && !has("put_back"), "an image installed at once keeps it too");
    // An image no newer than the running one: the next round goes on with
    // the network, as before.
    reset();
    g_ota_result = OTA_RESULT_SKIPPED;
    provision("pw", "https://fw.example/device.bin", NULL);
    EXPECT(has("status:ota_skipped") && has("drop") && !has("put_back") && has("ungate"),
           "an update skipped as current keeps the network");
    // One that can't start its update (Wi-Fi gone before it could) puts it back.
    reset();
    g_connected = false;
    provision("pw", "https://fw.example/device.bin", NULL);
    EXPECT(has("status:ota_wifi_required") && !has("ota_start"), "no update started");
    EXPECT(find("set:ssid") < find("put_back") && !has("drop"), "the saved networks go back");
    EXPECT(find("put_back") < find("ungate"), "under the operation gate");

    // A set-up gadget whose setup again fails after the join (its old setup
    // stays) leaves the network it joined, so its saved networks come back
    // with their own proxies. One that commits stays on it.
    reset();
    g_set_up = true;
    g_tokens_ok = false;
    provision("pw", NULL, NULL);
    EXPECT(find("put_back") < find("wifi_disconnect") && find("wifi_disconnect") < find("ungate"),
           "a failed re-setup leaves the network it joined");
    EXPECT(atomic_load(&s_link_wifi_left), "and asks Link's heartbeat to rejoin the saved ones");
#if !PAIR_THEN_RESTART && !CONFIG_MUSE_GADGET_BLE_AUDIO
    reset();
    g_set_up = true;
    g_vm_ok = false;
    provision("", NULL, NULL);
    EXPECT(has("fail:wifi:wifi_failed") && has("wifi_disconnect"), "and so does a captive portal's");
#endif
    reset();
    g_set_up = true;
    provision("pw", NULL, NULL);
    EXPECT(has("setup_complete") && !has("wifi_disconnect") && !atomic_load(&s_link_wifi_left),
           "a setup that commits stays on its network");
    // Not set up: the failure's own wipe disconnects (setup_fail_for_session), not this.
    reset();
    g_tokens_ok = false;
    provision("pw", NULL, NULL);
    EXPECT(!has("wifi_disconnect"), "nothing extra for a device not set up");
    // A join that fails left the network it was on all the same (wifi_mgr
    // leaves it first): the saved ones are joined again.
    reset();
    g_set_up = true;
    g_join_ok = false;
    provision("pw", NULL, NULL);
    EXPECT(has("fail:wifi:wifi_failed") && has("wifi_disconnect") && atomic_load(&s_link_wifi_left),
           "a wrong password on a re-setup: back to the saved networks");
    // One refused before any join touched nothing.
    reset();
    g_set_up = true;
    g_network_auth = WIFI_KNOWN_AUTH_PSK;
    provision("", NULL, NULL);
    EXPECT(!has("wifi_connect") && !has("wifi_disconnect"), "never joined, never left");
    return 0;
}

static int empty_password(void) {
    // No password: only for a network the scan shows open (or OWE), never
    // joined otherwise, and the phone hears why.
    reset();
    g_network_auth = WIFI_KNOWN_AUTH_PSK;
    provision("", NULL, NULL);
    EXPECT(has("network_auth") && has("fail:wifi:wifi_failed") && has("reason:unsupported_security"),
           "no password for a secured network");
    EXPECT(!has("wifi_connect") && !has("store_tokens"), "not joined");
    expect_saved_networks_untouched("not joined: nothing saved");
    reset();
    g_network_auth = WIFI_KNOWN_AUTH_UNSUPPORTED;   // enterprise, WEP
    provision("", NULL, NULL);
    EXPECT(has("reason:unsupported_security") && !has("wifi_connect"), "a kind no join here takes");
    reset();
    g_network_auth = WIFI_KNOWN_AUTH_UNKNOWN;       // heard by neither scan
    provision("", NULL, NULL);
    EXPECT(has("reason:not_found") && !has("wifi_connect"), "a network nobody heard");
    // A password: no scan check, a secured network.
    reset();
    provision("pw", NULL, NULL);
    EXPECT(!has("network_auth") && g_join_kind == WIFI_KNOWN_AUTH_PSK && g_saved_kind == WIFI_KNOWN_AUTH_PSK,
           "a secured network needs none");
    // An open network the scan shows open joins as one, and is saved as one.
    reset();
    provision("", NULL, NULL);
    EXPECT(find("network_auth") < find("wifi_connect") && has("setup_complete"), "an open network joins");
    EXPECT(g_join_kind == WIFI_KNOWN_AUTH_OPEN && g_saved_kind == WIFI_KNOWN_AUTH_OPEN, "as an open network");
    // An OWE network (Enhanced Open) needs no password either.
    reset();
    g_network_auth = WIFI_KNOWN_AUTH_OWE;
    provision("", NULL, NULL);
    EXPECT(has("setup_complete") && g_join_kind == WIFI_KNOWN_AUTH_OWE && g_saved_kind == WIFI_KNOWN_AUTH_OWE,
           "an OWE network joins as one");
    return 0;
}

static int explicit_auth(void) {
    // The kind the app sends: trusted, with no scan of its own, as long as
    // the password fits it.
    const wifi_known_auth_t no_password[] = { WIFI_KNOWN_AUTH_OPEN, WIFI_KNOWN_AUTH_OWE };
    for (int i = 0; i < 2; i++) {
        reset();
        g_network_auth = WIFI_KNOWN_AUTH_PSK;   // the scan isn't asked
        provision_as("", no_password[i], NULL, NULL);
        EXPECT(!has("network_auth") && has("setup_complete") && g_join_kind == no_password[i]
               && g_saved_kind == no_password[i], "an open or OWE network, as the app says");
        reset();
        provision_as("pw", no_password[i], NULL, NULL);
        EXPECT(has("reason:unsupported_security") && !has("wifi_connect"), "a password for one: refused");
    }
    const wifi_known_auth_t secured[] = { WIFI_KNOWN_AUTH_PSK, WIFI_KNOWN_AUTH_SAE };
    for (int i = 0; i < 2; i++) {
        reset();
        provision_as("pw", secured[i], NULL, NULL);
        EXPECT(has("setup_complete") && g_join_kind == secured[i] && g_saved_kind == secured[i],
               "a secured network, as the app says");
        // An empty password for a secured network never joins an open one
        // under its name.
        reset();
        g_network_auth = WIFI_KNOWN_AUTH_OPEN;
        provision_as("", secured[i], NULL, NULL);
        EXPECT(has("reason:unsupported_security") && !has("wifi_connect") && !has("network_auth"),
               "no password for a secured network: refused");
    }
    // A kind this firmware doesn't know: refused, never guessed.
    reset();
    provision_as("pw", WIFI_KNOWN_AUTH_UNSUPPORTED, NULL, NULL);
    EXPECT(has("reason:unsupported_security") && !has("wifi_connect"), "an unknown kind: refused");
    return 0;
}

static int own_reason(void) {
    // An earlier join's failure (a wrong password on another network) is
    // never this attempt's reason.
    reset();
    g_last_join_failure = "wrong_password";
    g_network_auth = WIFI_KNOWN_AUTH_PSK;
    provision("", NULL, NULL);
    EXPECT(has("reason:unsupported_security") && !has("reason:wrong_password"),
           "a refusal before any join: its own reason");
    // A join that fails: that join's reason.
    reset();
    g_join_ok = false;
    provision("pw", NULL, NULL);
    EXPECT(has("fail:wifi:wifi_failed") && has("reason:wrong_password"), "a failed join: its reason");
    // Failures past the Wi-Fi: no Wi-Fi reason, whatever an earlier join left.
    reset();
    g_last_join_failure = "no_ip";
    g_tokens_ok = false;
    provision("pw", NULL, NULL);
    EXPECT(has("fail:auth:auth_failed") && has("reason:") && !has("reason:no_ip"), "credentials refused: none");
    return 0;
}

static int captive_portal(void) {
    network_proxy_config_t proxy = { .type = NETWORK_PROXY_HTTP, .host = "proxy.example", .port = 3128 };
    // Past the scan check, an open network takes exactly the steps a secured
    // one does: no gate of its own that a network Muse works through (a
    // proxy, a portal already signed in) could fail.
    reset();
    provision("pw", NULL, &proxy);
    g_secured_n = g_n;
    memcpy(g_secured_events, g_events, sizeof(g_events));
    reset();
    provision("", NULL, &proxy);
    int open_n = 0;
    bool same = true;
    for (int i = 0; i < g_n; i++) {
        if (!strcmp(g_events[i], "network_auth")) continue;
        same = same && open_n < g_secured_n && !strcmp(g_events[i], g_secured_events[open_n]);
        open_n++;
    }
    EXPECT(same && open_n == g_secured_n, "an open network: the secured one's steps, nothing more");
    EXPECT(has("setup_complete") && find("set:ssid") < find("set:proxy"), "and it sets up, its proxy saved with it");
#if !PAIR_THEN_RESTART
    EXPECT(find("proxy_live") < find("connect_vm"), "the setup's proxy is in use for the VM check");
    // One that doesn't reach Muse at all (a captive portal's) fails that
    // check as a network the phone can replace, and isn't kept.
    reset();
    g_vm_ok = false;
    provision("", NULL, &proxy);
    EXPECT(has("status:wifi_connected") && has("fail:wifi:wifi_failed") && has("reason:muse_unreachable"),
           "the VM check fails it: Muse unreachable on this network");
    EXPECT(find("set:ssid") < find("put_back") && !has("drop") && !has("setup_complete"),
           "and the network goes back out");
    EXPECT(find("put_back") < find("trial_end"), "and its trial with it");
    EXPECT(!has("forget_hand_set"), "and nothing set by hand went for a setup that never happened");
    // Muse answered but the setup failed there (refused, no VM): the setup's
    // own failure, as before.
    reset();
    g_vm_ok = false;
    g_answered = true;
    provision("", NULL, &proxy);
    EXPECT(has("fail:vm:auth_failed") && has("reason:") && has("put_back"), "Muse answered: auth_failed");
    // Nor is a check that failed before asking anything (a binding it can't
    // use) the network's.
    reset();
    g_vm_ok = false;
    g_asks = false;
    provision("", NULL, &proxy);
    EXPECT(has("fail:vm:auth_failed") && !has("reason:muse_unreachable"), "never asked: auth_failed");
#else
    // No VM check before the restart (BLE, Wi-Fi and TLS don't fit at once):
    // the network is on trial through the commit, so a captive portal's is
    // undone after the restart (wifi_trial_tick).
    EXPECT(find("trial_begin") < find("set:ssid") && find("setup_complete") < find("drop") && !has("trial_end"),
           "on trial through the commit");
#endif
    return 0;
}

/* Whether this setup checks the VM over its network before the commit: not
 * where the board restarts to reach Muse, nor for a gadget set up again. */
static bool checks_vm(void) {
#if PAIR_THEN_RESTART
    return false;
#elif CONFIG_MUSE_GADGET_BLE_AUDIO
    return !g_set_up;
#else
    return true;
#endif
}

static int trial(void) {
    for (int again = 0; again < 2; again++) {
        // The network is on trial from before the setup saves it, so a power
        // cut anywhere in the setup leaves the networks from before to go
        // back to.
        reset();
        g_set_up = again;
        provision("pw", NULL, NULL);
        EXPECT(has("setup_complete"), "set up");
        EXPECT(find("snapshot") < find("trial_begin") && find("trial_begin") < find("set:ssid"),
               "on trial before the network is saved");
        EXPECT(find("setup_complete") < find("drop") && !has("put_back"), "committed: the copy goes");
        if (checks_vm()) {
            // Muse answered over it in the setup's own check: the trial ends
            // with the commit.
            EXPECT(has("connect_vm") && find("setup_complete") < find("trial_end"), "checked: kept");
        } else {
            // Committed without hearing from Muse over it: the trial runs on
            // (wifi_trial_tick), the commit doesn't end it.
            EXPECT(!has("connect_vm") && !has("trial_end") && !has("trial_rename:Cafe"),
                   "unchecked: still on trial after the commit");
        }

        // A setup that fails once the trial began puts the networks back and
        // ends the trial it began.
        reset();
        g_set_up = again;
        g_complete_ok = false;
        provision("pw", NULL, NULL);
        EXPECT(find("trial_begin") < find("put_back") && find("put_back") < find("trial_end"),
               "a failed commit: networks back, trial over");
        reset();
        g_set_up = again;
        g_tokens_ok = false;
        provision("pw", NULL, NULL);
        EXPECT(find("put_back") < find("trial_end"), "credentials refused: networks back, trial over");
        // One that fails while an earlier setup's trial runs gives that one
        // back its name: its copy (the networks from before it) still stands.
        reset();
        g_set_up = again;
        g_prior_trial = "Cafe";
        g_trial_joins = 3;
        g_complete_ok = false;
        provision("pw", NULL, NULL);
        EXPECT(find("put_back") < find("trial_rename:Cafe") && !has("trial_end"),
               "a failed setup gives the earlier trial back");
        // With what it had used up (its joins, its time): no fresh budget.
        EXPECT(g_clock_joins == 3 && find("clock_back:Cafe") > find("trial_rename:Cafe"),
               "the earlier trial's budget given back with it");
        // Given back under the clock's lock, its name and its clock together:
        // the heartbeat's count never sees the one without the other.
        {
            int r = find("trial_rename:Cafe"), b = find("clock_back:Cafe"), lock = -1, unlock = -1;
            for (int k = 0; k < r; k++) if (!strcmp(g_events[k], "clock_lock")) lock = k;
            for (int k = g_n - 1; k > b; k--) if (!strcmp(g_events[k], "clock_unlock")) unlock = k;
            bool held = lock >= 0 && unlock > b;
            for (int k = lock + 1; held && k < unlock; k++) if (!strcmp(g_events[k], "clock_unlock")) held = false;
            EXPECT(held, "given back under the clock's lock");
        }
        // The revert the failure owed (a re-setup's, before its journal went)
        // is taken back once its networks are: the earlier trial isn't left
        // owing one. A first setup's failure owes none.
        EXPECT(again ? has("owe") && find("owe") < find("put_back") && find("owe_clear") > find("trial_rename:Cafe")
                     : !has("owe") && !has("owe_clear"),
               "the failure's owed revert taken back with the put-back");
        // An earlier setup's trial whose joins can't be read isn't taken
        // over (they'd come back as none): the setup fails before anything of
        // the trial or the networks changes.
        reset();
        g_set_up = again;
        g_prior_trial = "Cafe";
        g_trial_joins = 5;
        g_joins_unread = true;
        provision("pw", NULL, NULL);
        EXPECT(has("fail:storage:error_storage") && !has("trial_begin") && !has("set:ssid") && !has("trial_rename:Cafe"),
               "joins unread: not taken over, nothing saved");
        // A trial that can't begin stops the setup before anything is saved,
        // and what beginning it may have done partway goes: no trial before,
        // none after.
        reset();
        g_set_up = again;
        g_trial_ok = false;
        provision("pw", NULL, NULL);
        EXPECT(has("fail:storage:error_storage") && !has("set:ssid") && !has("setup_complete"),
               "no trial, nothing saved");
        EXPECT(find("trial_begin") < find("trial_end") && !has("trial_rename:Cafe"), "and no trial left");
        // One that can't take an earlier setup's trial over (a rename that
        // stopped partway: the new name in, the old count not erased) gives
        // that trial back its name, with what it had used up.
        reset();
        g_set_up = again;
        g_prior_trial = "Cafe";
        g_trial_joins = 3;
        g_trial_ok = false;
        provision("pw", NULL, NULL);
        EXPECT(has("fail:storage:error_storage") && !has("set:ssid"), "not taken over: nothing saved");
        EXPECT(find("trial_begin") < find("trial_rename:Cafe") && !has("trial_end"),
               "not taken over: the earlier trial given back its name");
        EXPECT(g_clock_joins == 3 && find("clock_back:Cafe") > find("trial_rename:Cafe"),
               "not taken over: its budget given back with it");
        // A join that fails saved nothing: no trial.
        reset();
        g_set_up = again;
        g_join_ok = false;
        provision("pw", NULL, NULL);
        EXPECT(!has("trial_begin") && !has("trial_end"), "a failed join: no trial");
    }
    return 0;
}

static int saved_floor(void) {
    // A network saved as secured, sent with no password and no kind: refused,
    // not joined as whatever open access point has its name.
    const wifi_known_auth_t secured[] = { WIFI_KNOWN_AUTH_PSK, WIFI_KNOWN_AUTH_SAE };
    for (int i = 0; i < 2; i++) {
        reset();
        g_saved_auth = secured[i];
        provision("", NULL, NULL);
        EXPECT(has("reason:unsupported_security") && !has("wifi_connect"), "saved secured: refused");
        // The app naming it open changes it.
        reset();
        g_saved_auth = secured[i];
        provision_as("", WIFI_KNOWN_AUTH_OPEN, NULL, NULL);
        EXPECT(has("setup_complete") && g_saved_kind == WIFI_KNOWN_AUTH_OPEN, "named open: joined as open");
    }
    // Saved open: the scan says, as for a network not saved.
    reset();
    g_saved_auth = WIFI_KNOWN_AUTH_OPEN;
    g_network_auth = WIFI_KNOWN_AUTH_PSK;
    provision("", NULL, NULL);
    EXPECT(has("network_auth") && has("reason:unsupported_security"), "saved open, heard secured: refused");
    // A password: secured, whatever was saved; WPA3 still, if saved so.
    reset();
    g_saved_auth = WIFI_KNOWN_AUTH_OPEN;
    provision("pw", NULL, NULL);
    EXPECT(has("setup_complete") && g_saved_kind == WIFI_KNOWN_AUTH_PSK, "a password: secured");
    reset();
    g_saved_auth = WIFI_KNOWN_AUTH_SAE;
    provision("pw", NULL, NULL);
    EXPECT(has("setup_complete") && g_join_kind == WIFI_KNOWN_AUTH_SAE && g_saved_kind == WIFI_KNOWN_AUTH_SAE,
           "saved WPA3: stays WPA3");
    // Saved networks that can't be read can't say: nothing is joined, and a
    // set-up gadget stays on its network.
    reset();
    g_set_up = true;
    g_lookup_ok = false;
    provision("", NULL, NULL);
    EXPECT(has("fail:storage:error_storage") && !has("wifi_connect") && !has("wifi_disconnect"),
           "unreadable: refused untouched");
    return 0;
}

static int owe_floor(void) {
    // A network saved as OWE, sent with no password and no kind, stays OWE
    // when the scan hears only an open access point by its name: never joined
    // or saved as open.
    reset();
    g_saved_auth = WIFI_KNOWN_AUTH_OWE;
    g_network_auth = WIFI_KNOWN_AUTH_OPEN;
    provision("", NULL, NULL);
    EXPECT(g_join_kind == WIFI_KNOWN_AUTH_OWE && g_saved_kind == WIFI_KNOWN_AUTH_OWE && has("setup_complete"),
           "saved OWE, an open lookalike heard: OWE");
    // OWE heard: OWE, as for any network.
    reset();
    g_saved_auth = WIFI_KNOWN_AUTH_OWE;
    g_network_auth = WIFI_KNOWN_AUTH_OWE;
    provision("", NULL, NULL);
    EXPECT(g_join_kind == WIFI_KNOWN_AUTH_OWE && has("setup_complete"), "saved OWE, OWE heard: OWE");
    // But an access point by its name that asks for a password refuses it, as
    // for any network sent with no password (the app sends the password, or
    // names the kind); as does none heard.
    const wifi_known_auth_t refused[] = { WIFI_KNOWN_AUTH_PSK, WIFI_KNOWN_AUTH_SAE, WIFI_KNOWN_AUTH_UNKNOWN };
    for (int i = 0; i < 3; i++) {
        reset();
        g_saved_auth = WIFI_KNOWN_AUTH_OWE;
        g_network_auth = refused[i];
        provision("", NULL, NULL);
        EXPECT(has("network_auth") && !has("wifi_connect") && !has("setup_complete")
               && (has("reason:unsupported_security") || has("reason:not_found")),
               "saved OWE, a password asked for (or nothing heard): refused");
    }
    // The app naming it open changes it.
    reset();
    g_saved_auth = WIFI_KNOWN_AUTH_OWE;
    provision_as("", WIFI_KNOWN_AUTH_OPEN, NULL, NULL);
    EXPECT(g_join_kind == WIFI_KNOWN_AUTH_OPEN && g_saved_kind == WIFI_KNOWN_AUTH_OPEN, "named open: open");
    return 0;
}

static int wpa3(void) {
    // A password and no kind: WPA3 where the scan list shows every access
    // point asking for one speaks WPA3 alone (no scan of its own).
    reset();
    g_listed = WIFI_KNOWN_AUTH_SAE;
    provision("pw", NULL, NULL);
    EXPECT(g_join_kind == WIFI_KNOWN_AUTH_SAE && g_saved_kind == WIFI_KNOWN_AUTH_SAE && !has("network_auth"),
           "listed WPA3 alone: WPA3");
    reset();
    g_listed = WIFI_KNOWN_AUTH_PSK;
    provision("pw", NULL, NULL);
    EXPECT(g_join_kind == WIFI_KNOWN_AUTH_PSK && g_saved_kind == WIFI_KNOWN_AUTH_PSK, "listed WPA2: WPA2 or better");
    // The app's psk (WPA2 or better) joined at an access point that speaks
    // WPA3 alone, heard asking for a password only that way: saved as WPA3,
    // the connection held to it. Not where one taking WPA2 was heard, nor with
    // no word of how it's heard, nor if the connection can't be held to WPA3.
    reset();
    g_listed = WIFI_KNOWN_AUTH_SAE;
    g_wpa3_only = true;
    provision_as("pw", WIFI_KNOWN_AUTH_PSK, NULL, NULL);
    EXPECT(g_join_kind == WIFI_KNOWN_AUTH_PSK && g_saved_kind == WIFI_KNOWN_AUTH_SAE && has("require_wpa3"),
           "a WPA3 join: WPA3, and the connection held to it");
    const wifi_known_auth_t heard[] = { WIFI_KNOWN_AUTH_PSK, WIFI_KNOWN_AUTH_UNKNOWN };
    for (int i = 0; i < 2; i++) {
        reset();
        g_listed = heard[i];
        g_wpa3_only = true;
        provision_as("pw", WIFI_KNOWN_AUTH_PSK, NULL, NULL);
        EXPECT(g_saved_kind == WIFI_KNOWN_AUTH_PSK && !has("require_wpa3"),
               "a WPA3 join where WPA2 was heard, or with no word: WPA2 or better");
    }
    reset();
    g_listed = WIFI_KNOWN_AUTH_SAE;
    g_wpa3_only = true;
    g_require_fails = true;
    provision_as("pw", WIFI_KNOWN_AUTH_PSK, NULL, NULL);
    EXPECT(g_saved_kind == WIFI_KNOWN_AUTH_PSK, "not held to WPA3: saved as it was");
    return 0;
}

static int owed_revert(void) {
    // A revert a cut-short re-setup owes is done first, before the saved
    // networks say anything of this one: what it puts back is what this
    // setup starts from.
    reset();
    g_revert_owed = true;
    provision("", NULL, NULL);
    EXPECT(has("trial_revert") && find("trial_revert") < find("lookup") && find("trial_revert") < find("snapshot")
           && has("setup_complete"), "the owed revert, then the setup");
    // One that can't be done is given up (its trial ended), never failing
    // every setup after it.
    reset();
    g_revert_owed = true;
    g_revert_fails = true;
    provision("", NULL, NULL);
    EXPECT(has("trial_revert") && find("trial_end") > find("trial_revert") && find("trial_end") < find("lookup")
           && has("setup_complete"), "an owed revert that can't be done: given up, the setup goes on");
    // A setup's trial times its own network from 0, even under an older
    // trial's name.
    EXPECT(has("trial_clock") && find("trial_clock") < find("set:ssid"), "the trial's clock starts over");
    // Taken over, the trial begun and its clock started under the clock's
    // lock, the clock once the trial is its network's: the heartbeat's count
    // never runs in between.
    EXPECT(find("clock_lock") < find("clock_take_over") && find("clock_take_over") < find("trial_begin")
           && find("trial_begin") < find("trial_clock") && find("trial_clock") < find("clock_unlock"),
           "the take-over, the begin and the clock under the clock's lock");
    return 0;
}

static int owe_unsupported(void) {
    // A build that can't join OWE refuses an OWE network before any join, so
    // a set-up gadget never leaves the network it's on for nothing.
    reset();
    g_set_up = true;
    g_owe_joins = false;
    g_network_auth = WIFI_KNOWN_AUTH_OWE;
    provision("", NULL, NULL);
    EXPECT(has("reason:unsupported_security") && !has("wifi_connect") && !has("wifi_disconnect"),
           "OWE on a build without it: refused untouched");
    reset();
    g_owe_joins = false;
    provision_as("", WIFI_KNOWN_AUTH_OWE, NULL, NULL);
    EXPECT(has("reason:unsupported_security") && !has("wifi_connect"), "named OWE too");
    return 0;
}

int main(int argc, char **argv) {
    const char *which = argc > 1 ? argv[1] : "";
    int rc = !strcmp(which, "staging") ? staging()
           : !strcmp(which, "empty_password") ? empty_password()
           : !strcmp(which, "explicit_auth") ? explicit_auth()
           : !strcmp(which, "own_reason") ? own_reason()
           : !strcmp(which, "captive_portal") ? captive_portal()
           : !strcmp(which, "trial") ? trial()
           : !strcmp(which, "saved_floor") ? saved_floor()
           : !strcmp(which, "owe_floor") ? owe_floor()
           : !strcmp(which, "wpa3") ? wpa3()
           : !strcmp(which, "owed_revert") ? owed_revert()
           : !strcmp(which, "owe_unsupported") ? owe_unsupported() : 2;
    if (rc == 0) printf("PASS %s\n", which);
    return rc;
}
'''


class LinkOpenWifiSetupTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        compiler = shlex.split(os.environ.get("CC", "cc"))
        if not compiler or shutil.which(compiler[0]) is None:
            raise unittest.SkipTest("C compiler unavailable")
        cls.tmp = tempfile.TemporaryDirectory(prefix="open-wifi-setup-")
        cls.addClassCleanup(cls.tmp.cleanup)
        app = APP.read_text()
        functions = "\n".join(function_source(app, signature) for signature in FUNCTIONS)
        source = Path(cls.tmp.name) / "harness.c"
        source.write_text((FAKES + SCENARIOS).replace("@FUNCTIONS@", functions))
        cls.binaries = {}
        # Control-only, Muse (pairs then restarts), and a BLE gadget with Wi-Fi
        # (set up again without a VM check).
        for name, restart, gadget in (("0", "0", "0"), ("1", "1", "0"), ("gadget", "0", "1")):
            binary = Path(cls.tmp.name) / f"harness-{name}"
            compiled = subprocess.run(
                [*compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", f"-DPAIR_THEN_RESTART={restart}",
                 f"-DCONFIG_MUSE_GADGET_BLE_AUDIO={gadget}",
                 "-I", str(ROOT / "main"),
                 "-I", str(ROOT / "components" / "network_proxy" / "include"),
                 "-I", str(ROOT / "tests" / "link_fakes"),
                 str(source), "-o", str(binary)],
                capture_output=True, text=True)
            if compiled.returncode:
                raise AssertionError(compiled.stdout + compiled.stderr)
            cls.binaries[name] = binary

    def run_case(self, case: str) -> None:
        for restart, binary in self.binaries.items():
            with self.subTest(pair_then_restart=restart):
                ran = subprocess.run([str(binary), case], capture_output=True, text=True)
                self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
                self.assertIn(f"PASS {case}", ran.stdout)

    def test_a_setup_saves_its_network_only_when_it_holds(self) -> None:
        self.run_case("staging")

    def test_no_password_only_for_a_network_the_scan_shows_open_or_owe(self) -> None:
        self.run_case("empty_password")

    def test_the_kind_the_app_sends(self) -> None:
        self.run_case("explicit_auth")

    def test_the_phone_hears_this_attempts_reason(self) -> None:
        self.run_case("own_reason")

    def test_an_open_network_takes_the_same_steps_as_a_secured_one(self) -> None:
        self.run_case("captive_portal")

    def test_a_setups_network_is_on_trial_until_muse_answers(self) -> None:
        self.run_case("trial")

    def test_a_network_saved_as_secured_stays_secured(self) -> None:
        self.run_case("saved_floor")

    def test_a_network_saved_as_owe_stays_owe(self) -> None:
        self.run_case("owe_floor")

    def test_a_wpa3_network_is_saved_as_wpa3(self) -> None:
        self.run_case("wpa3")

    def test_an_owed_revert_comes_before_a_new_setup(self) -> None:
        self.run_case("owed_revert")

    def test_owe_on_a_build_without_it_is_refused_untouched(self) -> None:
        self.run_case("owe_unsupported")


if __name__ == "__main__":
    unittest.main()
