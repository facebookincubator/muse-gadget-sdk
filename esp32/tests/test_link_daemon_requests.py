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

"""Daemon requests (noise_ctrl_req_*) in Link-only builds: the option is on by
default and independent of the Muse UI, Muse boards still get it, and the
production request code runs with CONFIG_MUSE_ENABLED off over a real Noise
session."""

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
CONTROL = ROOT / "main/noise_control.cpp"


class DaemonRequests(unittest.TestCase):

    def test_requests_run_with_muse_disabled(self):
        source = CONTROL.read_text()
        start = source.index("#if CONFIG_HOMEHUB_DAEMON_REQUESTS\n", source.index("// ---- Extra daemon requests"))
        end = source.index("#endif  // CONFIG_HOMEHUB_DAEMON_REQUESTS", start) + len("#endif  // CONFIG_HOMEHUB_DAEMON_REQUESTS")
        api_start = source.index('#if CONFIG_HOMEHUB_DAEMON_REQUESTS\nextern "C" int64_t noise_ctrl_req_open(')
        api_end = source.index("#endif  // CONFIG_HOMEHUB_DAEMON_REQUESTS", api_start) + len("#endif  // CONFIG_HOMEHUB_DAEMON_REQUESTS")
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            (out / "daemon_requests.inc").write_text(source[start:end] + "\n")
            (out / "daemon_requests_api.inc").write_text(source[api_start:api_end] + "\n")
            core = ROOT / "components/noise_core"
            sources = [core / "src" / (name + ".cpp") for name in (
                "ClientSession", "InitiatorHandshake", "ServiceCodec", "Status", "Transport",
                "TransportFrameCodec")]
            binary = out / "requests"
            env = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                   "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}
            built = subprocess.run(
                [*shlex.split(os.environ.get("CXX", "c++")), "-std=c++17", "-Wall", "-Wextra", "-Werror", "-g",
                 *sanitizer_flags(), "-DCONFIG_SPIRAM=1",
                 "-I", str(ROOT / "main"), "-I", str(ROOT / "tests"), "-I", tmp, "-I", str(core / "include"),
                 str(ROOT / "tests/link_daemon_requests_harness.cpp"), *map(str, sources), "-o", str(binary)],
                capture_output=True, text=True, env=env)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True, env=env)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertEqual(ran.stdout.strip(), "ok")


if __name__ == "__main__":
    unittest.main()
