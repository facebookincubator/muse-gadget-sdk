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
"""Muse's phone setup service takes Wi-Fi and account writes only while the
gadget isn't set up, or in the window the user opens:
components/muse/muse_ble_gate.c on the host, and its wiring."""

from __future__ import annotations

import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components" / "muse"

DRIVER = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "muse_ble_gate.h"
int main(int argc, char **argv)
{
    if (argc == 5 && !strcmp(argv[1], "link")) {   /* link encrypted authenticated secure_connections */
        printf("%d\n", muse_ble_gate_link_ok(atoi(argv[2]), atoi(argv[3]), atoi(argv[4])));
        return 0;
    }
    if (argc == 5 && !strcmp(argv[1], "stale")) {   /* stale from conn_gen ended_gen */
        printf("%d\n", muse_ble_gate_secrets_stale(strtoul(argv[2], NULL, 10), strtoul(argv[3], NULL, 10),
                                                   strtoul(argv[4], NULL, 10)));
        return 0;
    }
    if (argc != 6) return 2;   /* cmd set_up token_parts now_us window_until_us */
    printf("%d\n", muse_ble_gate_allows(argv[1], atoi(argv[2]), atoi(argv[3]), atoll(argv[4]), atoll(argv[5])));
    return 0;
}
"""

WIN = 10 * 60 * 1000 * 1000
PROVISIONING = ["wifi.ssid", "wifi.pass", "wifi.connect", "wifi.forget", "hatch.host", "hatch.vm", "hatch.token",
                "hatch.token+"]


class MuseBleGate(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        (d / "driver.c").write_text(DRIVER)
        cls.exe = d / "gate"
        cc = shlex.split(os.environ.get("CC", "cc"))
        subprocess.run(cc + ["-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(MUSE), str(d / "driver.c"),
                             str(MUSE / "muse_ble_gate.c"), "-o", str(cls.exe)], check=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmp.cleanup()

    def allows(self, cmd: str, set_up: bool, now: int, until: int, parts: bool = True) -> bool:
        out = subprocess.run([str(self.exe), cmd, str(int(set_up)), str(int(parts)), str(now), str(until)],
                             capture_output=True, text=True, check=True).stdout.strip()
        return out == "1"

    def test_only_the_bench_overlay_is_a_test_build(self) -> None:
        bench = (ROOT / "devices" / "sdkconfig.muse-bench").read_text()
        self.assertIn("\nCONFIG_MUSE_GADGET_TEST_BUILD=y\n", bench)
        kconfig = (ROOT / "main" / "Kconfig.projbuild").read_text()
        block = kconfig[kconfig.index("config MUSE_GADGET_TEST_BUILD"):]
        self.assertIn("default n", block[:block.index("help")])
        for overlay in (ROOT / "devices").glob("sdkconfig.muse*"):
            if overlay.name != "sdkconfig.muse-bench":
                self.assertNotIn("CONFIG_MUSE_GADGET_TEST_BUILD=y", overlay.read_text(), overlay.name)

    def test_the_wired_console_skips_the_window(self) -> None:
        # A wired console's line runs with no window, set up or not, bench and release alike (the console is fully
        # open: an automated run never waits on a person). The window gate holds for every wireless line. The entry
        # point names the origin. Guard: only MUSE_LINE_WIRED skips the window (fail closed), and the over-the-air
        # paths (the GATT write's task, ESP-Iris's RPC line) say wireless.
        ble = (MUSE / "muse_ble.c").read_text()
        run = ble[ble.index("static void run_command(char *cmd, muse_line_origin_t origin)"):]
        run = run[:run.index("\n}\n")]
        self.assertIn("bool wireless = origin != MUSE_LINE_WIRED;", run)
        self.assertEqual(ble.count("run_line(w.cmd, MUSE_LINE_WIRELESS, w.from, w.lost);"), 1)
        iris = (ROOT / "components_mosaico/muse_mosaico_iris/muse_mosaico_iris.c").read_text()
        self.assertIn("muse_ble_command(line, MUSE_LINE_WIRELESS);", iris)
        self.assertNotIn("MUSE_LINE_WIRED", iris)

    def test_writes_need_a_secure_connections_bond_made_with_the_code(self) -> None:
        def ok(enc: int, auth: int, sc: int) -> bool:
            return subprocess.run([str(self.exe), "link", str(enc), str(auth), str(sc)], capture_output=True,
                                  text=True, check=True).stdout.strip() == "1"
        self.assertTrue(ok(1, 1, 1))
        for row in ((1, 1, 0), (1, 0, 1), (0, 1, 1), (0, 0, 0), (1, 0, 0)):
            self.assertFalse(ok(*row), row)   # a legacy pairing's keys, no passkey, no encryption
        ble = (MUSE / "muse_ble.c").read_text()
        write = ble[ble.index("if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {"):]
        self.assertTrue(write.startswith("if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {\n        if (!link_ok(conn)) {"))
        self.assertLess(write.index("return write_refused(BLE_ATT_ERR_INSUFFICIENT_AUTHEN);"), write.index("queue_write(conn, cmd)"))
        link = ble[ble.index("static bool link_ok(uint16_t conn)"):]
        link = link[:link.index("\n}\n")]
        self.assertIn("muse_ble_gate_link_ok(d.sec_state.encrypted, d.sec_state.authenticated, "
                      "bond_is_sc(&d.peer_id_addr))", link)
        bond = ble[ble.index("static bool bond_is_sc(const ble_addr_t *peer)"):]
        bond = bond[:bond.index("\n}\n")]
        self.assertIn("ble_store_read_peer_sec(&key, &v) == 0 && v.sc", bond)
        # The pairing itself asks for Secure Connections with MITM; the store record checks what was made.
        self.assertIn("ble_hs_cfg.sm_sc = 1;", ble)
        self.assertIn("ble_hs_cfg.sm_mitm = 1;", ble)

    def test_rejected_when_set_up(self) -> None:
        for cmd in PROVISIONING:
            self.assertFalse(self.allows(cmd, True, 5_000_000, 0), cmd)

    def test_accepted_when_not_set_up(self) -> None:
        for cmd in PROVISIONING:
            self.assertTrue(self.allows(cmd, False, 5_000_000, 0), cmd)

    def test_accepted_in_the_users_window_and_not_after(self) -> None:
        opened = 100_000_000
        for cmd in PROVISIONING:
            self.assertTrue(self.allows(cmd, True, opened + 1, opened + WIN), cmd)
            self.assertTrue(self.allows(cmd, True, opened + WIN - 1, opened + WIN), cmd)
            self.assertFalse(self.allows(cmd, True, opened + WIN, opened + WIN), cmd)

    def test_an_orphan_token_part_is_refused(self) -> None:
        # A hatch.token+ whose earlier parts were dropped or lost would append a fragment to the stored token (on an
        # unset gadget, making it read as set up; in the window, leaving a cut-off token in place of a good one).
        # Only a continuation of a token kept in RAM is taken.
        self.assertFalse(self.allows("hatch.token+", False, 5_000_000, 0, parts=False))
        self.assertTrue(self.allows("hatch.token+", False, 5_000_000, 0, parts=True))
        self.assertTrue(self.allows("hatch.token", False, 5_000_000, 0, parts=False))   # a new token starts over
        # Set up, a continuation needs the window like any account write, and an orphan is refused in it too.
        self.assertFalse(self.allows("hatch.token+", True, 5_000_000, 0, parts=True))
        self.assertTrue(self.allows("hatch.token+", True, 5_000_000, 6_000_000, parts=True))
        self.assertFalse(self.allows("hatch.token+", True, 5_000_000, 6_000_000, parts=False))
        self.assertTrue(self.allows("hatch.token", True, 5_000_000, 6_000_000, parts=False))

    def test_secrets_go_with_any_link_but_the_live_one(self) -> None:
        # Pending Wi-Fi credentials and token parts belong to the connection they came on. When link 1 ends and
        # link 2 comes and goes before the write task looks, link 1's must still go, not only the last link's.
        def stale(frm: int, conn: int, ended: int) -> bool:
            out = subprocess.run([str(self.exe), "stale", str(frm), str(conn), str(ended)],
                                 capture_output=True, text=True, check=True).stdout.strip()
            return out == "1"
        self.assertTrue(stale(1, 2, 2))    # two links ended back to back
        self.assertTrue(stale(1, 2, 1))    # a newer link is up
        self.assertTrue(stale(2, 2, 2))    # its own link ended
        self.assertFalse(stale(2, 2, 1))   # its link is still up
        self.assertFalse(stale(0, 2, 2))   # not a phone's (the wired console)

    def test_other_commands_are_not_gated(self) -> None:
        for cmd in ("volume", "speaker", "mic_gain", "brightness", "sleep", "hatch.test", "test.loopback"):
            self.assertTrue(self.allows(cmd, True, 5_000_000, 0), cmd)

    def test_wiring(self) -> None:
        ble = (MUSE / "muse_ble.c").read_text()
        self.assertIn("    if (wireless && !muse_ble_gate_allows(cmd, was_set_up, part, esp_timer_get_time(), "
                      "s_window_until_us)) {", ble)
        self.assertIn("return muse_link_set_up_or_unreadable() || muse_settings_token_set_or_unreadable();", ble)
        # The writes also need a passkey-authenticated bond (the code on the screen).
        self.assertIn(".flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN,", ble)


if __name__ == "__main__":
    unittest.main()
