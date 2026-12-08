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

"""tools/stuck_watch.py, which CI runs the host tests under: a failing module fails the run."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

WATCH = Path(__file__).resolve().parents[1] / "tools" / "stuck_watch.py"

PASSING = "import unittest\nclass T(unittest.TestCase):\n    def test(self): pass\n"


class StuckWatch(unittest.TestCase):
    def test_a_failed_module_fails_the_run(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            mods = Path(tmp, "mods")
            mods.mkdir()
            (mods / "test_a.py").write_text(PASSING)
            (mods / "test_b.py").write_text(PASSING.replace("pass", "self.fail()"))
            # A failed setUpClass: Python 3.12's unittest exits 5 ("no tests ran") though it printed FAILED; a failure.
            (mods / "test_d.py").write_text("import unittest\nclass T(unittest.TestCase):\n    @classmethod\n"
                                            "    def setUpClass(cls): raise RuntimeError('broken')\n"
                                            "    def test(self): pass\n")
            env = dict(os.environ, STUCK_WATCH_DIR=str(Path(tmp, "state")))
            env.pop("STUCK_WATCH_NOTIFY", None)
            r = subprocess.run([sys.executable, str(WATCH), "--", sys.executable, "-m", "unittest", "discover", "-s",
                                str(mods), "-p", "test_*.py", "-v"], env=env, capture_output=True, text=True,
                               timeout=180)
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn("stuck_watch: 3 modules, 2 failed, 0 STUCK (failed: test_b test_d)", r.stdout)


if __name__ == "__main__":
    unittest.main()
