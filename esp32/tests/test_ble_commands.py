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
from host_cjson import cjson_dir, cjson_source, require_cjson  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]
JSON = cjson_dir()


class BleCommandsTest(unittest.TestCase):
    def test_commands_against_a_fake_client(self) -> None:
        require_cjson(JSON)
        cc = shlex.split(os.environ.get("CC", "cc"))
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "ble_commands"
            cjson = Path(tmp) / "cjson.o"
            built = subprocess.run(
                [*cc, "-std=c11", "-w", "-DCJSON_NESTING_LIMIT=16", "-c",
                 *cjson_source(JSON), "-o", str(cjson)],
                capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            built = subprocess.run(
                [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                 *sanitizer_flags(),
                 "-D_DEFAULT_SOURCE", "-DCJSON_NESTING_LIMIT=16",
                 "-I", str(ROOT.parent / "xplat" / "ble_commands" / "include"), "-I", str(JSON),
                 str(ROOT / "tests" / "ble_commands_harness.c"),
                 str(ROOT.parent / "xplat" / "ble_commands" / "src" / "ble_commands.c"),
                 str(cjson), "-lm", "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn("ok", ran.stdout)


if __name__ == "__main__":
    unittest.main()
