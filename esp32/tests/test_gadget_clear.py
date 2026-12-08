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

"""The sealed clear: erase, answer with the erase's result, restart once it's out.

Runs app.c's real gadget_clear_run, reset_setup_checked and
restart_after_setup_reset (gadget_clear_harness.c) against a fake erase,
device session, restart and clock; and again with app.c's own reset
(reset_setup_with_gate_held, forget_owner_links) over faked storage.
"""

from __future__ import annotations

import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_link_unpair_storage_contract import _function_body


ROOT = Path(__file__).resolve().parents[1]

FUNCTIONS = (
    "static void restart_after_setup_reset(",
    "static bool reset_setup_checked(",
    "static void gadget_clear_run(",
)
RESET_FUNCTIONS = (
    "static bool forget_owner_links(",
    "static bool reset_setup_with_gate_held(",
)


def _function(source: str, prefix: str) -> str:
    start = source.index(prefix)
    brace = source.index("{", start)
    return source[start:brace] + "{" + _function_body(source, prefix) + "}\n"


class GadgetClearTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        app = (ROOT / "main" / "app.c").read_text()
        defines = "\n".join(m.group(0) for m in re.finditer(
            r"^#define (?:CLEAR_ANSWER_WAIT_MS|SETUP_RESTART_DELAY_MS)\b.*$", app, re.MULTILINE))
        defines += "\n" + re.search(
            r"^typedef enum \{[^}]*\} setup_reset_scope_t;$", app, re.MULTILINE).group(0)
        cls._dir = tempfile.TemporaryDirectory()
        generated = Path(cls._dir.name)
        (generated / "app_clear_defines.inc").write_text(defines + "\n")
        (generated / "app_clear.inc").write_text(
            "".join(_function(app, prefix) for prefix in sorted(FUNCTIONS, key=app.index)))
        (generated / "app_reset.inc").write_text(
            "".join(_function(app, prefix) for prefix in sorted(RESET_FUNCTIONS, key=app.index)))
        cls.binary = generated / "gadget_clear"
        cls.real_reset = generated / "gadget_clear_real_reset"
        for binary, extra in ((cls.binary, []), (cls.real_reset, ["-DREAL_RESET=1"])):
            compiled = subprocess.run(
                [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", *extra, "-I", str(generated),
                 str(ROOT / "tests" / "gadget_clear_harness.c"), "-o", str(binary)],
                capture_output=True, text=True,
            )
            if compiled.returncode != 0:
                cls._dir.cleanup()
                raise AssertionError(compiled.stdout + compiled.stderr)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._dir.cleanup()

    def _run(self, case: str, binary: Path | None = None) -> None:
        ran = subprocess.run([str(binary or self.binary), case], capture_output=True, text=True, timeout=60)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertEqual(ran.stdout, f"{case} ok\n")

    def test_the_answer_is_the_erases_own_result_after_it(self) -> None:
        self._run("answer")

    def test_the_restart_comes_last_as_soon_as_the_answer_is_out(self) -> None:
        self._run("restart")

    def test_an_answer_that_never_goes_out_holds_the_restart_only_for_the_bound(self) -> None:
        self._run("bounded")

    def test_the_hand_set_tokens_erase_decides_the_answer(self) -> None:
        self._run("hand_set_token", self.real_reset)


if __name__ == "__main__":
    unittest.main()
