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

// End to end on the host: the avatar client over LinkTransport over the GIGA
// Link core (real Noise XX + transport + ServiceCodec, test-only OpenSSL
// crypto) against tests/core's test server playing the VM's Gadget API.
// Host-only; no production server, no hardware.

#include "test_support.h"  // tests/core (giga::test)
#undef CHECK
#undef REQUIRE
#include "avatar_test_support.h"  // giga::avatar_test
#include "giga_avatar_link_transport.h"

namespace giga::avatar_test {
namespace {

namespace gt = giga::test;
namespace gl = giga::link;
namespace nc = musegadgets::noise::core;

struct E2E {
  E2E() {
    const size_t sizes[8] = {16 * 1024 + 64, gl::kMaxInboundWsPayload, gl::kMaxInboundWsPayload,
                             32 * 1024, 12 * 1024, 12 * 1024 + 64, 16 * 1024, 16 * 1024};
    for (int i = 0; i < 8; ++i) mem[i].assign(sizes[i], 0);
    bufs.ws_tx = Span(0);
    bufs.ws_rx = Span(1);
    bufs.transport_scratch = Span(2);
    bufs.reassembly = Span(3);
    bufs.svc_scratch = Span(4);
    bufs.env_scratch = Span(5);
    bufs.control_tx = Span(6);
    bufs.control_rx = Span(7);
    transport.SetClient(&client);
  }
  ~E2E() { link.Close(); }
  nc::ByteSpan Span(int i) { return nc::ByteSpan(mem[i].data(), mem[i].size()); }

  bool Connect() {
    if (link.Begin(io, bufs, limits, cbs) != gl::LinkResult::Ok) return false;
    for (int i = 0; i < 200 && !link.IsEstablished(); ++i) {
      link.Poll();
      server.Process();
    }
    return link.IsEstablished();
  }

  // Runs the worker loop; the server answers each new Gadget request with
  // `answer`. Returns the client's result.
  template <typename Answer>
  av::SyncResult Run(Answer answer, int maxSteps = 3000) {
    for (int i = 0; i < maxSteps; ++i) {
      link.Poll();
      server.Process();
      while (handled < server.seen.size()) {
        const gt::ServerSeen& s = server.seen[handled++];
        if (s.kind == nc::ServiceFrameKind::Request) answer(s);
      }
      const av::SyncResult r = client.Poll();
      if (r != av::SyncResult::None) return r;
    }
    return av::SyncResult::None;
  }

  gt::OpenSslBackend crypto;
  gt::FakeClock linkClock;
  gt::FakeStream io;
  gt::TestServer server{io};
  std::vector<uint8_t> mem[8];
  gl::LinkBuffers bufs;
  gl::LinkLimits limits;
  gl::LinkCallbacks cbs;
  gl::LinkCore link{crypto, linkClock};
  av::LinkTransport transport{link, 10000};
  FakeClock avatarClock;
  FakeGens gens;
  std::vector<uint8_t> identity = std::vector<uint8_t>(av::kIdentityMaxBytes);
  std::vector<uint8_t> chunk = std::vector<uint8_t>(av::kChunkMaxBytes);
  av::Client client{transport, avatarClock, gens, identity.data(), identity.size(),
                    chunk.data(), chunk.size()};
  size_t handled{0};
};

std::string HeaderValue(const gt::ServerSeen& s, const char* name) {
  for (const auto& h : s.headers) {
    if (h.first == name) return h.second;
  }
  return std::string();
}

}  // namespace

// A Gadget file server that refuses (416 "bytes */N") any range reaching
// past the end instead of clamping it. Returns the ranges it served.
template <typename E>
int ServeStrict(E& e, const gt::ServerSeen& s, const std::string& identity, const Bytes& file,
                bool& outOfBounds) {
  if (s.path == "/api/gadget/identity") {
    e.server.SendResponse(s.stream_id, 200, {}, Bytes(identity.begin(), identity.end()), true);
    return 0;
  }
  size_t first = 0, last = 0;
  if (s.path != kStillUrl || !Rig::ParseRange(HeaderValue(s, "Range"), first, last)) {
    e.server.SendResponse(s.stream_id, 404, {}, {}, true);
    return 0;
  }
  if (first > last || last >= file.size()) {
    outOfBounds = true;
    e.server.SendResponse(s.stream_id, 416, {{"Content-Range", "bytes */" + std::to_string(file.size())}},
                          {}, true);
    return 0;
  }
  e.server.SendResponse(s.stream_id, 206,
                        {{"Content-Range", "bytes " + std::to_string(first) + "-" + std::to_string(last) +
                                               "/" + std::to_string(file.size())}},
                        Bytes(file.begin() + static_cast<long>(first), file.begin() + static_cast<long>(last + 1)),
                        true);
  return 1;
}

TEST(e2e_gadget_sync_over_link_core) {
  E2E e;
  REQUIRE(e.Connect());
  const Bytes noise = LoadTestFixture("noise_120x80");
  const std::string identity = IdentityJson(kStillUrl, "1700000000000");
  int ranges = 0;
  bool allGadget = true, outOfBounds = false;
  e.client.RequestSync();
  const av::SyncResult r = e.Run([&](const gt::ServerSeen& s) {
    allGadget = allGadget && s.service == nc::ServiceType::Gadget && s.verb == "GET";
    ranges += ServeStrict(e, s, identity, noise, outOfBounds);
  });
  CHECK(r == av::SyncResult::Updated);
  CHECK(allGadget);
  CHECK(!outOfBounds);
  CHECK(ranges == static_cast<int>(FileRequests(noise.size())));  // header + 8 chunks
  const av::Image* img = e.client.Acquire();
  REQUIRE(img != nullptr);
  CHECK(img->width == 120 && img->height == 80);
  uint8_t cr, cg, cb;
  NoiseRgb(119, 79, cr, cg, cb);
  CHECK(img->pixels[79 * 120 + 119] == Rgb565(cr, cg, cb));
  e.client.Release(img);
  CHECK(e.server.decode_failures == 0);
  CHECK(e.link.ActiveRequests() == 0);
}

// The production failure mode: a file shorter than one chunk behind a server
// that 416s "bytes=0-4095". The header-first download never asks past the end.
TEST(e2e_small_file_behind_strict_server) {
  for (const char* name : {"white_bg_96", "red"}) {
    E2E e;
    REQUIRE(e.Connect());
    const Bytes file = std::string(name) == "red" ? LoadSdkFixture("red") : LoadTestFixture(name);
    REQUIRE(file.size() < 4096);
    const std::string identity = IdentityJson(kStillUrl, "1700000000000");
    bool outOfBounds = false;
    int ranges = 0;
    e.client.RequestSync();
    const av::SyncResult r = e.Run([&](const gt::ServerSeen& s) { ranges += ServeStrict(e, s, identity, file, outOfBounds); });
    CHECK(r == av::SyncResult::Updated);
    CHECK(!outOfBounds);
    CHECK(ranges == 2);  // bytes=0-11, then bytes=12-(N-1)
    CHECK(e.client.stats().last_http_status == 206);
    CHECK(e.client.has_image());
  }
}

// The production server over the real Link framing: 416 "bytes */N" with a
// small JSON error body for every Range, a 200 for a plain GET. The plain
// GET's body (28,906 bytes) arrives as several service body frames.
TEST(e2e_range_refusing_server_whole_get) {
  E2E e;
  REQUIRE(e.Connect());
  const Bytes noise = LoadTestFixture("noise_120x80");
  const std::string identity = IdentityJson(kStillUrl, "1700000000000");
  int refused = 0, plain = 0;
  e.client.RequestSync();
  const av::SyncResult r = e.Run([&](const gt::ServerSeen& s) {
    if (s.path == "/api/gadget/identity") {
      e.server.SendResponse(s.stream_id, 200, {}, Bytes(identity.begin(), identity.end()), true);
    } else if (!HeaderValue(s, "Range").empty()) {
      ++refused;
      e.server.SendResponse(s.stream_id, 416,
                            {{"Content-Range", "bytes */" + std::to_string(noise.size())},
                             {"Content-Type", "application/json"}},
                            Bytes(kRangeErrorBody, kRangeErrorBody + 78), true);
    } else {
      ++plain;
      // Head first, then the body in 8 KiB service frames (each WebSocket
      // message stays under LinkCore's 12 KiB inbound bound).
      e.server.SendResponse(s.stream_id, 200, {{"Content-Type", "image/webp"}}, {}, false);
      for (size_t off = 0; off < noise.size(); off += 8192) {
        const size_t n = noise.size() - off < 8192 ? noise.size() - off : 8192;
        e.server.SendBody(s.stream_id, Bytes(noise.begin() + static_cast<long>(off),
                                             noise.begin() + static_cast<long>(off + n)),
                          off + n == noise.size());
      }
    }
  });
  CHECK(r == av::SyncResult::Updated);
  CHECK(refused == 1 && plain == 1);
  CHECK(e.client.stats().whole_fallbacks == 1);
  CHECK(std::string(e.client.stats().http_error_code) == "range_not_satisfiable");
  CHECK(e.server.decode_failures == 0);
  CHECK(e.link.ActiveRequests() == 0);
}

TEST(e2e_oversized_reply_ends_request_not_session) {
  E2E e;
  REQUIRE(e.Connect());
  e.client.RequestSync();
  const av::SyncResult r = e.Run([&](const gt::ServerSeen& s) {
    // An identity reply larger than 8 KiB: LinkCore's max_response_body ends
    // the stream (reset), the client reports it, the session stays up.
    e.server.SendResponse(s.stream_id, 200, {}, Bytes(9000, ' '), true);
  });
  CHECK(r == av::SyncResult::BadResponse);
  CHECK(e.link.IsEstablished());
  bool reset = false;
  for (const auto& s : e.server.seen) reset = reset || s.kind == nc::ServiceFrameKind::Reset;
  CHECK(reset);
}

TEST(e2e_owner_change_cancels_stream) {
  E2E e;
  REQUIRE(e.Connect());
  const std::string identity = IdentityJson(kStillUrl, "1");
  e.client.RequestSync();
  bool sawFile = false;
  const av::SyncResult r = e.Run([&](const gt::ServerSeen& s) {
    if (s.path == "/api/gadget/identity") {
      e.server.SendResponse(s.stream_id, 200, {}, Bytes(identity.begin(), identity.end()), true);
    } else {
      sawFile = true;
      e.gens.owner = 9;  // the owner changes while the file request is open
    }
  });
  CHECK(sawFile);
  CHECK(r == av::SyncResult::OwnerChanged);
  for (int i = 0; i < 10; ++i) {
    e.link.Poll();
    e.server.Process();
  }
  bool cancelled = false;
  for (const auto& s : e.server.seen) {
    cancelled = cancelled || (s.kind == nc::ServiceFrameKind::Reset && s.reset_code == nc::ResetCode::Cancelled);
  }
  CHECK(cancelled);
  CHECK(e.link.ActiveRequests() == 0);
}

}  // namespace giga::avatar_test
