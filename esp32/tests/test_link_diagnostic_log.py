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
import re
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class LinkDiagnosticLogHarnessTest(unittest.TestCase):
    def test_normal_log_capture_harness(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        with tempfile.TemporaryDirectory() as tmpdir:
            binary = Path(tmpdir) / "link_diagnostic_log_harness"
            command = [
                *cc,
                "-std=c11",
                "-D_GNU_SOURCE",
                "-DLINK_FAKE_CUSTOM_HEAP_CAPS=1",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-g",
                "-O1",
                "-I",
                str(ROOT / "tests" / "link_fakes"),
                "-I",
                str(ROOT / "main"),
                str(ROOT / "tests" / "link_diagnostic_log_harness.c"),
                str(ROOT / "main" / "diagnostic_log.c"),
                "-o",
                str(binary),
            ]
            compiled = subprocess.run(
                command,
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertEqual(
                compiled.returncode, 0, msg=compiled.stdout + compiled.stderr
            )
            ran = subprocess.run(
                [str(binary)],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertEqual(ran.returncode, 0, msg=ran.stdout + ran.stderr)

    def test_hook_takes_little_stack(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        with tempfile.TemporaryDirectory() as tmpdir:
            compiled = subprocess.run(
                [
                    *cc,
                    "-std=c11",
                    "-D_GNU_SOURCE",
                    "-DLINK_FAKE_CUSTOM_HEAP_CAPS=1",
                    "-Werror",
                    "-Wframe-larger-than=384",
                    "-O2",
                    "-I",
                    str(ROOT / "tests" / "link_fakes"),
                    "-I",
                    str(ROOT / "main"),
                    "-c",
                    str(ROOT / "main" / "diagnostic_log.c"),
                    "-o",
                    str(Path(tmpdir) / "diagnostic_log.o"),
                ],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertEqual(
                compiled.returncode, 0, msg=compiled.stdout + compiled.stderr
            )

    def test_all_link_log_tags_are_namespaced(self) -> None:
        tag_pattern = re.compile(
            r"static const char \*(?:TAG|HEARTBEAT_TAG) = \"([^\"]+)\";"
        )
        macro_pattern = re.compile(r'#define\s+TAG\s+"([^"]+)"')
        literal_pattern = re.compile(r"ESP_LOG[A-Z]\(\"([^\"]+)\"")
        tags = []
        for path in (ROOT / "main").glob("*"):
            if path.suffix in {".c", ".cpp"}:
                source = path.read_text()
                tags.extend(tag_pattern.findall(source))
                tags.extend(macro_pattern.findall(source))
                tags.extend(literal_pattern.findall(source))
        self.assertTrue(tags)
        self.assertTrue(
            all(tag.startswith("link.") for tag in tags),
            msg=f"unnamespaced log tags: {tags}",
        )

    def test_secret_bearing_http_content_is_not_logged(self) -> None:
        ota = (ROOT / "main" / "ota.c").read_text()
        control = (ROOT / "main" / "noise_control.cpp").read_text()
        for forbidden in (
            "response header: %s: %s",
            "response body prefix",
            "final_url=%s",
            'request: %s %s',
            "format_url_for_log",
        ):
            self.assertNotIn(forbidden, ota)
        self.assertNotIn("upgrade rejected: '%.*s'", control)
        # Any %.*s in this file would be printing bytes off the wire.
        self.assertNotIn("%.*s", control)


if __name__ == "__main__":
    unittest.main()
