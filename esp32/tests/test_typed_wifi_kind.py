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
networks and the last scan: a password is a secured network (WPA3 where it was
saved so or the scan list shows it so); none is an open network, or an OWE one
where it was saved so or the scan list shows it so; none for a network saved as
secured keeps its saved password, never saving it open. The person's change ends a
Wi-Fi trial (wifi_known.h), so a revert never undoes it. A setup's network is
saved not hidden where the cached scan shows it, else with its visibility not
known (remember_joined_wifi()).

The scan list the phone gets (app.c's send_cached_scan_to_client, with
wifi_mgr.c's own rule) marks a network secure when it asks for a password:
not an open one, nor an OWE one, which the app would otherwise ask a password
for that the join never uses.
"""

from __future__ import annotations

import json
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
static bool g_heard_wpa3;                /* the scan list shows it speaking WPA3 alone */
static wifi_known_auth_t g_was = WIFI_KNOWN_AUTH_UNKNOWN;   /* the kind it's saved as, if it is */
static bool g_lookup_fails;   /* the saved networks can't be read to tell */
static wifi_known_auth_t g_saved = (wifi_known_auth_t)-1;
static char g_saved_pass[65];
/* As wifi_mgr.c answers for a join with a password or without one: with one,
 * WPA3 alone where that's all that asks for one; without, OWE where any access
 * point speaks it, else open; where nothing heard takes such a join, the
 * other kind's answer. */
static wifi_known_auth_t wifi_mgr_heard_network_auth(const char *ssid, bool with_password) {
    (void)ssid;
    if (with_password && g_heard_wpa3) return WIFI_KNOWN_AUTH_SAE;
    if (g_heard_owe) return WIFI_KNOWN_AUTH_OWE;
    if (g_heard_open) return WIFI_KNOWN_AUTH_OPEN;
    return g_heard_wpa3 ? WIFI_KNOWN_AUTH_SAE : WIFI_KNOWN_AUTH_UNKNOWN;
}
static bool g_unknown_saved;   /* saved, with a kind this build can't name */
static bool g_load_fails;      /* the list's read fails after the lookup found it (wifi_known_load: none) */
static bool wifi_known_lookup(const char *ssid, bool *found, wifi_known_auth_t *auth) {
    (void)ssid;
    *found = g_was != WIFI_KNOWN_AUTH_UNKNOWN || g_unknown_saved;
    *auth = g_unknown_saved ? WIFI_KNOWN_AUTH_UNKNOWN : g_was;
    return !g_lookup_fails;
}
static int g_saved_hidden;
static bool wifi_known_remember(const char *ssid, const char *pass, wifi_known_auth_t auth, int hidden) {
    (void)ssid;
    g_saved = auth;
    g_saved_hidden = hidden;
    snprintf(g_saved_pass, sizeof(g_saved_pass), "%s", pass);
    return true;
}
static void wifi_known_forget_all(void) {}
/* The saved list, as wifi_known.h has it: "net" with its password, when it's saved. */
#define WIFI_KNOWN_PASS_MAX 64
typedef struct { char ssid[33]; char password[WIFI_KNOWN_PASS_MAX + 1]; wifi_known_auth_t auth; } wifi_known_net_t;
typedef struct { int count; wifi_known_net_t nets[8]; } wifi_known_list_t;
static const char *g_was_pass = "saved-secret";
static bool g_partial;   /* its password's read fails: wifi_known_load() keeps the entry, password empty */
static __attribute__((unused)) int wifi_known_load(wifi_known_list_t *list) {
    memset(list, 0, sizeof(*list));
    if ((g_was == WIFI_KNOWN_AUTH_UNKNOWN && !g_unknown_saved) || g_lookup_fails || g_load_fails) return 0;
    snprintf(list->nets[0].ssid, sizeof(list->nets[0].ssid), "net");
    snprintf(list->nets[0].password, sizeof(list->nets[0].password), "%s", g_partial ? "" : g_was_pass);
    list->nets[0].auth = g_unknown_saved ? WIFI_KNOWN_AUTH_UNKNOWN : g_was;
    list->count = 1;
    return 1;
}
static void wifi_known_wipe(wifi_known_list_t *list) { memset(list, 0, sizeof(*list)); }
/* As wifi_known.c's: the list read whole, or none (part of it unread). */
static __attribute__((unused)) wifi_known_list_t *wifi_known_snapshot(void) {
    if (g_lookup_fails || g_load_fails || g_partial) return NULL;
    wifi_known_list_t *list = malloc(sizeof(*list));
    if (list) (void)wifi_known_load(list);
    return list;
}
static __attribute__((unused)) void wifi_known_drop(wifi_known_list_t *list) {
    if (list) { wifi_known_wipe(list); free(list); }
}
static void mbedtls_platform_zeroize(void *p, size_t n) { memset(p, 0, n); }
static int g_trial_ends;   /* a person's change ends a Wi-Fi trial */
static bool wifi_known_trial_end(void) { g_trial_ends++; return true; }
static void ui_set_wifi(const char *ssid) { (void)ssid; }
static bool g_cached;   /* the cached scan shows the network by name */
static __attribute__((unused)) bool wifi_mgr_cached_scan_has(const char *ssid) { (void)ssid; return g_cached; }
static bool g_broadcasts;   /* the access point joined broadcasts its name */
static bool wifi_mgr_joined_ap_broadcasts(void) { return g_broadcasts; }

@HIDDEN_UNKNOWN@
@FUNCTION@
@REMEMBER@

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
    // A network saved as secured, picked again with no password (an open access
    // point under its name, which the Settings list shows as saved, or typed
    // without one): its saved password and kind stay, never saved open.
    g_was = WIFI_KNOWN_AUTH_PSK;
    EXPECT(typed("", true, false) == WIFI_KNOWN_AUTH_PSK && !strcmp(g_saved_pass, "saved-secret"),
           "saved WPA2, an open one picked: stays WPA2 with its password");
    g_was = WIFI_KNOWN_AUTH_SAE;
    EXPECT(typed(NULL, false, false) == WIFI_KNOWN_AUTH_SAE && !strcmp(g_saved_pass, "saved-secret"),
           "saved WPA3, typed with none: stays WPA3 with its password");
    g_was = WIFI_KNOWN_AUTH_PSK;   /* only a WPA3 access point heard under its name: still WPA2 */
    g_heard_wpa3 = true;
    EXPECT(typed("", false, false) == WIFI_KNOWN_AUTH_PSK && !strcmp(g_saved_pass, "saved-secret"),
           "saved WPA2, WPA3 heard: stays WPA2");
    g_heard_wpa3 = false;
    g_was_pass = "";   /* its password can't be read: nothing saved over it */
    EXPECT(typed("", true, false) == (wifi_known_auth_t)-1, "saved secured, password unread: not saved open");
    g_was_pass = "saved-secret";
    /* Saved with a kind this build can't name, with a password: the password stays (a secured network by it), never
     * saved open; one with no password saves as before (open). */
    g_unknown_saved = true;
    EXPECT(typed("", true, false) == WIFI_KNOWN_AUTH_PSK && !strcmp(g_saved_pass, "saved-secret"),
           "saved with an unnamed kind and a password: kept, not open");
    g_load_fails = true;   /* the list's read fails: nothing saved over it */
    EXPECT(typed("", true, false) == (wifi_known_auth_t)-1, "saved with an unnamed kind, list unread: not open");
    g_load_fails = false;
    g_partial = true;   /* its own password's read fails (the rest reads): nothing saved over it either */
    EXPECT(typed("", true, false) == (wifi_known_auth_t)-1, "saved with an unnamed kind, password unread: not open");
    g_partial = false;
    g_was_pass = "";
    EXPECT(typed("", true, false) == WIFI_KNOWN_AUTH_OPEN && !g_saved_pass[0], "saved with an unnamed kind, no password");
    g_was_pass = "saved-secret";
    g_unknown_saved = false;
    // A network saved as OWE stays OWE, whatever open access point the scan
    // list shows by its name.
    g_was = WIFI_KNOWN_AUTH_OWE;
    EXPECT(typed("", true, false) == WIFI_KNOWN_AUTH_OWE, "saved OWE, listed open: OWE");
    g_was = WIFI_KNOWN_AUTH_UNKNOWN;
    // Listed as speaking WPA3 alone: WPA3.
    g_heard_wpa3 = true;
    EXPECT(typed("secret", false, false) == WIFI_KNOWN_AUTH_SAE, "listed WPA3 alone: WPA3");
    // WPA3 alone and OWE under one name: each answer for its own join.
    EXPECT(typed("", false, true) == WIFI_KNOWN_AUTH_OWE, "WPA3 and OWE, no password: OWE");
    EXPECT(typed("secret", false, true) == WIFI_KNOWN_AUTH_SAE, "WPA3 and OWE, a password: WPA3");
    g_heard_wpa3 = false;
    EXPECT(typed(NULL, false, true) == WIFI_KNOWN_AUTH_OWE && !g_saved_pass[0], "no password at all");
    // The person's change ends a Wi-Fi trial, so a revert never undoes it.
    g_trial_ends = 0;
    typed("secret", false, false);
    EXPECT(g_trial_ends == 1, "a typed network ends the trial");
    // Its visibility: hidden as the person says; a saved network keeps what's
    // known of it (a re-entry never makes a hidden or unknown one visible); a
    // new one's is unknown until its join's own access point broadcasts the
    // name, even where the scan list shows the name (a lookalike's).
    g_cached = true;
    g_was = WIFI_KNOWN_AUTH_PSK;
    typed("secret", false, false);
    EXPECT(g_saved_hidden == -1, "saved, said not hidden: kept as it was");
    g_was = WIFI_KNOWN_AUTH_UNKNOWN;
    typed("secret", false, false);
    EXPECT(g_saved_hidden == WIFI_KNOWN_HIDDEN_UNKNOWN, "new, listed: unknown");
    g_cached = false;
    typed("secret", false, false);
    EXPECT(g_saved_hidden == WIFI_KNOWN_HIDDEN_UNKNOWN, "new, not listed: unknown");
    app_wifi_set_credentials("net", "secret", true);
    EXPECT(g_saved_hidden == 1, "said hidden: hidden");
    // Saved networks that can't be read can't say what it's saved as:
    // nothing saved over it.
    g_lookup_fails = true;
    EXPECT(typed("", true, false) == (wifi_known_auth_t)-1, "unreadable: not saved");
    g_lookup_fails = false;
    // A setup's network: not hidden where the access point joined broadcasts
    // its name; else whether it's hidden isn't known (asked for by name until
    // a scan shows it), never saved hidden on one miss, nor visible because
    // another access point shows the name.
    g_broadcasts = true;
    EXPECT(remember_joined_wifi("net", "secret", WIFI_KNOWN_AUTH_PSK) && g_saved_hidden == 0, "broadcasts: not hidden");
    g_broadcasts = false;
    g_cached = true;
    EXPECT(remember_joined_wifi("net", "secret", WIFI_KNOWN_AUTH_PSK) && g_saved_hidden == WIFI_KNOWN_HIDDEN_UNKNOWN,
           "doesn't (a lookalike listed): unknown, not hidden");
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
        app = APP.read_text()
        hidden_unknown = re.search(r"^#define WIFI_KNOWN_HIDDEN_UNKNOWN .*$",
                                   (ROOT / "main" / "wifi_known.h").read_text(), re.M)
        self.assertIsNotNone(hidden_unknown, "wifi_known.h's WIFI_KNOWN_HIDDEN_UNKNOWN")
        source = HARNESS.replace("@FUNCTION@", function_source(
            app, "void app_wifi_set_credentials(const char *ssid, const char *password, bool hidden) {")).replace(
            "@REMEMBER@", function_source(app, "static bool remember_joined_wifi(")).replace(
            "@HIDDEN_UNKNOWN@", hidden_unknown.group(0))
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
