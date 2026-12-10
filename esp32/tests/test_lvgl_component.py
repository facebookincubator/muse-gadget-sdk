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
building it unfixed, and once every target exists, one whose other targets compile
LVGL's sources. This runs those checks with ESP-IDF's two property lookups stood in
for, over component directories laid out as a product might: the directory check as a
script (`cmake -P`), the sources check in a configured project whose components'
targets list the sources a product's would.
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

# A project whose components' libraries compile the sources the test gives them (configured, not
# built), with a utility target that only lists sources (for an IDE, say) when the test names one.
PROJECT = r"""
cmake_minimum_required(VERSION 3.20)
project(lvgl_component_check C)
function(idf_build_get_property var property)
    set(${var} "${COMPONENTS}" PARENT_SCOPE)
endfunction()
function(idf_component_get_property var component property)
    if(property STREQUAL "COMPONENT_LIB")
        set(${var} "__idf_${component}" PARENT_SCOPE)
    elseif(DEFINED DIR_${component})
        set(${var} "${ROOT}/${DIR_${component}}" PARENT_SCOPE)
    else()
        set(${var} "${ROOT}/${component}" PARENT_SCOPE)
    endif()
endfunction()
include("${CHECK}")
muse_lvgl_check_component()
foreach(component IN LISTS COMPONENTS)
    add_library(__idf_${component} STATIC ${SRCS_${component}})
endforeach()
if(LISTED)
    add_custom_target(ide_sources SOURCES ${LISTED})
endif()
if(HEADER_ONLY)   # listed by a library, not compiled: as components/muse_apps lists sources
    set_source_files_properties(${HEADER_ONLY} PROPERTIES HEADER_FILE_ONLY TRUE)
endif()
if(HANDED)   # sources an interface library hands every target linking it
    add_library(lvgl_sources INTERFACE)
    target_sources(lvgl_sources INTERFACE ${HANDED})
endif()
if(HANDED_BY_LVGL)   # sources lvgl__lvgl's own library hands the targets linking it
    target_sources(__idf_lvgl__lvgl INTERFACE ${HANDED_BY_LVGL})
endif()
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

    def configure(self, name: str, components: list, lvgl: dict, srcs: dict, dirs: dict = None, listed: list = None,
                  header_only: list = None, handed: list = None, handed_by_lvgl: list = None):
        """The checks in a configured project: components laid out as check() does, each library compiling
        `srcs[component]` (paths relative to the root; its own src/main.c when not given), and a utility
        target listing `listed`."""
        root = self.tmp / name
        dirs = dirs or {}
        for c in components:
            d = root / dirs.get(c, c)
            (d / "src").mkdir(parents=True, exist_ok=True)
            (d / "src/main.c").write_text("")
            if c in lvgl:
                src = d / lvgl[c] / "src"
                (src / "draw").mkdir(parents=True, exist_ok=True)
                (src / "lv_init.c").write_text("")
                (src / "draw/lv_draw_buf.c").write_text("")
        for files in list(srcs.values()) + [listed or [], handed or [], handed_by_lvgl or []]:
            for f in files:
                (root / f).parent.mkdir(parents=True, exist_ok=True)
                (root / f).touch()
        project = self.tmp / (name + "-project")
        project.mkdir()
        (project / "CMakeLists.txt").write_text(PROJECT)
        args = [f"-DCHECK={CHECK}", f"-DROOT={root}", f"-DCOMPONENTS={';'.join(components)}"]
        args += [f"-DDIR_{c}={d}" for c, d in dirs.items()]
        for c in components:
            files = srcs.get(c, [f"{dirs.get(c, c)}/src/main.c"])
            args.append(f"-DSRCS_{c}={';'.join(str(root / f) for f in files)}")
        for var, files in (("LISTED", listed), ("HEADER_ONLY", header_only), ("HANDED", handed),
                           ("HANDED_BY_LVGL", handed_by_lvgl)):
            if files:
                args.append(f"-D{var}={';'.join(str(root / f) for f in files)}")
        r = subprocess.run([self.cmake, "-S", str(project), "-B", str(project / "build"), *args],
                           capture_output=True, text=True)
        return r.returncode, " ".join((r.stdout + r.stderr).split())

    def test_only_lvgl__lvgl_compiles_lvgls_sources(self) -> None:
        """lvgl__lvgl inside ui's directory, with ui compiling only its own files: the build goes on."""
        rc, log = self.configure("sources-ok", ["main", "ui", "lvgl__lvgl"], {"lvgl__lvgl": ""},
                                 {"lvgl__lvgl": ["ui/lvgl__lvgl/src/lv_init.c", "ui/lvgl__lvgl/src/draw/lv_draw_buf.c"]},
                                 dirs={"lvgl__lvgl": "ui/lvgl__lvgl"})
        self.assertEqual(rc, 0, log)
        self.assertIn("LVGL component checked", log)

    def test_listing_lvgls_files_is_not_compiling_them(self) -> None:
        """ui listing lvgl.h of the tree it holds, a utility target listing LVGL's C files (for an IDE, say),
        or an app compiling the tree's demos: no second LVGL, so the build goes on."""
        draw_buf = "ui/lvgl__lvgl/src/draw/lv_draw_buf.c"
        for name, srcs, listed, header_only in [
                ("header", {"ui": ["ui/src/main.c", "ui/lvgl__lvgl/lvgl.h"]}, None, None),
                ("utility", {}, ["ui/lvgl__lvgl/src/lv_init.c", draw_buf], None),
                ("header-only", {"ui": ["ui/src/main.c", draw_buf]}, None, [draw_buf]),
                ("demos", {"main": ["main/src/main.c", "ui/lvgl__lvgl/demos/widgets/lv_demo_widgets.c"]}, None, None)]:
            with self.subTest(name):
                srcs["lvgl__lvgl"] = ["ui/lvgl__lvgl/src/lv_init.c"]
                rc, log = self.configure("sources-" + name, ["main", "ui", "lvgl__lvgl"], {"lvgl__lvgl": ""}, srcs,
                                         dirs={"lvgl__lvgl": "ui/lvgl__lvgl"}, listed=listed, header_only=header_only)
                self.assertEqual(rc, 0, log)
                self.assertIn("LVGL component checked", log)

    def test_lvgl_sources_handed_to_linking_targets_stop_the_build(self) -> None:
        """An interface library handing a file of the lvgl__lvgl tree to every target linking it."""
        rc, log = self.configure("sources-handed", ["main", "ui", "lvgl__lvgl"], {"lvgl__lvgl": ""},
                                 {"lvgl__lvgl": ["ui/lvgl__lvgl/src/lv_init.c"]}, dirs={"lvgl__lvgl": "ui/lvgl__lvgl"},
                                 handed=["ui/lvgl__lvgl/src/draw/lv_draw_buf.c"])
        self.assertNotEqual(rc, 0)
        self.assertIn("LVGL's sources are compiled by the target(s) lvgl_sources:", log)
        # lvgl__lvgl's own library compiles the fixed copies, but what it hands on would be the originals.
        rc, log = self.configure("sources-handed-by-lvgl", ["main", "ui", "lvgl__lvgl"], {"lvgl__lvgl": ""},
                                 {"lvgl__lvgl": ["ui/lvgl__lvgl/src/lv_init.c"]}, dirs={"lvgl__lvgl": "ui/lvgl__lvgl"},
                                 handed_by_lvgl=["ui/lvgl__lvgl/src/draw/lv_draw_buf.c"])
        self.assertNotEqual(rc, 0)
        self.assertIn("LVGL's sources are compiled by the target(s) __idf_lvgl__lvgl:", log)

    def test_without_lvgl__lvgl_an_lvgl_compiled_elsewhere_stops_the_build(self) -> None:
        """No lvgl__lvgl at all, and a component compiling an LVGL deeper than the directory check looks."""
        rc, log = self.configure("sources-no-lvgl", ["main", "ui"], {},
                                 {"ui": ["ui/src/main.c", "ui/third_party/gfx/lvgl/src/lv_init.c"]})
        self.assertNotEqual(rc, 0)
        self.assertIn("LVGL's sources are compiled by the target(s) __idf_ui:", log)
        rc, log = self.configure("sources-none", ["main", "ui"], {}, {})
        self.assertEqual(rc, 0, log)

    def test_another_target_compiling_lvgls_sources_stops_the_build(self) -> None:
        """ui compiling a file of the lvgl__lvgl tree it holds, or a component compiling an LVGL deeper
        than the directory check looks: the build stops."""
        for name, srcs, names in [
                ("parent", {"ui": ["ui/src/main.c", "ui/lvgl__lvgl/src/draw/lv_draw_buf.c"]}, "__idf_ui"),
                ("deep", {"ui": ["ui/src/main.c", "ui/third_party/gfx/lvgl/src/lv_init.c"]}, "__idf_ui")]:
            with self.subTest(name):
                srcs["lvgl__lvgl"] = ["ui/lvgl__lvgl/src/lv_init.c"]
                rc, log = self.configure("sources-" + name, ["main", "ui", "lvgl__lvgl"], {"lvgl__lvgl": ""}, srcs,
                                         dirs={"lvgl__lvgl": "ui/lvgl__lvgl"})
                self.assertNotEqual(rc, 0)
                self.assertIn(f"LVGL's sources are compiled by the target(s) {names}:", log)

    def test_lvgl_below_the_lvgl_components_top_stops_the_build(self) -> None:
        """The fixes look for LVGL's sources at lvgl__lvgl's top."""
        rc, log = self.check("deep", ["main", "lvgl__lvgl"], {"lvgl__lvgl": "lvgl"})
        self.assertNotEqual(rc, 0)
        self.assertIn("holds LVGL below its top", log)


if __name__ == "__main__":
    unittest.main()
