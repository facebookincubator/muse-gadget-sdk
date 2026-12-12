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

"""A call's own video counts at its end (components/muse/muse_call_video_met.h, as muse_call.c's phase changes drive
it): a call that never gets its video, after one that did, reports none."""

import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

MUSE = Path(__file__).resolve().parents[1] / "components/muse"

DRIVER = r"""
#include <stdio.h>
#include "muse_call_video_met.h"

static muse_call_video_met_t vm;
static uint32_t panel[4];
static int none = 1;

static void to(int now_none)
{
    uint32_t d[4];
    if (muse_call_video_met_edge(&vm, none, now_none, panel, d)) {
        printf("video %u %u %u %u\n", (unsigned)d[0], (unsigned)d[1], (unsigned)d[2], (unsigned)d[3]);
    } else if (now_none && !none) {
        printf("no video\n");
    }
    none = now_none;
}

int main(void)
{
    /* a video call: asked, connecting, live, 300 frames (2 met), 40 window groups, then its end */
    to(0); to(0); to(0);
    panel[0] += 300, panel[1] += 2, panel[2] += 40;
    to(1);
    /* an unanswered call: asked, no answer, its end */
    to(0);
    to(1);
    return 0;
}
"""


class CallVideoCounts(unittest.TestCase):
    def test_an_unanswered_call_after_a_video_call_reports_no_video(self) -> None:
        with tempfile.TemporaryDirectory() as d:
            src, exe = Path(d) / "driver.c", Path(d) / "driver"
            src.write_text(DRIVER)
            cc = shlex.split(os.environ.get("CC", "cc"))
            subprocess.run(cc + ["-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(MUSE), str(src), "-o", str(exe)],
                           check=True)
            out = subprocess.run([str(exe)], capture_output=True, text=True, check=True).stdout.splitlines()
        self.assertEqual(out, ["video 300 2 40 0", "no video"])


if __name__ == "__main__":
    unittest.main()
