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

"""The voice session's half of a call's registration on its own connection, under ASan/UBSan: the real stream table,
open_stream(), disconnect(), inbound stream dispatch, on_chat_ack() and the cr_* glue with
muse_session_call_register(), sliced from muse_chat_session.cpp, with muse_call_register.c and a platform that sets
the hooks (muse_call_register_set_platform), against a fake Noise session and a fake Muse."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_child import run_child  # noqa: E402
from host_cjson import cjson_dir, require_cjson  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
ENV = {**os.environ,
       'ASAN_OPTIONS': 'abort_on_error=1',
       'UBSAN_OPTIONS': 'halt_on_error=1:print_stacktrace=1'}


def between(source, start, end, keep_end=False):
    """The source from `start` up to (not including) `end`, which must both be there."""
    i = source.index(start)
    j = source.index(end, i + len(start))
    return source[i:j + (len(end) if keep_end else 0)]


def slices(source):
    head = ''.join(line + '\n' for line in source.splitlines()
                   if line.startswith(('#define SCRATCH ', '#define NDJSON_LINE_MAX ', '#define SUB_LINE_MAX ')))
    kinds = source.index('enum kind_t')
    head += source[kinds:source.index('\n', kinds) + 1]
    head += between(source, 'struct stream_t {', 'static stream_t s_streams[MAX_STREAMS];\n', keep_end=True)
    body = [
        between(source, 'static stream_t *find_stream(int64_t id)', 'static bool send_reset('),
        between(source, '/* Opens a request stream.', 'static bool send_body('),
        between(source, '/* ---- Connect / disconnect ---- */', 'static void forget_vm(void)'),
        between(source, 'static void on_chat_ack(stream_t *s)', '/* ---- Turn: speech ---- */'),
        between(source, '/* Splits NDJSON; calls fn for each complete line. */', 'static bool on_http_error('),
        between(source, "#if CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER\n/* ---- A call's hold", '/* ---- Task ---- */'),
        between(source, 'extern "C" bool muse_session_call_connect(void)', '\n}\n', keep_end=True),
        between(source, 'extern "C" bool muse_session_call_register(uint32_t gen)', '\n}\n', keep_end=True),
    ]
    return head, '\n'.join(body)


class CallRegisterSession(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        head, body = slices((ROOT / 'components/muse/muse_chat_session.cpp').read_text())
        (out / 'session_head.inc').write_text(head)
        (out / 'session.inc').write_text(body)
        json = require_cjson(cjson_dir())
        muse = ROOT / 'components/muse'
        san = sanitizer_flags()
        cc = [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-g', '-O1', *san, '-I', str(json), '-I', str(muse)]
        objects = []
        for src, extra in ((json / 'cJSON.c', ['-Wno-deprecated-declarations']), (muse / 'muse_call_register.c', [])):
            obj = out / (src.stem + '.o')
            result = subprocess.run([*cc, *extra, '-c', str(src), '-o', str(obj)], capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
            objects.append(str(obj))
        cls.binary = out / 'call_register_session'
        result = subprocess.run(
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', '-g', '-O1', '-Wall', '-Wextra', '-Werror',
             '-Wno-unused-function', *san, '-I', str(out), '-I', str(json), '-I', str(muse), '-I', str(ROOT / 'tests'),
             str(ROOT / 'tests/muse_call_register_session_harness.cpp'), *objects, '-o', str(cls.binary)],
            capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_mode(self, mode):
        result = run_child([str(self.binary), str(mode)], capture_output=True, text=True, timeout=120, env=ENV)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stdout.strip(), 'ok')

    def test_a_platform_that_sets_the_hooks_registers_each_call_and_hands_the_node_back(self):
        self.run_mode(0)

    def test_a_chat_turn_after_a_call_reads_its_reply_into_the_slots_own_buffer(self):
        self.run_mode(1)

    def test_a_late_acceptance_with_link_down_closes_the_stream_after_the_read(self):
        self.run_mode(2)

    def test_nothing_after_a_close_is_read_in_the_same_bytes(self):
        self.run_mode(3)

    def test_error_null_or_false_is_an_acceptance(self):
        self.run_mode(4)

    def test_a_dropped_connection_during_the_wait_registers_again_within_the_bound(self):
        self.run_mode(5)

    def test_a_call_during_a_hand_back_registers_at_once_and_waits_within_the_bound(self):
        self.run_mode(6)

    def test_a_repeated_acceptance_never_asks_link_more_than_its_tries(self):
        self.run_mode(7)

    def test_a_refused_control_stream_places_the_call_at_once(self):
        self.run_mode(8)

    def test_an_answer_that_fails_part_way_goes_nowhere_else_and_drops_the_connection(self):
        self.run_mode(9)

    def test_a_hand_back_answered_before_the_call_is_placed_has_it_register_again(self):
        self.run_mode(10)

    def test_a_slow_connect_doesnt_shorten_the_wait_nor_a_replaced_one_repeat_the_register(self):
        self.run_mode(11)

    def test_an_unreachable_muse_is_tried_once(self):
        self.run_mode(12)

    def test_a_failed_register_send_registers_again_on_the_next_connection(self):
        self.run_mode(13)

    def test_a_failed_register_send_after_the_wait_drops_the_connection_before_the_call(self):
        self.run_mode(14)

    def test_nothing_more_is_read_on_a_stream_whose_send_failed_part_way(self):
        self.run_mode(15)

    def test_a_call_that_replaces_another_waits_from_its_own_start(self):
        self.run_mode(16)

    def test_a_slow_control_stream_open_doesnt_shorten_the_wait(self):
        self.run_mode(17)

    def test_a_failed_later_result_send_drops_the_connection_in_the_same_pass(self):
        self.run_mode(18)

    def test_a_stream_lost_during_an_older_hand_back_asks_link_afresh(self):
        self.run_mode(19)

    def test_a_reconnect_after_the_wait_places_the_call_without_registering(self):
        self.run_mode(20)

    def test_an_answer_whose_send_failed_before_writing_goes_through_link(self):
        self.run_mode(21)

    def test_a_stream_closed_with_its_register_unanswered_asks_link_once_more(self):
        self.run_mode(22)

    def test_a_connection_lost_while_its_register_is_unanswered_asks_link_once_more(self):
        self.run_mode(23)

    def test_a_stream_ended_while_its_register_is_unanswered_asks_link_once_more(self):
        self.run_mode(24)

    def test_a_call_starting_as_a_hand_back_try_falls_due_doesnt_ask_link_again(self):
        self.run_mode(25)

    def test_an_earlier_unanswered_register_still_counts_after_a_later_refusal(self):
        self.run_mode(26)

    def test_a_call_replacing_one_on_a_stale_connection_registers_on_the_new_one(self):
        self.run_mode(27)

    def test_link_registering_while_the_call_waits_has_it_register_again(self):
        self.run_mode(28)

    def test_a_failed_send_stops_reading_and_sending_on_the_connection(self):
        self.run_mode(29)

    def test_a_replacement_on_a_connection_that_cant_be_remade_is_tried_once(self):
        self.run_mode(30)

    def test_a_register_replaced_before_its_answer_still_counts_at_close(self):
        self.run_mode(31)


if __name__ == '__main__':
    unittest.main()
