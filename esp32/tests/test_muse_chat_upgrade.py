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

"""The Muse chat session's WebSocket upgrade (muse_chat_session.cpp ws_upgrade) reads the response's status
from the bytes it got, never past them: its 4 KB buffer has no terminator, and a response can fill all of it.
Runs the real function under ASan with a fake TLS read; the buffer comes from malloc filled with digits, so a
parse past the bytes read shows as a wrong status even without ASan. The request it sends declares the
largest BodyChunk its 64 KB receive buffers take (max_body_chunk)."""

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
CAP = 4096   # ws_upgrade's kCap

DRIVER = r'''
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/types.h>

typedef struct esp_tls { int unused; } esp_tls_t;
#define ESP_TLS_ERR_SSL_WANT_READ (-0x6900)
#define ESP_TLS_ERR_SSL_WANT_WRITE (-0x6880)
#define NOISE_PATH "/noise"
#define IO_TIMEOUT_US (15 * 1000000LL)
static constexpr bool kNoNet = false;
static const char s_host[] = "vm.example";
static int64_t clock_us;
static int64_t now_us() { return clock_us += 1000; }
static void vTaskDelay(int) {}
static void query_escape(const char *in, char *out, size_t cap) { snprintf(out, cap, "%s", in); }
static std::string sent;
static bool write_all(esp_tls_t *, const void *p, size_t n) { sent.append((const char *)p, n); return true; }

static std::string response;
static size_t response_at, chunk;
/* The response in reads of `chunk` bytes, then the peer closes. */
static ssize_t esp_tls_conn_read(esp_tls_t *, void *buf, size_t len)
{
    if (response_at >= response.size()) return -1;
    size_t n = std::min({len, chunk, response.size() - response_at});
    memcpy(buf, response.data() + response_at, n);
    response_at += n;
    return (ssize_t)n;
}

/* Memory past the bytes read holds digits, as a stale buffer could. */
static void *digits_malloc(size_t n)
{
    void *p = malloc(n);
    if (p) memset(p, '7', n);
    return p;
}
#define malloc digits_malloc
'''


class ChatUpgradeStatus(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        source = (ROOT / 'components/muse/muse_chat_session.cpp').read_text()
        # ws_upgrade() with the max_body_chunk declaration above it, derived from SCRATCH.
        upgrade = source[source.index('/* Declared as max_body_chunk on the upgrade'):
                         source.index('static bool noise_handshake(')]
        scratch = source.index('#define SCRATCH ')
        sizing = source[scratch:source.index('\n', scratch) + 1]
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        (out / 'driver.cpp').write_text('#include <xplat/noise/core/ClientSession.h>\n'
                                        'using namespace musegadgets::noise::core;\n'
                                        + DRIVER + sizing + upgrade + r'''
#undef malloc
int main(int, char **argv)
{
    chunk = strtoul(argv[1], NULL, 10);
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf), stdin);
    response.assign(buf, n);
    esp_tls_t tls = {};
    printf("%d\n", ws_upgrade(&tls, "vm-1", "token"));
    printf("%s\n", sent.substr(0, sent.find("\r\n")).c_str());
    return 0;
}
''')
        cls.binary = out / 'upgrade'
        result = subprocess.run(
            [*shlex.split(os.environ.get('CXX', 'c++')), '-std=gnu++17', '-Wall', '-Wextra', '-Werror',
             '-Wno-unused-function', '-O1', '-g', *sanitizer_flags(),
             '-I', str(ROOT / 'components/noise_core/include'),
             str(out / 'driver.cpp'), '-o', str(cls.binary)],
            capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)

    def run_upgrade(self, response: bytes, chunk: int = 1460) -> list:
        ran = run_child([str(self.binary), str(chunk)], input=response, capture_output=True, env=ENV)
        self.assertEqual(ran.returncode, 0, ran.stderr.decode(errors='replace'))
        return ran.stdout.decode().splitlines()

    def status(self, response: bytes, chunk: int = 1460) -> int:
        return int(self.run_upgrade(response, chunk)[0])

    def test_the_request_declares_what_its_buffers_take(self):
        # 64 KB less the 16-byte tag and a BodyChunk frame's 55 bytes of framing at most.
        line = self.run_upgrade(b'HTTP/1.1 101 Switching Protocols\r\n\r\n')[1]
        self.assertEqual(line, 'GET /noise?vm_id=vm-1&max_body_chunk=65465 HTTP/1.1')

    def test_a_full_buffer_with_no_terminator(self):
        # Every byte after "HTTP/1.1 " a digit, to the end of the buffer and beyond.
        for size in (CAP, CAP + 100):
            with self.subTest(size=size):
                self.assertEqual(self.status(b'HTTP/1.1 ' + b'1' * (size - 9)), 111)

    def test_an_oversized_rejection_still_reads_its_status(self):
        # The edge's ~1.4 KB Proxy-Status header can outgrow the buffer before the terminator.
        head = b'HTTP/1.1 401 Unauthorized\r\nProxy-Status: '
        self.assertEqual(self.status(head + b'x' * (CAP + 500 - len(head))), 401)

    def test_a_short_response_is_read_no_further_than_it_came(self):
        self.assertEqual(self.status(b'HTTP/1.1 401'), 401)
        self.assertEqual(self.status(b'HTTP/1.1 403', chunk=1), 403)

    def test_status_lines(self):
        for chunk in (1, 1460):
            for response, status in ((b'HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n\r\n', 101),
                                     (b'HTTP/1.1 403 Forbidden\r\n\r\n', 403),
                                     (b'HTTP/1.0 502 Bad Gateway\r\n\r\n', 502),
                                     (b'HTTP/1.1 40', 0),                    # one byte short
                                     (b'HTTP/1.1 4x1 Nope\r\n\r\n', 0),
                                     (b'<html>401</html>\r\n\r\n', 0),
                                     (b'', 0)):
                with self.subTest(response=response, chunk=chunk):
                    self.assertEqual(self.status(response, chunk), status)


if __name__ == '__main__':
    unittest.main()
