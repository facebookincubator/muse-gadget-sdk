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

"""A turn on a chat connection the network forgot while idle (a hotspot or carrier NAT dropping quiet
flows) goes out on a fresh connection instead of failing, and a live one is kept. Runs the real
ensure_connected() and connection_answers() from muse_chat_session.cpp against a fake socket whose peer
answers pings or has gone silent."""

import os
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_child import run_child  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
ENV = {**os.environ,
       'ASAN_OPTIONS': 'detect_leaks=0:abort_on_error=1',
       'UBSAN_OPTIONS': 'halt_on_error=1:print_stacktrace=1'}

DRIVER = r'''
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

typedef struct esp_tls { int unused; } esp_tls_t;
struct conn_t { esp_tls_t *tls; int64_t last_rx_us, last_ping_us, last_use_us; };
enum { MUSE_HATCH_TESTING, MUSE_HATCH_REACHABLE, MUSE_HATCH_UNREACHABLE };
static constexpr bool kNoNet = false;
static conn_t s_conn;
static bool s_connected, s_vm_direct;
static struct { char vm_id[8]; } s_vm;
static int64_t clock_us;
static int64_t now_us() { return clock_us; }
#define pdMS_TO_TICKS(ms) (ms)
static void vTaskDelay(int ms) { clock_us += ms * 1000LL; }
#define ESP_LOGW(...) ((void)0)

/* The peer on the current connection: answers a ping after pong_us, or never (the flow is gone). */
static bool peer_answers, held;
static bool reads_held(void) { return held; }
static int64_t pong_us, ping_at = -1;
static int pings, connects, drops;
static esp_tls_t tls;
static bool ws_send_ping(esp_tls_t *) { pings++; ping_at = clock_us; return true; }
static bool poll_socket(void)
{
    if (held) return true;   /* reads wait for local room: nothing is read */
    if (peer_answers && ping_at >= 0 && clock_us - ping_at >= pong_us) {
        s_conn.last_rx_us = clock_us;
        ping_at = -1;
    }
    return true;
}
static void disconnect(const char *) { s_connected = false; s_conn = conn_t{}; ping_at = -1; }
static void drop_connection(const char *why) { drops++; disconnect(why); }
static void forget_vm() {}
static bool muse_hatch_configured() { return true; }
static bool muse_wifi_connected() { return true; }
static void muse_hatch_report(int, const char *) {}
static void muse_hatch_report_vm(const char *) {}
static bool resolve_vm(char *, size_t) { return true; }
static bool connect_once(char *, size_t, int *status)
{
    *status = 101;
    connects++;
    s_connected = true;
    s_conn.tls = &tls;
    s_conn.last_rx_us = s_conn.last_ping_us = s_conn.last_use_us = clock_us;
    peer_answers = true;   /* a fresh connection's peer answers */
    return true;
}
'''

MAIN = r'''
/* argv: seconds silent before the turn, whether the old flow still answers, its pong delay in ms,
 * whether reads wait for local room (a call's replies backed up). */
int main(int, char **argv)
{
    clock_us = 1000000;
    ensure_connected();
    clock_us += (int64_t)atoi(argv[1]) * 1000000;
    peer_answers = atoi(argv[2]);
    pong_us = (int64_t)atoi(argv[3]) * 1000;
    held = atoi(argv[4]);
    int64_t t0 = clock_us;
    bool ok = ensure_connected();
    printf("%d %d %d %d %lld\n", ok, connects, pings, drops, (long long)((clock_us - t0) / 1000));
    return 0;
}
'''


class ChatLiveness(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        source = (ROOT / 'components/muse/muse_chat_session.cpp').read_text()
        constants = ''.join(line + '\n' for line in source.splitlines() if line.startswith('#define PROBE_'))
        connect = source[source.index('static bool ensure_connected(void)'):source.index('/* ---- Resampling')]
        answers = source.index('static bool connection_answers(void)\n{')
        answers = source[source.rindex('/*', 0, answers):source.index('/* A realtime call', answers)]
        code = constants + 'static bool connection_answers(void);\n' + connect + answers
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        (out / 'driver.cpp').write_text(DRIVER + code + MAIN)
        cls.binary = out / 'liveness'
        result = subprocess.run(
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', '-Wall', '-Wextra', '-Werror',
             '-Wno-unused-function', '-O1', '-g', *sanitizer_flags(),
             str(out / 'driver.cpp'), '-o', str(cls.binary)],
            capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def turn(self, silent_s: int, answers: bool, pong_ms: int = 100, held: bool = False):
        ran = run_child([str(self.binary), str(silent_s), str(int(answers)), str(pong_ms), str(int(held))],
                        capture_output=True, text=True, env=ENV)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        ok, connects, pings, drops, waited_ms = map(int, ran.stdout.split())
        return {'ok': bool(ok), 'connects': connects, 'pings': pings, 'drops': drops, 'waited_ms': waited_ms}

    def test_a_forgotten_connection_is_replaced_and_the_turn_goes_out(self):
        got = self.turn(250, answers=False)
        self.assertTrue(got['ok'])
        self.assertEqual((got['connects'], got['drops']), (2, 1))
        self.assertLessEqual(got['waited_ms'], 2100)   # the probe, not a 15 s send timeout or 60 s of silence

    def test_a_live_idle_connection_is_kept_after_one_ping(self):
        got = self.turn(250, answers=True, pong_ms=300)
        self.assertTrue(got['ok'])
        self.assertEqual((got['connects'], got['pings'], got['drops']), (1, 1, 0))
        self.assertLess(got['waited_ms'], 400)

    def test_a_connection_whose_reads_wait_for_local_room_is_kept(self):
        # A call's replies backed up on the device: the silence is ours, so the call isn't dropped.
        got = self.turn(250, answers=False, held=True)
        self.assertEqual((got['ok'], got['connects'], got['drops']), (True, 1, 0))

    def test_a_connection_heard_from_just_now_is_used_without_a_ping(self):
        got = self.turn(2, answers=False)
        self.assertEqual((got['ok'], got['connects'], got['pings']), (True, 1, 0))


if __name__ == '__main__':
    unittest.main()
