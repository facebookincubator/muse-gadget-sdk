#!/usr/bin/env python3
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
"""Links whose own GATT request went unanswered, in a row, are a dead BLE host (mg_link_answer.h).

A gadget's BLE host can wedge with its ATT path dead both ways while the controller's own procedures still run:
centrals connect and exchange MTU, but no service discovery is answered and our own read of the central's GAP name
never comes back. Three such links in a row restart the gadget, at most once per boot past 10 min up, doubled for
each link-stall restart in a row before it, up to 4 h."""

import os
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_child import run_child  # noqa: E402 (macOS's pipe deadlock: host_child.py)
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MG = ROOT / "components" / "muse_gadget_ble"


CORE = ROOT.parent / "xplat/mg_ble_core"
class LinkAnswerCore(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        exe = Path(cls.tmp.name) / "link_answer"
        cc = shlex.split(os.environ.get("CC", "cc"))
        r = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", *sanitizer_flags(), "-g",
                            f"-I{CORE / 'src'}", str(ROOT / "tests/mg_link_answer_harness.c"), str(CORE / "src/mg_link_answer.c"),
                            "-o", str(exe)], capture_output=True, text=True)
        if r.returncode:
            raise AssertionError(r.stdout + r.stderr)
        r = run_child([str(exe)], capture_output=True, text=True, timeout=60)
        cls.out, cls.err, cls.rc = r.stdout, r.stderr, r.returncode

    def test_harness(self):
        self.assertEqual(self.rc, 0, self.out + self.err)

    def test_the_wedge_trips_at_three(self):
        self.assertIn("PASS the wedge: three links in a row with our request unanswered, then a restart past 10 min up",
                      self.out)

    def test_no_evidence_leaves_the_run(self):
        self.assertIn("PASS no evidence: scanners, early leavers and a read that never started leave the run", self.out)

    def test_an_answer_starts_over(self):
        self.assertIn("PASS an answered link starts the run over", self.out)

    def test_one_ask_per_link(self):
        self.assertIn("PASS one ask per link, and a new link keeps the run", self.out)

    def test_backoff_across_restarts(self):
        self.assertIn("PASS the backoff doubles the floor per restart in a row, up to its cap; a power-on or a proven "
                      "answer resets it", self.out)


if __name__ == "__main__":
    unittest.main()
