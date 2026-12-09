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
- A setup with no password joins only a network the scan shows open.
- An open network goes through the same steps as a secured one: one that
  doesn't reach Muse (a captive portal's) fails the setup's own VM check where
  the board has one, and isn't kept. No check of its own, stricter than
  that, can strand a setup that would work.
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
    g_connected = true;
    g_set_up = false;
    g_join_ok = true;
    g_ota_result = -1;
    atomic_store(&s_link_wifi_left, false);
    g_remember_ok = true;
    g_network_open = true;
    atomic_store(&s_ota_pending_verify, false);
    set_running_state(ESP_OTA_IMG_VALID);
}

static void provision(const char *password, const char *ota_url, const network_proxy_config_t *proxy) {
    on_provision("home", password, "access", "refresh", "user", ota_url, false,
                 "https://api.example", "https://api-v2.example", "noise.example", proxy, NULL, "", 7);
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
    EXPECT(has("fail:vm:auth_failed") && has("put_back") && !has("drop"), "the VM doesn't answer: put back");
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
#if !PAIR_THEN_RESTART
    reset();
    g_set_up = true;
    g_vm_ok = false;
    provision("", NULL, NULL);
    EXPECT(has("fail:vm:auth_failed") && has("wifi_disconnect"), "and so does a captive portal's");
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
    g_network_open = false;
    provision("", NULL, NULL);
    EXPECT(!has("wifi_connect") && !has("wifi_disconnect"), "never joined, never left");
    return 0;
}

static int empty_password(void) {
    // No password: only for a network the scan shows open, never joined otherwise.
    reset();
    g_network_open = false;
    provision("", NULL, NULL);
    EXPECT(has("open_check") && has("fail:wifi:wifi_failed"), "no password for a secured network");
    EXPECT(!has("wifi_connect") && !has("store_tokens"), "not joined");
    expect_saved_networks_untouched("not joined: nothing saved");
    // A password: no scan check.
    reset();
    provision("pw", NULL, NULL);
    EXPECT(!has("open_check"), "a secured network needs none");
    // An open network the scan shows open joins.
    reset();
    provision("", NULL, NULL);
    EXPECT(find("open_check") < find("wifi_connect") && has("setup_complete"), "an open network joins");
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
        if (!strcmp(g_events[i], "open_check")) continue;
        same = same && open_n < g_secured_n && !strcmp(g_events[i], g_secured_events[open_n]);
        open_n++;
    }
    EXPECT(same && open_n == g_secured_n, "an open network: the secured one's steps, nothing more");
    EXPECT(has("setup_complete") && find("set:ssid") < find("set:proxy"), "and it sets up, its proxy saved with it");
#if !PAIR_THEN_RESTART
    EXPECT(find("proxy_live") < find("connect_vm"), "the setup's proxy is in use for the VM check");
    // One that doesn't reach Muse (a captive portal's) fails that check and
    // isn't kept.
    reset();
    g_vm_ok = false;
    provision("", NULL, &proxy);
    EXPECT(has("status:wifi_connected") && has("fail:vm:auth_failed"), "the VM check fails it");
    EXPECT(find("set:ssid") < find("put_back") && !has("drop") && !has("setup_complete"),
           "and the network goes back out");
#endif
    return 0;
}

int main(int argc, char **argv) {
    const char *which = argc > 1 ? argv[1] : "";
    int rc = !strcmp(which, "staging") ? staging()
           : !strcmp(which, "empty_password") ? empty_password()
           : !strcmp(which, "captive_portal") ? captive_portal() : 2;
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
        for restart in ("0", "1"):  # control-only, and Muse (pairs then restarts)
            binary = Path(cls.tmp.name) / f"harness-{restart}"
            compiled = subprocess.run(
                [*compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", f"-DPAIR_THEN_RESTART={restart}",
                 "-I", str(ROOT / "main"),
                 "-I", str(ROOT / "components" / "network_proxy" / "include"),
                 "-I", str(ROOT / "tests" / "link_fakes"),
                 str(source), "-o", str(binary)],
                capture_output=True, text=True)
            if compiled.returncode:
                raise AssertionError(compiled.stdout + compiled.stderr)
            cls.binaries[restart] = binary

    def run_case(self, case: str) -> None:
        for restart, binary in self.binaries.items():
            with self.subTest(pair_then_restart=restart):
                ran = subprocess.run([str(binary), case], capture_output=True, text=True)
                self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
                self.assertIn(f"PASS {case}", ran.stdout)

    def test_a_setup_saves_its_network_only_when_it_holds(self) -> None:
        self.run_case("staging")

    def test_no_password_only_for_a_network_the_scan_shows_open(self) -> None:
        self.run_case("empty_password")

    def test_an_open_network_takes_the_same_steps_as_a_secured_one(self) -> None:
        self.run_case("captive_portal")


if __name__ == "__main__":
    unittest.main()
