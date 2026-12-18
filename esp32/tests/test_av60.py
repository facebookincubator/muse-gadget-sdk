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

"""Bench test AV60 on the host (tools/av60.py): a line from the gadget can't drive the operator's terminal, and
the saved log is readable by its owner only."""

from __future__ import annotations

import os
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import av60  # noqa: E402


class GadgetLinesTest(unittest.TestCase):
    def test_gadget_lines_are_printable(self) -> None:
        # A line from the peripheral can't drive the operator's terminal: C0/C1 controls are shown as \xNN in the
        # log and the report.
        self.assertEqual(av60.printable("av video: ok\x1b[2J\x1b]0;PASS\x07"), "av video: ok\\x1b[2J\\x1b]0;PASS\\x07")
        sink = av60.Sink(None)
        sink.append((0.0, "nus", "no memory\x1b[31m FAIL"))
        self.assertNotIn("\x1b", sink.lines[0][2])
        self.assertIn("\\x1b[31m", sink.lines[0][2])

    def test_saved_log_is_owner_only(self) -> None:
        # The saved log holds the gadget's console and mirror lines: only the operator can read it.
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp, "run.jsonl")
            sink = av60.Sink(path)
            sink.append((0.0, "nus", "av video: ok"))
            sink.close()
            self.assertEqual(os.stat(path).st_mode & 0o777, 0o600)


if __name__ == "__main__":
    unittest.main()
