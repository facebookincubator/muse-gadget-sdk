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

"""A device's own lowest brightness (CONFIG_MUSE_BRIGHTNESS_FLOOR, muse_settings_brightness_min()) in the controls:
the phone setup and console command (components/muse/muse_ble.c's run_command) and the button menu
(components/muse/muse_menu.c) go down to the floor; with the floor at 10, as in every build without the option,
they behave as before."""

from __future__ import annotations

import os
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_muse_ble_wifi_join import FAKES, block  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"
FAKE_PARSE = "static bool parse_int(const char *v, int lo, int hi, int *out) { (void)v; (void)lo; (void)hi; (void)out; return false; }\n"
FAKE_SET = ("static void muse_settings_set_brightness(int v) { (void)v; }\n"
            "static int muse_settings_brightness_min(void) { return 10; }\n")


def build(tmp: Path, name: str, code: str, *extra: str) -> Path:
    src, exe = tmp / f"{name}.c", tmp / name
    src.write_text(code)
    cc = shlex.split(os.environ.get("CC", "cc"))
    subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                    "-include", str(ROOT / "tests" / "host_compat.h"),   # strlcpy before glibc 2.38
                    "-I", str(MUSE), str(src), *extra, "-o", str(exe)], check=True)
    return exe


class BrightnessFloorControls(unittest.TestCase):
    def test_the_setup_command_takes_brightness_down_to_the_floor(self) -> None:
        ble = (MUSE / "muse_ble.c").read_text()
        self.assertIn(FAKE_PARSE, FAKES)
        self.assertIn(FAKE_SET, FAKES)
        at = ble.index("static bool parse_int(")
        fakes = FAKES.replace(FAKE_PARSE, ble[at:ble.index("\n}\n", at) + 3]).replace(FAKE_SET, r"""
static int s_floor, s_bright = -1;
static int muse_settings_brightness_min(void) { return s_floor; }
static void muse_settings_set_brightness(int v) { s_bright = v; }
""")
        driver = r"""
/* argv[1]: the floor; each later argument is one line. Prints each result, then the brightness set last. */
int main(int argc, char **argv)
{
    s_floor = atoi(argv[1]);
    for (int i = 2; i < argc; i++) {
        char line[128];
        snprintf(line, sizeof(line), "%s", argv[i]);
        run_command(line, MUSE_LINE_WIRELESS);
        printf("%s\n", s_last);
    }
    printf("brightness %d\n", s_bright);
    return 0;
}
"""
        code = fakes + block(ble, "static bool s_token_parts;", "\n/* Lines run one at a time") + driver
        with tempfile.TemporaryDirectory(prefix="muse-bright-cmd-") as tmp:
            exe = build(Path(tmp), "cmd", code, str(MUSE / "muse_ble_gate.c"))

            def run(floor: int, line: str) -> list[str]:
                return subprocess.run([str(exe), str(floor), line], capture_output=True, text=True,
                                      check=True).stdout.splitlines()

            self.assertEqual(run(1, "brightness=1"), ["brightness: ok", "brightness 1"])
            self.assertEqual(run(1, "brightness=0")[-1], "brightness -1")
            self.assertEqual(run(10, "brightness=10"), ["brightness: ok", "brightness 10"])
            self.assertEqual(run(10, "brightness=9")[-1], "brightness -1")
            self.assertEqual(run(10, "brightness=100")[-1], "brightness 100")

    def test_the_menu_steps_start_at_the_floor(self) -> None:
        menu = (MUSE / "muse_menu.c").read_text()
        steps = block(menu, "static const int BRIGHT_STEPS[]", "\n") + "\n"
        count = block(menu, "#define COUNT(a)", "\n") + "\n"
        at = menu.index("static int value_step(")
        value_step = menu[at:menu.index("\n}\n", at) + 3]
        at = menu.index("static int bright_step(")
        bright_step = menu[at:menu.index("\n}\n", at) + 3]
        code = r"""
#include <stdio.h>
#include <stdlib.h>
static int s_floor;
static int muse_settings_brightness_min(void) { return s_floor; }
""" + steps + count + value_step + bright_step + r"""
/* argv[1]: the floor. Prints the steps up from it until they wrap, then down from 100 until they wrap. */
int main(int argc, char **argv)
{
    (void)argc;
    s_floor = atoi(argv[1]);
    int cur = s_floor;
    do {
        printf("%d ", cur);
        cur = bright_step(cur, 1);
    } while (cur != s_floor);
    printf("|");
    cur = 100;
    do {
        printf(" %d", cur);
        cur = bright_step(cur, -1);
    } while (cur != 100);
    printf("\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix="muse-bright-menu-") as tmp:
            exe = build(Path(tmp), "menu", code)

            def walk(floor: int) -> str:
                return subprocess.run([str(exe), str(floor)], capture_output=True, text=True,
                                      check=True).stdout.strip()

            self.assertEqual(walk(1), "1 10 25 50 75 100 | 100 75 50 25 10 1")
            self.assertEqual(walk(30), "30 50 75 100 | 100 75 50 30")
            self.assertEqual(walk(10), "10 25 50 75 100 | 100 75 50 25 10")


if __name__ == "__main__":
    unittest.main()
