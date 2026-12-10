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

"""The bench guard (ptt.minrise, after five push-to-talk turns the gadget's
mic didn't hear were sent and came back as "Help."). What the held turn sends
(and doesn't) is test_mg_ble's mg_proto_harness test_minrise /
test_minrise_reply; the UI after a dropped turn is test_muse_ptt_ui's
test_bench_guard_held_turn_ui."""

import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_mg_ble import CORE, MG


class ATurnNotKeptSendsNothingMore(unittest.TestCase):
    def test_mute_drops_before_any_flush(self) -> None:
        # A turn not kept (mute) drops before any flush: the encoder's residue, a held turn, the guard's turn; a live
        # turn ends with its stop_mic and nothing after it.
        src = (CORE / "src/mg_voice.c").read_text()
        end = src[src.index("void mg_voice_end(bool keep)\n{"):]
        end = end[:end.index("\n}\n", end.index("static void end_live("))]   # with the live end it calls
        nk = end[end.index("    if (!keep) {"):]
        nk = nk[:nk.index("\n        return;\n    }\n")]
        self.assertLess(nk.index("(void)mg_encoder_flush(s_enc, s_out, sizeof(s_out));   /* the residue, discarded */"),
                        nk.index("mg_proto_turn_drop(p, false)"))
        self.assertIn("(void)mg_proto_held_turn_take(p, NULL, 0);", nk)
        self.assertIn("if (!unsent) {\n            mg_proto_live_end(p, true);", nk)
        self.assertNotIn("queue_out(", nk)
        self.assertLess(end.index("    if (!keep) {"), end.index("size_t out = mg_encoder_flush(s_enc, s_out, sizeof(s_out));"))
        self.assertLess(end.index("if (route == MG_ROUTE_QUEUE) {"), end.index("    if (!keep) {"))   # the clip queue: as before

if __name__ == "__main__":
    unittest.main()
