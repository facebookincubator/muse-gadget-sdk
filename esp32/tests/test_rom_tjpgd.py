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
"""One TJpgDec per image, the ROM's (cmake/rom_tjpgd.cmake). The face, display.draw_url, the Watcher's camera and
apps decode through rom/tjpgd.h; a second TJpgDec linked in (LVGL's, CONFIG_LV_USE_TJPGD) replaces the ROM's
jd_prepare/jd_decomp for all of them with another JDEC layout, and the first face picture crashes the gadget."""
from __future__ import annotations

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


APPS_JPEG_HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jpeglib.h>

#include "rom/tjpgd.h"

#define APPS_JPEG_ROM 1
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

int main(int argc, char **argv)
{
    (void)argc;
    FILE *f = fopen(argv[1], "rb");
    static uint8_t data[1 << 20];
    size_t len = fread(data, 1, sizeof(data), f);
    fclose(f);
    image_t *img = NULL;
    if (decode_jpeg(data, len, 1 << 20, &img) != 0 || !img) {
        printf("FAIL decode\n");
        return 1;
    }
    struct jpeg_decompress_struct c;
    struct jpeg_error_mgr e;
    c.err = jpeg_std_error(&e);
    jpeg_create_decompress(&c);
    jpeg_mem_src(&c, data, (unsigned long)len);
    jpeg_read_header(&c, TRUE);
    c.out_color_space = JCS_RGB;
    jpeg_start_decompress(&c);
    unsigned w = c.output_width;
    uint8_t *row = malloc((size_t)w * 3);
    const uint16_t *px = (const uint16_t *)img->dsc.data;
    unsigned bad = 0, colourful = 0;
    while (c.output_scanline < c.output_height) {
        unsigned y = c.output_scanline;
        jpeg_read_scanlines(&c, &row, 1);
        for (unsigned x = 0; x < w; x++) {
            const uint8_t *p = row + x * 3;
            bad += px[(size_t)y * w + x] != rgb565(p[0], p[1], p[2]);
            colourful += (p[0] >> 3) != (p[2] >> 3);
        }
    }
    jpeg_finish_decompress(&c);
    jpeg_destroy_decompress(&c);
    free(row);
    free(img);
    printf("%s %u bad, %u colourful\n", bad || !colourful ? "FAIL" : "apps jpeg ok", bad, colourful);
    return bad || !colourful;
}
"""


CLIP_HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rom/tjpgd.h"

#define APPS_JPEG_ROM 1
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

/* A decoder that says 8x8 and then hands over a 16x8 block. */
JRESULT jd_prepare(JDEC *jd, UINT (*infunc)(JDEC *, BYTE *, UINT), void *pool, UINT sz_pool, void *dev)
{
    (void)infunc; (void)pool; (void)sz_pool;
    jd->device = dev;
    jd->width = 8;
    jd->height = 8;
    return JDR_OK;
}

JRESULT jd_decomp(JDEC *jd, UINT (*outfunc)(JDEC *, void *, JRECT *), BYTE scale)
{
    (void)scale;
    static uint8_t rgb[16 * 8 * 3];
    memset(rgb, 0xFF, sizeof(rgb));
    JRECT r = { .left = 0, .right = 15, .top = 0, .bottom = 7 };
    return outfunc(jd, rgb, &r) ? JDR_OK : JDR_INTR;
}

@RGB565@

@JPEG@

int main(void)
{
    static const uint8_t data[] = { 0xFF, 0xD8, 0xFF, 0xD9 };
    image_t *img = NULL;
    int32_t rc = decode_jpeg(data, sizeof(data), 1 << 20, &img);
    printf("%s rc %d img %p\n", rc != 0 && !img ? "clip ok" : "FAIL", (int)rc, (void *)img);
    free(img);
    return 0;
}
"""


class AppsJpegOnTheRom(unittest.TestCase):
    def jpeg_source(self) -> tuple[str, str]:
        ui = (ROOT / "components/muse_apps/muse_apps_ui.c").read_text()
        start = ui.index("typedef struct {\n    const uint8_t *data;\n    size_t len, at;")
        end = ui.index("\n#endif\n\n/* A PNG or JPEG file into a new image")
        return face.function(ui, "static inline uint16_t rgb565("), ui[start:end]

    def test_a_block_outside_the_image_stops_the_decode(self) -> None:
        rgb565, jpeg = self.jpeg_source()
        harness = CLIP_HARNESS.replace("@RGB565@", rgb565).replace("@JPEG@", jpeg)
        with tempfile.TemporaryDirectory(prefix="tjpgd-") as d:
            h = Path(d) / "h.c"
            h.write_text(harness)
            out = face.compile_and_run(self, [h], includes=[face.FACE_FAKES])
        self.assertIn("clip ok", out)

    def test_apps_decode_a_jpeg_in_its_colours_through_the_rom_decoder(self) -> None:
        rgb565, jpeg = self.jpeg_source()
        harness = APPS_JPEG_HARNESS.replace("@RGB565@", rgb565).replace("@JPEG@", jpeg)
        with tempfile.TemporaryDirectory(prefix="tjpgd-") as d:
            h = Path(d) / "h.c"
            h.write_text(harness)
            out = face.compile_and_run(self, [h, face.FACE_FAKES / "tjpgd_libjpeg.c"],
                                       [str(face.VECTORS / "synthetic_480.jpg")], extra=face.libjpeg_flags(),
                                       includes=[face.FACE_FAKES])
        self.assertIn("apps jpeg ok", out)


if __name__ == "__main__":
    unittest.main()
