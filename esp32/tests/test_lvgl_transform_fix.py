#!/usr/bin/env python3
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
"""LVGL 9.6.0 walks a transformed image's source row with
`base + ((step * x_abs) >> 8)` in int32_t, after working out in int64_t which
part of the row is inside the source. A large image at a small scale overflows
that product and the renderer reads outside the image. The same interval is
narrowed to int32_t with only its upper end clamped, so one starting far below
the row wraps into a large positive x and the checked part of the row before it
writes past the destination. The build compiles a copy of
lv_draw_sw_transform.c with upstream's fix, byte for byte lvgl/lvgl#11134's
file (cmake/lvgl_transform_fix.cmake checks its sha256): each run of a walk
starts from a coordinate computed in 64 bits and steps the rest in 32 bits, and
both ends of the interval are clamped in 64 bits. The
simulator's muse_image_transform test renders such an image between guard pages.

This runs the build's own edit (`cmake -P`) on upstream's row walks
(tests/vectors/lvgl/transform_rows_9.6.0.c, verbatim): every walk comes out as
runs (one level in), nothing else about it changes, every pixel of a rewritten walk gets the
exact 64-bit coordinate (compiled and run, long runs that must split included),
and applied to text it wasn't made for it stops the build.
"""
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
FIX = ROOT / "cmake/lvgl_transform_fix.cmake"
VECTOR = ROOT / "tests/vectors/lvgl/transform_rows_9.6.0.c"

APPLY = r"""
include("${FIX}")
file(READ "${IN}" code)
muse_lvgl_transform_fix_text("${code}" code)
file(WRITE "${OUT}" "${code}")
"""

RUN = re.compile(
    r"(?P<ind> *)for\(x = (?P<a>[^;\n]+); x < (?P<b>[^;\n]+);\) \{\n"
    r"(?P=ind)    transform_walk_t tw;\n"
    r"(?P=ind)    transform_walk_start\(&tw, x, (?P=b), (?P<offs>\w+), (?P<bx>\w+), xs_step, (?P<by>\w+), ys_step\);\n"
    r"(?P=ind)    for\(; x < tw\.end; x\+\+, tw\.xa \+= \(uint32_t\)xs_step, tw\.ya \+= \(uint32_t\)ys_step\) \{\n")

# One walk in LVGL 9.6.0's shape, with the anchors the edit puts its helpers at, and a
# check of every pixel against the 64-bit coordinate.
PROBE = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define LV_MAX(a, b) ((a) > (b) ? (a) : (b))
typedef struct {
    int32_t x;
    int32_t y;
} lv_point_t;
typedef struct {
    int32_t angle;
    int32_t pivot_x_256;
    int32_t pivot_y_256;
    lv_point_t pivot;
} point_transform_dsc_t;

/**********************
 *  STATIC PROTOTYPES
 **********************/

static void walk(int32_t xs_base, int32_t ys_base, int32_t xs_step, int32_t ys_step,
                 int32_t x_from, int32_t x_to, int32_t x_offs, int32_t * xo, int32_t * yo)
{
    int32_t x;
    for(x = x_from; x < x_to; x++) {
        int32_t x_abs = x + x_offs;
        int32_t xs_ups = xs_base + ((xs_step * x_abs) >> 8);
        int32_t ys_ups = ys_base + ((ys_step * x_abs) >> 8);
        xo[x] = xs_ups;
        yo[x] = ys_ups;
    }
}

int main(int argc, char ** argv)
{
    static int32_t xo[4096], yo[4096];
    int bad = 0;
    for(int i = 1; i < argc; i += 7) {
        int32_t xb = (int32_t)strtol(argv[i], 0, 0), yb = (int32_t)strtol(argv[i + 1], 0, 0);
        int32_t xs = (int32_t)strtol(argv[i + 2], 0, 0), ys = (int32_t)strtol(argv[i + 3], 0, 0);
        int32_t from = (int32_t)strtol(argv[i + 4], 0, 0), to = (int32_t)strtol(argv[i + 5], 0, 0);
        int32_t offs = (int32_t)strtol(argv[i + 6], 0, 0);
        walk(xb, yb, xs, ys, from, to, offs, xo, yo);
        for(int32_t x = from; x < to; x++) {
            /* The oracle, written out here: the build's helpers must agree with it. */
            int32_t ex = (int32_t)(xb + (((int64_t)xs * (x + offs)) >> 8));
            int32_t ey = (int32_t)(yb + (((int64_t)ys * (x + offs)) >> 8));
            if(xo[x] != ex || yo[x] != ey || transform_coord(xb, xs, x + offs) != ex ||
               transform_coord(yb, ys, x + offs) != ey) {
                if(bad++ < 5) printf("x=%d: %d,%d want %d,%d\n", (int)x, (int)xo[x], (int)yo[x], (int)ex, (int)ey);
            }
        }
    }
    printf("bad=%d\n", bad);
    return bad != 0;
}
"""


def unfix(text: str) -> str:
    """The edit undone: each run back to its walk, the coordinates and the interval as upstream wrote them."""
    while True:
        m = RUN.search(text)
        if not m:
            break
        ind = m.group("ind")
        # The run's loop is closed by the line before the walk's own closing brace.
        depth, i = 1, m.end()
        while depth:
            depth += {"{": 1, "}": -1}.get(text[i], 0)
            i += 1
        inner_close = text.rindex("\n", 0, i) + 1
        assert text[inner_close:i] == ind + "    }", text[inner_close:i]
        body = "".join(line[4:] if line.strip() else line for line in text[m.end():inner_close].splitlines(True))
        body = body.replace("transform_walk_coord(tw.xq, tw.xa)", f"{m.group('bx')} + ((xs_step * x_abs) >> 8)")
        body = body.replace("transform_walk_coord(tw.yq, tw.ya)", f"{m.group('by')} + ((ys_step * x_abs) >> 8)")
        head = f"{ind}for(x = {m.group('a')}; x < {m.group('b')}; x++) {{\n{ind}    int32_t x_abs = x + {m.group('offs')};\n"
        text = text[:m.start()] + head + body + text[i + 1:]
    text = text.replace("        if(from < x_from) from = x_from;\n", "")
    text = text.replace("        if(to < (int64_t)x_from - 1) to = (int64_t)x_from - 1;\n"
                        "        if(to > x_to) to = x_to;\n", "        if(to < x_from - 1) to = x_from - 1;\n")
    text = text.replace("        if(to + 1 < xb) xb = (int32_t)(to + 1);\n",
                        "        if((int32_t)(to + 1) < xb) xb = (int32_t)(to + 1);\n")
    text = text.replace("    /*Subtract in 64 bit: `base` can be anywhere in the int32_t range.\n"
                        "     *Multiply instead of shifting: the difference can be negative and\n"
                        "     *left shifting a negative value is undefined behavior.\n"
                        "     *Both ends are clamped to [x_from, x_to] while they are still 64 bit:\n"
                        "     *an end far outside that range would wrap when narrowed to int32_t.*/\n"
                        "    int64_t lo_n = ((int64_t)lo - base) * 256;\n"
                        "    int64_t hi_n = ((int64_t)hi - base) * 256 + 255;\n",
                        "    /*Multiply instead of shifting: the difference can be negative and\n"
                        "     *left shifting a negative value is undefined behavior*/\n"
                        "    int64_t lo_n = (int64_t)(lo - base) * 256;\n"
                        "    int64_t hi_n = (int64_t)(hi - base) * 256 + 255;\n")
    return text


class LvglTransformFix(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.cmake = shutil.which("cmake")
        if not cls.cmake:
            raise AssertionError("cmake is needed (the firmware build needs it too)")
        cls.tmp = Path(tempfile.mkdtemp(prefix="lvgl_transform_fix_"))
        (cls.tmp / "apply.cmake").write_text(APPLY)
        cls.fixed = cls.tmp / "rows.c"
        r = cls.apply(VECTOR, cls.fixed)
        if r.returncode:
            raise AssertionError(r.stdout + r.stderr)

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmp, ignore_errors=True)

    @classmethod
    def apply(cls, src: Path, out: Path) -> subprocess.CompletedProcess:
        return subprocess.run([cls.cmake, f"-DFIX={FIX}", f"-DIN={src}", f"-DOUT={out}", "-P",
                               str(cls.tmp / "apply.cmake")], capture_output=True, text=True)

    def test_every_row_walk_comes_out_as_runs(self) -> None:
        upstream = VECTOR.read_text()
        fixed = self.fixed.read_text()
        walks = upstream.count("int32_t x_abs = x + ")
        self.assertGreater(walks, 0, "the vector no longer holds LVGL's row walks")
        self.assertEqual(len(RUN.findall(fixed)), walks)
        self.assertNotIn("x_abs", fixed)

    def test_nothing_else_about_the_walk_changes(self) -> None:
        self.assertEqual(unfix(self.fixed.read_text()), VECTOR.read_text())

    def test_the_interval_cannot_narrow_outside_the_row(self) -> None:
        """Both endpoints are clamped to the row in 64 bits, before the cast to int32_t."""
        upstream = VECTOR.read_text()
        fixed = self.fixed.read_text()
        clamps = upstream.count("if(from > x_to) from = x_to;")
        self.assertGreater(clamps, 0, "the vector no longer holds transform_safe_interval")
        self.assertEqual(fixed.count("if(from < x_from) from = x_from;"), clamps)
        self.assertEqual(fixed.count("if(to > x_to) to = x_to;"), clamps)
        self.assertEqual(fixed.count("if(to + 1 < xb) xb = (int32_t)(to + 1);"), clamps)
        # And the interval's bounds are subtracted in 64 bits: `base` can be anywhere in int32_t.
        self.assertIn("int64_t lo_n = ((int64_t)lo - base) * 256;", fixed)
        self.assertIn("int64_t hi_n = ((int64_t)hi - base) * 256 + 255;", fixed)
        self.assertNotIn("(lo - base)", fixed)
        self.assertNotIn("(hi - base)", fixed)

    def test_every_pixel_gets_the_64_bit_coordinate(self) -> None:
        """Compiled and run: steps up to 2^24 either way, coordinates past 65535, runs long enough to split."""
        cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
        if not cc:
            self.skipTest("no C compiler")
        src, fixed, exe = self.tmp / "probe.c", self.tmp / "probe_fixed.c", self.tmp / "probe"
        src.write_text(PROBE)
        r = self.apply(src, fixed)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("transform_walk_start(&tw, x, x_to, x_offs, xs_base, xs_step, ys_base, ys_step);",
                      fixed.read_text())
        flags = ["-O2", "-Wall", "-Werror", *sanitizer_flags("-fno-sanitize-recover=undefined", kinds="undefined")]
        r = subprocess.run([cc, *flags, str(fixed), "-o", str(exe)], capture_output=True, text=True)
        if r.returncode:   # a compiler without UBSan
            flags = flags[:3]
            r = subprocess.run([cc, *flags, str(fixed), "-o", str(exe)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        rnd = random.Random(11134)
        args = []
        for i in range(400):
            step = rnd.choice([1 << 24, -(1 << 24), (1 << 24) - 1, 65536, -65536, 0, 3]) if i % 2 else \
                rnd.randint(-(1 << 24), 1 << 24)
            step_y = rnd.randint(-(1 << 24), 1 << 24) if i % 3 else 0
            x_from = rnd.randint(0, 64)
            x_to = x_from + rnd.choice([1, 2, 127, 128, 129, 300, 2000, 4096 - x_from - 1])
            offs = rnd.choice([0, rnd.randint(-70000, 70000), 65535 - x_to, -x_from])
            base = rnd.randint(-(1 << 31), (1 << 31) - 1)
            base_y = rnd.randint(-(1 << 20), 1 << 20)
            args += [str(base), str(base_y), str(step), str(step_y), str(x_from), str(x_to), str(offs)]
        r = subprocess.run([str(exe), *args], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("bad=0", r.stdout)

    def test_the_build_takes_only_upstreams_file(self) -> None:
        """The build's entry point refuses anything but 9.6.0's file: the fixture has 3 walks, not 17."""
        (self.tmp / "file.cmake").write_text('include("${FIX}")\nmuse_lvgl_transform_fix_file("${IN}" "${DIR}" out)\n')
        r = subprocess.run([self.cmake, f"-DFIX={FIX}", f"-DIN={VECTOR}", f"-DDIR={self.tmp / 'out'}", "-P",
                            str(self.tmp / "file.cmake")], capture_output=True, text=True)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("row walks (17)", " ".join((r.stdout + r.stderr).split()))   # CMake wraps messages
        self.assertFalse((self.tmp / "out" / "lv_draw_sw_transform.c").exists())

    def test_the_edit_refuses_text_it_was_not_made_for(self) -> None:
        """Applied twice, or to an upstream that fixed the walk itself, it stops the build."""
        r = self.apply(self.fixed, self.tmp / "twice.c")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("no row walk to rewrite", r.stdout + r.stderr)


AREA_VECTOR = ROOT / "tests/vectors/lvgl/image_area_9.6.0.c"
APPLY_AREA = r'''
include("${FIX}")
file(READ "${IN}" code)
muse_lvgl_image_area_fix_text("${code}" code)
file(WRITE "${OUT}" "${code}")
'''


class LvglImageAreaFix(unittest.TestCase):
    """LVGL 9.6.0's lv_image_buf_get_transformed_area transforms the last pixel's own corner (w - 1, h - 1), so an
    image enlarged without turning ends a source pixel short of its far edge and nothing under its last column and row
    is drawn. The build's edit takes the outer corner (9.5's) on each enlarged axis of an unturned image only; turned
    images and shrunk axes keep 9.6.0's corners (the simulator's muse_image_transform test draws all three)."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.cmake = shutil.which("cmake")
        if not cls.cmake:
            raise AssertionError("cmake is needed (the firmware build needs it too)")
        cls.tmp = Path(tempfile.mkdtemp(prefix="lvgl_image_area_fix_"))
        (cls.tmp / "apply.cmake").write_text(APPLY_AREA)

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def apply(self, src: Path, out: Path) -> subprocess.CompletedProcess:
        return subprocess.run([self.cmake, f"-DFIX={FIX}", f"-DIN={src}", f"-DOUT={out}", "-P",
                               str(self.tmp / "apply.cmake")], capture_output=True, text=True)

    def test_only_an_unturned_enlarged_axis_takes_the_outer_corner(self) -> None:
        out = self.tmp / "area.c"
        r = self.apply(AREA_VECTOR, out)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        fixed = out.read_text()
        self.assertIn("bool far_x = angle == 0 && scale_x > LV_SCALE_NONE;", fixed)
        self.assertIn("bool far_y = angle == 0 && scale_y > LV_SCALE_NONE;", fixed)
        self.assertIn("{far_x ? w : w - 1, far_y ? h : h - 1},", fixed)
        self.assertEqual(fixed.count("p[2].x, p[3].x) - (far_x ? 1 : 0);"), 1)
        self.assertEqual(fixed.count("p[2].y, p[3].y) - (far_y ? 1 : 0);"), 1)
        self.assertNotIn("{w, h},", fixed)   # never the outer corner whatever the transform
        # the unscaled, unturned case (w - 1, h - 1 at once) is left as it is
        self.assertIn("res->x2 = w - 1;", fixed)

    def test_the_edit_refuses_text_it_was_not_made_for(self) -> None:
        out = self.tmp / "area.c"
        self.assertEqual(self.apply(AREA_VECTOR, out).returncode, 0)
        r = self.apply(out, self.tmp / "twice.c")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("corners found 0", " ".join((r.stdout + r.stderr).split()))

    def test_the_build_takes_only_lvgl_960s_file(self) -> None:
        """The build's entry point checks the whole copy's sha256: the fixture holds the corners but is not 9.6.0's
        lv_draw_image.c, so it stops the build and writes no copy."""
        (self.tmp / "file.cmake").write_text(
            'include("${FIX}")\nmuse_lvgl_image_area_fix_file("${IN}" "${DIR}" out)\n')
        r = subprocess.run([self.cmake, f"-DFIX={FIX}", f"-DIN={AREA_VECTOR}", f"-DDIR={self.tmp / 'out'}", "-P",
                            str(self.tmp / "file.cmake")], capture_output=True, text=True)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("isn't LVGL 9.6.0's file", " ".join((r.stdout + r.stderr).split()))   # CMake wraps messages
        self.assertFalse((self.tmp / "out" / "lv_draw_image.c").exists())


if __name__ == "__main__":
    unittest.main()
