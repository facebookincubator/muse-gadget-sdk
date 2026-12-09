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

"""The vendored haptics core (components/muse_gadget_ble/haptics, its
code unchanged) against the vectors in protocols/test-vectors, with the
core's own test run on this copy as it stands, on its default paths
(ASan/UBSan, every scenario byte for byte)."""

import subprocess
import sys
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "components" / "muse_gadget_ble" / "haptics"
MGC = ROOT.parent / "protocols" / "mgcommands.h"


class VendoredCore(unittest.TestCase):
    def test_vectors(self):
        r = subprocess.run([sys.executable, str(CORE / "tests" / "test_mg_haptics.py")], capture_output=True, text=True,
                           timeout=600)
        self.assertEqual(r.returncode, 0, r.stdout[-3000:] + r.stderr[-3000:])
        self.assertIn("OK", r.stderr)


DUTY_ORDER = r"""
#include <stdio.h>
#include <string.h>
#include "mg_haptics.h"
static const mgh_caps_t caps = { .kind = 1, .min_on_ms = 20, .strength_steps = 1, .max_on_ms = 1000 };
static uint32_t run(int settle_first)
{
    static mgh_t h;
    mgh_init(&h, &caps);
    mgh_env_t e = { .enabled = 1 };
    mgh_status_t s[2];
    uint32_t next;
    /* 2 s on in the first 5 s bucket. */
    mgh_req_t a = { .id = 1, .repeat = 1, .count = 1, .steps = { 1000 } };
    mgh_play(&h, &a, MGH_SRC_CLIENT, &e, 1000, s);
    mgh_tick(&h, 2000, s, &next);
    mgh_play(&h, &a, MGH_SRC_CLIENT, &e, 2000, s);
    mgh_tick(&h, 3000, s, &next);
    /* 900 ms on from 9,000 (then 1 s off): the on step ends at 9,900, in the second bucket; nothing ticks it
     * until 10,100, in the third. */
    mgh_req_t b = { .id = 2, .repeat = 1, .count = 2, .steps = { 900, 1000 } };
    mgh_play(&h, &b, MGH_SRC_CLIENT, &e, 9000, s);
    mgh_tick(&h, 9000, s, &next);
    if (settle_first) mgh_tick(&h, 10100, s, &next);   /* the board settles first (haptic_settle) */
    /* A request the duty limit refuses, at 10,100: its check rolls the buckets to the third. */
    mgh_req_t c = { .id = 3, .repeat = 1, .count = 1, .steps = { 4800 } };
    mgh_play(&h, &c, MGH_SRC_CLIENT, &e, 10100, s);
    mgh_tick(&h, 10100, s, &next);   /* the late tick adds the 900 ms in the second bucket */
    return mgh_duty_used(&h, 10100, 60000u);
}
int main(void)
{
    printf("duty: a refusal at the boundary, unsettled %u ms, settled first %u ms\n", run(0), run(1));
    return 0;
}
"""


class DutyOrder(unittest.TestCase):
    """A step's end added after a newer roll keeps the duty history (the haptics core; it cleared
    it before). The board also settles (mgh_tick) at `now` before anything that rolls at `now`."""

    def test_settled_before_play_keeps_the_history(self):
        import os, shlex, tempfile
        cc = shlex.split(os.environ.get("CC", "cc"))
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "duty.c"
            src.write_text(DUTY_ORDER)
            exe = Path(tmp) / "duty"
            b = subprocess.run(cc + ["-std=gnu11", "-Wall", "-Werror", *sanitizer_flags(), "-I", str(CORE),
                                     f'-DMGH_MGCOMMANDS_H="{MGC}"', str(src), str(CORE / "mg_haptics.c"), "-o", str(exe)],
                               capture_output=True, text=True)
            self.assertEqual(b.returncode, 0, b.stderr)
            out = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60).stdout
        # The core keeps the history either way; the backend settles first all the same.
        self.assertIn("duty: a refusal at the boundary, unsettled 2900 ms, settled first 2900 ms", out)


if __name__ == "__main__":
    unittest.main()
