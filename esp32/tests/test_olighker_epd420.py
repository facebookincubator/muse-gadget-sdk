# SPDX-License-Identifier: Apache-2.0
import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


BOARD = Path(__file__).resolve().parents[1] / "main" / "boards" / "olighker-esp32-aio-01-epd420-4c-muse"


class Epd420Tests(unittest.TestCase):
    def test_ink_and_tf_paths(self):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or not shutil.which(cc[0]):
            self.skipTest("C compiler unavailable")
        with tempfile.TemporaryDirectory() as directory:
            scratch = Path(directory)
            source = scratch / "test.c"
            exe = scratch / "test.exe"
            source.write_text(r'''
#include <assert.h>
#include "ink.h"
#include "tf_path.h"

static uint16_t rgb565(unsigned r, unsigned g, unsigned b) {
    return (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3);
}

static unsigned gray_white_count(unsigned gray) {
    unsigned white = 0;
    for (unsigned y = 0; y < 16; ++y) {
        for (unsigned x = 0; x < 16; ++x) {
            unsigned ink = epd420_ink(rgb565(gray, gray, gray), x, y);
            assert(ink == INK_BLACK || ink == INK_WHITE);
            white += ink == INK_WHITE;
        }
    }
    return white;
}

int main(void) {
    for (unsigned y = 0; y < 16; ++y) {
        for (unsigned x = 0; x < 16; ++x) {
            assert(epd420_ink(0, x, y) == INK_BLACK);
            assert(epd420_ink(0xffff, x, y) == INK_WHITE);
            assert(epd420_ink(0xffe0, x, y) == INK_YELLOW);
            assert(epd420_ink(0xf800, x, y) == INK_RED);
            assert(epd420_ink(rgb565(122, 44, 51), x, y) == INK_RED);
        }
    }
    assert(gray_white_count(32) > 0);
    assert(gray_white_count(64) < gray_white_count(128));
    assert(gray_white_count(128) < gray_white_count(192));
    assert(gray_white_count(192) < 256);
    unsigned pink_red = 0, skin_black = 0;
    for (unsigned y = 0; y < 16; ++y) {
        for (unsigned x = 0; x < 16; ++x) {
            pink_red += epd420_ink(rgb565(240, 176, 192), x, y) == INK_RED;
            skin_black += epd420_ink(rgb565(224, 173, 140), x, y) == INK_BLACK;
        }
    }
    assert(pink_red < 64);
    assert(skin_black < 90);
    assert(epd420_tf_jpeg_path("photos/Sample.JPG"));
    assert(epd420_tf_jpeg_path("sample.jpeg"));
    assert(!epd420_tf_jpeg_path(""));
    assert(!epd420_tf_jpeg_path("/photos/a.jpg"));
    assert(!epd420_tf_jpeg_path("photos/../a.jpg"));
    assert(!epd420_tf_jpeg_path("photos/.. /a.jpg"));
    assert(!epd420_tf_jpeg_path("photos\\a.jpg"));
    assert(!epd420_tf_jpeg_path("0:/a.jpg"));
    assert(!epd420_tf_jpeg_path("photos//a.jpg"));
    assert(!epd420_tf_jpeg_path("a.png"));
    char long_name[EPD420_TF_PATH_MAX + 5];
    memset(long_name, 'a', sizeof(long_name));
    memcpy(long_name + sizeof(long_name) - 5, ".jpg", 5);
    assert(!epd420_tf_jpeg_path(long_name));
    return 0;
}
''', encoding="utf-8")
            subprocess.run([*cc, "-std=c11", "-D_GNU_SOURCE", "-I", str(BOARD),
                            str(source), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)
