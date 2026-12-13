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
ensure_connected(), connection_answers(), poll_socket() and the WebSocket ping write and frame reads from
muse_chat_session.cpp against a scripted TLS socket whose peer answers pings, has gone silent, starts a
frame and stalls, or whose socket takes no writes."""

import os
import re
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
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/types.h>

typedef struct esp_tls { int unused; } esp_tls_t;
#define ESP_TLS_ERR_SSL_WANT_READ (-0x6900)
#define ESP_TLS_ERR_SSL_WANT_WRITE (-0x6880)
[[maybe_unused]] static const char *TAG = "test";
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
static uint32_t esp_random() { return 1; }

/* What poll_socket() hands a data frame to: never reached here (the probe's frames are pongs). */
struct HeaderView {};
template <typename T> struct Span { Span(T *, size_t) {} };
struct ConstByteSpan { ConstByteSpan(const uint8_t *, size_t) {} };
struct ByteSpan { ByteSpan(uint8_t *, size_t) {} };
enum class InboundFrameStatus { Incomplete, Complete };
struct Inbound {
    struct { const char *str() const { return "fake"; } } status;
    InboundFrameStatus frame_status = InboundFrameStatus::Incomplete;
    int frame = 0;
    bool ok() const { return true; }
};
struct Session {
    Inbound ProcessInboundWebSocketPayload(ConstByteSpan, ByteSpan, ByteSpan, Span<HeaderView>) { abort(); }
};
static bool on_frame(int) { return true; }
static uint16_t s_close_code;
static int s_device_close;
static uint16_t noise_device_key_ws_close_code(const uint8_t *, size_t) { return 1000; }
static int noise_device_key_auth_result_for_close_code(uint16_t) { return 0; }
static bool vm_keyed() { return false; }

struct conn_t {
    esp_tls_t *tls;
    int64_t last_rx_us, last_ping_us, last_use_us;
    Session *session;
    uint8_t *rx, *tf, *sr;
};
enum { MUSE_HATCH_TESTING, MUSE_HATCH_REACHABLE, MUSE_HATCH_UNREACHABLE };
static constexpr bool kNoNet = false;
static conn_t s_conn;
static bool s_connected, s_vm_direct;
static struct { char vm_id[8]; } s_vm;
static int64_t clock_us;
static int64_t now_us() { return clock_us; }
#define pdMS_TO_TICKS(ms) (ms)
static void vTaskDelay(int ms) { clock_us += ms * 1000LL; }

/* The peer on the current connection, after the ping reaches it: ANSWERS with a pong pong_us later, is SILENT
 * (the flow is gone), STALLS (a frame's first byte pong_us later, then nothing), PINGS_BACK (a ping of its own
 * pong_us later, while the socket takes no more writes), PONG_THEN_STALLS (the pong, then another frame's
 * first byte and nothing more) or PONG_THEN_CLOSES (the pong and a close frame together); and whether the
 * socket takes writes at all (stuck: a send buffer that never drains). */
enum { ANSWERS, SILENT, STALLS, PINGS_BACK, PONG_THEN_STALLS, PONG_THEN_CLOSES };
static int peer = ANSWERS;
static bool stuck, held;
static bool reads_held(void) { return held; }
static int64_t pong_us, avail_at;
static std::string inbound;
static size_t in_at;
static int pings, connects, drops;
static esp_tls_t tls;
static Session session;
static uint8_t rx[SCRATCH], tf[16], sr[16];
static ssize_t esp_tls_conn_write(esp_tls_t *, const void *buf, size_t len)
{
    if (stuck) return ESP_TLS_ERR_SSL_WANT_WRITE;
    const uint8_t *b = static_cast<const uint8_t *>(buf);
    if (len == 6 && b[0] == 0x89) {   /* a masked ping, no payload */
        pings++;
        static const char *const sent_back[] = { "\x8a\x00", "", "\x82", "\x89\x00", "\x8a\x00\x82",
                                                 "\x8a\x00\x88\x02\x03\xe8" };
        static const size_t sent_len[] = { 2, 0, 1, 2, 3, 6 };
        inbound = std::string(sent_back[peer], sent_len[peer]);
        in_at = 0;
        avail_at = clock_us + pong_us;
        stuck = peer == PINGS_BACK;   /* its pong won't go out */
    }
    return (ssize_t)len;
}
static ssize_t esp_tls_conn_read(esp_tls_t *, void *buf, size_t len)
{
    if (in_at >= inbound.size() || clock_us < avail_at) return ESP_TLS_ERR_SSL_WANT_READ;
    size_t n = std::min(len, inbound.size() - in_at);
    memcpy(buf, inbound.data() + in_at, n);
    in_at += n;
    return (ssize_t)n;
}
static void disconnect(const char *) { s_connected = false; s_conn = conn_t{}; inbound.clear(); in_at = 0; }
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
    s_conn = conn_t{ &tls, clock_us, clock_us, clock_us, &session, rx, tf, sr };
    peer = ANSWERS;   /* a fresh connection's peer answers, and its socket takes writes */
    stuck = false;
    return true;
}
'''

MAIN = r'''
/* argv: seconds silent before the turn, the old flow's peer (ANSWERS ... PONG_THEN_CLOSES), its delay in ms,
 * whether reads wait for local room (a call's replies backed up), whether its socket takes no writes. */
int main(int, char **argv)
{
    clock_us = 1000000;
    ensure_connected();
    clock_us += (int64_t)atoi(argv[1]) * 1000000;
    peer = atoi(argv[2]);
    pong_us = (int64_t)atoi(argv[3]) * 1000;
    held = atoi(argv[4]);
    stuck = atoi(argv[5]);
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
        constants = ''.join(line + '\n' for line in source.splitlines()
                            if line.startswith(('#define PROBE_', '#define IO_TIMEOUT_US', '#define SCRATCH ')))
        auth = (ROOT / 'components/noise_device_key_auth/include/noise_device_key_auth.h').read_text()
        constants += re.search(r'^#define NOISE_DEVICE_KEY_WS_RECV_CLOSED .*$', auth, re.M).group(0) + '\n'
        io = source[source.index('static bool write_all('):source.index('static bool ws_send_binary(')]
        ping = source[source.index('static bool ws_send_ping('):]
        ping = ping[:ping.index('\n}\n') + 3]
        recv = source[source.index('static ssize_t ws_recv('):source.index('/* Query escaping')]
        poll = source[source.index('static bool poll_socket('):source.index('/* ---- Task ---- */')]
        connect = source[source.index('static bool ensure_connected(void)'):source.index('/* ---- Resampling')]
        answers = source.index('static bool connection_answers(void)\n{')
        answers = source[source.rindex('/*', 0, answers):source.index('/* A realtime call', answers)]
        code = io + ping + recv + 'static bool connection_answers(void);\n' + connect + poll + answers
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        (out / 'driver.cpp').write_text(constants + DRIVER + code + MAIN)
        cls.binary = out / 'liveness'
        result = subprocess.run(
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', '-Wall', '-Wextra', '-Werror',
             '-Wno-unused-function', '-O1', '-g', *sanitizer_flags(),
             str(out / 'driver.cpp'), '-o', str(cls.binary)],
            capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    ANSWERS, SILENT, STALLS, PINGS_BACK, PONG_THEN_STALLS, PONG_THEN_CLOSES = range(6)

    def turn(self, silent_s: int, peer: int, pong_ms: int = 100, held: bool = False, stuck: bool = False):
        ran = run_child([str(self.binary), str(silent_s), str(peer), str(pong_ms), str(int(held)), str(int(stuck))],
                        capture_output=True, text=True, env=ENV)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        ok, connects, pings, drops, waited_ms = map(int, ran.stdout.split())
        return {'ok': bool(ok), 'connects': connects, 'pings': pings, 'drops': drops, 'waited_ms': waited_ms}

    def test_a_forgotten_connection_is_replaced_and_the_turn_goes_out(self):
        got = self.turn(250, self.SILENT)
        self.assertTrue(got['ok'])
        self.assertEqual((got['connects'], got['pings'], got['drops']), (2, 1, 1))
        self.assertLessEqual(got['waited_ms'], 2100)   # the probe, not a 15 s send timeout or 60 s of silence

    def test_a_ping_the_socket_wont_take_ends_with_the_probe(self):
        # The send buffer never drains: the ping's write gives up at the probe's 2 s, not the session's 15 s
        # I/O timeout (it took 15,000 ms), and the turn goes out on a fresh connection.
        got = self.turn(250, self.SILENT, stuck=True)
        self.assertTrue(got['ok'])
        self.assertEqual((got['connects'], got['drops']), (2, 1))
        self.assertLessEqual(got['waited_ms'], 2100)

    def test_a_frame_that_starts_and_stalls_ends_with_the_probe(self):
        # The peer starts a frame 300 ms after the ping and sends no more: reading it gives up at the probe's
        # 2 s too, and the connection is replaced.
        got = self.turn(250, self.STALLS, pong_ms=300)
        self.assertTrue(got['ok'])
        self.assertEqual((got['connects'], got['pings'], got['drops']), (2, 1, 1))
        self.assertLessEqual(got['waited_ms'], 2100)

    def test_a_pong_that_cant_be_written_fails_the_connection(self):
        # The peer pings back during the probe and the socket takes no more writes: half a pong would be left on
        # the connection, so it is replaced rather than kept as if it had answered.
        got = self.turn(250, self.PINGS_BACK, pong_ms=300)
        self.assertTrue(got['ok'])
        self.assertEqual((got['connects'], got['pings'], got['drops']), (2, 1, 1))
        self.assertLessEqual(got['waited_ms'], 2100)

    def test_a_close_behind_the_pong_is_read_before_the_turn(self):
        # The pong and a close arrive together: the close is read before the turn uses the connection, so the
        # turn goes out on a fresh one instead of failing on the closed one.
        got = self.turn(250, self.PONG_THEN_CLOSES, pong_ms=300)
        self.assertTrue(got['ok'])
        self.assertEqual((got['connects'], got['pings'], got['drops']), (2, 1, 1))
        self.assertLess(got['waited_ms'], 400)

    def test_a_frame_stalled_behind_the_pong_ends_with_the_probe(self):
        # The pong arrives in time and another frame starts behind it and stalls: it can't be read to its end,
        # so the connection is replaced within the probe's 2 s and the turn goes out, rather than the turn
        # stalling on it later.
        got = self.turn(250, self.PONG_THEN_STALLS, pong_ms=300)
        self.assertTrue(got['ok'])
        self.assertEqual((got['connects'], got['pings'], got['drops']), (2, 1, 1))
        self.assertLessEqual(got['waited_ms'], 2100)

    def test_a_live_idle_connection_is_kept_after_one_ping(self):
        got = self.turn(250, self.ANSWERS, pong_ms=300)
        self.assertTrue(got['ok'])
        self.assertEqual((got['connects'], got['pings'], got['drops']), (1, 1, 0))
        self.assertLess(got['waited_ms'], 400)

    def test_a_connection_whose_reads_wait_for_local_room_is_kept(self):
        # A call's replies backed up on the device: the silence is ours, so the call isn't dropped.
        got = self.turn(250, self.SILENT, held=True)
        self.assertEqual((got['ok'], got['connects'], got['drops']), (True, 1, 0))

    def test_a_connection_heard_from_just_now_is_used_without_a_ping(self):
        got = self.turn(2, self.SILENT)
        self.assertEqual((got['ok'], got['connects'], got['pings']), (True, 1, 0))


if __name__ == '__main__':
    unittest.main()
