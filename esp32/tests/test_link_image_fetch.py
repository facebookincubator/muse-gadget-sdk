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
import shutil
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_child import run_child  # noqa: E402 (macOS's pipe deadlock on a driver's input: host_child.py)
from host_sanitizers import sanitizer_flags  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]


def _cc_command() -> list[str]:
    cmd = shlex.split(os.environ.get("CC", "cc"))
    if not cmd or shutil.which(cmd[0]) is None:
        raise unittest.SkipTest("C compiler not available")
    return cmd


def _sanitizer_flags(cc: list[str], tmp: Path) -> list[str]:
    probe = tmp / "asan_probe"
    flags = sanitizer_flags()
    proc = run_child(
        [
            *cc,
            "-x",
            "c",
            "-std=c11",
            *flags,
            "-o",
            str(probe),
            "-",
        ],
        input=b"int main(void) { return 0; }\n",
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if proc.returncode != 0:
        return []
    run = subprocess.run(
        [str(probe)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1:abort_on_error=1"},
    )
    return flags if run.returncode == 0 else []


def _pattern_init_flags(cc: list[str], tmp: Path) -> list[str]:
    # Uninitialised locals get a nonzero pattern, so an object the code
    # forgets to clear (the JPEG decoder's) never happens to read as zero.
    flags = ["-ftrivial-auto-var-init=pattern"]
    proc = run_child(
        [*cc, "-x", "c", "-std=c11", *flags, "-o", str(tmp / "pattern_probe"), "-"],
        input=b"int main(void) { return 0; }\n",
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    return flags if proc.returncode == 0 else []


class LinkImageFetchHarnessTest(unittest.TestCase):
    def run_harness(self, spiram: bool, daily_wake: bool = False, ble_session: bool = False) -> None:
        cc = _cc_command()
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            binary = tmp / "link_image_fetch_harness"
            wrapped_source = tmp / "image_fetch.c"
            wrapped_source.write_text(
                '#include "image_fetch_alloc.h"\n'
                f'#include "{ROOT / "main" / "image_fetch.c"}"\n'
            )
            sanitizer_flags = _sanitizer_flags(cc, tmp)
            # The device session over BLE: image_fetch.c names mg_ble.h's link action (the harness defines it).
            ble = []
            if ble_session:
                (tmp / "mg_ble.h").write_text("void mg_ble_link_action(const char *why);\n")
                ble = ["-DCONFIG_MUSE_GADGET_BLE_SESSION=1", "-I", str(tmp)]
            compile_cmd = [
                *cc,
                "-std=c11",
                "-D_GNU_SOURCE",
                "-Wall",
                "-Wextra",
                # The fake ESP_LOG macros drop their arguments.
                "-Wno-unused-parameter",
                "-Wno-unused-variable",
                "-g",
                "-O1",
                *sanitizer_flags,
                *_pattern_init_flags(cc, tmp),
                "-DLINK_FAKE_CUSTOM_TASKS",
                "-DLINK_FAKE_CUSTOM_HEAP_CAPS",
                f"-DCONFIG_SPIRAM={int(spiram)}",
                f"-DCONFIG_HOMEHUB_DAILY_WAKE={int(daily_wake)}",
                "-DCONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_IT8951=1",
                *ble,
                "-I",
                str(ROOT / "tests" / "image_fetch_fakes"),
                "-I",
                str(ROOT / "tests" / "link_fakes"),
                "-I",
                str(ROOT / "main"),
                str(ROOT / "tests" / "link_image_fetch_harness.c"),
                str(wrapped_source),
                "-o",
                str(binary),
            ]
            compile_proc = subprocess.run(
                compile_cmd,
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertEqual(
                compile_proc.returncode,
                0,
                msg=compile_proc.stdout + compile_proc.stderr,
            )

            env = os.environ.copy()
            if sanitizer_flags:
                env["ASAN_OPTIONS"] = "detect_leaks=1:abort_on_error=1"
                env["UBSAN_OPTIONS"] = "halt_on_error=1"
            run_proc = subprocess.run(
                [str(binary)],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                env=env,
            )
            self.assertEqual(
                run_proc.returncode,
                0,
                msg=run_proc.stdout + run_proc.stderr,
            )

    def test_downloads_and_memory_without_psram(self) -> None:
        self.run_harness(False)

    def test_downloads_and_memory_with_psram(self) -> None:
        self.run_harness(True)

    def test_daily_wake_counts_only_a_whole_shown_image(self) -> None:
        self.run_harness(True, daily_wake=True)

    def test_the_ble_device_session_reads_files_from_the_daemon(self) -> None:
        # The phone's relay passes on requests to the daemon only: GET /fs/raw/ there, the Gadget API elsewhere.
        self.run_harness(True, ble_session=True)


if __name__ == "__main__":
    unittest.main()
