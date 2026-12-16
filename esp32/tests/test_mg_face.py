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

"""The avatar face (CONFIG_MUSE_AVATAR_FACE, main/mg_face.h): the
face.jpg read over the gadget's own session in ranges, unchanged ETags read
nothing, a store that fails keeps the old picture only when nothing was
written (refused, or failed before the write; else what's stored is read
again, or the old picture was lost), the pairing's end erases it, PNG and
WebP are refused, a baseline JPEG decodes (libjpeg on the host
behind TJpgDec's API, so this runs mg_face_jpeg.c's glue, not the ROM
decoder; skipped without libjpeg), the
scrim keeps text at 4.5:1 over a bright busy picture, and nothing of the
picture, its ETag or the Muse's name is ever logged. Synthetic pictures only
(tests/face_vectors, generated: no person's avatar)."""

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
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MAIN = ROOT / "main"
FAKES = ROOT / "tests/link_fakes"
FACE_FAKES = ROOT / "tests/face_fakes"
VECTORS = ROOT / "tests/face_vectors"
MUSE = ROOT / "components/muse"


def function(text: str, signature: str) -> str:
    start = text.index(signature)
    brace = text.index("{", start)
    depth = 0
    for i in range(brace, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[start:i + 1]
    raise AssertionError(signature)


def libjpeg_flags() -> list[str]:
    """Where libjpeg is (Homebrew or the system), for the decoder behind the fake TJpgDec."""
    for prefix in (os.environ.get("JPEG_PREFIX", ""), "/opt/homebrew", "/usr/local", "/usr"):
        if prefix and Path(prefix, "include/jpeglib.h").exists():
            return [f"-I{prefix}/include", f"-L{prefix}/lib", "-ljpeg"]
    pc = shutil.which("pkg-config")
    if pc:
        r = subprocess.run([pc, "--cflags", "--libs", "libjpeg"], text=True, capture_output=True)
        if r.returncode == 0:
            return r.stdout.split()
    raise unittest.SkipTest("libjpeg not found (brew install jpeg-turbo or libjpeg-dev, or set JPEG_PREFIX)")


def compile_and_run(test: unittest.TestCase, sources: list[Path], args: list[str] = (), extra: list[str] = (),
                    includes: list[Path] = ()) -> str:
    with tempfile.TemporaryDirectory(prefix="face-") as name:
        exe = Path(name) / "a.out"
        cc = shlex.split(os.environ.get("CC", "cc"))
        inc = [f"-I{p}" for p in (*includes, FAKES, MAIN)]
        cmd = [*cc, "-std=c11", "-D_DEFAULT_SOURCE", "-Wall", "-Wextra", "-Werror", *sanitizer_flags(), "-g",
               *inc, *map(str, sources), *extra, "-lm", "-o", str(exe)]
        r = subprocess.run(cmd, text=True, capture_output=True)
        test.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        r = subprocess.run([str(exe), *args], text=True, capture_output=True)
        test.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r.stdout


CORE_HARNESS = r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "mg_face_core.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static cJSON *cJSON_Parse(const char *s) { return cJSON_ParseWithLength(s, strlen(s)); }

static void hdr(face_head_t *h, const char *n, const char *v) { face_head_header(h, n, strlen(n), v, strlen(v)); }

static void t_ranges(void)
{
    /* A 10,000-byte file read in 3,328-byte ranges: 4 ranges, reassembled exactly. */
    enum { N = 10000 };
    static uint8_t file[N], buf[N];
    for (int i = 0; i < N; i++) file[i] = (uint8_t)(i * 7 + 3);
    face_asm_t a = { .buf = buf, .total = N, .have = 0 };
    uint32_t f, l;
    int ranges = 0;
    char range[48];
    while (face_asm_next(&a, 3328, &f, &l)) {
        face_range_header(range, sizeof(range), f, l);
        if (ranges == 0) CHECK(!strcmp(range, "bytes=0-3327"));
        CHECK(l - f + 1 <= 3328);
        /* a range that isn't the next piece is refused and nothing kept */
        CHECK(!face_asm_put(&a, f + 1, file + f + 1, l - f));
        CHECK(face_asm_put(&a, f, file + f, l - f + 1));
        ranges++;
    }
    CHECK(ranges == 4);
    CHECK(a.have == N && !memcmp(buf, file, N));
    CHECK(!strcmp(range, "bytes=9984-9999"));
    /* nothing past the total */
    CHECK(!face_asm_put(&a, N, file, 1));
    printf("ranges ok\n");
}

static void t_head(void)
{
    face_head_t h;
    face_head_reset(&h);
    h.status = 206;
    hdr(&h, "content-range", "bytes 0-0/22972");
    hdr(&h, "ETag", "\"abc123\"");
    CHECK(h.have_total && h.total == 22972 && h.range_start_ok && h.range_start == 0);
    CHECK(!strcmp(h.etag, "\"abc123\""));
    /* the same ETag: unchanged, nothing read */
    CHECK(face_probe_decide(&h, "\"abc123\"", 22972, FACE_JPEG_MAX) == FACE_PROBE_SAME);
    CHECK(face_probe_decide(&h, "\"old\"", 22972, FACE_JPEG_MAX) == FACE_PROBE_CHANGED);
    CHECK(face_probe_decide(&h, "", 0, FACE_JPEG_MAX) == FACE_PROBE_CHANGED);
    /* a weak ETag can't say unchanged; the size decides */
    face_head_reset(&h);
    h.status = 206;
    hdr(&h, "Content-Range", "bytes 0-0/5000");
    hdr(&h, "etag", "W/\"x\"");
    CHECK(h.etag[0] == '\0');
    CHECK(face_probe_decide(&h, "\"x\"", 5000, FACE_JPEG_MAX) == FACE_PROBE_SAME);
    CHECK(face_probe_decide(&h, "\"x\"", 4000, FACE_JPEG_MAX) == FACE_PROBE_CHANGED);
    /* missing, empty, too large, ignored Range, nothing useful */
    face_head_reset(&h); h.status = 404;
    CHECK(face_probe_decide(&h, NULL, 0, FACE_JPEG_MAX) == FACE_PROBE_ABSENT);
    face_head_reset(&h); h.status = 416; hdr(&h, "Content-Range", "bytes */0");
    CHECK(face_probe_decide(&h, NULL, 0, FACE_JPEG_MAX) == FACE_PROBE_ABSENT);
    face_head_reset(&h); h.status = 206; hdr(&h, "Content-Range", "bytes 0-0/40961");
    CHECK(face_probe_decide(&h, NULL, 0, FACE_JPEG_MAX) == FACE_PROBE_TOO_LARGE);
    face_head_reset(&h); h.status = 200; hdr(&h, "Content-Length", "1234");
    CHECK(face_probe_decide(&h, NULL, 0, FACE_JPEG_MAX) == FACE_PROBE_CHANGED);
    face_head_reset(&h); h.status = 206;
    CHECK(face_probe_decide(&h, NULL, 0, FACE_JPEG_MAX) == FACE_PROBE_FAILED);
    face_head_reset(&h); h.status = -1;
    CHECK(face_probe_decide(&h, NULL, 0, FACE_JPEG_MAX) == FACE_PROBE_FAILED);
    face_head_reset(&h); h.status = 500;
    CHECK(face_probe_decide(&h, NULL, 0, FACE_JPEG_MAX) == FACE_PROBE_FAILED);
    /* malformed headers change nothing */
    face_head_reset(&h);
    hdr(&h, "Content-Range", "bytes 5-2/100");
    hdr(&h, "Content-Range", "bytes 0-0/99999999999");
    hdr(&h, "Content-Length", "12x");
    CHECK(!h.have_total && !h.have_length && !h.range_start_ok);
    printf("head ok\n");
}

static void t_sniff(void)
{
    static const uint8_t png[] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0, 0 };
    static const uint8_t webp[] = { 'R', 'I', 'F', 'F', 1, 2, 3, 4, 'W', 'E', 'B', 'P', 'V', 'P', '8', ' ' };
    static const uint8_t jpg[] = { 0xFF, 0xD8, 0xFF, 0xE0 };
    CHECK(face_sniff(png, sizeof(png)) == FACE_FMT_PNG);
    CHECK(face_sniff(webp, sizeof(webp)) == FACE_FMT_WEBP);
    CHECK(face_sniff(jpg, sizeof(jpg)) == FACE_FMT_JPEG);
    CHECK(face_sniff(jpg, 2) == FACE_FMT_UNKNOWN);
    int w, h, s, x0, y0;
    bool prog;
    CHECK(!face_jpeg_frame(png, sizeof(png), &w, &h, &prog));
    /* placement: 480 on 480 one to one; 466 on 466; 233 centered on 480; 960 at 1/2 */
    CHECK(face_place(480, 480, 480, 480, &s, &x0, &y0) && s == 1 && x0 == 0 && y0 == 0);
    CHECK(face_place(466, 466, 466, 466, &s, &x0, &y0) && s == 1);
    CHECK(face_place(240, 240, 480, 480, &s, &x0, &y0) && s == 1 && x0 == 120 && y0 == 120);
    CHECK(face_place(960, 960, 480, 480, &s, &x0, &y0) && s == 2 && x0 == 0);
    CHECK(face_place(512, 512, 466, 466, &s, &x0, &y0) && s == 1 && x0 == -23);
    CHECK(!face_place(100, 100, 480, 480, &s, &x0, &y0));
    CHECK(!face_place(8000, 100, 480, 480, &s, &x0, &y0));
    printf("sniff ok\n");
}

static uint8_t *load(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    CHECK(f);
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc(*len);
    CHECK(fread(p, 1, *len, f) == *len);
    fclose(f);
    return p;
}

static void t_record(const char *jpeg_path, const char *png_path)
{
    size_t jl, pl;
    uint8_t *jpeg = load(jpeg_path, &jl), *png = load(png_path, &pl);
    int w, h;
    bool prog;
    CHECK(face_jpeg_frame(jpeg, jl, &w, &h, &prog) && w == 480 && h == 480 && !prog);
    /* pixel.image on a panel over its bound: the picture shrunk to fit, the aspect kept. */
    {
        int ew, eh;
        face_fit(466, 466, FACE_PIXEL_EDGE_MAX, &ew, &eh);
        CHECK(ew == 466 && eh == 466);
        face_fit(480, 480, FACE_PIXEL_EDGE_MAX, &ew, &eh);
        CHECK(ew == 466 && eh == 466);
        face_fit(720, 360, FACE_PIXEL_EDGE_MAX, &ew, &eh);
        CHECK(ew == 466 && eh == 233);
        static uint16_t big[720 * 360];
        for (int y = 0; y < 360; y++) {
            for (int x = 0; x < 720; x++) {
                big[y * 720 + x] = (uint16_t)((y / 60) << 8 | (x / 60));   /* 60 px tiles */
            }
        }
        face_shrink(big, 720, 360, ew, eh);
        CHECK(big[0] == 0 && big[eh * ew - 1] == (uint16_t)(5 << 8 | 11));
        CHECK(big[(eh / 2) * ew + ew / 2] == (uint16_t)(2 << 8 | 6));   /* row 116 reads 179, column 233 reads 360 */
    }
    /* Segments walked as the ROM's TJpgDec walks them: every marker carries a length. */
    {
        static const uint8_t ok[] = {0xFF, 0xD8, 0xFF, 0xC0, 0, 11, 8, 0, 20, 0, 30, 1, 1, 0x11, 0,
                                     0xFF, 0xDA, 0, 8, 1, 1, 0, 0, 63, 0};
        CHECK(face_jpeg_frame(ok, sizeof(ok), &w, &h, &prog) && w == 30 && h == 20);
        /* A frame a walker that skips fill bytes and FF 01 finds, but the ROM doesn't: for it FF FF and FF 01
         * carry a length (here FF C0: past the end), so it never meets that SOF0 and would decode on stale fields. */
        static const uint8_t fill[] = {0xFF, 0xD8, 0xFF, 0xFF, 0xFF, 0xC0, 0, 11, 8, 0, 20, 0, 30, 1, 1, 0x11, 0,
                                       0xFF, 0xDA, 0, 8, 1, 1, 0, 0, 63, 0};
        CHECK(!face_jpeg_frame(fill, sizeof(fill), &w, &h, &prog));
        static const uint8_t ff01[] = {0xFF, 0xD8, 0xFF, 0x01, 0xFF, 0xC0, 0, 11, 8, 0, 20, 0, 30, 1, 1, 0x11, 0,
                                       0xFF, 0xDA, 0, 8, 1, 1, 0, 0, 63, 0};
        CHECK(!face_jpeg_frame(ff01, sizeof(ff01), &w, &h, &prog));
        /* ...and the ROM's own reading of a fill byte: FF FF with a length of 2 is a segment it steps over. */
        static const uint8_t fill2[] = {0xFF, 0xD8, 0xFF, 0xFF, 0, 4, 0, 0, 0xFF, 0xC0, 0, 11, 8, 0, 20, 0, 30, 1, 1,
                                        0x11, 0, 0xFF, 0xDA, 0, 8, 1, 1, 0, 0, 63, 0};
        CHECK(face_jpeg_frame(fill2, sizeof(fill2), &w, &h, &prog) && w == 30 && h == 20);
        static const uint8_t noframe[] = {0xFF, 0xD8, 0xFF, 0xDA, 0, 8, 1, 1, 0, 0, 63, 0};
        CHECK(!face_jpeg_frame(noframe, sizeof(noframe), &w, &h, &prog));
        static const uint8_t two[] = {0xFF, 0xD8, 0xFF, 0xC0, 0, 11, 8, 0, 20, 0, 30, 1, 1, 0x11, 0,
                                      0xFF, 0xC0, 0, 11, 8, 0, 40, 0, 60, 1, 1, 0x11, 0,
                                      0xFF, 0xDA, 0, 8, 1, 1, 0, 0, 63, 0};
        CHECK(!face_jpeg_frame(two, sizeof(two), &w, &h, &prog));
        uint8_t sof1[sizeof(ok)];
        memcpy(sof1, ok, sizeof(ok));
        sof1[3] = 0xC1;
        CHECK(!face_jpeg_frame(sof1, sizeof(sof1), &w, &h, &prog) && !prog);
        sof1[3] = 0xC2;
        CHECK(!face_jpeg_frame(sof1, sizeof(sof1), &w, &h, &prog) && prog);
    }
    size_t cap = sizeof(face_rec_t) + jl;
    uint8_t *blob = malloc(cap);
    size_t n = face_rec_build(blob, cap, jpeg, (uint32_t)jl, w, h, "\"e1\"", "node-a", "Mika", FACE_SRC_FILE,
                              "/fs/raw/workspace/devices/node-a/face.jpg");
    CHECK(n == cap);
    face_rec_t r;
    const uint8_t *j;
    CHECK(face_rec_check(blob, n, "node-a", &r, &j) == FACE_REC_OK);
    CHECK(r.jpeg_len == jl && !memcmp(j, jpeg, jl) && !strcmp(r.etag, "\"e1\"") && !strcmp(r.name, "Mika"));
    CHECK(r.version == FACE_REC_VERSION && r.source == FACE_SRC_FILE);
    /* The source goes with the record: one blob, one write. */
    uint8_t *ab = malloc(cap);
    const char *u512 = "/api/gadget/identity/avatar?v=dark&size=512&format=jpeg";
    CHECK(face_rec_build(ab, cap, jpeg, (uint32_t)jl, w, h, "\"a1\"", "node-a", "", FACE_SRC_AVATAR, u512) == cap);
    CHECK(face_rec_check(ab, cap, "node-a", &r, &j) == FACE_REC_OK && r.source == FACE_SRC_AVATAR);
    /* Its ETag holds for the URL it was read from only. */
    CHECK(!strcmp(face_rec_etag_for(&r, true, u512), "\"a1\""));
    CHECK(!strcmp(face_rec_etag_for(&r, true, "/api/gadget/identity/avatar?v=dark&size=256&format=jpeg"), ""));
    CHECK(!strcmp(face_rec_etag_for(&r, false, u512), ""));
    /* A version 2 record (no URL with its ETag) still reads; its ETag holds for no URL. */
    uint8_t *v2 = malloc(FACE_REC_V2_SIZE + jl);
    memcpy(v2, ab, FACE_REC_V2_SIZE);
    ((face_rec_t *)v2)->version = 2;
    memcpy(v2 + FACE_REC_V2_SIZE, jpeg, jl);
    CHECK(face_rec_check(v2, FACE_REC_V2_SIZE + jl, "node-a", &r, &j) == FACE_REC_OK && r.source == FACE_SRC_AVATAR);
    CHECK(r.url_crc == 0 && !strcmp(face_rec_etag_for(&r, true, u512), ""));
    free(v2);
    ((face_rec_t *)ab)->source = 7;   /* an unknown source: not trusted */
    CHECK(face_rec_check(ab, cap, "node-a", &r, &j) == FACE_REC_BAD_MAGIC);
    /* A version 1 record (no source field) still reads, as face.jpg. */
    size_t v1n = FACE_REC_V1_SIZE + jl;
    uint8_t *v1 = malloc(v1n);
    memcpy(v1, blob, FACE_REC_V1_SIZE);
    ((face_rec_t *)v1)->version = 1;
    memcpy(v1 + FACE_REC_V1_SIZE, jpeg, jl);
    CHECK(face_rec_check(v1, v1n, "node-a", &r, &j) == FACE_REC_OK && r.source == FACE_SRC_FILE &&
          r.jpeg_len == jl && !memcmp(j, jpeg, jl) && !strcmp(r.name, "Mika"));
    CHECK(face_rec_check(v1, v1n + 4, "node-a", &r, &j) == FACE_REC_BAD_LEN);
    free(v1); free(ab);
    /* another pairing's node: not ours */
    CHECK(face_rec_check(blob, n, "node-b", &r, &j) == FACE_REC_OTHER_NODE);
    CHECK(face_rec_check(blob, n, "", &r, &j) == FACE_REC_OTHER_NODE);
    /* damage: a flipped bit, a cut, a wrong header */
    blob[sizeof(face_rec_t) + jl / 2] ^= 0x10;
    CHECK(face_rec_check(blob, n, "node-a", &r, &j) == FACE_REC_BAD_CRC);
    blob[sizeof(face_rec_t) + jl / 2] ^= 0x10;
    CHECK(face_rec_check(blob, n - 1, "node-a", &r, &j) == FACE_REC_BAD_LEN);
    CHECK(face_rec_check(blob, 10, "node-a", &r, &j) == FACE_REC_SHORT);
    blob[0] ^= 1;
    CHECK(face_rec_check(blob, n, "node-a", &r, &j) == FACE_REC_BAD_MAGIC);
    /* a PNG never makes a record that checks */
    uint8_t *pb = malloc(sizeof(face_rec_t) + pl);
    size_t pn = face_rec_build(pb, sizeof(face_rec_t) + pl, png, (uint32_t)pl, 64, 64, "", "node-a", "", FACE_SRC_FILE, "");
    CHECK(pn && face_rec_check(pb, pn, "node-a", &r, &j) == FACE_REC_BAD_JPEG);
    /* too large to build */
    CHECK(face_rec_build(blob, cap, jpeg, FACE_JPEG_MAX + 1, w, h, "", "n", "", FACE_SRC_FILE, "") == 0);
    free(pb); free(blob); free(jpeg); free(png);
    printf("record ok\n");
}

static void t_sched(void)
{
    face_sched_t s;
    face_sched_init(&s);
    int64_t t = 1000000, until = 0;
    const int64_t S = 1000000;
    CHECK(!face_sched_due(&s, true, t) && !face_sched_wants(&s, t, &until));
    face_sched_on_session(&s, 1, t);              /* an open with nothing owed: no look */
    CHECK(!face_sched_due(&s, true, t));
    face_sched_now(&s, t);                         /* the boot's one look */
    CHECK(face_sched_due(&s, true, t) && !face_sched_due(&s, false, t));   /* never without a session */
    CHECK(face_sched_wants(&s, t, &until) && until == t + 900 * S);        /* the session task, 15 min at most */
    CHECK(!face_sched_wants(&s, t + 900 * S, &until));
    face_sched_on_look(&s, true, t);               /* answered: done, never again by itself */
    CHECK(s.next_us == 0 && !face_sched_wants(&s, t, &until));
    for (int64_t k = 1; k <= 48; k++) {            /* a day of reopens: not one look */
        face_sched_on_session(&s, 1 + (uint64_t)k, t + k * 1800 * S);
        CHECK(!face_sched_due(&s, true, t + k * 1800 * S));
    }
    face_sched_now(&s, t);                         /* face.set / selection / a check: one more */
    face_sched_on_look(&s, true, t);               /* answered, no picture (a 404): done too */
    CHECK(s.next_us == 0 && !face_sched_due(&s, true, t + 60 * S) && !face_sched_due(&s, true, t + 86400 * S));
    face_sched_now(&s, t);
    face_sched_on_session(&s, 100, t);             /* owed and an open: look */
    CHECK(face_sched_due(&s, true, t));
    int waits[6], exp[6] = { 30, 60, 120, 240, 300, 300 };
    for (int i = 0; i < 6; i++) {                  /* failures: 30 s doubling to 5 min, still owed */
        face_sched_on_look(&s, false, t);
        waits[i] = (int)((s.next_us - t) / 1000000);
        CHECK(waits[i] == exp[i]);
    }
    CHECK(s.owed);
    /* A session that drops and opens again keeps the backoff: no look before its 5 min, and the next failure
     * still waits 5 min. */
    for (int k = 1; k <= 29; k++) {
        face_sched_on_session(&s, 100 + (uint64_t)k, t + k * 10 * S);
        CHECK(!face_sched_due(&s, true, t + k * 10 * S));
    }
    face_sched_on_session(&s, 200, t + 300 * S);
    CHECK(face_sched_due(&s, true, t + 300 * S));
    face_sched_on_look(&s, false, t + 300 * S);
    CHECK(s.next_us == t + 600 * S);
    face_sched_on_session(&s, 201, t + 601 * S);   /* its wait over: an owed look goes at the next open */
    CHECK(face_sched_due(&s, true, t + 601 * S));
    face_sched_on_look(&s, true, t);
    face_sched_now(&s, t);
    face_sched_on_look(&s, false, t);
    CHECK((s.next_us - t) / 1000000 == 30);        /* a success resets the backoff */
    face_sched_on_look(&s, true, t);
    /* An open with no face.jpg: one look owed, never holding the session; another open
     * while it's owed (backing off) adds nothing. */
    face_sched_open(&s, t);
    CHECK(s.owed && !s.hold && s.next_us == t && !face_sched_wants(&s, t, NULL));
    face_sched_on_look(&s, false, t);
    int64_t next = s.next_us;
    face_sched_open(&s, t + 1000);
    CHECK(s.next_us == next && !face_sched_wants(&s, t + 1000, NULL));
    face_sched_on_look(&s, true, t);
    /* A held look whose avatar part failed lets go of the session; its retry stays. */
    face_sched_now(&s, t);
    CHECK(face_sched_wants(&s, t, NULL));
    face_sched_on_look(&s, false, t);
    face_sched_unhold(&s);
    CHECK(s.owed && s.next_us > t && !face_sched_wants(&s, t, NULL));
    face_sched_on_look(&s, true, t);
    printf("sched ok\n");
}

static void t_pick_name_set(void)
{
    CHECK(face_pick_after_store(FACE_PICK_UNSET) == FACE_PICK_AVATAR);   /* once */
    CHECK(face_pick_after_store(FACE_PICK_PIXEL) == FACE_PICK_PIXEL);    /* never over the user's pick */
    CHECK(face_pick_after_store(FACE_PICK_AVATAR) == FACE_PICK_AVATAR);
    CHECK(face_avatar_shown(FACE_PICK_AVATAR, true) && !face_avatar_shown(FACE_PICK_AVATAR, false));
    CHECK(!face_avatar_shown(FACE_PICK_PIXEL, true) && !face_avatar_shown(FACE_PICK_UNSET, true));
    char name[FACE_NAME_MAX];
    const char *id = "{\"ok\":true,\"result\":{\"name\":\"  Mika\\n the\\tPanda \",\"avatar\":{}}}";
    CHECK(face_identity_name(id, strlen(id), name, sizeof(name)) && !strcmp(name, "Mika the Panda"));
    CHECK(!face_identity_name("{\"ok\":true,\"result\":{}}", 23, name, sizeof(name)) && name[0] == 0);
    CHECK(!face_identity_name("not json", 8, name, sizeof(name)));
    char small[6];
    const char *u = "{\"result\":{\"name\":\"ab\xc3\xa9\xc3\xa9\"}}";   /* ab + two 2-byte chars */
    CHECK(face_identity_name(u, strlen(u), small, sizeof(small)) && !strcmp(small, "ab\xc3\xa9"));
    const char *cut_at_space = "{\"result\":{\"name\":\"abcd ef\"}}";       /* room for "abcd " */
    CHECK(face_identity_name(cut_at_space, strlen(cut_at_space), small, sizeof(small)) && !strcmp(small, "abcd"));
    const char *cut_after_space = "{\"result\":{\"name\":\"abc \xc3\xa9\xc3\xa9\"}}";   /* "abc " + half a char */
    CHECK(face_identity_name(cut_after_space, strlen(cut_after_space), small, sizeof(small)) && !strcmp(small, "abc"));
    CHECK(!strcmp(face_label(""), "My Muse") && !strcmp(face_label("Mika"), "Mika"));
    /* The Muse's avatar standing in for face.jpg: dark first, a JPEG rendition covering the panel, then the next down. */
    char url[FACE_AVATAR_URL_MAX];
#define AV_ID(img, rend) "{\"ok\":true,\"result\":{\"name\":\"M\",\"avatar\":{\"image\":" img rend "}}}"
#define AV_IMG "{\"light\":\"/api/gadget/identity/avatar?v=light\",\"dark\":\"/api/gadget/identity/avatar?v=dark\"}"
    const char *a1 = AV_ID(AV_IMG, ",\"still_renditions\":{\"sizes\":[128,256,512,1024],\"formats\":[\"jpeg\",\"webp\"]}");
    CHECK(face_avatar_url(a1, strlen(a1), 466, false, url, sizeof(url)) &&
          !strcmp(url, "/api/gadget/identity/avatar?v=dark&size=512&format=jpeg"));
    CHECK(face_avatar_url(a1, strlen(a1), 466, true, url, sizeof(url)) &&
          !strcmp(url, "/api/gadget/identity/avatar?v=dark&size=256&format=jpeg"));
    const char *a2 = AV_ID("{\"light\":\"/api/gadget/identity/avatar?v=light\",\"dark\":\"https://x/y\"}",
                           ",\"still_renditions\":{\"sizes\":[256],\"formats\":[\"webp\"]}");
    CHECK(face_avatar_url(a2, strlen(a2), 466, false, url, sizeof(url)) &&
          !strcmp(url, "/api/gadget/identity/avatar?v=light"));   /* no JPEG copy: the still as given */
    CHECK(!face_avatar_url(a2, strlen(a2), 466, true, url, sizeof(url)) && !url[0]);
    const char *a3 = AV_ID(AV_IMG, ",\"still_renditions\":{\"sizes\":[1024,2048],\"formats\":[\"jpeg\"]}");
    CHECK(face_avatar_url(a3, strlen(a3), 466, false, url, sizeof(url)) && strstr(url, "&size=1024&format=jpeg"));
    CHECK(!face_avatar_url(a3, strlen(a3), 466, true, url, sizeof(url)));
    /* Every size under the panel: the largest first, then the next one down, never the same one again. */
    const char *a4 = AV_ID(AV_IMG, ",\"still_renditions\":{\"sizes\":[128,256,256],\"formats\":[\"jpeg\"]}");
    CHECK(face_avatar_url(a4, strlen(a4), 466, false, url, sizeof(url)) && strstr(url, "&size=256&format=jpeg"));
    CHECK(face_avatar_url(a4, strlen(a4), 466, true, url, sizeof(url)) && strstr(url, "&size=128&format=jpeg"));
    const char *a5 = AV_ID(AV_IMG, ",\"still_renditions\":{\"sizes\":[256],\"formats\":[\"jpeg\"]}");
    CHECK(face_avatar_url(a5, strlen(a5), 466, false, url, sizeof(url)) && strstr(url, "&size=256&format=jpeg"));
    CHECK(!face_avatar_url(a5, strlen(a5), 466, true, url, sizeof(url)));   /* only one: no second look */
    const char *none = "{\"ok\":true,\"result\":{\"avatar\":null}}";
    CHECK(!face_avatar_url(none, strlen(none), 466, false, url, sizeof(url)));
    const char *bad = AV_ID("{\"dark\":\"/api/gadget/identity/avatar?a b\"}", "");
    CHECK(!face_avatar_url(bad, strlen(bad), 466, false, url, sizeof(url)));
    const char *notok = "{\"ok\":false,\"result\":{\"avatar\":{\"image\":" AV_IMG "}}}";
    CHECK(!face_avatar_url(notok, strlen(notok), 466, false, url, sizeof(url)));
    CHECK(!face_avatar_url(a1, strlen(a1), 466, false, url, 40));   /* doesn't fit */
    /* Avatar sync's structural guards: too deep, or a NUL inside a string. */
    char deep[256];
    snprintf(deep, sizeof(deep), "{\"ok\":true,\"result\":{\"avatar\":{\"image\":" AV_IMG
             ",\"x\":[[[[[[[[[[[[1]]]]]]]]]]]]}}}");
    CHECK(!face_avatar_url(deep, strlen(deep), 466, false, url, sizeof(url)));
    const char *nul = AV_ID("{\"dark\":\"/api/gadget/identity/avatar?v=\\u0000\"}", "");
    CHECK(!face_avatar_url(nul, strlen(nul), 466, false, url, sizeof(url)));
    /* A valid "no avatar" vs an invalid or refused identity. */
    CHECK(face_avatar_absent(none, strlen(none)));
    const char *noimg = "{\"ok\":true,\"result\":{\"avatar\":{\"image\":null}}}";
    CHECK(face_avatar_absent(noimg, strlen(noimg)));
    const char *noav = "{\"ok\":true,\"result\":{\"name\":\"M\"}}";
    CHECK(face_avatar_absent(noav, strlen(noav)));
    CHECK(!face_avatar_absent(notok, strlen(notok)) && !face_avatar_absent(bad, strlen(bad)));
    CHECK(!face_avatar_absent(deep, strlen(deep)) && !face_avatar_absent(a1, strlen(a1)));
    const char *noresult = "{\"ok\":true}";
    CHECK(!face_avatar_absent(noresult, strlen(noresult)));
    /* One complete envelope: trailing data, a refused one with a name, a result that isn't an object. */
    face_identity_t fid;
    char a1t[700];
    snprintf(a1t, sizeof(a1t), "%s{}", a1);
    CHECK(!face_identity_parse(a1t, strlen(a1t), 466, &fid) && !fid.name[0] && !fid.url[0]);
    snprintf(a1t, sizeof(a1t), "%s \n\t", a1);
    CHECK(face_identity_parse(a1t, strlen(a1t), 466, &fid) && !strcmp(fid.name, "M") && !fid.absent);
    const char *refused_named = "{\"ok\":false,\"result\":{\"name\":\"X\"}}";
    CHECK(!face_identity_parse(refused_named, strlen(refused_named), 466, &fid) && !fid.name[0]);
    const char *strresult = "{\"ok\":true,\"result\":\"X\"}";
    CHECK(!face_identity_parse(strresult, strlen(strresult), 466, &fid));
    CHECK(face_identity_parse(none, strlen(none), 466, &fid) && fid.absent && !fid.url[0]);
    const char *own = "workspace/devices/n1/face.jpg";
    uint32_t len;
    char etag[FACE_ETAG_MAX];
    const char *code, *msg;
    cJSON *p = cJSON_Parse("{\"path\":\"workspace/devices/n1/face.jpg\",\"byte_len\":22972,\"etag\":\"\\\"e\\\"\"}");
    CHECK(face_set_parse(p, own, FACE_JPEG_MAX, &len, etag, sizeof(etag), &code, &msg) && len == 22972 &&
          !strcmp(etag, "\"e\""));
    cJSON_Delete(p);
    p = cJSON_Parse("{\"path\":\"~/workspace/devices/n1/face.jpg\",\"byte_len\":10}");
    CHECK(face_set_parse(p, own, FACE_JPEG_MAX, &len, etag, sizeof(etag), &code, &msg));
    cJSON_Delete(p);
    p = cJSON_Parse("{\"path\":\"workspace/devices/n2/face.jpg\",\"byte_len\":10}");   /* another gadget's */
    CHECK(!face_set_parse(p, own, FACE_JPEG_MAX, &len, etag, sizeof(etag), &code, &msg) && !strcmp(code, "invalid_params"));
    cJSON_Delete(p);
    p = cJSON_Parse("{\"path\":\"workspace/devices/n1/face.jpg\",\"byte_len\":40961}");
    CHECK(!face_set_parse(p, own, FACE_JPEG_MAX, &len, etag, sizeof(etag), &code, &msg) && !strcmp(code, "too_large"));
    cJSON_Delete(p);
    p = cJSON_Parse("{\"path\":\"workspace/devices/n1/face.jpg\"}");
    CHECK(!face_set_parse(p, own, FACE_JPEG_MAX, &len, etag, sizeof(etag), &code, &msg));
    cJSON_Delete(p);
    printf("pick name set ok\n");
}

static void t_scrim(void)
{
    /* The worst case: a white picture with busy bright noise; every band row
     * must keep white and dim (COLOR_DIM, #8B84A8) text at 4.5:1. */
    enum { W = 466, H = 466 };
    static uint16_t px[W * H];
    uint32_t seed = 1;
    for (int i = 0; i < W * H; i++) {
        seed = seed * 1103515245u + 12345u;
        px[i] = (seed >> 16) & 1 ? 0xFFFF : (uint16_t)(0xC000 | ((seed >> 8) & 0x3FFF));
    }
    face_band_t bands[] = { { 40, 70 }, { 90, 170 }, { 380, 430 } };
    uint8_t dark[H];
    face_scrim_rows(H, bands, 3, H / 12, dark);
    CHECK(dark[0] >= FACE_SCRIM_EDGE && dark[H - 1] >= FACE_SCRIM_EDGE);   /* the edge gradients */
    CHECK(dark[H / 2] == 0);                                                /* the middle clear */
    face_bake(px, W, H, dark, true, 10, false);
    int worst_white = 100000, worst_dim = 100000;
    for (int b = 0; b < 3; b++) {
        for (int y = bands[b].y0; y < bands[b].y1; y++) {
            for (int x = 0; x < W; x++) {
                uint16_t v = px[y * W + x];
                if (!v) continue;   /* the ring band */
                int cw = face_contrast_x100(0xFFFFFF, v), cd = face_contrast_x100(0x8B84A8, v);
                if (cw < worst_white) worst_white = cw;
                if (cd < worst_dim) worst_dim = cd;
            }
        }
    }
    printf("worst contrast white %d.%02d dim %d.%02d\n", worst_white / 100, worst_white % 100, worst_dim / 100,
           worst_dim % 100);
    CHECK(worst_white >= 450 && worst_dim >= 450);
    /* the ring band is black (the avatar never enters it); the middle untouched */
    CHECK(px[(H / 2) * W + 2] == 0 && px[2 * W + W / 2] == 0);
    CHECK(px[(H / 2) * W + W / 2] != 0);
    /* swapped byte order bakes the same picture */
    static uint16_t a[4] = { 0xF800, 0x07E0, 0x001F, 0xFFFF }, sw[4];
    for (int i = 0; i < 4; i++) sw[i] = (uint16_t)((a[i] >> 8) | (a[i] << 8));
    uint8_t d2[1] = { 128 };
    face_bake(a, 4, 1, d2, false, 0, false);
    face_bake(sw, 4, 1, d2, false, 0, true);
    for (int i = 0; i < 4; i++) CHECK(sw[i] == (uint16_t)((a[i] >> 8) | (a[i] << 8)));
    printf("scrim ok\n");
}

/* A w x h picture on a background: an orange block (a "head") from row top0
 * down, columns x0 .. x1 - 1. */
static void block(uint16_t *px, int w, int h, uint16_t bg, int top0, int x0, int x1)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) px[y * w + x] = (y >= top0 && x >= x0 && x < x1) ? 0xFC00 : bg;
}

static uint32_t work[9 * 400 + 128];

static void t_small(void)
{
    /* The small picture's place on each panel (face_small_geom); a head's top row lands on the ear line. */
    face_small_geom_t g, gr;
    face_small_geom(480, 480, &g);
    face_small_geom(466, 466, &gr);
    CHECK(face_small_work_words(480) <= sizeof(work) / sizeof(work[0]));

    /* 480 x 480 (the ESP-Mosaico): the head from row 60 lands its ear row
     * on the panel's ear line, the picture centred, black around. */
    enum { W = 480 };
    static uint16_t px[W * W], ref[W * W];
    const int ear = (60 * g.w + W / 2) / W;            /* row 60, scaled */
    const int hx = g.x0 + (100 * g.w + W / 2) / W;     /* the head's left edge (x 100), scaled */
    block(px, W, W, 0x0000, 60, 100, 380);
    face_small_t sm;
    face_small_draw(px, W, W, false, false, work, &sm);
    CHECK(sm.ear == ear && sm.top == g.ear_y - ear && sm.field == 0);
    CHECK(px[(g.ear_y - 1) * W + W / 2] == 0 && px[g.ear_y * W + W / 2] == 0xFC00);   /* the ears' row */
    CHECK(px[(g.ear_y + g.ear_max) * W + hx - 1] == 0 && px[(g.ear_y + g.ear_max) * W + hx] == 0xFC00);
    for (int y = 0; y < W; y++) {
        CHECK(px[y * W + g.x0 - 1] == 0 && px[y * W + g.x0 + g.w] == 0);   /* black either side */
        if (y < sm.top) CHECK(px[y * W + W / 2] == 0);                      /* and above */
    }
    /* A head lower than the ear row's limit is taken at the limit. */
    block(px, W, W, 0x0000, 200, 100, 380);
    face_small_draw(px, W, W, false, false, work, &sm);
    CHECK(sm.ear == g.ear_max && sm.top == g.ear_y - g.ear_max);
    /* The ear row is found against the picture's own background (the outer
     * ring's median), yet black goes around it. */
    block(px, W, W, 0x2104, 60, 100, 380);
    face_small_draw(px, W, W, false, false, work, &sm);
    CHECK(sm.field == 0x2104 && sm.ear == ear);
    int mid = sm.top + g.h / 2;
    CHECK(px[(sm.top - 5) * W + W / 2] == 0 && px[mid * W + g.x0 / 2] == 0
          && px[mid * W + (g.x0 + hx) / 2] == 0x2104);

    /* An area average, not nearest: 1 px stripes keep their mean and come out
     * in between; a flat field comes back exact. */
    for (int y = 0; y < W; y++)
        for (int x = 0; x < W; x++) px[y * W + x] = (x & 1) ? 0xFFFF : 0x0000;
    face_small_draw(px, W, W, false, false, work, &sm);
    long sum = 0;
    int between = 0;
    for (int y = 0; y < g.h; y++) {
        int yy = sm.top + y;
        if (yy >= W) break;
        for (int x = g.x0; x < g.x0 + g.w; x++) {
            int g6 = (px[yy * W + x] >> 5) & 63;
            sum += g6;
            between += g6 > 8 && g6 < 55;
        }
    }
    int rows = W - sm.top < g.h ? W - sm.top : g.h;
    double mean = (double)sum / ((double)rows * g.w);
    printf("stripes: mean g %.2f of 63, %d of %d pixels in between\n", mean, between, rows * g.w);
    CHECK(mean > 31.0 && mean < 32.5 && between > rows * g.w / 2);

    /* Byte-swapped panels (LVGL's swapped order) come out the same, swapped. */
    block(ref, W, W, 0x0000, 60, 100, 380);
    for (int i = 0; i < W * W; i++) px[i] = (uint16_t)((ref[i] >> 8) | (ref[i] << 8));
    face_small_draw(ref, W, W, false, false, work, &sm);
    face_small_t sw_sm;
    face_small_draw(px, W, W, false, true, work, &sw_sm);
    CHECK(sw_sm.top == sm.top && sw_sm.ear == sm.ear);
    for (int i = 0; i < W * W; i++) CHECK(px[i] == (uint16_t)((ref[i] >> 8) | (ref[i] << 8)));

    /* A round 466 panel: the ear row on its ear line, black outside the picture. */
    enum { R = 466 };
    static uint16_t rp[R * R];
    const int ear_r = (60 * gr.w + R / 2) / R;
    block(rp, R, R, 0x0000, 60, 100, 366);
    face_small_draw(rp, R, R, true, false, work, &sm);
    CHECK(sm.ear == ear_r && sm.top == gr.ear_y - ear_r);
    CHECK((rp[(gr.ear_y - 1) * R + R / 2] >> 11) <= 1 && rp[gr.ear_y * R + R / 2] == 0xFC00);
    for (int y = 0; y < R; y++) CHECK(rp[y * R + gr.x0 - 1] == 0 && rp[y * R + gr.x0 + gr.w] == 0);

    /* The scrim's bands: a band over the black above the picture is dropped
     * (its fade would only dim the ears); one reaching into it is kept. */
    face_band_t b[4] = { { 21, 45 }, { 55, 110 }, { 127, 164 }, { 440, 456 } };
    CHECK(face_small_bands(b, 4, 155) == 2 && b[0].y0 == 127 && b[1].y0 == 440);
    face_band_t c[4] = { { 21, 45 }, { 55, 110 }, { 127, 164 }, { 440, 456 } };
    CHECK(face_small_bands(c, 4, 180) == 1 && c[0].y0 == 440);
    printf("small ok\n");
}

int main(int argc, char **argv)
{
    t_ranges();
    t_head();
    t_sniff();
    t_record(argv[1], argv[2]);
    t_sched();
    t_pick_name_set();
    t_scrim();
    t_small();
    (void)argc;
    return 0;
}
"""

JPEG_HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_face_core.h"
#include "mg_face_jpeg.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static uint8_t *load(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    CHECK(f);
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc(*len);
    CHECK(fread(p, 1, *len, f) == *len);
    fclose(f);
    return p;
}

/* Leaves the stack below main's frame dirty, where the decoder's locals land next. */
__attribute__((noinline)) static void dirty_stack(void)
{
    volatile uint8_t junk[16384];
    memset((void *)junk, 0xA5, sizeof(junk));
}

static void rgb(uint16_t v, int *r, int *g, int *b)
{
    *r = ((v >> 11) & 31) * 255 / 31;
    *g = ((v >> 5) & 63) * 255 / 63;
    *b = (v & 31) * 255 / 31;
}

int main(int argc, char **argv)
{
    (void)argc;
    const char *dir = argv[1];
    char path[512];
    size_t len;
    int w, h, s, r, g, b;
    static uint16_t px[480 * 480];
    /* 480x480 baseline on a 480 panel: one to one; the synthetic head is
     * orange in the middle, the background near black, the rim white. */
    snprintf(path, sizeof(path), "%s/synthetic_480.jpg", dir);
    uint8_t *j = load(path, &len);
    dirty_stack();   /* the decoder's JDEC starts zeroed whatever the stack held */
    const char *err = mg_face_jpeg_decode(j, len, px, 480, 480, &w, &h, &s);
    CHECK(err == NULL && w == 480 && h == 480 && s == 1);
    rgb(px[230 * 480 + 240], &r, &g, &b);
    CHECK(r > 180 && b < 120);
    rgb(px[10 * 480 + 10], &r, &g, &b);
    CHECK(r < 40 && g < 40 && b < 40);
    rgb(px[230 * 480 + 240 + 160], &r, &g, &b);
    CHECK(r > 200 && g > 200 && b > 200);
    /* ...and on a 466 panel: one to one, the middle kept, 7 px cut each side */
    static uint16_t p466[466 * 466];
    CHECK(mg_face_jpeg_decode(j, len, p466, 466, 466, &w, &h, &s) == NULL && s == 1);
    rgb(p466[223 * 466 + 233], &r, &g, &b);
    CHECK(r > 180);
    /* a cut stream is refused, nothing half drawn kept by the caller */
    CHECK(mg_face_jpeg_decode(j, len / 2, px, 480, 480, &w, &h, &s) != NULL);
    /* The same file with FF FF (or FF 01) spliced before its SOF0: a walker that skips fill bytes finds the frame,
     * the ROM reads a length there and never does, so the decode is refused before the decoder runs. */
    {
        size_t at = 2;
        while (at + 4 < len && !(j[at] == 0xFF && j[at + 1] == 0xC0)) {
            at += 2 + ((size_t)j[at + 2] << 8 | j[at + 3]);
        }
        CHECK(at + 4 < len);
        uint8_t *spliced = malloc(len + 2);
        CHECK(spliced);
        for (int k = 0; k < 2; k++) {
            memcpy(spliced, j, at);
            spliced[at] = 0xFF;
            spliced[at + 1] = k ? 0x01 : 0xFF;
            memcpy(spliced + at + 2, j + at, len - at);
            int fw, fh;
            bool fp;
            CHECK(!face_jpeg_frame(spliced, len + 2, &fw, &fh, &fp));
            dirty_stack();
            CHECK(mg_face_jpeg_decode(spliced, len + 2, px, 480, 480, &w, &h, &s) != NULL);
        }
        free(spliced);
    }
    free(j);
    /* 233x233 centered on 480: black around it */
    snprintf(path, sizeof(path), "%s/synthetic_233.jpg", dir);
    j = load(path, &len);
    CHECK(mg_face_jpeg_decode(j, len, px, 480, 480, &w, &h, &s) == NULL && w == 233);
    CHECK(px[5 * 480 + 5] == 0 && px[240 * 480 + 5] == 0);
    rgb(px[235 * 480 + 240], &r, &g, &b);
    CHECK(r > 150);
    free(j);
    /* progressive, PNG and WebP: refused by name */
    snprintf(path, sizeof(path), "%s/synthetic_480_progressive.jpg", dir);
    j = load(path, &len);
    err = mg_face_jpeg_decode(j, len, px, 480, 480, &w, &h, &s);
    CHECK(err && strstr(err, "progressive"));
    free(j);
    snprintf(path, sizeof(path), "%s/synthetic_64.png", dir);
    j = load(path, &len);
    err = mg_face_jpeg_decode(j, len, px, 480, 480, &w, &h, &s);
    CHECK(err && strstr(err, "PNG refused"));
    free(j);
    snprintf(path, sizeof(path), "%s/synthetic_64.webp", dir);
    j = load(path, &len);
    err = mg_face_jpeg_decode(j, len, px, 480, 480, &w, &h, &s);
    CHECK(err && strstr(err, "WebP refused"));
    free(j);
    printf("jpeg ok\n");
    return 0;
}
"""

# rec_write() and rec_erase() from main/mg_face.c over an in-memory NVS that
# can fail a write: the old record stays unless the new one is written whole.
STORE_HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_face_core.h"

typedef int esp_err_t;
typedef uint32_t nvs_handle_t;
typedef struct { size_t used_entries, free_entries, available_entries, total_entries, namespace_count; } nvs_stats_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NVS_NOT_FOUND 0x1102
#define ESP_ERR_NVS_NOT_ENOUGH_SPACE 0x1105
#define NVS_READWRITE 1
#define NVS_READONLY 0
#define FACE_NS "mg_face"
#define FACE_KEY_REC "rec"
#define ESP_LOGW(tag, ...) do { (void)tag; printf("W "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define ESP_LOGI(tag, ...) do { (void)tag; printf("I "); printf(__VA_ARGS__); printf("\n"); } while (0)
static const char *TAG = "mg.face";
#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

/* The flash: one record and the partition's entries (NVS keeps the old value
 * until a new one is written whole, so a write needs room beside it). */
static uint8_t *s_rec;
static size_t s_len;
static size_t s_total = 4032, s_free = 4000;
static int s_fail_set;          /* the next set fails half way (a power cut / flash error) */

static const char *esp_err_to_name(esp_err_t e) { return e == ESP_OK ? "ESP_OK" : "error"; }
static esp_err_t nvs_get_stats(const char *part, nvs_stats_t *st)
{
    (void)part;
    memset(st, 0, sizeof(*st));
    st->total_entries = s_total;
    st->free_entries = s_free;
    return ESP_OK;
}
static esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h) { (void)ns; (void)mode; *h = 1; return ESP_OK; }
static void nvs_close(nvs_handle_t h) { (void)h; }
static esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
static esp_err_t nvs_get_blob(nvs_handle_t h, const char *k, void *v, size_t *n)
{
    (void)h; (void)k; (void)v;
    if (!s_len) return ESP_ERR_NVS_NOT_FOUND;
    *n = s_len;
    return ESP_OK;
}
static esp_err_t nvs_erase_key(nvs_handle_t h, const char *k)
{
    (void)h; (void)k;
    if (s_len) s_free += face_nvs_entries((uint32_t)s_len);
    free(s_rec); s_rec = NULL; s_len = 0;
    return ESP_OK;
}
static esp_err_t nvs_set_blob(nvs_handle_t h, const char *k, const void *v, size_t n)
{
    (void)h; (void)k;
    size_t need = face_nvs_entries((uint32_t)n);
    if (need > s_free) return ESP_ERR_NVS_NOT_ENOUGH_SPACE;   /* the old value stays */
    if (s_fail_set) { s_fail_set = 0; return ESP_FAIL; }       /* never completes: old kept */
    s_free -= need;
    if (s_len) s_free += face_nvs_entries((uint32_t)s_len);
    free(s_rec);
    s_rec = malloc(n);
    memcpy(s_rec, v, n);
    s_len = n;
    return ESP_OK;
}
static unsigned s_store_refused;
/* Something else's write (a token, a setting): two entries. */
static bool other_write(void) { if (s_free < 2) return false; s_free -= 2; return true; }

@REC_WRITE@

@REC_ERASE@

static uint8_t *pic(size_t n, uint8_t fill) { uint8_t *p = malloc(n); memset(p, fill, n); return p; }

int main(void)
{
    uint8_t *a = pic(20000, 'a'), *b = pic(30000, 'b'), *c = pic(40000, 'c');
    /* the Mosaico's 128 KB NVS: the cap is the full 40 KB */
    CHECK(face_nvs_cap(4032) == FACE_JPEG_MAX);
    bool tried = false;
    CHECK(rec_write(a, 20000, &tried) == ESP_OK && tried && s_len == 20000 && s_rec[0] == 'a');
    /* a write that fails keeps the old record here, but it was tried: the caller reads back what NVS holds */
    s_fail_set = 1;
    CHECK(rec_write(b, 30000, &tried) != ESP_OK && tried);
    CHECK(s_len == 20000 && s_rec[0] == 'a');
    /* a write that succeeds replaces it, beside the old one */
    CHECK(rec_write(b, 30000, &tried) == ESP_OK && s_len == 30000 && s_rec[0] == 'b');
    /* full NVS: the face is refused before anything is written (old kept), the reserve stays for tokens and
     * settings */
    size_t before = s_free;
    s_free = 1100;   /* 4032 total: the reserve is 1008 */
    CHECK(face_nvs_plan(4032, 1100, 0, 40000) == FACE_NVS_REFUSE);   /* within the size cap: the reserve refuses it */
    CHECK(rec_write(c, 40000, &tried) == ESP_ERR_NVS_NOT_ENOUGH_SPACE && !tried);
    CHECK(s_len == 30000 && s_rec[0] == 'b' && s_free >= 1008);
    for (int i = 0; i < 100; i++) CHECK(other_write());   /* a token write never fails for the face */
    s_free = before;
    /* the StopWatch's 48 KB NVS (1512 entries): a smaller cap, replaced in place when two don't fit */
    nvs_erase_key(1, FACE_KEY_REC);
    s_total = 1512; s_free = 1512 - 126 - 200;
    uint32_t cap = face_nvs_cap(1512);
    printf("cap 1512 entries: %u bytes\n", (unsigned)cap);
    CHECK(cap >= 12000 && cap < 20000);
    CHECK(rec_write(a, cap, &tried) == ESP_OK && s_len == cap);
    CHECK(face_nvs_plan(1512, (uint32_t)s_free, (uint32_t)s_len, cap) == FACE_NVS_IN_PLACE);
    CHECK(rec_write(b, cap, &tried) == ESP_OK && s_rec[0] == 'b');
    CHECK(s_free >= 378);   /* a quarter of 1512 */
    rec_erase("test");
    CHECK(s_len == 0);
    free(a); free(b); free(c); free(s_rec);
    printf("store ok\n");
    return 0;
}
"""


# The Size kept across a reboot (NVS key "size" in mg_face, Large unless Small
# was saved), drawn again on the face task when it changes (never on the
# caller's: Settings runs on LVGL's task), and erased with the face's other
# keys: size_save/size_load/mg_face_size_set/face_size_changed from
# main/mg_face.c and config_erase_face() from main/config_store.c over an
# NVS that survives the "reboot".
SIZE_HARNESS = r"""
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_face_core.h"

typedef int esp_err_t;
typedef uint32_t nvs_handle_t;
#define ESP_OK 0
#define ESP_ERR_NVS_NOT_FOUND 0x1102
#define NVS_READWRITE 1
#define NVS_READONLY 0
#define CONFIG_STORE_FACE_NS "mg_face"
#define FACE_NS CONFIG_STORE_FACE_NS
#define FACE_KEY_SIZE "size"
#define ESP_LOGI(tag, ...) do { (void)tag; printf("I "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define ESP_LOGW(tag, ...) do { (void)tag; printf("W "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
static const char *TAG = "mg.face";
typedef int portMUX_TYPE;
static portMUX_TYPE s_mux;
static int s_crit;
#define taskENTER_CRITICAL(m) do { (void)(m); s_crit++; } while (0)
#define taskEXIT_CRITICAL(m) do { (void)(m); s_crit--; } while (0)

/* The flash: mg_face's keys, kept across a reboot. */
static struct { char key[16]; uint8_t v; bool set; } s_nvs[8];
static int find(const char *k)
{
    for (int i = 0; i < 8; i++) if (s_nvs[i].set && !strcmp(s_nvs[i].key, k)) return i;
    return -1;
}
static const char *esp_err_to_name(esp_err_t e) { return e == ESP_OK ? "ESP_OK" : "error"; }
static esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h)
{
    CHECK(!strcmp(ns, "mg_face"));
    (void)mode;
    *h = 1;
    return ESP_OK;
}
static void nvs_close(nvs_handle_t h) { (void)h; }
static esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
static esp_err_t nvs_get_u8(nvs_handle_t h, const char *k, uint8_t *v)
{
    (void)h;
    int i = find(k);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    *v = s_nvs[i].v;
    return ESP_OK;
}
static esp_err_t nvs_set_u8(nvs_handle_t h, const char *k, uint8_t v)
{
    (void)h;
    int i = find(k);
    for (int j = 0; i < 0 && j < 8; j++) if (!s_nvs[j].set) i = j;
    CHECK(i >= 0);
    snprintf(s_nvs[i].key, sizeof(s_nvs[i].key), "%s", k);
    s_nvs[i].v = v;
    s_nvs[i].set = true;
    return ESP_OK;
}
static esp_err_t nvs_erase_key(nvs_handle_t h, const char *k)
{
    (void)h;
    int i = find(k);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    s_nvs[i].set = false;
    return ESP_OK;
}

static face_pick_t s_pick;
static bool s_have;
static face_size_t s_size;
static bool s_size_made;
static atomic_bool s_size_dirty;
static int s_kicks;   /* the worker started (mg_face.c's face_kick) */
static void face_kick(void) { s_kicks++; }
static int s_renders;
static face_size_t s_rendered;
static void face_show_stored(void) { s_renders++; s_rendered = s_size; }   /* the re-render, at the Size now */

@SIZE_SAVE@
@SIZE_LOAD@
@SIZE_NOW@
@SIZE_CHANGED@
@SIZE_SET@
@SIZE_SMALL@
@ERASE@

/* face_task's step for it (main/mg_face.c), and a reboot (RAM gone, NVS kept). */
/* The worker's pass (face_work_once): what a kick started. */
static void task_tick(void) { if (atomic_exchange(&s_size_dirty, false)) face_size_changed(); }
static void reboot(void) { s_size = (face_size_t)77; atomic_store(&s_size_dirty, false); s_size = size_load(); }

int main(void)
{
    reboot();
    CHECK(s_size == FACE_SIZE_LARGE && !mg_face_size_small());   /* nothing saved: Large */
    s_pick = FACE_PICK_AVATAR;
    s_have = true;
    mg_face_size_set(true);
    CHECK(mg_face_size_small() && s_renders == 0 && find("size") < 0);   /* the face task saves and draws */
    task_tick();
    CHECK(s_renders == 1 && s_rendered == FACE_SIZE_SMALL && find("size") >= 0);
    task_tick();
    mg_face_size_set(true);   /* the same Size: nothing to draw again */
    task_tick();
    CHECK(s_renders == 1);
    reboot();
    CHECK(s_size == FACE_SIZE_SMALL);   /* kept across a reboot */
    mg_face_size_set(false);
    task_tick();
    CHECK(s_renders == 2 && s_rendered == FACE_SIZE_LARGE);
    reboot();
    CHECK(s_size == FACE_SIZE_LARGE);
    /* Pixel Muse showing: saved, nothing drawn (the avatar face draws it when picked) */
    s_pick = FACE_PICK_PIXEL;
    mg_face_size_set(true);
    task_tick();
    CHECK(s_renders == 2);
    reboot();
    CHECK(s_size == FACE_SIZE_SMALL);
    /* no picture stored yet: nothing drawn either */
    s_pick = FACE_PICK_AVATAR;
    s_have = false;
    mg_face_size_set(false);
    task_tick();
    CHECK(s_renders == 2);
    /* erased with the face's other keys (Forget, Reset pairing, a Link setup, face.erase) */
    nvs_set_u8(1, "size", FACE_SIZE_SMALL);
    nvs_set_u8(1, "pick", FACE_PICK_AVATAR);
    CHECK(config_erase_face());
    CHECK(find("size") < 0 && find("pick") < 0);
    reboot();
    CHECK(s_size == FACE_SIZE_LARGE);
    /* anything else stored reads as Large */
    nvs_set_u8(1, "size", 7);
    reboot();
    CHECK(s_size == FACE_SIZE_LARGE);
    CHECK(s_crit == 0);
    printf("size ok\n");
    return 0;
}
"""


AVATAR_HARNESS = r"""
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_face_core.h"
#include "cJSON.h"
/* (the fake cJSON's missing helpers, as the library's) */
static cJSON *cJSON_AddObjectToObject(cJSON *o, const char *name) { return cJSON_AddItemToObject(o, name, cJSON_CreateObject()); }
#include "avatar_identity.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define ESP_LOGI(tag, ...) do { (void)tag; printf("I "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define ESP_LOGW(tag, ...) do { (void)tag; printf("W "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define FACE_MALLOC(n) malloc(n)
static const char *TAG = "mg.face";
typedef int portMUX_TYPE;
static portMUX_TYPE s_mux;
#define taskENTER_CRITICAL(m) (void)(m)
#define taskEXIT_CRITICAL(m) (void)(m)
static struct { int width, height; } s_board = { 466, 466 }, *muse_board = &s_board;

static bool s_have, s_from_avatar;
static face_rec_t s_rec;
static char s_name[FACE_NAME_MAX], s_path[FACE_PATH_MAX] = "/fs/raw/workspace/devices/n1/face.jpg";
static char s_refused[FACE_ETAG_MAX], s_avatar_refused[FACE_ETAG_MAX];
static uint32_t s_avatar_refused_url;
static uint32_t s_cap = FACE_JPEG_MAX;
static face_sched_t s_sched;
static atomic_uint s_forgets;
static unsigned s_forgets_seen;
static int64_t s_now = 1000000;
static int64_t now_us(void) { return s_now; }

/* The session: scripted answers, in order. */
typedef struct { const char *path; bool gadget; int status; uint32_t total; const char *etag; const char *body; } reply_t;
static reply_t s_script[8];
static void (*s_on_request)(void);
static int s_turn, s_turns;
static bool face_request(const char *path, const char *const *headers, uint8_t *buf, size_t cap, face_head_t *head,
                         size_t *got, bool gadget)
{
    (void)headers;
    CHECK(s_turn < s_turns);
    reply_t r = s_script[s_turn++];
    if (s_on_request) { void (*f)(void) = s_on_request; s_on_request = NULL; f(); }   /* meanwhile, on another task */
    CHECK(strstr(path, r.path) != NULL && gadget == r.gadget);
    face_head_reset(head);
    *got = 0;
    if (r.status <= 0) {
        head->status = -1;
        return false;
    }
    head->status = r.status;
    if (r.total) {
        char cr[48];
        snprintf(cr, sizeof(cr), "bytes 0-0/%u", (unsigned)r.total);
        face_head_header(head, "Content-Range", 13, cr, strlen(cr));
    }
    if (r.etag) face_head_header(head, "ETag", 4, r.etag, strlen(r.etag));
    if (r.body && buf) {
        size_t n = strlen(r.body);
        CHECK(n <= cap);
        memcpy(buf, r.body, n);
        *got = n;
    }
    return true;
}
static void script(int n, const reply_t *r) { memcpy(s_script, r, sizeof(reply_t) * (size_t)n); s_turns = n; s_turn = 0; }

static char s_stored_path[FACE_AVATAR_URL_MAX];
static const char *s_store_err;
static int s_stores;
static const char *fetch_store(const face_head_t *probe, const char *path, bool gadget, uint32_t *len, int *w, int *h)
{
    s_stores++;
    snprintf(s_stored_path, sizeof(s_stored_path), "%s", path);
    if (s_store_err) return s_store_err;
    s_have = true;
    s_from_avatar = gadget;
    snprintf(s_rec.etag, sizeof(s_rec.etag), "%s", probe->etag);
    s_rec.version = FACE_REC_VERSION;
    s_rec.url_crc = face_url_crc(path);   /* the record keeps the URL its ETag came from */
    s_rec.jpeg_len = probe->total;
    *len = probe->total;
    *w = *h = 466;
    return NULL;
}
static void set_last(const char *fmt, const char *what) { (void)fmt; (void)what; }
/* face.set: the command pending, and the results sent for it (noise_ctrl_send_command_result) */
typedef uint32_t noise_ctrl_session_generation_t;
static bool s_set_pending;
static noise_ctrl_session_generation_t s_set_gen;
static char s_set_id[64];
static uint32_t s_set_seq;
static int s_results, s_results_ok;
static char s_result_code[32];
static void noise_ctrl_send_command_result(noise_ctrl_session_generation_t gen, const char *id, cJSON *result)
{
    (void)gen; (void)id;
    s_results++;
    s_results_ok += cJSON_IsTrue(cJSON_GetObjectItem(result, "ok"));
    cJSON *e = cJSON_GetObjectItem(cJSON_GetObjectItem(result, "error"), "code");
    snprintf(s_result_code, sizeof(s_result_code), "%s", e && e->valuestring ? e->valuestring : "");
    cJSON_Delete(result);
}
static void accept_set(void) { s_set_pending = true; s_set_seq++; snprintf(s_set_id, sizeof(s_set_id), "r1"); }
@SET@
static void read_name(void) {}
static int s_name_saves, s_erases;
static void name_save(const char *name)
{
    (void)name;
    s_name_saves++;
}

/* The boot's load: the stored record (flash), drawn by fakes. */
static char s_node[FACE_NODE_MAX] = "n1";
static face_pick_t s_pick;
static uint8_t *s_flash;
static size_t s_flash_len;
static bool s_flash_fails;   /* the record is there but can't be read now */
static uint8_t *rec_read(size_t *len)
{
    *len = s_flash_len;
    if (!s_flash || s_flash_fails) return NULL;
    uint8_t *b = malloc(s_flash_len);
    memcpy(b, s_flash, s_flash_len);
    return b;
}
static bool rec_absent(void) { return !s_flash; }
static face_size_t size_now(void) { return FACE_SIZE_LARGE; }
static uint16_t *face_render(const uint8_t *jpeg, size_t len, face_size_t size, const char **why, int *iw, int *ih,
                             int *scale)
{
    (void)jpeg; (void)len; (void)size; (void)why;
    *iw = *ih = 480;
    *scale = 1;
    return malloc(4);
}
static void face_plain_render(const uint8_t *jpeg, size_t len) { (void)jpeg; (void)len; }
static void face_plain_drop(void) {}
__attribute__((unused)) static const char *rec_bad_size(void) { return NULL; }
/* the owner now (the pixel pack's), and whether a record counts as its: always (0), or by its owner field (1) */
static uint8_t s_owner_now[32] = { 1 };
static int s_owner_mode;
__attribute__((unused)) static bool face_owner_now(uint8_t out[32]) { memcpy(out, s_owner_now, 32); return true; }
__attribute__((unused)) static bool face_rec_is_mine(const face_rec_t *r, const uint8_t *o)
{
    return !s_owner_mode || face_rec_owned_by(r, o);
}
static bool face_pixel_key(const uint8_t *jpeg, size_t len, uint8_t key[32]) { (void)jpeg; (void)len; (void)key; return false; }
static void face_pixel_identity(const uint8_t key[32], bool ok, bool stored) { (void)key; (void)ok; (void)stored; }
static void face_pixel_identity_locked(const uint8_t key[32], bool ok, bool stored) { (void)key; (void)ok; (void)stored; }
static void pub_take(void) {}
static void pub_give(void) {}
static bool s_unread;
static void rec_erase(const char *why) { (void)why; }
static void face_apply(uint16_t *px) { free(px); }

@FORGOT@
@NAME_STORE@
@REFUSED@
@AVATAR_LOOK@
static bool face_record_unread(void);
@FACE_LOOK@
@BOOT_LOAD@
@UNREAD@

static uint8_t *load(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    CHECK(f);
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    rewind(f);
    uint8_t *p = malloc(*len);
    CHECK(fread(p, 1, *len, f) == *len);
    fclose(f);
    return p;
}

#define ID(name, rend) "{\"ok\":true,\"result\":{\"name\":\"" name "\",\"avatar\":{\"image\":{\"dark\":" \
    "\"/api/gadget/identity/avatar?v=dark\"}" rend "}}}"
#define JPEGS ",\"still_renditions\":{\"sizes\":[256,512],\"formats\":[\"jpeg\"]}"

static void reset(void)
{
    s_have = s_from_avatar = false;
    memset(&s_rec, 0, sizeof(s_rec));
    s_name[0] = s_avatar_refused[0] = '\0';
    s_avatar_refused_url = 0;
    s_stores = s_name_saves = s_erases = 0;
    s_store_err = NULL;
    atomic_store(&s_forgets, 0);
    s_forgets_seen = 0;
    face_sched_init(&s_sched);
    face_sched_now(&s_sched, s_now);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    /* The source is the record's: after a reboot the stored avatar still stands in (looked at
     * again), and a record from before the source field reads as face.jpg (kept). */
    size_t jl;
    uint8_t *jpeg = load(argv[1], &jl);
    s_flash_len = sizeof(face_rec_t) + jl;
    s_flash = malloc(s_flash_len);
    CHECK(face_rec_build(s_flash, s_flash_len, jpeg, (uint32_t)jl, 480, 480, "\"a1\"", "n1", "", FACE_SRC_AVATAR,
                         "/api/gadget/identity/avatar?v=dark&size=512&format=jpeg"));
    reset();
    face_boot_load();
    CHECK(s_have && s_from_avatar);
    reply_t again[] = {
        { "/face.jpg", false, 404, 0, NULL, NULL },
        { "/api/gadget/identity", true, 200, 0, NULL, "{\"ok\":true,\"result\":{\"avatar\":null}}" },
    };
    script(2, again);
    face_look(false, 0);
    CHECK(s_turn == 2);
    face_rec_t v1;
    memcpy(&v1, s_flash, sizeof(v1));
    v1.version = 1;
    memcpy(s_flash, &v1, FACE_REC_V1_SIZE);
    memmove(s_flash + FACE_REC_V1_SIZE, s_flash + sizeof(face_rec_t), jl);
    s_flash_len = FACE_REC_V1_SIZE + jl;
    reset();
    face_boot_load();
    CHECK(s_have && !s_from_avatar);
    free(s_flash);
    s_flash = NULL;
    free(jpeg);
    printf("source with the record ok\n");

    /* No face.jpg, an avatar whose 512 px copy is over the cap: the 256 px one is stored. */
    reset();
    reply_t big[] = {
        { "/face.jpg", false, 404, 0, NULL, NULL },
        { "/api/gadget/identity", true, 200, 0, NULL, ID("Mika", JPEGS) },
        { "size=512&format=jpeg", true, 206, FACE_JPEG_MAX + 1, "\"a512\"", NULL },
        { "size=256&format=jpeg", true, 206, 9000, "\"a256\"", NULL },
    };
    script(4, big);
    face_look(false, 0);
    CHECK(s_turn == 4 && s_stores == 1 && strstr(s_stored_path, "size=256&format=jpeg"));
    CHECK(s_have && s_from_avatar && !strcmp(s_name, "Mika") && !s_sched.owed);
    printf("smaller rendition ok\n");

    /* The same ETag on another rendition URL (ETags come from length and times, not the URL): fetched, since
     * the stored ETag holds only for the URL it was read from; on the same URL it's up to date. */
    reset();
    reply_t first[] = {
        { "/face.jpg", false, 404, 0, NULL, NULL },
        { "/api/gadget/identity", true, 200, 0, NULL, ID("Mika", JPEGS) },
        { "size=512&format=jpeg", true, 206, 9000, "\"e7\"", NULL },
    };
    script(3, first);
    face_look(false, 0);
    CHECK(s_stores == 1 && strstr(s_stored_path, "size=512&format=jpeg"));
    script(3, first);
    face_look(false, 0);
    CHECK(s_turn == 3 && s_stores == 1);   /* same URL, same ETag: up to date */
    reply_t moved[] = {
        { "/face.jpg", false, 404, 0, NULL, NULL },
        { "/api/gadget/identity", true, 200, 0, NULL,
          ID("Mika", ",\"still_renditions\":{\"sizes\":[256,600],\"formats\":[\"jpeg\"]}") },
        { "size=600&format=jpeg", true, 206, 9000, "\"e7\"", NULL },
    };
    script(3, moved);
    face_look(false, 0);
    CHECK(s_turn == 3 && s_stores == 2 && strstr(s_stored_path, "size=600&format=jpeg"));
    printf("etag per url ok\n");

    /* A copy refused on one URL (not a baseline JPEG) doesn't hide another URL's copy with the same ETag. */
    reset();
    s_store_err = "PNG refused: the face takes a baseline JPEG";
    script(3, first);
    face_look(false, 0);
    CHECK(s_stores == 1 && !s_have);
    s_store_err = NULL;
    script(3, first);
    face_look(false, 0);
    CHECK(s_turn == 3 && s_stores == 1);   /* the same URL and ETag: still refused, not read again */
    script(3, moved);
    face_look(false, 0);
    CHECK(s_turn == 3 && s_stores == 2 && s_have && strstr(s_stored_path, "size=600&format=jpeg"));
    printf("refused per url ok\n");

    /* An untagged copy (no ETag): read again on every look, its length alone saying nothing (another picture of
     * the same length at the same URL is a change). */
    reset();
    reply_t untagged[] = {
        { "/face.jpg", false, 404, 0, NULL, NULL },
        { "/api/gadget/identity", true, 200, 0, NULL, ID("Mika", JPEGS) },
        { "size=512&format=jpeg", true, 206, 9000, NULL, NULL },
    };
    script(3, untagged);
    face_look(false, 0);
    CHECK(s_stores == 1 && s_have);
    script(3, untagged);
    face_look(false, 0);
    CHECK(s_turn == 3 && s_stores == 2);
    printf("untagged read again ok\n");

    /* The boot's read of the stored record failed (it's there, not "none") and face.jpg answers 404: the avatar
     * isn't stored over the unread record; the look is retried. */
    reset();
    static uint8_t rec_bytes[64];
    s_flash = rec_bytes;
    s_flash_len = sizeof(rec_bytes);
    s_flash_fails = true;
    face_boot_load();
    CHECK(s_unread && !s_have);
    reply_t absent[] = {
        { "/face.jpg", false, 404, 0, NULL, NULL },
        { "/api/gadget/identity", true, 200, 0, NULL, ID("Mika", JPEGS) },
        { "size=512&format=jpeg", true, 206, 9000, "\"a512\"", NULL },
    };
    script(3, absent);
    face_look(false, 0);
    CHECK(s_turn == 1 && s_stores == 0 && s_flash == rec_bytes && s_erases == 0 && s_sched.owed);
    s_flash_fails = false;
    s_flash = NULL;
    s_unread = false;
    printf("unread record kept ok\n");

    /* The same, but this look's retry reads the record and it's face.jpg's: kept, and no avatar asked for or
     * stored over it. */
    reset();
    size_t fl;
    uint8_t *fj = load(argv[1], &fl);
    s_flash_len = sizeof(face_rec_t) + fl;
    s_flash = malloc(s_flash_len);
    CHECK(face_rec_build(s_flash, s_flash_len, fj, (uint32_t)fl, 480, 480, "\"f1\"", "n1", "", FACE_SRC_FILE,
                         "/fs/raw/workspace/devices/n1/face.jpg"));
    s_flash_fails = true;
    face_boot_load();
    CHECK(s_unread && !s_have);
    s_flash_fails = false;   /* the retry reads it */
    script(3, absent);
    face_look(false, 0);
    CHECK(s_turn == 1 && s_stores == 0 && s_have && !s_from_avatar && !s_unread && s_erases == 0);
    free(s_flash);
    s_flash = NULL;
    free(fj);
    printf("recovered face.jpg record kept ok\n");

    /* A malformed identity that carries a name (nested past avatar sync's 12 levels): nothing taken from
     * it, neither the name nor a picture, and it's retried after the usual wait. */
    reset();
    reply_t bad[] = {
        { "/face.jpg", false, 404, 0, NULL, NULL },
        { "/api/gadget/identity", true, 200, 0, NULL,
          "{\"ok\":true,\"result\":{\"name\":\"Mallory\",\"avatar\":{\"image\":{\"dark\":"
          "\"/api/gadget/identity/avatar?v=dark\"}}},\"x\":[[[[[[[[[[[[[1]]]]]]]]]]]]]}" },
    };
    script(2, bad);
    face_look(false, 0);
    CHECK(s_turn == 2 && s_name_saves == 0 && !s_name[0] && s_stores == 0 && s_sched.owed);
    /* A refused envelope carrying a name, and a valid one with trailing data: no save, nothing taken. */
    const char *trick[] = {
        "{\"ok\":false,\"result\":{\"name\":\"X\",\"avatar\":{\"image\":{\"dark\":"
        "\"/api/gadget/identity/avatar?v=dark\"}}}}",
        "{\"ok\":true,\"result\":{\"name\":\"X\",\"avatar\":{\"image\":{\"dark\":"
        "\"/api/gadget/identity/avatar?v=dark\"}}}}{}",
        "{\"ok\":true,\"result\":\"X\"}",
    };
    for (int i = 0; i < 3; i++) {
        reset();
        reply_t t2[] = {
            { "/face.jpg", false, 404, 0, NULL, NULL },
            { "/api/gadget/identity", true, 200, 0, NULL, trick[i] },
        };
        script(2, t2);
        face_look(false, 0);
        CHECK(s_turn == 2 && s_name_saves == 0 && !s_name[0] && s_stores == 0 && s_sched.owed);
    }
    printf("malformed identity ok\n");

    /* A failure that may pass (no answer from the Gadget API) stays owed: looked at again
     * after the usual wait, and then stored. */
    reset();
    reply_t down[] = {
        { "/face.jpg", false, 404, 0, NULL, NULL },
        { "/api/gadget/identity", true, -1, 0, NULL, NULL },
    };
    script(2, down);
    face_look(false, 0);
    CHECK(s_sched.owed && s_sched.next_us == s_now + FACE_RETRY_FIRST_MS * 1000LL && !s_have);
    CHECK(!face_sched_wants(&s_sched, s_now, NULL));   /* retried later; the session isn't held for it */
    reply_t up[] = {
        { "/face.jpg", false, 404, 0, NULL, NULL },
        { "/api/gadget/identity", true, 200, 0, NULL, ID("Mika", JPEGS) },
        { "size=512&format=jpeg", true, 206, 9000, "\"a512\"", NULL },
    };
    script(3, up);
    face_look(false, 0);
    CHECK(!s_sched.owed && s_have && s_from_avatar);
    /* A broken read or store, too. */
    reset();
    s_store_err = "a range wasn't answered";
    script(3, up);
    face_look(false, 0);
    CHECK(s_sched.owed && !s_have);
    /* An answer is done: no avatar yet, or a copy refused (never read again). */
    reset();
    reply_t none[] = {
        { "/face.jpg", false, 404, 0, NULL, NULL },
        { "/api/gadget/identity", true, 200, 0, NULL, "{\"ok\":true,\"result\":{\"avatar\":null}}" },
    };
    script(2, none);
    face_look(false, 0);
    CHECK(!s_sched.owed && !s_have);
    /* A refused identity (ok false) isn't "no avatar": retried, and the face already stored stays. */
    reset();
    s_have = true;
    s_from_avatar = true;
    reply_t refused[] = {
        { "/face.jpg", false, 404, 0, NULL, NULL },
        { "/api/gadget/identity", true, 200, 0, NULL, "{\"ok\":false,\"error\":{\"code\":\"busy\"}}" },
    };
    script(2, refused);
    face_look(false, 0);
    CHECK(s_sched.owed && s_have && s_from_avatar && s_stores == 0);
    reset();
    s_store_err = "PNG refused: the face takes a baseline JPEG";
    script(3, up);
    face_look(false, 0);
    CHECK(!s_sched.owed && !strcmp(s_avatar_refused, "\"a512\""));
    printf("retry ok\n");

    /* A face.jpg stored before stays when the file goes: the avatar isn't asked. */
    reset();
    s_have = true;
    s_from_avatar = false;
    reply_t gone[] = { { "/face.jpg", false, 404, 0, NULL, NULL } };
    script(1, gone);
    face_look(false, 0);
    CHECK(s_turn == 1 && s_have && !s_from_avatar && !s_sched.owed);
    printf("face.jpg kept ok\n");

    /* The Muse's name: none saved once a Forget is pending (a Forget during its write: RACE_HARNESS). */
    reset();
    atomic_store(&s_forgets, 1);
    name_store("Mika");
    CHECK(s_name_saves == 0 && !s_name[0]);
    printf("name forget ok\n");

    /* A face.set accepted while a background look's probe is out: that look's 404 doesn't answer it (not_found);
     * the face.set's own look (forced, the next pass) does, from its own probe. */
    reset();
    s_set_pending = false;
    s_results = s_results_ok = 0;
    s_on_request = accept_set;
    reply_t bg[] = {
        { "/face.jpg", false, 404, 0, NULL, NULL },
        { "/api/gadget/identity", true, 200, 0, NULL, "{\"ok\":true,\"result\":{\"avatar\":null}}" },
    };
    script(2, bg);
    face_look(false, 0);
    CHECK(s_set_pending && s_results == 0);   /* left for its own look */
    reply_t own[] = { { "/face.jpg", false, 206, 14834, "\"f9\"", NULL } };
    script(1, own);
    face_look(true, s_set_seq);   /* the pass claims the face.set pending with its look */
    CHECK(!s_set_pending && s_results == 1 && s_results_ok == 1);
    printf("face.set answered by its own look ok\n");

    /* A stored untagged face.jpg's validator (its length) stands only for the owner that supplied it: on its own VM
     * the same length is unchanged; after a VM change (same node) a same-length untagged face.jpg is read again. */
    s_owner_mode = 1;
    for (int changed = 0; changed < 2; changed++) {
        reset();
        snprintf(s_name, sizeof(s_name), "Muse");
        s_have = true;
        s_from_avatar = false;
        s_rec.version = FACE_REC_VERSION;
        s_rec.jpeg_len = 14834;
        memset(s_rec.owner, 0x11, sizeof(s_rec.owner));
        memset(s_owner_now, changed ? 0x22 : 0x11, sizeof(s_owner_now));
        reply_t same_len[] = { { "/face.jpg", false, 206, 14834, NULL, NULL } };
        script(1, same_len);
        face_look(false, 0);
        CHECK(s_stores == changed);
    }
    s_owner_mode = 0;
    memset(s_owner_now, 1, sizeof(s_owner_now));
    printf("validator only for its owner ok\n");

    /* After a known owner change, another owner's face.jpg record doesn't keep the new VM's avatar out: on a 404
     * its avatar is fetched (the old picture stays until it's stored); this owner's face.jpg stays, as before. */
    s_owner_mode = 1;
    for (int changed = 0; changed < 2; changed++) {
        reset();
        s_have = true;
        s_from_avatar = false;
        memset(s_rec.owner, 0x11, sizeof(s_rec.owner));
        memset(s_owner_now, changed ? 0x22 : 0x11, sizeof(s_owner_now));
        reply_t absent[] = {
            { "/face.jpg", false, 404, 0, NULL, NULL },
            { "/api/gadget/identity", true, 200, 0, NULL, ID("Mika", JPEGS) },
            { "size=512&format=jpeg", true, 206, 9000, "\"n512\"", NULL },
        };
        script(changed ? 3 : 1, absent);
        face_look(false, 0);
        CHECK(s_turn == (changed ? 3 : 1) && s_stores == changed);
        CHECK(changed ? s_from_avatar : !s_from_avatar);
    }
    s_owner_mode = 0;
    memset(s_owner_now, 1, sizeof(s_owner_now));
    printf("foreign face.jpg lets the avatar stand in ok\n");

    /* A face.set accepted after its pass claimed none (an unforced look), before the look began: the background look
     * doesn't answer it (nor a previously refused ETag as "up to date"); its own forced look does. */
    reset();
    s_results = s_results_ok = 0;
    s_set_pending = false;
    s_have = true;
    s_from_avatar = false;
    snprintf(s_refused, sizeof(s_refused), "\"bad\"");
    accept_set();
    reply_t refused_tag[] = { { "/face.jpg", false, 206, 14834, "\"bad\"", NULL } };
    script(1, refused_tag);
    face_look(false, 0);
    CHECK(s_set_pending && s_results == 0);
    reply_t own_look[] = { { "/face.jpg", false, 206, 14834, "\"good\"", NULL } };
    script(1, own_look);
    face_look(true, s_set_seq);
    CHECK(!s_set_pending && s_results == 1 && s_results_ok == 1);
    s_refused[0] = '\0';
    printf("face.set never answered by a background look ok\n");
    return 0;
}
"""

# A changed picture read and stored (fetch_store from main/mg_face.c) over a scripted session: ranges, or a
# server that answers the whole file at once (200) for a copy that fits one range.
# mg_face_tick (main/mg_face.c) over the real schedule: a session closed and replaced between two ticks is a new open.
TICK_HARNESS = r"""
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mg_face_core.h"
#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
typedef int portMUX_TYPE;
static portMUX_TYPE s_mux;
#define taskENTER_CRITICAL(m) (void)(m)
#define taskEXIT_CRITICAL(m) (void)(m)
enum { NOISE_TASK_WAIT_FACE = 3 };
static void noise_ctrl_task_hold(int why, uint32_t ms) { (void)why; (void)ms; }
static atomic_bool s_enabled = true;
static int64_t s_now = 1000000;
static int64_t now_us(void) { return s_now; }
static uint32_t s_live;
static uint32_t noise_ctrl_session_live(void) { return s_live; }
static int s_kicks;
static void face_kick(void) { s_kicks++; }
static bool s_loaded = true, s_have, s_from_avatar;
static face_sched_t s_sched;
static uint64_t s_gen;
static uint32_t s_open_session;
static int64_t s_hold_until;
static face_rec_t s_rec;
static uint8_t s_owner_now[32];
static bool face_owner_now(uint8_t out[32]) { memcpy(out, s_owner_now, 32); return true; }
static bool face_rec_is_mine(const face_rec_t *r, const uint8_t *o) { return face_rec_owned_by(r, o); }
@TICK@
int main(void)
{
    face_sched_init(&s_sched);
    s_live = 5;
    mg_face_tick();                                   /* an open, no face.jpg stored: one look */
    CHECK(face_sched_due(&s_sched, true, s_now));
    face_sched_on_look(&s_sched, true, s_now);        /* it ran */
    s_now += 1000000;
    mg_face_tick();                                   /* the same session: nothing more */
    CHECK(!face_sched_due(&s_sched, true, s_now));
    s_live = 6;                                       /* closed and replaced within one pass of the transport */
    s_now += 1000000;
    mg_face_tick();
    CHECK(face_sched_due(&s_sched, true, s_now));     /* a new session: its look runs */
    printf("replaced session looks ok\n");
    /* A face.jpg stored: no look per open, but after a known owner change (another owner's record) each open
     * looks again, as with no face.jpg, so the new VM's avatar can stand in. */
    face_sched_on_look(&s_sched, true, s_now);
    s_have = true;
    s_from_avatar = false;
    memset(s_rec.owner, 0x11, 32);
    memset(s_owner_now, 0x11, 32);
    s_live = 7;
    s_now += 1000000;
    mg_face_tick();
    CHECK(!face_sched_due(&s_sched, true, s_now));    /* this owner's face.jpg: no per-open look */
    memset(s_owner_now, 0x22, 32);
    s_live = 8;
    s_now += 1000000;
    mg_face_tick();
    CHECK(face_sched_due(&s_sched, true, s_now));     /* another owner's: a look this open */
    printf("foreign record looks per open ok\n");
    return 0;
}
"""

# A look keyed to its session (main/mg_face.c face_request and its callbacks, over a session faked here): a session
# closed mid-look gets no further request, so nothing asks the phone to open another.
SESSION_HARNESS = r"""
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_face_core.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define ESP_LOGI(tag, ...) do { (void)tag; printf("I "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define ESP_LOGW(tag, ...) do { (void)tag; printf("W "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define FACE_MALLOC(n) malloc(n)
#define FACE_CHUNK_MAX 8192
static const char *TAG = "mg.face";
typedef int portMUX_TYPE;
static portMUX_TYPE s_mux;
#define taskENTER_CRITICAL(m) (void)(m)
#define taskEXIT_CRITICAL(m) (void)(m)
static int64_t now_us(void) { return 1000000; }
static size_t noise_ctrl_req_max_body(void) { return 8192; }
static atomic_uint s_forgets;
static unsigned s_forgets_seen;
static bool s_have, s_from_avatar;
static face_rec_t s_rec;
static face_pick_t s_pick;
static char s_node[FACE_NODE_MAX] = "n1", s_name[FACE_NAME_MAX];
static face_size_t size_now(void) { return FACE_SIZE_LARGE; }
static uint16_t *face_render(const uint8_t *jpeg, size_t len, face_size_t size, const char **why, int *iw, int *ih,
                             int *scale)
{
    (void)jpeg; (void)len; (void)size; (void)why;
    *iw = *ih = 233;
    *scale = 1;
    return malloc(4);
}
static void face_plain_render(const uint8_t *jpeg, size_t len) { (void)jpeg; (void)len; }
static void face_plain_drop(void) {}
__attribute__((unused)) static const char *rec_bad_size(void) { return NULL; }
/* the owner now (the pixel pack's), and whether a record counts as its: always (0), or by its owner field (1) */
static uint8_t s_owner_now[32] = { 1 };
static int s_owner_mode;
__attribute__((unused)) static bool face_owner_now(uint8_t out[32]) { memcpy(out, s_owner_now, 32); return true; }
__attribute__((unused)) static bool face_rec_is_mine(const face_rec_t *r, const uint8_t *o)
{
    return !s_owner_mode || face_rec_owned_by(r, o);
}
static bool face_pixel_key(const uint8_t *jpeg, size_t len, uint8_t key[32]) { (void)jpeg; (void)len; (void)key; return false; }
static void face_pixel_identity_locked(const uint8_t key[32], bool ok, bool stored) { (void)key; (void)ok; (void)stored; }
static void pub_take(void) {}
static void pub_give(void) {}
static bool s_unread;
static void pick_save(face_pick_t pick) { (void)pick; }
static void face_apply(uint16_t *px) { free(px); }
static uint8_t *s_written;
static size_t s_written_len;
static uint8_t *rec_read(size_t *len) { *len = 0; return NULL; }   /* none stored before */
typedef int esp_err_t;
#define ESP_OK 0
static esp_err_t rec_write(const uint8_t *blob, size_t len, bool *tried)
{
    *tried = true;
    free(s_written);
    s_written = malloc(len);
    memcpy(s_written, blob, len);
    s_written_len = len;
    return ESP_OK;
}

/* The session (noise_control.c's side): one session number while open, 0 once closed; every range a 206 of the file,
 * answered at once; it closes after its first answer when asked to. */
#define FACE_REQ_MS 15000
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) (ms)
#define pdTRUE 1
typedef int *SemaphoreHandle_t;
static int s_lock_buf, s_done_count;
static SemaphoreHandle_t s_req_lock = &s_lock_buf;
static int xSemaphoreTake(SemaphoreHandle_t s, unsigned t) {
    (void)t;
    if (s == &s_done_count) { if (s_done_count) { s_done_count--; return pdTRUE; } return 0; }
    return pdTRUE;
}
static void xSemaphoreGive(SemaphoreHandle_t s) { if (s == &s_done_count) s_done_count++; }
typedef void (*noise_ctrl_req_cb)(void *ctx, int status, const uint8_t *data, size_t len, bool end);
typedef void (*noise_ctrl_req_hdr_cb)(void *ctx, const char *name, size_t nl, const char *value, size_t vl);
typedef struct {
    SemaphoreHandle_t done;
    uint32_t gen;
    face_head_t head;
    uint8_t *buf;
    size_t cap, len;
    bool overflow, finished;
} face_req_t;
static face_req_t s_req = { &s_done_count, 0, { 0 }, NULL, 0, 0, false, false };
static const uint8_t *s_file;
static size_t s_file_len;
static uint32_t s_live = 7, s_look_session;
static bool s_close_after_first;
static int s_opens;
static uint32_t noise_ctrl_session_live(void) { return s_live; }
static void noise_ctrl_req_cancel(int64_t id) { (void)id; }
static int64_t serve(const char *const *headers, noise_ctrl_req_cb cb, noise_ctrl_req_hdr_cb hdr, void *ctx)
{
    s_opens++;
    unsigned first = 0, last = 0;
    CHECK(headers && !strcmp(headers[0], "Range") && sscanf(headers[1], "bytes=%u-%u", &first, &last) == 2);
    if (last >= s_file_len) last = (unsigned)s_file_len - 1;
    char v[64];
    snprintf(v, sizeof(v), "bytes %u-%u/%u", first, last, (unsigned)s_file_len);
    hdr(ctx, "Content-Range", 13, v, strlen(v));
    hdr(ctx, "ETag", 4, "\"r1\"", 4);
    cb(ctx, 206, s_file + first, last - first + 1, true);
    if (s_close_after_first) s_live = 0;   /* the session closes (the phone went away) */
    return s_opens;
}
static int64_t noise_ctrl_req_open_bound_hdr(uint32_t session, bool gadget, const char *verb, const char *path,
                                             const char *const *headers, bool end, noise_ctrl_req_cb cb,
                                             noise_ctrl_req_hdr_cb hdr, void *ctx)
{
    (void)session; (void)gadget; (void)verb; (void)path; (void)end;
    return serve(headers, cb, hdr, ctx);
}

@REQ@
@FORGOT@
static bool rec_absent(void) { return false; }   /* (every store here is written) */
static void face_stored_gone(const char *damaged, bool again) { (void)damaged; (void)again; }
static bool face_record_unread(void) { return false; }   /* (nothing left unread by the fake above) */
@FETCH@

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    CHECK(f);
    static uint8_t jpeg[20000];
    s_file_len = fread(jpeg, 1, sizeof(jpeg), f);
    fclose(f);
    s_file = jpeg;
    CHECK(s_file_len > 8192);   /* more than one range */
    face_head_t probe;
    face_head_reset(&probe);
    probe.status = 206;
    char cr[64];
    snprintf(cr, sizeof(cr), "bytes 0-0/%u", (unsigned)s_file_len);
    face_head_header(&probe, "Content-Range", 13, cr, strlen(cr));
    face_head_header(&probe, "ETag", 4, "\"r1\"", 4);
    uint32_t got_len = 0;
    int w = 0, h = 0;
    /* The look's session stays open: every range read, stored. */
    s_look_session = 7;
    CHECK(fetch_store(&probe, "/a?size=512", true, &got_len, &w, &h) == NULL && s_have && s_opens >= 2);
    /* It closes after the first range: no further request (none to open a session again), nothing stored. */
    s_have = false;
    s_opens = 0;
    s_close_after_first = true;
    CHECK(fetch_store(&probe, "/a?size=512", true, &got_len, &w, &h) != NULL && !s_have && s_opens == 1);
    /* A session open again is another one: the look that was the old one's asks nothing on it. */
    s_live = 8;
    s_close_after_first = false;
    s_opens = 0;
    CHECK(fetch_store(&probe, "/a?size=512", true, &got_len, &w, &h) != NULL && s_opens == 0);
    printf("look ends with its session ok\n");
    free(s_written);
    return 0;
}
"""

# A face.erase while a store commits (fetch_store's last forget check, its saved pick, its pixel key and its picture,
# and mg_face_forget, from main/mg_face.c, on two threads): the erase lands wholly before the commit (the store goes)
# or wholly after it (it erases all of it); never in between with the store's pick saved or its key published after.
RACE_HARNESS = r"""
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mg_face_core.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define ESP_LOGI(tag, ...) do { (void)tag; printf("I "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define ESP_LOGW(tag, ...) do { (void)tag; printf("W "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define FACE_MALLOC(n) malloc(n)
#define FACE_CHUNK_MAX 8192
#define FACE_REQ_MS 15000
#define FACE_PSRAM_BSS
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
static const char *TAG = "mg.face";
typedef int portMUX_TYPE;
static portMUX_TYPE s_mux;
#define taskENTER_CRITICAL(m) (void)(m)
#define taskEXIT_CRITICAL(m) (void)(m)
static int64_t now_us(void) { return 1000000; }
static size_t noise_ctrl_req_max_body(void) { return 8192; }
static atomic_uint s_forgets;
static unsigned s_forgets_seen;
static atomic_bool s_size_dirty;
static bool s_have, s_from_avatar, s_unread, s_shown;
static face_rec_t s_rec;
static face_pick_t s_pick;
static face_size_t s_size;
static char s_node[FACE_NODE_MAX] = "n1", s_name[FACE_NAME_MAX];
static face_size_t size_now(void) { return FACE_SIZE_LARGE; }
static void (*s_during_render)(void);   /* the boot's load: what happens while it decodes the stored picture */
static uint16_t *face_render(const uint8_t *jpeg, size_t len, face_size_t size, const char **why, int *iw, int *ih,
                             int *scale)
{
    (void)jpeg; (void)len; (void)size; (void)why;
    *iw = *ih = 233;
    *scale = 1;
    if (s_during_render) { void (*f)(void) = s_during_render; s_during_render = NULL; f(); }
    return malloc(4);
}
static void face_plain_render(const uint8_t *jpeg, size_t len) { (void)jpeg; (void)len; }
static void face_plain_drop(void) {}
__attribute__((unused)) static const char *rec_bad_size(void) { return NULL; }
/* the owner now (the pixel pack's), and whether a record counts as its: always (0), or by its owner field (1) */
static uint8_t s_owner_now[32] = { 1 };
static int s_owner_mode;
__attribute__((unused)) static bool face_owner_now(uint8_t out[32]) { memcpy(out, s_owner_now, 32); return true; }
__attribute__((unused)) static bool face_rec_is_mine(const face_rec_t *r, const uint8_t *o)
{
    return !s_owner_mode || face_rec_owned_by(r, o);
}
static void face_plain_apply(bool show) { (void)show; }
/* The stored record (flash) the boot's load reads. */
static uint8_t *s_flash;
static size_t s_flash_len;
static uint8_t *rec_read(size_t *len)
{
    *len = s_flash_len;
    if (!s_flash) return NULL;
    uint8_t *b = malloc(s_flash_len);
    memcpy(b, s_flash, s_flash_len);
    return b;
}
static bool rec_absent(void) { return !s_flash; }
static bool rec_erase(const char *why) { (void)why; return true; }
static char s_saved_name[FACE_NAME_MAX];   /* the Muse's name in NVS */
static bool s_erase_in_name, s_name_after_ack;
static void start_erase(void);
static atomic_bool s_erased;
static void name_save(const char *name)
{
    if (s_erase_in_name) {   /* the erase comes as the name is about to be written */
        s_erase_in_name = false;
        start_erase();
    }
    s_name_after_ack |= atomic_load(&s_erased);   /* written after the erase answered */
    snprintf(s_saved_name, sizeof(s_saved_name), "%s", name);
}

/* What the user sees: the screen's picture, the saved pick (NVS) and the pixel pack's key. */
static bool s_picture;
static int s_saved_pick = -1;   /* -1: none saved */
static int s_key = 0;           /* 1: the face's key published (its pack shows), 0: none */
static uint8_t *s_written;
static bool s_erase_in_write, s_written_after_ack;
typedef int esp_err_t;
#define ESP_OK 0
static esp_err_t rec_write(const uint8_t *blob, size_t len, bool *tried)
{
    (void)blob; (void)len;
    *tried = true;
    if (s_erase_in_write) {   /* the erase comes just as the store writes */
        s_erase_in_write = false;
        start_erase();
    }
    s_written_after_ack |= atomic_load(&s_erased);   /* written after the erase answered */
    s_written = (uint8_t *)1;
    return ESP_OK;
}
static bool config_erase_face(void)
{
    s_written = NULL;
    s_saved_pick = -1;
    s_saved_name[0] = '\0';
    free(s_flash);
    s_flash = NULL;
    return true;
}
static bool face_pixel_key(const uint8_t *jpeg, size_t len, uint8_t key[32]) { (void)jpeg; (void)len; memset(key, 1, 32); return true; }
static atomic_uint s_face_gen;
static void face_pixel_gen_bump(void) { atomic_fetch_add(&s_face_gen, 1); }
static void face_pixel_identity_locked(const uint8_t key[32], bool ok, bool stored)
{
    (void)key;
    if (stored) face_pixel_gen_bump();
    s_key = ok;
}
static bool face_pixel_export_wait(void) { return true; }
static atomic_bool s_forget_export_stuck;
static void face_kick(void) {}
static void muse_ui_face_bg_set(uint16_t *px) { s_picture = px != NULL; free(px); }
static void face_apply(uint16_t *px) { if (px) { muse_ui_face_bg_set(px); s_shown = true; } }

/* The lock: a real mutex. */
typedef pthread_mutex_t *SemaphoreHandle_t;
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) (ms)
#define pdTRUE 1
static SemaphoreHandle_t xSemaphoreCreateMutexWithCaps(unsigned caps)
{
    (void)caps;
    pthread_mutex_t *m = malloc(sizeof(*m));
    pthread_mutex_init(m, NULL);
    return m;
}
static void vSemaphoreDeleteWithCaps(SemaphoreHandle_t m) { pthread_mutex_destroy(m); free(m); }
static int s_done_count;
static pthread_mutex_t s_done_buf;
static SemaphoreHandle_t s_req_lock;
static int xSemaphoreTake(SemaphoreHandle_t s, unsigned t)
{
    (void)t;
    if (s == &s_done_buf) { if (s_done_count) { s_done_count--; return pdTRUE; } return 0; }
    pthread_mutex_lock(s);
    return pdTRUE;
}
static void xSemaphoreGive(SemaphoreHandle_t s) { if (s == &s_done_buf) s_done_count++; else pthread_mutex_unlock(s); }
static void face_pixel_identity(const uint8_t key[32], bool ok, bool stored);

/* The session: the avatar's one range, answered at once. */
typedef void (*noise_ctrl_req_cb)(void *ctx, int status, const uint8_t *data, size_t len, bool end);
typedef void (*noise_ctrl_req_hdr_cb)(void *ctx, const char *name, size_t nl, const char *value, size_t vl);
typedef struct {
    SemaphoreHandle_t done;
    uint32_t gen;
    face_head_t head;
    uint8_t *buf;
    size_t cap, len;
    bool overflow, finished;
} face_req_t;
static face_req_t s_req = { &s_done_buf, 0, { 0 }, NULL, 0, 0, false, false };
static const uint8_t *s_file;
static size_t s_file_len;
static uint32_t s_look_session = 7;
static uint32_t noise_ctrl_session_live(void) { return 7; }
static void noise_ctrl_req_cancel(int64_t id) { (void)id; }
static int64_t noise_ctrl_req_open_bound_hdr(uint32_t session, bool gadget, const char *verb, const char *path,
                                             const char *const *headers, bool end, noise_ctrl_req_cb cb,
                                             noise_ctrl_req_hdr_cb hdr, void *ctx)
{
    (void)session; (void)gadget; (void)verb; (void)path; (void)end;
    unsigned first = 0, last = 0;
    CHECK(headers && sscanf(headers[1], "bytes=%u-%u", &first, &last) == 2);
    if (last >= s_file_len) last = (unsigned)s_file_len - 1;
    char v[64];
    snprintf(v, sizeof(v), "bytes %u-%u/%u", first, last, (unsigned)s_file_len);
    hdr(ctx, "Content-Range", 13, v, strlen(v));
    hdr(ctx, "ETag", 4, "\"r1\"", 4);
    cb(ctx, 206, s_file + first, last - first + 1, true);
    return 1;
}

/* The erase, on another thread, once the store is past its checks (from its first pick save). */
static pthread_t s_eraser;
static bool s_erase_in_save;
@FORGET_DECL@
static void *erase(void *arg) { (void)arg; mg_face_forget("face.erase"); atomic_store(&s_erased, true); return NULL; }
static void start_erase(void)
{
    pthread_create(&s_eraser, NULL, erase, NULL);
    for (int i = 0; i < 200 && !atomic_load(&s_erased); i++) nanosleep(&(struct timespec){0, 1000000}, NULL);
}
static void pick_save(face_pick_t pick)
{
    if (s_erase_in_save) {
        s_erase_in_save = false;
        start_erase();
    }
    s_saved_pick = (int)pick;
}

@LOCK@
@REQ@
@FORGOT@
/* (every store here is written) */
static void face_stored_gone(const char *damaged, bool again) { (void)damaged; (void)again; }
static bool face_record_unread(void) { return false; }   /* (nothing left unread by the fake above) */
@FETCH@
@FORGET@
@FORGET_NOW@
@BOOT@
@NAME_STORE@
static void erase_now(void) { mg_face_forget("face.erase"); }

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    CHECK(f);
    static uint8_t jpeg[20000];
    s_file_len = fread(jpeg, 1, sizeof(jpeg), f);
    fclose(f);
    s_file = jpeg;
    s_req_lock = xSemaphoreCreateMutexWithCaps(0);
    face_head_t probe;
    face_head_reset(&probe);
    probe.status = 206;
    char cr[64];
    snprintf(cr, sizeof(cr), "bytes 0-0/%u", (unsigned)s_file_len);
    face_head_header(&probe, "Content-Range", 13, cr, strlen(cr));
    face_head_header(&probe, "ETag", 4, "\"r1\"", 4);
    uint32_t got_len = 0;
    int w = 0, h = 0;
    /* The first picture (no pick yet): the erase comes once it's past its forget checks. */
    s_pick = FACE_PICK_UNSET;
    s_erase_in_save = true;
    fetch_store(&probe, "/a?size=512", true, &got_len, &w, &h);
    pthread_join(s_eraser, NULL);
    CHECK(atomic_load(&s_erased));
    /* After the erase answered: no saved pick, no pixel key, no record. */
    CHECK(s_saved_pick == -1);
    CHECK(s_key == 0);
    CHECK(!s_written);
    /* ...and the screen lets go at the worker's next pass (the erase's kick). */
    CHECK(atomic_load(&s_forgets) != s_forgets_seen);
    s_forgets_seen = atomic_load(&s_forgets);
    face_forget_now();
    CHECK(!s_picture && !s_have && s_key == 0);
    printf("erase during a store ok\n");
    /* The erase lands just as a store writes its record: once the erase has answered, the record is never written
     * again, so a restart right after finds none. */
    atomic_store(&s_erased, false);
    s_written_after_ack = false;
    s_have = false;
    s_pick = FACE_PICK_AVATAR;
    s_erase_in_write = true;
    fetch_store(&probe, "/a?size=512", true, &got_len, &w, &h);
    pthread_join(s_eraser, NULL);
    CHECK(atomic_load(&s_erased) && !s_written_after_ack && !s_written);
    s_forgets_seen = atomic_load(&s_forgets);
    face_forget_now();
    printf("erase as a store writes ok\n");
    /* The boot's load, with a face.erase while it decodes the stored picture: nothing of the record shows or is
     * published, then or after the erase's pass. */
    int jw = 0, jh = 0;
    bool prog = false;
    CHECK(face_jpeg_frame(jpeg, s_file_len, &jw, &jh, &prog));
    s_flash_len = sizeof(face_rec_t) + s_file_len;
    s_flash = malloc(s_flash_len);
    CHECK(face_rec_build(s_flash, s_flash_len, jpeg, (uint32_t)s_file_len, jw, jh, "\"e1\"", "n1", "", FACE_SRC_FILE,
                         "/fs/raw/workspace/devices/n1/face.jpg") == s_flash_len);
    s_pick = FACE_PICK_AVATAR;
    s_key = 0;
    s_picture = s_shown = false;
    s_during_render = erase_now;
    face_boot_load();
    CHECK(!s_have && s_key == 0 && !s_picture);
    CHECK(atomic_load(&s_forgets) != s_forgets_seen);
    s_forgets_seen = atomic_load(&s_forgets);
    face_forget_now();
    CHECK(!s_have && s_key == 0 && !s_picture);
    printf("erase during the boot load ok\n");
    /* The Muse's name (the avatar's fallback), with an erase as it's about to be written: the erase never answers
     * while the name is yet to be written, and after it there's no name to find at a restart. */
    atomic_store(&s_erased, false);
    s_name[0] = '\0';
    s_name_after_ack = false;
    s_erase_in_name = true;
    name_store("Mika");
    pthread_join(s_eraser, NULL);
    CHECK(atomic_load(&s_erased) && !s_name_after_ack && !s_saved_name[0]);
    printf("erase during a name write ok\n");
    return 0;
}
"""

# The worker's loop (face_worker and face_work_due from main/mg_face.c; the pass itself faked as face_work_once's
# own healthy-mark wait, session check and look): a BLE session connected but not registered yet
# (noise_ctrl_session_live() 0) owes a look but takes none, so the worker ends instead of spinning; once registered,
# the look runs. A Pick, a Size change or a look asked for before the boot's healthy mark waits for it the same way.
WORKER_HARNESS = r"""
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mg_face_core.h"
#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define ESP_LOGI(tag, ...) do { (void)tag; printf("I "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define CONFIG_MUSE_STACKS_IN_PSRAM 0
#define FACE_WORKER_STACK 4608
static const char *TAG = "mg.face";
typedef int portMUX_TYPE;
static portMUX_TYPE s_mux;
#define taskENTER_CRITICAL(m) (void)(m)
#define taskEXIT_CRITICAL(m) (void)(m)
static struct { int width, height; } s_board = { 240, 240 }, *muse_board = &s_board;
static atomic_bool s_enabled = true, s_running, s_pick_dirty, s_size_dirty, s_check_now;
static atomic_uint s_forgets;
static unsigned s_forgets_seen;
static bool s_loaded = true, s_healthy = true;
static bool s_set_pending;   /* a face.set's look owed (none here) */
static face_sched_t s_sched;
static unsigned s_w_stack_used, s_w_int_low, s_w_ms, s_w_runs, s_w_int_before;
static int64_t s_now = 1000000;
static int64_t now_us(void) { return s_now; }
static size_t int_free(void) { return 20000; }
static bool muse_bootguard_is_healthy(void) { return s_healthy; }
static unsigned uxTaskGetStackHighWaterMark(void *t) { (void)t; return 2000; }
static void vTaskDelete(void *t) { (void)t; }
static void face_sync_node(void) {}
static bool s_connected = true;   /* the BLE link and the session's transport: up */
__attribute__((unused)) static bool noise_ctrl_is_connected(void) { return s_connected; }
static uint32_t s_live;          /* noise_ctrl_session_live(): 0 until link.register is acknowledged */
static uint32_t noise_ctrl_session_live(void) { return s_live; }
static int s_passes, s_looks;
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
static bool s_busy;   /* a call or a video stream */
static bool face_busy_elsewhere(void) { return s_busy; }
static bool face_redraw_due(int64_t now) { (void)now; return false; }
@MEDIA@
#endif
static void face_work_once(void)
{
    CHECK(++s_passes < 100);   /* the worker spinning on work it can't take */
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    if (face_media_waits()) return;   /* face_work_once's own: nothing consumed */
#endif
    if (!s_loaded) {
        if (!muse_bootguard_is_healthy()) return;   /* face_work_once's own: the boot's check waits, nothing consumed */
        s_loaded = true;
    }
    atomic_store(&s_pick_dirty, false);   /* a Pick and a Size change drawn, a look asked for owed */
    atomic_store(&s_size_dirty, false);
    if (atomic_exchange(&s_check_now, false)) face_sched_now(&s_sched, now_us());
    uint32_t session = noise_ctrl_session_live();
    if (face_sched_due(&s_sched, session != 0, now_us())) {
        s_looks++;
        face_sched_on_look(&s_sched, true, now_us());
    }
}
@DUE@
@WORKER@
int main(void)
{
    face_sched_init(&s_sched);
    face_sched_now(&s_sched, s_now);           /* the boot's look, owed */
    atomic_store(&s_running, true);
    face_worker(NULL);                         /* connected, register not acknowledged yet */
    CHECK(s_passes == 1 && s_looks == 0 && !atomic_load(&s_running) && s_sched.owed);
    s_live = 7;                                /* registered */
    s_passes = 0;
    atomic_store(&s_running, true);
    face_worker(NULL);
    CHECK(s_looks == 1 && s_passes == 1 && !s_sched.owed);
    printf("no spin before register ok\n");
    /* Before the healthy mark (the boot's check not run yet), a Pick, a Size change and a look asked for: one pass,
     * then the worker ends with all three kept, and nothing is due to start another; at the healthy mark they're due
     * and done. */
    s_loaded = false;
    s_healthy = false;
    atomic_store(&s_pick_dirty, true);
    atomic_store(&s_size_dirty, true);
    atomic_store(&s_check_now, true);
    s_passes = 0;
    s_looks = 0;
    atomic_store(&s_running, true);
    face_worker(NULL);
    CHECK(s_passes == 1 && !atomic_load(&s_running) && !face_work_due(true, s_now));
    CHECK(atomic_load(&s_pick_dirty) && atomic_load(&s_size_dirty) && atomic_load(&s_check_now));
    s_healthy = true;
    CHECK(face_work_due(true, s_now));
    s_passes = 0;
    atomic_store(&s_running, true);
    face_worker(NULL);
    CHECK(s_loaded && s_looks == 1 && !atomic_load(&s_pick_dirty) && !atomic_load(&s_size_dirty));
    CHECK(!atomic_load(&s_running) && !face_work_due(true, s_now));
    printf("waits for the healthy mark ok\n");
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    /* With the matte, a call or a stream on, a look owed and a Pick to draw: one pass, then the worker ends (a tick
     * starts it again after), instead of going round on work it may not do. (What a pass keeps: REDRAW_HARNESS.) */
    s_busy = true;
    face_sched_now(&s_sched, s_now);
    atomic_store(&s_pick_dirty, true);
    s_passes = 0;
    s_looks = 0;
    atomic_store(&s_running, true);
    face_worker(NULL);
    CHECK(s_passes == 1 && s_looks == 0 && !atomic_load(&s_running) && s_sched.owed);
    printf("ends during a call ok\n");
#endif
    return 0;
}
"""

FETCH_HARNESS = r"""
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_face_core.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define ESP_LOGI(tag, ...) do { (void)tag; printf("I "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define ESP_LOGW(tag, ...) do { (void)tag; printf("W "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define FACE_MALLOC(n) face_malloc(n)
#define FACE_CHUNK_MAX 8192
static const char *TAG = "mg.face";
typedef int portMUX_TYPE;
static portMUX_TYPE s_mux;
#define taskENTER_CRITICAL(m) (void)(m)
#define taskEXIT_CRITICAL(m) (void)(m)
static int64_t now_us(void) { return 1000000; }
static size_t noise_ctrl_req_max_body(void) { return 8192; }
static atomic_uint s_forgets;
static unsigned s_forgets_seen;
static bool s_have, s_from_avatar;
static face_rec_t s_rec;
static face_pick_t s_pick;
static char s_node[FACE_NODE_MAX] = "n1", s_name[FACE_NAME_MAX];
static face_size_t size_now(void) { return FACE_SIZE_LARGE; }
/* Renders that succeed before one runs out of memory (-1: none does). */
static int s_oom_after = -1;
static bool render_oom(void)
{
    if (s_oom_after < 0) return false;
    if (s_oom_after == 0) return true;
    s_oom_after--;
    return false;
}
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
/* With the matte: face_render, face_plain_copy and face_plain_render from main/mg_face.c (below), the decode
 * and the Size and scrim faked. The calling screen's copy (the one panel-sized allocation), or the home's finish
 * after it, can fail for memory. */
static struct { int width, height; } s_board = { 4, 4 }, *muse_board = &s_board;
static uint16_t *s_plain;
static bool s_copy_fails, s_finish_fails;
static void *face_malloc(size_t n) { return s_copy_fails && n == 4 * 4 * sizeof(uint16_t) ? NULL : malloc(n); }
static uint16_t *face_decode(const uint8_t *jpeg, size_t len, const char **why, int *iw, int *ih, int *scale)
{
    (void)jpeg; (void)len;
    *iw = *ih = 233;
    *scale = 1;
    *why = NULL;
    uint16_t *px = calloc(16, sizeof(uint16_t));
    CHECK(px);
    return px;
}
static uint16_t *face_finish(uint16_t *px, face_size_t size, const char **why)
{
    (void)size;
    if (s_finish_fails || render_oom()) {
        free(px);
        *why = "out of memory";
        return NULL;
    }
    return px;
}
static void face_plain_drop(void) { free(s_plain); s_plain = NULL; }
/* The stored picture's redraw (face_redraw): its wait is set by a failure, and never due here (the clock stands). */
static bool s_redraw_waits;
static void face_redraw(bool failed) { s_redraw_waits = failed; }
static bool face_redraw_waiting(int64_t now) { (void)now; return s_redraw_waits; }
static void face_redraw_owed(void) {}
static bool face_busy_elsewhere(void) { return false; }
@MATTE@
#else
static void *face_malloc(size_t n) { return malloc(n); }
static uint16_t *face_render(const uint8_t *jpeg, size_t len, face_size_t size, const char **why, int *iw, int *ih,
                             int *scale)
{
    (void)jpeg; (void)len; (void)size;
    *iw = *ih = 233;
    *scale = 1;
    if (render_oom()) {
        *why = "out of memory";
        return NULL;
    }
    return malloc(4);
}
static void face_plain_render(const uint8_t *jpeg, size_t len) { (void)jpeg; (void)len; }
static void face_plain_drop(void) {}
#endif
__attribute__((unused)) static const char *rec_bad_size(void) { return NULL; }
/* the owner now (the pixel pack's), and whether a record counts as its: always (0), or by its owner field (1) */
static uint8_t s_owner_now[32] = { 1 };
static int s_owner_mode;
__attribute__((unused)) static bool face_owner_now(uint8_t out[32]) { memcpy(out, s_owner_now, 32); return true; }
__attribute__((unused)) static bool face_rec_is_mine(const face_rec_t *r, const uint8_t *o)
{
    return !s_owner_mode || face_rec_owned_by(r, o);
}
static bool face_pixel_key(const uint8_t *jpeg, size_t len, uint8_t key[32]) { (void)jpeg; (void)len; (void)key; return false; }
static int s_revokes;   /* the record's pixel key taken back (a record gone) */
static void face_pixel_identity_locked(const uint8_t key[32], bool ok, bool stored) { (void)key; s_revokes += !ok && stored; }
static void face_pixel_identity(const uint8_t key[32], bool ok, bool stored) { face_pixel_identity_locked(key, ok, stored); }
static void pub_take(void) {}
static void pub_give(void) {}
static bool s_unread;
static void pick_save(face_pick_t pick) { (void)pick; }
static int s_applies;   /* pictures handed to the screen (the pair: muse_ui takes both) */
static bool s_showing;   /* ...the last of them a picture, not the pair cleared */
/* (muse_ui keeps both pictures shown when none comes while a record is stored: face_hand_over) */
static void face_apply(uint16_t *px) { s_applies++; s_showing = px != NULL || (s_have && s_showing); free(px); face_plain_drop(); }
static uint8_t *s_written;
static size_t s_written_len;
static int s_writes;
static uint8_t *rec_read(size_t *len)
{
    *len = s_written_len;
    if (!s_written) return NULL;
    uint8_t *b = malloc(s_written_len);
    memcpy(b, s_written, s_written_len);
    return b;
}
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_NVS_NOT_ENOUGH_SPACE 0x1105
#define ESP_ERR_NVS_REMOVE_FAILED 0x1108
/* 1: refused, nothing written; 2: in place, failing after its erase took the old; 3: the new record written, the old
 * version's removal failed (NVS's REMOVE_FAILED) */
static int s_write_fails;
static esp_err_t rec_write(const uint8_t *blob, size_t len, bool *tried)
{
    s_writes++;
    *tried = s_write_fails != 1;
    if (s_write_fails == 1) return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    if (s_write_fails == 2) {
        free(s_written);
        s_written = NULL;
        s_written_len = 0;
        return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    }
    free(s_written);
    s_written = malloc(len);
    memcpy(s_written, blob, len);
    s_written_len = len;
    return s_write_fails == 3 ? ESP_ERR_NVS_REMOVE_FAILED : ESP_OK;
}
static int s_absent_errs;   /* presence checks that fail (an NVS error: not "absent") */
static bool rec_absent(void)
{
    if (s_absent_errs > 0) {
        s_absent_errs--;
        return false;
    }
    return !s_written;
}
static void rec_erase(const char *why) { (void)why; }
static void name_save(const char *name) { (void)name; }

/* The session: each range answered as scripted (status, ETag, the bytes given, a Content-Range or Length). */
static const uint8_t *s_file;
static size_t s_file_len;
static int s_status, s_requests;
static const char *s_etag;
static size_t s_body_len;   /* a 200's body length (the whole file, or not) */
static int s_vm_change_at;   /* the request (1-based) during which the owner changes (0: never) */
static bool face_request(const char *path, const char *const *headers, uint8_t *buf, size_t cap, face_head_t *head,
                         size_t *got, bool gadget)
{
    (void)path; (void)headers; (void)gadget;
    s_requests++;
    if (s_vm_change_at && s_requests == s_vm_change_at) s_owner_now[0] ^= 0xff;   /* the VM changes as this range is read */
    face_head_reset(head);
    head->status = s_status;
    if (s_etag) face_head_header(head, "ETag", 4, s_etag, strlen(s_etag));
    char v[48];
    snprintf(v, sizeof(v), "%u", (unsigned)s_body_len);
    face_head_header(head, "Content-Length", 14, v, strlen(v));
    size_t n = s_body_len < cap ? s_body_len : cap;   /* req_frame: more than cap is an overflow, the request fails */
    memcpy(buf, s_file, n);
    *got = n;
    return s_body_len <= cap;
}

@FORGOT@
@GONE@
@UNREAD@
@FETCH@

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    CHECK(f);
    static uint8_t jpeg[16384];
    s_file_len = fread(jpeg, 1, sizeof(jpeg), f);
    fclose(f);
    s_file = jpeg;
    CHECK(s_file_len > 0 && s_file_len < 8192);   /* a copy that fits one range */
    /* The probe and every range answered 200 with the whole file (the server ignores Range): it's stored. */
    face_head_t probe;
    face_head_reset(&probe);
    probe.status = 200;
    char len[16];
    snprintf(len, sizeof(len), "%u", (unsigned)s_file_len);
    face_head_header(&probe, "Content-Length", 14, len, strlen(len));
    face_head_header(&probe, "ETag", 4, "\"r1\"", 4);
    s_status = 200;
    s_etag = "\"r1\"";
    s_body_len = s_file_len;
    uint32_t got_len = 0;
    int w = 0, h = 0;
    const char *err = fetch_store(&probe, "/api/gadget/identity/avatar?v=dark&size=256&format=jpeg", true, &got_len,
                                  &w, &h);
    CHECK(err == NULL && got_len == s_file_len && s_requests == 1 && s_have && s_from_avatar);
    CHECK(s_written_len == sizeof(face_rec_t) + s_file_len && !memcmp(s_written + sizeof(face_rec_t), jpeg, s_file_len));
    CHECK(!memcmp(((const face_rec_t *)s_written)->owner, s_owner_now, 32));   /* stored for the owner it was read for */
    /* The VM changes between the last range and the commit: the copy isn't stored (another VM's bytes). */
    {
        int writes = s_writes;
        s_have = false;
        s_requests = 0;
        s_vm_change_at = 1;
        err = fetch_store(&probe, "/api/gadget/identity/avatar?v=dark&size=256&format=jpeg", true, &got_len, &w, &h);
        CHECK(err && strstr(err, "changed meanwhile") && !s_have && s_writes == writes);
        s_vm_change_at = 0;
        s_owner_now[0] ^= 0xff;
    }
    printf("vm change before the commit not stored ok\n");
    /* A whole reply of another length, or with another ETag (another copy): not stored. */
    s_have = false;
    s_body_len = s_file_len - 10;
    CHECK(fetch_store(&probe, "/x", true, &got_len, &w, &h) != NULL && !s_have);
    s_body_len = s_file_len;
    s_etag = "\"r2\"";
    CHECK(fetch_store(&probe, "/x", true, &got_len, &w, &h) != NULL && !s_have);
    /* A whole 200 of 9,000 bytes (over the 8 KB range size, under the session's and the probe's bounds): stored. */
    static uint8_t big[9000];
    memcpy(big, jpeg, s_file_len);
    memset(big + s_file_len, 0, sizeof(big) - s_file_len);   /* (after its EOI: the copy is these 9,000 bytes) */
    s_file = big;
    s_body_len = sizeof(big);
    s_etag = "\"r3\"";
    face_head_reset(&probe);
    probe.status = 200;
    snprintf(len, sizeof(len), "%u", (unsigned)sizeof(big));
    face_head_header(&probe, "Content-Length", 14, len, strlen(len));
    face_head_header(&probe, "ETag", 4, "\"r3\"", 4);
    s_have = false;
    s_requests = 0;
    err = fetch_store(&probe, "/api/gadget/identity/avatar?v=dark&size=512&format=jpeg", true, &got_len, &w, &h);
    CHECK(err == NULL && got_len == sizeof(big) && s_requests == 1 && s_have);
    CHECK(s_written_len == sizeof(face_rec_t) + sizeof(big) && !memcmp(s_written + sizeof(face_rec_t), big, sizeof(big)));
    /* The same untagged copy (no ETag) fetched twice, as an untagged avatar rendition is at each open: one write. */
    s_etag = NULL;
    face_head_reset(&probe);
    probe.status = 200;
    snprintf(len, sizeof(len), "%u", (unsigned)sizeof(big));
    face_head_header(&probe, "Content-Length", 14, len, strlen(len));
    free(s_written);
    s_written = NULL;
    s_written_len = 0;
    s_writes = 0;
    s_have = false;
    CHECK(fetch_store(&probe, "/api/gadget/identity/avatar?v=dark&size=512&format=jpeg", true, &got_len, &w, &h) == NULL);
    CHECK(fetch_store(&probe, "/api/gadget/identity/avatar?v=dark&size=512&format=jpeg", true, &got_len, &w, &h) == NULL);
    CHECK(s_writes == 1 && s_have);
    printf("same untagged copy written once ok\n");
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
    /* With the matte, a new copy (another ETag: a record that would be written) whose calling-screen picture can't be
     * made after its decode and matte, or whose home picture can't be finished after that: not stored (the old record
     * isn't written over), nothing handed to the screen, nothing held. With the memory, the same copy is stored. */
    s_etag = "\"r4\"";
    face_head_reset(&probe);
    probe.status = 200;
    snprintf(len, sizeof(len), "%u", (unsigned)sizeof(big));
    face_head_header(&probe, "Content-Length", 14, len, strlen(len));
    face_head_header(&probe, "ETag", 4, "\"r4\"", 4);
    size_t old_len = s_written_len;
    uint8_t *old = malloc(old_len);
    CHECK(old);
    memcpy(old, s_written, old_len);
    for (int k = 0; k < 2; k++) {
        int writes = s_writes, applies = s_applies;
        s_copy_fails = k == 0;
        s_finish_fails = k == 1;
        err = fetch_store(&probe, "/api/gadget/identity/avatar?v=dark&size=512&format=jpeg", true, &got_len, &w, &h);
        CHECK(err && !strcmp(err, "out of memory"));
        CHECK(s_writes == writes && s_written_len == old_len && !memcmp(s_written, old, old_len));
        CHECK(s_applies == applies && !s_plain);
    }
    free(old);
    s_copy_fails = s_finish_fails = false;
    int writes = s_writes, applies = s_applies;
    CHECK(fetch_store(&probe, "/api/gadget/identity/avatar?v=dark&size=512&format=jpeg", true, &got_len, &w, &h) == NULL);
    CHECK(s_writes == writes + 1 && s_applies == applies + 1 && !strcmp(((const face_rec_t *)s_written)->etag, "\"r4\""));
    printf("a matted copy made whole or not stored ok\n");
#endif
    /* A changed copy whose store fails. Refused before anything was written: the old picture and its state stay.
     * Once the write was tried, nothing of the old record is trusted (its header and validator, its pixel key and
     * both pictures go): with the new record written though the old version's removal failed, what NVS holds is
     * read back (without the matte at once, so the record written shows again; with it, at its time: unread till
     * then); after an in-place write's erase took the old one, the answer says it was lost. */
    {
        s_etag = "\"r5\"";
        face_head_reset(&probe);
        probe.status = 200;
        snprintf(len, sizeof(len), "%u", (unsigned)sizeof(big));
        face_head_header(&probe, "Content-Length", 14, len, strlen(len));
        face_head_header(&probe, "ETag", 4, "\"r5\"", 4);
        CHECK(s_have && s_rec.jpeg_len && s_written);
        int applies = s_applies, revokes = s_revokes;
        s_write_fails = 1;
        err = fetch_store(&probe, "/api/gadget/identity/avatar?v=dark&size=512&format=jpeg", true, &got_len, &w, &h);
        CHECK(err && strstr(err, "is kept") && s_have && s_rec.jpeg_len && s_written);
        CHECK(s_applies == applies && s_revokes == revokes);
        s_write_fails = 3;
        err = fetch_store(&probe, "/api/gadget/identity/avatar?v=dark&size=512&format=jpeg", true, &got_len, &w, &h);
        CHECK(err && strstr(err, "read again") && !strstr(err, "kept") && s_written && s_revokes == revokes + 1);
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
        CHECK(!s_have && s_unread && !s_rec.jpeg_len && !s_rec.etag[0] && s_applies == applies && s_showing);
#else
        CHECK(s_have && !s_unread && !strcmp(s_rec.etag, "\"r5\"") && s_applies == applies + 1 && s_showing);
#endif
        /* The same with the record's readback out of memory (without the matte, at once): the pictures shown stay
         * shown, as main kept them on a failed store. */
        s_write_fails = 3;
        s_oom_after = 1;   /* the copy's own render works; its readback's runs out of memory */
        s_etag = "\"r5b\"";
        face_head_reset(&probe);
        probe.status = 200;
        face_head_header(&probe, "Content-Length", 14, len, strlen(len));
        face_head_header(&probe, "ETag", 4, "\"r5b\"", 5);
        err = fetch_store(&probe, "/api/gadget/identity/avatar?v=dark&size=512&format=jpeg", true, &got_len, &w, &h);
        CHECK(err && strstr(err, "read again") && s_showing && s_unread && !s_have && s_revokes == revokes + 2);
        s_oom_after = -1;
        s_write_fails = 2;   /* a newer copy; the record read back (or left unread) counts as one stored before */
        s_etag = "\"r6\"";
        face_head_reset(&probe);
        probe.status = 200;
        face_head_header(&probe, "Content-Length", 14, len, strlen(len));
        face_head_header(&probe, "ETag", 4, "\"r6\"", 4);
        applies = s_applies;
        err = fetch_store(&probe, "/api/gadget/identity/avatar?v=dark&size=512&format=jpeg", true, &got_len, &w, &h);
        CHECK(err && strstr(err, "was lost") && !s_written && !s_have && !s_unread && !s_rec.jpeg_len && !s_rec.etag[0]);
        CHECK(s_applies == applies + 1 && !s_showing && s_revokes == revokes + 3);
        /* Stored and shown again, then an in-place write that erased it fails and the presence check after it fails
         * too: not known, so the pictures stay; the readback that finds it gone (with the matte, at its time) takes
         * them down with it. */
        s_write_fails = 0;
        s_etag = "\"r7\"";
        face_head_reset(&probe);
        probe.status = 200;
        face_head_header(&probe, "Content-Length", 14, len, strlen(len));
        face_head_header(&probe, "ETag", 4, "\"r7\"", 4);
        err = fetch_store(&probe, "/api/gadget/identity/avatar?v=dark&size=512&format=jpeg", true, &got_len, &w, &h);
        CHECK(!err && s_have && s_showing && s_written);
        s_write_fails = 2;
        s_absent_errs = 1;
        s_etag = "\"r8\"";
        face_head_reset(&probe);
        probe.status = 200;
        face_head_header(&probe, "Content-Length", 14, len, strlen(len));
        face_head_header(&probe, "ETag", 4, "\"r8\"", 4);
        err = fetch_store(&probe, "/api/gadget/identity/avatar?v=dark&size=512&format=jpeg", true, &got_len, &w, &h);
        CHECK(err && strstr(err, "read again") && !s_written && !s_have && !s_absent_errs);
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
        CHECK(s_unread && s_showing);
        s_redraw_waits = false;   /* its time comes */
        CHECK(!face_record_unread());
#endif
        CHECK(!s_unread && !s_have && !s_showing);
        s_write_fails = 0;
    }
    printf("a failed store keeps, reads again or loses the old record ok\n");
    free(s_written);
    printf("whole 200 ok\n");
    return 0;
}
"""

# The stored face's pixel key before the boot's load (which waits for the healthy mark): read from the record as it
# is (mg_face_pixel_identity, face_pixel_stored, rec_read, rec_absent from main/mg_face.c), so the pack shows from the
# first frame.
BOOTKEY_HARNESS = r"""
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mg_face_core.h"
#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define MG_FACE_PIXEL_KEY   0
#define MG_FACE_PIXEL_NONE  1
#define MG_FACE_PIXEL_RETRY 2
#define FACE_NS "mg_face"
#define FACE_KEY_REC "rec"
#define CONFIG_MUSE_PIXEL_AVATAR 1
#define FACE_MALLOC(n) malloc(n)
#define portMAX_DELAY 0xffffffffu
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
#define ESP_ERR_NVS_NOT_FOUND 0x1102
typedef int nvs_handle_t;
enum { NVS_READONLY, NVS_READWRITE };
typedef int portMUX_TYPE;
static portMUX_TYPE s_mux;
#define taskENTER_CRITICAL(m) (void)(m)
#define taskEXIT_CRITICAL(m) (void)(m)
typedef int *SemaphoreHandle_t;
static int s_lock_buf;
static SemaphoreHandle_t s_pub_lock;   /* made at the first ask (pub_lock), before mg_face_start() */
static int s_locks_made;
static SemaphoreHandle_t pub_lock(void) { if (!s_pub_lock) { s_pub_lock = &s_lock_buf; s_locks_made++; } return s_pub_lock; }
static void xSemaphoreTake(SemaphoreHandle_t s, unsigned t) { CHECK(s); (void)t; }
static void xSemaphoreGive(SemaphoreHandle_t s) { CHECK(s); }
static const char *identity_node_id(void) { return "n1"; }   /* the pairing's node, before mg_face_start() takes it */
/* NVS: the face's record, or none, or a read that fails */
static uint8_t *s_flash;
static size_t s_flash_len;
static bool s_flash_fails;
static esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h) { (void)ns; (void)mode; *h = 1; return ESP_OK; }
static void nvs_close(nvs_handle_t h) { (void)h; }
/* the pack's owner now (the pairing and the VM) */
static uint8_t s_owner_now[32];
static bool muse_pixel_avatar_owner_key(uint8_t out[32]) { memcpy(out, s_owner_now, 32); return true; }
static esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *n)
{
    (void)h; (void)key;
    if (s_flash_fails) return ESP_FAIL;
    if (!s_flash) return ESP_ERR_NVS_NOT_FOUND;
    if (out) { CHECK(*n >= s_flash_len); memcpy(out, s_flash, s_flash_len); }
    *n = s_flash_len;
    return ESP_OK;
}
static bool s_have, s_loaded, s_unread;   /* the boot's load hasn't run: the healthy mark isn't set yet */
/* The boot's load (face_boot_load) and a pixel export (mg_face_pixel_picture): drawn by fakes. */
#define ESP_LOGI(tag, ...) do { (void)tag; printf("I "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define ESP_LOGW(tag, ...) do { (void)tag; printf("W "); printf(__VA_ARGS__); printf("\n"); } while (0)
static const char *TAG = "mg.face";
static struct { int width, height; } s_board = { 240, 240 }, *muse_board = &s_board;
static face_rec_t s_rec;
static bool s_from_avatar;
static face_pick_t s_pick;
static char s_name[FACE_NAME_MAX];
static face_size_t size_now(void) { return FACE_SIZE_LARGE; }
static uint16_t *face_render(const uint8_t *jpeg, size_t len, face_size_t size, const char **why, int *iw, int *ih,
                             int *scale)
{
    (void)jpeg; (void)len; (void)size; (void)why;
    *iw = *ih = 233;
    *scale = 1;
    return malloc(4);
}
static void face_plain_render(const uint8_t *jpeg, size_t len) { (void)jpeg; (void)len; }
static void face_plain_drop(void) {}

static void face_apply(uint16_t *px) { free(px); }
static int s_rec_erases;
static void rec_erase(const char *why) { (void)why; s_rec_erases++; free(s_flash); s_flash = NULL; }
static void name_save(const char *name) { (void)name; }
static void face_pixel_identity(const uint8_t key[32], bool ok, bool stored) { (void)key; (void)ok; (void)stored; }
static int s_load_keys;   /* keys the boot's load published (face_pixel_identity_locked with one) */
static void face_pixel_identity_locked(const uint8_t key[32], bool ok, bool stored) { (void)key; (void)stored; s_load_keys += ok; }
static void (*s_on_pub_take)(void);   /* another task's store, committed as the lock is taken */
static void pub_take(void) { if (s_on_pub_take) { void (*f)(void) = s_on_pub_take; s_on_pub_take = NULL; f(); } }
static void pub_give(void) {}
static uint8_t *s_good;   /* a well-formed record (another task's store) */
static size_t s_good_len;
static void store_meanwhile(void) { free(s_flash); s_flash_len = s_good_len; s_flash = malloc(s_good_len); memcpy(s_flash, s_good, s_good_len); }
static bool face_forgot(void) { return false; }
static int mg_face_jpeg_decode(const uint8_t *jpeg, size_t len, uint16_t *px, int pw, int ph, int *iw, int *ih, int *sc)
{
    (void)jpeg; (void)len;
    memset(px, 0x5a, (size_t)pw * ph * 2);
    *iw = pw; *ih = ph; *sc = 1;
    return 0;
}
static char s_node[FACE_NODE_MAX];   /* empty: mg_face_start() hasn't run */
static atomic_uint s_face_gen;
/* the pack's side: the key published (muse_pixel_avatar_identity), its matching pack then shows */
static uint8_t s_shown[32];
static int s_published;
static void muse_pixel_avatar_identity(const uint8_t key[32]) { memcpy(s_shown, key, 32); s_published++; }
static bool face_pixel_key(const uint8_t *jpeg, size_t len, uint8_t key[32])
{
    for (int i = 0; i < 32; i++) key[i] = (uint8_t)(jpeg[(size_t)i * 97 % len] ^ (uint8_t)len);
    return true;
}
@REC@
int main(int argc, char **argv)
{
    CHECK(argc == 2);
    memset(s_owner_now, 0x5a, sizeof(s_owner_now));   /* paired (a digest is never all zero) */
    FILE *f = fopen(argv[1], "rb");
    CHECK(f);
    static uint8_t jpeg[16384];
    size_t jl = fread(jpeg, 1, sizeof(jpeg), f);
    fclose(f);
    int w = 0, h = 0;
    bool prog = false;
    CHECK(face_jpeg_frame(jpeg, jl, &w, &h, &prog));
    s_flash_len = sizeof(face_rec_t) + jl;
    s_flash = malloc(s_flash_len);
    CHECK(face_rec_build_owned(s_flash, s_flash_len, jpeg, (uint32_t)jl, w, h, "\"e1\"", "n1", "", FACE_SRC_FILE,
                               "/fs/raw/workspace/devices/n1/face.jpg", s_owner_now) == s_flash_len);
    uint8_t want[32];
    face_pixel_key(jpeg, jl, want);
    /* A restart: the pixel pack's first step, before mg_face_start() and the healthy mark: the stored face's key is
     * published from its record (the lock made there, the node read from the pairing). */
    CHECK(mg_face_pixel_identity() == MG_FACE_PIXEL_KEY && s_published == 1 && !memcmp(s_shown, want, 32));
    CHECK(s_locks_made == 1);
    /* A record that can't be read now: asked again later, never "no face". */
    s_flash_fails = true;
    CHECK(mg_face_pixel_identity() == MG_FACE_PIXEL_RETRY && s_published == 1);
    s_flash_fails = false;
    /* No stored face (erased): nothing published, the pack stays hidden. */
    free(s_flash);
    s_flash = NULL;
    CHECK(mg_face_pixel_identity() == MG_FACE_PIXEL_NONE && s_published == 1);
    printf("boot key ok\n");
    /* The boot's load (the healthy mark) with its read failing once: "couldn't read", never "no face": a pixel export
     * after it reads the record and gets the picture with the face's key. */
    s_flash_len = sizeof(face_rec_t) + jl;
    s_flash = malloc(s_flash_len);
    CHECK(face_rec_build_owned(s_flash, s_flash_len, jpeg, (uint32_t)jl, w, h, "\"e1\"", "n1", "", FACE_SRC_FILE,
                               "/fs/raw/workspace/devices/n1/face.jpg", s_owner_now) == s_flash_len);
    snprintf(s_node, sizeof(s_node), "n1");
    s_loaded = true;
    s_flash_fails = true;
    face_boot_load();
    CHECK(!s_have);
    s_flash_fails = false;
    int pw = 0, ph = 0;
    uint8_t got[32];
    uint16_t *px = mg_face_pixel_picture(&pw, &ph, got);
    CHECK(px && pw > 0 && ph > 0 && !memcmp(got, want, 32));
    free(px);
    printf("export after a failed boot read ok\n");
    /* The record carries the owner it was stored for. The VM changes (same node): no key from the old record and
     * its export is refused; back on that owner, it's its again. */
    int published = s_published;
    s_owner_now[0] ^= 0xff;
    CHECK(mg_face_pixel_identity() == MG_FACE_PIXEL_NONE && s_published == published);
    px = mg_face_pixel_picture(&pw, &ph, got);
    CHECK(!px);
    s_owner_now[0] ^= 0xff;
    CHECK(mg_face_pixel_identity() == MG_FACE_PIXEL_KEY && s_published == published + 1);
    printf("another owner's record ok\n");
    /* A record without its owner (as the version before kept them, or one written with no owner known) is no
     * owner's: read and shown at boot, but never adopted by the owner reading it: no key published, no export,
     * nothing written. (The owner is in the record itself, so a record can't be written without it.) */
    {
        size_t v4 = sizeof(face_rec_t) + jl;
        uint8_t *rec = malloc(v4);
        CHECK(face_rec_build(rec, v4, jpeg, (uint32_t)jl, w, h, "\"e1\"", "n1", "", FACE_SRC_FILE,
                             "/fs/raw/workspace/devices/n1/face.jpg") == v4);
        ((face_rec_t *)rec)->version = 3;   /* version 3's layout: no owner field */
        memmove(rec + FACE_REC_V3_SIZE, rec + sizeof(face_rec_t), jl);
        free(s_flash);
        s_flash = rec;
        s_flash_len = FACE_REC_V3_SIZE + jl;
        uint8_t *before = malloc(s_flash_len);
        memcpy(before, s_flash, s_flash_len);
        published = s_published;
        s_loaded = true;
        s_have = false;
        s_load_keys = 0;
        face_boot_load();
        CHECK(s_have && s_load_keys == 0);   /* shown, its key not published */
        CHECK(mg_face_pixel_identity() == MG_FACE_PIXEL_NONE && s_published == published);
        CHECK(!mg_face_pixel_picture(&pw, &ph, got));
        CHECK(s_flash_len == FACE_REC_V3_SIZE + jl && !memcmp(before, s_flash, s_flash_len));   /* not adopted */
        free(before);
    }
    printf("a record without its owner isn't adopted ok\n");
    /* A stored blob over the most a record holds: a bad record, not a read that failed now: erased at the boot's
     * load, which then finds none (not "couldn't read"), so a 404 lets the avatar stand in (face_look's ABSENT). */
    free(s_flash);
    s_flash_len = sizeof(face_rec_t) + FACE_JPEG_MAX + 1;
    s_flash = calloc(1, s_flash_len);
    s_rec_erases = 0;
    s_have = false;   /* (a restart: the row before showed its record) */
    face_boot_load();
    CHECK(s_rec_erases == 1 && !s_flash && !s_have && !s_unread);
    printf("oversized record erased ok\n");
    /* An empty stored record (its size read, 0 bytes) is a bad record too, unlike a read that fails now (above): erased
     * at the boot's load, not left unread and retried. */
    s_flash = malloc(1);
    s_flash_len = 0;
    s_rec_erases = 0;
    face_boot_load();
    CHECK(s_rec_erases == 1 && !s_flash && !s_have && !s_unread);
    printf("empty record erased ok\n");
    /* rec_read has no side effect (an oversized record is only reported), and the boot's erase rechecks under
     * pub_lock: a store committed between the read and the erase is kept. */
    s_good_len = sizeof(face_rec_t) + jl;
    s_good = malloc(s_good_len);
    CHECK(face_rec_build_owned(s_good, s_good_len, jpeg, (uint32_t)jl, w, h, "\"e2\"", "n1", "", FACE_SRC_FILE,
                               "/fs/raw/workspace/devices/n1/face.jpg", s_owner_now) == s_good_len);
    s_flash_len = sizeof(face_rec_t) + FACE_JPEG_MAX + 1;
    s_flash = calloc(1, s_flash_len);
    s_rec_erases = 0;
    size_t rl = 1;
    CHECK(!rec_read(&rl) && rl == 0 && s_rec_erases == 0 && s_flash);
    s_on_pub_take = store_meanwhile;
    s_have = false;
    face_boot_load();
    CHECK(!s_on_pub_take && s_rec_erases == 0 && s_flash && s_flash_len == s_good_len && s_unread);
    free(s_good);
    printf("oversized erase spares a store meanwhile ok\n");
    return 0;
}
"""

# A pixel key read from the stored record, published late: never over a newer face's
# (mg_face_pixel_identity, face_pixel_identity, face_pixel_gen_bump from main/mg_face.c).
PUBLISH_HARNESS = r"""
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
typedef int *SemaphoreHandle_t;
#define portMAX_DELAY 0xffffffffu
static int s_lock_buf, s_held;
static void xSemaphoreTake(SemaphoreHandle_t m, unsigned t) { (void)t; CHECK(m && !s_held); s_held = 1; }
static void xSemaphoreGive(SemaphoreHandle_t m) { (void)m; CHECK(s_held); s_held = 0; }
typedef struct { int unused; } face_rec_t;

/* The pixel pack's view: the key published last ('A', 'B'), or '-' for none. */
static char s_shown_key = '?';
static void muse_pixel_avatar_identity(const uint8_t key[32]) { s_shown_key = (char)key[0]; }
static void muse_pixel_avatar_identity_unavailable(void) { s_shown_key = '-'; }

static atomic_uint s_face_gen;
static SemaphoreHandle_t s_pub_lock = &s_lock_buf;
static SemaphoreHandle_t pub_lock(void) { return s_pub_lock; }
static void pub_take(void) { xSemaphoreTake(s_pub_lock, portMAX_DELAY); }
static void pub_give(void) { xSemaphoreGive(s_pub_lock); }
@BUMP@
@PUBLISH@

/* The record: face A stored; reading it may race with the face task storing B or a Forget. */
static char s_stored = 'A';
static void (*s_during_read)(void);
#define MG_FACE_PIXEL_KEY   0
#define MG_FACE_PIXEL_RETRY 2
static uint8_t *face_pixel_stored(face_rec_t *hdr, const uint8_t **jpeg, uint8_t key[32], int *why)
{
    (void)hdr;
    (void)jpeg;
    *why = MG_FACE_PIXEL_KEY;
    memset(key, s_stored, 32);   /* the key of the face read */
    if (s_during_read) {
        void (*f)(void) = s_during_read;
        s_during_read = NULL;
        f();
    }
    return malloc(1);
}
static void store_b(void)
{
    uint8_t key[32];
    s_stored = 'B';
    memset(key, 'B', 32);
    face_pixel_identity(key, true, true);   /* fetch_store's publish after its write */
}
static void forget(void)
{
    face_pixel_gen_bump();                  /* mg_face_forget */
    s_stored = 0;
}

@LATE@

int main(void)
{
    /* B stored between the read of A and its publish: the key shown is B's. */
    s_during_read = store_b;
    mg_face_pixel_identity();
    CHECK(s_shown_key == 'B' && !s_held);
    /* With nothing in between, the read publishes its own key. */
    mg_face_pixel_identity();
    CHECK(s_shown_key == 'B');
    s_stored = 'A';
    s_shown_key = '?';
    mg_face_pixel_identity();
    CHECK(s_shown_key == 'A');
    /* A Forget between the read and the publish: nothing of the old face is published. */
    s_shown_key = '?';
    s_during_read = forget;
    mg_face_pixel_identity();
    CHECK(s_shown_key == '?');
    printf("late publish ok\n");
    return 0;
}
"""

KICK_HARNESS = r"""
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define ESP_LOGW(tag, ...) do { (void)tag; printf("W "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define CONFIG_MUSE_STACKS_IN_PSRAM @PSRAM@
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_SPIRAM 4
#define pdPASS 1
#define FACE_PSRAM_BSS
static const char *TAG = "mg.face";
typedef int portMUX_TYPE;
static portMUX_TYPE s_mux;
#define taskENTER_CRITICAL(m) (void)(m)
#define taskEXIT_CRITICAL(m) (void)(m)
typedef uint8_t StackType_t;
typedef struct { uint8_t opaque[360]; } StaticTask_t;
typedef struct task *TaskHandle_t;
typedef enum { eRunning, eReady, eBlocked, eSuspended, eDeleted } eTaskState;
struct task { eTaskState state; void *stack; void *tcb; };
#define FACE_WORKER_STACK    4608
#define FACE_WORKER_HEADROOM 8192
#if CONFIG_MUSE_STACKS_IN_PSRAM
#define FACE_WORKER_INTERNAL sizeof(StaticTask_t)
#else
#define FACE_WORKER_INTERNAL FACE_WORKER_STACK
#endif

/* The heap: the largest internal block, and what's held of each kind. */
static size_t s_largest = 12288;
static int s_internal_held, s_psram_held, s_created, s_deleted;
static void *heap_caps_malloc(size_t n, unsigned caps)
{
    if (caps & MALLOC_CAP_INTERNAL) {
        if (n > s_largest) return NULL;
        s_internal_held++;
    } else {
        s_psram_held++;
    }
    void *p = malloc(n + sizeof(unsigned));
    *(unsigned *)p = caps;
    return (unsigned *)p + 1;
}
static void heap_caps_free(void *p)
{
    if (!p) return;
    unsigned *h = (unsigned *)p - 1;
    if (*h & MALLOC_CAP_INTERNAL) s_internal_held--; else s_psram_held--;
    free(h);
}
static size_t heap_caps_get_largest_free_block(unsigned caps) { (void)caps; return s_largest; }
static size_t heap_caps_get_free_size(unsigned caps) { (void)caps; return s_largest + 9000; }
__attribute__((unused)) static struct task s_task;
__attribute__((unused)) static TaskHandle_t xTaskCreateStatic(void (*fn)(void *), const char *name, uint32_t depth, void *arg, unsigned prio,
                                      StackType_t *stack, StaticTask_t *tcb)
{
    (void)fn; (void)name; (void)arg; (void)prio;
    CHECK(depth == FACE_WORKER_STACK && stack && tcb);
    s_created++;
    s_task = (struct task){ eRunning, stack, tcb };
    return &s_task;
}
__attribute__((unused)) static int xTaskCreate(void (*fn)(void *), const char *name, uint32_t depth, void *arg, unsigned prio, void *h)
{
    (void)fn; (void)name; (void)arg; (void)prio; (void)h;
    void *stack = heap_caps_malloc(depth, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!stack) return 0;
    heap_caps_free(stack);
    s_created++;
    return pdPASS;
}
__attribute__((unused)) static eTaskState eTaskGetState(TaskHandle_t t) { return t->state; }
/* A second caller (face.set, a Forget, a pick) kicking at the completed-run boundary: the first has seen
 * the run done and is deleting it. */
static bool s_second_caller;
static void face_kick(void);
__attribute__((unused)) static void vTaskDelete(TaskHandle_t t)
{
    if (s_second_caller) {
        s_second_caller = false;
        face_kick();
    }
    CHECK(t == &s_task && t->state == eSuspended);   /* deleted once, never a task already gone */
    s_deleted++;
    t->state = eDeleted;
}
__attribute__((unused)) static void face_worker(void *arg) { (void)arg; }

static atomic_bool s_enabled = true, s_running;
static bool s_due = true, s_call;
static unsigned s_w_deferred, s_w_int_before;
static bool face_work_due(bool open, int64_t now) { (void)open; (void)now; return s_due; }
static bool face_busy_elsewhere(void) { return s_call; }
static uint32_t noise_ctrl_session_live(void) { return 7; }
static int64_t now_us(void) { return 0; }
static size_t int_free(void) { return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }
#if CONFIG_MUSE_STACKS_IN_PSRAM
static StackType_t *s_w_stack;
static StaticTask_t *s_w_tcb;
static TaskHandle_t s_w_task;
static atomic_bool s_w_done;
#endif

@WORKER_TAIL@
@KICK@

int main(void)
{
    /* The StopWatch at idle: the largest internal block 12 KB. */
    face_kick();
#if CONFIG_MUSE_STACKS_IN_PSRAM
    CHECK(s_created == 1 && atomic_load(&s_running) && s_internal_held == 1 && s_psram_held == 1);
    /* The run ends: the worker suspends itself, the next tick deletes it and frees its
     * control block; the PSRAM stack is kept for the next run. */
    face_kick();
    CHECK(s_deleted == 0);   /* still running */
    atomic_store(&s_running, false);
    atomic_store(&s_w_done, true);
    s_task.state = eSuspended;
    s_due = false;
    s_call = true;   /* a call: nothing starts, and nothing internal is held */
    face_kick();
    CHECK(s_deleted == 1 && s_internal_held == 0 && s_psram_held == 1 && !s_w_task);
    s_call = false;
    s_due = true;
    face_kick();
    CHECK(s_created == 2 && s_psram_held == 1);
    /* Two callers at the completed-run boundary: one reaps (and starts the next run), the other
     * finds the kick taken and leaves; the task is deleted and its control block freed once. */
    atomic_store(&s_running, false);
    atomic_store(&s_w_done, true);
    s_task.state = eSuspended;
    s_second_caller = true;
    face_kick();
    CHECK(!s_second_caller && s_deleted == 2 && s_created == 3 && s_internal_held == 1);
    printf("psram kick ok\n");
#else
    CHECK(s_created == 0 && s_w_deferred == 1);   /* an internal 4.6 KB stack needs 12.8 KB */
    s_largest = 12800;
    face_kick();
    CHECK(s_created == 1);
    printf("internal kick ok\n");
#endif
    /* No worker, a call on: work due (a Forget's screen cleanup among it) starts none, though internal RAM would
     * allow one; once the call ends, one starts. */
    atomic_store(&s_running, false);
#if CONFIG_MUSE_STACKS_IN_PSRAM
    atomic_store(&s_w_done, true);
    s_task.state = eSuspended;
#endif
    s_call = true;
    s_due = true;
    int created = s_created;
    face_kick();
    CHECK(s_created == created && !atomic_load(&s_running));
    s_call = false;
    face_kick();
    CHECK(s_created == created + 1 && atomic_load(&s_running));
    printf("none during a call ok\n");
    return 0;
}
"""

class FaceCoreTest(unittest.TestCase):
    def test_core(self) -> None:
        with tempfile.TemporaryDirectory(prefix="face-") as d:
            h = Path(d) / "h.c"
            h.write_text(CORE_HARNESS)
            out = compile_and_run(self, [h, MAIN / "mg_face_core.c", FAKES / "cJSON.c"],
                                  [str(VECTORS / "synthetic_480.jpg"), str(VECTORS / "synthetic_64.png")])
        for line in ("ranges ok", "head ok", "sniff ok", "record ok", "sched ok", "pick name set ok", "scrim ok",
                     "small ok"):
            self.assertIn(line, out)

    def test_jpeg_decode_and_refusals(self) -> None:
        with tempfile.TemporaryDirectory(prefix="face-") as d:
            h = Path(d) / "h.c"
            h.write_text(JPEG_HARNESS)
            out = compile_and_run(self, [h, MAIN / "mg_face_jpeg.c", MAIN / "mg_face_core.c", FAKES / "cJSON.c",
                                         FACE_FAKES / "tjpgd_libjpeg.c"], [str(VECTORS)],
                                  extra=libjpeg_flags(), includes=[FACE_FAKES])
        self.assertIn("jpeg ok", out)


    def test_size_kept_and_drawn_again(self) -> None:
        src = (MAIN / "mg_face.c").read_text()
        store = (MAIN / "config_store.c").read_text()
        harness = SIZE_HARNESS
        for tag, sig in (("@SIZE_SAVE@", "static void size_save("), ("@SIZE_LOAD@", "static face_size_t size_load("),
                         ("@SIZE_NOW@", "static face_size_t size_now("),
                         ("@SIZE_CHANGED@", "static void face_size_changed("),
                         ("@SIZE_SET@", "void mg_face_size_set("), ("@SIZE_SMALL@", "bool mg_face_size_small(")):
            harness = harness.replace(tag, function(src, sig))
        harness = harness.replace("@ERASE@", function(store, "bool config_erase_face("))
        with tempfile.TemporaryDirectory(prefix="face-") as d:
            h = Path(d) / "h.c"
            h.write_text(harness)
            out = compile_and_run(self, [h, MAIN / "mg_face_core.c", FAKES / "cJSON.c"])
        self.assertIn("size ok", out)

    def test_muse_avatar_stands_in_for_face_jpg(self) -> None:
        src = (MAIN / "mg_face.c").read_text()
        harness = AVATAR_HARNESS
        for tag, sig in (("@FORGOT@", "static bool face_forgot("), ("@NAME_STORE@", "static void name_store("),
                         ("@REFUSED@", "static bool refused_image("), ("@AVATAR_LOOK@", "static bool avatar_look("),
                         ("@FACE_LOOK@", "static void face_look("), ("@BOOT_LOAD@", "static void face_boot_load("),
                         ("@UNREAD@", "static bool face_record_unread(")):
            harness = harness.replace(tag, function(src, sig))
        harness = harness.replace("@SET@", function(src, "static void finish_set("))
        with tempfile.TemporaryDirectory(prefix="face-") as d:
            h = Path(d) / "h.c"
            h.write_text(harness)
            out = compile_and_run(self, [h, MAIN / "mg_face_core.c", FAKES / "cJSON.c"],
                                  [str(VECTORS / "synthetic_480.jpg")])
        for line in ("source with the record ok", "smaller rendition ok", "etag per url ok", "refused per url ok",
                     "untagged read again ok", "unread record kept ok", "recovered face.jpg record kept ok",
                     "malformed identity ok",
                     "retry ok",
                     "face.jpg kept ok", "name forget ok", "face.set answered by its own look ok",
                     "validator only for its owner ok", "foreign face.jpg lets the avatar stand in ok",
                     "face.set never answered by a background look ok"):
            self.assertIn(line, out)

    def test_a_rendition_answered_whole_with_200_is_stored(self) -> None:
        src = (MAIN / "mg_face.c").read_text()
        matte = "\n".join(function(src, sig) for sig in ("static void face_plain_render(",
                                                         "static bool face_plain_copy(", "static uint16_t *face_render("))
        for opted in (False, True):   # without and with CONFIG_MUSE_AVATAR_WHITE_MATTE
            with self.subTest(matte=opted):
                harness = (FETCH_HARNESS.replace("@MATTE@", matte if opted else "")
                           .replace("@FORGOT@", function(src, "static bool face_forgot("))
                           .replace("@GONE@", function(src, "static void face_stored_gone("))
                           .replace("@UNREAD@", function(src, "static void face_boot_load(") + "\n" +
                                    function(src, "static bool face_record_unread("))
                           .replace("@FETCH@", function(src, "static const char *fetch_store(")))
                with tempfile.TemporaryDirectory(prefix="face-") as d:
                    h = Path(d) / "h.c"
                    h.write_text(harness)
                    out = compile_and_run(self, [h, MAIN / "mg_face_core.c", FAKES / "cJSON.c"],
                                          [str(VECTORS / "synthetic_233.jpg")],
                                          extra=["-DCONFIG_MUSE_AVATAR_WHITE_MATTE=1"] if opted else [])
                self.assertIn("whole 200 ok", out)
                self.assertIn("same untagged copy written once ok", out)
                self.assertIn("vm change before the commit not stored ok", out)
                self.assertIn("a failed store keeps, reads again or loses the old record ok", out)
                if opted:
                    self.assertIn("a matted copy made whole or not stored ok", out)

    def test_a_session_replaced_between_ticks_gets_its_look(self) -> None:
        src = (MAIN / "mg_face.c").read_text()
        with tempfile.TemporaryDirectory(prefix="face-") as d:
            h = Path(d) / "h.c"
            h.write_text(TICK_HARNESS.replace("@TICK@", function(src, "void mg_face_tick(")))
            out = compile_and_run(self, [h, MAIN / "mg_face_core.c", FAKES / "cJSON.c"])
        self.assertIn("replaced session looks ok", out)
        self.assertIn("foreign record looks per open ok", out)

    def test_a_look_ends_with_its_session(self) -> None:
        src = (MAIN / "mg_face.c").read_text()
        req = "\n".join(function(src, sig) for sig in ("static void req_hdr(", "static void req_frame(",
                                                       "static bool face_request("))
        harness = (SESSION_HARNESS.replace("@REQ@", req)
                   .replace("@FORGOT@", function(src, "static bool face_forgot("))
                   .replace("@FETCH@", function(src, "static const char *fetch_store(")))
        with tempfile.TemporaryDirectory(prefix="face-") as d:
            h = Path(d) / "h.c"
            h.write_text(harness)
            out = compile_and_run(self, [h, MAIN / "mg_face_core.c", FAKES / "cJSON.c"],
                                  [str(VECTORS / "synthetic_480.jpg")])
        self.assertIn("look ends with its session ok", out)

    def test_an_erase_during_a_store_leaves_nothing_of_it(self) -> None:
        src = (MAIN / "mg_face.c").read_text()
        req = "\n".join(function(src, sig) for sig in ("static void req_hdr(", "static void req_frame(",
                                                       "static bool face_request("))
        lock = "static SemaphoreHandle_t s_pub_lock;\n" + "\n".join(
            function(src, sig) for sig in ("static SemaphoreHandle_t pub_lock(", "static void pub_take(",
                                           "static void pub_give("))
        identity = function(src, "static void face_pixel_identity(const uint8_t key[32], bool ok, bool stored)\n{\n    pub_take")
        harness = (RACE_HARNESS.replace("@FORGET_DECL@", "bool mg_face_forget(const char *why);")
                   .replace("@LOCK@", lock + "\n" + identity)
                   .replace("@REQ@", req)
                   .replace("@FORGOT@", function(src, "static bool face_forgot("))
                   .replace("@FETCH@", function(src, "static const char *fetch_store("))
                   .replace("@FORGET@", function(src, "bool mg_face_forget("))
                   .replace("@FORGET_NOW@", function(src, "static void face_forget_now("))
                   .replace("@BOOT@", function(src, "static void face_boot_load("))
                   .replace("@NAME_STORE@", function(src, "static void name_store(")))
        with tempfile.TemporaryDirectory(prefix="face-") as d:
            h = Path(d) / "h.c"
            h.write_text(harness)
            out = compile_and_run(self, [h, MAIN / "mg_face_core.c", FAKES / "cJSON.c"],
                                  [str(VECTORS / "synthetic_233.jpg")])
        self.assertIn("erase during a name write ok", out)
        self.assertIn("erase during a store ok", out)
        self.assertIn("erase as a store writes ok", out)
        self.assertIn("erase during the boot load ok", out)

    def test_the_worker_doesnt_spin_before_the_register_ack(self) -> None:
        src = (MAIN / "mg_face.c").read_text()
        harness = (WORKER_HARNESS.replace("@DUE@", function(src, "static bool face_work_due("))
                   .replace("@WORKER@", function(src, "static void face_worker("))
                   .replace("@MEDIA@", function(src, "static bool face_forget_pending(") + "\n" +
                            function(src, "static bool face_media_waits(")))
        for opted in (False, True):   # without and with CONFIG_MUSE_AVATAR_WHITE_MATTE
            with self.subTest(matte=opted):
                with tempfile.TemporaryDirectory(prefix="face-") as d:
                    h = Path(d) / "h.c"
                    h.write_text(harness)
                    out = compile_and_run(self, [h, MAIN / "mg_face_core.c", FAKES / "cJSON.c"],
                                          extra=["-DCONFIG_MUSE_AVATAR_WHITE_MATTE=1"] if opted else [])
                self.assertIn("no spin before register ok", out)
                self.assertIn("waits for the healthy mark ok", out)
                if opted:
                    self.assertIn("ends during a call ok", out)

    def test_the_stored_faces_key_is_known_before_the_healthy_mark(self) -> None:
        src = (MAIN / "mg_face.c").read_text()
        rec = "\n".join(function(src, sig) for sig in ("static const char *rec_bad_size(", "static uint8_t *rec_read(",
                                                       "static bool rec_absent(",
                                                       "static bool face_owner_now(", "static bool face_rec_is_mine(",
                                                       "static uint8_t *face_pixel_stored(",
                                                       "int mg_face_pixel_identity(", "static void face_boot_load(",
                                                       "uint16_t *mg_face_pixel_picture("))
        with tempfile.TemporaryDirectory(prefix="face-") as d:
            h = Path(d) / "h.c"
            h.write_text(BOOTKEY_HARNESS.replace("@REC@", rec))
            out = compile_and_run(self, [h, MAIN / "mg_face_core.c", FAKES / "cJSON.c"],
                                  [str(VECTORS / "synthetic_233.jpg")])
        self.assertIn("boot key ok", out)
        self.assertIn("export after a failed boot read ok", out)
        self.assertIn("another owner's record ok", out)
        self.assertIn("a record without its owner isn't adopted ok", out)
        self.assertIn("oversized record erased ok", out)
        self.assertIn("empty record erased ok", out)
        self.assertIn("oversized erase spares a store meanwhile ok", out)

    def test_a_late_pixel_key_never_overwrites_a_newer_face(self) -> None:
        src = (MAIN / "mg_face.c").read_text()
        harness = (PUBLISH_HARNESS.replace("@BUMP@", function(src, "static void face_pixel_gen_bump("))
                   .replace("@PUBLISH@", function(src, "static void face_pixel_identity_locked(") + "\n" +
                            function(src, "static void face_pixel_identity("))
                   .replace("@LATE@", function(src, "int mg_face_pixel_identity(")))
        with tempfile.TemporaryDirectory(prefix="face-") as d:
            h = Path(d) / "h.c"
            h.write_text(harness)
            out = compile_and_run(self, [h])
        self.assertIn("late publish ok", out)

    def test_worker_starts_at_12_kb_and_holds_nothing_after(self) -> None:
        src = (MAIN / "mg_face.c").read_text()
        reap = src[src.index("#if CONFIG_MUSE_STACKS_IN_PSRAM\n/* The last run's task"):src.index("/* Starts the worker if work is due")]
        for psram, line in (("1", "psram kick ok"), ("0", "internal kick ok")):
            harness = KICK_HARNESS.replace("@PSRAM@", psram).replace("@WORKER_TAIL@", reap).replace(
                "@KICK@", function(src, "static void face_kick("))
            with tempfile.TemporaryDirectory(prefix="face-") as d:
                h = Path(d) / "h.c"
                h.write_text(harness)
                out = compile_and_run(self, [h])
            self.assertIn(line, out)
            self.assertIn("none during a call ok", out)

    def test_atomic_store(self) -> None:
        src = (MAIN / "mg_face.c").read_text()
        harness = STORE_HARNESS.replace("@REC_WRITE@", function(src, "static esp_err_t rec_write(")).replace(
            "@REC_ERASE@", function(src, "static void rec_erase("))
        with tempfile.TemporaryDirectory(prefix="face-") as d:
            h = Path(d) / "h.c"
            h.write_text(harness)
            out = compile_and_run(self, [h, MAIN / "mg_face_core.c", FAKES / "cJSON.c"])
        self.assertIn("store ok", out)


# The avatar face's white matte (CONFIG_MUSE_AVATAR_WHITE_MATTE, main/mg_face_matte.c) on synthetic panels, with the
# avatar's own matte (components/muse/muse_avatar_matte.c) and compositor (muse_avatar_render.c) underneath.
MATTE_HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_face_core.h"
#include "mg_face_matte.h"
#include "muse_avatar_render.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

/* Every buffer the matte takes, counted; the s_fail_at'th fails. */
static unsigned s_allocs, s_fail_at, s_live;
static void *matte_malloc(size_t n)
{
    if (++s_allocs == s_fail_at) return NULL;
    void *p = malloc(n);
    CHECK(p);
    s_live++;
    return p;
}
static void matte_free(void *p)
{
    if (p) {
        CHECK(s_live > 0);
        s_live--;
        free(p);
    }
}
#define MATTE_MALLOC(n) matte_malloc(n)
#define free(p) matte_free(p)
@MATTE@
#undef free

enum { OUTLINE = 0x2104, CANARY = 0x5AA5 };   /* dark grey; a colour around the picture nothing may touch or read */
static uint16_t s_panel[466 * 466], s_before[466 * 466];

/* An iw x ih white picture where face_place puts it, with a dark square outline around more white (white inside a
 * contour: the matte is no colour key). Around it a canary in place of the decoder's black, so a write of black
 * there, or a border read from outside the picture, shows. */
static void picture(int pw, int ph, int iw, int ih, int *x0, int *y0)
{
    int scale;
    CHECK(face_place(iw, ih, pw, ph, &scale, x0, y0) && scale == 1);
    for (size_t i = 0; i < sizeof(s_panel) / sizeof(s_panel[0]); i++) {
        s_panel[i] = CANARY;
    }
    for (int y = 0; y < ih; y++) {
        for (int x = 0; x < iw; x++) {
            bool box = x >= iw / 4 && x <= iw * 3 / 4 && y >= ih / 4 && y <= ih * 3 / 4;
            bool edge = x == iw / 4 || x == iw * 3 / 4 || y == ih / 4 || y == ih * 3 / 4;
            s_panel[(size_t)(*y0 + y) * pw + *x0 + x] = box && edge ? OUTLINE : 0xFFFF;
        }
    }
    memcpy(s_before, s_panel, sizeof(s_panel));
}

static void inside(int pw, int ph, int iw, int ih)
{
    int x0, y0;
    picture(pw, ph, iw, ih, &x0, &y0);
    muse_avatar_matte_stats_t st;
    CHECK(mg_face_matte_render(s_panel, pw, ph, iw, ih, 1, &st) == NULL);
    CHECK(st.applied && st.removed > 0 && s_live == 0);
    for (int y = 0; y < ph; y++) {
        for (int x = 0; x < pw; x++) {
            size_t i = (size_t)y * pw + x;
            int ix = x - x0, iy = y - y0;
            bool in = ix >= 0 && ix < iw && iy >= 0 && iy < ih;
            bool enclosed = ix > iw / 4 && ix < iw * 3 / 4 && iy > ih / 4 && iy < ih * 3 / 4;
            if (!in || enclosed || s_before[i] == OUTLINE) {
                CHECK(s_panel[i] == s_before[i]);   /* what's around it, the outline and the white it encloses */
            } else {
                CHECK(s_panel[i] == 0);   /* the white background, over black */
            }
        }
    }
}

static void as_decoded(void)
{
    muse_avatar_matte_stats_t st;
    /* No buffer taken, the panel as decoded: a picture larger than the panel (cut), one column wider than it (its
     * left edge still rounds to 0), one uneven at its decoder scale, a scale other than the decoder's. */
    static const int cases[][3] = { { 480, 480, 1 }, { 321, 240, 1 }, { 641, 481, 2 }, { 240, 240, 2 } };
    for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
        for (size_t i = 0; i < 320 * 240; i++) {
            s_panel[i] = 0xFFFF;   /* white everywhere: only the geometry decides */
        }
        memcpy(s_before, s_panel, sizeof(s_panel));
        s_allocs = 0;
        CHECK(mg_face_matte_render(s_panel, 320, 240, cases[k][0], cases[k][1], cases[k][2], &st) == NULL);
        CHECK(!st.applied && s_allocs == 0 && !memcmp(s_panel, s_before, sizeof(s_panel)));
    }
    /* A border that isn't uniformly white, judged in place: no buffer taken, the panel as decoded. */
    int x0, y0;
    picture(320, 240, 240, 240, &x0, &y0);
    s_panel[(size_t)y0 * 320 + x0] = 0x001F;   /* a blue corner */
    memcpy(s_before, s_panel, sizeof(s_panel));
    s_allocs = 0;
    CHECK(mg_face_matte_render(s_panel, 320, 240, 240, 240, 1, &st) == NULL);
    CHECK(!st.applied && s_allocs == 0 && !memcmp(s_panel, s_before, sizeof(s_panel)));
}

static void memory(void)
{
    int x0, y0;
    muse_avatar_matte_stats_t st;
    s_allocs = 0;
    inside(320, 240, 240, 240);
    unsigned takes = s_allocs;
    CHECK(takes == 3);   /* the copy, the A8 plane, the queue: each fails below */
    for (unsigned fail = 1; fail <= takes; fail++) {
        picture(320, 240, 240, 240, &x0, &y0);
        s_allocs = 0;
        s_fail_at = fail;
        const char *why = mg_face_matte_render(s_panel, 320, 240, 240, 240, 1, &st);
        CHECK(why && !strcmp(why, "out of memory"));
        CHECK(!st.applied && s_live == 0 && !memcmp(s_panel, s_before, sizeof(s_panel)));
    }
    s_fail_at = 0;
    inside(320, 240, 240, 240);   /* the next try, with the memory, mattes it */
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    if (!strcmp(argv[1], "inside")) {
        inside(320, 240, 240, 240);   /* letterboxed across */
        inside(320, 240, 120, 240);   /* a tall picture */
        inside(320, 240, 240, 120);   /* a wide one */
    } else if (!strcmp(argv[1], "as_decoded")) {
        as_decoded();
    } else if (!strcmp(argv[1], "memory")) {
        memory();
    } else {
        return 2;
    }
    printf("matte %s ok\n", argv[1]);
    return 0;
}
"""

class FaceMatteTest(unittest.TestCase):
    def matte(self, case: str) -> None:
        src = (MAIN / "mg_face_matte.c").read_text()
        with tempfile.TemporaryDirectory(prefix="face-") as d:
            h = Path(d) / "h.c"
            h.write_text(MATTE_HARNESS.replace("@MATTE@", function(src, "const char *mg_face_matte_render(")))
            out = compile_and_run(self, [h, MAIN / "mg_face_core.c", FAKES / "cJSON.c", MUSE / "muse_avatar_matte.c",
                                         MUSE / "muse_avatar_render.c"], [case], includes=[MUSE])
        self.assertIn(f"matte {case} ok", out)

    def test_only_the_pictures_white_background_goes(self) -> None:
        self.matte("inside")

    def test_a_cut_or_uneven_picture_is_left_as_decoded(self) -> None:
        self.matte("as_decoded")

    def test_any_allocation_failure_leaves_the_panel_and_holds_nothing(self) -> None:
        self.matte("memory")


# The stored picture drawn again after a render or read that failed (face_redraw, with the matte), against Store, Pick
# and Forget: face_render, face_apply, face_show_stored, face_boot_load, face_record_unread, face_forget_now,
# face_work_due, face_work_once and mg_face_pick from main/mg_face.c, a record from tests/face_vectors, the decode
# and the Size and scrim faked.
REDRAW_HARNESS = r"""
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_face_core.h"
#include "mg_face_render_retry.h"
#include "cJSON.h"
/* (the fake cJSON's missing helper, as the library's) */
static cJSON *cJSON_AddObjectToObject(cJSON *o, const char *name) { return cJSON_AddItemToObject(o, name, cJSON_CreateObject()); }

#define CONFIG_MUSE_AVATAR_WHITE_MATTE 1
#define CONFIG_MUSE_GADGET_BLE_LIVE_CALL 1
#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define FACE_PSRAM_BSS
#define ESP_LOGI(tag, ...) do { (void)tag; printf("I "); printf(__VA_ARGS__); printf("\n"); } while (0)
#define ESP_LOGW(tag, ...) do { (void)tag; printf("W "); printf(__VA_ARGS__); printf("\n"); } while (0)
static const char *TAG = "mg.face";
static int s_mux;
#define taskENTER_CRITICAL(m) (void)(m)
#define taskEXIT_CRITICAL(m) (void)(m)
static int64_t s_now = 1000000;
static int64_t now_us(void) { return s_now; }
static struct { int width, height; } s_board = { 4, 4 }, *muse_board = &s_board;

static bool s_loaded, s_have, s_unread, s_shown, s_from_avatar;
static face_pick_t s_pick = FACE_PICK_AVATAR;
static bool s_pick_made;
static face_size_t s_size = FACE_SIZE_LARGE;
static face_rec_t s_rec;
static face_sched_t s_sched;
static face_render_retry_t s_redraw;
static char s_node[FACE_NODE_MAX] = "n1", s_name[FACE_NAME_MAX];
static uint16_t *s_plain;
static atomic_uint s_forgets;
static unsigned s_forgets_seen;
static atomic_bool s_enabled = true, s_pick_dirty, s_size_dirty, s_check_now;
static uint32_t s_look_session;

/* NVS: the stored record (reads counted), a read that fails now, the erases */
static uint8_t *s_flash;
static size_t s_flash_len;
static bool s_read_fails, s_erase_fails;
static bool s_oversized;   /* the stored blob over the most a record holds: never read */
static unsigned s_reads, s_erases;
static void (*s_during_read)(void);   /* a hook run once during a read (a call beginning) */
static uint8_t *rec_read(size_t *len)
{
    s_reads++;
    *len = 0;
    if (s_during_read) {
        void (*f)(void) = s_during_read;
        s_during_read = NULL;
        f();
    }
    if (s_read_fails || s_oversized || !s_flash) return NULL;
    uint8_t *p = malloc(s_flash_len);
    CHECK(p);
    memcpy(p, s_flash, s_flash_len);
    *len = s_flash_len;
    return p;
}
static const char *rec_bad_size(void) { return s_oversized ? "over the most a record holds" : NULL; }
static bool rec_absent(void) { return !s_flash; }
static void rec_erase(const char *why)
{
    (void)why;
    s_erases++;
    if (s_erase_fails) return;   /* (as nvs_erase_key or its commit failing) */
    free(s_flash);
    s_flash = NULL;
    s_oversized = false;
}
static void name_save(const char *name) { (void)name; }
static void (*s_during_save)(void);   /* a hook run once during a Pick's NVS write (a call beginning) */
static unsigned s_size_saves;
static void size_save(face_size_t size) { (void)size; s_size_saves++; }
static void pick_save(face_pick_t pick)
{
    (void)pick;
    if (s_during_save) {
        void (*f)(void) = s_during_save;
        s_during_save = NULL;
        f();
    }
}
static face_size_t size_now(void) { return s_size; }
static bool face_pixel_key(const uint8_t *jpeg, size_t len, uint8_t key[32]) { (void)jpeg; (void)len; memset(key, 0, 32); return false; }
static bool face_owner_now(uint8_t out[32]) { memset(out, 0, 32); return false; }
static bool face_rec_is_mine(const face_rec_t *r, const uint8_t *owner) { (void)r; (void)owner; return true; }
static unsigned s_revokes;   /* the record's pixel key taken back (a record erased or gone) */
static void face_pixel_identity(const uint8_t key[32], bool ok, bool stored) { (void)key; s_revokes += !ok && stored; }
static void face_pixel_identity_locked(const uint8_t key[32], bool ok, bool stored) { (void)key; s_revokes += !ok && stored; }
static void pub_take(void) {}
static void pub_give(void) {}
static bool muse_bootguard_is_healthy(void) { return true; }
static int muse_ui_image_bits(void) { return 16; }
static bool s_busy;   /* a call or a video stream */
static unsigned s_busy_checks;   /* nonzero: the call ends once this many more checks have seen it */
static bool face_busy_elsewhere(void)
{
    bool busy = s_busy;
    if (busy && s_busy_checks && !--s_busy_checks) s_busy = false;
    return busy;
}
static uint32_t s_session;   /* 0: no session, nothing may be asked of the VM */
static uint32_t noise_ctrl_session_live(void) { return s_session; }
/* face.set (mg_face_command and finish_set below): its pending state, and the results sent for it
 * (noise_ctrl_send_command_result), each to the session generation it names */
typedef uint64_t noise_ctrl_session_generation_t;
static bool s_set_pending;
static noise_ctrl_session_generation_t s_set_gen;
static char s_set_id[64];
static uint32_t s_set_seq, s_set_session;
static uint32_t s_cap = FACE_JPEG_MAX;
static const char *mg_face_own_path(void) { return "workspace/devices/n1/face.jpg"; }
static unsigned s_results;
static bool s_result_ok;
static noise_ctrl_session_generation_t s_result_gen;
static char s_result_id[64], s_result_code[32];
static void noise_ctrl_send_command_result(noise_ctrl_session_generation_t gen, const char *id, cJSON *result)
{
    s_results++;
    s_result_gen = gen;
    snprintf(s_result_id, sizeof(s_result_id), "%s", id);
    s_result_ok = cJSON_IsTrue(cJSON_GetObjectItem(result, "ok"));
    cJSON *e = cJSON_GetObjectItem(cJSON_GetObjectItem(result, "error"), "code");
    snprintf(s_result_code, sizeof(s_result_code), "%s", e && e->valuestring ? e->valuestring : "");
    cJSON_Delete(result);
}
static void finish_set(uint32_t seq, bool ok, const char *code, const char *message, uint32_t bytes, int w, int h);
/* A look: never for a local redraw. A forced one answers the face.set its pass claimed (set_seq), whatever came into
 * the slot while it ran (s_during_look: meanwhile, on another task). */
static unsigned s_looks;
static void (*s_during_look)(void);
static void face_look(bool forced, uint32_t set_seq)
{
    CHECK(s_session);   /* a local redraw never asks the VM */
    CHECK(forced || !set_seq);
    s_looks++;
    if (s_during_look) {
        void (*f)(void) = s_during_look;
        s_during_look = NULL;
        f();
    }
    finish_set(set_seq, true, NULL, NULL, 1, 1, 1);
    face_sched_on_look(&s_sched, true, now_us());
}
static void face_kick(void) {}

/* A Forget as mg_face_forget makes it: the count, then the erase. */
static void forget(void)
{
    atomic_fetch_add(&s_forgets, 1);
    free(s_flash);
    s_flash = NULL;
}

/* s_show_lock, one task here (two: LOCK_HARNESS): taken and given back in pairs, never held at a pass's end. */
typedef void *SemaphoreHandle_t;
static int s_show_obj;
static bool s_show_held;
static SemaphoreHandle_t show_take(void)
{
    CHECK(!s_show_held);
    s_show_held = true;
    return &s_show_obj;
}
static void show_give(SemaphoreHandle_t lock) { CHECK(lock == &s_show_obj && s_show_held); s_show_held = false; }

/* muse_ui: the home's picture and the calling screen's, each taking the buffer handed to it (latest wins). A picture
 * handed over under a Pick that doesn't show it is stale. */
static uint16_t *s_home, *s_call;
static unsigned s_handoffs, s_stale;
static void muse_ui_face_bg_set(uint16_t *px) { s_stale += px && s_pick != FACE_PICK_AVATAR; free(s_home); s_home = px; s_handoffs++; }
static void muse_ui_face_plain_set(uint16_t *px)
{
    s_stale += px && s_pick != FACE_PICK_AVATAR;
    free(s_call);
    s_call = px;
    s_handoffs++;
}

/* The pictures: s_drawing is what the record draws now. The decode and matte can fail for memory (the calling
 * screen's copy and the Size and scrim after it are the Store harness's), the decoder can refuse the picture, and a
 * hook can run once during it. */
static uint16_t s_drawing = 1;
static unsigned s_renders;
static bool s_decode_oom, s_decode_refuses;
static void (*s_during_render)(void);
#define FACE_MALLOC(n) malloc(n)
static uint16_t *face_decode(const uint8_t *jpeg, size_t len, const char **why, int *iw, int *ih, int *scale)
{
    (void)jpeg; (void)len;
    s_renders++;
    *iw = *ih = 4;
    *scale = 1;
    if (s_during_render) {
        void (*f)(void) = s_during_render;
        s_during_render = NULL;
        f();
    }
    if (s_decode_oom || s_decode_refuses) {
        *why = s_decode_oom ? "out of memory" : "not a valid JPEG";
        return NULL;
    }
    uint16_t *px = calloc(16, sizeof(uint16_t));
    CHECK(px);
    px[0] = s_drawing;
    *why = NULL;
    return px;
}
static uint16_t *face_finish(uint16_t *px, face_size_t size, const char **why)
{
    (void)size;
    (void)why;
    return px;
}
@FACE@

#define LATER (30 * 1000 * 1000LL)   /* past the longest wait */
static bool shows(uint16_t id) { return s_home && s_call && s_home[0] == id && s_call[0] == id; }

/* Shown, and a redraw waiting after a render that failed for memory. */
static void shown_with_a_wait(void)
{
    face_work_once();
    CHECK(shows(1));
    s_decode_oom = true;
    face_show_stored();
    s_decode_oom = false;
    CHECK(s_redraw.at_us);
}

/* Everything taken from the record gone, the wait with it: nothing shown, nothing left to do (the record itself
 * erased unless the erase failed). */
static void all_gone(unsigned erases)
{
    CHECK(s_erases == erases && !s_have && !s_unread && !s_rec.jpeg_len && !s_rec.etag[0]);
    CHECK(!s_home && !s_call && !s_redraw.at_us && !face_work_due(false, s_now) && s_revokes == 1 && !s_stale);
    CHECK(s_erase_fails ? s_flash != NULL : s_flash == NULL);
}
static void call_begins(void) { s_busy = true; }
/* A call that begins, and ends right after the next check has seen it. */
static void call_begins_and_ends(void) { s_busy = true; s_busy_checks = 1; }
/* face.set {path, byte_len} on the session of generation gen: accepted, its answer to come. */
static cJSON *s_set_params;
static void face_set_accepted(const char *id, noise_ctrl_session_generation_t gen)
{
    cJSON *r = mg_face_command(s_set_params, id, gen);
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(r, "_async")));
    cJSON_Delete(r);
}
/* While a look on session 9 runs: 9 closes, 10 opens and a face.set comes on it. */
static void reconnect_with_a_face_set(void)
{
    s_session = 10;
    face_set_accepted("r10", 10);
}


int main(int argc, char **argv)
{
    CHECK(argc == 3);
    FILE *f = fopen(argv[2], "rb");
    CHECK(f);
    static uint8_t jpeg[16384];
    size_t jl = fread(jpeg, 1, sizeof(jpeg), f);
    fclose(f);
    int w = 0, h = 0;
    bool progressive = false;
    CHECK(face_jpeg_frame(jpeg, jl, &w, &h, &progressive));
    uint8_t owner[32] = { 1 };
    s_flash_len = sizeof(face_rec_t) + jl;
    s_flash = malloc(s_flash_len);
    CHECK(s_flash && face_rec_build_owned(s_flash, s_flash_len, jpeg, (uint32_t)jl, w, h, "\"e1\"", "n1", "",
                                          FACE_SRC_FILE, "/fs/raw/workspace/devices/n1/face.jpg", owner) == s_flash_len);
    const char *c = argv[1];
    if (!strcmp(c, "render")) {
        /* Shown, then drawn again (a Size change) failing for memory: both pictures stay, nothing is tried again at
         * once, and the pair is drawn from flash later. */
        face_work_once();
        CHECK(shows(1) && !face_work_due(false, s_now));
        uint16_t *home = s_home, *call = s_call;
        unsigned handoffs = s_handoffs;
        s_drawing = 2;
        s_decode_oom = true;
        face_show_stored();
        CHECK(s_home == home && s_call == call && s_handoffs == handoffs && !s_plain);
        CHECK(!face_work_due(false, s_now));
        s_decode_oom = false;
        s_now += LATER;
        CHECK(face_work_due(false, s_now));
        face_work_once();
        CHECK(shows(2) && !face_work_due(false, s_now) && s_erases == 0);
    } else if (!strcmp(c, "boot_memory")) {
        /* The boot's record checks but can't be drawn for memory: kept (not erased as damaged), drawn later. */
        s_decode_oom = true;
        face_work_once();
        CHECK(s_have && !s_home && !s_call && s_erases == 0 && !face_work_due(false, s_now));
        s_decode_oom = false;
        s_now += LATER;
        CHECK(face_work_due(false, s_now));
        face_work_once();
        CHECK(shows(1) && !face_work_due(false, s_now) && s_erases == 0);
    } else if (!strcmp(c, "boot_read")) {
        /* The boot's read of the record fails now (not "none"). A look before its time (face_record_unread) and an
         * unrelated pass don't read it again; at its time it's read and shown. */
        s_read_fails = true;
        face_work_once();
        CHECK(!s_have && s_unread && !s_home && s_erases == 0 && !face_work_due(false, s_now));
        unsigned reads = s_reads;
        CHECK(face_record_unread() && s_reads == reads);
        atomic_store(&s_size_dirty, true);
        face_work_once();
        CHECK(s_reads == reads && !s_home);
        s_read_fails = false;
        s_now += LATER;
        s_busy = true;   /* due, but a call is on: a look under way and the pass leave it unread */
        CHECK(face_record_unread() && s_reads == reads);
        face_work_once();
        CHECK(s_reads == reads && !s_home);
        s_busy = false;
        CHECK(face_work_due(false, s_now));
        face_work_once();
        CHECK(shows(1) && !s_unread && !face_work_due(false, s_now));
    } else if (!strcmp(c, "forget")) {
        /* A Forget while a redraw waits: the pictures go, and the forgotten one is never drawn again. */
        face_work_once();
        s_decode_oom = true;
        face_show_stored();
        forget();
        face_work_once();
        CHECK(!s_home && !s_call && !s_have);
        s_decode_oom = false;
        s_now += LATER;
        unsigned handoffs = s_handoffs;
        CHECK(!face_work_due(false, s_now));
        face_work_once();
        CHECK(!s_home && !s_call && s_handoffs == handoffs);
    } else if (!strcmp(c, "forget_render")) {
        /* A Forget during a redraw's render: nothing of the record is handed over after it; its pass clears both. */
        face_work_once();
        CHECK(shows(1));
        uint16_t *home = s_home, *call = s_call;
        unsigned handoffs = s_handoffs;
        s_drawing = 2;
        s_during_render = forget;
        face_show_stored();
        CHECK(s_home == home && s_call == call && s_handoffs == handoffs && !s_plain);
        face_work_once();
        CHECK(!s_home && !s_call && !s_have && !face_work_due(false, s_now));
    } else if (!strcmp(c, "pick_due")) {
        /* Pixel picked as the redraw comes due, before the worker has seen it: nothing read or decoded, the wait ends. */
        shown_with_a_wait();
        s_now += LATER;
        mg_face_pick(false);
        unsigned reads = s_reads, renders = s_renders;
        face_work_once();
        CHECK(s_reads == reads && s_renders == renders && !s_home && !s_call && !s_redraw.at_us);
        CHECK(!face_work_due(false, s_now) && !s_stale);
    } else if (!strcmp(c, "pick_unread_early")) {
        /* The boot's read fails; Pixel is picked and seen by a pass before its time: the record stays owed (unread,
         * its time kept), so an idle tick still starts the worker then, which reads it for its validator and pixel
         * key with nothing decoded. */
        s_read_fails = true;
        face_work_once();
        CHECK(s_unread && s_redraw.at_us);
        int64_t at = s_redraw.at_us;
        mg_face_pick(false);
        unsigned reads = s_reads;
        face_work_once();
        CHECK(s_unread && s_redraw.at_us == at && s_reads == reads && !s_have);
        s_read_fails = false;
        CHECK(!face_work_due(false, s_now));
        s_now += LATER;
        CHECK(face_work_due(false, s_now));
        face_work_once();
        CHECK(s_have && s_rec.jpeg_len && !s_unread && s_renders == 0 && !s_home && !s_call && !s_redraw.at_us);
        CHECK(!face_work_due(false, s_now) && !s_stale);
    } else if (!strcmp(c, "busy")) {
        /* During a call or a stream, a due redraw, an Avatar pick and a Size change wait, on a worker already running:
         * nothing read or rendered, nothing consumed. After it, all of it is done, with one drawing for the Pick and
         * the Size. A Forget's cleanup doesn't wait. */
        shown_with_a_wait();
        s_drawing = 2;
        s_busy = true;
        s_now += LATER;
        atomic_store(&s_pick_dirty, true);
        atomic_store(&s_size_dirty, true);
        unsigned reads = s_reads, renders = s_renders;
        CHECK(face_media_waits());
        face_work_once();
        CHECK(s_reads == reads && s_renders == renders && shows(1));
        CHECK(atomic_load(&s_pick_dirty) && atomic_load(&s_size_dirty) && s_redraw.at_us);
        s_busy = false;
        CHECK(!face_media_waits() && face_work_due(false, s_now));
        face_work_once();
        CHECK(shows(2) && s_renders == renders + 1);
        CHECK(!atomic_load(&s_pick_dirty) && !atomic_load(&s_size_dirty) && !face_work_due(false, s_now));
        s_busy = true;
        forget();
        CHECK(!face_media_waits());
        face_work_once();
        CHECK(!s_home && !s_call && !s_have && face_media_waits());
    } else if (!strcmp(c, "busy_render")) {
        /* A redraw due with an Avatar pick, a Size change and a look owed: the redraw leaves the drawing to the Pick,
         * which saves the Size and draws once for both. A call begins during that drawing: it finishes, and nothing
         * after it starts (no read, render or look) and nothing more is consumed; after the call the look is done,
         * the picture drawn once in all. */
        shown_with_a_wait();
        s_drawing = 2;
        s_session = 7;
        s_now += LATER;
        atomic_store(&s_pick_dirty, true);
        atomic_store(&s_size_dirty, true);
        atomic_store(&s_check_now, true);
        s_during_render = call_begins;
        unsigned reads = s_reads, renders = s_renders;
        face_work_once();
        CHECK(shows(2) && s_reads == reads + 1 && s_renders == renders + 1 && s_looks == 0);
        CHECK(!atomic_load(&s_pick_dirty) && !atomic_load(&s_size_dirty) && atomic_load(&s_check_now));
        s_busy = false;
        face_work_once();
        CHECK(s_renders == renders + 1 && s_looks == 1 && shows(2));
        CHECK(!atomic_load(&s_pick_dirty) && !atomic_load(&s_size_dirty) && !face_work_due(true, s_now));
    } else if (!strcmp(c, "busy_save")) {
        /* A call begins during an Avatar pick's NVS write, with a Size change owed too: neither the Pick's drawing nor
         * the Size's save starts, both are owed (and the look kept) until the call ends; then the Size is saved and
         * the picture drawn once for both, and looked for. A call that ends right after the Pick's check leaves the
         * drawing to the Size's step in the same pass: still one read and one drawing. */
        face_work_once();
        CHECK(shows(1));
        s_drawing = 2;
        s_session = 7;
        atomic_store(&s_pick_dirty, true);
        atomic_store(&s_size_dirty, true);
        s_during_save = call_begins;
        unsigned reads = s_reads, renders = s_renders, saves = s_size_saves;
        face_work_once();
        CHECK(s_reads == reads && s_renders == renders && shows(1) && s_looks == 0 && atomic_load(&s_check_now));
        CHECK(s_size_saves == saves && atomic_load(&s_size_dirty));
        s_busy = false;
        CHECK(face_work_due(false, s_now));
        face_work_once();
        CHECK(shows(2) && s_renders == renders + 1 && s_size_saves == saves + 1 && s_looks == 1);
        CHECK(!atomic_load(&s_size_dirty) && !face_work_due(true, s_now));
        s_drawing = 3;
        atomic_store(&s_pick_dirty, true);
        atomic_store(&s_size_dirty, true);
        s_during_save = call_begins_and_ends;
        face_work_once();
        CHECK(shows(3) && s_reads == reads + 2 && s_renders == renders + 2 && s_size_saves == saves + 2);
        CHECK(s_looks == 2 && !s_busy && !atomic_load(&s_size_dirty) && !face_work_due(true, s_now));
    } else if (!strcmp(c, "busy_read")) {
        /* A call begins during the boot's read: the record isn't drawn, it's left unread and read again after it. */
        s_during_read = call_begins;
        face_work_once();
        CHECK(!s_have && s_unread && s_renders == 0 && !s_home);
        CHECK(face_record_unread() && !s_home);
        s_busy = false;
        face_work_once();
        CHECK(shows(1) && !s_unread && !face_work_due(false, s_now));
    } else if (!strcmp(c, "set_gone")) {
        /* A face.set accepted during a call waits with the rest; its session closes and another opens. Its answer
         * can't arrive, so the pass after the call retires it unanswered and forces no look on the new session. A
         * face.set from a newer session isn't refused as busy behind one whose session has gone, and its own look
         * answers it on its session; a second one on the same session is still busy. */
        s_session = 7;
        face_work_once();   /* (the boot's load and look) */
        CHECK(shows(1));
        unsigned looks = s_looks;
        cJSON *params = cJSON_CreateObject();
        cJSON_AddStringToObject(params, "path", "workspace/devices/n1/face.jpg");
        cJSON_AddNumberToObject(params, "byte_len", 9000);
        s_busy = true;
        cJSON *r = mg_face_command(params, "r7", 7);
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(r, "_async")));
        cJSON_Delete(r);
        face_work_once();
        CHECK(s_looks == looks && s_set_pending && face_work_due(true, s_now));
        s_session = 8;   /* 7 closed, 8 opened */
        s_busy = false;
        face_work_once();
        CHECK(s_looks == looks && !s_set_pending && s_results == 0 && !face_work_due(true, s_now));
        s_busy = true;
        r = mg_face_command(params, "r8", 8);
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(r, "_async")));
        cJSON_Delete(r);
        r = mg_face_command(params, "r8b", 8);
        CHECK(cJSON_IsFalse(cJSON_GetObjectItem(r, "ok")));
        cJSON_Delete(r);
        s_session = 9;   /* 8 closed, 9 opened */
        r = mg_face_command(params, "r9", 9);
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(r, "_async")));
        cJSON_Delete(r);
        s_busy = false;
        face_work_once();
        CHECK(s_looks == looks + 1 && s_results == 1 && s_result_gen == 9 && !strcmp(s_result_id, "r9"));
        CHECK(!s_set_pending && !face_work_due(true, s_now));
        cJSON_Delete(params);
    } else if (!strcmp(c, "set_claim")) {
        /* A reconnect across the claim, where a pass reads the session, retires a face.set whose session another has
         * replaced and takes the one its look answers, all at once. A face.set accepted before its session took
         * requests is bound to that session all the same: replaced, it's retired unanswered and forces no look on
         * the new one; not replaced, its look answers it there once that session takes requests. A newer session's
         * face.set that comes while the last one's look runs is never answered by that look; its own look answers it
         * on its session. With none open, it's answered unreachable on its own. */
        s_session = 7;
        face_work_once();   /* (the boot's load and look) */
        CHECK(shows(1));
        unsigned looks = s_looks;
        s_set_params = cJSON_CreateObject();
        cJSON_AddStringToObject(s_set_params, "path", "workspace/devices/n1/face.jpg");
        cJSON_AddNumberToObject(s_set_params, "byte_len", 9000);
        s_session = 0;   /* 7 closed; 8 is up, its link.register not acknowledged yet */
        s_busy = true;
        face_set_accepted("r8", 8);
        s_session = 9;   /* 8 closed before it took requests; 9 opened */
        s_busy = false;
        face_work_once();
        CHECK(s_looks == looks && !s_set_pending && s_results == 0 && !face_work_due(true, s_now));
        face_set_accepted("r9", 9);
        s_during_look = reconnect_with_a_face_set;
        face_work_once();
        CHECK(s_looks == looks + 1 && s_results == 0 && s_set_pending);   /* 9's look answered neither */
        face_work_once();
        CHECK(s_looks == looks + 2 && s_results == 1 && s_result_ok && s_result_gen == 10);
        CHECK(!strcmp(s_result_id, "r10") && !s_set_pending && !face_work_due(true, s_now));
        s_busy = true;
        face_set_accepted("r10b", 10);
        s_session = 0;   /* 10 closed, none open */
        s_busy = false;
        face_work_once();
        CHECK(s_looks == looks + 2 && s_results == 2 && !s_result_ok && !strcmp(s_result_code, "unreachable"));
        CHECK(s_result_gen == 10 && !strcmp(s_result_id, "r10b") && !s_set_pending);
        face_set_accepted("r11", 11);   /* 11 is up, its link.register not acknowledged yet */
        s_session = 11;                 /* 11 takes requests */
        face_work_once();
        CHECK(s_looks == looks + 3 && s_results == 3 && s_result_ok && s_result_gen == 11);
        CHECK(!strcmp(s_result_id, "r11") && !s_set_pending && !face_work_due(true, s_now));
        cJSON_Delete(s_set_params);
    } else if (!strcmp(c, "gone")) {
        /* The record shown, a redraw waiting, a read that fails now (kept, tried again), then the record found gone
         * from NVS: its header, validator and both pictures go. */
        face_work_once();
        CHECK(shows(1) && s_have && s_rec.jpeg_len);
        s_decode_oom = true;
        face_show_stored();
        s_decode_oom = false;
        s_read_fails = true;
        s_now += LATER;
        face_work_once();
        CHECK(shows(1) && s_have && !face_work_due(false, s_now));
        s_read_fails = false;
        free(s_flash);
        s_flash = NULL;
        s_now += LATER;
        face_work_once();
        CHECK(!s_have && !s_home && !s_call && !s_rec.jpeg_len && !s_rec.etag[0] && !face_work_due(false, s_now));
        CHECK(s_revokes == 1 && s_erases == 0);
    } else if (!strcmp(c, "corrupt") || !strcmp(c, "oversized") || !strcmp(c, "refused")) {
        /* The record shown, a redraw waiting, then at its time the record no longer checks (its JPEG's CRC), is over
         * the most a record holds, or its picture is refused by the decoder: erased as the boot's load erases one,
         * and its header, validator, pixel key, both pictures and the wait go with it. */
        shown_with_a_wait();
        if (!strcmp(c, "corrupt")) s_flash[s_flash_len - 1] ^= 0xFF;
        if (!strcmp(c, "oversized")) s_oversized = true;
        if (!strcmp(c, "refused")) s_decode_refuses = true;
        s_now += LATER;
        face_work_once();
        all_gone(1);
    } else if (!strcmp(c, "corrupt_kept")) {
        /* The same, with the erase failing: the bad record stays in NVS, but nothing of it is trusted (no validator, no
         * key, no pictures), and nothing is retried for it. */
        shown_with_a_wait();
        s_erase_fails = true;
        s_flash[s_flash_len - 1] ^= 0xFF;
        s_now += LATER;
        face_work_once();
        all_gone(1);
        unsigned reads = s_reads;
        s_now += LATER;
        face_work_once();
        CHECK(s_reads == reads && s_erases == 1);
    } else if (!strcmp(c, "boot_oversized_kept")) {
        /* At boot, a record over the most a record holds whose erase fails: dropped as with none stored (not unread,
         * nothing to read again), and nothing retried for it after. */
        s_oversized = true;
        s_erase_fails = true;
        face_work_once();
        CHECK(s_erases == 1 && !s_have && !s_unread && !s_redraw.at_us && !face_work_due(false, s_now));
        unsigned reads = s_reads;
        s_now += LATER;
        face_work_once();
        CHECK(s_reads == reads && s_erases == 1 && !s_home && !s_call);
    } else if (!strcmp(c, "boot_damaged")) {
        /* The boot's read fails now; at its time the record reads but is damaged: erased once, and nothing left to
         * do (no second pass taking its key back again or calling it gone). */
        s_read_fails = true;
        face_work_once();
        CHECK(s_unread && s_redraw.at_us);
        s_read_fails = false;
        s_flash[s_flash_len - 1] ^= 0xFF;
        s_now += LATER;
        face_work_once();
        all_gone(1);
    } else {
        return 2;
    }
    free(s_home);
    free(s_call);
    free(s_flash);
    printf("redraw %s ok\n", c);
    return 0;
}
"""


class FaceRedrawTest(unittest.TestCase):
    def redraw(self, case: str) -> None:
        src = (MAIN / "mg_face.c").read_text()
        live_of = function((MAIN / "noise_control.h").read_text(), "static inline uint32_t noise_ctrl_session_live_of(")
        face = live_of + "\n" + "\n".join(function(src, sig) for sig in (
            "static void face_redraw(", "static bool face_redraw_due(", "static bool face_redraw_waiting(",
            "static void face_redraw_owed(",
            "static void face_plain_render(", "static bool face_plain_copy(", "static void face_plain_apply(",
            "static void face_plain_drop(", "static uint16_t *face_render(", "static void face_hand_over(",
            "static void face_apply(", "static bool face_forgot(", "static void face_stored_gone(",
            "static void face_show_stored(", "static void face_boot_load(", "static bool face_record_unread(",
            "static void face_forget_now(", "static void face_size_changed(", "static bool face_work_due(",
            "static bool face_forget_pending(", "static bool face_media_waits(",
            "static void finish_set(", "static void face_work_once(", "static bool face_pick_set(", "void mg_face_pick(",
            "cJSON *mg_face_command("))
        with tempfile.TemporaryDirectory(prefix="face-") as d:
            h = Path(d) / "h.c"
            h.write_text(REDRAW_HARNESS.replace("@FACE@", face))
            out = compile_and_run(self, [h, MAIN / "mg_face_core.c", MAIN / "mg_face_render_retry.c", FAKES / "cJSON.c"],
                                  [case, str(VECTORS / "synthetic_233.jpg")], includes=[MUSE])
        self.assertIn(f"redraw {case} ok", out)

    def cases(self, *names: str) -> None:
        for name in names:
            with self.subTest(case=name):
                self.redraw(name)

    def test_a_failed_render_keeps_both_pictures_and_draws_them_later(self) -> None:
        self.redraw("render")

    def test_a_boot_that_cant_draw_keeps_the_record_and_reads_it_at_its_time(self) -> None:
        self.cases("boot_memory", "boot_read")

    def test_a_forget_ends_the_redraw_and_wins_over_one_rendering(self) -> None:
        self.cases("forget", "forget_render")

    def test_a_pixel_pick_ends_the_redraw_and_nothing_is_drawn_for_it(self) -> None:
        self.cases("pick_due", "pick_unread_early")

    def test_no_stored_read_or_render_during_a_call_or_a_stream(self) -> None:
        self.cases("busy", "busy_render", "busy_save", "busy_read")

    def test_a_face_set_deferred_past_its_session_is_retired(self) -> None:
        self.cases("set_gone", "set_claim")

    def test_a_record_gone_or_damaged_after_it_loaded_takes_its_state_with_it(self) -> None:
        self.cases("gone", "corrupt", "oversized", "refused", "corrupt_kept", "boot_oversized_kept", "boot_damaged")


# The show lock: show_lock, show_take, show_give, face_hand_over, face_apply, mg_face_pick, mg_face_start and
# mg_face_size_set from main/mg_face.c, on two host threads with a FreeRTOS-like mutex (only its holder gives it back).
# Deterministic: each step waits on the other thread's state, never on time.
LOCK_HARNESS = r"""
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_face_core.h"
#include "mg_face_render_retry.h"

#define CONFIG_MUSE_GADGET_BLE_LIVE_CALL 1
#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
#define FACE_PSRAM_BSS
#define ESP_LOGI(tag, ...) do { (void)(tag); if (0) printf(__VA_ARGS__); } while (0)
#define ESP_LOGW(tag, ...) do { (void)(tag); if (0) printf(__VA_ARGS__); } while (0)
#define ESP_LOGE(tag, ...) do { (void)(tag); if (0) printf(__VA_ARGS__); } while (0)
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_INTERNAL 4
#define portMAX_DELAY 0xffffffffu
#define pdTRUE 1
#define FACE_MALLOC(n) malloc(n)
static const char *TAG = "mg.face";
static pthread_mutex_t s_mux = PTHREAD_MUTEX_INITIALIZER;

#define taskENTER_CRITICAL(m) pthread_mutex_lock(m)
#define taskEXIT_CRITICAL(m) pthread_mutex_unlock(m)

/* One host lock and condition for every fake mutex and every rendezvous below. */
static pthread_mutex_t g = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gc = PTHREAD_COND_INITIALIZER;
typedef struct { bool held; pthread_t holder; int waiting; } fake_mutex_t;
typedef fake_mutex_t *SemaphoreHandle_t;
static int s_made, s_deleted, s_create_calls, s_fail_create_at;
static void (*s_during_create)(void);
static SemaphoreHandle_t make(void)
{
    if (++s_create_calls == s_fail_create_at) return NULL;
    if (s_during_create) {   /* another task's first use, published while this one allocates */
        void (*f)(void) = s_during_create;
        s_during_create = NULL;
        f();
    }
    SemaphoreHandle_t m = calloc(1, sizeof(*m));
    CHECK(m);
    s_made++;
    return m;
}
static SemaphoreHandle_t xSemaphoreCreateMutexWithCaps(unsigned caps) { (void)caps; return make(); }
static SemaphoreHandle_t xSemaphoreCreateBinaryWithCaps(unsigned caps) { (void)caps; return make(); }
static void vSemaphoreDeleteWithCaps(SemaphoreHandle_t m) { CHECK(!m->held); s_deleted++; free(m); }
static int xSemaphoreTake(SemaphoreHandle_t m, unsigned wait)
{
    (void)wait;
    pthread_mutex_lock(&g);
    CHECK(!(m->held && pthread_equal(m->holder, pthread_self())));   /* not recursive: taken twice, it never returns */
    if (m->held) {
        m->waiting++;
        pthread_cond_broadcast(&gc);   /* "blocked at the take" is what the other thread waits for */
        while (m->held) pthread_cond_wait(&gc, &g);
        m->waiting--;
    }
    m->held = true;
    m->holder = pthread_self();
    pthread_mutex_unlock(&g);
    return 1;
}
static int xSemaphoreGive(SemaphoreHandle_t m)
{
    pthread_mutex_lock(&g);
    CHECK(m->held && pthread_equal(m->holder, pthread_self()));   /* FreeRTOS: only the holder gives a mutex back */
    m->held = false;
    pthread_cond_broadcast(&gc);
    pthread_mutex_unlock(&g);
    return 1;
}

static int64_t now_us(void) { return 1000000; }
static face_pick_t s_pick = FACE_PICK_AVATAR;
static bool s_pick_made, s_size_made;
static bool s_have = true, s_shown;
#if CONFIG_MUSE_AVATAR_WHITE_MATTE
static bool s_unread;
static face_render_retry_t s_redraw;
#endif
static uint16_t *s_plain;
static atomic_bool s_pick_dirty, s_size_dirty;
static void face_kick(void) {}

/* muse_ui: each setter takes the buffer handed to it; a picture handed over under a Pick that doesn't show it is
 * stale. The worker's first hand-off (the calling screen's) can wait there for the Pick thread. */
static uint16_t *s_home, *s_call;
static unsigned s_stale, s_sets;
static bool s_hold_first;
static void hand_over_hold(void);
static void muse_ui_face_bg_set(uint16_t *px)
{
    pthread_mutex_lock(&s_mux);
    s_stale += px && s_pick != FACE_PICK_AVATAR;
    s_sets++;
    pthread_mutex_unlock(&s_mux);
    free(s_home);
    s_home = px;
}
static void muse_ui_face_plain_set(uint16_t *px)
{
    pthread_mutex_lock(&s_mux);
    s_stale += px && s_pick != FACE_PICK_AVATAR;
    s_sets++;
    pthread_mutex_unlock(&s_mux);
    free(s_call);
    s_call = px;
    if (px && s_hold_first) {
        s_hold_first = false;
        hand_over_hold();
    }
}

/* mg_face_start's own calls */
static atomic_bool s_enabled;
typedef enum { MUSE_BOOT_NORMAL, MUSE_BOOT_SAFE } muse_boot_mode_t;
static muse_boot_mode_t muse_bootguard_mode(void) { return MUSE_BOOT_NORMAL; }
static const char *identity_node_id(void) { return "n1"; }
static char s_node[FACE_NODE_MAX], s_path[FACE_PATH_MAX], s_name[FACE_NAME_MAX];
static face_sched_t s_sched;
static face_size_t s_size;
static uint32_t s_cap;
typedef struct { size_t free_entries, total_entries; } nvs_stats_t;
#define ESP_OK 0
static int nvs_get_stats(const char *part, nvs_stats_t *st) { (void)part; (void)st; return -1; }
static face_pick_t s_saved = FACE_PICK_AVATAR;   /* the Pick saved in NVS */
static face_pick_t pick_load(void) { return s_saved; }
static face_size_t s_saved_size = FACE_SIZE_LARGE;   /* the Size saved in NVS */
static face_size_t size_load(void) { return s_saved_size; }
static void name_load(char *out, size_t cap) { (void)cap; out[0] = '\0'; }
static size_t int_free(void) { return 20000; }
static size_t heap_caps_get_largest_free_block(unsigned caps) { (void)caps; return 12000; }
static struct { SemaphoreHandle_t done; } s_req;
static SemaphoreHandle_t s_req_lock;
static fake_mutex_t s_pub;
static SemaphoreHandle_t pub_lock(void) { return &s_pub; }

/* mg_face_console's other commands' state (face?, face.check, face.size=, face.erase): fakes */
#define FACE_WORKER_STACK 4608
static face_rec_t s_rec;
static bool s_from_avatar;
static char s_last[96];
static unsigned s_w_runs, s_w_stack_used, s_w_ms, s_w_int_before, s_w_int_low, s_w_deferred;
static atomic_bool s_running, s_check_now, s_forget_export_stuck;
static uint32_t noise_ctrl_session_live(void) { return 0; }
static bool mg_face_forget(const char *why) { (void)why; return true; }
@FACE@

/* The Pick thread: told to go, it runs the production mg_face_pick(false), then says it's done. */
static bool s_go, s_pick_done;
static void *pick_thread(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g);
    while (!s_go) pthread_cond_wait(&gc, &g);
    pthread_mutex_unlock(&g);
    mg_face_pick(false);
    pthread_mutex_lock(&g);
    s_pick_done = true;
    pthread_cond_broadcast(&gc);
    pthread_mutex_unlock(&g);
    return NULL;
}
/* Between the worker's two hand-offs: the Pick goes, and the worker goes on once that Pick is either blocked at the
 * production take of the show lock or (without it) already done. */
static void hand_over_hold(void)
{
    pthread_mutex_lock(&g);
    s_go = true;
    pthread_cond_broadcast(&gc);
    while (!s_pick_done && !(s_show_lock && s_show_lock->waiting)) pthread_cond_wait(&gc, &g);
    pthread_mutex_unlock(&g);
}
static void other_task_first_use(void) { CHECK(show_lock()); }

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    if (!strcmp(argv[1], "race")) {
        /* A Pixel pick on another task while the worker hands over an Avatar pair: no picture of the Avatar pick
         * reaches muse_ui after it, and both end cleared. */
        CHECK(show_lock() && s_made == 1);
        pthread_t t;
        CHECK(!pthread_create(&t, NULL, pick_thread, NULL));
        s_plain = calloc(16, sizeof(uint16_t));
        uint16_t *px = calloc(16, sizeof(uint16_t));
        CHECK(s_plain && px);
        s_hold_first = true;
        face_apply(px);
        CHECK(!pthread_join(t, NULL));
        CHECK(s_pick_done && s_pick == FACE_PICK_PIXEL && !s_stale && !s_home && !s_call && !s_plain);
        CHECK(!s_show_lock->held && !s_show_lock->waiting && s_made == 1);
    } else if (!strcmp(argv[1], "keep")) {
        /* A hand-off with no picture while a record is stored (one not drawn for memory) leaves both pictures
         * shown, never the calling screen's cleared alone; with none stored, both go. */
        CHECK(show_lock());
        s_plain = calloc(16, sizeof(uint16_t));
        uint16_t *px = calloc(16, sizeof(uint16_t));
        CHECK(s_plain && px);
        face_apply(px);
        CHECK(s_home && s_call && !s_plain);
        face_apply(NULL);
        CHECK(s_home && s_call);
        s_have = false;
        face_apply(NULL);
        CHECK(!s_home && !s_call && !s_show_lock->held);
    } else if (!strcmp(argv[1], "early")) {
        /* A Pick before the face starts makes the lock, takes and gives it back; another task's first use published
         * during that making wins and the spare is freed, never taken; mg_face_start then uses the same lock, and the
         * saved Avatar pick doesn't override the Pixel one just made. Nor does the saved Small override a Large set
         * before the face starts: it's kept, and owed to the worker, which saves it. */
        s_pick = FACE_PICK_UNSET;
        s_during_create = other_task_first_use;
        mg_face_pick(false);
        CHECK(s_show_lock && !s_show_lock->held && s_made == 2 && s_deleted == 1 && s_pick == FACE_PICK_PIXEL);
        s_saved_size = FACE_SIZE_SMALL;
        mg_face_size_set(false);
        SemaphoreHandle_t lock = s_show_lock;
        mg_face_start();
        CHECK(atomic_load(&s_enabled) && s_show_lock == lock && s_req.done && s_req_lock);
        CHECK(s_made == 4 && s_deleted == 1 && s_pick == FACE_PICK_PIXEL);
        CHECK(s_size == FACE_SIZE_LARGE && atomic_load(&s_size_dirty));
    } else if (!strcmp(argv[1], "console")) {
        /* The console's face.pick= through mg_face_console: refused (its answer says so) when the first show lock can't
         * be made, nothing changed; after the face starts, the same command takes and answers ok as ever. */
        s_pick = FACE_PICK_UNSET;
        s_fail_create_at = 1;
        CHECK(mg_face_console("face.pick=pixel"));
        CHECK(s_pick == FACE_PICK_UNSET && s_sets == 0 && !atomic_load(&s_pick_dirty) && !s_pick_made);
        mg_face_start();
        CHECK(atomic_load(&s_enabled) && s_pick == FACE_PICK_AVATAR);
        CHECK(mg_face_console("face.pick=pixel"));
        CHECK(s_pick == FACE_PICK_PIXEL && atomic_load(&s_pick_dirty) && !s_show_lock->held);
    } else if (!strcmp(argv[1], "unwind")) {
        /* mg_face_start failing on its second lock frees its first (nothing uses either yet) and keeps a show lock a
         * Pick made; a later start makes its own again and starts. */
        mg_face_pick(false);
        SemaphoreHandle_t lock = s_show_lock;
        CHECK(lock && s_made == 1);
        s_create_calls = 0;
        s_fail_create_at = 2;   /* s_req_lock */
        mg_face_start();
        CHECK(!atomic_load(&s_enabled) && !s_req.done && !s_req_lock && s_show_lock == lock);
        CHECK(s_made == 2 && s_deleted == 1);
        s_fail_create_at = 0;
        mg_face_start();
        CHECK(atomic_load(&s_enabled) && s_req.done && s_req_lock && s_show_lock == lock && s_made == 4);
        mg_face_pick(true);
        CHECK(!lock->held);
    } else {
        return 2;
    }
    printf("lock %s ok\n", argv[1]);
    return 0;
}
"""


class FaceShowLockTest(unittest.TestCase):
    def run_case(self, case: str, matte: bool = True) -> str:
        src = (MAIN / "mg_face.c").read_text()
        sigs = ("static SemaphoreHandle_t show_lock(", "static SemaphoreHandle_t show_take(", "static void show_give(",
                "static void face_plain_apply(", "static void face_hand_over(", "static void face_apply(",
                "static bool face_pick_set(", "void mg_face_pick(", "void mg_face_start(", "void mg_face_size_set(",
                "bool mg_face_console(")
        sigs = ("static void face_plain_drop(",) + sigs
        if matte:   # face_hand_over's own, with the option
            sigs = ("static void face_redraw(",) + sigs
        face = "static SemaphoreHandle_t s_show_lock;\n" + "\n".join(function(src, sig) for sig in sigs)
        with tempfile.TemporaryDirectory(prefix="face-") as d:
            h = Path(d) / "h.c"
            h.write_text(LOCK_HARNESS.replace("@FACE@", face))
            out = compile_and_run(self, [h, MAIN / "mg_face_core.c", MAIN / "mg_face_render_retry.c", FAKES / "cJSON.c"],
                                  [case], extra=["-pthread"] + (["-DCONFIG_MUSE_AVATAR_WHITE_MATTE=1"] if matte else []),
                                  includes=[MUSE])
        self.assertIn(f"lock {case} ok", out)
        return out

    def test_a_pick_waits_at_the_lock_for_a_hand_off_under_way(self) -> None:
        for matte in (False, True):   # without and with CONFIG_MUSE_AVATAR_WHITE_MATTE
            with self.subTest(matte=matte):
                self.run_case("race", matte)

    def test_a_hand_off_without_a_picture_keeps_both_while_a_record_is_stored(self) -> None:
        for matte in (False, True):   # without and with CONFIG_MUSE_AVATAR_WHITE_MATTE
            with self.subTest(matte=matte):
                self.run_case("keep", matte)

    def test_a_pick_before_start_and_a_failed_start_own_their_locks(self) -> None:
        for case in ("early", "unwind"):
            with self.subTest(case=case):
                self.run_case(case)

    def test_the_consoles_pick_answers_refused_or_ok_as_it_went(self) -> None:
        out = self.run_case("console")
        refused, ok = "@face.pick=pixel refused: no memory for its lock\n", "@face.pick=pixel ok\n"
        self.assertIn(refused, out)
        self.assertIn(ok, out)   # the answer it always gave, byte for byte
        self.assertLess(out.index(refused), out.index(ok))


class FaceWiringTest(unittest.TestCase):
    src = (MAIN / "mg_face.c").read_text()

    def test_erased_with_the_pairing(self) -> None:
        store = (MAIN / "config_store.c").read_text()
        self.assertIn("config_erase_face()", function(store, "bool config_clear_pairing("))
        # A setup reset is the durable owner reset, which unpairs (config_clear_pairing, above) first.
        self.assertIn("begin_owner_reset(OWNER_RESET_FORGET_WIFI)", function(store, "bool config_clear_setup("))
        self.assertIn("config_clear_pairing()", function(store, "static bool finish_owner_reset("))
        self.assertIn("config_clear_pairing()", function(store, "bool config_unpair("))
        erase = function(store, "bool config_erase_face(")
        for key in ('"rec"', '"pick"', '"name"', '"size"'):   # every key mg_face.c keeps
            self.assertIn(key, erase)
        self.assertIn("nvs_commit", erase)
        app = (MAIN / "app.c").read_text()
        # passcode_forget(): Reset pairing, Forget, every Link setup, a setup reset.
        self.assertIn("mg_face_forget(why);", function(app, "static bool passcode_forget("))
        forget = function(self.src, "bool mg_face_forget(")
        self.assertIn("config_erase_face();", forget)
        # The screen lets go too, and the name and pick go with the picture.
        picture = function(self.src, "uint16_t *mg_face_pixel_picture(")
        self.assertIn("face_fit(pw, ph, FACE_PIXEL_EDGE_MAX, w, h);", picture)   # a panel over pixel.image's bound
        self.assertIn("face_shrink(px, pw, ph, *w, *h);", picture)
        drop = function(self.src, "static void face_forget_now(")
        self.assertIn("muse_ui_face_bg_set(NULL)", drop)
        self.assertIn("s_name[0] = '\\0'", drop)


    def test_never_logs_bytes_or_names(self) -> None:
        # Every log line's arguments: sizes, counts, statuses, tags; never the
        # picture, a body, an ETag or the Muse's name.
        for m in re.finditer(r"ESP_LOG[EWID]\(TAG,(.*?)\);\n", self.src, re.S):
            args = m.group(1)
            for banned in ("s_name", ", name)", "jpeg,", "blob", "buf,", "piece", "body,", "head.etag)",
                           "etag)", "hdr.etag)", "s_rec.etag)"):
                if banned.endswith(")") and "face_etag_tag(" + banned[:-1] in args:
                    continue
                self.assertNotIn(banned, args.replace("face_etag_tag(etag)", "").replace(
                    "face_etag_tag(head.etag)", "").replace("face_etag_tag(hdr.etag)", ""), m.group(0))
        self.assertNotIn("%s\", s_name", self.src)
        core = (MAIN / "mg_face_core.c").read_text()
        self.assertNotIn("printf(", core.replace("snprintf(", ""))
        self.assertNotIn("ESP_LOG", core)
        # the console line says whether the name is known, never what it is
        console = function(self.src, "bool mg_face_console(")
        self.assertIn('named ? "known" : "default"', console)


if __name__ == "__main__":
    unittest.main()
