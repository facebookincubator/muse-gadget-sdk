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

from pathlib import Path
import os
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class LinkEpaperStatusTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        out = Path(cls.temp.name)
        source = (ROOT / "main/epaper_status.c").read_text()
        start = source.index("// ---- Pixels (host-tested)")
        (out / "epaper_pixels.inc").write_text(source[start:source.index("// ---- Panel", start)])
        it8951 = (ROOT / "main/epd_it8951.c").read_text()
        pack = it8951[it8951.index("static void pack_gray16_row("):
                      it8951.index("static esp_err_t load_gray16(")]
        (out / "it8951_pack.inc").write_text(pack)
        dither = source[source.index("static void epd_dither("):
                        source.index("// ---- Status screen")]
        (out / "epaper_status_dither.inc").write_text(dither)
        cc = shlex.split(os.environ.get("CC", "cc"))
        cmd = [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(out),
               str(ROOT / "tests/link_epaper_status_harness.c"), "-o", str(out / "epaper.exe")]
        compiled = subprocess.run(cmd, capture_output=True, text=True)
        if compiled.returncode:
            raise AssertionError(compiled.stdout + compiled.stderr)
        cls.out = out

    def test_pixels(self):
        result = subprocess.run([str(self.out / "epaper.exe")], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_sticky_portrait_mapping(self):
        source = (ROOT / "main/epd_ssd1677.c").read_text()
        start = source.index("static void ssd1677_transpose_rows(")
        end = source.index("static void ssd1677_gray4_plane_rows(", start)
        harness = (self.out / "sticky_mapping.c")
        harness.write_text("#include <assert.h>\n#include <stdint.h>\n#include <stddef.h>\n"
                           "#include <string.h>\n" + source[start:end] + """
int main(void) {
    uint8_t src[16], dst[16];
    memset(src, 0xFF, sizeof(src));
    src[0] &= 0x7F;
    src[9] &= 0xEF;
    src[15] &= 0xFE;
    ssd1677_transpose_rows(dst, src, 0, 4, 8, 16);
    ssd1677_transpose_rows(dst + 8, src, 4, 4, 8, 16);
    assert(dst[0] == 0x7F && dst[1] == 0xFF);
    assert(dst[6] == 0xFF && dst[7] == 0xBF);
    assert(dst[14] == 0xFF && dst[15] == 0xFE);
    static uint8_t full_src[480 * 800 / 8], full_dst[480 * 800 / 8];
    memset(full_src, 0xFF, sizeof(full_src));
    full_src[0] &= 0x7F;
    full_src[799 * 60 + 59] &= 0xFE;
    full_src[200 * 60 + 2] &= 0xEF;
    for (int row = 0; row < 480; row += 40) {
        ssd1677_transpose_rows(full_dst + row * 100, full_src, row, 40, 480, 800);
    }
    assert(full_dst[0] == 0x7F);
    assert(full_dst[479 * 100 + 99] == 0xFE);
    assert(full_dst[19 * 100 + 25] == 0x7F);
    return 0;
}
""")
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "sticky_mapping"
        compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                   str(harness), "-o", str(binary)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_sticky_gray4_planes(self):
        source = (ROOT / "main/epd_ssd1677.c").read_text()
        start = source.index("static void ssd1677_gray4_plane_rows(")
        end = source.index("static esp_err_t epd_frame(", start)
        harness = self.out / "sticky_gray4.c"
        harness.write_text("#include <assert.h>\n#include <stdint.h>\n#include <stddef.h>\n"
                           "#include <string.h>\n" + source[start:end] + """
int main(void) {
    uint8_t src[16] = {0xD8};
    uint8_t high[8], low[8];
    ssd1677_gray4_plane_rows(high, src, 0, 8, 8, 8, 1);
    ssd1677_gray4_plane_rows(low, src, 0, 8, 8, 8, 0);
    assert(high[0] == 0x7F && low[0] == 0x7F);
    assert(high[1] == 0xFF && low[1] == 0x7F);
    assert(high[2] == 0x7F && low[2] == 0xFF);
    assert(high[3] == 0xFF && low[3] == 0xFF);
    memset(src, 0, sizeof(src));
    ssd1677_gray4_plane_rows(high, src, 0, 8, 8, 8, 1);
    ssd1677_gray4_plane_rows(low, src, 0, 8, 8, 8, 0);
    for (int i = 0; i < 8; i++) assert(high[i] == 0xFF && low[i] == 0xFF);
    memset(src, 0xFF, sizeof(src));
    ssd1677_gray4_plane_rows(high, src, 0, 8, 8, 8, 1);
    ssd1677_gray4_plane_rows(low, src, 0, 8, 8, 8, 0);
    for (int i = 0; i < 8; i++) assert(high[i] == 0 && low[i] == 0);
    return 0;
}
""")
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "sticky_gray4"
        compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                   str(harness), "-o", str(binary)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_sticky_touch_maps_screen_edges(self):
        board = (ROOT / "components/muse/boards/board_reterminal_sticky.c").read_text()
        start = board.index("static uint16_t sticky_touch_y(")
        end = board.index("static bool touch_read(", start)
        harness = self.out / "sticky_touch_y.c"
        harness.write_text("#include <assert.h>\n#include <stdint.h>\n#define SCREEN_H 800\n"
                           + board[start:end] + """
int main(void) {
    assert(sticky_touch_y(0) == 799);
    assert(sticky_touch_y(12) == 787);
    assert(sticky_touch_y(399) == 400);
    assert(sticky_touch_y(766) == 33);
    assert(sticky_touch_y(799) == 0);
    assert(sticky_touch_y(800) == 0);
    return 0;
}
""")
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "sticky_touch_y"
        compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                   str(harness), "-o", str(binary)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_muse_images_dither_to_four_grays(self):
        ui = (ROOT / "components/muse/muse_ui.c").read_text()
        start = ui.index("static void dither_gray4_565(")
        end = ui.index("void muse_ui_image_done(", start)
        harness = self.out / "muse_dither_gray4.c"
        harness.write_text("#include <assert.h>\n#include <stdint.h>\n#include <stddef.h>\n"
                           "#include <string.h>\n" + ui[start:end] + """
#define W 64
#define H 32
static int level(uint16_t p) {
    for (int i = 0; i < 4; i++) {
        static const uint16_t g[4] = {0x0000, 0x52AA, 0xAD55, 0xFFFF};
        if (p == g[i]) return i;
    }
    return -1;
}
int main(void) {
    static uint16_t px[W * H];
    int16_t err[2 * (W + 2)];
    /* The four grays come through exactly. */
    const uint16_t exact[4] = {0x0000, 0x52AA, 0xAD55, 0xFFFF};
    for (int i = 0; i < 4; i++) {
        for (int k = 0; k < W * H; k++) px[k] = exact[i];
        dither_gray4_565(px, W, H, err);
        for (int k = 0; k < W * H; k++) assert(px[k] == exact[i]);
    }
    /* Mid gray (128) between two of them: a mix of 85 and 170 averaging 128. */
    for (int k = 0; k < W * H; k++) px[k] = 0x8410;
    dither_gray4_565(px, W, H, err);
    long sum = 0;
    int seen[4] = {0};
    for (int k = 0; k < W * H; k++) {
        int l = level(px[k]);
        assert(l >= 0);
        seen[l]++;
        sum += l * 85;
    }
    assert(seen[1] > 0 && seen[2] > 0 && seen[0] == 0 && seen[3] == 0);
    long avg = sum / (W * H);
    assert(avg >= 120 && avg <= 136);
    return 0;
}
""")
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "muse_dither_gray4"
        compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                   str(harness), "-o", str(binary)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
