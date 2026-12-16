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
its allocator over a counted heap). A stream runs as on the gadget: the access
units the check lets through are decoded by decoders that never allocate past
the reserve (muse_vdec_open_reserve), PSRAM free is what they left, and
whatever the stream sends, they never take the reserve."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_video_untrusted import Bits, band, idr, nal, non_idr, pcm, pps, sps  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
TINY = ROOT.parent / "xplat/tinyh264/src"
MUSE = ROOT / "components/muse"
RESERVE = 512 * 1024   # muse_video.c's VIDEO_RESERVE
MAX_REFS = 4           # muse_video.c's VIDEO_MAX_REFS

HARNESS = r"""
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "h264bsd_vui.h"
#include "muse_video_admit.h"
#include "muse_vstream.h"

/* The decoders' heap under muse_vdec.c's allocator (MUSE_VDEC_HOST_HEAP): its
 * blocks counted with the 16 bytes a heap keeps beside each, now and the most
 * at once; past g_cap (0: none) a block fails. PSRAM free: g_free less what
 * the decoders took since g_base. The two bands decode on two threads. */
static size_t g_now, g_peak, g_cap, g_base;
static long long g_free = 1LL << 40;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
void *muse_vdec_heap_alloc(size_t n)
{
    pthread_mutex_lock(&g_lock);
    size_t *p = g_cap && g_now + n + 16 > g_cap ? NULL : malloc(n + 16);
    if (p) {
        *p = n + 16;
        g_now += n + 16;
        if (g_now > g_peak) g_peak = g_now;
    }
    pthread_mutex_unlock(&g_lock);
    return p ? (char *)p + 16 : NULL;
}
void muse_vdec_heap_free(void *q)
{
    if (!q) return;
    size_t *p = (size_t *)((char *)q - 16);
    pthread_mutex_lock(&g_lock);
    g_now -= *p;
    pthread_mutex_unlock(&g_lock);
    free(p);
}
static long long psram_free(size_t taken) { return g_free - ((long long)taken - (long long)g_base); }
size_t muse_vdec_heap_free_bytes(void)
{
    pthread_mutex_lock(&g_lock);
    long long f = psram_free(g_now);
    pthread_mutex_unlock(&g_lock);
    return f > 0 ? (size_t)f : 0;
}

/* The bottom band, as muse_video.c's band task takes it: its decoder opened
 * for its first access unit, then decoded, beside the top band. */
typedef struct {
    muse_vdec_t *d;
    const uint8_t *au;
    uint32_t len;
    int w, h, ended, rc;
    unsigned refs;
    size_t reserve;
} band_job_t;
static void *band_task(void *arg)
{
    band_job_t *j = arg;
    if (!j->d && (j->d = muse_vdec_open_reserve(MUSE_VIDEO_CODEC_H264, j->w, j->h, j->reserve))) {
        muse_vdec_limit_refs(j->d, j->refs);
    }
    muse_pic_t pic;
    j->rc = j->d ? (int)muse_vdec_decode(j->d, j->au, j->len, &pic) : 9;
    j->ended = !j->d || (j->rc == MUSE_VDEC_ERROR && muse_vdec_no_memory(j->d));
    return NULL;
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

static int out_of_memory(muse_vdec_t *d, muse_vdec_result_t rc)
{
    return rc == MUSE_VDEC_ERROR && muse_vdec_no_memory(d);
}

int main(int argc, char **argv)
{
    static const char *names[] = { "none", "ok", "refs", "memory", "unread" };
    if (argc >= 9 && !strcmp(argv[1], "admit")) {
        /* admit MAX_REFS FREE RESERVE W H TOP BOTTOM|- [TOP BOTTOM|-]...: access units of one stream in turn,
         * as muse_video.c's decode task takes them: the top band's decoder opened at the start (W x H), the
         * bottom band's at its first access unit once that's let through (as the band task opens it, on a
         * thread of its own decoding beside the top band), both leaving RESERVE free (muse_vdec_open_reserve); PSRAM free what FREE leaves past the decoders' blocks
         * from then on; checked only when it may make a decoder allocate (muse_vdec_may_realloc, each band's
         * own, or no bottom decoder yet), decoded when the check lets it through; the stream ends at a refusal
         * or when a decoder runs out of memory (muse_vdec_no_memory, or a bottom decoder that can't open), as
         * muse_video.c ends it. A "take=N -" pair instead: something else takes N bytes of PSRAM from then on
         * (a negative N gives them back). Each access unit's verdict, its sets' references and the decoders'
         * need, the top band's decode result (9: not decoded), the PSRAM free its check saw, whether a decoder
         * ran out of memory and the bottom band's result; then the least PSRAM free at any moment, the checks'
         * own reading included. */
        unsigned refs = (unsigned)atoi(argv[2]);
        size_t reserve = (size_t)strtoull(argv[4], NULL, 10);
        int w = atoi(argv[5]), h = atoi(argv[6]);
        muse_vdec_t *d[2] = { muse_vdec_open_reserve(MUSE_VIDEO_CODEC_H264, w, h, reserve), NULL };
        if (!d[0]) return 2;
        muse_vdec_limit_refs(d[0], refs);
        band_job_t job = { NULL, NULL, 0, w, h, 0, 9, refs, reserve };
        g_base = g_now;
        g_free = strtoll(argv[3], NULL, 10);
        long long low = g_free;
        for (int i = 7; i + 1 < argc; i += 2) {
            if (!strncmp(argv[i], "take=", 5)) {
                g_free -= strtoll(argv[i] + 5, NULL, 10);
                continue;
            }
            uint32_t l0, l1;
            uint8_t *a0 = load(argv[i], &l0), *a1 = load(argv[i + 1], &l1);
            muse_vadmit_info_t info = { 0, 0, 0 };
            long long now = psram_free(g_now);
            g_peak = g_now;
            muse_vdec_mem_t none = { .idle = true };   /* muse_video.c's for no bottom decoder */
            muse_vdec_mem_t mem[2] = { muse_vdec_memory(d[0]), d[1] ? muse_vdec_memory(d[1]) : none };
            muse_vadmit_t v = MUSE_VADMIT_NONE;
            if (muse_vdec_may_realloc(d[0], a0, l0) || (a1 && (mem[1].idle || muse_vdec_may_realloc(d[1], a1, l1)))) {
                v = muse_video_admit(a0, l0, a1, l1, refs, mem, now > 0 ? (size_t)now : 0, reserve, &info);
            }
            int rc = 9, ended = 0;
            job.rc = 9;
            if (v == MUSE_VADMIT_OK || v == MUSE_VADMIT_NONE) {
                muse_pic_t pic;
                pthread_t band;
                job.d = d[1];
                job.au = a1;
                job.len = l1;
                if (a1 && pthread_create(&band, NULL, band_task, &job)) return 2;
                rc = (int)muse_vdec_decode(d[0], a0, l0, &pic);
                ended = out_of_memory(d[0], (muse_vdec_result_t)rc);
                if (a1) {
                    pthread_join(band, NULL);
                    d[1] = job.d;
                    ended |= job.ended;
                }
            }
            if (psram_free(g_peak) < low) low = psram_free(g_peak);
            printf("%s %u %zu %d %lld %d %d\n", names[v], info.refs, info.need, rc, now, ended, a1 ? job.rc : 9);
            free(a0);
            free(a1);
            if (v == MUSE_VADMIT_REFS || v == MUSE_VADMIT_MEMORY || ended) break;
        }
        printf("low %lld\n", low);
        muse_vdec_close(d[0]);
        muse_vdec_close(d[1]);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "open")) {
        /* open MAX_W MAX_H: what opening a decoder takes, nothing decoded yet */
        size_t before = g_now;
        muse_vdec_t *d = muse_vdec_open(MUSE_VIDEO_CODEC_H264, atoi(argv[2]), atoi(argv[3]));
        if (!d) return 2;
        printf("%zu\n", g_now - before);
        muse_vdec_close(d);
        return 0;
    }
    if (argc == 6 && !strcmp(argv[1], "codec")) {
        /* codec VP8|H264 FREE RESERVE FILE: with FREE bytes of PSRAM, a decoder for the codec opened leaving
         * RESERVE free, and FILE decoded: whether it opened, the result, and the least PSRAM free meanwhile */
        uint8_t codec = !strcmp(argv[2], "VP8") ? MUSE_VIDEO_CODEC_VP8 : MUSE_VIDEO_CODEC_H264;
        uint32_t len;
        uint8_t *au = load(argv[5], &len);
        g_base = g_peak = g_now;
        g_free = strtoll(argv[3], NULL, 10);
        muse_vdec_t *d = muse_vdec_open_reserve(codec, 240, 240, (size_t)strtoull(argv[4], NULL, 10));
        muse_pic_t pic;
        int rc = d ? (int)muse_vdec_decode(d, au, len, &pic) : 9;
        printf("%d %d %lld\n", d != NULL, rc, psram_free(g_peak));
        muse_vdec_close(d);
        free(au);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "vui")) {
        printf("%zu\n", sizeof(vuiParameters_t));   /* what a set's VUI takes */
        return 0;
    }
    if (argc == 6 && !strcmp(argv[1], "peak")) {
        /* peak MAX_W MAX_H FILE CAP: opens a decoder and decodes it; its result, the peak bytes from before the
         * open, and whether it said no memory */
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
        inc = ["-I", str(MUSE), "-I", str(ROOT / "components/muse_vstream/include"), "-I", str(TINY)]
        warn = ["-Wall", "-Werror"]
        for name in ("muse_vdec", "muse_vdec_same"):
            obj = cls.tmp / f"{name}.o"
            heap = ["-DMUSE_VDEC_HOST_HEAP=1"] if name == "muse_vdec" else []   # the allocator, over the harness's heap
            r = subprocess.run([*cc, "-std=gnu11", "-O1", "-g", *warn, *alloc, *heap, *inc, "-c",
                                str(MUSE / f"{name}.c"), "-o", str(obj)], capture_output=True, text=True)
            if r.returncode:
                raise AssertionError(r.stdout + r.stderr)
            objs.append(str(obj))
        (cls.tmp / "harness.c").write_text(HARNESS)
        cls.exe = cls.tmp / "admit"
        r = subprocess.run([*cc, "-std=gnu11", "-O1", "-g", "-pthread", *warn, *alloc, *inc, str(cls.tmp / "harness.c"),
                            *objs, "-lm", "-o", str(cls.exe)], capture_output=True, text=True)
        if r.returncode:
            raise AssertionError(r.stdout + r.stderr[-8000:])

    @classmethod
    def tearDownClass(cls):
        cls.tmpd.cleanup()

    def file(self, name, data):
        f = self.tmp / name
        f.write_bytes(data)
        return str(f)

    def run_stream(self, free, *aus):
        args = []
        for a in aus:
            args += list(a) if isinstance(a, tuple) else [a, "-"]
        r = subprocess.run([str(self.exe), "admit", str(MAX_REFS), str(free), str(RESERVE), "466", "466", *args],
                           capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        return [line.split() for line in r.stdout.splitlines()]

    def stream(self, free, *aus):
        """Access units of one 466 x 466 stream in turn ((top, bottom) pairs, one file: one band, or take(n):
        something else takes n bytes of PSRAM), run as on the gadget with free bytes of PSRAM: each access unit's
        verdict, references, need, decode result, whether a decoder ran out of memory there (the stream
        ended) and the bottom band's decode result, and the least PSRAM free at any moment."""
        lines = self.run_stream(free, *aus)
        return ([(v, int(refs), int(need), int(rc), end == "1", int(rc1)) for v, refs, need, rc, _, end, rc1 in lines[:-1]],
                int(lines[-1][1]))

    def free_seen(self, free, *aus):
        """The PSRAM free each access unit's check saw (stream())."""
        return [int(line[4]) for line in self.run_stream(free, *aus)[:-1]]

    @staticmethod
    def take(n):
        return (f"take={n}", "-")

    def admit(self, free, *aus):
        """The verdicts for access units of one stream in turn (stream()): verdict, refs, need."""
        out = [v[:3] for v in self.stream(free, *aus)[0]]
        return out[0] if len(aus) == 1 else out

    @staticmethod
    def outcomes(verdicts):
        """Each access unit's verdict, or "ended" where a decoder ran out of memory on it."""
        return ["ended" if v[4] else v[0] for v in verdicts]

    def keeps_the_reserve(self, free, *aus):
        """Runs the stream; asserts its decoders never took PSRAM below the reserve. Its outcomes."""
        verdicts, low = self.stream(free, *aus)
        self.assertGreaterEqual(low, RESERVE, f"the decoders took the reserve: {verdicts}")
        return self.outcomes(verdicts)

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

    def open_bytes(self):
        """What opening a 466 x 466 decoder takes, before any access unit."""
        r = subprocess.run([str(self.exe), "open", "466", "466"], capture_output=True, text=True, check=True)
        return int(r.stdout)

    def vui_bytes(self):
        return int(subprocess.run([str(self.exe), "vui"], capture_output=True, text=True, check=True).stdout)

    def ui_stream(self, refs):
        """A 466 x 466 picture in one band, coded 480 x 480 (UI.md), with refs reference frames."""
        return self.file(f"ui{refs}.264", sps(30, 30, 14, num_ref_frames=refs) + pps() + idr(900))

    def test_a_two_band_stream_is_counted_once_whole(self):
        # 466 x 466 in two bands (UI.md: 272 + 194 rows, the bottom coded 208).
        # Both bands' decoders, counted together, are what the check asks
        # for, give or take their small blocks, and the check admits the
        # stream with exactly that and the reserve free: its first picture
        # shows and the reserve stays (the maps of unchanged macroblocks,
        # which the check doesn't count, come when there's room).
        top = self.file("top.264", band(480, 272, 0, cropped=False))
        bottom = self.file("bottom.264", band(480, 194, 272))
        verdict, refs, need = self.admit(1 << 30, (top, bottom))
        self.assertEqual((verdict, refs), ("ok", 1))
        took = self.peak(480, 272, top) + self.peak(480, 194, bottom)
        self.assertLess(abs(need - took), 32 * 1024)
        verdicts, low = self.stream(need + RESERVE, (top, bottom))
        self.assertEqual((self.outcomes(verdicts), verdicts[0][3], verdicts[0][5]), (["ok"], 1, 1), "both bands' pictures")
        self.assertGreaterEqual(low, RESERVE)
        self.assertEqual(self.admit(need + RESERVE - 1, (top, bottom))[0], "memory")

    def test_a_one_reference_ui_stream_fits_an_8_mb_s3_with_an_avatar_shown(self):
        # About 1.9 MiB of PSRAM free on an 8 MB S3 with a matted avatar
        # still (docs/avatar-validation-s3-206.md): a UI stream with the one
        # reference the apps send still plays; one asking for four doesn't fit.
        free = int(1.9 * 1024 * 1024)
        self.assertEqual(self.keeps_the_reserve(free, self.ui_stream(1)), ["ok"])
        self.assertEqual(self.pictures(free, self.ui_stream(1)), [True])
        self.assertEqual(self.admit(free, self.ui_stream(4))[0], "memory")
        # With exactly its pictures' room past the reserve its first picture shows too.
        need = self.admit(1 << 30, self.ui_stream(1))[2]
        self.assertEqual(self.pictures(need + RESERVE, self.ui_stream(1)), [True])
        self.assertEqual(self.keeps_the_reserve(need + RESERVE, self.ui_stream(1)), ["ok"])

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

    def test_a_replaced_active_set_takes_effect_at_a_keyframe(self):
        # tinyh264 marks an active set that was replaced (activePpsId 257) and takes the new one at the next
        # keyframe; outside one a slice keeps the pictures or is refused. Treated as a new decoder, a picture
        # that only went back to another picture set of the same sequence set was charged for a bigger set
        # stored beside it, and the stream stopped. It plays, and the reserve stays.
        key = self.file("key-sps4.264", sps(30, 30, 14) + sps(30, 30, 14, sps_id=1, num_ref_frames=4) + pps() +
                        idr(900))
        p1 = self.file("p-pps1.264", pps(pps_id=1) + non_idr(900, pps_id=1, frame_num=1))
        replaced = self.file("pps1-sps4.264", pps(pps_id=1, sps_id=1))
        p0 = self.file("p-pps0.264", non_idr(900, pps_id=0, frame_num=2))
        verdicts, low = self.near_the_reserve(key, p1, replaced, p0, above=1024)
        self.assertEqual((self.outcomes(verdicts)[-1], verdicts[-1][3]), ("none", 1))
        self.assertGreaterEqual(low, RESERVE)
        # A slice after its active sequence set was replaced by one asking for four references, with no room for
        # them: refused (not a keyframe), nothing allocated, the reserve kept, the stream goes on.
        first = self.file("p1.264", sps(30, 30, 14) + pps() + non_idr(900))
        sps4 = self.file("sps4-alone.264", sps(30, 30, 14, num_ref_frames=4))
        slice_ = self.file("p-next.264", non_idr(900, frame_num=2))
        free = self.admit(1 << 30, self.ui_stream(4))[2] + RESERVE + 64 * 1024   # room for four when it comes
        seen = self.free_seen(free, first, sps4, slice_)[-1]
        verdicts, low = self.stream(free, first, sps4, self.take(seen - RESERVE - 1024), slice_)
        self.assertEqual((self.outcomes(verdicts), verdicts[-1][3]), (["ok", "ok", "none"], -1))
        self.assertGreaterEqual(low, RESERVE)

    @staticmethod
    def poc1_sps(sps_id):
        """A 466 x 466 one-reference sequence parameter set with picture order count type 1 and 255 offsets: the
        most a stored set takes (its offsets are an array of their own)."""
        b = Bits()
        for v in (66, 0, 30):
            b.u(8, v)
        b.ue(sps_id)
        b.ue(0)       # log2_max_frame_num_minus4
        b.ue(1)       # pic_order_cnt_type
        b.u(1, 1)     # delta_pic_order_always_zero_flag
        b.ue(0)       # offset_for_non_ref_pic (se)
        b.ue(0)       # offset_for_top_to_bottom_field (se)
        b.ue(255)     # num_ref_frames_in_pic_order_cnt_cycle
        for _ in range(255):
            b.ue(0)
        b.ue(1)       # num_ref_frames
        b.u(1, 0)
        b.ue(29)
        b.ue(29)
        b.u(1, 1)
        b.u(1, 1)
        b.u(1, 1)     # frame_cropping_flag
        for v in (0, 0, 0, 7):
            b.ue(v)
        b.u(1, 0)     # vui_parameters_present_flag
        return nal(0x67, b)

    @staticmethod
    def sps_vui(sps_id=0):
        """sps(30, 30, 14, sps_id) with VUI parameters (all their flags off): a block of its own, as the phones'
        sets have (every stream in vectors/h264)."""
        b = Bits()
        for v in (66, 0, 30):
            b.u(8, v)
        for v in (sps_id, 0, 2, 1):   # id, log2_max_frame_num_minus4, pic_order_cnt_type, num_ref_frames
            b.ue(v)
        b.u(1, 0)
        b.ue(29)
        b.ue(29)
        b.u(1, 1)
        b.u(1, 1)
        b.u(1, 1)     # frame_cropping_flag
        for v in (0, 0, 0, 7):
            b.ue(v)
        b.u(1, 1)     # vui_parameters_present_flag
        for _ in range(9):
            b.u(1, 0)
        return nal(0x67, b)

    def near_the_reserve(self, *aus, above):
        """The access units, something else taking PSRAM before the last until its check sees the reserve and
        above more free; the verdicts and the least free, as stream()."""
        free = self.admit(1 << 30, aus[0])[2] + RESERVE + 64 * 1024
        seen = self.free_seen(free, *aus)[-1]
        return self.stream(free, *aus[:-1], self.take(seen - RESERVE - above), aus[-1])

    def keeps_the_reserve_near(self, *aus, above):
        verdicts, low = self.near_the_reserve(*aus, above=above)
        self.assertGreaterEqual(low, RESERVE, f"the decoders took the reserve: {verdicts}")
        return self.outcomes(verdicts)

    # What the check doesn't count up front, the decoders' allocator holds at the reserve: each case below once
    # took PSRAM into it, or stopped a stream that fitted, while the check tried to count it.

    def test_stored_parameter_sets_never_take_the_reserve(self):
        # tinyh264 keeps up to 32 sequence and 256 picture parameter sets, each in a block of its own, a sequence
        # set's 255 offsets in another. A one-reference stream admitted with only the reserve left past it, then
        # 31 more sequence sets and 255 more picture sets (about 60 KB to store) took PSRAM 52 KB into the
        # reserve, and the picture sets alone into it too. The decoder runs out of memory at the reserve instead.
        first = self.ui_stream(1)
        need = self.admit(1 << 30, first)[2]
        seqs = b"".join(self.poc1_sps(i) for i in range(1, 32))
        pics = b"".join(pps(pps_id=i) for i in range(1, 256))
        both = self.file("all-sets.264", seqs + pics)
        alone = self.file("pic-sets.264", pics)
        self.assertEqual(self.keeps_the_reserve(need + RESERVE, first, both), ["ok", "ended"])
        self.assertEqual(self.keeps_the_reserve(need + RESERVE, first, alone), ["ok", "ended"])
        # With room for them they're taken, and the stream plays on.
        self.assertEqual(self.keeps_the_reserve(need + RESERVE + 128 * 1024, first, both, first), ["ok"] * 3)
        self.assertEqual(self.pictures(need + RESERVE + 128 * 1024, first, both, first)[2], True)

    def test_picture_sets_with_an_emulation_byte_past_their_id_never_take_the_reserve(self):
        # 255 picture parameter sets whose emulation prevention byte falls 16 bytes in (00 00 03 there, its pair
        # after): read from their first bytes, they counted as nothing and took PSRAM into the reserve. Stored,
        # they're sent again near the reserve and add nothing.
        first = self.ui_stream(1)
        need = self.admit(1 << 30, first)[2]
        sets = b""
        for i in range(1, 256):
            p = pps(pps_id=i)
            q = p + b"\xff" * (13 - len(p[1:])) + b"\x00\x00\x03\x00\x80"   # p[1:]: from the 3-byte start code
            self.assertEqual(q[1:17][-3:], b"\x00\x00\x03")
            sets += q
        split = self.file("split-pps.264", sets)
        self.assertEqual(self.keeps_the_reserve(need + RESERVE, first, split), ["ok", "ended"])
        self.assertEqual(self.keeps_the_reserve_near(first, split, split, above=200), ["ok", "none", "none"])

    def test_the_bottom_band_decoder_opens_within_the_reserve(self):
        # The bottom band's decoder opens at the stream's first two-band frame, after the check. A first frame
        # whose bands carry only a picture parameter set each asked the check for nothing, and opening the
        # decoder took PSRAM into the reserve. It can't open past it: the stream ends, the reserve stays.
        frame = (self.file("pps-top.264", pps() + idr(510)), self.file("pps-bottom.264", pps() + idr(390)))
        self.assertEqual(self.keeps_the_reserve_near(frame, above=self.open_bytes() // 2), ["ended"])

    def test_a_steady_stream_resending_its_sets_keeps_playing(self):
        # Each keyframe of a phone's stream re-sends its sets, VUI and all: tinyh264 parses each beside the one
        # it replaces, and copies the active sets beside the kept ones, then lets the old go. Nothing stays, so
        # with room for that past the reserve (something else took the rest) the stream plays on, and the
        # reserve stays.
        key = self.file("vui-key.264", self.sps_vui() + pps() + idr(900))
        vui = self.vui_bytes()
        verdicts, low = self.near_the_reserve(key, key, key, above=2 * vui)
        self.assertEqual(self.outcomes(verdicts), ["ok"] * 3)
        self.assertEqual([v[3] for v in verdicts], [1] * 3, "each keyframe decodes to a picture")
        self.assertGreaterEqual(low, RESERVE)
        # With less than a set's parse past the reserve, the check can't read the keyframe's set: refused, the
        # reserve kept (it was parsed into the reserve, then refused).
        self.assertEqual(self.keeps_the_reserve_near(key, key, above=200), ["ok", "memory"])
        # An access unit of nothing but that set, sent eight times: one parse at a time.
        sets = self.file("vui-sets.264", self.sps_vui() * 8)
        self.assertEqual(self.keeps_the_reserve_near(key, sets, above=2 * vui), ["ok", "ok"])
        # And one replacing a stored set back and forth, with and without VUI, eight times: each replacement
        # lets the one before go, so it holds one VUI at most.
        stored = self.file("vui-1.264", self.sps_vui(1))
        swaps = self.file("vui-swaps.264", (sps(30, 30, 14, sps_id=1) + self.sps_vui(1)) * 8)
        self.assertEqual(self.keeps_the_reserve_near(key, stored, swaps, above=2 * vui), ["ok", "ok", "ok"])
        # Or eight stored sets each given VUI and back in turn: one more VUI at a time (counted id by id, eight,
        # it stopped a stream with room for two).
        plain = self.file("plain-1-8.264", b"".join(sps(30, 30, 14, sps_id=i) for i in range(1, 9)))
        toggles = self.file("toggle-1-8.264",
                            b"".join(self.sps_vui(i) + sps(30, 30, 14, sps_id=i) for i in range(1, 9)))
        self.assertEqual(self.keeps_the_reserve_near(key, plain, toggles, above=2 * vui), ["ok", "ok", "ok"])

    def test_a_keyframe_dropping_its_sets_vui_plays_near_the_reserve(self):
        # A keyframe replacing its active set with one that has no VUI: the stored VUI goes, and the kept copy
        # is replaced by a smaller one. Charged as the old copy, it stopped a stream that fitted.
        key = self.file("vui-key.264", self.sps_vui() + pps() + idr(900))
        plain = self.file("plain-key.264", sps(30, 30, 14) + pps() + idr(900))
        verdicts, low = self.near_the_reserve(key, plain, above=self.vui_bytes() // 4)
        self.assertEqual(self.outcomes(verdicts), ["ok", "ok"])
        self.assertEqual(verdicts[-1][3], 1, "the keyframe decodes to a picture")
        self.assertGreaterEqual(low, RESERVE)

    def test_a_kept_set_changed_outside_a_keyframe_never_takes_the_reserve(self):
        # Parameter sets alone: the kept set without its VUI (tinyh264 refuses that outside a keyframe and keeps
        # it) and another stored set given VUI (it stays). Credited as one VUI freed for the other, it took one
        # into the reserve. With less than a VUI past the reserve it's refused; with room, taken.
        key = self.file("vui-key.264", self.sps_vui() + pps() + idr(900))
        plain1 = self.file("plain-1.264", sps(30, 30, 14, sps_id=1))
        change = self.file("kept-change.264", sps(30, 30, 14) + self.sps_vui(1))
        vui = self.vui_bytes()
        self.assertEqual(self.keeps_the_reserve_near(key, plain1, change, above=vui // 2), ["ok", "ok", "memory"])
        self.assertEqual(self.keeps_the_reserve_near(key, plain1, change, above=4 * vui), ["ok", "ok", "ok"])

    def test_a_set_gaining_vui_never_takes_the_reserve(self):
        # A keyframe whose sequence set gains VUI stores it twice: the set, and the copy kept from that keyframe
        # (h264bsdKeepParamSets) to put back after damage. With room for one VUI past the reserve but not two,
        # the copy waits (the next keyframe makes it) and the picture plays; the reserve stays. Likewise a set
        # with VUI stored earlier that a later keyframe takes without sending it again.
        plain = self.file("plain-key.264", sps(30, 30, 14) + pps() + idr(900))
        key = self.file("vui-key.264", self.sps_vui() + pps() + idr(900))
        vui = self.vui_bytes()
        verdicts, low = self.near_the_reserve(plain, key, above=vui * 3 // 2)
        self.assertEqual((self.outcomes(verdicts), verdicts[-1][3]), (["ok", "ok"], 1))
        self.assertGreaterEqual(low, RESERVE)
        later = self.file("idr-pps1.264", idr(900, pps_id=1))
        with_vui = self.file("vui-1-sets.264", self.sps_vui(1) + pps(pps_id=1, sps_id=1))
        verdicts, low = self.near_the_reserve(plain, with_vui, later, above=vui * 3 // 4)
        self.assertEqual((self.outcomes(verdicts), verdicts[-1][3]), (["ok", "ok", "none"], 1))
        self.assertGreaterEqual(low, RESERVE)
        # Sent again with the keyframe that takes it, with room for one VUI, it plays (counted for the stored set
        # and again for the one sent, it was refused).
        again = self.file("vui-1-key.264", self.sps_vui(1) + pps(pps_id=1, sps_id=1) + idr(900, pps_id=1))
        verdicts, low = self.near_the_reserve(plain, with_vui, again, above=vui * 3 // 2)
        self.assertEqual((self.outcomes(verdicts), verdicts[-1][3]), (["ok", "ok", "ok"], 1))
        self.assertGreaterEqual(low, RESERVE)

    @staticmethod
    def se(b, v):
        b.ue(2 * v - 1 if v > 0 else -2 * v)

    @classmethod
    def pps_qp(cls, pps_id, init_qp):
        """pps(pps_id=pps_id) with pic_init_qp init_qp."""
        b = Bits()
        b.ue(pps_id)
        b.ue(0)       # seq_parameter_set_id
        b.u(1, 0)
        b.u(1, 0)
        b.ue(0)       # num_slice_groups_minus1
        b.ue(0)
        b.ue(0)
        b.u(1, 0)
        b.u(2, 0)
        cls.se(b, init_qp - 26)   # pic_init_qp_minus26
        b.ue(0)
        b.ue(0)
        b.u(1, 1)
        b.u(1, 0)
        b.u(1, 0)
        return nal(0x68, b)

    @classmethod
    def non_idr_qp(cls, mbs, pps_id, frame_num, qp_delta):
        """non_idr(mbs, pps_id, frame_num) with slice_qp_delta qp_delta: its QP, the set's initial one plus that, must
        be 0 to 51."""
        b = Bits()
        b.ue(0)
        b.ue(7)
        b.ue(pps_id)
        b.u(4, frame_num)
        b.u(1, 0)
        cls.se(b, qp_delta)
        b.ue(1)
        pcm(b, mbs)
        return nal(0x61, b)

    def test_a_keyframe_whose_sets_cant_be_kept_guards_its_own(self):
        # Two picture sets of one sequence set (initial QP 24 and 26). A keyframe on the first keeps copies of
        # its sets; the next, on the second, plays with no room left for its own. The first one's copy still
        # guarded its set, so a later set replacing it outside a keyframe (QP 24 to 26) was refused, and a slice
        # on it whose QP is valid only with the new set (26 - 25) lost its picture. The set the last keyframe
        # decoded with is the guarded one, copy or not: replacing the first plays; changing the second outside
        # a keyframe (QP 26 to 30) is refused, and a slice valid only with the one kept (26 + 25) plays.
        key0 = self.file("key-pps0.264", sps(30, 30, 14) + self.pps_qp(0, 24) + self.pps_qp(1, 26) + idr(900))
        key1 = self.file("key-pps1.264", idr(900, pps_id=1, idr_pic_id=1))
        p0 = self.file("p-pps0-new.264", self.pps_qp(0, 26) + self.non_idr_qp(900, 0, 1, -25))
        p1 = self.file("p-pps1-changed.264", self.pps_qp(1, 30) + self.non_idr_qp(900, 1, 2, 25))
        free = self.admit(1 << 30, key0)[2] + RESERVE + 64 * 1024
        seen = self.free_seen(free, key0, key1, p0, p1)[1]
        for room, kept in ((0, "no room for its copies"), (64 * 1024, "with room")):
            # At the reserve, the first keyframe's copy freed gives back less than the new one needs (the heap's
            # charge): none is made.
            with self.subTest(kept):
                verdicts, low = self.stream(free, key0, self.take(seen - RESERVE - room), key1, p0, p1)
                self.assertEqual([v[3] for v in verdicts if v[0] != "take"], [1, 1, 1, 1], verdicts)
                self.assertGreaterEqual(low, RESERVE)

    @staticmethod
    def level(sps_nal, level_idc):
        """A sequence parameter set NAL unit with another level_idc (its third byte, before any coded field)."""
        b = bytearray(sps_nal)
        b[7] = level_idc
        return bytes(b)

    def test_a_keyframe_whose_sets_cant_be_kept_guards_its_sequence_set(self):
        # A second keyframe on the same sets with no room left for copies: those kept from the first are still
        # its own and stay. Freed, they left nothing guarding the sequence set: once memory was back, a stray one
        # with its id outside a keyframe (another level) replaced it, and the next picture was refused. A keyframe on new sets
        # (sequence set 1, with VUI, sent earlier) with no room for the copy of its bigger sequence set: that set
        # is guarded against the one stored, and the first keyframe's copy goes: a stray change to sequence set
        # 1 is refused, one to the old set 0 is taken, and pictures on set 1 play.
        base = sps(30, 30, 14)
        key0 = self.file("key-s0.264", base + pps() + idr(900))
        same = self.file("key-s0-again.264", idr(900, idr_pic_id=1))
        stray0 = self.file("stray-s0-p.264", self.level(base, 31) + non_idr(900, frame_num=1))
        sets1 = self.file("sets-s1-vui.264", self.sps_vui(1) + pps(pps_id=1, sps_id=1))
        key1 = self.file("key-s1.264", idr(900, pps_id=1, idr_pic_id=1))
        stray1 = self.file("stray-s1-p.264", self.level(self.sps_vui(1), 31) + non_idr(900, pps_id=1, frame_num=1))
        old0 = self.file("old-s0-p.264", self.level(base, 31) + non_idr(900, pps_id=1, frame_num=2))
        free = self.admit(1 << 30, key0)[2] + RESERVE + 64 * 1024
        vui = self.vui_bytes()
        for before, second, after, tight in (((), same, (stray0,), 16), ((sets1,), key1, (stray1, old0), vui // 2)):
            seen = self.free_seen(free, key0, *before, second, *after)[1 + len(before)]
            for room, kept in ((tight, "no room for copies"), (64 * 1024, "with room")):
                with self.subTest(second=Path(second).name, kept=kept):
                    n = seen - RESERVE - room   # taken for the second keyframe, given back after it
                    verdicts, low = self.stream(free, key0, *before, self.take(n), second, self.take(-n), *after)
                    shown = [v[3] for v in verdicts]
                    self.assertEqual([shown[0], *shown[1 + len(before):]], [1] * (2 + len(after)), verdicts)
                    self.assertGreaterEqual(low, RESERVE)

    def test_a_keyframe_without_start_codes_guards_its_sets(self):
        # An access unit that is one NAL unit with no start code (tinyh264 takes the buffer whole): a keyframe
        # switching to picture set 1 that way wasn't seen as one, so set 0 stayed guarded and its valid
        # replacement outside a keyframe was refused, losing the picture on it. It is a keyframe; set 0 is
        # replaced and plays.
        key0 = self.file("key-pps0-q24.264", sps(30, 30, 14) + self.pps_qp(0, 24) + self.pps_qp(1, 26) + idr(900))
        bare = self.file("bare-idr-pps1.264", idr(900, pps_id=1, idr_pic_id=1)[4:])
        p0 = self.file("p-pps0-q26.264", self.pps_qp(0, 26) + self.non_idr_qp(900, 0, 1, -25))
        verdicts, low = self.stream(self.admit(1 << 30, key0)[2] + RESERVE + 64 * 1024, key0, bare, p0)
        self.assertEqual([v[3] for v in verdicts], [1, 1, 1], verdicts)
        self.assertGreaterEqual(low, RESERVE)

    def test_the_heaps_own_charge_counts_against_the_reserve(self):
        # A heap keeps a header beside each block. Checked by what the decoder asked for alone, its last block
        # took PSRAM those bytes into the reserve: with one byte too few for the decoder as the heap charges it,
        # it opened. It doesn't now, and the reserve stays at every moment; with room to spare it opens.
        stream = self.file("ui240.264", sps(15, 15) + pps() + idr(225))
        r = subprocess.run([str(self.exe), "open", "240", "240"], capture_output=True, text=True, check=True)
        opening = int(r.stdout)
        for free, opened in ((RESERVE + opening + 1024, "1"), (RESERVE + opening - 1, "0")):
            with self.subTest(free=free):
                r = subprocess.run([str(self.exe), "codec", "H264", str(free), str(RESERVE), stream],
                                   capture_output=True, text=True, timeout=60)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual(r.stdout.split()[0], opened)
                self.assertGreaterEqual(int(r.stdout.split()[2]), RESERVE)

    def test_damaged_frames_near_the_reserve_are_dropped_and_the_stream_goes_on(self):
        # A frame tinyh264 can't decode puts back the sets of the last keyframe (h264bsdRestoreParamSets, a copy
        # beside them), and none of it may take the reserve; the stream goes on at its next keyframe. A damaged
        # picture parameter set (its header alone, or an id past tinyh264's 255) was counted as a new set and,
        # with less than one set's room, stopped the stream; a damaged slice's copy took the reserve.
        key = self.file("vui-key.264", self.sps_vui() + pps() + idr(900))
        for name, damaged in (("pps-header.264", pps()[:5] + non_idr(900)),
                              ("pps-256.264", pps(pps_id=256) + non_idr(900)),
                              ("slice-cut.264", non_idr(900)[:12])):
            with self.subTest(name):
                bad = self.file(name, damaged)
                free = self.admit(1 << 30, key)[2] + RESERVE + 64 * 1024
                left = self.free_seen(free, key, bad)[-1] - RESERVE
                verdicts, low = self.stream(free, key, self.take(left), bad, self.take(-left), key)
                self.assertEqual(self.outcomes(verdicts), ["ok", "none", "ok"])
                self.assertEqual([v[3] for v in verdicts], [1, -1, 1], "dropped, then the next keyframe plays")
                self.assertGreaterEqual(low, RESERVE)

    def test_a_decoder_without_memory_for_its_pictures_says_so(self):
        # A fragmented heap: the total fit, a picture's block doesn't.
        path = self.ui_stream(1)
        _, peak, _ = self.decode(466, 466, path)
        rc, _, no_mem = self.decode(466, 466, path, cap=peak // 2)
        self.assertEqual((rc, no_mem), (-1, True))
        self.assertFalse(self.decode(466, 466, path)[2])

class Vp8Reserve(unittest.TestCase):
    """The reserve is the H.264 decoders': a VP8 stream's frame buffers are libvpx's, and its decoder opens and
    plays with less than the reserve free, as it did before the reserve; an H.264 one doesn't open."""

    def test_a_vp8_stream_opens_below_the_reserve(self):
        vp8 = ROOT.parent / "xplat/libvpx_vp8/src"
        key = (ROOT / "tests/vectors/vp8/p0_keyframes.ivf").read_bytes()
        key = key[32 + 12:32 + 12 + int.from_bytes(key[32:36], "little")]   # the IVF's first frame, a keyframe
        with tempfile.TemporaryDirectory(prefix="video-admit-vp8-") as tmp:
            tmp = Path(tmp)
            (tmp / "harness.c").write_text(HARNESS)
            (tmp / "key.ivf").write_bytes(key)
            (tmp / "ui.264").write_bytes(sps(15, 15) + pps() + idr(225))
            exe = tmp / "admit"
            cc = shlex.split(os.environ.get("CC", "cc"))
            r = subprocess.run([*cc, "-std=gnu11", "-O1", "-g", "-w", "-pthread", "-DTINYH264_CUSTOM_ALLOC=1",
                                "-DMUSE_VDEC_HOST_HEAP=1", "-DCONFIG_MUSE_VIDEO_VP8=1", "-I", str(MUSE), "-I",
                                str(ROOT / "components/muse_vstream/include"), "-I", str(TINY), "-I", str(vp8),
                                str(tmp / "harness.c"), str(MUSE / "muse_vdec.c"), str(MUSE / "muse_vdec_same.c"),
                                *sorted(map(str, TINY.glob("*.c"))), *sorted(map(str, vp8.rglob("*.c"))), "-lm",
                                "-o", str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr[-8000:])
            below = str(RESERVE - 64 * 1024)
            for codec, path, want in (("VP8", "key.ivf", ["1", "1"]), ("H264", "ui.264", ["0", "9"])):
                with self.subTest(codec):
                    r = subprocess.run([str(exe), "codec", codec, below, str(RESERVE), str(tmp / path)],
                                       capture_output=True, text=True, timeout=60)
                    self.assertEqual((r.returncode, r.stdout.split()[:2]), (0, want), r.stderr)


class SramFloor(unittest.TestCase):
    """Main SRAM's floor counted as LVGL counts it (muse_lv_mem.c): malloc()'s DMA-capable heaps, not the DMA
    reserve (main.c registers it without MALLOC_CAP_DEFAULT). With PSRAM at a stream's reserve and main SRAM just
    past its floor, a set's 255 offsets (1,020 B) can't be read: the free bytes of the DMA reserve counted with main
    SRAM's let the block into main SRAM, under its floor. It isn't now; with main SRAM's room it is. And the lock
    the floor checks take allocates nothing: ESP-IDF creates a statically initialised pthread mutex from the heap
    at its first lock (modelled below), which with main SRAM 64 B past its floor took it under."""

    def build(self, tmp, harness, vp8=False, tracking=False):
        """harness.c with muse_vdec.c built as on an ESP32-S3 with PSRAM, over test_lv_mem_floor's three heaps
        (g_low: each one's least free); with vp8, libvpx's decoder too (its memory its own, from malloc()); with
        tracking, heap task tracking on (CONFIG_HEAP_TASK_TRACKING): a 64-byte record of each block in the largest
        heap, PSRAM, as ESP-IDF keeps it."""
        from test_lv_mem_floor import HEAP
        heap = HEAP.replace("extern size_t g_free[3];", "extern size_t g_free[3], g_low[3];").replace(
            "g_free[h] -= n;", "g_free[h] -= n;\n            if (g_free[h] < g_low[h]) g_low[h] = g_free[h];")
        if tracking:
            heap = heap.replace(
                "g_free[h] -= n;", "g_free[h] -= n;\n            g_free[H_PSRAM] -= g_free[H_PSRAM] < 64 ? g_free[H_PSRAM] : 64;\n"
                "            if (g_free[H_PSRAM] < g_low[H_PSRAM]) g_low[H_PSRAM] = g_free[H_PSRAM];").replace(
                "g_free[b->heap] += b->n;", "g_free[b->heap] += b->n;\n    g_free[H_PSRAM] += 64;")
        (tmp / "esp_heap_caps.h").write_text(heap)
        (tmp / "sdkconfig.h").write_text("#define CONFIG_SPIRAM 1\n#define CONFIG_IDF_TARGET_ESP32S3 1\n"
                                         "#define CONFIG_MUSE_VIDEO_VP8 %d\n#define CONFIG_HEAP_TASK_TRACKING %d\n"
                                         % (int(vp8), int(tracking)))
        if not vp8:
            # ESP-IDF's pthread mutex (components/pthread): one statically initialised is created at its first
            # lock, from malloc()'s heaps. FreeRTOS's static mutex takes nothing.
            (tmp / "pthread.h").write_text("#pragma once\n#include_next <pthread.h>\n#include \"esp_heap_caps.h\"\n"
                                           "static void *esp_mutex_made;\n"
                                           "static inline int esp_mutex_lock(pthread_mutex_t *m)\n"
                                           "{\n"
                                           "    if (!esp_mutex_made && !(esp_mutex_made = heap_caps_malloc(96, MALLOC_CAP_DEFAULT)))\n"
                                           "        return 12;\n"
                                           "    return pthread_mutex_lock(m);\n"
                                           "}\n"
                                           "#define pthread_mutex_lock(m) esp_mutex_lock(m)\n")
        (tmp / "freertos").mkdir()
        (tmp / "freertos/FreeRTOS.h").write_text("#pragma once\ntypedef int StaticSemaphore_t, portMUX_TYPE;\n"
                                                 "typedef StaticSemaphore_t *SemaphoreHandle_t;\n"
                                                 "#define portMUX_INITIALIZER_UNLOCKED 0\n"
                                                 "#define portENTER_CRITICAL(m) ((void)(m))\n"
                                                 "#define portEXIT_CRITICAL(m) ((void)(m))\n"
                                                 "#define portMAX_DELAY 0\n")
        (tmp / "freertos/semphr.h").write_text("#pragma once\n"
                                               "#define xSemaphoreCreateMutexStatic(b) (b)\n"
                                               "#define xSemaphoreTake(s, t) ((void)(s), 1)\n"
                                               "#define xSemaphoreGive(s) ((void)(s), 1)\n")
        # No cache line to round to (S3).
        (tmp / "esp_cache.h").write_text("#pragma once\n#include <stddef.h>\n"
                                         "static inline size_t esp_cache_get_line_size_by_addr(const void *p)\n"
                                         "{ (void)p; return 0; }\n")
        (tmp / "harness.c").write_text(harness)
        exe = tmp / "esp"
        vpx = ROOT.parent / "xplat/libvpx_vp8/src"
        cc = shlex.split(os.environ.get("CC", "cc"))
        r = subprocess.run([*cc, "-std=gnu11", "-O1", "-g", "-w", "-pthread", "-DESP_PLATFORM=1",
                            "-DTINYH264_CUSTOM_ALLOC=1", "-I", str(tmp), "-I", str(MUSE), "-I",
                            str(ROOT / "components/muse_vstream/include"), "-I", str(TINY),
                            *(["-I", str(vpx)] if vp8 else []), str(tmp / "harness.c"),
                            str(MUSE / "muse_vdec.c"), str(MUSE / "muse_vdec_same.c"),
                            *sorted(map(str, TINY.glob("*.c"))),
                            *(sorted(map(str, vpx.rglob("*.c"))) if vp8 else []), "-lm", "-o", str(exe)],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr[-8000:])
        return exe

    def test_the_dma_reserve_isnt_main_srams_room(self):
        harness = r"""
#include <stdio.h>
#include "esp_heap_caps.h"
#include "muse_vdec.h"
size_t g_free[3], g_low[3];
int main(int argc, char **argv)
{
    static const uint8_t set[] = { SET };
    const size_t reserve = 512 * 1024;
    muse_vdec_needs_t n;
    g_free[H_PSRAM] = reserve;                                  /* PSRAM at the reserve */
    g_free[H_MAIN] = MUSE_VDEC_HOT_FLOOR + (size_t)atoi(argv[1]);   /* main SRAM past its floor by that */
    g_free[H_RESERVE] = 4096;                                   /* and the DMA reserve with room */
    for (int h = 0; h < 3; h++) g_low[h] = g_free[h];
    int got = muse_vdec_sps_needs(set, sizeof(set), reserve, &n);
    printf("%d %zu\n", got, g_low[H_MAIN]);
    return 0;
}
""".replace("SET", ",".join(str(b) for b in VideoAdmit.poc1_sps(1)))
        with tempfile.TemporaryDirectory(prefix="video-admit-sram-") as tmp:
            exe = self.build(Path(tmp), harness)
            floor = 32 * 1024   # MUSE_VDEC_HOT_FLOOR
            for past, read in ((64, False), (512, False), (4096, True)):
                with self.subTest(past=past):
                    r = subprocess.run([str(exe), str(past)], capture_output=True, text=True, timeout=60)
                    self.assertEqual(r.returncode, 0, r.stderr)
                    got, low = map(int, r.stdout.split())
                    self.assertEqual(got == 1, read)   # MUSE_VDEC_SPS_READ
                    self.assertGreaterEqual(low, floor, "main SRAM under its floor")

    def test_heap_task_trackings_records_never_take_the_reserve(self):
        # With heap task tracking (a diagnostic build) each block's record goes to the largest heap, PSRAM. With
        # PSRAM at a stream's reserve and main SRAM well stocked, a set read into main SRAM put its records into
        # the reserve. Without room for them past the reserve it isn't read; with room, it is, the reserve kept.
        harness = r"""
#include <stdio.h>
#include "esp_heap_caps.h"
#include "muse_vdec.h"
size_t g_free[3], g_low[3];
int main(int argc, char **argv)
{
    static const uint8_t set[] = { SET };
    const size_t reserve = 512 * 1024;
    muse_vdec_needs_t n;
    g_free[H_PSRAM] = reserve + (size_t)atoi(argv[1]);   /* PSRAM past the reserve by that */
    g_free[H_MAIN] = MUSE_VDEC_HOT_FLOOR + 64 * 1024;   /* main SRAM well stocked */
    g_free[H_RESERVE] = 4096;
    for (int h = 0; h < 3; h++) g_low[h] = g_free[h];
    int got = muse_vdec_sps_needs(set, sizeof(set), reserve, &n);
    printf("%d %zu\n", got, g_low[H_PSRAM]);
    return 0;
}
""".replace("SET", ",".join(str(b) for b in sps(15, 15)))
        with tempfile.TemporaryDirectory(prefix="video-admit-track-") as tmp:
            exe = self.build(Path(tmp), harness, tracking=True)
            for past, read in ((0, False), (4096, True)):
                with self.subTest(past=past):
                    r = subprocess.run([str(exe), str(past)], capture_output=True, text=True, timeout=60)
                    self.assertEqual(r.returncode, 0, r.stderr)
                    got, low = map(int, r.stdout.split())
                    self.assertEqual(got == 1, read)   # MUSE_VDEC_SPS_READ
                    self.assertGreaterEqual(low, RESERVE, "PSRAM under the reserve")

    def test_a_vp8_decoder_without_psram_for_its_own_block_opens(self):
        # No PSRAM for a VP8 decoder's own block and 24 KiB of main SRAM, under the hot floor: its block comes
        # from malloc(), as it did before the floor (held to the floor as a stream's H.264 decoder is, it didn't
        # open and the stream stopped), and its keyframe decodes once PSRAM has room for libvpx's pictures.
        key = (ROOT / "tests/vectors/vp8/p0_keyframes.ivf").read_bytes()
        key = key[32 + 12:32 + 12 + int.from_bytes(key[32:36], "little")]   # the IVF's first frame, a keyframe
        harness = r"""
#include <stdio.h>
#include "esp_heap_caps.h"
#include "muse_vdec.h"
#include "muse_vstream.h"
size_t g_free[3], g_low[3];
int main(int argc, char **argv)
{
    static uint8_t buf[1 << 16];
    FILE *f = fopen(argv[1], "rb");
    uint32_t len = (uint32_t)fread(buf, 1, sizeof(buf), f);
    fclose(f);
    g_free[H_PSRAM] = 0;            /* no PSRAM */
    g_free[H_MAIN] = 24 * 1024;     /* 24 KiB of main SRAM */
    g_free[H_RESERVE] = 4096;
    muse_vdec_t *d = muse_vdec_open_reserve(MUSE_VIDEO_CODEC_VP8, 240, 240, 512 * 1024);
    g_free[H_PSRAM] = 8 << 20;      /* then PSRAM for its pictures (libvpx takes them at the first frame) */
    muse_pic_t pic;
    int rc = d ? (int)muse_vdec_decode(d, buf, len, &pic) : 9;
    printf("%d %d\n", d != NULL, rc);
    return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix="video-admit-vp8-sram-") as tmp:
            tmp = Path(tmp)
            (tmp / "key.ivf").write_bytes(key)
            exe = self.build(tmp, harness, vp8=True)
            r = subprocess.run([str(exe), str(tmp / "key.ivf")], capture_output=True, text=True, timeout=60)
            self.assertEqual((r.returncode, r.stdout.split()), (0, ["1", "1"]), r.stderr)

if __name__ == "__main__":
    unittest.main()
