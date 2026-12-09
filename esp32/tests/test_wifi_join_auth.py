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

"""Which access point a Wi-Fi join can land on when another shares the name.

Builds the real main/wifi_mgr.c against a fake radio
(tests/wifi_mgr_join_harness.c, tests/wifi_mgr_fakes/) and checks that a join
with a password never takes an open (or WEP) access point named like the
network, that the access point a join pins from the last scan is one of the
kind it can join, and that a scan says a network is open only when no access
point under its name asks for a password.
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


class WifiJoinAuthTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        cls.tmp = tempfile.TemporaryDirectory(prefix="wifi-join-auth-")
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.binary = Path(cls.tmp.name) / "harness"
        built = subprocess.run(
            # GNU C for strnlen, as the firmware; its callbacks' unused parameters are ESP-IDF's.
            [*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Dstrlcpy=fake_strlcpy",
             *sanitizer_flags(),
             # The fakes first: they stand in for ESP-IDF's headers of the same names.
             "-I", str(ROOT / "tests" / "wifi_mgr_fakes"),
             "-I", str(ROOT / "main"),
             "-I", str(ROOT / "components" / "network_proxy" / "include"),
             "-I", str(ROOT / "tests" / "link_fakes"),
             str(ROOT / "tests" / "wifi_mgr_join_harness.c"), str(ROOT / "main" / "wifi_mgr.c"),
             "-o", str(cls.binary)],
            capture_output=True, text=True)
        if built.returncode:
            raise AssertionError(built.stdout + built.stderr)

    def run_case(self, case: str) -> None:
        ran = subprocess.run([str(self.binary), case], capture_output=True, text=True)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertIn(f"PASS {case}", ran.stdout)

    def test_a_password_asks_for_wpa2_or_better(self) -> None:
        self.run_case("floor")

    def test_a_short_password_never_joins_an_open_lookalike(self) -> None:
        self.run_case("no_open_lookalike")

    def test_a_secured_join_pins_the_secured_access_point(self) -> None:
        self.run_case("pin_secured")

    def test_an_open_join_pins_the_open_access_point(self) -> None:
        self.run_case("pin_open")

    def test_the_joined_access_point_is_cached_for_its_kind(self) -> None:
        self.run_case("joined_ap_cached_by_kind")

    def test_a_refresh_scan_never_turns_a_secured_network_open(self) -> None:
        self.run_case("merge_keeps_secured")

    def test_open_only_when_no_access_point_asks_for_a_password(self) -> None:
        self.run_case("network_open")


if __name__ == "__main__":
    unittest.main()
