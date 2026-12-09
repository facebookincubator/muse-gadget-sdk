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

"""The log tee (components/log_tee): the log mirrors' one hook. Many tasks logging at once each get every line to
every sink that wants it, whole, once and in order; a line logged from inside the logger or from an interrupt never
deadlocks or tears the line being handed out, and is counted when no sink could take it; a line from before a
reset is turned away by its sink; while the cable mirror has the console, every sink still gets every line."""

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

import tsan_run  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
SOURCES = [ROOT / "tests" / "log_tee_harness.c", ROOT / "components" / "log_tee" / "log_tee.c"]
INCLUDES = ["-I", str(ROOT / "tests" / "link_fakes"), "-I", str(ROOT / "components" / "log_tee" / "include")]


class LogTeeTest(unittest.TestCase):
    def build(self, tmp: str, kinds: str = "") -> Path:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        exe = Path(tmp) / "log_tee"
        built = subprocess.run(
            [*cc, "-std=c11", "-D_GNU_SOURCE", "-DLINK_FAKE_CUSTOM_CURRENT_TASK=1", "-pthread", "-Wall", "-Wextra", "-Werror", "-g", "-O1",
             *sanitizer_flags(kinds=kinds), *INCLUDES, *map(str, SOURCES), "-o", str(exe)],
            capture_output=True, text=True)
        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
        return exe

    def test_concurrent_and_nested_logging(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            exe = self.build(tmp)
            ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300,
                                 env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"})
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn("log tee: 8 tasks x 3000 lines, missed 2", ran.stdout)

    def test_no_data_races(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            exe = self.build(tmp, "thread")
            ran = tsan_run.run(self, [str(exe)], timeout=600)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertNotIn("WARNING: ThreadSanitizer", ran.stderr)


if __name__ == "__main__":
    unittest.main()
