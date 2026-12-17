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
"""Pictures are pixels, never files for LVGL, against the firmware's pinned LVGL and its lodepng:

- An app's PNG (decode_png in components/muse_apps/muse_apps_ui.c) inflates no further than the rows its header
  declares: a 1x1 PNG whose image data inflated to 64 MB was inflated whole before it was refused, outside the app's
  budget. PNGs within their rows decode as before.
- LVGL's own PNG and JPEG decoders, which take any image whose data starts with a file signature for a file whatever
  its colour format, are gone once the UI starts (lvgl_file_decoders_out in components/muse/muse_ui.c): before then a
  display.draw_file picture, or an app's image or canvas, whose first pixels spelled a PNG was decoded as one."""
from __future__ import annotations

import concurrent.futures
import os
import re
import shlex
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
APPS_UI = ROOT / "components/muse_apps/muse_apps_ui.c"
MUSE_UI = ROOT / "components/muse/muse_ui.c"
HARNESS = ROOT / "tests/picture_decoders_harness.c"
MAX_PIXELS = 466 * 466   # a 466 px screen's, as limits.image_pixels gives it
BOUNDED = 1 << 20        # LVGL's heap while a 1x1 PNG decodes: tens of KB; unbounded, its 64 MB and more

LV_CONF = """#ifndef LV_CONF_H
#define LV_CONF_H
/* The firmware's pinned LVGL with the apps overlay's PNG decoder, its heap counted by the harness. */
#define LV_USE_STDLIB_MALLOC LV_STDLIB_CUSTOM
#define LV_USE_STDLIB_STRING LV_STDLIB_CLIB
#define LV_USE_STDLIB_SPRINTF LV_STDLIB_CLIB
#define LV_USE_OS LV_OS_NONE
#define LV_USE_LOG 0
#define LV_USE_LODEPNG 1
#define LV_USE_TJPGD 0
#define LV_BUILD_EXAMPLES 0
#define LV_BUILD_DEMOS 0
#endif
"""
# Sanitized with the harness: the PNG decoder and LVGL's decoder registry. The rest of LVGL builds plain and quick.
SANITIZED = ("src/libs/lodepng/", "src/image/lv_lodepng.c", "src/image/lv_image_decoder.c", "src/image/lv_bin_decoder.c",
             "src/draw/lv_draw_buf.c")


def function(source: str, signature: str) -> str:
    start = source.index(signature)
    depth = 0
    for i in range(source.index("{", start), len(source)):
        depth += {"{": 1, "}": -1}.get(source[i], 0)
        if depth == 0:
            return source[start:i + 1]
    raise ValueError(signature)


def pinned_lvgl() -> Path:
    """An LVGL tree at the firmware's pin: a Muse build's managed component, or $GADGET_LVGL (tests/test_apps_lvgl)."""
    for d in (ROOT / "managed_components/lvgl__lvgl", os.environ.get("GADGET_LVGL")):
        if d and (Path(d) / "lvgl.h").exists():
            return Path(d)
    raise unittest.SkipTest("no pinned LVGL (a configured Muse build's managed_components/lvgl__lvgl, or GADGET_LVGL)")


# ---- PNGs --------------------------------------------------------------------------------------------------------

def chunk(kind: bytes, data: bytes) -> bytes:
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


def png(w: int, h: int, colour: int, raw: bytes, interlace: int = 0, extra: bytes = b"", level: int = 9) -> bytes:
    head = struct.pack(">IIBBBBB", w, h, 8, colour, 0, 0, interlace)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", head) + extra + chunk(b"IDAT", zlib.compress(raw, level)) +
            chunk(b"IEND", b""))


CHANNELS = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}


def scanlines(w: int, h: int, colour: int) -> int:
    """What an 8-bit, non-interlaced PNG's image data inflates to: a filter byte and its pixels' bytes a row."""
    return h * (1 + w * CHANNELS[colour])


def rgba(w: int, h: int) -> list[list[tuple[int, int, int, int]]]:
    return [[(x * 255 // max(1, w - 1), y * 255 // max(1, h - 1), (x * 7 + y * 13) & 0xFF, 255 if (x + y) % 3 else 96)
             for x in range(w)] for y in range(h)]


def rows(pixels, pick) -> bytes:
    return b"".join(b"\0" + bytes(c for p in row for c in pick(p)) for row in pixels)


def adam7(pixels, pick) -> bytes:
    h, w = len(pixels), len(pixels[0])
    out = b""
    for x0, y0, dx, dy in ((0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4), (0, 2, 2, 4), (1, 0, 2, 2),
                           (0, 1, 1, 2)):
        xs, ys = range(x0, w, dx), range(y0, h, dy)
        if xs and ys:
            out += rows([[pixels[y][x] for x in xs] for y in ys], pick)
    return out


def expected(pixels, alpha: bool) -> list[str]:
    out = []
    for row in pixels:
        for r, g, b, a in row:
            c = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)
            out.append("%04x:%02x" % (c, a) if alpha else "%04x" % c)
    return out


# ---- The harness -------------------------------------------------------------------------------------------------

class Harness:
    _built: Path | None = None
    _dir: tempfile.TemporaryDirectory | None = None

    @classmethod
    def binary(cls) -> Path:
        if cls._built:
            return cls._built
        lvgl = pinned_lvgl()
        cls._dir = tempfile.TemporaryDirectory(prefix="picture-decoders-")
        d = Path(cls._dir.name)
        (d / "lv_conf.h").write_text(LV_CONF)
        api = (ROOT / "components/muse_apps/muse_apps_api.h").read_text()
        (d / "gadget_errors.inc").write_text("".join(m.group(0) + "\n" for m in
                                                     re.finditer(r"^#define GADGET_ERR_\w+ \(-?\d+\)$", api, re.M)))
        ui = APPS_UI.read_text()
        image = ui[ui.index("/* A decoded image: RGB565"):]
        image = image[:image.index("#define IMAGE_HEAD")]
        image += re.search(r"^#define IMAGE_HEAD .*$", ui, re.M).group(0) + "\n"
        (d / "decode_png.inc").write_text("\n\n".join([
            image, function(ui, "static image_t *image_new("), function(ui, "static inline uint16_t rgb565("),
            *([function(ui, "static uint64_t png_scanlines(")] if "static uint64_t png_scanlines(" in ui else []),
            function(ui, "static int32_t decode_png(")]) + "\n")
        muse = MUSE_UI.read_text()
        out = ("static void lvgl_file_decoders_out(void) {}   /* none in muse_ui.c: LVGL's decoders stay */"
               if "static void lvgl_file_decoders_out(" not in muse else
               function(muse, "static void lvgl_file_decoders_out("))
        (d / "decoders_out.inc").write_text(out + "\n")
        cc = shlex.split(os.environ.get("CC", "cc"))
        san = sanitizer_flags()
        flags = ["-std=gnu11", "-g", "-DLV_CONF_INCLUDE_SIMPLE", f"-I{d}", f"-I{lvgl}"]
        sources = sorted(p for p in (lvgl / "src").rglob("*.c"))
        objs = d / "obj"
        objs.mkdir()

        def compile_one(i_src):
            i, src = i_src
            obj = objs / f"{i}.o"
            rel = src.relative_to(lvgl).as_posix()
            extra = ["-O1", *san] if rel.startswith(SANITIZED) else ["-O0"]
            r = subprocess.run([*cc, *flags, *extra, "-w", "-c", str(src), "-o", str(obj)], capture_output=True,
                               text=True)
            return obj, r

        with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 2) as pool:
            built = list(pool.map(compile_one, enumerate(sources)))
        for obj, r in built:
            if r.returncode:
                raise AssertionError("LVGL didn't build: " + r.stderr[-2000:])
        exe = d / "picture_decoders"
        r = subprocess.run([*cc, *flags, "-O1", *san, "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                            str(HARNESS), *(str(o) for o, _ in built), "-lm", "-o", str(exe)],
                           capture_output=True, text=True)
        if r.returncode:
            raise AssertionError("the harness didn't build: " + r.stderr[-3000:])
        cls._built = exe
        return exe

    @classmethod
    def run(cls, *args: str) -> str:
        r = subprocess.run([str(cls.binary()), *args], capture_output=True, text=True, timeout=300,
                           env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                                "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"})
        if r.returncode:
            raise AssertionError(f"harness {args} exited {r.returncode}: {r.stderr[-3000:]}")
        return r.stdout

    @classmethod
    def decode(cls, data: bytes) -> dict:
        with tempfile.NamedTemporaryFile(suffix=".png") as f:
            f.write(data)
            f.flush()
            lines = [line for line in cls.run("png", f.name, str(MAX_PIXELS)).splitlines()
                     if not line.startswith("I ")]   # the UI's log lines
        out = {"rc": int(lines[0].split()[1]), "peak": int(lines[1].split()[1]), "pixels": []}
        if len(lines) > 2:
            _, w, h, alpha = lines[2].split()
            out.update(w=int(w), h=int(h), alpha=alpha == "1", pixels=lines[3:])
        return out


class PngInflate(unittest.TestCase):
    def test_a_png_whose_data_inflates_past_its_rows_is_refused_in_bounded_memory(self) -> None:
        bomb = png(1, 1, 6, b"\0" * (64 << 20))
        self.assertLess(len(bomb), 70_000)   # the 65 KB file
        got = Harness.decode(bomb)
        self.assertNotEqual(got["rc"], 0)
        self.assertEqual(got["pixels"], [])
        self.assertLess(got["peak"], BOUNDED, "LVGL's heap held %d bytes for a 1x1 PNG" % got["peak"])

    def test_the_inflate_stops_at_the_header_s_own_scanlines(self) -> None:
        """A tall, narrow grey PNG was allowed 4 bytes a pixel and 16 a row (10 times its scanlines) before it was
        refused. Whatever the colour type and however its data is coded (deflate's stored blocks too), a refused
        PNG takes no more than its own image data and 1.5 x (its scanlines + one 64 KB block) (lodepng stops after
        the block that passes the cap, its buffer grown by half each time it fills), plus LVGL's own few KB."""
        tall = 0xFFFF
        for name, (w, h, colour, inflated, level) in {
            "tall grey, 8 times its scanlines": (1, tall, 0, scanlines(1, tall, 0) * 8, 9),
            "tall grey and alpha, 4 times": (1, tall // 2, 4, scanlines(1, tall // 2, 4) * 4, 9),
            "wide RGBA, stored blocks just past": (466, 300, 6, scanlines(466, 300, 6) + 2 * 65535, 0),
            "tall grey, stored, 4 times": (1, tall, 0, scanlines(1, tall, 0) * 4, 0),
        }.items():
            with self.subTest(name):
                data = png(w, h, colour, b"\0" * inflated, level=level)
                got = Harness.decode(data)
                self.assertNotEqual(got["rc"], 0)
                self.assertEqual(got["pixels"], [])
                bound = len(data) + (scanlines(w, h, colour) + 65535) * 3 // 2 + 64 * 1024
                self.assertLess(got["peak"], bound, "LVGL's heap held %d bytes" % got["peak"])

    def test_pngs_within_their_rows_decode_as_before(self) -> None:
        for name, (w, h, colour, interlace, pick) in {
            "RGBA": (16, 16, 6, 0, lambda p: p),
            "RGB": (13, 7, 2, 0, lambda p: p[:3]),
            "grey and alpha": (9, 5, 4, 0, lambda p: (p[0], p[3])),
            "Adam7 RGBA, odd sizes": (37, 23, 6, 1, lambda p: p),
            "Adam7 RGBA, one pixel": (1, 1, 6, 1, lambda p: p),
            "Adam7 RGB, a screen's width": (466, 9, 2, 1, lambda p: p[:3]),
            "Adam7 grey and alpha, tall": (3, 301, 4, 1, lambda p: (p[0], p[3])),
            "grey and alpha, as tall as a PNG goes": (1, 0xFFFF, 4, 0, lambda p: (p[0], p[3])),
        }.items():
            with self.subTest(name):
                pixels = rgba(w, h)
                if colour == 4:
                    pixels = [[(p[0], p[0], p[0], p[3]) for p in row] for row in pixels]
                elif colour == 2:
                    pixels = [[(*p[:3], 255) for p in row] for row in pixels]
                raw = adam7(pixels, pick) if interlace else rows(pixels, pick)
                got = Harness.decode(png(w, h, colour, raw, interlace))
                self.assertEqual(got["rc"], 0)
                alpha = any(p[3] != 255 for row in pixels for p in row)
                self.assertEqual((got["w"], got["h"], got["alpha"]), (w, h, alpha))
                self.assertEqual(got["pixels"], expected(pixels, alpha))

    def test_a_palette_png_decodes_as_before(self) -> None:
        palette = [(255, 0, 0), (0, 255, 0), (0, 0, 255), (250, 250, 10)]
        idx = [[(x + y) % 4 for x in range(11)] for y in range(6)]
        data = png(11, 6, 3, b"".join(b"\0" + bytes(row) for row in idx),
                   extra=chunk(b"PLTE", bytes(c for p in palette for c in p)))
        got = Harness.decode(data)
        self.assertEqual(got["rc"], 0)
        self.assertEqual(got["pixels"], expected([[(*palette[i], 255) for i in row] for row in idx], False))


class FileDecoders(unittest.TestCase):
    def test_lvgl_s_file_decoders_are_gone_once_the_ui_starts(self) -> None:
        """An RGB565 picture whose first pixels spell a PNG went to LVGL's lodepng, which decoded its bytes."""
        lines = Harness.run("decoders").splitlines()
        field = {line.split()[0]: line.split()[1:] for line in lines if line.split()}
        before_cf, after_cf = [line.split()[1] for line in lines if line.startswith("taken_as ")]
        rgb565, argb8888 = field["rgb565"][0], field["rgb565"][2]
        self.assertIn("LODEPNG", field["registered"])   # the apps overlay's LVGL, as lv_init leaves it
        self.assertEqual(before_cf, argb8888)   # taken for a PNG file
        self.assertNotIn("LODEPNG", field["after"])
        self.assertNotIn("TJPGD", field["after"])
        self.assertIn("BIN", field["after"])   # LVGL's own pixel formats stay
        self.assertEqual(after_cf, rgb565)   # the pixels they are

    def test_the_ui_takes_them_out_before_it_draws_anything(self) -> None:
        start = function(MUSE_UI.read_text(), "esp_err_t muse_ui_start(")
        self.assertIn("lvgl_file_decoders_out();", start)
        out = start.index("lvgl_file_decoders_out();")
        self.assertLess(start.index("muse_board->display_start("), out)
        self.assertLess(start.index("muse_board->display_lock(-1);"), out)
        self.assertLess(out, start.index("build_screen();"))
        self.assertLess(out, start.index("muse_board->display_unlock();"))
        decoders = function(MUSE_UI.read_text(), "static void lvgl_file_decoders_out(")
        self.assertIn('!strcmp(d->name, "LODEPNG") || !strcmp(d->name, "TJPGD")', decoders)
        self.assertIn("lv_image_decoder_delete(d);", decoders)


if __name__ == "__main__":
    unittest.main()
