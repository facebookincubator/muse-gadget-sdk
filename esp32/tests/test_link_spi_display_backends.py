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

"""Per-board choices in the status-screen backends and the session profile.

Runs the firmware's own preprocessor blocks with each board's options, so a
change for one board can't silently change another.
"""

from __future__ import annotations

import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
LED_C = ROOT / "main" / "led_status.c"
NOISE_CPP = ROOT / "main" / "noise_control.cpp"

ST7789_BACKENDS = (
    "CONFIG_HOMEHUB_LED_BACKEND_IDEASPARK_ST7789",
    "CONFIG_HOMEHUB_LED_BACKEND_WAVESHARE_C6_ST7789",
)
CYD = "CONFIG_HOMEHUB_LED_BACKEND_CYD_ILI9341"
STATUS_SCREENS = (*ST7789_BACKENDS, CYD, "CONFIG_HOMEHUB_LED_BACKEND_SENSECAP_ST7701")


def _cc() -> list[str]:
    return shlex.split(os.environ.get("CC", "cc"))


def _between(source: str, start: str, end: str) -> str:
    i = source.index(start)
    return source[i:source.index(end, i)]


def _preprocess(text: str, defines: dict[str, int]) -> str:
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "block.c"
        src.write_text(text)
        args = [f"-D{k}={v}" for k, v in defines.items()]
        return subprocess.run([*_cc(), "-E", "-P", *args, str(src)],
                              check=True, capture_output=True, text=True).stdout


def _run_c(text: str, defines: dict[str, int]) -> str:
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "probe.c"
        exe = Path(tmp) / "probe"
        src.write_text(text)
        (Path(tmp) / "sdkconfig.h").write_text("")
        args = [f"-D{k}={v}" for k, v in defines.items()]
        includes = [f"-I{tmp}", f"-I{ROOT / 'avatar'}", f"-I{ROOT / 'main'}"]
        subprocess.run([*_cc(), "-std=c11", *includes, *args, str(src), "-o", str(exe)],
                       check=True, capture_output=True, text=True)
        return subprocess.run([str(exe)], check=True, capture_output=True,
                              text=True).stdout


class TitleGeometryTest(unittest.TestCase):
    def _geometry(self, backend: str) -> dict[str, int]:
        source = LED_C.read_text()
        block = _between(source, 'static const char *TAG = "link.led";',
                         "static SemaphoreHandle_t s_mutex")
        probe = (
            "#include <stdio.h>\n"
            '#include "happy_anim.h"\n#include "pixel_font.h"\n'
            + block +
            "\nint main(void) {\n"
            '    printf("%d %d %d %d %d\\n", LCD_TITLE_Y, LCD_TITLE_MAX_SCALE,\n'
            "           LCD_ANIM_SCALE, LCD_BAR_ROWS, LCD_DOT_Y + LCD_DOT_SIZE);\n"
            "    return 0;\n}\n"
        )
        y, title, anim, bars, dot_end = map(int, _run_c(
            probe, {backend: 1, "CONFIG_HOMEHUB_DISPLAY": 1}).split())
        return {"y": y, "title": title, "anim": anim, "bars": bars, "dot_end": dot_end}

    def test_title_clears_the_top_bar_and_the_dot_on_every_status_screen(self) -> None:
        # Neither the title nor the connected dot repaints the other.
        for backend in STATUS_SCREENS:
            with self.subTest(backend=backend):
                g = self._geometry(backend)
                self.assertGreaterEqual(g["y"], g["bars"])
                self.assertGreaterEqual(g["y"], g["dot_end"])


class SmallControlSessionTest(unittest.TestCase):
    def _small(self, defines: dict[str, int]) -> int:
        source = NOISE_CPP.read_text()
        start = source.index("#define SMALL_CONTROL_SESSION 1")
        start = source.rindex("#if", 0, start)
        end = source.index("#endif", start) + len("#endif")
        out = _preprocess(source[start:end] + "\nsmall=SMALL_CONTROL_SESSION\n", defines)
        return int(out.split("small=")[1].split()[0])

    def test_muse_boards_without_psram_or_tunnel_keep_the_small_profile(self) -> None:
        # Cardputer ADV, AI Passport and the Waveshare C6 AMOLED boards.
        self.assertEqual(self._small({"CONFIG_MUSE_ENABLED": 1}), 1)

    def test_cyd_takes_the_small_profile(self) -> None:
        self.assertEqual(self._small({CYD: 1}), 1)

    def test_other_boards_keep_the_usual_profile(self) -> None:
        cases = {
            "ideaspark / C6 no PSRAM": {"CONFIG_HOMEHUB_LED_BACKEND_IDEASPARK_ST7789": 1},
            "Waveshare C6 LCD": {"CONFIG_HOMEHUB_LED_BACKEND_WAVESHARE_C6_ST7789": 1},
            "Muse with PSRAM": {"CONFIG_MUSE_ENABLED": 1, "CONFIG_SPIRAM": 1},
            "Muse with tunnel": {"CONFIG_MUSE_ENABLED": 1, "CONFIG_HOMEHUB_TUNNEL": 1},
            "default": {},
        }
        for name, defines in cases.items():
            with self.subTest(board=name):
                self.assertEqual(self._small(defines), 0)


if __name__ == "__main__":
    unittest.main()
