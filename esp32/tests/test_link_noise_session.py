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
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
NOISE_C = ROOT / "main" / "noise_control.cpp"


class LinkNoiseSessionTest(unittest.TestCase):
    def compile_and_run_harness(
        self, compiler_env: str, default_compiler: str, standard: str, source: Path
    ) -> None:
        compiler = shlex.split(os.environ.get(compiler_env, default_compiler))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest(f"{default_compiler} compiler not available")
        with tempfile.TemporaryDirectory() as tmpdir:
            binary = Path(tmpdir) / source.stem
            compiled = subprocess.run(
                [
                    *compiler,
                    f"-std={standard}",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-I",
                    str(ROOT / "main"),
                    str(source),
                    "-o",
                    str(binary),
                ],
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

    def test_generation_helpers(self) -> None:
        self.compile_and_run_harness(
            "CC",
            "cc",
            "c11",
            ROOT / "tests" / "link_noise_session_harness.c",
        )

    def test_upgrade_request_and_classification(self) -> None:
        """Runs tests/link_noise_upgrade_harness.c.

        Covers what goes on the wire for an upgrade — the exact bearer in an
        Authorization header, vm_id escaped into the request target, CR/LF and
        a missing token refused — and how the response is classified, which is
        where an edge rejection of the bearer has to be told apart from a
        network failure so the session refreshes credentials and applies the
        authentication-failure backoff.
        """
        self.compile_and_run_harness(
            "CC",
            "cc",
            "c11",
            ROOT / "tests" / "link_noise_upgrade_harness.c",
        )

    def test_the_end_of_the_control_stream_ends_the_session(self) -> None:
        """When the VM closes the device's control stream (end_body on it),
        the device is no longer registered, and WebSocket pongs alone would
        keep the session up, unreachable. Runs control_stream_ended() from
        noise_control.cpp."""
        noise = NOISE_C.read_text()
        define = next(line for line in noise.splitlines()
                      if line.startswith("#define CTRL_STREAM_ID "))
        signature = "static bool control_stream_ended(const DecodedServiceFrame &frame) {"
        start = noise.index(signature)
        function = noise[start:noise.index("\n}\n", start) + 3]

        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or shutil.which(compiler[0]) is None:
            self.skipTest("c++ compiler not available")
        with tempfile.TemporaryDirectory() as tmpdir:
            (Path(tmpdir) / "control_stream_end.inc").write_text(define + "\n" + function)
            binary = Path(tmpdir) / "control_stream_end"
            compiled = subprocess.run(
                [*compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                 "-I", tmpdir, "-I", str(ROOT / "components" / "noise_core" / "include"),
                 str(ROOT / "tests" / "link_control_stream_end_harness.cpp"),
                 "-o", str(binary)],
                text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            self.assertEqual(compiled.returncode, 0, msg=compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], text=True,
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            self.assertEqual(ran.returncode, 0, msg=ran.stdout + ran.stderr)
            self.assertEqual(ran.stdout.strip(), "ok")


if __name__ == "__main__":
    unittest.main()
