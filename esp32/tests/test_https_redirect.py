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

"""A redirect's Location resolved as RFC 3986 says (main/https_redirect.c), the
one resolver Wi-Fi OTA and display.draw_url follow redirects with."""

from __future__ import annotations

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]


class HttpsRedirectTest(unittest.TestCase):
    def test_resolves_as_rfc_3986_and_follows_https_only(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler unavailable")
        with tempfile.TemporaryDirectory() as name:
            binary = Path(name) / "https-redirect"
            compiled = subprocess.run(
                [*cc, "-std=c11", "-D_GNU_SOURCE", "-Wall", "-Wextra", "-Werror", "-g",
                 *sanitizer_flags("-fno-sanitize-recover=all"),
                 "-I", str(ROOT / "tests/link_fakes"), "-I", str(ROOT / "main"),
                 str(ROOT / "tests/https_redirect_harness.c"), str(ROOT / "main/https_redirect.c"),
                 "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn("https_redirect harness passed", ran.stdout)


if __name__ == "__main__":
    unittest.main()
