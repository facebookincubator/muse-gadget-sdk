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

"""The VIEWE SmartRing-Plus: the battery arithmetic VIEWE's BSP used,
compiled and checked on the host."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'


class SmartRingPlusPower(unittest.TestCase):
    def test_battery_arithmetic(self):
        cc = shlex.split(os.environ.get('CC', 'cc'))
        if not cc or not shutil.which(cc[0]):
            self.skipTest('C compiler unavailable')
        code = r"""
#include <assert.h>
#include "viewe_smartring_power.h"
int main(void) {
    assert(smartring_ocv_pct(3000) == 0 && smartring_ocv_pct(3300) == 0);
    assert(smartring_ocv_pct(3700) == 40 && smartring_ocv_pct(3725) == 44);
    assert(smartring_ocv_pct(4200) == 100 && smartring_ocv_pct(4400) == 100);
    for (int mv = 3300, last = 0; mv <= 4200; mv += 5) {
        int p = smartring_ocv_pct(mv);
        assert(p >= last && p <= 100);
        last = p;
    }
    smartring_v1_t s = {0};
    int mv = 0, pct = -2;
    bool chg = true;
    assert(!smartring_v1_update(&s, 1000, &mv, &pct, &chg) && pct == -2);
    assert(smartring_v1_update(&s, 3700, &mv, &pct, &chg) && mv == 3700 && pct == 40 && !chg);
    /* USB in: the rail jumps; charging after two readings, the cell 300 mV under the rail. */
    assert(smartring_v1_update(&s, 4400, &mv, &pct, &chg) && !chg && mv == 4100 && pct == 93);
    assert(smartring_v1_update(&s, 4400, &mv, &pct, &chg) && chg && mv == 4100 && pct == 93);
    /* Hysteresis: 4.15 V is still charging; two readings under it end it. */
    assert(smartring_v1_update(&s, 4150, &mv, &pct, &chg) && chg && mv == 3850);
    assert(smartring_v1_update(&s, 4149, &mv, &pct, &chg) && chg);
    /* An invalid reading between the two leaves the count where it was. */
    assert(!smartring_v1_update(&s, 0, &mv, &pct, &chg));
    assert(smartring_v1_update(&s, 4100, &mv, &pct, &chg) && !chg && mv == 4100 && pct == 93);
    /* Entering needs more than 4.25 V, twice in a row; a single spike doesn't flip it. */
    assert(smartring_v1_update(&s, 4250, &mv, &pct, &chg) && !chg && mv == 4250);
    assert(smartring_v1_update(&s, 4250, &mv, &pct, &chg) && !chg);
    assert(smartring_v1_update(&s, 4251, &mv, &pct, &chg) && !chg && mv == 3951);
    assert(smartring_v1_update(&s, 4000, &mv, &pct, &chg) && !chg && mv == 4000 && pct == 82);
    assert(smartring_v1_update(&s, 4251, &mv, &pct, &chg) && !chg);
    assert(smartring_v1_update(&s, 4251, &mv, &pct, &chg) && chg);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            src, exe = Path(tmp) / 't.c', Path(tmp) / 't'
            src.write_text(code)
            subprocess.run(cc + ['-std=c11', '-Wall', '-Werror', '-I', str(MUSE / 'boards'), str(src), '-o', str(exe)],
                           check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    unittest.main()
