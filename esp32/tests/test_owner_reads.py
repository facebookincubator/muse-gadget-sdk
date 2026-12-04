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
"""Only the owner's phone reads the owner's content on a release build (protocols/mgcommands.h, Token proof).

The gates that have no host harness: the release build's proof switch for get_settings, the Nordic UART log
mirror and the owner words. mg_proto_harness's test_owner_reads (test_mg_ble) runs the get_unix_time and
get_settings gates (its rows checked against the mg-session-v1 vector here); test_factory_test_access runs the
factory press's. Test, bench and automation builds are unchanged; identity and status reads stay open.
"""

import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MG = ROOT / "components" / "muse_gadget_ble"
VECTORS = ROOT.parent / "protocols" / "test-vectors" / "mg-session-v1.json"
RELEASE = "#if !CONFIG_MUSE_GADGET_AUTOMATION && !CONFIG_MUSE_GADGET_TEST_BUILD"


def body(src: str, head: str) -> str:
    i = src.index(head)
    return src[i:src.index("\n}\n", i)]


class EveryOwnerContentRead(unittest.TestCase):
    def test_get_settings_client_fields(self) -> None:
        ble = (MG / "mg_ble.c").read_text()
        self.assertIn("    cfg.proof_inputs = true;", ble)   # the release build's switch

    def test_the_log_mirror(self) -> None:
        ble = (MG / "mg_ble.c").read_text()
        self.assertIn("s_nus_owner = !NUS_MIRROR_RELEASE || !s_set_up || mg_proto_proof_matched(&s_proto);", ble)
        self.assertIn("return s_nus_sub && s_nus_ring && (s_nus_owner || (reply && reply == xTaskGetCurrentTaskHandle()));",
                      body(ble, "static bool nus_gate("))
        # A line that waited for the log tee is checked again with the ring held: the link that wanted it may be
        # gone, and a new, unproven central connected.
        self.assertIn("if (gen != s_nus_gen || !nus_gate()) {", body(ble, "static void nus_line("))
        # Identity and status stay open: only status, version, guard? and ota? reply to an unproven central, from the
        # handler's own task; a new link starts with an empty ring.
        acc = body(ble, "static int nus_access(")
        self.assertIn('bool open_read = !strcmp(line, "status") || !strcmp(line, "version") || !strcmp(line, "guard?") ||\n'
                      '                         !strcmp(line, "ota?");', acc)
        self.assertIn("s_nus_reply_task = NULL;", acc)
        self.assertIn("nus_ring_reset();   /* nothing queued for an earlier link goes to this one */", ble)
        self.assertIn("s_nus_owner = !NUS_MIRROR_RELEASE || !s_set_up;   /* a new link waits", ble)
        self.assertIn("#if CONFIG_MUSE_GADGET_AUTOMATION || CONFIG_MUSE_GADGET_TEST_BUILD\n#define NUS_MIRROR_RELEASE false",
                      ble)

    def test_the_owner_words(self) -> None:
        unlock = (MG / "mg_unlock.c").read_text()
        self.assertIn('return !strcmp(line, "!IN voice?") || !strcmp(line, "!IN img?");', unlock)
        self.assertIn("return !mg_unlock_owner_word(line) || !release || !set_up || proven;", unlock)
        ble = (MG / "mg_ble.c").read_text()
        cmd = body(ble, "static void nus_command(char *line)\n{")
        self.assertIn("bool owner = mg_unlock_owner_ok_in(line, mg_proto_proof_matched(&s_proto), s_set_up, true);", cmd)
        self.assertLess(cmd.index(RELEASE), cmd.index("mg_unlock_owner_ok_in("))

    def test_the_settings_vector_is_the_harness(self) -> None:
        ex = [e for e in json.loads(VECTORS.read_text())["settings"]["exchanges"]
              if e["name"] == "the owner's content without the proof, release build"][0]
        h = (ROOT / "tests" / "mg_proto_harness.c").read_text()
        fn = body(h, "static void test_owner_reads(void)")
        for st in ex["steps"]:
            if "write" in st:
                self.assertIn(f'"{st["write"]}"', fn, st.get("note"))
                for n in st["notify"]:
                    self.assertIn(f'"{n}"', fn, st.get("note"))


if __name__ == "__main__":
    unittest.main()
