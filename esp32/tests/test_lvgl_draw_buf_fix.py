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
"""LVGL 9.6.0 computes a draw buffer's size in 32 bits and keeps its width,
height and stride in 16-bit header fields unchecked, so a large enough shape
gets an allocation smaller than its header says. The build compiles a copy of
lv_draw_buf.c with the sizes in 64 bits (cmake/lvgl_draw_buf_fix.cmake); the
simulator's muse_draw_buf test draws such a layer under AddressSanitizer.

This runs the build's own entry point (`cmake -P`) on LVGL 9.6.0's file
(tests/vectors/lvgl/draw_buf_9.6.0.c, verbatim after LVGL's notice) in an LVGL
tree: 9.6.0 builds with the pinned result, and another LVGL version, or text
the edits weren't made for, stops the build, as does an LVGL without the file
where the fix looks for it.
"""
import hashlib
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FIX = ROOT / "cmake/lvgl_draw_buf_fix.cmake"
VECTOR = ROOT / "tests/vectors/lvgl/draw_buf_9.6.0.c"
# sha256 of src/draw/lv_draw_buf.c in LVGL's v9.6.0 release (the GitHub tag and the
# ESP Component Registry's lvgl/lvgl 9.6.0 have the same file).
LVGL_960_SHA256 = "81863c380c57b3ef340e5ba0e586422e995d542a9b09649fd619a7001e7a16f1"

BUILD = r"""
include("${FIX}")
muse_lvgl_draw_buf_fix_file("${LVGL}" "${OUT}" fixed)
"""

VERSION_H = """#ifndef LV_VERSION_H
#define LV_VERSION_H

#define LVGL_VERSION_MAJOR {}
#define LVGL_VERSION_MINOR {}
#define LVGL_VERSION_PATCH {}
#define LVGL_VERSION_INFO ""

#endif /* LV_VERSION_H */
"""


def lvgl_960_file() -> str:
    text = VECTOR.read_text()
    return text[text.index("/**\n * @file lv_draw_buf.c"):]


class LvglDrawBufFix(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.cmake = shutil.which("cmake")
        if not cls.cmake:
            raise AssertionError("cmake is needed (the firmware build needs it too)")
        cls.tmp = Path(tempfile.mkdtemp(prefix="lvgl_draw_buf_fix_"))
        (cls.tmp / "build.cmake").write_text(BUILD)
        cls.pinned = re.search(r'set\(MUSE_LVGL_DRAW_BUF_FIX_SHA256 "([0-9a-f]{64})"\)', FIX.read_text()).group(1)

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def build(self, name: str, version, code):
        """The build's entry point on an LVGL tree of `version` (None: no version header) holding `code`
        (None: no lv_draw_buf.c)."""
        lvgl = self.tmp / name / "lvgl"
        (lvgl / "src/draw").mkdir(parents=True)
        if code is not None:
            (lvgl / "src/draw/lv_draw_buf.c").write_text(code)
        if version:
            (lvgl / "include/lvgl").mkdir(parents=True)
            (lvgl / "include/lvgl/lv_version.h").write_text(VERSION_H.format(*version))
        out = self.tmp / name / "out"
        r = subprocess.run([self.cmake, f"-DFIX={FIX}", f"-DLVGL={lvgl}", f"-DOUT={out}", "-P",
                            str(self.tmp / "build.cmake")], capture_output=True, text=True)
        fixed = out / "lv_draw_buf.c"
        # CMake wraps long messages: compare them with their whitespace folded.
        return r.returncode, " ".join((r.stdout + r.stderr).split()), fixed.read_text() if fixed.exists() else None

    def test_the_vector_is_lvgl_960s_file(self) -> None:
        self.assertEqual(hashlib.sha256(lvgl_960_file().encode()).hexdigest(), LVGL_960_SHA256)

    def test_lvgl_960_builds_the_pinned_copy(self) -> None:
        rc, log, fixed = self.build("v960", (9, 6, 0), lvgl_960_file())
        self.assertEqual(rc, 0, log)
        self.assertEqual(hashlib.sha256(fixed.encode()).hexdigest(), self.pinned)

    def test_another_lvgl_version_stops_the_build(self) -> None:
        for version in [(9, 6, 1), (9, 7, 0), (10, 0, 0), (9, 5, 0)]:
            with self.subTest(version=version):
                rc, log, fixed = self.build("v%d%d%d" % version, version, lvgl_960_file())
                self.assertNotEqual(rc, 0)
                self.assertIn("LVGL is '%d.%d.%d', the draw buffer fix was made for 9.6.0" % version, log)
                self.assertIsNone(fixed)
        rc, log, fixed = self.build("unversioned", None, lvgl_960_file())
        self.assertNotEqual(rc, 0)
        self.assertIn("LVGL is '', the draw buffer fix was made for 9.6.0", log)
        self.assertIsNone(fixed)

    def test_text_it_was_not_made_for_stops_the_build(self) -> None:
        """Already fixed, an edit's text changed upstream, or any other byte changed: no copy, the build stops."""
        rc, _, fixed = self.build("v960-once", (9, 6, 0), lvgl_960_file())
        self.assertEqual(rc, 0)
        rc, log, again = self.build("twice", (9, 6, 0), fixed)
        self.assertNotEqual(rc, 0)
        self.assertIn("edit 1 matches lv_draw_buf.c 0 times, not once", log)
        self.assertIsNone(again)

        changed = lvgl_960_file().replace("    if(size > draw_buf->data_size) {",
                                          "    if(size > draw_buf->data_size || w == 0) {")
        rc, log, out = self.build("edit-changed", (9, 6, 0), changed)
        self.assertNotEqual(rc, 0)
        self.assertIn("edit 4 matches lv_draw_buf.c 0 times, not once", log)
        self.assertIsNone(out)

        rc, log, out = self.build("byte-changed", (9, 6, 0), lvgl_960_file() + "\n")
        self.assertNotEqual(rc, 0)
        self.assertIn("isn't the one this fix was made for", log)
        self.assertIsNone(out)

    def test_an_lvgl_without_the_file_stops_the_build(self) -> None:
        """An LVGL 9.6.0 whose lv_draw_buf.c is somewhere else: the build stops, naming the file."""
        rc, log, out = self.build("moved", (9, 6, 0), None)
        self.assertNotEqual(rc, 0)
        self.assertIn("LVGL draw buffer fix: LVGL 9.6.0 has no", log)
        self.assertIn("src/draw/lv_draw_buf.c", log)
        self.assertIsNone(out)


if __name__ == "__main__":
    unittest.main()
