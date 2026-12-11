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

"""HOST_SANITIZERS reaches every host harness: each takes its sanitizer flags
from host_sanitizers.py, so a sanitizer flag written anywhere else in the
harness trees fails here. (The simulator has its own MUSE_SIM_SANITIZERS option,
the xplat codecs' tests (xplat/tests/run_tests.py) their own --sanitize, and
tools/muse/avatar.py checks renderers on the user's computer: none of them
hardcode sanitizers into a host test.)"""

import os
import subprocess
import sys
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

HERE = Path(__file__).resolve()
REPO = HERE.parents[2]
HARNESS_TREES = ("esp32/tests", "esp32/components", "xplat", ":(exclude)xplat/tests", "zephyr")
# Vendored whole (haptics/VENDORED.md): the core's own suite reads HOST_SANITIZERS itself, so a copy runs alone.
VENDORED = {"esp32/components/muse_gadget_ble/haptics/tests/test_mg_haptics.py"}
FLAG = b"-f" b"sanitize"   # spelled apart so this file passes its own check


class HostSanitizersTest(unittest.TestCase):
    def test_no_harness_hardcodes_a_sanitizer(self) -> None:
        listed = subprocess.run(["git", "-C", str(REPO), "ls-files", "-z", "--", *HARNESS_TREES],
                                capture_output=True)
        if listed.returncode:
            self.skipTest("not a git checkout: " + listed.stderr.decode(errors="replace").strip())
        files = [f for f in listed.stdout.decode().split("\0") if f]
        self.assertIn("esp32/tests/host_sanitizers.py", files)
        for tree in HARNESS_TREES:
            if not tree.startswith(":"):
                self.assertTrue(any(f.startswith(tree + "/") for f in files), f"{tree}: nothing to scan")
        found = []
        for name in files:
            path = REPO / name
            if name == "esp32/tests/host_sanitizers.py" or name in VENDORED or not path.is_file():
                continue
            for number, line in enumerate(path.read_bytes().splitlines(), 1):
                if FLAG in line:
                    found.append(f"{name}:{number}: {line.decode(errors='replace').strip()}")
        self.assertEqual(found, [], "take the flags from host_sanitizers.sanitizer_flags() (or run host_sanitizers.py "
                                    "from a shell or CMake harness) so HOST_SANITIZERS reaches them")

    def test_empty_turns_them_off_for_every_kind_of_harness(self) -> None:
        env = {**os.environ, "HOST_SANITIZERS": ""}
        printed = subprocess.run([sys.executable, str(HERE.with_name("host_sanitizers.py")),
                                  "-fno-sanitize-recover=all"], env=env, capture_output=True, text=True, check=True)
        self.assertEqual(printed.stdout.strip(), "")   # what a shell or CMake harness reads
        with mock.patch.dict(os.environ, {"HOST_SANITIZERS": ""}):
            self.assertEqual(sanitizer_flags("-fno-sanitize-recover=all"), [])
            self.assertEqual(sanitizer_flags(kinds="thread"), [])   # a race test's own choice too


if __name__ == "__main__":
    unittest.main()
