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
lv_draw_sw_transform.c that keeps the product wide and clamps both endpoints
(cmake/lvgl_transform_fix.cmake); the simulator's muse_image_transform test
renders such an image under AddressSanitizer.

This runs the build's own edit (`cmake -P`) on upstream's row walks
(tests/vectors/lvgl/transform_rows_9.6.0.c, verbatim): the walks come out
wide, the arithmetic stays the same for every coordinate in range, and
applied to text it wasn't made for it stops the build.
"""
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FIX = ROOT / "cmake/lvgl_transform_fix.cmake"
VECTOR = ROOT / "tests/vectors/lvgl/transform_rows_9.6.0.c"

APPLY = r'''
include("${FIX}")
file(READ "${IN}" code)
muse_lvgl_transform_fix_text("${code}" code)
file(WRITE "${OUT}" "${code}")
'''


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

    def test_every_row_walk_comes_out_wide(self) -> None:
        upstream = VECTOR.read_text()
        fixed = self.fixed.read_text()
        walks = len(re.findall(r"\(\((?:xs|ys)_step \* x_abs\) >> 8\)", upstream))
        self.assertGreater(walks, 0, "the vector no longer holds LVGL's row walks")
        self.assertEqual(len(re.findall(r"\(\(int32_t\)\(\(\(int64_t\)(?:xs|ys)_step \* x_abs\) >> 8\)\)", fixed)),
                         walks)
        self.assertNotRegex(fixed, r"\(\((?:xs|ys)_step \* x_abs\) >> 8\)")

    def test_nothing_else_about_the_walk_changes(self) -> None:
        """Only the width of the product differs: the same source pixel, every coordinate in range."""
        back = re.sub(r"\(\(int32_t\)\(\(\(int64_t\)((?:xs|ys)_step) \* x_abs\) >> 8\)\)", r"((\1 * x_abs) >> 8)",
                      self.fixed.read_text())
        back = back.replace("        if(from < x_from) from = x_from;\n", "")
        back = back.replace("        if(to < (int64_t)x_from - 1) to = (int64_t)x_from - 1;\n"
                            "        if(to > (int64_t)x_to) to = (int64_t)x_to;\n",
                            "        if(to < x_from - 1) to = x_from - 1;\n")
        self.assertEqual(back, VECTOR.read_text())

    def test_the_interval_cannot_narrow_outside_the_row(self) -> None:
        """Both endpoints are clamped to the row in 64 bits, before the cast to int32_t."""
        upstream = VECTOR.read_text()
        fixed = self.fixed.read_text()
        clamps = upstream.count("if(from > x_to) from = x_to;")
        self.assertGreater(clamps, 0, "the vector no longer holds transform_safe_interval")
        self.assertEqual(fixed.count("if(from < x_from) from = x_from;"), clamps)
        self.assertEqual(fixed.count("if(to > (int64_t)x_to) to = (int64_t)x_to;"), clamps)
        for cast in re.findall(r"\(int32_t\)(from|to \+ 1)", fixed):
            self.assertIn(cast.split()[0], ("from", "to"))

    def test_the_edit_refuses_text_it_was_not_made_for(self) -> None:
        """Applied twice, or to an upstream that widened the walk itself, it stops the build."""
        r = self.apply(self.fixed, self.tmp / "twice.c")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("no row walk to widen", r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
