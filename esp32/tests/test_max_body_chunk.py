# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""Link's /v1/noise upgrade declares max_body_chunk from the build's own receive buffers.

Compiles noise_control.cpp's buffer sizing and its ws_upgrade() for each build class, with the real
codec: the request Link sends carries the class's value, and a server BodyChunk frame of that
size, with every field at its widest, decodes within SVC_FRAME_SCRATCH and WS_RX_BUF_SIZE. The
sizing's static_asserts compile in each class too. No board, IDF build, credential or network.
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "components/noise_core"

# (name, CONFIG_SPIRAM, CONFIG_MUSE_ENABLED, CONFIG_HOMEHUB_TUNNEL, board option, daemon requests, value)
CLASSES = [
    ("C3 AI Passport", 0, 1, 0, "MUSE_BOARD_AI_PASSPORT", 1, 12217),
    ("AtomS3", 0, 1, 0, "MUSE_BOARD_M5STACK_ATOMS3", 1, 12217),
    ("Link without PSRAM (C6 no-PSRAM)", 0, 0, 0, "", 1, 12217),
    ("UI without PSRAM", 0, 1, 0, "", 1, 17337),
    ("Cardputer ADV", 0, 1, 0, "MUSE_BOARD_M5STACK_CARDPUTER_ADV", 1, 17337),
    ("CYD", 0, 0, 0, "HOMEHUB_LED_BACKEND_CYD_ILI9341", 1, 17337),
    ("PSRAM with UI", 1, 1, 0, "", 1, 65464),
    ("PSRAM with tunnel", 1, 0, 1, "", 1, 65464),
    ("no daemon requests", 1, 1, 0, "", 0, 12217),
]

# What ws_upgrade() needs around it; it writes the request into `sent` and reads a 101.
UPGRADE_STUBS = r'''
#include <string>
#include <sys/types.h>
#include "esp_log.h"
#include "noise_upgrade.h"
static const char *TAG = "max-body-chunk-test";
struct esp_tls_t {};
static bool s_running = true;
static char s_vm_id[128] = "vm-1";
static char *s_auth_token = const_cast<char *>("token");
static char s_noise_host[256] = "vm.example";
#define NOISE_PATH "/v1/noise"
#define ESP_TLS_ERR_SSL_WANT_READ (-6900)
#define ESP_TLS_ERR_SSL_WANT_WRITE (-6901)
static constexpr int64_t WS_FRAME_TIMEOUT_US = 15000000;
static int64_t esp_timer_get_time() { return 0; }
static void io_retry_wait(void) {}
static std::string sent;
static ssize_t write_all(esp_tls_t *, const char *data, size_t n) { sent.append(data, n); return n; }
static const std::string reply = "HTTP/1.1 101 Switching Protocols\r\n\r\n";
static size_t reply_at;
static ssize_t esp_tls_conn_read(esp_tls_t *, char *out, size_t n) {
    size_t take = std::min(n, reply.size() - reply_at);
    memcpy(out, reply.data() + reply_at, take);
    reply_at += take;
    return take;
}
'''

PROGRAM = r'''
static void request_line() {
    esp_tls_t tls;
    assert(ws_upgrade(&tls) == NOISE_UPGRADE_OK);
    printf("%s\n", sent.substr(0, sent.find("\r\n")).c_str());
}

// A server frame carrying MAX_BODY_CHUNK bytes of data, as received: it must decrypt
// into SVC_FRAME_SCRATCH, arrive whole in WS_RX_BUF_SIZE, and decode to the same data.
static size_t frame_at_limit(int64_t stream, uint64_t chunk_id, uint32_t index, uint32_t total) {
    std::vector<uint8_t> data(MAX_BODY_CHUNK, 0xa5), svc(70000), env(70000), wire(70000);
    BodyChunkView chunk{ConstByteSpan(data.data(), data.size()), true};
    auto s = EncodeBodyChunkFrame(stream, chunk, ByteSpan(svc.data(), svc.size()));
    assert(s.ok());
    auto e = EncodeServiceResponseEnvelope(ConstByteSpan(svc.data(), s.size()), ByteSpan(env.data(), env.size()));
    assert(e.ok());
    TransportFrameView frame{chunk_id, index, total, ConstByteSpan(env.data(), e.size())};
    auto w = EncodeTransportFrame(frame, ByteSpan(wire.data(), wire.size()));
    assert(w.ok());
    assert(w.size() <= SVC_FRAME_SCRATCH);
    assert(w.size() + Transport::kTagSize <= WS_RX_BUF_SIZE);
    DecodedTransportFrame transport;
    assert(DecodeTransportFrame(ConstByteSpan(wire.data(), w.size()), transport).ok());
    ConstByteSpan message = transport.payload;
    std::vector<uint8_t> reassembly(SVC_FRAME_SCRATCH);
    if (total == 1) {
        // A message in one transport frame takes the session's own path through the framer.
        OrderedTransportFramer framer;
        auto in = framer.DecodeInboundFrame(ConstByteSpan(wire.data(), w.size()),
                                            ByteSpan(reassembly.data(), reassembly.size()), message);
        assert(in.status.ok() && in.frame_status == InboundFrameStatus::Complete);
    }
    DecodedServiceResponseEnvelope envelope;
    assert(DecodeServiceResponseEnvelopeDetailed(message, envelope).ok());
    DecodedServiceFrame decoded;
    assert(DecodeServerServiceFrameDetailed(envelope.payload, {}, decoded).ok());
    assert(decoded.kind == ServiceFrameKind::BodyChunk && decoded.stream_id == stream);
    assert(decoded.body_chunk.data.size() == data.size());
    assert(!memcmp(decoded.body_chunk.data.data(), data.data(), data.size()));
    return w.size() - data.size();
}

int main() {
    request_line();
    frame_at_limit(5, 0x1234, 0, 1);
    // Every varint at its widest: the framing ClientSession allows for is the most there is.
    size_t widest = frame_at_limit(INT64_MIN, UINT64_MAX, UINT32_MAX - 1, UINT32_MAX);
    assert(widest <= ClientSession::kInboundBodyChunkFraming);
    printf("framing %zu\n", widest);
}
'''


class MaxBodyChunk(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        control = (ROOT / "main/noise_control.cpp").read_text()
        start = control.index("#if (CONFIG_MUSE_ENABLED && !CONFIG_SPIRAM && !CONFIG_HOMEHUB_TUNNEL)")
        cls.sizing = control[start:control.index("static char s_node_id[64];", start)]
        cls.upgrade = control[control.index("static bool upgrade_status_readable("):
                              control.index("// ---- Noise handshake")]
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)

    def run_class(self, spiram, muse, tunnel, board, daemon):
        config = (f"#define CONFIG_SPIRAM {spiram}\n#define CONFIG_MUSE_ENABLED {muse}\n"
                  f"#define CONFIG_HOMEHUB_TUNNEL {tunnel}\n#define CONFIG_HOMEHUB_DAEMON_REQUESTS {daemon}\n")
        if board:
            config += f"#define CONFIG_{board} 1\n"
        out = Path(self.tmp.name)
        src, exe = out / "limit.cpp", out / "limit"
        src.write_text(config + "#define NOISE_DEVICE_KEY_ATTESTATION 1\n"
                       "#include <algorithm>\n#include <cassert>\n#include <cstdint>\n#include <cstdio>\n"
                       "#include <cstring>\n#include <vector>\n"
                       "#include <xplat/noise/core/ClientSession.h>\n"
                       "#include <xplat/noise/core/InitiatorHandshake.h>\n"
                       '#include "noise_device_key_auth.h"\n'
                       "using namespace musegadgets::noise::core;\n"
                       + self.sizing + UPGRADE_STUBS + self.upgrade + PROGRAM)
        built = subprocess.run(
            [*shlex.split(os.environ.get("CXX", "c++")), "-std=c++17", "-Wall", "-Wextra", "-Werror",
             "-Wno-unused-function", "-Wno-unused-variable", "-Wno-unused-const-variable",
             "-I", str(CORE / "include"), "-I", str(ROOT / "components/noise_device_key_auth/include"),
             "-I", str(ROOT / "tests/link_fakes"), "-I", str(ROOT / "main"),
             str(src), str(CORE / "src/ServiceCodec.cpp"),
             str(CORE / "src/TransportFrameCodec.cpp"), str(CORE / "src/Status.cpp"), "-o", str(exe)],
            capture_output=True, text=True, timeout=120)
        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
        ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        return ran.stdout.splitlines()

    def test_each_build_class_declares_what_its_buffers_take(self):
        for name, spiram, muse, tunnel, board, daemon, value in CLASSES:
            with self.subTest(name):
                line = self.run_class(spiram, muse, tunnel, board, daemon)[0]
                self.assertEqual(line, f"GET /v1/noise?vm_id=vm-1&max_body_chunk={value} HTTP/1.1")


if __name__ == "__main__":
    unittest.main()
