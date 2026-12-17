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
"""The vendored MP3 decoder's mixed-block tables (components/minimp3).

A mixed block's granule is long bands up to a subband boundary, then short
bands in triplets. L3_decode puts that boundary at 2 subbands (36 lines), or 4
(72 lines) at 8 kHz MPEG-2.5, and reorders the short part from there, so each
g_scf_mixed row's long part must end exactly there and the row must add up to
576. The 8 kHz row ended its long part at 48, and an 8 kHz mixed block's
reorder wrote lines 72 to 599 of a 576-line channel: 96 bytes into the next
channel or the scale factors after it.

The tables are checked as the header has them, and the decoder runs with a
check on each reorder's extent added (both write inside mp3dec_scratch_t, so a
sanitizer alone doesn't see it).
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "components" / "minimp3" / "include" / "minimp3.h"

# g_scf_*[sr_idx]: sr_idx is HDR_GET_MY_SAMPLE_RATE less one (but 0 stays 0).
RATES = ("11.025/12 kHz MPEG-2.5", "8 kHz MPEG-2.5", "22.05 kHz MPEG-2", "24 kHz MPEG-2", "16 kHz MPEG-2",
         "44.1 kHz MPEG-1", "48 kHz MPEG-1", "32 kHz MPEG-1")

REORDER = "            L3_reorder(s->grbuf[ch] + n_long_bands*18, s->syn[0], gr_info->sfbtab + gr_info->n_long_sfb);\n"

HARNESS = r"""
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
static int reorder_end;   /* the furthest line of its channel a reorder wrote, of 576 */
static void reorder_extent(int from, const uint8_t *sfb)
{
    int end = from;
    for (; *sfb; sfb += 3) end += 3*sfb[0];
    if (end > reorder_end) reorder_end = end;
}
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_SIMD
#include "minimp3_checked.h"

int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb");
    static uint8_t in[1 << 20];
    int n = f ? (int)fread(in, 1, sizeof(in), f) : -1, off = 0, frames = 0, samples = 0;
    if (f) fclose(f);
    FILE *out = argc > 2 ? fopen(argv[2], "wb") : NULL;
    mp3dec_t dec;
    mp3dec_init(&dec);
    while (off < n) {
        mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
        mp3dec_frame_info_t info;
        int got = mp3dec_decode_frame(&dec, in + off, n - off, pcm, &info);
        if (!info.frame_bytes) break;
        off += info.frame_bytes;
        if (got) {
            frames++;
            samples += got;
            if (out) fwrite(pcm, sizeof(pcm[0]), (size_t)got*info.channels, out);
        }
    }
    if (out) fclose(out);
    printf("frames=%d samples=%d reorder_end=%d\n", frames, samples, reorder_end);
    return 0;
}
"""


def bits(value, width):
    assert 0 <= value < (1 << width)
    return format(value, f"0{width}b")


def mixed_8khz(channels):
    """MPEG-2.5 Layer III frames at 8 kHz, 160 kb/s (1,440 bytes each), whose granules are mixed short blocks."""
    gr = "".join([
        bits(0, 12),     # part2_3_length
        bits(0, 9),      # big_values
        bits(210, 8),    # global_gain
        bits(0, 9),      # scalefac_compress
        bits(1, 1),      # window_switching_flag
        bits(2, 2),      # block_type: short
        bits(1, 1),      # mixed_block_flag
        bits(0, 10),     # table_select[0..1]
        bits(0, 9),      # subblock_gain[0..2]
        bits(0, 1),      # scalefac_scale
        bits(0, 1),      # count1table_select
    ])
    side = bits(0, 8) + bits(0, channels) + gr * channels   # main_data_begin, private bits, a granule per channel
    side += "0" * (-len(side) % 8)
    header = "ffe3e800" if channels == 2 else "ffe3e8c0"   # MPEG-2.5, Layer III, no CRC, 160 kb/s, 8 kHz
    frame = bytes.fromhex(header) + int(side, 2).to_bytes(len(side) // 8, "big")
    return (frame + bytes(1440 - len(frame))) * 2


def tables(text):
    found = {}
    for name in ("g_scf_long", "g_scf_short", "g_scf_mixed"):
        body = re.search(name + r"\[8\]\[\d+\] = \{(.*?)\};", text, re.S).group(1)
        rows = [[int(x) for x in row.split(",")] for row in re.findall(r"\{([^{}]*)\}", body)]
        found[name] = [row[:row.index(0)] for row in rows]
    return found


class MixedBlocks(unittest.TestCase):
    def test_each_mixed_row_ends_its_long_part_where_the_decoder_reorders_from(self):
        t = tables(HEADER.read_text())
        for i, rate in enumerate(RATES):
            with self.subTest(rate=rate):
                mixed, long_, short = t["g_scf_mixed"][i], t["g_scf_long"][i], t["g_scf_short"][i]
                n_long = 8 if i >= 5 else 6                   # L3_read_side_info: 8 long bands in MPEG-1, else 6
                lines = 72 if i == 1 else 36                  # L3_decode: n_long_bands*18
                self.assertEqual(mixed[:n_long], long_[:n_long])
                self.assertEqual(sum(mixed[:n_long]), lines)
                self.assertEqual(mixed[n_long:], short[9:])   # the short bands from the fourth, in triplets
                self.assertEqual(len(mixed), n_long + 30)     # n_long_sfb + n_short_sfb
                self.assertEqual(sum(mixed), 576)

    def test_an_8khz_mixed_block_frame_stays_in_its_channel(self):
        cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
        if not cc:
            self.skipTest("no C compiler")
        text = HEADER.read_text()
        self.assertEqual(text.count(REORDER), 1, "L3_decode's reorder call moved: update the check's anchor")
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            (tmp / "minimp3_checked.h").write_text(text.replace(
                REORDER, "            reorder_extent(n_long_bands*18, gr_info->sfbtab + gr_info->n_long_sfb);\n" + REORDER))
            (tmp / "t.c").write_text(HARNESS)
            exe = tmp / "t"
            built = subprocess.run([cc, "-std=c11", "-O1", "-g", "-Wall", "-Werror", *sanitizer_flags(
                "-fno-sanitize-recover=all"), "-I", str(tmp), str(tmp / "t.c"), "-o", str(exe), "-lm"],
                capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stderr)
            for channels in (1, 2):
                with self.subTest(channels=channels):
                    (tmp / "in.mp3").write_bytes(mixed_8khz(channels))
                    ran = subprocess.run([str(exe), str(tmp / "in.mp3")], capture_output=True, text=True, timeout=60)
                    self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
                    got = dict(kv.split("=") for kv in ran.stdout.split())
                    self.assertEqual(got["frames"], "2")
                    self.assertEqual(got["samples"], str(2*576))
                    self.assertLessEqual(int(got["reorder_end"]), 576, "a reorder wrote past its channel")


if __name__ == "__main__":
    unittest.main()
