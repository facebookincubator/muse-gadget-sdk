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

"""The default avatar's renderer asked for a canvas past its screen-to-cell map (MUSE_PIXEL_MAX_PX): it draws the
map's size and repeats its last row and column, reading nothing outside the map (address sanitizer)."""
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

HARNESS = r'''
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "muse_pixel.h"
#define BIG (MUSE_PIXEL_MAX_PX + MUSE_PIXEL_MAX_PX / 4)
int main(void) {
    static uint16_t big[BIG * BIG], fit[MUSE_PIXEL_MAX_PX * MUSE_PIXEL_MAX_PX];
    const int max = MUSE_PIXEL_MAX_PX;
    for (int mode = 0; mode < MUSE_MODE_COUNT; mode++) {
        for (int i = 0; i < 30; i++) {
            muse_pose_t p = {.t = 1 + i * .04f, .mode_t = i * .04f, .mode = (muse_mode_t)mode, .level = .6f};
            muse_pixel_render(&p);
        }
        muse_pixel_set_size(max);
        muse_pixel_scale(fit, max, 0, max - 1, 0, max - 1);
        muse_pixel_set_size(BIG);
        muse_pixel_scale(big, BIG, 0, BIG - 1, 0, BIG - 1);
        /* In strips and from past the map's edge, as a display asks for it. */
        for (int y = 0; y < BIG; y += 16) {
            uint16_t strip[16 * BIG];
            int y1 = y + 15 < BIG ? y + 15 : BIG - 1;
            muse_pixel_scale(strip, BIG, 0, BIG - 1, y, y1);
            assert(!memcmp(strip, &big[y * BIG], (size_t)(y1 - y + 1) * BIG * sizeof(uint16_t)));
            uint16_t tail[16 * (BIG - MUSE_PIXEL_MAX_PX)];
            muse_pixel_scale(tail, BIG - max, max, BIG - 1, y, y1);
            for (int r = 0; r <= y1 - y; r++)
                assert(!memcmp(&tail[r * (BIG - max)], &big[(y + r) * BIG + max], (BIG - max) * sizeof(uint16_t)));
        }
        for (int y = 0; y < BIG; y++) {
            int fy = y < max ? y : max - 1;
            for (int x = 0; x < BIG; x++) {
                int fx = x < max ? x : max - 1;
                assert(big[y * BIG + x] == fit[fy * max + fx]);
            }
        }
    }
    return 0;
}
'''


class MusePixelCanvas(unittest.TestCase):
    def test_a_canvas_past_the_map_repeats_its_edge_and_reads_only_the_map(self):
        with tempfile.TemporaryDirectory() as directory:
            p = Path(directory)
            (p / 'test.c').write_text(HARNESS)
            cmd = shlex.split(os.environ.get('CC', 'cc')) + [
                '-O1', '-g', '-Wall', '-Wextra', '-Werror', *sanitizer_flags('-fno-sanitize-recover=all'),
                '-I', str(ROOT / 'components/muse'), str(p / 'test.c'), str(ROOT / 'avatar/muse_pixel.c'),
                '-lm', '-o', str(p / 'test')]
            build = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            result = subprocess.run([str(p / 'test')], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr[-3000:])


if __name__ == '__main__':
    unittest.main()
