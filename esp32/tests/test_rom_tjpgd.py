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
"""One global TJpgDec per image, the ROM's (cmake/rom_tjpgd.cmake). The face, display.draw_url and the Watcher's camera
decode through rom/tjpgd.h; a second TJpgDec linked in (LVGL's, CONFIG_LV_USE_TJPGD) replaces the ROM's
jd_prepare/jd_decomp for all of them with another JDEC layout, and the first face picture crashes the gadget. Apps decode
with their own copy of LVGL's under private names (components/muse_apps/muse_apps_tjpgd.c)."""
from __future__ import annotations

import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_mg_face as face  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
CMAKE = ROOT / "cmake"
APPS = ROOT / "components/muse_apps"


def cmake() -> str:
    exe = shutil.which("cmake")
    if not exe:
        raise unittest.SkipTest("cmake not found")
    return exe


class Profiles(unittest.TestCase):
    def test_no_overlay_turns_on_lvgl_tjpgd(self) -> None:
        on = [p.name for p in sorted((ROOT / "devices").glob("sdkconfig.*"))
              if "CONFIG_LV_USE_TJPGD=y" in p.read_text().splitlines()]
        self.assertEqual(on, [])


class ConfigureGuard(unittest.TestCase):
    def run_guard(self, settings: dict[str, str]) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory(prefix="tjpgd-") as d:
            script = Path(d) / "guard.cmake"
            script.write_text("".join(f"set({k} {v})\n" for k, v in settings.items()) +
                              f'include("{CMAKE / "rom_tjpgd.cmake"}")\n')
            return subprocess.run([cmake(), "-P", str(script)], text=True, capture_output=True)

    def test_lvgl_tjpgd_beside_the_rom_decoder_is_refused(self) -> None:
        r = self.run_guard({"CONFIG_ESP_ROM_HAS_JPEG_DECODE": "y", "CONFIG_LV_USE_TJPGD": "y"})
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("CONFIG_LV_USE_TJPGD", r.stderr)

    def test_lvgl_tjpgd_where_nothing_uses_the_rom_header_is_allowed(self) -> None:
        # The P4: no ROM decoder, display.draw_url on the JPEG peripheral, no face.
        self.assertEqual(self.run_guard({"CONFIG_LV_USE_TJPGD": "y", "CONFIG_SOC_JPEG_DECODE_SUPPORTED": "y"})
                         .returncode, 0)

    def test_lvgl_tjpgd_beside_a_rom_header_image_fetch_is_refused(self) -> None:
        # No ROM decoder and no JPEG peripheral: display.draw_url decodes through rom/tjpgd.h.
        self.assertNotEqual(self.run_guard({"CONFIG_LV_USE_TJPGD": "y"}).returncode, 0)

    def test_lvgl_tjpgd_beside_the_face_is_refused(self) -> None:
        r = self.run_guard({"CONFIG_LV_USE_TJPGD": "y", "CONFIG_SOC_JPEG_DECODE_SUPPORTED": "y",
                            "CONFIG_MUSE_AVATAR_FACE": "y"})
        self.assertNotEqual(r.returncode, 0)

    def test_every_build_of_main_runs_the_check(self) -> None:
        # main/CMakeLists.txt, not only the app's project file: a product builds main through cmake/project.cmake.
        self.assertIn('include("${CMAKE_CURRENT_LIST_DIR}/../cmake/rom_tjpgd.cmake")',
                      (ROOT / "main/CMakeLists.txt").read_text())


class LinkCheckWiring(unittest.TestCase):
    """A component including rom_tjpgd.cmake (as main does) gets the image checked once project() has made it."""

    def build(self, symbols: str) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory(prefix="tjpgd-") as name:
            d = Path(name)
            nm = d / "nm"
            nm.write_text("#!/bin/sh\ncat <<'X'\n" + symbols + "X\n")
            nm.chmod(0o755)
            (d / "main").mkdir()
            (d / "main/CMakeLists.txt").write_text(f'include("{CMAKE / "rom_tjpgd.cmake"}")\n')
            (d / "image.c").write_text("int main(void) { return 0; }\n")
            (d / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.19)\nproject(image C)\n"
                f'set(CONFIG_ESP_ROM_HAS_JPEG_DECODE y)\nset(CMAKE_NM "{nm}")\n'
                "add_subdirectory(main)\nadd_executable(image.elf image.c)\n")
            r = subprocess.run([cmake(), "-S", str(d), "-B", str(d / "build")], text=True, capture_output=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            return subprocess.run([cmake(), "--build", str(d / "build")], text=True, capture_output=True)

    def test_an_image_linking_another_tjpgd_fails_its_build(self) -> None:
        r = self.build("4215b974 T jd_prepare\n")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("defines its own TJpgDec", " ".join((r.stdout + r.stderr).split()))   # (CMake wraps it)

    def test_an_image_on_the_rom_decoder_builds(self) -> None:
        r = self.build("40000858 A jd_prepare\n")
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


class LinkCheck(unittest.TestCase):
    def check(self, symbols: str) -> subprocess.CompletedProcess:
        with tempfile.TemporaryDirectory(prefix="tjpgd-") as d:
            nm = Path(d) / "nm"
            nm.write_text("#!/bin/sh\ncat <<'X'\n" + symbols + "X\n")
            nm.chmod(0o755)
            return subprocess.run([cmake(), f"-DNM={nm}", f"-DELF={d}/image.elf", "-P",
                                   str(CMAKE / "check_rom_tjpgd.cmake")], text=True, capture_output=True)

    def test_an_image_linking_another_tjpgd_fails(self) -> None:
        r = self.check("4215b974 T jd_prepare\n4215beb4 T jd_decomp\n420a3da8 t face_in\n")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("jd_", r.stderr)

    def test_an_image_on_the_rom_decoder_passes(self) -> None:
        self.assertEqual(self.check("40000858 A jd_prepare\n40000864 A jd_decomp\n").returncode, 0)

    def test_an_image_without_a_decoder_passes(self) -> None:
        self.assertEqual(self.check("420a3da8 t face_in\n").returncode, 0)


def pinned_lvgl() -> Path:
    """An LVGL tree at the firmware's pin: a Muse build's managed component, or $GADGET_LVGL (tests/test_apps_lvgl)."""
    for d in (ROOT / "managed_components/lvgl__lvgl", os.environ.get("GADGET_LVGL")):
        if d and (Path(d) / "src/libs/tjpgd/tjpgd.c").exists():
            return Path(d)
    raise unittest.SkipTest("no pinned LVGL (a configured Muse build's managed_components/lvgl__lvgl, or GADGET_LVGL)")


def lvgl_tjpgd(d: Path) -> Path:
    """LVGL's TJpgDec files under d/src, beside a stand-in for the rest of LVGL's headers."""
    src = pinned_lvgl() / "src/libs/tjpgd"
    dst = d / "src/libs/tjpgd"
    dst.mkdir(parents=True)
    for name in ("tjpgd.c", "tjpgd.h", "tjpgdcnf.h"):
        shutil.copy(src / name, dst / name)
    (d / "src/lvgl_public.h").write_text("#pragma once\n#define LV_STDINT_INCLUDE <stdint.h>\n"
                                          "#ifndef LV_USE_TJPGD\n#define LV_USE_TJPGD 0\n#endif\n")
    return d


APPS_JPEG_PRELUDE = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "muse_apps_tjpgd.h"

#define JPEG_POOL 4096
#define MALLOC_CAP_SPIRAM 0
#define MALLOC_CAP_8BIT 0
enum { GADGET_ERR_ARG = -1, GADGET_ERR_NO_MEMORY = -2 };
typedef struct {
    struct { const uint8_t *data; } dsc;
} image_t;
static void *heap_caps_malloc(size_t n, int caps) { (void)caps; return malloc(n); }
static void heap_caps_free(void *p) { free(p); }
static image_t *image_new(uint32_t w, uint32_t h, bool alpha)
{
    (void)alpha;
    image_t *img = malloc(sizeof(image_t) + (size_t)w * h * 2);
    if (img) img->dsc.data = (const uint8_t *)(img + 1);
    return img;
}

@RGB565@

@JPEG@
"""

DECODE_HARNESS = APPS_JPEG_PRELUDE + r"""
#include <jpeglib.h>

/* A 96x64 greyscale baseline JPEG (one component), made here. */
static unsigned long grey_jpeg(uint8_t **out)
{
    struct jpeg_compress_struct c;
    struct jpeg_error_mgr e;
    c.err = jpeg_std_error(&e);
    jpeg_create_compress(&c);
    *out = NULL;
    unsigned long len = 0;
    jpeg_mem_dest(&c, out, &len);
    c.image_width = 96;
    c.image_height = 64;
    c.input_components = 1;
    c.in_color_space = JCS_GRAYSCALE;
    jpeg_set_defaults(&c);
    jpeg_set_quality(&c, 90, TRUE);
    jpeg_start_compress(&c, TRUE);
    uint8_t row[96];
    while (c.next_scanline < c.image_height) {
        for (unsigned x = 0; x < 96; x++) row[x] = (uint8_t)((x * 255 / 95 + c.next_scanline * 2) & 0xFF);
        uint8_t *rows[1] = { row };
        jpeg_write_scanlines(&c, rows, 1);
    }
    jpeg_finish_compress(&c);
    jpeg_destroy_compress(&c);
    return len;
}

static int near(int a, int b, int slack) { return abs(a - b) <= slack; }

int main(int argc, char **argv)
{
    static uint8_t file[1 << 20];
    uint8_t *data = file;
    size_t len;
    uint8_t *made = NULL;
    if (argc > 1) {
        FILE *f = fopen(argv[1], "rb");
        len = fread(file, 1, sizeof(file), f);
        fclose(f);
    } else {
        len = grey_jpeg(&made);
        data = made;
    }
    image_t *img = NULL;
    int32_t rc = decode_jpeg(data, len, 1 << 20, &img);
    if (rc != 0 || !img) {
        printf("FAIL decode %d\n", (int)rc);
        return 1;
    }
    struct jpeg_decompress_struct c;
    struct jpeg_error_mgr e;
    c.err = jpeg_std_error(&e);
    jpeg_create_decompress(&c);
    jpeg_mem_src(&c, data, (unsigned long)len);
    jpeg_read_header(&c, TRUE);
    c.out_color_space = JCS_RGB;
    c.do_fancy_upsampling = FALSE;   /* chroma as TJpgDec spreads it: each sample over its block */
    jpeg_start_decompress(&c);
    unsigned w = c.output_width;
    uint8_t *row = malloc((size_t)w * 3);
    const uint16_t *px = (const uint16_t *)img->dsc.data;
    unsigned off = 0, n = 0, colourful = 0;
    while (c.output_scanline < c.output_height) {
        unsigned y = c.output_scanline;
        jpeg_read_scanlines(&c, &row, 1);
        for (unsigned x = 0; x < w; x++, n++) {
            const uint8_t *p = row + x * 3;
            uint16_t v = px[(size_t)y * w + x];
            /* Another IDCT than libjpeg's: a step or two of RGB565 apart, never R and B swapped. */
            off += !(near(v >> 11, p[0] >> 3, 2) && near((v >> 5) & 0x3F, p[1] >> 2, 4) && near(v & 0x1F, p[2] >> 3, 2));
            colourful += (p[0] >> 3) != (p[2] >> 3);
        }
    }
    jpeg_finish_decompress(&c);
    jpeg_destroy_decompress(&c);
    free(row);
    free(img);
    free(made);
    printf("decoded %u px, %u off, %u colourful\n", n, off, colourful);
    return 0;
}
"""

CLIP_HARNESS = APPS_JPEG_PRELUDE + r"""
/* A decoder that says 8x8 and then hands over a 16x8 block (the private names, as muse_apps_tjpgd.h gives them). */
JRESULT jd_prepare(JDEC *jd, size_t (*infunc)(JDEC *, uint8_t *, size_t), void *pool, size_t sz_pool, void *dev)
{
    (void)infunc; (void)pool; (void)sz_pool;
    jd->device = dev;
    jd->width = 8;
    jd->height = 8;
    return JDR_OK;
}

JRESULT jd_decomp(JDEC *jd, int (*outfunc)(JDEC *, void *, JRECT *), uint8_t scale)
{
    (void)scale;
    static uint8_t rgb[16 * 8 * 3];
    memset(rgb, 0xFF, sizeof(rgb));
    JRECT r = { .left = 0, .right = 15, .top = 0, .bottom = 7 };
    return outfunc(jd, rgb, &r) ? JDR_OK : JDR_INTR;
}

int main(void)
{
    static const uint8_t data[] = { 0xFF, 0xD8, 0xFF, 0xD9 };
    image_t *img = NULL;
    int32_t rc = decode_jpeg(data, sizeof(data), 1 << 20, &img);
    printf("%s rc %d\n", rc != 0 && !img ? "clip ok" : "FAIL", (int)rc);
    free(img);
    return 0;
}
"""


class AppsJpeg(unittest.TestCase):
    """Apps' ui_image_load decodes JPEG with LVGL's TJpgDec under private names, as before LVGL's own copy went off."""

    def harness(self, d: Path, template: str) -> Path:
        ui = (ROOT / "components/muse_apps/muse_apps_ui.c").read_text()
        start = ui.index("typedef struct {\n    const uint8_t *data;\n    size_t len, at;")
        end = ui.index("\n#endif\n\n/* A PNG or JPEG file into a new image")
        h = d / "h.c"
        h.write_text(template.replace("@RGB565@", face.function(ui, "static inline uint16_t rgb565("))
                     .replace("@JPEG@", ui[start:end]))
        return h

    def decode(self, args: list[str]) -> tuple[int, int, int]:
        """Pixels decoded, how many are off libjpeg's by more than a couple of RGB565 steps, and how many are coloured."""
        with tempfile.TemporaryDirectory(prefix="tjpgd-") as name:
            d = lvgl_tjpgd(Path(name))
            out = face.compile_and_run(self, [self.harness(d, DECODE_HARNESS), APPS / "muse_apps_tjpgd.c"], args,
                                       extra=face.libjpeg_flags(), includes=[d, APPS])
        m = re.search(r"decoded (\d+) px, (\d+) off, (\d+) colourful", out)
        self.assertIsNotNone(m, out)
        return int(m[1]), int(m[2]), int(m[3])

    def test_a_greyscale_jpeg_decodes(self) -> None:
        n, off, _ = self.decode([])
        self.assertEqual((n, off), (96 * 64, 0))

    def test_a_colour_jpeg_decodes_in_its_colours(self) -> None:
        # Another IDCT than libjpeg's rounds a rare pixel further; R and B swapped would put most of them off.
        n, off, colourful = self.decode([str(face.VECTORS / "synthetic_480.jpg")])
        self.assertGreater(colourful, n // 2)
        self.assertLessEqual(off, n // 1000)

    def test_a_block_outside_the_image_stops_the_decode(self) -> None:
        with tempfile.TemporaryDirectory(prefix="tjpgd-") as name:
            d = lvgl_tjpgd(Path(name))
            out = face.compile_and_run(self, [self.harness(d, CLIP_HARNESS)], includes=[d, APPS])
        self.assertIn("clip ok", out)

    def test_the_private_copy_defines_no_global_decoder(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        with tempfile.TemporaryDirectory(prefix="tjpgd-") as name:
            d = lvgl_tjpgd(Path(name))
            obj = d / "tjpgd.o"
            r = subprocess.run([*cc, "-std=c11", "-c", f"-I{d}", f"-I{APPS}", str(APPS / "muse_apps_tjpgd.c"),
                                "-o", str(obj)], text=True, capture_output=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            nm = subprocess.run(["nm", "-g", str(obj)], text=True, capture_output=True)
            self.assertEqual(nm.returncode, 0, nm.stderr)
        # Defined globals only (not U); Mach-O names carry a leading underscore.
        names = {line.split()[-1].removeprefix("_") if sys.platform == "darwin" else line.split()[-1]
                 for line in nm.stdout.splitlines() if len(line.split()) == 3 and line.split()[1] != "U"}
        self.assertIn("muse_apps_jd_prepare", names)
        self.assertIn("muse_apps_jd_decomp", names)
        self.assertEqual({n for n in names if n.startswith("jd_")}, set())


if __name__ == "__main__":
    unittest.main()
