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

"""A planned restart waits, bounded, for a device token refresh under way (main/app.c token_rotation_drain()).

The token service takes a refresh token as its request arrives and takes it once more, never twice: a restart
(an update, a setup, the console) that cuts a refresh before its answer is stored leaves the device one token behind.
muse_restart() runs app.c's drain before anything else; it waits while a refresh is on the network or storing its
pair, at most TOKEN_ROTATION_RESTART_WAIT_MS, and the restart goes on either way. The drain runs here against a
fake clock, as compiled from app.c.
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

ROOT = Path(__file__).resolve().parents[1]
APP = (ROOT / "main" / "app.c").read_text()
RESTART = (ROOT / "components" / "muse_restart" / "muse_restart.c").read_text()


def function(source: str, prefix: str) -> str:
    start = source.index(prefix)
    depth, i = 0, source.index("{", start)
    while True:
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[start:i + 1]
        i += 1


HARNESS = r"""
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define ESP_LOGI(tag, fmt, ...) ((void)(tag), printf("I " fmt "\n", ##__VA_ARGS__))
#define ESP_LOGW(tag, fmt, ...) ((void)(tag), printf("W " fmt "\n", ##__VA_ARGS__))
#define pdMS_TO_TICKS(ms) (ms)
static const char *TAG = "app";
static int64_t s_now = 1000000;
static int64_t esp_timer_get_time(void) { return s_now; }
static atomic_bool s_token_rotation_in_flight;
static int64_t s_ends_at = -1;   /* when the refresh under way ends (esp_timer time); -1: never */
static void vTaskDelay(int ticks) {
    s_now += (int64_t)ticks * 1000;
    if (s_ends_at >= 0 && s_now >= s_ends_at) atomic_store(&s_token_rotation_in_flight, false);
}
@DEFINE@
@DRAIN@
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    int64_t start = s_now;
    if (!strcmp(argv[1], "idle")) {
        atomic_store(&s_token_rotation_in_flight, false);
    } else if (!strcmp(argv[1], "ends")) {
        atomic_store(&s_token_rotation_in_flight, true);
        s_ends_at = s_now + 300 * 1000;   /* its answer is stored 300 ms into the restart's wait */
    } else {
        atomic_store(&s_token_rotation_in_flight, true);   /* hung: it never ends */
    }
    token_rotation_drain();
    printf("waited=%lld in_flight=%d\n", (long long)((s_now - start) / 1000),
           (int)atomic_load(&s_token_rotation_in_flight));
    return 0;
}
"""


class TokenRotationRestartDrain(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        define = re.search(r"^#define TOKEN_ROTATION_RESTART_WAIT_MS .*$", APP, re.M)
        assert define, "app.c's TOKEN_ROTATION_RESTART_WAIT_MS"
        cls.tmp = tempfile.TemporaryDirectory()
        src = Path(cls.tmp.name) / "drain.c"
        src.write_text(HARNESS.replace("@DEFINE@", define.group(0))
                       .replace("@DRAIN@", function(APP, "static void token_rotation_drain(")))
        cls.exe = str(Path(cls.tmp.name) / "drain")
        built = subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", *sanitizer_flags(), str(src),
                                "-o", cls.exe], capture_output=True, text=True)
        assert built.returncode == 0, built.stdout + built.stderr

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_drain(self, scenario: str) -> list[str]:
        out = subprocess.run([self.exe, scenario], check=True, capture_output=True, text=True).stdout
        return out.strip().splitlines()

    def test_no_refresh_under_way_waits_for_nothing(self):
        self.assertEqual(self.run_drain("idle"), ["waited=0 in_flight=0"])

    def test_a_refresh_under_way_is_waited_for_until_its_pair_is_stored(self):
        out = self.run_drain("ends")
        self.assertEqual(out[-1], "waited=300 in_flight=0")
        self.assertFalse([line for line in out if line.startswith("W ")], out)

    def test_a_refresh_that_never_ends_holds_the_restart_only_to_the_bound(self):
        out = self.run_drain("hung")
        self.assertEqual(out[-1], "waited=8000 in_flight=1")
        self.assertIn("W restarting with the device token refresh still under way", out)


class TokenRotationRestartWiring(unittest.TestCase):
    def test_a_planned_restart_drains_before_its_pre_steps(self):
        body = function(RESTART, "void muse_restart(muse_restart_why_t why)")
        self.assertLess(body.index("run_drain();"), body.index("run_pre();"))
        # A restart out of a failure doesn't wait on the network.
        self.assertNotIn("run_drain", function(RESTART, "static void restart_failure("))

    def test_the_app_registers_its_drain_at_boot(self):
        run = function(APP, "void app_run(void)")
        self.assertIn("muse_restart_set_drain(token_rotation_drain);", run)
        self.assertLess(run.index("config_store_init();"), run.index("muse_restart_set_drain(token_rotation_drain);"))

    def test_the_refresh_counts_as_under_way_until_its_pair_is_stored(self):
        body = function(APP, "static bool ensure_access_token_ready_with_gate_held(")
        start = body.index("atomic_store(&s_token_rotation_in_flight, true);")
        call = body.index("vm_api_refresh_device_token(", start)
        store = body.index("store_refreshed_pair_unlocked(", call)
        cleared = [m.start() for m in re.finditer(r"atomic_store\(&s_token_rotation_in_flight, false\);", body)]
        self.assertTrue(cleared and min(cleared) > store, "cleared before the pair is stored")
        # Every way out after the refresh clears it first.
        end = body.index("\ndone:")
        for exit_ in re.finditer(r"goto done;", body[call:end]):
            self.assertTrue(any(call < c < call + exit_.start() for c in cleared),
                            f"a path leaves the refresh marked under way: {body[call + exit_.start() - 120:call + exit_.start()]}")


if __name__ == "__main__":
    unittest.main()
