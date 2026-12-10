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
"""The build's LVGL fixes (cmake/lvgl_transform_fix.cmake, cmake/lvgl_draw_buf_fix.cmake)
reach only lvgl__lvgl, the lvgl/lvgl component, so cmake/lvgl_component.cmake stops a
build whose LVGL is in a component of another name, alone or beside it, instead of
building it unfixed. This runs that check (`cmake -P`) with ESP-IDF's two property
lookups stood in for, over component directories laid out as a product might.
"""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CHECK = ROOT / "cmake/lvgl_component.cmake"

SCRIPT = r"""
function(idf_build_get_property var property)
    set(${var} "${COMPONENTS}" PARENT_SCOPE)
endfunction()
function(idf_component_get_property var component property)
    if(DEFINED DIR_${component})
        set(${var} "${ROOT}/${DIR_${component}}" PARENT_SCOPE)
    else()
        set(${var} "${ROOT}/${component}" PARENT_SCOPE)
    endif()
endfunction()
include("${CHECK}")
muse_lvgl_check_component()
message(STATUS "LVGL component checked")
"""


class LvglComponent(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.cmake = shutil.which("cmake")
        if not cls.cmake:
            raise AssertionError("cmake is needed (the firmware build needs it too)")
        cls.tmp = Path(tempfile.mkdtemp(prefix="lvgl_component_"))
        (cls.tmp / "check.cmake").write_text(SCRIPT)

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def check(self, name: str, components: list, lvgl: dict, dirs: dict = None, links: dict = None):
        """The check over `components`; `lvgl` maps a component to where LVGL is in it ("" at its top),
        `dirs` a component to its directory when that isn't its name, `links` a component to the one
        whose directory its own is a symbolic link to."""
        root = self.tmp / name
        dirs = dirs or {}
        for c in components:
            if c in (links or {}):
                continue
            d = root / dirs.get(c, c)
            (d / "src").mkdir(parents=True, exist_ok=True)
            (d / "src/main.c").write_text("")
            if c in lvgl:
                src = d / lvgl[c] / "src"
                src.mkdir(parents=True, exist_ok=True)
                (src / "lv_init.c").write_text("")
        for c, target in (links or {}).items():
            (root / dirs.get(c, c)).symlink_to(root / dirs.get(target, target), target_is_directory=True)
        r = subprocess.run([self.cmake, f"-DCHECK={CHECK}", f"-DROOT={root}", f"-DCOMPONENTS={';'.join(components)}",
                            *[f"-DDIR_{c}={d}" for c, d in dirs.items()],
                            "-P", str(self.tmp / "check.cmake")], capture_output=True, text=True)
        # CMake wraps long messages: compare them with their whitespace folded.
        return r.returncode, " ".join((r.stdout + r.stderr).split())

    def test_lvgl_as_the_lvgl_component(self) -> None:
        rc, log = self.check("managed", ["main", "lvgl__lvgl", "muse"], {"lvgl__lvgl": ""})
        self.assertEqual(rc, 0, log)
        self.assertIn("LVGL component checked", log)

    def test_lvgl_as_the_lvgl_component_inside_another_components_directory(self) -> None:
        """lvgl__lvgl registered from a directory inside a component's own (components/ui/lvgl__lvgl):
        the one tree is lvgl__lvgl's, not also ui's."""
        rc, log = self.check("inside", ["main", "ui", "lvgl__lvgl"], {"lvgl__lvgl": ""}, dirs={"lvgl__lvgl": "ui/lvgl__lvgl"})
        self.assertEqual(rc, 0, log)
        self.assertIn("LVGL component checked", log)

    def test_a_build_without_lvgl(self) -> None:
        rc, log = self.check("none", ["main", "muse"], {})
        self.assertEqual(rc, 0, log)
        self.assertIn("LVGL component checked", log)

    def test_lvgl_in_another_component_stops_the_build(self) -> None:
        """A copy in a product's components/, one directory down inside a wrapper component, or a
        second component that is the same tree under another name."""
        for name, components, lvgl, names in [
                ("renamed", ["main", "lvgl", "muse"], {"lvgl": ""}, "lvgl"),
                ("nested", ["main", "ui", "muse"], {"ui": "lvgl"}, "ui"),
                ("beside", ["main", "lvgl__lvgl", "my_lvgl"], {"lvgl__lvgl": "", "my_lvgl": ""}, "lvgl__lvgl, my_lvgl"),
                ("nested-beside", ["main", "lvgl__lvgl", "ui"], {"lvgl__lvgl": "", "ui": "lvgl"}, "lvgl__lvgl, ui")]:
            with self.subTest(name):
                rc, log = self.check(name, components, lvgl)
                self.assertNotEqual(rc, 0)
                self.assertIn(f"LVGL is in the component(s) {names}:", log)
                self.assertNotIn("LVGL component checked", log)
        # Two components whose directories are the one tree both build it.
        with self.subTest("alias"):
            rc, log = self.check("alias", ["main", "lvgl__lvgl", "lvgl"], {"lvgl__lvgl": ""}, links={"lvgl": "lvgl__lvgl"})
            self.assertNotEqual(rc, 0)
            self.assertIn("LVGL is in the component(s) lvgl__lvgl, lvgl:", log)

    def test_lvgl_below_the_lvgl_components_top_stops_the_build(self) -> None:
        """The fixes look for LVGL's sources at lvgl__lvgl's top."""
        rc, log = self.check("deep", ["main", "lvgl__lvgl"], {"lvgl__lvgl": "lvgl"})
        self.assertNotEqual(rc, 0)
        self.assertIn("holds LVGL below its top", log)


if __name__ == "__main__":
    unittest.main()
