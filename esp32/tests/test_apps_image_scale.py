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
"""An app shrinking a large image must not make LVGL read outside it.

LVGL 9.6 walks a transformed image's source row with `(step * x) >> 8` in
int32_t, while working out in int64_t which part of the row is inside the
source. A heavy downscale of a large image overflows that step and the
renderer reads elsewhere: a 1024x8 image at 1% reads about 120 KB before the
image (shown with AddressSanitizer against LVGL 9.6; LVGL 9.5 took the
coordinate from the destination's width and did not overflow). muse_apps_ui.c
keeps every scale it hands LVGL inside that arithmetic, whatever the app asks
for, and leaves the scales it can walk alone.
"""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
UI = ROOT / "components/muse_apps/muse_apps_ui.c"
INT32_MAX = 2**31 - 1


def function(text, signature):
    i = text.index(signature)
    return text[i:text.index("\n}\n", i) + 3]


def worst_step_product(extent, scale):
    """The largest product LVGL's row walk forms for this source and scale."""
    return (65536 * 256 // scale) * extent


class ImageScale(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shutil.which("cc") or shutil.which("clang")
        if not cc:
            raise unittest.SkipTest("no C compiler")
        cls.tmp = Path(tempfile.mkdtemp(prefix="image_scale_"))
        src = cls.tmp / "image_scale_floor.c"
        src.write_text("#include <stdint.h>\n"
                       + function(UI.read_text(), "static uint32_t image_scale_floor(")
                       .replace("static uint32_t", "uint32_t", 1))
        exe = cls.tmp / "harness"
        subprocess.run([cc, "-O1", "-g", "-fsanitize=undefined", "-fno-sanitize-recover=all", str(src),
                        str(ROOT / "tests/image_scale_harness.c"), "-o", str(exe)], check=True)
        out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout
        cls.rows = [(int(a), int(b), int(c), ok) for a, b, c, ok in
                    (line.split() for line in out.splitlines())]

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_no_scale_reaches_lvgl_that_it_cannot_walk(self):
        bad = [r for r in self.rows if r[3] != "ok"]
        self.assertEqual(bad, [], f"scales that overflow LVGL's row walk: {bad}")

    def test_a_scale_is_raised_only_when_it_has_to_be(self):
        raised = [(extent, asked, used) for extent, asked, used, _ in self.rows if used != asked]
        self.assertTrue(raised, "nothing was raised: the harness no longer covers an overflowing scale")
        for extent, asked, used in raised:
            self.assertGreater(worst_step_product(extent, asked), INT32_MAX,
                               f"{extent} px at scale {asked} was raised to {used} without needing it")
        for extent, asked, used, _ in self.rows:
            if used == asked:
                self.assertLessEqual(worst_step_product(extent, asked), INT32_MAX,
                                     f"{extent} px at scale {asked} reached LVGL unchanged")

    def test_the_image_scale_command_goes_through_it(self):
        text = UI.read_text()
        i = text.index("    case GADGET_P_IMAGE_SCALE: {")
        setter = text[i:text.index("\n    case ", i + 1)]
        self.assertIn("image_scale_floor(", setter)
        self.assertRegex(setter, r"lv_image_set_scale\([^;]*floor")


if __name__ == "__main__":
    unittest.main()
