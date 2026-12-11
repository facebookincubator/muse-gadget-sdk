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
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]


class LinkEventsHarnessTest(unittest.TestCase):
    def setUp(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmpdir = Path(tmp.name)
        self.binary = self.tmpdir / "link_events_harness"
        compiled = subprocess.run(
            [
                *cc, "-std=c11", "-D_GNU_SOURCE",
                "-DLINK_FAKE_CUSTOM_HEAP_CAPS=1", "-DLINK_FAKE_CUSTOM_TIMER=1",
                "-Wall", "-Wextra", "-Werror", "-g",
                *sanitizer_flags(),
                "-I", str(ROOT / "tests" / "link_fakes"),
                "-I", str(ROOT / "main"),
                "-I", str(ROOT / "components" / "noise_device_key_auth" / "include"),
                str(ROOT / "tests" / "link_events_harness.c"),
                str(ROOT / "main" / "link_events.c"),
                str(ROOT / "tests" / "link_fakes" / "cJSON.c"),
                "-o", str(self.binary),
            ],
            text=True, capture_output=True,
        )
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)

    def run_harness(self, *args: str) -> None:
        env = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
               "UBSAN_OPTIONS": "halt_on_error=1"}
        ran = subprocess.run([str(self.binary), *args], text=True, capture_output=True,
                             env=env)
        self.assertEqual(ran.returncode, 0, f"{args}: " + ran.stdout + ran.stderr)

    def test_connectivity_history_ring(self) -> None:
        self.run_harness()

    def test_history_survives_reboots(self) -> None:
        # Each run is one boot; the fake NVS lives in a file between them.
        nvs = str(self.tmpdir / "nvs.txt")
        for boot in ("boot1", "boot2", "boot3", "boot4"):
            self.run_harness(boot, nvs)

    def test_saved_history_limits(self) -> None:
        nvs = str(self.tmpdir / "nvs.txt")
        self.run_harness("limits", nvs)
        self.run_harness("limits_reload", nvs)

    def test_a_power_cut_at_each_write_keeps_the_order(self) -> None:
        # A save of three events over the oldest slots, cut after 0, 1, 2 or all 3 slot writes.
        for writes in range(4):
            with self.subTest(writes=writes):
                nvs = str(self.tmpdir / f"cut{writes}.txt")
                self.run_harness("cut", nvs, str(writes))
                self.run_harness("cut_reload", nvs, str(writes))

    def test_an_outage_between_ticks_restarts_the_day_online(self) -> None:
        self.run_harness("blip")

    def test_the_servers_text_stays_in_ram(self) -> None:
        self.run_harness("ram_only")

    def test_a_failed_erase_is_reported(self) -> None:
        self.run_harness("forget_failures")
        nvs = str(self.tmpdir / "nvs.txt")
        self.run_harness("boot1", nvs)
        self.run_harness("forget_no_psram", nvs)


if __name__ == "__main__":
    unittest.main()
