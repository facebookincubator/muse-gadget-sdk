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

"""musegadgets BLE audio playback (mg_command_stream_audio) on the host: the
resampler at every supported rate, the playback ring's flow control,
prebuffer, underruns, drain and drop, SBC, PCM, LC3 and Opus streams decoded
end to end, live streams fed within their credit at every frame length, the
stream's clock, and the decoder's resync at a flush
(components/muse_gadget_ble/mg_play.c, mg_resample.c)."""

from __future__ import annotations

import re
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_mg_ble import MG, PROTOCOLS, ROOT, codec_build, compile_and_run  # noqa: E402


class MgPlayTest(unittest.TestCase):
    def test_playback_core(self) -> None:
        for lc3, opus in ((False, False), (True, False), (True, True)):
            with self.subTest(lc3=lc3, opus=opus):
                srcs, defs, incs = codec_build(lc3, opus=opus)
                out = compile_and_run(
                    self, [ROOT / "tests/mg_play_harness.c", MG / "mg_play.c", MG / "mg_resample.c",
                           *([MG / "mg_opus.c"] if opus else [])], defs,
                    [MG, PROTOCOLS, *incs], vendor=srcs)
                self.assertIn("PASS mg_play", out)
                self.assertIn("resample reset: the tables kept, output as a fresh one's; none after a failed open", out)
                self.assertIn("flush: the resampler's tables kept, decoding as a fresh decoder", out)
                if lc3:
                    self.assertIn("live start within its credit: depth 70 ms, output 30 ms, start 70 ms: playing at 40 ms held",
                                  out)
                # A live stream at every frame length the build plays (SBC 8 ms, LC3 10 ms, Opus 2.5 to 20 ms
                # packets named by size alone), depths 70 to 100 ms, the start raised to 50 and 70 ms, 0 to 15 ms
                # in flight: each starts within its credit and plays every frame with no underrun. Short Opus
                # packets once stalled at 27.5 ms held with no credit, and 20 ms ones (or LC3's 10 ms) under a
                # raised start at 40 ms held.
                streams = 36 * (1 + int(lc3) + 5 * int(opus))
                self.assertRegex(out, r"live feed: %d streams, 0 failed; every one playing by \d+ ms, every frame "
                                      r"played, 0 underruns, never past the depth%s" %
                                 (streams, re.escape(" (a 20+10 ms mix: by 5 ms at most)\n") if opus else "\n"))
                # A frame the credit can't admit never holds a live start: the credit takes the larger of a named
                # bitrate and the frames' own rate, and with none named what's held plays after 100 ms without data.
                self.assertIn("live SBC 16 B then 80 B frames, 80 kb/s named: credit 310 B for the 80 B frame; ", out)
                self.assertRegex(out, r"live SBC 16 B then 80 B frames, no bitrate named: credit \d+ B for the 80 B "
                                      r"frame, held 24 ms playing after 100 ms without data; \d+ B once what's held played")
                # With its ring empty a live SBC stream with no bitrate named admits its largest frame: after
                # 16 B frames a 200 B and a 256 B one (the largest mono frame) still go through.
                self.assertIn("live SBC 16 B frames then 200 B and 256 B ones, no bitrate named: credit 256 B with the "
                              "ring empty; 200 B frame played, 256 B frame taken", out)
                # And keeps up with them: after a minute of 16 B frames, 200 B ones fed live all play with no
                # underrun (at the whole stream's rate one fitted per 10 ms update, 8 ms of audio).
                self.assertIn("live SBC, no bitrate named, 60 s of 16 B frames then 200 B ones: 7750 of 7750 played, "
                              "0 underruns before the change, 0 after", out)
                # The clock follows the audio taken: an underrun 1.2 s into a reply is past its first second.
                self.assertIn("clock SBC 8 ms: 1200 ms played, underrun at 1200 ms on the clock (0 early), next start 30 ms",
                              out)
                if opus:
                    self.assertIn("Opus: 50 packets decoded", out)
                    self.assertIn("clock Opus 20 ms: 1200 ms played, underrun at 1200 ms on the clock (0 early), "
                                  "next start 30 ms", out)
                    self.assertRegex(out, r"Opus concealment: 160 \+ 160 \+ 160 samples \(level [\d.]+\), "
                                          r"320 at the next packet")
                    self.assertIn("Opus padded packets: 50 of 50 written: yes, decoded as the plain ones: yes; "
                                  "multi-frame and overlong padding refused: yes", out)
                    self.assertIn("Opus with a SILK packet: written 1 0 1, 40 bytes dropped, 120 received", out)
                    self.assertIn("live Opus 20 + 10 ms packets of 40 B, 75 ms depth, start 50 ms: credit 40 B with 15 ms "
                                  "left, playing at 50 ms held", out)

    def test_flush_resyncs_the_decoder(self) -> None:
        # A flush (a gadget once garbled its reply after a barge-in without this) drops
        # any partial frame and resets the decoder, and decoding stops exactly at the flush point. A reply is
        # flushed mid-way (frames decoded, a gap concealed, half-written frames on both sides of the flush,
        # the player's pop in flight); the next reply decodes bit-identical to a fresh decoder's, and a decoder
        # left with the old state is caught. On SBC, PCM and LC3 at 16 and 24 kHz, with liblc3 and with the
        # fixed-point lc3fx the C6 and the ESP-Mosaico build.
        for lc3, fixed, opus in ((False, False, False), (True, False, False), (True, True, False), (True, False, True)):
            with self.subTest(lc3=lc3, fixed=fixed, opus=opus):
                srcs, defs, incs = codec_build(lc3, fixed, opus=opus)
                out = compile_and_run(
                    self, [ROOT / "tests/mg_play_harness.c", MG / "mg_play.c", MG / "mg_resample.c",
                           *([MG / "mg_opus.c"] if opus else [])], defs,
                    [MG, PROTOCOLS, *incs], vendor=srcs, args=["resync"])
                self.assertIn("PASS mg_play resync", out)
                names = (["SBC 16 kHz", "PCM 8 kHz"] + (["LC3 16 kHz", "LC3 24 kHz"] if lc3 else [])
                         + (["Opus 16 kHz"] if opus else []))
                for name in names:
                    self.assertRegex(out, r"flush resync %s: next reply bit-identical to a fresh decoder's "
                                          r"\(\d+ samples\); without the reset it differs" % name)
                self.assertEqual(out.count("flush resync "), len(names))
                self.assertIn("flush past the queue: 2 flushes", out)
                self.assertIn("flush past the queue (live depth 100 ms): 2 flushes", out)


if __name__ == "__main__":
    unittest.main()
