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
"""Every setup or re-setup failure leaves both the stored and the in-memory
server addresses as they were before it (main/app.c's
setup_fail_for_session): a re-setup's rollback brings the old ones back,
in RAM too, before the old setup's tokens are used again; a first setup's
wipe leaves the defaults. A re-setup whose rollback fails is wiped too, and
the last owner's things go with it as at any unpair. On the host, with the real setters and
muse_server_hosts.h: a release build puts a stored server it doesn't allow
back as the default."""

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
from test_link_unpair_storage_contract import _function_body

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "vm_api.h"
#include "muse_server_hosts.h"
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#if CONFIG_HOMEHUB_CUSTOM_SERVER_HOSTS
#define OLD_API_IN_RAM "https://old-api.example"
#define OLD_NOISE_IN_RAM "old-noise.example"
#else
/* A release build doesn't allow the old setup's servers: the defaults. */
#define OLD_API_IN_RAM VM_API_DEFAULT_BASE_URL
#define OLD_NOISE_IN_RAM NOISE_DEFAULT_HOST
#endif
static const char *TAG = "t";
#define LED_STATE_ERROR 1
#define CONFIRM_TO_RETRY 0   /* a failed Wi-Fi join's idle limit again (app.c) */
static char stored_api[256], stored_noise[256];
static bool journal_open, rolled_back, wiped, rollback_fails, wipe_unrecorded;
/* Why the Wi-Fi join failed (wifi_mgr.h), until something joins again. */
static const char *join_failure = "";
static const char *wifi_mgr_last_join_failure(void) { return join_failure; }
static const char *sent_status = "", *sent_reason = "";
static int disconnects, releases;
/* The last owner's things (owner_data.c, the passcode, the bonds and hand-set token): asked for before the
 * pairing's erase, the rest after it. */
static int owner_wipes, passcode_forgets, owner_links;
static bool owner_wipe_before_erase;
static bool config_get_str(const char *key, char *out, size_t cap) {
    const char *v = !strcmp(key, "api_url_v2") ? stored_api : !strcmp(key, "noise_host") ? stored_noise : "";
    snprintf(out, cap, "%s", v);
    return v[0] != '\0';
}
/* An owner change's mark: a re-setup's rollback erases it (config_store.c, link_reprovision_journal_harness.c); the
 * failure erases it itself only once an unpair did the whole cleanup. */
static bool wipe_mark_erased;
static bool config_erase_key(const char *key) {
    if (!strcmp(key, "owner_wipe")) wipe_mark_erased = true;
    return true;
}
#define OWNER_WIPE_KEY "owner_wipe"   /* app.c: an owner change's mark */
static __attribute__((unused)) bool s_owner_change_unfinished;   /* app.c: a re-setup committed whose owner cleanup didn't finish */
static bool committed_unfinished;   /* this case's: an unpair expected */
/* A network the setup saved on trial (app.c's s_setup_wifi_out): its revert owed by the failure, with the journal
 * still open. */
static bool s_setup_wifi_out, s_setup_wifi_owed_now;
static int owes;
static bool owed_with_journal_open, owe_fails;
static __attribute__((unused)) bool wifi_known_trial_owe_revert(void) {
    owes++;
    owed_with_journal_open = journal_open && !rolled_back;
    return !owe_fails;
}
static bool config_reprovision_open(void) { return journal_open; }
static bool config_reprovision_rollback(void) {
    if (rollback_fails) return false;   /* e.g. NVS too full to put a key back */
    /* The old setup's servers come back in the store. */
    snprintf(stored_api, sizeof(stored_api), "https://old-api.example");
    snprintf(stored_noise, sizeof(stored_noise), "old-noise.example");
    journal_open = false;
    rolled_back = true;
    join_failure = "";   /* the old setup's Wi-Fi comes back */
    return true;
}
@PRODUCTION@
/* A Wi-Fi setup on a boot that left the last owner's unpair for later (app.c, run by test_link_token_refusal.py):
 * none here. */
static __attribute__((unused)) bool s_owner_unpair_deferred, s_setup_unpaired_owner;
static void disconnect_vm_transports(void) { disconnects++; }
static int vm_forgets, setup_changes;   /* the setup's VM session ended; its token proof dropped */
static void forget_vm_session(void) { vm_forgets++; }
static __attribute__((unused)) void mg_glue_setup_changed(void) { setup_changes++; }
static int unmarks;   /* the setup marker erased */
static __attribute__((unused)) bool config_clear_setup_complete(void) { unmarks++; return true; }
static void session_tokens_release(void) {
    /* The old tokens are usable again only once the old servers are back in RAM. */
    assert(disconnects == 1);
    assert(!strcmp(s_api_base, OLD_API_IN_RAM) && !strcmp(s_noise_host, OLD_NOISE_IN_RAM));
    releases++;
}
typedef enum { SETUP_RESET_UNPAIR, SETUP_RESET_KEEP_DEVICE_KEY, SETUP_RESET_FAILED_SETUP } setup_reset_scope_t;
static int s_queued;   /* a failed unpair queued again, writes held */
static void queue_failed_reset(setup_reset_scope_t scope) { assert(scope == SETUP_RESET_UNPAIR); s_queued++; }
static bool wipe_fails;   /* the erase fails part-way */
static bool setup_wipe_to_clean(setup_reset_scope_t scope) {
    /* A failed setup's clean-up keeps its network; one that leaves the gadget with no owner (its old setup not put
     * back) is an unpair, the networks with it. */
    assert(scope == (rollback_fails || committed_unfinished ? SETUP_RESET_UNPAIR : SETUP_RESET_FAILED_SETUP));
    if (wipe_fails) return false;
    stored_api[0] = stored_noise[0] = '\0';
    wiped = true;
    join_failure = "";
    return true;
}
static bool owner_data_forget_making_room(const char *why, bool forget_wifi, bool locks_held) {
    (void)why; (void)locks_held;
    assert(forget_wifi);   /* only a gadget left with no owner gets here: its networks go */
    owner_wipes++;
    owner_wipe_before_erase = !wiped;
    return !wipe_unrecorded;
}
static bool passcode_forget(const char *why) { (void)why; assert(wiped); passcode_forgets++; return true; }
static bool forget_owner_live(bool keep_phone) { assert(wiped && !keep_phone); owner_links++; return true; }
/* A re-setup that ended with no owner restarts before a new one (owner_data_restart_owed()). */
static int restarts;
static bool owner_data_restart_owed(void) { return owner_wipes > 0; }
/* The connectivity history saved while offline (its own test: test_link_events.py), and how often it was
 * forgotten by the time of the last restart. */
static int history_forgets, history_forgets_at_restart;
static bool link_events_forget_owner(void) { history_forgets++; return true; }
static void restart_after_setup_reset(void) { restarts++; history_forgets_at_restart = history_forgets; }
static bool s_unpair_took_part;   /* a fallback unpair whose record is stored, then failed */
static bool config_owner_reset_recorded(void) { return s_unpair_took_part; }

static void setup_window_lock_take(void) {}
static void setup_window_lock_give(void) {}
/* The session a failed Wi-Fi join kept for a retry (app.c, run by test_link_pairing_handshake). */
static uint32_t s_retry_session;
static bool link_pairing_session_is_current(uint32_t g) { (void)g; return true; }
static bool link_pairing_session_committed(uint32_t g) { (void)g; return false; }
static void confirmed_idle_end(uint32_t g) { (void)g; }   /* a session past its window (test_link_pairing_handshake) */
static void setup_stage_set(const char *s) { (void)s; }
static void ui_set_status(const char *s) { (void)s; }
static void led_status_set_state(int s) { (void)s; }
static bool ble_server_send_pairing_status_reason(const char *s, const char *reason, uint32_t g) {
    (void)g;
    sent_status = s;
    sent_reason = reason;
    return true;
}
static void ble_server_send_status(const char *s) { (void)s; }
static bool link_pairing_extend_provisioning_deadline(uint32_t g) { (void)g; return false; }
static uint32_t advance_confirm_generation_locked(void) { return 1; }
static void start_confirm_timeout(int to, uint32_t a, uint32_t b) { (void)to; (void)a; (void)b; }
static uint32_t link_pairing_session_generation(void) { return 1; }
static void ble_server_disconnect_pairing_session(uint32_t g) { (void)g; }
static void link_pairing_reset(void) {}
static uint32_t ble_server_link(void) { return 1; }
static void ble_server_delayed_disconnect(uint32_t link, uint32_t ms) { (void)link; (void)ms; }
@FAIL@

static void new_setup_live(void) {
    /* What a setup has done by the time it fails: the new servers stored and in RAM. */
    snprintf(stored_api, sizeof(stored_api), "https://new-api.example");
    snprintf(stored_noise, sizeof(stored_noise), "new-noise.example");
    vm_api_set_base_url(stored_api);
    noise_ctrl_set_host(stored_noise);
    disconnects = releases = 0;
    rolled_back = wiped = rollback_fails = owner_wipe_before_erase = wipe_unrecorded = false;
    s_setup_wifi_out = s_setup_wifi_owed_now = owed_with_journal_open = owe_fails = wipe_mark_erased = false;
    committed_unfinished = false;
    owes = vm_forgets = setup_changes = unmarks = 0;
    s_unpair_took_part = wipe_fails = false;
    owner_wipes = passcode_forgets = owner_links = restarts = s_queued = 0;
    history_forgets = history_forgets_at_restart = 0;
    join_failure = "wrong_password";
    sent_status = sent_reason = "";
}

int main(void) {
    const char *stages[] = { "wifi", "auth", "vm", "storage", "pairing" };
    /* The reason each failure's caller passes: this attempt's own, never one
     * an earlier join left behind (join_failure says "wrong_password"). */
    const char *reasons[] = { "unsupported_security", "", "", "", "" };
    for (unsigned i = 0; i < sizeof(stages) / sizeof(stages[0]); i++) {
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        /* A re-setup: the rollback's servers, stored and in RAM, before the old tokens. */
        new_setup_live();
        journal_open = true;
        setup_fail_for_session(stages[i], "auth_failed", reasons[i], 1);
        assert(rolled_back && !wiped && releases == 1);
        assert(!strcmp(sent_status, "auth_failed") && !strcmp(sent_reason, reasons[i]));
        assert(!strcmp(s_api_base, OLD_API_IN_RAM) && !strcmp(s_noise_host, OLD_NOISE_IN_RAM));
        assert(owner_wipes == 0 && passcode_forgets == 0 && owner_links == 0 && restarts == 0);   /* the owner keeps it */
        assert(owes == 0);   /* no network saved on trial: nothing owed */
        /* One that saved its network on trial owes its revert first, the journal still open: a power cut before
         * the network is put back still reverts it at boot. */
        new_setup_live();
        journal_open = true;
        s_setup_wifi_out = true;
        setup_fail_for_session(stages[i], "auth_failed", reasons[i], 1);
        assert(owes == 1 && owed_with_journal_open && s_setup_wifi_owed_now && rolled_back);
        /* ...and one it couldn't owe says so (the put-back clears none). */
        new_setup_live();
        journal_open = true;
        s_setup_wifi_out = owe_fails = true;
        setup_fail_for_session(stages[i], "auth_failed", reasons[i], 1);
        assert(owes == 1 && !s_setup_wifi_owed_now);
        /* A re-setup whose old setup can't be put back: the gadget ends up with no owner, so the last one's things
         * go as at any unpair, the wipe recorded before the pairing's erase. */
        new_setup_live();
        journal_open = true;
        rollback_fails = true;
        setup_fail_for_session(stages[i], "auth_failed", reasons[i], 1);
        assert(wiped && !stored_api[0] && !stored_noise[0]);
        assert(owner_wipes == 1 && owner_wipe_before_erase && passcode_forgets == 1 && owner_links == 1);
        assert(restarts == 1);   /* before a new owner sets it up */
        /* ...and one whose wipe can't be recorded keeps the pairing (its journal open for the next boot), never an
         * unpaired gadget with the last owner's things left. */
        new_setup_live();
        journal_open = true;
        rollback_fails = wipe_unrecorded = true;
        setup_fail_for_session(stages[i], "auth_failed", reasons[i], 1);
        assert(!wiped && stored_api[0] && journal_open && passcode_forgets == 0 && owner_links == 0);
        assert(restarts == 0 && s_queued == 1);   /* writes held, the whole unpair queued for the app task */
        /* ...and one whose unpair stored its record before a later step failed restarts (boot finishes it), while one
         * with no record stored is queued again, never restarted. */
        new_setup_live();
        journal_open = true;
        rollback_fails = wipe_fails = s_unpair_took_part = true;
        setup_fail_for_session(stages[i], "auth_failed", reasons[i], 1);
        assert(restarts == 1 && !strcmp(sent_status, "error_storage"));
        assert(history_forgets_at_restart == 1);   /* nor saved again by that restart */
        new_setup_live();
        journal_open = true;
        rollback_fails = wipe_fails = true;
        s_unpair_took_part = false;
        setup_fail_for_session(stages[i], "auth_failed", reasons[i], 1);
        assert(restarts == 0 && s_queued == 1);
        wipe_fails = false;
        /* A re-setup that committed but couldn't finish the last owner's cleanup (commit_setup()): no rollback (its
         * old setup is gone), so it ends as one that can't be put back: unpaired, the last owner's things gone, the
         * owner change's mark with them, and a restart before anyone sets it up. */
        new_setup_live();
        s_owner_change_unfinished = committed_unfinished = true;
        setup_fail_for_session("storage", "error_storage", "", 1);
        assert(!rolled_back && wiped && owner_wipes == 1 && owner_wipe_before_erase && passcode_forgets == 1
               && owner_links == 1 && wipe_mark_erased && restarts == 1 && !s_owner_change_unfinished);
        assert(!strcmp(sent_status, "error_storage"));
        assert(vm_forgets == 1 && setup_changes == 1);   /* nothing the last setup authorized goes on */
        /* The owner data's record not stored: its unpair goes on all the same, the setup's own marks carrying the
         * owner cleanup to the next boot (the mark stays). */
        new_setup_live();
        s_owner_change_unfinished = committed_unfinished = wipe_unrecorded = true;
        setup_fail_for_session("storage", "error_storage", "", 1);
        assert(wiped && !wipe_mark_erased && s_queued == 0 && vm_forgets == 1 && setup_changes == 1);
        assert(!strcmp(sent_status, "error_storage"));
        /* ...and when the unpair itself can't be stored (queued, writes held), the setup marker goes, so a restart
         * meanwhile never keeps the setup, and the last setup's VM session and token proof still end now. */
        new_setup_live();
        s_owner_change_unfinished = committed_unfinished = wipe_fails = true;
        setup_fail_for_session("storage", "error_storage", "", 1);
        assert(s_queued == 1 && unmarks == 1 && vm_forgets == 1 && setup_changes == 1);
        assert(!strcmp(sent_status, "error_storage"));
        wipe_fails = false;
#endif
        /* A first setup: wiped, and the defaults in RAM; no journal, nothing owed (a setup never finished reverts
         * at boot by itself). */
        new_setup_live();
        journal_open = false;
        s_setup_wifi_out = true;
        setup_fail_for_session(stages[i], "auth_failed", reasons[i], 1);
        assert(wiped && !stored_api[0] && !stored_noise[0]);
        assert(owes == 0);
        /* The phone hears the reason the caller passed, never an earlier join's. */
        assert(!strcmp(sent_status, "auth_failed") && !strcmp(sent_reason, reasons[i]));
        assert(!strcmp(s_api_base, VM_API_DEFAULT_BASE_URL) && !strcmp(s_noise_host, NOISE_DEFAULT_HOST));
        assert(owner_wipes == 0);   /* no owner before it */
    }
    puts("setup failure: servers restored, stored and in RAM");
    return 0;
}
"""


def _function(source: str, prefix: str) -> str:
    start = source.index(prefix)
    brace = source.index("{", start)
    return source[start:brace] + "{" + _function_body(source, prefix) + "}\n"


class SetupFailureRestoresServers(unittest.TestCase):
    def run_profile(self, gadget: bool, custom_hosts: bool = True) -> None:
        app = (ROOT / "main/app.c").read_text()
        api = (ROOT / "main/vm_api.c").read_text()
        noise = (ROOT / "main/noise_control.cpp").read_text()
        production = "\n".join(re.findall(r"^(?:static char s_(?:api_base|noise_host)\[.*|#define NOISE_DEFAULT_HOST .*)$",
                                          api + noise, re.MULTILINE))
        production += "\n" + _function(api, "void vm_api_set_base_url(const char *url)")
        production += _function(noise, 'extern "C" void noise_ctrl_set_host(const char *host)').replace('extern "C" ', "")
        production += _function(app, "static void endpoints_from_store(void)")
        fail = _function(app, "static void setup_fail_for_session(")
        code = HARNESS.replace("@PRODUCTION@", production).replace("@FAIL@", fail)
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / "t.c").write_text(code)
            exe = str(d / "t")
            cc = shlex.split(os.environ.get("CC", "cc"))
            subprocess.run(cc + ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-variable",
                                 "-Wno-unused-function", f"-DCONFIG_MUSE_GADGET_BLE_AUDIO={int(gadget)}",
                                 "-DCONFIG_MUSE_GADGET_BLE_STANDALONE=0",
                                 f"-DCONFIG_HOMEHUB_CUSTOM_SERVER_HOSTS={int(custom_hosts)}",
                                 "-include", str(ROOT / "tests/host_compat.h"),
                                 "-I", str(ROOT / "main"), "-I", str(ROOT / "components/muse"),
                                 str(d / "t.c"), "-o", exe], check=True)
            out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout
            self.assertIn("servers restored", out)

    def test_gadget_with_resetup(self) -> None:
        self.run_profile(True)

    def test_link_only(self) -> None:
        self.run_profile(False)

    def test_release_build_drops_a_server_it_does_not_allow(self) -> None:
        self.run_profile(True, custom_hosts=False)
        self.run_profile(False, custom_hosts=False)


if __name__ == "__main__":
    unittest.main()
