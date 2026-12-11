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

"""The build check for Live call and subtitles: no wireless read prints reply or caption text."""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

# The sources that handle call state or subtitle text.
CALL_SOURCES = ["components/muse/muse_call.c", "components/muse/muse_call_at.c", "components/muse/muse_call_stats.c",
                "components/muse/muse_subs.c", "components/muse/muse_input.c", "components/muse/muse_video.c",
                "components/muse/muse_voice.c", "components/muse_gadget_ble/mg_lct.c",
                "components/muse_gadget_ble/mg_lct_fmt.c", "components/muse_gadget_ble/mg_ble.c"]


class OwnerReads(unittest.TestCase):
    def test_no_reply_or_caption_text_reaches_the_log(self) -> None:
        # The words themselves never go to a log line (captions only, never the log): no line in the call and
        # subtitle sources formats a word's bytes or the model's pool.
        for rel in CALL_SOURCES:
            src = (ROOT / rel).read_text()
            for m in re.finditer(r"ESP_LOG[IWED]\((.*?)\);", src, re.S):
                self.assertNotRegex(m.group(1), r"utf8|\.pool|%\.\*s", f"{rel}: {m.group(1)[:120]}")
        # No Control or GATT read returns call metadata or subtitle text: the subtitle command answers only its
        # capabilities (status), live_call answers nothing (the device's own requests are [live_call, start|end]).
        proto = (ROOT.parent / "xplat/mg_ble_core/src/mg_proto.c").read_text()
        sub = proto[proto.index("static void cmd_subtitle("):]
        sub = sub[:sub.index("\n}\n")]
        self.assertEqual(re.findall(r"send_subtitle_caps\(p\)", sub), ["send_subtitle_caps(p)"])
        self.assertNotRegex(sub, r"notify\(|send_reply\(")
        call = proto[proto.index("static void cmd_live_call("):]
        call = call[:call.index("\n}\n")]
        self.assertNotRegex(call, r"notify\(|send_reply\(")


if __name__ == "__main__":
    unittest.main()
