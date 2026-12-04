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

- A setup saves the network it joined only once nothing short of its commit
  can fail, and puts the saved networks back if the commit doesn't hold. A
  join that fails, credentials refused or a VM that can't be reached leave the
  saved networks as they were.
- A setup with no password joins only a network the scan shows open.
- An open network counts only once Muse answers through it (a TLS check where
  one fits beside Bluetooth, else a TCP one): a captive portal's network
  fails the Wi-Fi step, and the phone can pick another.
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
    g_remember_ok = true;
    g_network_open = true;
    g_reaches_muse = true;
    atomic_store(&s_ota_pending_verify, false);
    set_running_state(ESP_OTA_IMG_VALID);
}

static void provision(const char *password, const char *ota_url, const network_proxy_config_t *proxy) {
    on_provision("home", password, "access", "refresh", "user", ota_url, false,
                 "https://api.example", "https://api-v2.example", "noise.example", proxy, NULL, 7);
}

#if PAIR_THEN_RESTART
#define PROBE "probe_tcp"   /* no TLS beside Bluetooth on these boards */
#else
#define PROBE "probe_tls"
#endif

static void expect_saved_networks_untouched(const char *what) {
    EXPECT(!has("set:ssid") && !has("set:password") && !has("set:proxy") && !has("set:wifi_channel"), what);
    EXPECT(!has("put_back"), what);   /* nothing to put back */
}

static int staging(void) {
    // A setup that completes keeps the network it joined: saved once the
    // join (and an open network's check) passed, ahead of the tokens as
    // before, and kept at the commit.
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

    // A setup-time update round keeps the network the new image joins.
    reset();
    provision("pw", "https://fw.example/device.bin", NULL);
    EXPECT(has("set:ssid") && find("set:ssid") < find("ota_start"), "an update round keeps its network");
    EXPECT(has("drop") && !has("put_back"), "and doesn't put the old list back");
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
    reset();
    g_set_up = true;
    g_reaches_muse = false;
    provision("", NULL, NULL);
    EXPECT(has("fail:wifi:wifi_failed") && has("wifi_disconnect"), "and so does a captive portal's");
    reset();
    g_set_up = true;
    provision("pw", NULL, NULL);
    EXPECT(has("setup_complete") && !has("wifi_disconnect"), "a setup that commits stays on its network");
    // Not set up: the failure's own wipe disconnects (setup_fail_for_session), not this.
    reset();
    g_tokens_ok = false;
    provision("pw", NULL, NULL);
    EXPECT(!has("wifi_disconnect"), "nothing extra for a device not set up");
    // A join that failed has nothing to leave.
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
    // A password: no scan check, no reachability check.
    reset();
    provision("pw", NULL, NULL);
    EXPECT(!has("open_check") && !has("probe_tls") && !has("probe_tcp"), "a secured network needs neither");
    // An open network the scan shows open joins.
    reset();
    provision("", NULL, NULL);
    EXPECT(find("open_check") < find("wifi_connect") && has("setup_complete"), "an open network joins");
    return 0;
}

static int captive_portal(void) {
    network_proxy_config_t proxy = { .type = NETWORK_PROXY_HTTP, .host = "proxy.example", .port = 3128 };
    // An open network that doesn't reach Muse (a captive portal): the Wi-Fi
    // step fails, so the phone can pick another, and nothing is saved.
    reset();
    g_reaches_muse = false;
    provision("", NULL, NULL);
    EXPECT(has("wifi_connect") && has(PROBE) && find("wifi_connect") < find(PROBE), "checked once joined");
    EXPECT(has("fail:wifi:wifi_failed") && !has("status:wifi_connected"), "reported as the Wi-Fi failing");
    EXPECT(!has("store_tokens") && !has("setup_complete"), "the setup goes no further");
    expect_saved_networks_untouched("captive portal: nothing saved");
    // An open network Muse answers through sets up and is saved.
    reset();
    provision("", NULL, NULL);
    EXPECT(has(PROBE) && find(PROBE) < find("status:wifi_connected"), "checked before it counts as connected");
    EXPECT(has("setup_complete") && has("set:ssid"), "an open network that reaches Muse sets up");
    // The proxy the setup sent is in use for the check, and saved with the network.
    reset();
    provision("", NULL, &proxy);
    EXPECT(find("proxy_live") < find(PROBE), "the check goes through the setup's proxy");
    EXPECT(find("set:ssid") < find("set:proxy") && find("set:proxy") < find("setup_complete"),
           "the proxy is saved with the network");
    reset();
    g_reaches_muse = false;
    provision("", NULL, &proxy);
    EXPECT(!has("set:proxy"), "a failed check saves no proxy");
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

    def test_an_open_network_must_reach_muse(self) -> None:
        self.run_case("captive_portal")


if __name__ == "__main__":
    unittest.main()
