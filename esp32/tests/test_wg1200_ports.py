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

"""tools/muse/ports.py finds the WG1200 only when the ports on USB can be one
board: the S3's USB Serial/JTAG and the CH340 behind its onboard hub. Those USB
IDs are shared with other boards, so anything else needs the port."""

import importlib.util
import unittest
from pathlib import Path
from types import SimpleNamespace

SPEC = importlib.util.spec_from_file_location("muse_ports", Path(__file__).resolve().parents[1] / "tools/muse/ports.py")
ports_mod = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(ports_mod)


class Wg1200PortsTest(unittest.TestCase):
    def test_ports_wg1200_is_one_board_or_needs_its_port(self) -> None:
        def port(device, vid, pid, serial, location):
            return SimpleNamespace(device=device, vid=vid, pid=pid, serial_number=serial, location=location)

        # One WG1200: its onboard hub (1-1) carries the S3's USB Serial/JTAG and the CH340.
        usj = port("/dev/cu.usbmodem11301", 0x303A, 0x1001, "24:58:7C:E3:EF:C0", "1-1.3")
        ch340 = port("/dev/cu.usbserial-1110", 0x1A86, 0x7523, None, "1-1.1")
        # Another ESP32-S3 board on its own port.
        other_s3 = port("/dev/cu.usbmodem2101", 0x303A, 0x1001, "AA:BB:CC:DD:EE:FF", "2-1")

        self.assertEqual(ports_mod.find("wg1200", ports=[usj, ch340]), usj.device)
        self.assertEqual(ports_mod.find("wg1200", ports=[ch340]), ch340.device)
        self.assertEqual(ports_mod.find("wg1200", "24:58:7c:e3:ef:c0", ports=[usj, ch340, other_s3]), usj.device)
        self.assertEqual(ports_mod.find("wg1200", "/dev/cu.usbserial-1110", ports=[usj, ch340, other_s3]),
                         ch340.device)
        # Ports that can't be one board: never a guess.
        for ports in ([other_s3, ch340], [usj, ch340, other_s3],
                      [port(usj.device, 0x303A, 0x1001, usj.serial_number, None),
                       port(ch340.device, 0x1A86, 0x7523, None, None)],
                      [usj, port("/dev/cu.usbmodem11201", 0x303A, 0x1001, "11:22:33:44:55:66", "1-1.2")]):
            with self.subTest(ports=[p.device for p in ports]):
                with self.assertRaises(ports_mod.NotFound) as err:
                    ports_mod.find("wg1200", ports=ports)
                self.assertIn("Pass the wg1200's port", str(err.exception))

        # chat.py's command ports: one per WG1200 (its USB Serial/JTAG), and
        # no CH340 1a86:7523, which the WG1200 shares with boards that don't
        # take serial commands.
        self.assertEqual(ports_mod.command_ports(ports=[usj, ch340]), ["/dev/cu.usbmodem11301"])
        self.assertEqual(ports_mod.command_ports(ports=[ch340]), [])


if __name__ == "__main__":
    unittest.main()
