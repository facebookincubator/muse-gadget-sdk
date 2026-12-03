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

"""The Waveshare ESP32-S3-Touch-LCD-3.5, in both builds: the full UI
(sdkconfig.muse-waveshare-s3-lcd-35) takes the compact layout its landscape
panel needs, and Link's status screen (sdkconfig.waveshare-s3-lcd-35) powers
the panel as the full UI does."""
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'
BOARD = MUSE / 'boards/board_waveshare_s3_lcd_35.c'


def function(source, name):
    match = re.search(r'\b' + name + r'\([^)]*\)\s*\{', source)
    start, pos, depth = match.start(), match.end(), 1
    while depth:
        depth += (source[pos] == '{') - (source[pos] == '}')
        pos += 1
    return source[start:pos]


class Board(unittest.TestCase):
    def setUp(self):
        self.source = BOARD.read_text()

    def test_landscape_layout_fits(self):
        # muse_ui_start()'s own layout choice, compiled: at 480x320 the full
        # layout (laid out for 466 px) would put the status line and state
        # above the screen, so this panel takes the compact one. Taller and
        # wider panels keep theirs.
        cc = shlex.split(os.environ.get('CC', 'cc'))
        if not cc or not shutil.which(cc[0]):
            self.skipTest('C compiler unavailable')
        w = int(re.search(r'#define LCD_H_RES (\d+)', self.source).group(1))
        h = int(re.search(r'#define LCD_V_RES (\d+)', self.source).group(1))
        start = function((MUSE / 'muse_ui.c').read_text(), 'muse_ui_start')
        choice = re.search(r'    bool short_landscape = [^;]+;\n    s_small = [^;]+;\n', start).group(0)
        code = ('#include <stdbool.h>\n#include <stdio.h>\n#include <stdlib.h>\n'
                'int main(int argc, char **argv) {\n    (void)argc;\n'
                '    int s_w = atoi(argv[1]), s_h = atoi(argv[2]);\n    bool s_small;\n'
                + choice + '    printf("%d", s_small);\n    return 0;\n}\n')
        with tempfile.TemporaryDirectory() as tmp:
            src, exe = Path(tmp) / 't.c', Path(tmp) / 't'
            src.write_text(code)
            subprocess.run(cc + ['-std=c11', '-Wall', '-Werror', str(src), '-o', str(exe)], check=True)
            small = lambda sw, sh: subprocess.run([str(exe), str(sw), str(sh)], capture_output=True,
                                                  text=True, check=True).stdout == '1'
            self.assertTrue(small(w, h))
            self.assertTrue(small(320, 240))      # BOX-3
            self.assertFalse(small(320, 480))     # JC3248W535, portrait
            self.assertFalse(small(800, 480))     # LCD-7
            self.assertFalse(small(466, 466))


class StatusScreen(unittest.TestCase):
    def test_powers_the_panel_like_the_full_ui(self):
        # The panel's rails are off until the AXP2101 is set up; the status
        # build doesn't run the board file's init(), so it does the same.
        led = (ROOT / 'main/led_status.c').read_text()
        pair = r'\{(0x[0-9a-f]+), ([^}]+)\}'
        status = re.findall(pair, led[led.index('s_pmic_seq[][2] = {'):led.index('};', led.index('s_pmic_seq[][2] = {'))])
        board = BOARD.read_text()
        start = board.index('seq[][2] = {')
        ui = [(r, re.sub(r'\s*/\*.*', '', v).strip().rstrip(',')) for r, v in re.findall(pair, board[start:board.index('};', start)])]
        self.assertEqual([(r, v.strip()) for r, v in status], ui)


if __name__ == '__main__':
    unittest.main()
