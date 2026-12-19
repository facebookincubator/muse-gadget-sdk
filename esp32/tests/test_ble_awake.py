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

"""The BLE controller held out of modem sleep while Wi-Fi scans or joins.

Builds main/ble_awake.c against a fake controller (tests/ble_awake_harness.c,
tests/ble_awake_fakes/) as an S3 board has it, with modem sleep, and checks
that holds nest, that a hold wakes a sleeping controller at once, that one
taken while the controller is off applies when it comes up, and that two tasks
holding at once never let it sleep. A build whose controller doesn't sleep
gets the header's empty inlines (tests/test_wifi_join_auth.py builds wifi_mgr
with holds counted).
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
from host_sanitizers import sanitizer_flags  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]


class BleAwakeTest(unittest.TestCase):
    def test_holds_keep_the_controller_awake(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "ble_awake"
            built = subprocess.run(
                [*cc, "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-pthread",
                 *sanitizer_flags(),
                 # The fakes first: they stand in for ESP-IDF's headers of the same names.
                 "-I", str(ROOT / "tests" / "ble_awake_fakes"),
                 "-I", str(ROOT / "main"),
                 str(ROOT / "tests" / "ble_awake_harness.c"),
                 str(ROOT / "main" / "ble_awake.c"),
                 "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn("ok", ran.stdout)

    def test_a_controller_that_doesnt_sleep_has_nothing_to_hold(self) -> None:
        # Without CONFIG_BT_CTRL_MODEM_SLEEP_MODE_1 (the C5 and every board
        # whose controller doesn't sleep) the calls are empty inlines and
        # ble_awake.c compiles to nothing: no controller call at all.
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "sdkconfig.h").write_text("#pragma once\n")
            source = Path(tmp) / "use.c"
            source.write_text(
                '#include "ble_awake.h"\n'
                "int main(void) { ble_awake_hold(); ble_awake_controller_up(); ble_awake_release(); return 0; }\n")
            binary = Path(tmp) / "use"
            built = subprocess.run(
                [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", tmp, "-I", str(ROOT / "main"),
                 str(source), str(ROOT / "main" / "ble_awake.c"), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            self.assertEqual(subprocess.run([str(binary)]).returncode, 0)


if __name__ == "__main__":
    unittest.main()
