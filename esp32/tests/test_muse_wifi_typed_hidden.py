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

"""Whether a network chosen in Muse's Settings is hidden (muse_glue.c's
op_wifi_set()): picked from a scan, it isn't; typed, a saved network stays as
it was, and a new one is not taken to be hidden (whether it is isn't known,
which Link saves as such: app_wifi_set_credentials()), so its name isn't sent
out by name wherever the device goes on a guess."""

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
from host_sanitizers import sanitizer_flags  # noqa: E402
from test_setup_ota_round import ROOT, function_source  # noqa: E402

GLUE = ROOT / "main" / "muse_glue.c"

HARNESS = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define portENTER_CRITICAL(l) ((void)(l))
#define portEXIT_CRITICAL(l) ((void)(l))
#define MUSE_SSID_MAX 32
#define MUSE_PASS_MAX 64
#define MUSE_WIFI_SAVED_MAX 4
#define SCAN_MAX 8
#define KEEP_SAVE 1
typedef struct { int type; } network_proxy_config_t;
typedef struct { char ssid[MUSE_SSID_MAX + 1]; int8_t rssi; bool secure; } muse_wifi_ap_t;
typedef struct {
    char ssid[MUSE_SSID_MAX + 1];
    bool hidden;
    bool forgotten;
    network_proxy_config_t proxy;
} saved_net_t;
static int s_lock;
static char s_ssid[MUSE_SSID_MAX + 1], s_pass[MUSE_PASS_MAX + 1], s_fail[40];
static uint32_t s_creds_gen;
static volatile bool s_editing, s_chosen, s_away;
static unsigned s_edit_setup_gen;
static saved_net_t s_saved[MUSE_WIFI_SAVED_MAX];
static int s_saved_count;
static muse_wifi_ap_t s_aps[SCAN_MAX];
static int s_ap_count;
static unsigned app_setup_generation(void) { return 1; }
static void network_proxy_wipe(void *p, size_t n) { memset(p, 0, n); }
static void keeper_kick(int what) { (void)what; }
static size_t strlcpy(char *d, const char *s, size_t n) {
    size_t len = strlen(s);
    if (n) { size_t c = len < n - 1 ? len : n - 1; memcpy(d, s, c); d[c] = '\0'; }
    return len;
}

@SEEN@
@SET@

#define EXPECT(cond, what) do { if (!(cond)) { fprintf(stderr, "FAILED: %s\n", what); exit(1); } } while (0)

int main(void) {
    // Picked from the scan: not hidden.
    strcpy(s_aps[0].ssid, "Cafe");
    s_ap_count = 1;
    op_wifi_set("Cafe", "");
    EXPECT(!strcmp(s_saved[0].ssid, "Cafe") && !s_saved[0].hidden, "picked: not hidden");
    // Typed, new, in no scan: not taken to be hidden.
    op_wifi_set("Typed", "pw");
    EXPECT(!strcmp(s_saved[0].ssid, "Typed") && !s_saved[0].hidden, "typed, new: not taken to be hidden");
    // Typed again, saved hidden: stays hidden; saved not hidden: stays so.
    s_saved[0].hidden = true;
    op_wifi_set("Typed", "pw");
    EXPECT(!strcmp(s_saved[0].ssid, "Typed") && s_saved[0].hidden, "saved hidden: stays hidden");
    op_wifi_set("Cafe", "");
    EXPECT(!strcmp(s_saved[0].ssid, "Cafe") && !s_saved[0].hidden, "saved, in the scan: not hidden");
    puts("PASS typed hidden");
    return 0;
}
'''


class MuseWifiTypedHiddenTest(unittest.TestCase):
    def test_a_typed_network_is_hidden_only_when_known(self) -> None:
        compiler = shlex.split(os.environ.get("CC", "cc"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("C compiler unavailable")
        glue = GLUE.read_text()
        source = HARNESS.replace("@SEEN@", function_source(glue, "static bool seen_in_scan_locked(")).replace(
            "@SET@", function_source(glue, "static void op_wifi_set(const char *ssid, const char *pass) {"))
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "harness.c").write_text(source)
            binary = tmp / "harness"
            compiled = subprocess.run(
                [*compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", *sanitizer_flags(),
                 str(tmp / "harness.c"), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn("PASS typed hidden", ran.stdout)


if __name__ == "__main__":
    unittest.main()
