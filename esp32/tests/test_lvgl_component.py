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
    set(${var} "${ROOT}/${component}" PARENT_SCOPE)
endfunction()
include("${CHECK}")
muse_lvgl_component(found)
message(STATUS "LVGL component: [${found}]")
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

    def check(self, name: str, components: list, lvgl: dict):
        """The check over `components`; `lvgl` maps a component to where LVGL is in it ("" at its top)."""
        root = self.tmp / name
        for c in components:
            (root / c / "src").mkdir(parents=True)
            (root / c / "src/main.c").write_text("")
            if c in lvgl:
                src = root / c / lvgl[c] / "src"
                src.mkdir(parents=True, exist_ok=True)
                (src / "lv_init.c").write_text("")
        r = subprocess.run([self.cmake, f"-DCHECK={CHECK}", f"-DROOT={root}", f"-DCOMPONENTS={';'.join(components)}",
                            "-P", str(self.tmp / "check.cmake")], capture_output=True, text=True)
        # CMake wraps long messages: compare them with their whitespace folded.
        return r.returncode, " ".join((r.stdout + r.stderr).split())

    def test_lvgl_as_the_lvgl_component(self) -> None:
        rc, log = self.check("managed", ["main", "lvgl__lvgl", "muse"], {"lvgl__lvgl": ""})
        self.assertEqual(rc, 0, log)
        self.assertIn("LVGL component: [lvgl__lvgl]", log)

    def test_a_build_without_lvgl(self) -> None:
        rc, log = self.check("none", ["main", "muse"], {})
        self.assertEqual(rc, 0, log)
        self.assertIn("LVGL component: []", log)

    def test_lvgl_in_another_component_stops_the_build(self) -> None:
        """A copy in a product's components/, or one directory down inside a wrapper component."""
        for name, components, lvgl, names in [
                ("renamed", ["main", "lvgl", "muse"], {"lvgl": ""}, "lvgl"),
                ("nested", ["main", "ui", "muse"], {"ui": "lvgl"}, "ui"),
                ("beside", ["main", "lvgl__lvgl", "my_lvgl"], {"lvgl__lvgl": "", "my_lvgl": ""}, "lvgl__lvgl, my_lvgl")]:
            with self.subTest(name):
                rc, log = self.check(name, components, lvgl)
                self.assertNotEqual(rc, 0)
                self.assertIn(f"LVGL is in the component(s) {names}:", log)
                self.assertNotIn("LVGL component: [", log)

    def test_lvgl_below_the_lvgl_components_top_stops_the_build(self) -> None:
        """The fixes look for LVGL's sources at lvgl__lvgl's top."""
        rc, log = self.check("deep", ["main", "lvgl__lvgl"], {"lvgl__lvgl": "lvgl"})
        self.assertNotEqual(rc, 0)
        self.assertIn("holds LVGL below its top", log)


if __name__ == "__main__":
    unittest.main()
