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

"""The Sticky Link status screen's SSD2677 refreshes, on a fake panel whose
BUSY starts a moment after a refresh does (or never does) and whose SPI bus
can fail."""

from pathlib import Path
import os
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def driver_code(source):
    """The driver's state and its SSD2677 refresh path, in file order."""
    cuts = [("static const char *TAG", "static esp_err_t epd_write("),
            ("static esp_err_t epd_write(", "static void epd_probe_clock_pulse("),
            ("static esp_err_t epd_wait_idle(", "static void ssd1677_transpose_rows("),
            ("static esp_err_t ssd1677_reset(void) {", "static esp_err_t ssd1677_init("),
            ("// \u2500\u2500 SSD2677 paths", "static esp_err_t ssd1677_update(")]
    parts = []
    for start, end in cuts:
        i = source.index(start)
        parts.append(source[i:source.index(end, i)])
    return "\n".join(parts)


class LinkStickySsd2677Test(unittest.TestCase):
    def test_refreshes_wait_for_the_waveform_and_report_lost_frames(self):
        with tempfile.TemporaryDirectory() as temp:
            out = Path(temp)
            source = (ROOT / "main/epd_ssd1677.c").read_text()
            (out / "epd_ssd2677.inc").write_text(driver_code(source))
            cc = shlex.split(os.environ.get("CC", "cc"))
            binary = out / "ssd2677"
            compiled = subprocess.run(
                [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-UNDEBUG",
                 "-I", str(out), str(ROOT / "tests/link_sticky_ssd2677_harness.c"), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
