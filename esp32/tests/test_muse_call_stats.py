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

"""The call video's stats overlay: its taps never eat a call control's.

Five taps on the call video (each within ~400 ms of the last) show it: the
first tap still toggles the controls, taps 2-4 do nothing, the fifth hides the
controls; a tap on a control button is the button's. muse_call_stats.c runs here.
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
from host_child import run_child  # noqa: E402 (macOS's pipe deadlock on a driver's input: host_child.py)
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"

DRIVER = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "muse_call_stats.h"

/* One command a line:
 *   tap T B        a tap at T ms (B 1: on a control button): prints normal, swallow, show or hide */
int main(void)
{
    static char line[1024];
    muse_vstats_taps_t t = { 0 };
    while (fgets(line, sizeof(line), stdin)) {
        line[strcspn(line, "\n")] = 0;
        if (!strncmp(line, "tap ", 4)) {
            long long ms;
            int b;
            sscanf(line + 4, "%lld %d", &ms, &b);
            static const char *const R[] = { "normal", "swallow", "show", "hide" };
            printf("%s\n", R[muse_vstats_tap(&t, ms, b != 0)]);
        }
    }
    return 0;
}
"""


class CallStatsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        (d / "driver.c").write_text(DRIVER)
        cls.exe = d / "call_stats"
        proc = subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", *sanitizer_flags(),
                               "-I", str(MUSE), str(d / "driver.c"), str(MUSE / "muse_call_stats.c"), "-lm", "-o",
                               str(cls.exe)], text=True, capture_output=True)
        if proc.returncode:
            raise AssertionError(proc.stdout + proc.stderr)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmp.cleanup()

    def run_lines(self, lines: list[str]) -> list[str]:
        return run_child([str(self.exe)], input="\n".join(lines) + "\n", text=True, capture_output=True,
                         check=True).stdout.splitlines()

    def test_five_taps_show_it_the_first_still_toggles(self) -> None:
        self.assertEqual(self.run_lines(["tap 1000 0", "tap 1300 0", "tap 1600 0", "tap 1900 0", "tap 2200 0"]),
                         ["normal", "swallow", "swallow", "swallow", "show"])
        # Each within 400 ms of the last, not of the first: 5 taps over 1.6 s show it.
        self.assertEqual(self.run_lines(["tap 0 0", "tap 400 0", "tap 800 0", "tap 1200 0", "tap 1600 0"])[-1], "show")

    def test_a_button_tap_is_the_buttons_and_breaks_the_run(self) -> None:
        # Quick "+" presses on the shown controls keep stepping the volume: never swallowed.
        self.assertEqual(self.run_lines(["tap 0 0", "tap 200 1", "tap 400 1", "tap 600 0", "tap 800 0"]),
                         ["normal", "normal", "normal", "normal", "swallow"])


if __name__ == "__main__":
    unittest.main()
