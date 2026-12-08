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

"""Home's Bluetooth icon on a BLE-audio build follows the gadget link: hidden before BLE has started, flashing
while it advertises or the app connects, solid once the app's session is ready (gadget_bt_top, compiled on the
host)."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
HOME = ROOT / "components/muse/muse_home.c"

HARNESS = r"""
#include <stdbool.h>
#include <stdio.h>
#include "mg_link.h"
%s
%s
int main(void)
{
    for (int started = 0; started < 2; started++) {
        for (int l = MG_LINK_NEVER; l <= MG_LINK_READY; l++) printf("%%d", (int)gadget_bt_top(started, (mg_link_t)l));
        printf("\n");
    }
    return 0;
}
"""


class HomeBluetoothIconTest(unittest.TestCase):
    def test_the_icon_follows_the_gadget_link(self):
        src = HOME.read_text()
        enum = re.search(r"^typedef enum \{ TOP_OFF[^}]*\} top_state_t;", src, re.M).group(0)
        start = src.index("static top_state_t gadget_bt_top(")
        body = src[start:src.index("\n}\n", start) + 3]
        with tempfile.TemporaryDirectory() as t:
            c, exe = Path(t, "icon.c"), Path(t, "icon")
            c.write_text(HARNESS % (enum, body))
            subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", "-I", str(ROOT / "components/muse_gadget_ble/include"),
                            "-o", str(exe), str(c)], check=True)
            before, after = subprocess.run([str(exe)], capture_output=True, text=True, check=True).stdout.split()
        off, flash, on = (str(v) for v in range(3))   # TOP_OFF, TOP_FLASH, TOP_ON
        self.assertEqual(before, off * 5)             # BLE not started: hidden, whatever the link says
        # never, disconnected, connecting, session (push-to-talk off): flashing; ready: solid
        self.assertEqual(after, flash * 4 + on)


if __name__ == "__main__":
    unittest.main()
