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

"""A voice call's registration on its own connection (muse_call_register.c) under ASan/UBSan: the control stream's
framing and bounds, what each message is, the registration's states, Link taking the node back (its retries) and
where a command's answer goes."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_cjson import cjson_dir, require_cjson  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]


class MuseCallRegister(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.binary = Path(cls.tmp.name) / 'call_register'
        json = require_cjson(cjson_dir())
        muse = ROOT / 'components/muse'
        flags = [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-g', '-O1', '-Wall', '-Wextra', '-Werror',
                 *sanitizer_flags(), '-I', str(json), '-I', str(muse)]
        json_object = Path(cls.tmp.name) / 'cjson.o'
        result = subprocess.run([*flags, '-Wno-deprecated-declarations', '-c', str(json / 'cJSON.c'),
                                 '-o', str(json_object)], capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)
        result = subprocess.run([*flags, str(ROOT / 'tests/muse_call_register_harness.c'),
                                 str(muse / 'muse_call_register.c'), str(json_object), '-lm', '-o', str(cls.binary)],
                                capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_mode(self, mode):
        result = subprocess.run([str(self.binary), str(mode)], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stdout.strip(), 'ok')

    def test_framing_is_little_endian_lengths_byte_at_a_time_or_whole(self):
        self.run_mode(0)

    def test_messages_are_bounded_and_a_large_feed_never_grows_the_buffer_past_one(self):
        self.run_mode(1)

    def test_what_each_control_message_is(self):
        self.run_mode(2)

    def test_the_call_waits_a_bounded_time_and_a_late_answer_after_it_let_go_changes_nothing(self):
        self.run_mode(3)

    def test_link_takes_the_node_back_at_once_asked_again_a_bounded_number_of_times(self):
        self.run_mode(4)

    def test_an_answer_goes_once_on_the_calls_stream_else_through_links_session(self):
        self.run_mode(5)

    def test_a_handler_that_asks_for_no_more_stops_the_feed_until_the_reset(self):
        self.run_mode(6)


if __name__ == '__main__':
    unittest.main()
