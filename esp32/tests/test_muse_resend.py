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

"""When a voice note that didn't reach Muse is sent again
(CONFIG_MUSE_RESEND_NOTES): muse_resend.c's rules on the host.
test_muse_ptt_ui.py runs muse_voice.c with them."""

import os
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'
ENV = {**os.environ,
       'ASAN_OPTIONS': 'detect_leaks=0:abort_on_error=1',
       'UBSAN_OPTIONS': 'halt_on_error=1:print_stacktrace=1'}

DRIVER = r'''
#include <stdio.h>
#include <stdlib.h>
#include "muse_resend.h"

int main(int argc, char **argv)
{
    const char *what = argv[1];
    if (what[0] == 'f') {          /* failure STATUS BODY_SENT */
        printf("%d\n", muse_resend_failure(atoi(argv[2]), atoi(argv[3])));
    } else if (what[0] == 'o') {   /* outcome REPORTED FED */
        printf("%d\n", muse_resend_outcome((muse_chat_fail_t)atoi(argv[2]), atoi(argv[3])));
    } else if (what[0] == 'd') {   /* delay TRIES */
        printf("%lld\n", (long long)muse_resend_delay_us(atoi(argv[2])));
    } else {                       /* room MAX_COUNT MAX_BYTES BYTES SIZE... */
        size_t sizes[16];
        int count = argc - 5;
        for (int i = 0; i < count; i++) sizes[i] = strtoul(argv[5 + i], NULL, 10);
        printf("%d\n", muse_resend_make_room(sizes, count, atoi(argv[2]), strtoul(argv[3], NULL, 10),
                                             strtoul(argv[4], NULL, 10)));
    }
    return 0;
}
'''

NONE, RETRY, REFUSED, UNKNOWN = range(4)


class ResendRules(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        driver = Path(cls.tmp.name) / 'driver.c'
        driver.write_text(DRIVER)
        cls.binary = Path(cls.tmp.name) / 'resend'
        result = subprocess.run(
            [*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
             '-O1', '-g', *sanitizer_flags(),
             '-I', str(MUSE), str(driver), str(MUSE / 'muse_resend.c'), '-o', str(cls.binary)],
            capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_rule(self, *args):
        ran = subprocess.run([str(self.binary), *map(str, args)], capture_output=True, text=True, env=ENV)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        return int(ran.stdout)

    def test_refusals_are_4xx_but_408_and_429_whenever_they_come(self):
        for status in (400, 401, 403, 404, 413, 422, 499):
            for body_sent in (0, 1):
                self.assertEqual(self.run_rule('failure', status, body_sent), REFUSED, status)
        for status in (408, 429, 500, 502, 503):
            self.assertEqual(self.run_rule('failure', status, 0), RETRY, status)

    def test_a_note_that_went_up_whole_is_never_sent_twice(self):
        # No ack, or a server error after the last chunk: Muse may have it.
        for status in (0, 200, 408, 429, 500, 503):
            self.assertEqual(self.run_rule('failure', status, 1), UNKNOWN, status)
        self.assertEqual(self.run_rule('failure', 0, 0), RETRY)

    def test_voice_task_outcome_keeps_the_report_or_assumes_the_worst(self):
        for reported in (RETRY, REFUSED, UNKNOWN):
            for fed in (0, 1):
                self.assertEqual(self.run_rule('outcome', reported, fed), reported)
        self.assertEqual(self.run_rule('outcome', NONE, 0), RETRY)
        self.assertEqual(self.run_rule('outcome', NONE, 1), UNKNOWN)

    def test_tries_wait_5_15_30_then_60_seconds(self):
        waits = [self.run_rule('delay', tries) // 1000000 for tries in range(0, 12)]
        self.assertEqual(waits, [5, 5, 15, 30] + [60] * 8)

    def test_room_drops_the_oldest_by_count_and_by_bytes(self):
        room = lambda max_count, max_bytes, new, *sizes: self.run_rule('room', max_count, max_bytes, new, *sizes)
        self.assertEqual(room(3, 1000, 100), 0)
        self.assertEqual(room(3, 1000, 100, 100, 100), 0)
        self.assertEqual(room(3, 1000, 100, 100, 100, 100), 1)        # by count
        self.assertEqual(room(3, 1000, 500, 400, 300), 1)             # by bytes
        self.assertEqual(room(3, 1000, 1000, 400, 300), 2)            # everything, then it fits alone
        self.assertEqual(room(3, 1000, 1001, 400), -1)                # too big even alone
        self.assertEqual(room(1, 1000, 10, 10), 1)
        self.assertEqual(room(0, 1000, 10), -1)


if __name__ == '__main__':
    unittest.main()
