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

"""The Seeed XIAO AMOLED's power off and wake, on a fake carrier: a key tap
turns it back on though it's let go before the board reads the keys (an SD
card doesn't), also when the board's read as it went to sleep failed, and
letting go of the BACK hold that powered it off doesn't wake it."""

from pathlib import Path
import os
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
BOARD = ROOT / "components/muse/boards/board_seeed_xiao_amoled.c"


def board_code(source):
    """The board's expander, sleep, init() and power_off(), in file order."""
    cuts = [("#define LCD_LEVEL_BOOT", "#if TP_CST9220"),
            ("/* PCA9535: port 0", "static esp_err_t tp_write("),
            ("/* The expander's INT, armed by wait_buttons()", "/* The module's init, less what"),
            ("static esp_err_t power_off(void)", "static const muse_board_t s_board")]
    parts = []
    for start, end in cuts:
        i = source.index(start)
        parts.append(source[i:source.index(end, i)])
    return "\n".join(parts)


class XiaoAmoledPowerTest(unittest.TestCase):
    def run_case(self, case):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or not shutil.which(cc[0]):
            self.skipTest("host C compiler is not installed")
        with tempfile.TemporaryDirectory() as temp:
            out = Path(temp)
            (out / "xiao_amoled_power.inc").write_text(board_code(BOARD.read_text()))
            binary = out / "xiao_amoled_power"
            compiled = subprocess.run(
                [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-Wno-unused-variable",
                 "-UNDEBUG", "-I", str(out), str(ROOT / "tests/xiao_amoled_power_harness.c"), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            result = subprocess.run([str(binary), case], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_a_key_tap_turns_it_back_on(self):
        self.run_case("key")

    def test_a_tap_turns_it_on_after_a_failed_read_at_power_off(self):
        self.run_case("failed-read")

    def test_letting_go_of_the_back_hold_keeps_it_off(self):
        self.run_case("back-hold")


if __name__ == "__main__":
    unittest.main()
