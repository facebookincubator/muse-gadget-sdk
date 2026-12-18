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

from __future__ import annotations

import os
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]


class Ghash32Test(unittest.TestCase):
    def test_tables_match_spec_vectors_and_reference(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "ghash32"
            built = subprocess.run(
                [*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-O2",
                 "-Wall", "-Wextra", "-Werror",
                 *sanitizer_flags(),
                 "-I", str(ROOT / "main"),
                 str(ROOT / "tests" / "ghash32_harness.c"),
                 str(ROOT / "main" / "ghash32.c"),
                 "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn("ok", ran.stdout)

    def _fast_gcm_harness(self, *defines: str) -> str:
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "fast_gcm"
            built = subprocess.run(
                [*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-O1",
                 "-Wall", "-Wextra", "-Werror",
                 *sanitizer_flags(),
                 *[f"-D{d}" for d in defines],
                 "-I", str(ROOT / "tests" / "fast_gcm_fakes"), "-I", str(ROOT / "main"),
                 str(ROOT / "tests" / "fast_gcm_harness.c"), str(ROOT / "main" / "ghash32.c"),
                 "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            return ran.stdout

    def test_fast_gcm_never_falls_back_after_writing_output(self) -> None:
        # Also: the self-test passes against a reference GCM, and the key
        # cache holds no AES key.
        self.assertIn("fast_gcm ok", self._fast_gcm_harness())

    def test_fast_gcm_self_test_failure_turns_it_off(self) -> None:
        self.assertIn("fast_gcm self-test failure ok", self._fast_gcm_harness("TEST_SELFTEST_FAIL"))


if __name__ == "__main__":
    unittest.main()
