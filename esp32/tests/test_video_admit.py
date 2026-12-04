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
"""Whether an H.264 stream fits (components/muse/muse_video_admit.h, as
muse_video.c's decode task asks before either band's decoder takes its
pictures): from each band's own sequence parameter set, its reference frames
and what the real decoder then allocates (tinyh264 through muse_vdec.c, its
allocations counted)."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_video_untrusted import band, idr, pps, sps  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
TINY = ROOT.parent / "xplat/tinyh264/src"
MUSE = ROOT / "components/muse"
RESERVE = 512 * 1024   # muse_video.c's VIDEO_RESERVE
MAX_REFS = 4           # muse_video.c's VIDEO_MAX_REFS

HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "muse_video_admit.h"
#include "muse_vstream.h"

/* tinyh264's allocations (TINYH264_CUSTOM_ALLOC), counted: now and the most
 * at once; past g_cap (0: none) they fail. */
static size_t g_now, g_peak, g_cap;
void *tinyh264_alloc(size_t n)
{
    if (g_cap && g_now + n > g_cap) return NULL;
    size_t *p = malloc(n + 16);
    if (!p) return NULL;
    *p = n;
    g_now += n;
    if (g_now > g_peak) g_peak = g_now;
    return (char *)p + 16;
}
void *tinyh264_alloc_hot(size_t n) { return tinyh264_alloc(n); }
void tinyh264_free(void *q)
{
    if (!q) return;
    size_t *p = (size_t *)((char *)q - 16);
    g_now -= *p;
    free(p);
}

static uint8_t *load(const char *path, uint32_t *len)
{
    *len = 0;
    if (!strcmp(path, "-")) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) exit(2);
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)n ? (size_t)n : 1);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) exit(2);
    fclose(f);
    *len = (uint32_t)n;
    return b;
}

int main(int argc, char **argv)
{
    static const char *names[] = { "none", "ok", "refs", "memory" };
    if (argc >= 7 && !strcmp(argv[1], "admit")) {
        /* admit MAX_REFS FREE RESERVE TOP BOTTOM|- [TOP BOTTOM|-]...: access units of one stream in turn,
         * PSRAM free less what the stream was admitted for so far */
        size_t admitted[2] = { 0, 0 }, free0 = (size_t)strtoull(argv[3], NULL, 10);
        for (int i = 5; i + 1 < argc; i += 2) {
            uint32_t l0, l1;
            uint8_t *a0 = load(argv[i], &l0), *a1 = load(argv[i + 1], &l1);
            muse_vadmit_info_t info;
            size_t used = admitted[0] + admitted[1];
            muse_vadmit_t v = muse_video_admit(a0, l0, a1, l1, (unsigned)atoi(argv[2]), admitted,
                                               free0 > used ? free0 - used : 0, (size_t)strtoull(argv[4], NULL, 10), &info);
            printf("%s %u %zu\n", names[v], info.refs, info.need);
            free(a0);
            free(a1);
        }
        return 0;
    }
    if (argc == 6 && !strcmp(argv[1], "peak")) {
        /* peak MAX_W MAX_H FILE CAP: opens a decoder and decodes it; its result, tinyh264's peak bytes from
         * before the open, and whether it said no memory */
        uint32_t len;
        uint8_t *au = load(argv[4], &len);
        g_cap = (size_t)strtoull(argv[5], NULL, 10);
        size_t base = g_now;
        g_peak = g_now;
        muse_vdec_t *d = muse_vdec_open(MUSE_VIDEO_CODEC_H264, atoi(argv[2]), atoi(argv[3]));
        if (!d) return 2;
        muse_pic_t pic;
        muse_vdec_result_t rc = muse_vdec_decode(d, au, len, &pic);
        printf("%d %zu %d\n", (int)rc, g_peak - base, muse_vdec_no_memory(d) ? 1 : 0);
        muse_vdec_close(d);
        return 0;
    }
    return 2;
}
"""


class VideoAdmit(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmpd = tempfile.TemporaryDirectory(prefix="video-admit-")
        cls.tmp = Path(cls.tmpd.name)
        cc = shlex.split(os.environ.get("CC", "cc"))
        alloc = ["-DTINYH264_CUSTOM_ALLOC=1"]
        objs = []
        for i, src in enumerate(sorted(TINY.glob("*.c"))):   # vendored: its own style
            obj = cls.tmp / f"t{i}.o"
            r = subprocess.run([*cc, "-std=c11", "-O1", "-g", "-w", *alloc, "-I", str(TINY), "-c", str(src), "-o",
                                str(obj)], capture_output=True, text=True)
            if r.returncode:
                raise AssertionError(r.stdout + r.stderr)
            objs.append(str(obj))
        inc = ["-I", str(MUSE), "-I", str(ROOT / "components/muse_vstream/include"), "-I", str(TINY)]
        warn = ["-Wall", "-Werror"]
        for name in ("muse_vdec", "muse_vdec_same"):
            obj = cls.tmp / f"{name}.o"
            r = subprocess.run([*cc, "-std=gnu11", "-O1", "-g", *warn, *alloc, *inc, "-c", str(MUSE / f"{name}.c"),
                                "-o", str(obj)], capture_output=True, text=True)
            if r.returncode:
                raise AssertionError(r.stdout + r.stderr)
            objs.append(str(obj))
        (cls.tmp / "harness.c").write_text(HARNESS)
        cls.exe = cls.tmp / "admit"
        r = subprocess.run([*cc, "-std=gnu11", "-O1", "-g", *warn, *alloc, *inc, str(cls.tmp / "harness.c"), *objs,
                            "-lm", "-o", str(cls.exe)], capture_output=True, text=True)
        if r.returncode:
            raise AssertionError(r.stdout + r.stderr[-8000:])

    @classmethod
    def tearDownClass(cls):
        cls.tmpd.cleanup()

    def file(self, name, data):
        f = self.tmp / name
        f.write_bytes(data)
        return str(f)

    def admit(self, free, *aus):
        """The verdicts for access units of one stream in turn ((top, bottom) pairs, or one file: one band)."""
        args = []
        for a in aus:
            args += list(a) if isinstance(a, tuple) else [a, "-"]
        r = subprocess.run([str(self.exe), "admit", str(MAX_REFS), str(free), str(RESERVE), *args],
                           capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        out = [(v, int(refs), int(need)) for v, refs, need in (line.split() for line in r.stdout.splitlines())]
        return out[0] if len(aus) == 1 else out

    def decode(self, w, h, path, cap=0):
        r = subprocess.run([str(self.exe), "peak", str(w), str(h), path, str(cap)], capture_output=True, text=True,
                           timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        rc, peak, no_mem = r.stdout.split()
        return int(rc), int(peak), no_mem == "1"

    def peak(self, w, h, path):
        rc, peak, _ = self.decode(w, h, path)
        self.assertEqual(rc, 1, "the band decodes to a picture")
        return peak

    def ui_stream(self, refs):
        """A 466 x 466 picture in one band, coded 480 x 480 (UI.md), with refs reference frames."""
        return self.file(f"ui{refs}.264", sps(30, 30, 14, num_ref_frames=refs) + pps() + idr(900))

    def test_a_two_band_stream_is_counted_once_whole(self):
        # 466 x 466 in two bands (UI.md: 272 + 194 rows, the bottom coded 208).
        # Both bands' decoders, counted together, fit in what the check asked
        # for, and the check admits the stream with exactly that and the
        # reserve free.
        top = self.file("top.264", band(480, 272, 0, cropped=False))
        bottom = self.file("bottom.264", band(480, 194, 272))
        verdict, refs, need = self.admit(1 << 30, (top, bottom))
        self.assertEqual((verdict, refs), ("ok", 1))
        took = self.peak(480, 272, top) + self.peak(480, 194, bottom)
        self.assertGreaterEqual(need, took)
        self.assertLess(need - took, 32 * 1024)
        self.assertEqual(self.admit(need + RESERVE, (top, bottom))[0], "ok")
        self.assertEqual(self.admit(need + RESERVE - 1, (top, bottom))[0], "memory")

    def test_a_one_reference_ui_stream_fits_an_8_mb_s3_with_an_avatar_shown(self):
        # About 1.9 MiB of PSRAM free on an 8 MB S3 with a matted avatar
        # still (docs/avatar-validation-s3-206.md): a UI stream with the one
        # reference the apps send still plays; one asking for four doesn't fit.
        free = int(1.9 * 1024 * 1024)
        verdict, _, need = self.admit(free, self.ui_stream(1))
        self.assertEqual(verdict, "ok")
        self.assertGreaterEqual(need, self.peak(466, 466, self.ui_stream(1)))
        self.assertEqual(self.admit(free, self.ui_stream(4))[0], "memory")

    def test_more_reference_frames_than_kept_is_refused(self):
        self.assertEqual(self.admit(1 << 30, self.ui_stream(MAX_REFS))[:2], ("ok", MAX_REFS))
        self.assertEqual(self.admit(1 << 30, self.ui_stream(MAX_REFS + 1))[:2], ("refs", MAX_REFS + 1))
        # And in either band.
        top = self.file("top1.264", band(480, 272, 0, cropped=False))
        bottom = self.file("bottom5.264", sps(30, 13, 14, num_ref_frames=MAX_REFS + 1) + pps() + idr(390))
        self.assertEqual(self.admit(1 << 30, (top, bottom))[:2], ("refs", MAX_REFS + 1))
        # And past the first set in an access unit.
        two = self.file("two.264", sps(30, 30, 14, num_ref_frames=1) + sps(30, 30, 14, sps_id=1, num_ref_frames=MAX_REFS + 1))
        self.assertEqual(self.admit(1 << 30, two)[:2], ("refs", MAX_REFS + 1))

    def test_access_units_without_a_set_change_nothing(self):
        self.assertEqual(self.admit(1 << 30, self.file("slice.264", pps() + idr(225)))[0], "none")
        # One without a start code first, as a bottom band may come, is read too.
        self.assertEqual(self.admit(1 << 30, self.file("bare.264", sps(15, 15, num_ref_frames=2)[4:]))[:2], ("ok", 2))

    def test_a_later_set_asking_for_more_is_counted(self):
        # Admitted with one reference at 1.9 MiB, then a keyframe asking for
        # four: the three more pictures don't fit beside the first ones.
        free = int(1.9 * 1024 * 1024)
        first, again, more = self.admit(free, self.ui_stream(1), self.ui_stream(1), self.ui_stream(4))
        self.assertEqual((first[0], again[0], more[0]), ("ok", "ok", "memory"))

    def test_a_bottom_band_set_is_counted_before_the_top_has_one(self):
        top = self.file("top-noset.264", pps() + idr(510))
        bottom = self.file("bottom-set.264", band(480, 194, 272))
        verdict, _, need = self.admit(1 << 30, (top, bottom))
        self.assertEqual(verdict, "ok")
        self.assertEqual(self.admit(need + RESERVE - 1, (top, bottom))[0], "memory")

    def test_a_decoder_without_memory_for_its_pictures_says_so(self):
        # A fragmented heap: the total fit, a picture's block doesn't.
        path = self.ui_stream(1)
        _, peak, _ = self.decode(466, 466, path)
        rc, _, no_mem = self.decode(466, 466, path, cap=peak // 2)
        self.assertEqual((rc, no_mem), (-1, True))
        self.assertFalse(self.decode(466, 466, path)[2])

if __name__ == "__main__":
    unittest.main()
