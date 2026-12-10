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
pictures): from each band's own sequence parameter sets, their reference
frames and what the real decoders then allocate (tinyh264 through muse_vdec.c,
its allocations counted). A stream runs as on the gadget: the access units the
check lets through are decoded, PSRAM free is what the decoders left, and
whatever the stream sends, they never take the reserve."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_video_untrusted import band, idr, non_idr, pps, sps  # noqa: E402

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
    static const char *names[] = { "none", "ok", "refs", "memory", "unread" };
    if (argc >= 9 && !strcmp(argv[1], "admit")) {
        /* admit MAX_REFS FREE RESERVE W H TOP BOTTOM|- [TOP BOTTOM|-]...: access units of one stream in turn,
         * as muse_video.c's decode task takes them: each band's decoder opened at the start (W x H), PSRAM free
         * what FREE leaves past tinyh264's allocations, decoded when the check lets it through, the stream
         * ended at a refusal; checked only when it may make a decoder allocate (muse_vdec_may_realloc, each
         * band's own). A "take=N -" pair instead: something else takes N bytes of PSRAM from then on. Each
         * access unit's verdict and the top band's decode result (9: not decoded), then the least PSRAM free
         * once a decode was done. */
        long long free0 = strtoll(argv[3], NULL, 10), low = free0;
        muse_vdec_t *d[2] = { muse_vdec_open(MUSE_VIDEO_CODEC_H264, atoi(argv[5]), atoi(argv[6])),
                              muse_vdec_open(MUSE_VIDEO_CODEC_H264, atoi(argv[5]), atoi(argv[6])) };
        if (!d[0] || !d[1]) return 2;
        size_t base = g_now;
        for (int b = 0; b < 2; b++) muse_vdec_limit_refs(d[b], (unsigned)atoi(argv[2]));
        for (int i = 7; i + 1 < argc; i += 2) {
            if (!strncmp(argv[i], "take=", 5)) {
                free0 -= strtoll(argv[i] + 5, NULL, 10);
                continue;
            }
            uint32_t l0, l1;
            uint8_t *a0 = load(argv[i], &l0), *a1 = load(argv[i + 1], &l1);
            muse_vadmit_info_t info = { 0, 0, 0 };
            long long now = free0 - (long long)(g_now - base);
            muse_vdec_mem_t mem[2] = { muse_vdec_memory(d[0]), muse_vdec_memory(d[1]) };
            muse_vadmit_t v = MUSE_VADMIT_NONE;
            if (muse_vdec_may_realloc(d[0], a0, l0) || (a1 && muse_vdec_may_realloc(d[1], a1, l1))) {
                v = muse_video_admit(a0, l0, a1, l1, (unsigned)atoi(argv[2]), mem, now > 0 ? (size_t)now : 0,
                                     (size_t)strtoull(argv[4], NULL, 10), &info);
            }
            int rc = 9;
            if (v == MUSE_VADMIT_OK || v == MUSE_VADMIT_NONE) {
                muse_pic_t pic;
                g_peak = g_now;
                rc = (int)muse_vdec_decode(d[0], a0, l0, &pic);
                if (a1) muse_vdec_decode(d[1], a1, l1, &pic);
                if (free0 - (long long)(g_peak - base) < low) low = free0 - (long long)(g_peak - base);
            }
            printf("%s %u %zu %d\n", names[v], info.refs, info.need, rc);
            free(a0);
            free(a1);
            if (v == MUSE_VADMIT_REFS || v == MUSE_VADMIT_MEMORY) break;
        }
        printf("low %lld\n", low);
        muse_vdec_close(d[0]);
        muse_vdec_close(d[1]);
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
        free(au);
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
        inc = ["-I", str(MUSE), "-I", str(ROOT.parent / "xplat/muse_vstream/include"), "-I", str(TINY)]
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

    def stream(self, free, *aus):
        """Access units of one 466 x 466 stream in turn ((top, bottom) pairs, one file: one band, or take(n):
        something else takes n bytes of PSRAM), run as on the gadget with free bytes of PSRAM: each access unit's
        verdict, and the least PSRAM free once a decode was done."""
        args = []
        for a in aus:
            args += list(a) if isinstance(a, tuple) else [a, "-"]
        r = subprocess.run([str(self.exe), "admit", str(MAX_REFS), str(free), str(RESERVE), "466", "466", *args],
                           capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        lines = [line.split() for line in r.stdout.splitlines()]
        return [(v, int(refs), int(need), int(rc)) for v, refs, need, rc in lines[:-1]], int(lines[-1][1])

    @staticmethod
    def take(n):
        return (f"take={n}", "-")

    def admit(self, free, *aus):
        """The verdicts for access units of one stream in turn (stream()): verdict, refs, need."""
        out = [v[:3] for v in self.stream(free, *aus)[0]]
        return out[0] if len(aus) == 1 else out

    def keeps_the_reserve(self, free, *aus):
        """Runs the stream; asserts its decoders never took PSRAM below the reserve. Its verdicts."""
        verdicts, low = self.stream(free, *aus)
        self.assertGreaterEqual(low, RESERVE, f"the decoders took the reserve: {verdicts}")
        return [v[0] for v in verdicts]

    def pictures(self, free, *aus):
        """Runs the stream: whether each access unit decoded to a picture."""
        return [v[3] == 1 for v in self.stream(free, *aus)[0]]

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

    def keyframe(self, name, refs, pad=b"", before=b"", after=b""):
        """A 466 x 466 keyframe in one band asking for refs reference frames: pad straight after its sequence
        parameter set, other sets before or after it."""
        return self.file(name, before + sps(30, 30, 14, num_ref_frames=refs) + pad + after + pps() + idr(900))

    def test_a_set_padded_with_zero_bytes_is_counted(self):
        # Annex B lets zero bytes follow any NAL unit, and tinyh264 drops
        # them: a set asking for four references, padded past 2 KB, is
        # counted like the same set unpadded, at the 8 MB S3's 1.9 MiB.
        free = int(1.9 * 1024 * 1024)
        padded = self.keyframe("pad-zero4.264", 4, b"\0" * 2100)
        self.assertEqual(self.keeps_the_reserve(free, padded), ["memory"])

    def test_a_small_set_beside_a_big_one_doesnt_hide_it(self):
        # A tiny set with another id before or after the padded
        # four-reference one the picture names: the stream is counted at the
        # bigger.
        free = int(1.9 * 1024 * 1024)
        decoy = sps(2, 2, sps_id=1, num_ref_frames=1)
        for where in ("before", "after"):
            path = self.keyframe(f"decoy-{where}4.264", 4, b"\0" * 2100, **{where: decoy})
            self.assertEqual(self.keeps_the_reserve(free, path), ["memory"], where)

    def test_a_set_that_cant_be_read_is_never_decoded(self):
        # tinyh264 reads a set's fields and ignores what follows them, so a
        # set with 2 KB of other bytes after its fields can't be measured;
        # nor can a damaged one. Their access units never reach the
        # decoders, and the stream goes on at its next keyframe.
        free = int(1.9 * 1024 * 1024)
        longer = self.keyframe("pad-ff4.264", 4, b"\xff" * 2100)
        damaged = self.file("damaged.264", sps(30, 30, 14)[:7] + pps() + idr(900))
        self.assertEqual(self.keeps_the_reserve(free, longer, damaged, self.ui_stream(1)), ["unread", "unread", "ok"])
        self.assertTrue(self.pictures(free, longer, damaged, self.ui_stream(1))[2])

    def test_a_bigger_set_sent_earlier_is_counted_when_a_keyframe_takes_it(self):
        # A one-reference stream plays, then a three-reference set with
        # another id arrives alone (it fits), then a keyframe whose own set
        # asks for four. What the decoder will hold is counted against what
        # it holds now, not against the unused set.
        need = {k: self.admit(1 << 30, self.ui_stream(k))[2] for k in (1, 3, 4)}
        free = need[4] + RESERVE - (need[4] - need[3]) // 2
        later = self.file("refs3.264", sps(30, 30, 14, sps_id=1, num_ref_frames=3))
        takes = self.file("refs4.264", sps(30, 30, 14, sps_id=2, num_ref_frames=4) + pps(pps_id=2, sps_id=2) +
                          idr(900, pps_id=2))
        self.assertEqual(self.keeps_the_reserve(free, self.ui_stream(1), later, takes), ["ok", "ok", "memory"])

    def test_memory_taken_mid_stream_is_seen_when_the_decoder_may_grow(self):
        # Something else takes PSRAM while a one-reference stream plays. A
        # four-reference set that fitted when it came, then a keyframe naming
        # it without sending it again; or the stream going back to four
        # references it had before: either is counted against what's free
        # then.
        need = {k: self.admit(1 << 30, self.ui_stream(k))[2] for k in (1, 4)}
        free = need[4] + RESERVE + 64 * 1024
        took = need[4] - need[1]   # four references no longer fit, one still does
        stored = self.file("stored4.264", sps(30, 30, 14, sps_id=1, num_ref_frames=4))
        names = self.file("names4.264", pps(pps_id=1, sps_id=1) + idr(900, pps_id=1))
        self.assertEqual(self.keeps_the_reserve(free, self.ui_stream(1), stored, self.take(took), names),
                         ["ok", "ok", "memory"])
        self.assertEqual(self.keeps_the_reserve(free, self.ui_stream(4), self.ui_stream(1), self.take(took),
                                                self.ui_stream(4)), ["ok", "ok", "memory"])

    def test_a_first_picture_without_an_idr_slice_is_counted(self):
        # Parameter sets alone (they fit then), something else takes PSRAM,
        # then a slice that isn't an IDR one: a decoder with no sets active
        # takes them at its first slice, IDR or not, and allocates.
        need = {k: self.admit(1 << 30, self.ui_stream(k))[2] for k in (1, 4)}
        free = need[4] + RESERVE + 64 * 1024
        sets = self.file("sets4.264", sps(30, 30, 14, num_ref_frames=4) + pps())
        slice_ = self.file("p.264", non_idr(900))
        self.assertEqual(self.keeps_the_reserve(free, sets, self.take(need[4] - need[1]), slice_), ["ok", "memory"])

    def test_streams_that_fit_still_play(self):
        # One reference at the 8 MB S3's 1.9 MiB, its keyframes padded with
        # zero bytes or not; and keyframes re-sending the set with only the
        # reserve left past the pictures (they hold no more than before).
        free = int(1.9 * 1024 * 1024)
        padded = self.keyframe("pad-zero1.264", 1, b"\0" * 2100)
        self.assertEqual(self.keeps_the_reserve(free, padded, self.ui_stream(1), padded), ["ok"] * 3)
        self.assertEqual(self.pictures(free, padded, self.ui_stream(1), padded), [True] * 3)
        need = self.admit(1 << 30, self.ui_stream(1))[2]
        self.assertEqual(self.keeps_the_reserve(need + RESERVE, *[self.ui_stream(1)] * 3), ["ok"] * 3)
        self.assertEqual(self.pictures(need + RESERVE, *[self.ui_stream(1)] * 3), [True] * 3)

    def test_a_decoder_without_memory_for_its_pictures_says_so(self):
        # A fragmented heap: the total fit, a picture's block doesn't.
        path = self.ui_stream(1)
        _, peak, _ = self.decode(466, 466, path)
        rc, _, no_mem = self.decode(466, 466, path, cap=peak // 2)
        self.assertEqual((rc, no_mem), (-1, True))
        self.assertFalse(self.decode(466, 466, path)[2])

if __name__ == "__main__":
    unittest.main()
