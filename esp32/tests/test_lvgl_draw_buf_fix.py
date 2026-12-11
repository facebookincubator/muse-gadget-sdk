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
lv_draw_buf.c with the sizes in 64 bits (cmake/lvgl_draw_buf_fix.cmake), and
copies of two of its callers that relied on the header taking such a shape
(lv_snapshot.c, lv_display.c); the simulator's muse_draw_buf test draws with
them under AddressSanitizer.

This runs the build's own entry point (`cmake -P`) on LVGL 9.6.0's three files
(tests/vectors/lvgl/*_9.6.0.c, verbatim after LVGL's notice) in an LVGL tree:
9.6.0 builds with the pinned results, and another LVGL version, or text the
edits weren't made for, stops the build, as does an LVGL without a file where
the fix looks for it.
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
VECTORS = ROOT / "tests/vectors/lvgl"
# Each file: where it is in LVGL's tree, its fixture, the sha256 of LVGL v9.6.0's
# own (the GitHub tag and the ESP Component Registry's lvgl/lvgl 9.6.0 have the same
# files) and the name of the build's pin for its fixed copy.
FILES = {
    "lv_draw_buf.c": ("src/draw/lv_draw_buf.c", "draw_buf_9.6.0.c",
                      "81863c380c57b3ef340e5ba0e586422e995d542a9b09649fd619a7001e7a16f1", "DRAW_BUF"),
    "lv_snapshot.c": ("src/draw/snapshot/lv_snapshot.c", "snapshot_9.6.0.c",
                      "5fc5856dbc4c6e1a188a837936943da299c3686ca2e945beb6ff0645eacd47be", "SNAPSHOT"),
    "lv_display.c": ("src/display/lv_display.c", "display_9.6.0.c",
                     "010d404e564ec9a4498a618903bd39691b247bfc3ddbee409745b8facfda052f", "DISPLAY"),
}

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


def lvgl_960(name: str) -> str:
    """LVGL 9.6.0's own file `name`, from its fixture."""
    text = (VECTORS / FILES[name][1]).read_text()
    return text[text.index("/**\n * @file " + name):]


class LvglDrawBufFix(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.cmake = shutil.which("cmake")
        if not cls.cmake:
            raise AssertionError("cmake is needed (the firmware build needs it too)")
        cls.tmp = Path(tempfile.mkdtemp(prefix="lvgl_draw_buf_fix_"))
        (cls.tmp / "build.cmake").write_text(BUILD)
        fix = FIX.read_text()
        cls.pinned = {name: re.search(r'set\(MUSE_LVGL_%s_FIX_SHA256 "([0-9a-f]{64})"\)' % pin, fix).group(1)
                      for name, (_, _, _, pin) in FILES.items()}

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def build(self, name: str, version, **files):
        """The build's entry point on an LVGL tree of `version` (None: no version header) holding LVGL
        9.6.0's three files, or the text a keyword gives one (lv_draw_buf=...; None: no such file).
        Returns the exit code, the log and the fixed copies written (by file name)."""
        lvgl = self.tmp / name / "lvgl"
        for file, (rel, _, _, _) in FILES.items():
            code = files.get(file[:-2], lvgl_960(file))
            if code is not None:
                (lvgl / rel).parent.mkdir(parents=True, exist_ok=True)
                (lvgl / rel).write_text(code)
        if version:
            (lvgl / "include/lvgl").mkdir(parents=True)
            (lvgl / "include/lvgl/lv_version.h").write_text(VERSION_H.format(*version))
        out = self.tmp / name / "out"
        r = subprocess.run([self.cmake, f"-DFIX={FIX}", f"-DLVGL={lvgl}", f"-DOUT={out}", "-P",
                            str(self.tmp / "build.cmake")], capture_output=True, text=True)
        fixed = {f.name: f.read_text() for f in out.rglob("*.c")} if out.exists() else {}
        self.out = out
        # CMake wraps long messages: compare them with their whitespace folded.
        return r.returncode, " ".join((r.stdout + r.stderr).split()), fixed

    def test_the_vectors_are_lvgl_960s_files(self) -> None:
        for name, (_, _, sha, _) in FILES.items():
            with self.subTest(name):
                self.assertEqual(hashlib.sha256(lvgl_960(name).encode()).hexdigest(), sha)

    def test_lvgl_960_builds_the_pinned_copies(self) -> None:
        rc, log, fixed = self.build("v960", (9, 6, 0))
        self.assertEqual(rc, 0, log)
        self.assertEqual(sorted(fixed), sorted(FILES))
        for name, (rel, _, _, _) in FILES.items():
            with self.subTest(name):
                self.assertEqual(hashlib.sha256(fixed[name].encode()).hexdigest(), self.pinned[name])
                # At the original's path, so its relative includes stay among the copies.
                self.assertTrue((self.out / rel).is_file())

    def test_another_lvgl_version_stops_the_build(self) -> None:
        for version in [(9, 6, 1), (9, 7, 0), (10, 0, 0), (9, 5, 0)]:
            with self.subTest(version=version):
                rc, log, fixed = self.build("v%d%d%d" % version, version)
                self.assertNotEqual(rc, 0)
                self.assertIn("LVGL is '%d.%d.%d', the draw buffer fix was made for 9.6.0: re-check "
                              "lv_draw_buf.c, lv_snapshot.c and lv_display.c" % version, log)
                self.assertEqual(fixed, {})
        rc, log, fixed = self.build("unversioned", None)
        self.assertNotEqual(rc, 0)
        self.assertIn("LVGL is '', the draw buffer fix was made for 9.6.0", log)
        self.assertEqual(fixed, {})

    def test_text_it_was_not_made_for_stops_the_build(self) -> None:
        """Already fixed, an edit's text changed upstream, or any other byte changed: the build stops."""
        rc, _, fixed = self.build("v960-once", (9, 6, 0))
        self.assertEqual(rc, 0)
        rc, log, _ = self.build("twice", (9, 6, 0), lv_draw_buf=fixed["lv_draw_buf.c"])
        self.assertNotEqual(rc, 0)
        self.assertIn("edit 1 of lv_draw_buf.c matches 0 times, not once", log)
        for file, edit in (("lv_snapshot.c", "the edit"), ("lv_display.c", "edit 1")):
            with self.subTest(twice=file):
                rc, log, _ = self.build("twice-" + file, (9, 6, 0), **{file[:-2]: fixed[file]})
                self.assertNotEqual(rc, 0)
                self.assertIn(f"{edit} of {file} matches 0 times, not once", log)

        changed = lvgl_960("lv_draw_buf.c").replace("    if(size > draw_buf->data_size) {",
                                                    "    if(size > draw_buf->data_size || w == 0) {")
        rc, log, _ = self.build("edit-changed", (9, 6, 0), lv_draw_buf=changed)
        self.assertNotEqual(rc, 0)
        self.assertIn("edit 4 of lv_draw_buf.c matches 0 times, not once", log)

        for file in FILES:
            with self.subTest(byte_changed=file):
                rc, log, _ = self.build("byte-changed-" + file, (9, 6, 0), **{file[:-2]: lvgl_960(file) + "\n"})
                self.assertNotEqual(rc, 0)
                self.assertIn("isn't the one this fix was made for", log)
                self.assertIn(FILES[file][0], log)

    def test_an_lvgl_without_a_file_stops_the_build(self) -> None:
        """An LVGL 9.6.0 with one of the files somewhere else: the build stops, naming it."""
        for file, (rel, _, _, _) in FILES.items():
            with self.subTest(file):
                rc, log, _ = self.build("moved-" + file, (9, 6, 0), **{file[:-2]: None})
                self.assertNotEqual(rc, 0)
                self.assertIn("LVGL draw buffer fix: LVGL 9.6.0 has no", log)
                self.assertIn(rel, log)


if __name__ == "__main__":
    unittest.main()
