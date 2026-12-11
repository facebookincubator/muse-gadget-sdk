/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// Host-only test support for the GIGA Link core: a scripted non-blocking
// byte stream, a manual clock, and a test server that plays the Muse edge:
// RFC 6455 server framing (checks the client masks every frame), a Noise XX
// responder written from the Noise spec on the test backend, and the server
// side of noise_core's transport + ServiceCodec (decodes the client's
// request envelopes, encodes responses, body chunks and resets).
//
// None of this is a model of the real server's policy; it exercises the
// wire contract the ESP32 SDK's noise_control.cpp speaks.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <xplat/noise/core/ServiceCodec.h>
#include <xplat/noise/core/Transport.h>
#include <xplat/noise/core/TransportFrameCodec.h>

#include "giga_link.h"
#include "openssl_backend.h"

namespace giga::test {

using Bytes = std::vector<uint8_t>;
using Key = std::array<uint8_t, 32>;
namespace gl = giga::link;

extern int g_failures;
extern const char* g_test;

#define CHECK(cond)                                                        \
  do {                                                                     \
    if (!(cond)) {                                                         \
      std::printf("  FAIL [%s] %s:%d: %s\n", ::giga::test::g_test,         \
                  __FILE__, __LINE__, #cond);                              \
      ++::giga::test::g_failures;                                          \
    }                                                                      \
  } while (0)

#define REQUIRE(cond)                                                      \
  do {                                                                     \
    if (!(cond)) {                                                         \
      std::printf("  FAIL [%s] %s:%d: %s (fatal)\n", ::giga::test::g_test, \
                  __FILE__, __LINE__, #cond);                              \
      ++::giga::test::g_failures;                                          \
      return;                                                              \
    }                                                                      \
  } while (0)

Bytes Hex(const char* s);
Bytes Str(const std::string& s);

// ---- Clock and stream ---------------------------------------------------------

class FakeClock final : public gl::Clock {
 public:
  uint64_t NowMs() override { return now; }
  uint64_t now{1000};
};

class FakeStream final : public gl::ByteStream {
 public:
  gl::IoStatus Write(nc::ConstByteSpan data, size_t& written) override;
  gl::IoStatus Read(nc::ByteSpan out, size_t& read) override;

  Bytes to_server;  // bytes the client wrote, not yet taken by the server
  Bytes to_client;  // bytes the server wrote, not yet read by the client
  size_t max_write{SIZE_MAX};
  size_t max_read{SIZE_MAX};
  bool write_block{false};
  bool read_block{false};
  bool read_closed{false};   // Closed once to_client is drained
  bool read_error{false};
  bool write_error{false};
  bool write_closed{false};
  size_t writes{0};
  size_t reads{0};
};

// ---- Noise symmetric state (Noise spec 5.2) for the test responder ---------------

struct Symmetric {
  explicit Symmetric(nc::CryptoBackend& backend);
  void MixHash(const Bytes& data);
  void MixKey(const Key& ikm);
  Bytes EncryptAndHash(const Bytes& pt);
  Bytes DecryptAndHash(const Bytes& ct);
  void Split(Key& c1, Key& c2);
  static std::array<uint8_t, 12> Nonce(uint64_t n);

  nc::CryptoBackend& b;
  Key h{}, ck{}, k{};
  bool hasKey{false};
  uint64_t n{0};
  bool ok{true};
};

Key Dh(nc::CryptoBackend& b, const Key& priv, const Key& pub, bool& ok);
Key Pub(nc::CryptoBackend& b, const Key& priv, bool& ok);

// ---- The test server --------------------------------------------------------------

struct ClientWsFrame {
  uint8_t opcode{0};
  bool fin{false};
  bool masked{false};
  uint8_t mask[4]{};
  Bytes payload;  // unmasked
};

struct ServerSeen {  // one service frame the client sent
  nc::ServiceType service{nc::ServiceType::Daemon};
  int64_t stream_id{0};
  nc::ServiceFrameKind kind{nc::ServiceFrameKind::None};
  std::string verb, path;
  std::vector<std::pair<std::string, std::string>> headers;
  Bytes data;  // request inline body or body chunk data
  bool end_body{false};
  nc::ResetCode reset_code{nc::ResetCode::Unspecified};
  std::string reset_reason;
};

class TestServer {
 public:
  explicit TestServer(FakeStream& io);

  // Takes every whole frame the client wrote and answers the handshake.
  void Process();

  // Options for the handshake.
  bool corrupt_msg2{false};
  size_t msg2_payload{0};
  bool auto_pong{true};

  bool established() const { return transport_.has_value(); }
  size_t msg3_payload_len{SIZE_MAX};
  std::vector<ClientWsFrame> ws_frames;  // every client frame, in order
  std::vector<ServerSeen> seen;          // decoded service frames
  int client_frame_violations{0};        // unmasked/oversized client frames
  int decode_failures{0};

  // Server -> client.
  void SendWs(uint8_t opcode, const Bytes& payload, bool fin = true,
              bool masked = false);
  void SendRaw(const Bytes& bytes) { io_.to_client.insert(io_.to_client.end(), bytes.begin(), bytes.end()); }
  // A service frame in one transport frame and one WebSocket message.
  void SendFrame(const nc::ServiceFrameView& frame);
  // The same message split over transport frames of `chunk` bytes each.
  void SendFrameSplit(const nc::ServiceFrameView& frame, size_t chunk);
  void SendResponse(int64_t stream, int32_t status,
                    const std::vector<std::pair<std::string, std::string>>& headers,
                    const Bytes& body, bool end);
  void SendBody(int64_t stream, const Bytes& data, bool end);
  void SendReset(int64_t stream, nc::ResetCode code);
  // Encrypted garbage (valid AEAD, not a transport frame) and plain garbage.
  void SendSealedGarbage(const Bytes& plaintext);

  // Control stream helpers (u32-LE length-prefixed messages).
  static Bytes Framed(const std::string& json);
  std::vector<std::string> ControlMessagesSent() const;  // client -> server

  const ServerSeen* FindRequest(int64_t stream) const;
  size_t CountKind(int64_t stream, nc::ServiceFrameKind kind) const;

 private:
  bool ParseClientFrame(ClientWsFrame& out);
  void OnBinary(const Bytes& payload);

  FakeStream& io_;
  OpenSslBackend crypto_;
  Symmetric sym_;
  Key re_{}, rePub_{}, rs_{}, rsPub_{}, ie_{};
  int stage_{0};  // 0: want msg1, 1: want msg3, 2: established
  std::optional<nc::Transport> transport_;
  nc::OrderedTransportFramer inFramer_;
  nc::OrderedTransportFramer outFramer_;
  Bytes reassembly_;
};

}  // namespace giga::test
