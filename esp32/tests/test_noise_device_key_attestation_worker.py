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

"""The attestation worker's deadline on the host.

Builds components/noise_device_key_auth/noise_device_key_attestation_worker.cpp against
the thread-backed FreeRTOS fakes in tests/attestation_worker_fakes and runs
tests/noise_device_key_attestation_worker_harness.cpp, under ASan/UBSan and, where the
toolchain has it, ThreadSanitizer.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import host_crypto  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]
DEVICE_AUTH = ROOT / "components" / "noise_device_key_auth"
FAKES = ROOT / "tests" / "attestation_worker_fakes"
SOURCES = (
    DEVICE_AUTH / "noise_device_key_attestation_worker.cpp",
    ROOT / "tests" / "noise_device_key_attestation_worker_harness.cpp",
)


def _thread_sanitizer(cxx: list[str], tmp: Path) -> list[str]:
    flags = sanitizer_flags(kinds="thread")
    if not flags:
        return []
    probe = tmp / "tsan_probe"
    built = subprocess.run(
        [*cxx, "-std=c++17", *flags, "-o", str(probe), "-x", "c++", "-"],
        input="#include <thread>\nint main() { std::thread([] {}).join(); }\n",
        text=True, capture_output=True,
    )
    if built.returncode != 0:
        return []
    try:
        ran = subprocess.run([str(probe)], capture_output=True, timeout=30)
    except subprocess.TimeoutExpired:
        return []
    return flags if ran.returncode == 0 else []


class AttestationWorkerTest(unittest.TestCase):
    def _build_and_run(self, tmp: Path, name: str, sanitize: list[str]) -> None:
        cxx = host_crypto.cxx_command()
        binary = tmp / name
        built = subprocess.run(
            [*cxx, "-std=c++17", "-DNOISE_DEVICE_KEY_ATTESTATION=1", "-g", "-O1", "-fno-exceptions", "-fno-rtti", "-pthread",
             "-Wall", "-Wextra", "-Werror", *sanitize,
             "-I", str(FAKES), "-I", str(DEVICE_AUTH / "include"),
             *map(str, SOURCES), "-o", str(binary)],
            text=True, capture_output=True,
        )
        self.assertEqual(built.returncode, 0, msg=built.stdout + built.stderr)
        env = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
               "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1",
               "TSAN_OPTIONS": "halt_on_error=1"}
        ran = subprocess.run([str(binary)], text=True, capture_output=True, timeout=120,
                             env=env)
        self.assertEqual(ran.returncode, 0, msg=ran.stdout + ran.stderr)
        self.assertIn("all checks passed", ran.stdout)

    def test_deadline_cancel_and_abandoned_worker(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            self._build_and_run(tmp, "worker_asan",
                                host_crypto.sanitizer_flags(host_crypto.cxx_command(), tmp))

    def test_worker_handoff_is_race_free(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            tsan = _thread_sanitizer(host_crypto.cxx_command(), tmp)
            if not tsan:
                self.skipTest("no ThreadSanitizer in this toolchain")
            self._build_and_run(tmp, "worker_tsan", tsan)


if __name__ == "__main__":
    unittest.main()
