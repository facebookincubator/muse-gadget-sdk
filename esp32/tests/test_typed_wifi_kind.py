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

"""The kind a network typed in on the device (Settings, the console) is saved as,
and the kind the phone's scan list shows.

Runs app.c's real app_wifi_set_credentials() against fakes of the saved
networks and the last scan: a password is a secured network; none is an open
network, or an OWE one where the scan list shows it so (WPA3 stays WPA3). The
person's change ends a Wi-Fi trial (wifi_known.h), so a revert never undoes it.

The scan list the phone gets (app.c's send_cached_scan_to_client, with
wifi_mgr.c's own rule) marks a network secure when it asks for a password:
not an open one, nor an OWE one, which the app would otherwise ask a password
for that the join never uses.
"""

from __future__ import annotations

import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_cjson import cjson_dir, cjson_source  # noqa: E402
from test_setup_ota_round import APP, ROOT, function_source  # noqa: E402


HARNESS = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wifi_known_auth.h"

#define ESP_LOGW(tag, ...) ((void)(tag))
static const char *TAG = "test";

static bool g_heard_open, g_heard_owe;   /* what the scan list shows under the name */
static wifi_known_auth_t g_was = WIFI_KNOWN_AUTH_UNKNOWN;   /* the kind it's saved as, if it is */
static wifi_known_auth_t g_saved = (wifi_known_auth_t)-1;
static char g_saved_pass[65];
/* As wifi_mgr.c sums a network's access points up: OWE over open. */
static wifi_known_auth_t wifi_mgr_listed_network_auth(const char *ssid) {
    (void)ssid;
    return g_heard_owe ? WIFI_KNOWN_AUTH_OWE : g_heard_open ? WIFI_KNOWN_AUTH_OPEN : WIFI_KNOWN_AUTH_UNKNOWN;
}
static bool wifi_known_lookup(const char *ssid, bool *found, wifi_known_auth_t *auth) {
    (void)ssid;
    *found = g_was != WIFI_KNOWN_AUTH_UNKNOWN;
    *auth = g_was;
    return true;
}
static bool wifi_known_remember(const char *ssid, const char *pass, wifi_known_auth_t auth, int hidden) {
    (void)ssid; (void)hidden;
    g_saved = auth;
    snprintf(g_saved_pass, sizeof(g_saved_pass), "%s", pass);
    return true;
}
static void wifi_known_forget_all(void) {}
static int g_trial_ends;   /* a person's change ends a Wi-Fi trial */
static bool wifi_known_trial_end(void) { g_trial_ends++; return true; }
static void ui_set_wifi(const char *ssid) { (void)ssid; }

@FUNCTION@

#define EXPECT(cond, what) do { if (!(cond)) { fprintf(stderr, "FAILED: %s\n", what); exit(1); } } while (0)

static wifi_known_auth_t typed(const char *pass, bool open, bool owe) {
    g_heard_open = open;
    g_heard_owe = owe;
    g_saved = (wifi_known_auth_t)-1;
    app_wifi_set_credentials("net", pass, false);
    return g_saved;
}

int main(void) {
    EXPECT(typed("secret", false, false) == WIFI_KNOWN_AUTH_PSK, "a password: secured");
    EXPECT(typed("secret", true, true) == WIFI_KNOWN_AUTH_PSK, "whatever the scan heard");
    EXPECT(typed("", false, false) == WIFI_KNOWN_AUTH_OPEN, "none, not heard: open");
    EXPECT(typed("", true, false) == WIFI_KNOWN_AUTH_OPEN, "none, heard open: open");
    EXPECT(typed("", false, true) == WIFI_KNOWN_AUTH_OWE, "none, heard as OWE alone: OWE");
    EXPECT(typed("", true, true) == WIFI_KNOWN_AUTH_OWE, "open and OWE under one name: OWE");
    // A network saved as WPA3 typed again with its password stays WPA3.
    g_was = WIFI_KNOWN_AUTH_SAE;
    EXPECT(typed("secret", false, false) == WIFI_KNOWN_AUTH_SAE, "saved WPA3: stays WPA3");
    g_was = WIFI_KNOWN_AUTH_PSK;
    EXPECT(typed("secret", false, false) == WIFI_KNOWN_AUTH_PSK, "saved WPA2: secured");
    g_was = WIFI_KNOWN_AUTH_UNKNOWN;
    EXPECT(typed(NULL, false, true) == WIFI_KNOWN_AUTH_OWE && !g_saved_pass[0], "no password at all");
    // The person's change ends a Wi-Fi trial, so a revert never undoes it.
    g_trial_ends = 0;
    typed("secret", false, false);
    EXPECT(g_trial_ends == 1, "a typed network ends the trial");
    puts("PASS typed wifi kind");
    return 0;
}
'''


SCAN_HARNESS = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

/* ESP-IDF's wifi_auth_mode_t values. */
enum { WIFI_AUTH_OPEN = 0, WIFI_AUTH_WEP, WIFI_AUTH_WPA_PSK, WIFI_AUTH_WPA2_PSK, WIFI_AUTH_WPA_WPA2_PSK,
       WIFI_AUTH_WPA2_ENTERPRISE, WIFI_AUTH_WPA3_PSK, WIFI_AUTH_WPA2_WPA3_PSK, WIFI_AUTH_WAPI_PSK, WIFI_AUTH_OWE };
typedef struct { char ssid[33]; int8_t rssi; uint8_t auth_mode; } wifi_scan_entry_t;
#define MAX_SCAN_RESULTS 25

static const wifi_scan_entry_t g_scan[] = {
    {"Cafe", -40, WIFI_AUTH_OPEN}, {"Airport", -50, WIFI_AUTH_OWE}, {"Home", -60, WIFI_AUTH_WPA2_PSK},
    {"Lab", -61, WIFI_AUTH_WPA3_PSK}, {"Corp", -62, WIFI_AUTH_WPA2_ENTERPRISE},
};
static int wifi_mgr_get_cached_scan(wifi_scan_entry_t *out, int max) {
    int n = (int)(sizeof(g_scan) / sizeof(g_scan[0]));
    if (n > max) n = max;
    memcpy(out, g_scan, (size_t)n * sizeof(*out));
    return n;
}
static uint32_t link_pairing_session_generation(void) { return 7; }
static bool link_pairing_session_confirmed(void) { return true; }
static char *g_sent;
static bool ble_server_send_encrypted_json(const char *json, uint32_t g) {
    (void)g;
    g_sent = strdup(json);
    return true;
}

@RULE@
@FUNCTION@

int main(void) {
    if (!send_cached_scan_to_client() || !g_sent) return 1;
    puts(g_sent);
    free(g_sent);
    return 0;
}
'''


class TypedWifiKindTest(unittest.TestCase):
    def test_a_typed_network_is_saved_as_its_kind(self) -> None:
        compiler = shlex.split(os.environ.get("CC", "cc"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("C compiler unavailable")
        source = HARNESS.replace("@FUNCTION@", function_source(
            APP.read_text(), "void app_wifi_set_credentials(const char *ssid, const char *password, bool hidden) {"))
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "harness.c").write_text(source)
            binary = tmp / "harness"
            compiled = subprocess.run(
                [*compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "main"),
                 str(tmp / "harness.c"), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn("PASS typed wifi kind", ran.stdout)

    def test_the_scan_list_marks_secure_only_what_asks_for_a_password(self) -> None:
        compiler = shlex.split(os.environ.get("CC", "cc"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("C compiler unavailable")
        wifi = (ROOT / "main" / "wifi_mgr.c").read_text()
        rule = "\n".join(function_source(wifi, signature) for signature in (
            "static int auth_rank(uint8_t authmode) {", "bool wifi_mgr_authmode_asks_password(uint8_t authmode) {"))
        source = SCAN_HARNESS.replace("@RULE@", rule).replace(
            "@FUNCTION@", function_source(APP.read_text(), "static bool send_cached_scan_to_client(void) {"))
        cjson = cjson_dir()
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "scan.c").write_text(source)
            binary = tmp / "scan"
            compiled = subprocess.run(
                [*compiler, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-I", str(cjson),
                 str(tmp / "scan.c"), *cjson_source(cjson), "-lm", "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            secure = {n["ssid"]: n["secure"] for n in json.loads(ran.stdout)["networks"]}
            self.assertEqual(secure, {"Cafe": False, "Airport": False, "Home": True, "Lab": True, "Corp": True})


if __name__ == "__main__":
    unittest.main()
