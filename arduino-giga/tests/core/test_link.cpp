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

// LinkCore against the test server: handshake, control stream, request
// streams, bounds, partial IO, lifetimes, timeouts, malformed input and
// fail-closed teardown. Host-only; no hardware or production server.

#include <algorithm>
#include <cstring>

#include "test_registry.h"
#include "test_support.h"

namespace giga::test {
namespace {

using gl::CloseReason;
using gl::ControlState;
using gl::LinkResult;
using gl::LinkState;
using gl::RequestEnd;
using gl::RequestEventKind;

struct Recorded {
  int64_t id{0};
  RequestEventKind kind{RequestEventKind::Done};
  int32_t status{0};
  std::vector<std::pair<std::string, std::string>> headers;
  Bytes data;
  bool end_body{false};
  RequestEnd end{RequestEnd::Complete};
  nc::ResetCode code{nc::ResetCode::Unspecified};
};

struct BufferSizes {
  size_t ws_tx = 16 * 1024 + 64;
  size_t ws_rx = gl::kMaxInboundWsPayload;
  size_t transport = gl::kMaxInboundWsPayload;
  size_t reassembly = 32 * 1024;
  size_t svc = 12 * 1024;
  size_t env = 12 * 1024 + 64;
  size_t control_tx = 32 * 1024;
  size_t control_rx = 32 * 1024;
};

struct Harness {
  explicit Harness(BufferSizes sizes = BufferSizes{}) {
    const size_t s[8] = {sizes.ws_tx, sizes.ws_rx, sizes.transport, sizes.reassembly,
                         sizes.svc, sizes.env, sizes.control_tx, sizes.control_rx};
    for (int i = 0; i < 8; ++i) mem[i].assign(s[i], 0xCC);
    bufs.ws_tx = Span(0);
    bufs.ws_rx = Span(1);
    bufs.transport_scratch = Span(2);
    bufs.reassembly = Span(3);
    bufs.svc_scratch = Span(4);
    bufs.env_scratch = Span(5);
    bufs.control_tx = Span(6);
    bufs.control_rx = Span(7);
    cbs.ctx = this;
    cbs.on_established = [](void* c) { static_cast<Harness*>(c)->established++; };
    cbs.on_control_state = [](void* c, ControlState st, int32_t status) {
      auto* h = static_cast<Harness*>(c);
      h->control_states.push_back(st);
      h->control_state_status = status;
    };
    cbs.on_control_message = [](void* c, nc::ConstByteSpan m) {
      static_cast<Harness*>(c)->control_msgs.emplace_back(m.data(), m.data() + m.size());
    };
    cbs.on_closed = [](void* c, CloseReason r) { static_cast<Harness*>(c)->closes.push_back(r); };
  }

  // End the session while the recorders below are still alive.
  ~Harness() { core.Close(); }

  nc::ByteSpan Span(int i) { return nc::ByteSpan(mem[i].data(), mem[i].size()); }

  bool AllBuffersZero() const {
    for (const auto& m : mem) {
      if (std::any_of(m.begin(), m.end(), [](uint8_t b) { return b != 0; })) return false;
    }
    return true;
  }

  // Polls the client and lets the server answer until nothing moves.
  void Pump(int maxRounds = 5000) {
    int idle = 0;
    for (int i = 0; i < maxRounds && idle < 3; ++i) {
      const size_t before = io.to_server.size() + io.to_client.size() + io.writes + io.reads;
      core.Poll();
      server.Process();
      const size_t after = io.to_server.size() + io.to_client.size() + io.writes + io.reads;
      idle = (after == before && io.to_client.empty()) ? idle + 1 : 0;
      if (core.state() == LinkState::Closed) break;
    }
  }

  bool Connect() {
    if (core.Begin(io, bufs, limits, cbs) != LinkResult::Ok) return false;
    Pump();
    return core.IsEstablished() && server.established();
  }

  bool ConnectWithControl() {
    if (!Connect()) return false;
    if (core.OpenControl(nc::StringView("/api/gadget/control"), {}) != LinkResult::Ok) return false;
    Pump();
    server.SendResponse(gl::kControlStreamId, 200, {}, {}, false);
    Pump();
    return core.control_state() == ControlState::Open;
  }

  static void OnRequest(void* ctx, const gl::RequestEvent& ev) {
    auto* h = static_cast<Harness*>(ctx);
    Recorded r;
    r.id = ev.stream_id;
    r.kind = ev.kind;
    r.status = ev.status;
    for (size_t i = 0; i < ev.headers.size(); ++i) {
      r.headers.emplace_back(std::string(ev.headers[i].key), std::string(ev.headers[i].value));
    }
    if (!ev.data.empty()) r.data.assign(ev.data.data(), ev.data.data() + ev.data.size());
    r.end_body = ev.end_body;
    r.end = ev.end;
    r.code = ev.reset_code;
    h->events.push_back(std::move(r));
    if (h->reenter_from_callback) {
      gl::RequestOptions o = h->Options("GET", "/x");
      h->reentrant_open = h->core.OpenRequest(o).result;
      h->reentrant_cancel = h->core.Cancel(ev.stream_id);
      h->core.Close();  // must be a no-op from here
    }
  }

  gl::RequestOptions Options(const char* verb, const char* path,
                             nc::ServiceType service = nc::ServiceType::Gadget) {
    gl::RequestOptions o;
    o.service = service;
    o.verb = nc::StringView(verb);
    o.path = nc::StringView(path);
    o.callback = &Harness::OnRequest;
    o.ctx = this;
    return o;
  }

  int64_t Open(const gl::RequestOptions& o) {
    gl::OpenRequestResult r = core.OpenRequest(o);
    return r.result == LinkResult::Ok ? r.stream_id : 0;
  }

  std::vector<const Recorded*> EventsFor(int64_t id) const {
    std::vector<const Recorded*> out;
    for (const auto& e : events) if (e.id == id) out.push_back(&e);
    return out;
  }
  size_t DoneCount(int64_t id) const {
    size_t n = 0;
    for (const auto& e : events) n += (e.id == id && e.kind == RequestEventKind::Done) ? 1 : 0;
    return n;
  }

  OpenSslBackend crypto;
  FakeClock clock;
  FakeStream io;
  TestServer server{io};
  std::vector<uint8_t> mem[8];
  gl::LinkBuffers bufs;
  gl::LinkLimits limits;
  gl::LinkCallbacks cbs;
  gl::LinkCore core{crypto, clock};

  int established{0};
  std::vector<ControlState> control_states;
  int32_t control_state_status{0};
  std::vector<Bytes> control_msgs;
  std::vector<CloseReason> closes;
  std::vector<Recorded> events;
  bool reenter_from_callback{false};
  LinkResult reentrant_open{LinkResult::Ok};
  LinkResult reentrant_cancel{LinkResult::Ok};
};

}  // namespace

// ---- Begin / handshake ---------------------------------------------------------------

TEST(link_handshake_ok_empty_msg3_masked_frames) {
  Harness h;
  REQUIRE(h.Connect());
  CHECK(h.established == 1);
  CHECK(h.server.msg3_payload_len == 0);  // bearer is in the upgrade, not msg3
  CHECK(h.server.client_frame_violations == 0);
  CHECK(h.server.decode_failures == 0);
  REQUIRE(h.server.ws_frames.size() == 2);
  CHECK(h.server.ws_frames[0].payload.size() == 32);
  CHECK(h.server.ws_frames[1].payload.size() == 64);
  CHECK(std::memcmp(h.server.ws_frames[0].mask, h.server.ws_frames[1].mask, 4) != 0);
  CHECK(h.core.stats().ws_frames_tx == 2);
}

TEST(link_handshake_one_byte_io) {
  Harness h;
  h.io.max_write = 1;
  h.io.max_read = 1;
  h.server.msg2_payload = 300;  // a 396-byte msg2 read one byte at a time
  REQUIRE(h.Connect());
  CHECK(h.established == 1);
  CHECK(h.server.msg3_payload_len == 0);
}

TEST(link_handshake_blocked_writes_resume) {
  Harness h;
  REQUIRE(h.core.Begin(h.io, h.bufs, h.limits, h.cbs) == LinkResult::Ok);
  h.io.write_block = true;
  for (int i = 0; i < 5; ++i) h.core.Poll();
  CHECK(h.io.to_server.empty());
  h.clock.now += 1000;
  h.io.write_block = false;
  h.Pump();
  CHECK(h.core.IsEstablished());
}

TEST(link_handshake_auth_failure_fails_closed) {
  Harness h;
  h.server.corrupt_msg2 = true;
  REQUIRE(h.core.Begin(h.io, h.bufs, h.limits, h.cbs) == LinkResult::Ok);
  h.Pump();
  CHECK(h.core.state() == LinkState::Closed);
  CHECK(h.core.close_reason() == CloseReason::HandshakeFailed);
  CHECK(h.established == 0);
  CHECK(h.closes.size() == 1);
  CHECK(h.AllBuffersZero());
  CHECK(h.server.ws_frames.size() == 1);  // no msg3 went out
}

TEST(link_handshake_timeout) {
  Harness h;
  REQUIRE(h.core.Begin(h.io, h.bufs, h.limits, h.cbs) == LinkResult::Ok);
  h.core.Poll();  // msg1 out; the server never answers
  h.clock.now += 14999;
  h.core.Poll();
  CHECK(h.core.state() == LinkState::Handshaking);
  h.clock.now += 1;
  h.core.Poll();
  CHECK(h.core.close_reason() == CloseReason::HandshakeTimeout);
  CHECK(h.closes.size() == 1);
}

TEST(link_begin_validates_buffers_and_limits) {
  {
    Harness h;
    h.bufs.env_scratch = nc::ByteSpan(h.mem[4].data() + 16, 1024);  // overlaps svc
    CHECK(h.core.Begin(h.io, h.bufs, h.limits, h.cbs) == LinkResult::InvalidArgument);
  }
  {
    BufferSizes s;
    s.ws_tx = s.env + gl::kWsTxHeadroom + gl::kOutboundFrameOverhead - 1;
    Harness h(s);
    CHECK(h.core.Begin(h.io, h.bufs, h.limits, h.cbs) == LinkResult::InvalidArgument);
  }
  {
    Harness h;
    h.limits.max_inbound_ws_payload = gl::kMaxInboundWsPayload + 1;  // ws_rx is only 12 KiB
    CHECK(h.core.Begin(h.io, h.bufs, h.limits, h.cbs) == LinkResult::InvalidArgument);
  }
  {
    BufferSizes s;
    s.ws_rx = s.transport = gl::kMaxInboundWsPayloadCeiling + 1;
    Harness h(s);
    h.limits.max_inbound_ws_payload = gl::kMaxInboundWsPayloadCeiling + 1;  // over the hard ceiling
    CHECK(h.core.Begin(h.io, h.bufs, h.limits, h.cbs) == LinkResult::InvalidArgument);
  }
  {
    BufferSizes s;
    s.transport = gl::kMaxInboundWsPayload - 17;
    Harness h(s);
    CHECK(h.core.Begin(h.io, h.bufs, h.limits, h.cbs) == LinkResult::InvalidArgument);
  }
  {
    Harness h;
    h.bufs.control_rx = nc::ByteSpan();
    CHECK(h.core.Begin(h.io, h.bufs, h.limits, h.cbs) == LinkResult::InvalidArgument);
  }
  {
    Harness h;
    REQUIRE(h.core.Begin(h.io, h.bufs, h.limits, h.cbs) == LinkResult::Ok);
    CHECK(h.core.Begin(h.io, h.bufs, h.limits, h.cbs) == LinkResult::NotReady);
    CHECK(h.core.OpenRequest(h.Options("GET", "/a")).result == LinkResult::NotReady);
  }
}

TEST(link_rng_failure_on_mask_fails_closed) {
  Harness h;
  REQUIRE(h.Connect());
  h.crypto.FailRandomAfter(0);
  h.limits.keepalive_interval_ms = 0;
  // The next frame needs a mask: a keepalive ping after 60 s idle.
  h.clock.now += 60000;
  h.core.Poll();
  CHECK(h.core.close_reason() == CloseReason::CryptoFailure);
  CHECK(h.AllBuffersZero());
}

TEST(link_rng_failure_on_open_fails_closed) {
  Harness h;
  REQUIRE(h.Connect());
  h.crypto.FailRandomAfter(0);  // the framer's chunk id comes from Random()
  gl::OpenRequestResult r = h.core.OpenRequest(h.Options("GET", "/a"));
  CHECK(r.result == LinkResult::Failed);
  CHECK(h.core.close_reason() == CloseReason::CryptoFailure);
}

// ---- Control stream ---------------------------------------------------------------------

TEST(link_control_open_register_and_messages) {
  Harness h;
  REQUIRE(h.Connect());
  REQUIRE(h.core.OpenControl(nc::StringView("/api/gadget/control"), {}) == LinkResult::Ok);
  CHECK(h.core.OpenControl(nc::StringView("/api/gadget/control"), {}) == LinkResult::NotReady);
  // link.register may follow the open at once, before the head.
  const std::string reg = R"({"method":"link.register","id":"r1"})";
  REQUIRE(h.core.SendControlMessage(nc::ConstByteSpan(reinterpret_cast<const uint8_t*>(reg.data()), reg.size())) ==
          LinkResult::Ok);
  h.Pump();
  const ServerSeen* open = h.server.FindRequest(gl::kControlStreamId);
  REQUIRE(open != nullptr);
  CHECK(open->service == nc::ServiceType::Gadget);
  CHECK(open->verb == "POST");
  CHECK(open->path == "/api/gadget/control");
  CHECK(!open->end_body);
  auto sent = h.server.ControlMessagesSent();
  CHECK(sent.size() == 1 && sent[0] == reg);
  CHECK(h.core.ControlSendIdle());

  h.server.SendResponse(gl::kControlStreamId, 200, {}, {}, false);
  h.Pump();
  CHECK(h.core.control_state() == ControlState::Open);

  // Two messages in one chunk, then one split across three chunks with the
  // length prefix itself cut.
  Bytes two = TestServer::Framed(R"({"type":"res","id":"r1"})");
  Bytes b = TestServer::Framed(R"({"method":"link.invoke","id":"7"})");
  two.insert(two.end(), b.begin(), b.end());
  h.server.SendBody(gl::kControlStreamId, two, false);
  Bytes split = TestServer::Framed(R"({"method":"link.heartbeat"})");
  h.server.SendBody(gl::kControlStreamId, Bytes(split.begin(), split.begin() + 2), false);
  h.server.SendBody(gl::kControlStreamId, Bytes(split.begin() + 2, split.begin() + 9), false);
  h.server.SendBody(gl::kControlStreamId, Bytes(split.begin() + 9, split.end()), false);
  h.Pump();
  REQUIRE(h.control_msgs.size() == 3);
  CHECK(h.control_msgs[0] == Str(R"({"type":"res","id":"r1"})"));
  CHECK(h.control_msgs[1] == Str(R"({"method":"link.invoke","id":"7"})"));
  CHECK(h.control_msgs[2] == Str(R"({"method":"link.heartbeat"})"));

  // A large outbound message goes out in <= control_chunk_max pieces.
  std::string big(20000, 'x');
  big.front() = '"';
  big.back() = '"';
  REQUIRE(h.core.SendControlMessage(nc::ConstByteSpan(reinterpret_cast<const uint8_t*>(big.data()), big.size())) ==
          LinkResult::Ok);
  CHECK(h.core.SendControlMessage(nc::ConstByteSpan(reinterpret_cast<const uint8_t*>(reg.data()), reg.size())) ==
        LinkResult::Busy);
  h.io.max_write = 333;
  h.Pump();
  sent = h.server.ControlMessagesSent();
  CHECK(sent.size() == 2 && sent[1] == big);
  size_t chunks = 0;
  for (const auto& s : h.server.seen) {
    if (s.stream_id == gl::kControlStreamId && s.kind == nc::ServiceFrameKind::BodyChunk) {
      CHECK(s.data.size() <= h.limits.control_chunk_max);
      CHECK(!s.end_body);
      ++chunks;
    }
  }
  CHECK(chunks == 1 + 3);  // register, then 20004 bytes in 8192-byte pieces
  CHECK(h.core.stats().control_messages_tx == 2);
  CHECK(h.server.decode_failures == 0);
}

TEST(link_control_oversized_inbound_message_is_skipped) {
  BufferSizes s;
  s.control_rx = 64;
  Harness h(s);
  REQUIRE(h.ConnectWithControl());
  Bytes stream = TestServer::Framed(std::string(100, 'a'));
  Bytes ok = TestServer::Framed("{}");
  stream.insert(stream.end(), ok.begin(), ok.end());
  h.server.SendBody(gl::kControlStreamId, Bytes(stream.begin(), stream.begin() + 50), false);
  h.server.SendBody(gl::kControlStreamId, Bytes(stream.begin() + 50, stream.end()), false);
  h.Pump();
  CHECK(h.core.stats().control_skipped == 1);
  REQUIRE(h.control_msgs.size() == 1);
  CHECK(h.control_msgs[0] == Str("{}"));
  CHECK(h.core.IsEstablished());
}

TEST(link_control_inline_head_body) {
  Harness h;
  REQUIRE(h.Connect());
  REQUIRE(h.core.OpenControl(nc::StringView("/api/gadget/control"), {}) == LinkResult::Ok);
  h.Pump();
  h.server.SendResponse(gl::kControlStreamId, 200, {}, TestServer::Framed(R"({"a":1})"), false);
  h.Pump();
  REQUIRE(h.control_msgs.size() == 1);
  CHECK(h.control_msgs[0] == Str(R"({"a":1})"));
}

TEST(link_control_rejected_ends_everything) {
  Harness h;
  REQUIRE(h.Connect());
  const int64_t id = h.Open(h.Options("GET", "/api/gadget/me"));
  REQUIRE(id != 0);
  h.Pump();
  REQUIRE(h.core.OpenControl(nc::StringView("/api/gadget/control"), {}) == LinkResult::Ok);
  h.Pump();
  h.server.SendResponse(gl::kControlStreamId, 401, {}, {}, true);
  h.Pump();
  CHECK(h.core.close_reason() == CloseReason::ControlRejected);
  CHECK(h.core.control_status() == 401);
  CHECK(!h.control_states.empty() && h.control_states.back() == ControlState::Ended);
  CHECK(h.DoneCount(id) == 1);
  CHECK(h.events.back().end == RequestEnd::SessionClosed);
  CHECK(h.closes.size() == 1);
  CHECK(h.AllBuffersZero());
}

TEST(link_control_end_and_reset_end_session) {
  {
    Harness h;
    REQUIRE(h.ConnectWithControl());
    h.server.SendBody(gl::kControlStreamId, TestServer::Framed(R"({"m":"node.unpaired"})"), true);
    h.Pump();
    CHECK(h.control_msgs.size() == 1);  // its messages first
    CHECK(h.core.close_reason() == CloseReason::ControlEnded);
  }
  {
    Harness h;
    REQUIRE(h.ConnectWithControl());
    h.server.SendReset(gl::kControlStreamId, nc::ResetCode::ProtocolError);
    h.Pump();
    CHECK(h.core.close_reason() == CloseReason::ControlReset);
  }
  {
    Harness h;
    REQUIRE(h.Connect());
    REQUIRE(h.core.OpenControl(nc::StringView("/api/gadget/control"), {}) == LinkResult::Ok);
    h.Pump();
    h.server.SendBody(gl::kControlStreamId, Bytes{1, 2}, false);  // body before head
    h.Pump();
    CHECK(h.core.close_reason() == CloseReason::ProtocolError);
  }
}

TEST(link_control_open_timeout) {
  Harness h;
  REQUIRE(h.Connect());
  REQUIRE(h.core.OpenControl(nc::StringView("/api/gadget/control"), {}) == LinkResult::Ok);
  h.Pump();
  h.clock.now += h.limits.control_open_timeout_ms;
  h.core.Poll();
  CHECK(h.core.close_reason() == CloseReason::ControlTimeout);
}

TEST(link_control_message_bounds) {
  BufferSizes s;
  s.control_tx = 64;
  Harness h(s);
  REQUIRE(h.Connect());
  const Bytes json(60, '1');
  CHECK(h.core.SendControlMessage(nc::ConstByteSpan(json.data(), json.size())) == LinkResult::NotReady);
  REQUIRE(h.core.OpenControl(nc::StringView("/api/gadget/control"), {}) == LinkResult::Ok);
  CHECK(h.core.SendControlMessage(nc::ConstByteSpan(json.data(), json.size())) == LinkResult::Ok);
  h.Pump();
  const Bytes tooBig(61, '1');
  CHECK(h.core.SendControlMessage(nc::ConstByteSpan(tooBig.data(), tooBig.size())) == LinkResult::TooLarge);
  CHECK(h.core.SendControlMessage(nc::ConstByteSpan()) == LinkResult::InvalidArgument);
}

// ---- Requests ----------------------------------------------------------------------------

TEST(link_request_gadget_and_daemon_roundtrip) {
  Harness h;
  REQUIRE(h.ConnectWithControl());
  gl::RequestOptions o = h.Options("GET", "/api/gadget/me");
  const nc::HeaderView hdrs[] = {{nc::StringView("Range"), nc::StringView("bytes=0-4095")}};
  o.headers = nc::Span<const nc::HeaderView>(hdrs, 1);
  const int64_t g2 = h.Open(o);
  REQUIRE(g2 == gl::kFirstRequestStreamId);
  // The first request still owns the outbound slot until Poll() drains it.
  CHECK(h.core.OpenRequest(h.Options("GET", "/chat/history?limit=1", nc::ServiceType::Daemon)).result ==
        LinkResult::Busy);
  CHECK(!h.core.CanStartSend());
  h.Pump();
  CHECK(h.core.CanStartSend());
  const int64_t d2 = h.Open(h.Options("GET", "/chat/history?limit=1", nc::ServiceType::Daemon));
  REQUIRE(d2 == gl::kFirstRequestStreamId + 1);
  h.Pump();
  const ServerSeen* rg = h.server.FindRequest(g2);
  const ServerSeen* rd = h.server.FindRequest(d2);
  REQUIRE(rg != nullptr && rd != nullptr);
  CHECK(rg->service == nc::ServiceType::Gadget && rg->verb == "GET" && rg->path == "/api/gadget/me");
  CHECK(rg->headers.size() == 1 && rg->headers[0].first == "Range" && rg->headers[0].second == "bytes=0-4095");
  CHECK(rg->end_body);
  CHECK(rd->service == nc::ServiceType::Daemon && rd->path == "/chat/history?limit=1");

  h.server.SendResponse(g2, 206, {{"Content-Range", "bytes 0-3/9"}, {"ETag", "\"v1\""}}, Str("ab"), false);
  h.server.SendBody(g2, Str("cd"), true);
  h.server.SendResponse(d2, 200, {}, Str("{}"), true);
  h.Pump();
  auto eg = h.EventsFor(g2);
  REQUIRE(eg.size() == 3);
  CHECK(eg[0]->kind == RequestEventKind::Head && eg[0]->status == 206 && eg[0]->data == Str("ab") && !eg[0]->end_body);
  CHECK(eg[0]->headers.size() == 2 && eg[0]->headers[0].first == "Content-Range" && eg[0]->headers[1].second == "\"v1\"");
  CHECK(eg[1]->kind == RequestEventKind::Body && eg[1]->data == Str("cd") && eg[1]->end_body);
  CHECK(eg[2]->kind == RequestEventKind::Done && eg[2]->end == RequestEnd::Complete);
  auto ed = h.EventsFor(d2);
  REQUIRE(ed.size() == 2);
  CHECK(ed[0]->kind == RequestEventKind::Head && ed[0]->end_body);
  CHECK(ed[1]->end == RequestEnd::Complete);
  CHECK(h.core.ActiveRequests() == 0);
}

TEST(link_request_stream_limit_and_ids) {
  Harness h;
  REQUIRE(h.Connect());
  int64_t ids[3];
  for (int i = 0; i < 3; ++i) {
    ids[i] = h.Open(h.Options("GET", "/a"));
    REQUIRE(ids[i] == gl::kFirstRequestStreamId + i);
    h.Pump();
  }
  CHECK(h.core.ActiveRequests() == 3);
  gl::OpenRequestResult r = h.core.OpenRequest(h.Options("GET", "/a"));
  CHECK(r.result == LinkResult::NoStream);
  h.server.SendResponse(ids[1], 204, {}, {}, true);
  h.Pump();
  CHECK(h.core.ActiveRequests() == 2);
  CHECK(h.Open(h.Options("GET", "/a")) == gl::kFirstRequestStreamId + 3);
  CHECK(h.core.OpenRequest(h.Options("GET", "")).result == LinkResult::InvalidArgument);
  gl::RequestOptions bad = h.Options("GET", "/a");
  bad.callback = nullptr;
  CHECK(h.core.OpenRequest(bad).result == LinkResult::InvalidArgument);
  gl::RequestOptions vault = h.Options("GET", "/a", nc::ServiceType::Vault);
  CHECK(h.core.OpenRequest(vault).result == LinkResult::InvalidArgument);
}

TEST(link_body_busy_lifetime_and_order) {
  Harness h;
  REQUIRE(h.Connect());
  gl::RequestOptions o = h.Options("POST", "/fs/upload", nc::ServiceType::Daemon);
  o.end_body = false;
  const int64_t id = h.Open(o);
  REQUIRE(id != 0);
  Bytes chunk(1000, 0x11);
  CHECK(h.core.SendBody(id, nc::ConstByteSpan(chunk.data(), chunk.size()), false) == LinkResult::Busy);
  h.io.max_write = 7;  // every frame leaves in 7-byte writes
  h.Pump();
  for (int i = 0; i < 3; ++i) {
    Bytes data(1000 + static_cast<size_t>(i), static_cast<uint8_t>(0x20 + i));
    REQUIRE(h.core.SendBody(id, nc::ConstByteSpan(data.data(), data.size()), i == 2) == LinkResult::Ok);
    std::fill(data.begin(), data.end(), 0xEE);  // the core copied it already
    h.Pump();
  }
  CHECK(h.core.SendBody(id, nc::ConstByteSpan(chunk.data(), chunk.size()), false) == LinkResult::NotReady);
  std::vector<const ServerSeen*> bodies;
  for (const auto& s : h.server.seen) {
    if (s.stream_id == id && s.kind == nc::ServiceFrameKind::BodyChunk) bodies.push_back(&s);
  }
  REQUIRE(bodies.size() == 3);
  for (int i = 0; i < 3; ++i) {
    CHECK(bodies[i]->data == Bytes(1000 + static_cast<size_t>(i), static_cast<uint8_t>(0x20 + i)));
    CHECK(bodies[i]->end_body == (i == 2));
  }
  CHECK(h.server.decode_failures == 0);
  CHECK(h.core.SendBody(9999, nc::ConstByteSpan(chunk.data(), chunk.size()), false) == LinkResult::NoStream);
}

TEST(link_body_chunk_bound) {
  Harness h;
  REQUIRE(h.Connect());
  gl::RequestOptions o = h.Options("POST", "/fs/upload", nc::ServiceType::Daemon);
  o.end_body = false;
  const int64_t id = h.Open(o);
  REQUIRE(id != 0);
  h.Pump();
  const size_t max = h.core.MaxBodyChunk();
  CHECK(max > 11 * 1024 && max < 12 * 1024);
  // MaxBodyChunk() is the size guaranteed for any stream id and end flag;
  // a little over it may fit a low stream id, well over it never does.
  Bytes over(max + 64, 1);
  CHECK(h.core.SendBody(id, nc::ConstByteSpan(over.data(), over.size()), false) == LinkResult::TooLarge);
  Bytes exact(max, 2);
  CHECK(h.core.SendBody(id, nc::ConstByteSpan(exact.data(), exact.size()), true) == LinkResult::Ok);
  h.Pump();
  CHECK(h.server.CountKind(id, nc::ServiceFrameKind::BodyChunk) == 1);
  CHECK(h.server.decode_failures == 0);
}

TEST(link_response_body_limit_resets_stream) {
  Harness h;
  REQUIRE(h.Connect());
  gl::RequestOptions o = h.Options("GET", "/fs/raw/avatar.webp", nc::ServiceType::Daemon);
  o.max_response_body = 10;
  const int64_t id = h.Open(o);
  REQUIRE(id != 0);
  h.Pump();
  h.server.SendResponse(id, 206, {}, Bytes(6, 1), false);
  h.server.SendBody(id, Bytes(6, 2), false);
  h.server.SendBody(id, Bytes(1, 3), true);  // after the reset: dropped
  h.Pump();
  auto ev = h.EventsFor(id);
  REQUIRE(ev.size() == 2);
  CHECK(ev[0]->kind == RequestEventKind::Head);
  CHECK(ev[1]->kind == RequestEventKind::Done && ev[1]->end == RequestEnd::TooLarge);
  CHECK(h.server.CountKind(id, nc::ServiceFrameKind::Reset) == 1);
  CHECK(h.core.stats().unknown_stream_frames == 1);
  CHECK(h.core.IsEstablished());
}

TEST(link_server_reset_and_out_of_order) {
  Harness h;
  REQUIRE(h.Connect());
  const int64_t a = h.Open(h.Options("GET", "/a"));
  h.Pump();
  const int64_t b = h.Open(h.Options("GET", "/b"));
  h.Pump();
  REQUIRE(a != 0 && b != 0);
  h.server.SendReset(a, nc::ResetCode::ServiceUnavailable);
  h.server.SendBody(b, Str("early"), false);  // body before head
  h.Pump();
  auto ea = h.EventsFor(a);
  REQUIRE(ea.size() == 1);
  CHECK(ea[0]->end == RequestEnd::ResetByPeer && ea[0]->code == nc::ResetCode::ServiceUnavailable);
  auto eb = h.EventsFor(b);
  REQUIRE(eb.size() == 1);
  CHECK(eb[0]->end == RequestEnd::ProtocolError);
  CHECK(h.server.CountKind(a, nc::ServiceFrameKind::Reset) == 0);  // not echoed
  CHECK(h.server.CountKind(b, nc::ServiceFrameKind::Reset) == 1);
  CHECK(h.core.IsEstablished());
}

TEST(link_cancel_no_callbacks_and_reset_sent) {
  Harness h;
  REQUIRE(h.Connect());
  const int64_t id = h.Open(h.Options("GET", "/fs/raw/x", nc::ServiceType::Daemon));
  REQUIRE(id != 0);
  h.Pump();
  CHECK(h.core.Cancel(id) == LinkResult::Ok);
  CHECK(h.core.Cancel(id) == LinkResult::NoStream);
  CHECK(h.core.OpenRequest(h.Options("GET", "/b")).result == LinkResult::Busy);  // reset first
  h.Pump();
  const ServerSeen* reset = nullptr;
  for (const auto& s : h.server.seen) {
    if (s.stream_id == id && s.kind == nc::ServiceFrameKind::Reset) reset = &s;
  }
  REQUIRE(reset != nullptr);
  CHECK(reset->service == nc::ServiceType::Daemon);
  CHECK(reset->reset_code == nc::ResetCode::Cancelled);
  CHECK(reset->reset_reason == "cancelled");
  h.server.SendResponse(id, 200, {}, Str("late"), true);
  h.Pump();
  CHECK(h.EventsFor(id).empty());
  CHECK(h.core.stats().unknown_stream_frames == 1);
  CHECK(h.Open(h.Options("GET", "/b")) != 0);
}

TEST(link_request_timeouts) {
  Harness h;
  h.limits.keepalive_interval_ms = 0;
  REQUIRE(h.Connect());
  gl::RequestOptions o = h.Options("GET", "/slow");
  o.timeout_ms = 500;
  o.idle_timeout_ms = 300;
  const int64_t a = h.Open(o);
  h.Pump();
  const int64_t b = h.Open(o);
  h.Pump();
  REQUIRE(a != 0 && b != 0);
  h.server.SendResponse(b, 200, {}, Str("x"), false);  // b has its head
  h.Pump();
  h.clock.now += 299;
  h.core.Poll();
  CHECK(h.DoneCount(a) == 0 && h.DoneCount(b) == 0);
  h.clock.now += 1;  // b idle 300 ms
  h.core.Poll();
  CHECK(h.DoneCount(b) == 1 && h.EventsFor(b).back()->end == RequestEnd::Timeout);
  h.clock.now += 200;  // a: 500 ms without a head
  h.core.Poll();
  CHECK(h.DoneCount(a) == 1 && h.EventsFor(a).back()->end == RequestEnd::Timeout);
  h.Pump();
  CHECK(h.server.CountKind(a, nc::ServiceFrameKind::Reset) == 1);
  CHECK(h.server.CountKind(b, nc::ServiceFrameKind::Reset) == 1);
  for (const auto& s : h.server.seen) {
    if (s.kind == nc::ServiceFrameKind::Reset) CHECK(s.reset_code == nc::ResetCode::Timeout);
  }
  CHECK(h.core.IsEstablished());
}

TEST(link_unknown_streams_are_dropped) {
  Harness h;
  REQUIRE(h.Connect());
  h.server.SendBody(99, Str("x"), false);
  h.server.SendResponse(5, 200, {}, {}, true);
  h.server.SendBody(gl::kControlStreamId, Str("x"), false);  // control never opened
  h.Pump();
  CHECK(h.core.stats().unknown_stream_frames == 3);
  CHECK(h.core.IsEstablished());
  CHECK(h.events.empty());
}

TEST(link_reentrant_calls_refused) {
  Harness h;
  REQUIRE(h.Connect());
  const int64_t id = h.Open(h.Options("GET", "/a"));
  h.Pump();
  h.reenter_from_callback = true;
  h.server.SendResponse(id, 200, {}, {}, false);
  h.Pump();
  CHECK(h.reentrant_open == LinkResult::Reentrant);
  CHECK(h.reentrant_cancel == LinkResult::Reentrant);
  CHECK(h.core.IsEstablished());  // Close() from the callback did nothing
  CHECK(h.core.ActiveRequests() == 1);
}

// ---- Malformed input, limits and disconnects -----------------------------------------------

TEST(link_malformed_ws_fails_closed_all_streams_once) {
  Harness h;
  REQUIRE(h.ConnectWithControl());
  const int64_t a = h.Open(h.Options("GET", "/a"));
  h.Pump();
  const int64_t b = h.Open(h.Options("GET", "/b"));
  h.Pump();
  h.server.SendWs(0x1, Str("text is not noise"));
  h.Pump();
  CHECK(h.core.close_reason() == CloseReason::ProtocolError);
  CHECK(h.core.stats().last_ws_error == static_cast<uint8_t>(gl::WsReceiver::Error::TextFrame));
  CHECK(h.DoneCount(a) == 1 && h.DoneCount(b) == 1);
  CHECK(h.EventsFor(a).back()->end == RequestEnd::SessionClosed);
  CHECK(h.control_states.back() == ControlState::Ended);
  CHECK(h.closes.size() == 1 && h.closes[0] == CloseReason::ProtocolError);
  CHECK(h.AllBuffersZero());
  CHECK(h.core.OpenRequest(h.Options("GET", "/c")).result == LinkResult::Failed);
  h.core.Close();  // idempotent
  CHECK(h.closes.size() == 1);
  CHECK(h.core.Poll() == LinkState::Closed);
}

TEST(link_masked_server_frame_rejected) {
  Harness h;
  REQUIRE(h.Connect());
  h.server.SendWs(0x2, Str("abc"), true, true);
  h.Pump();
  CHECK(h.core.close_reason() == CloseReason::ProtocolError);
}

TEST(link_malformed_noise_payloads) {
  {
    Harness h;
    REQUIRE(h.Connect());
    h.server.SendWs(0x2, Bytes(40, 0xAB));  // not sealed with the session key
    h.Pump();
    CHECK(h.core.close_reason() == CloseReason::ProtocolError);
    CHECK(h.AllBuffersZero());
  }
  {
    Harness h;
    REQUIRE(h.Connect());
    h.server.SendSealedGarbage(Bytes{0xFF, 0xFF, 0xFF});  // authentic, not a frame
    h.Pump();
    CHECK(h.core.close_reason() == CloseReason::ProtocolError);
  }
  {
    Harness h;
    REQUIRE(h.Connect());
    h.server.SendWs(0x2, Bytes(10, 0));  // shorter than an AEAD tag
    h.Pump();
    CHECK(h.core.close_reason() == CloseReason::ProtocolError);
  }
}

TEST(link_oversize_ws_frame) {
  Harness h;
  REQUIRE(h.Connect());
  h.server.SendWs(0x2, Bytes(gl::kMaxInboundWsPayload + 1, 0));
  h.Pump();
  CHECK(h.core.close_reason() == CloseReason::FrameTooLarge);
  CHECK(h.core.stats().last_ws_error == static_cast<uint8_t>(gl::WsReceiver::Error::MessageTooLarge));
  CHECK(h.core.stats().too_large_where == static_cast<uint8_t>(gl::TooLargeWhere::WebSocketMessage));
  CHECK(h.core.stats().too_large_bytes == gl::kMaxInboundWsPayload + 1);
}

// ---- The GIGA's large-receive profile (GigaNetwork): WebSocket messages up
// to the Noise ceiling, service messages up to a whole 512 KiB avatar file.

BufferSizes LargeReceive(size_t reassembly) {
  BufferSizes s;
  s.ws_rx = gl::kMaxInboundWsPayloadCeiling;
  s.transport = gl::kMaxInboundWsPayloadCeiling - 16;
  s.reassembly = reassembly;
  return s;
}

TEST(link_large_single_frame_service_message) {
  // One response frame carrying a ~60 KB inline body: one WebSocket message
  // near the Noise ceiling, one transport frame, no reassembly.
  Harness h(LargeReceive(32 * 1024));
  h.limits.max_inbound_ws_payload = gl::kMaxInboundWsPayloadCeiling;
  REQUIRE(h.Connect());
  const int64_t id = h.Open(h.Options("GET", "/api/gadget/identity/avatar?x=1"));
  h.Pump();
  Bytes body(60000);
  for (size_t i = 0; i < body.size(); ++i) body[i] = static_cast<uint8_t>(i * 31u);
  h.server.SendResponse(id, 200, {{"content-type", "image/webp"}}, body, true);
  h.Pump();
  CHECK(h.core.state() == LinkState::Established);
  Bytes got;
  for (const Recorded* e : h.EventsFor(id)) got.insert(got.end(), e->data.begin(), e->data.end());
  CHECK(got == body);
  CHECK(h.DoneCount(id) == 1 && h.EventsFor(id).back()->end == RequestEnd::Complete);
  CHECK(h.core.stats().max_ws_message_rx > 60000 && h.core.stats().max_ws_message_rx <= gl::kMaxInboundWsPayloadCeiling);
  CHECK(h.core.stats().max_service_message_rx > 60000);
}

TEST(link_large_body_chunk_split_over_transport_frames) {
  // One BodyChunk service frame carrying a whole 512 KiB file: the server's
  // framer splits it into ~64 KiB transport frames (each one WebSocket
  // message); the client reassembles the whole service message.
  constexpr size_t kFile = 512u * 1024u;
  Harness h(LargeReceive(kFile + 16u * 1024u));
  h.limits.max_inbound_ws_payload = gl::kMaxInboundWsPayloadCeiling;
  REQUIRE(h.Connect());
  gl::RequestOptions o = h.Options("GET", "/api/gadget/identity/avatar?x=1");
  o.max_response_body = kFile;
  const int64_t id = h.Open(o);
  h.Pump();
  h.server.SendResponse(id, 200, {{"content-length", "524288"}}, {}, false);
  h.Pump();
  Bytes body(kFile);
  for (size_t i = 0; i < body.size(); ++i) body[i] = static_cast<uint8_t>((i * 131u) >> 3);
  h.server.SendBody(id, body, true);
  h.Pump();
  CHECK(h.core.state() == LinkState::Established);
  Bytes got;
  for (const Recorded* e : h.EventsFor(id)) got.insert(got.end(), e->data.begin(), e->data.end());
  CHECK(got.size() == kFile && got == body);
  CHECK(h.DoneCount(id) == 1 && h.EventsFor(id).back()->end == RequestEnd::Complete);
  CHECK(h.core.stats().max_service_message_rx > kFile);
  CHECK(h.core.stats().max_ws_message_rx <= gl::kMaxInboundWsPayloadCeiling);
}

TEST(link_split_service_message_over_reassembly_fails_closed) {
  constexpr size_t kReassembly = 128u * 1024u;
  Harness h(LargeReceive(kReassembly));
  h.limits.max_inbound_ws_payload = gl::kMaxInboundWsPayloadCeiling;
  REQUIRE(h.Connect());
  const int64_t id = h.Open(h.Options("GET", "/a"));
  h.Pump();
  h.server.SendResponse(id, 200, {}, {}, false);
  h.Pump();
  h.server.SendBody(id, Bytes(200000, 5), true);
  h.Pump();
  CHECK(h.core.close_reason() == CloseReason::FrameTooLarge);
  CHECK(h.core.stats().too_large_where == static_cast<uint8_t>(gl::TooLargeWhere::Reassembly));
  CHECK(h.core.stats().too_large_bytes > kReassembly && h.core.stats().too_large_bytes < 200000 + 1024);
  CHECK(h.DoneCount(id) == 1 && h.EventsFor(id).back()->end == RequestEnd::SessionClosed);
  CHECK(h.AllBuffersZero());
}

TEST(link_default_profile_refuses_server_sized_frames) {
  // What the device saw: the default 12 KiB profile against a server that
  // sends full-size transport frames ends the session, now with the reason.
  Harness h;
  REQUIRE(h.Connect());
  const int64_t id = h.Open(h.Options("GET", "/a"));
  h.Pump();
  h.server.SendResponse(id, 200, {}, {}, false);
  h.Pump();
  h.server.SendBody(id, Bytes(167936, 1), true);
  h.Pump();
  CHECK(h.core.close_reason() == CloseReason::FrameTooLarge);
  CHECK(h.core.stats().too_large_where == static_cast<uint8_t>(gl::TooLargeWhere::WebSocketMessage));
  CHECK(h.core.stats().too_large_bytes > gl::kMaxInboundWsPayload &&
        h.core.stats().too_large_bytes <= gl::kMaxInboundWsPayloadCeiling);
}

TEST(link_lower_inbound_limit_is_enforced) {
  Harness h;
  h.limits.max_inbound_ws_payload = 1024;
  REQUIRE(h.Connect());
  const int64_t id = h.Open(h.Options("GET", "/a"));
  h.Pump();
  h.server.SendResponse(id, 200, {}, Bytes(1100, 7), true);
  h.Pump();
  CHECK(h.core.close_reason() == CloseReason::FrameTooLarge);
  CHECK(h.DoneCount(id) == 1 && h.EventsFor(id).back()->end == RequestEnd::SessionClosed);
}

TEST(link_multi_frame_inbound_message) {
  Harness h;
  REQUIRE(h.Connect());
  const int64_t id = h.Open(h.Options("GET", "/a"));
  h.Pump();
  Bytes body(3000);
  for (size_t i = 0; i < body.size(); ++i) body[i] = static_cast<uint8_t>(i);
  nc::ServiceFrameView f;
  f.stream_id = id;
  f.kind = nc::ServiceFrameKind::Response;
  f.response.status = 200;
  f.response.body = nc::ConstByteSpan(body.data(), body.size());
  f.response.end_body = true;
  h.server.SendFrameSplit(f, 1000);
  h.Pump();
  auto ev = h.EventsFor(id);
  REQUIRE(ev.size() == 2);
  CHECK(ev[0]->data == body);
  CHECK(ev[1]->end == RequestEnd::Complete);
}

TEST(link_multi_frame_over_reassembly_bound) {
  BufferSizes s;
  s.reassembly = 2000;
  Harness h(s);
  REQUIRE(h.Connect());
  const int64_t id = h.Open(h.Options("GET", "/a"));
  h.Pump();
  Bytes body(3000, 9);
  nc::ServiceFrameView f;
  f.stream_id = id;
  f.kind = nc::ServiceFrameKind::Response;
  f.response.status = 200;
  f.response.body = nc::ConstByteSpan(body.data(), body.size());
  f.response.end_body = true;
  h.server.SendFrameSplit(f, 1000);
  h.Pump();
  CHECK(h.core.close_reason() == CloseReason::FrameTooLarge);
  CHECK(h.AllBuffersZero());
}

TEST(link_too_many_headers) {
  Harness h;
  REQUIRE(h.Connect());
  const int64_t id = h.Open(h.Options("GET", "/a"));
  h.Pump();
  std::vector<std::pair<std::string, std::string>> many;
  for (size_t i = 0; i <= gl::kMaxResponseHeaders; ++i) many.emplace_back("h" + std::to_string(i), "v");
  h.server.SendResponse(id, 200, many, {}, true);
  h.Pump();
  CHECK(h.core.close_reason() == CloseReason::FrameTooLarge);
}

TEST(link_disconnects) {
  {
    Harness h;
    REQUIRE(h.Connect());
    const int64_t id = h.Open(h.Options("GET", "/a"));
    h.Pump();
    h.io.read_closed = true;
    h.Pump();
    CHECK(h.core.close_reason() == CloseReason::PeerClosed);
    CHECK(h.DoneCount(id) == 1 && h.EventsFor(id).back()->end == RequestEnd::SessionClosed);
    CHECK(h.AllBuffersZero());
  }
  {
    Harness h;
    REQUIRE(h.Connect());
    h.io.read_error = true;
    h.core.Poll();
    CHECK(h.core.close_reason() == CloseReason::IoError);
  }
  {
    Harness h;
    REQUIRE(h.Connect());
    h.io.write_error = true;
    CHECK(h.Open(h.Options("GET", "/a")) != 0);
    h.core.Poll();
    CHECK(h.core.close_reason() == CloseReason::IoError);
    CHECK(h.events.size() == 1 && h.events[0].end == RequestEnd::SessionClosed);
  }
  {
    Harness h;
    REQUIRE(h.core.Begin(h.io, h.bufs, h.limits, h.cbs) == LinkResult::Ok);
    h.io.write_closed = true;
    h.core.Poll();
    CHECK(h.core.close_reason() == CloseReason::PeerClosed);
    CHECK(h.established == 0);
  }
}

TEST(link_write_stall) {
  Harness h;
  REQUIRE(h.Connect());
  h.io.write_block = true;
  REQUIRE(h.Open(h.Options("GET", "/a")) != 0);
  h.core.Poll();
  h.clock.now += h.limits.write_stall_timeout_ms - 1;
  h.server.SendWs(0xA, Bytes());  // inbound keeps flowing; writes do not
  h.core.Poll();
  CHECK(h.core.IsEstablished());
  h.clock.now += 1;
  h.core.Poll();
  CHECK(h.core.close_reason() == CloseReason::WriteStall);
}

TEST(link_ws_close_from_server_is_echoed) {
  Harness h;
  REQUIRE(h.Connect());
  h.server.SendWs(0x8, Bytes{0x03, 0xE9, 'g', 'o'});
  h.Pump();
  CHECK(h.core.close_reason() == CloseReason::PeerClosed);
  h.server.Process();
  REQUIRE(!h.server.ws_frames.empty());
  const ClientWsFrame& last = h.server.ws_frames.back();
  CHECK(last.opcode == 0x8 && last.masked);
  CHECK(last.payload == (Bytes{0x03, 0xE9}));
}

TEST(link_ping_pong_keepalive_and_idle) {
  Harness h;
  REQUIRE(h.Connect());
  h.server.SendWs(0x9, Str("hi"));
  h.Pump();
  REQUIRE(!h.server.ws_frames.empty());
  CHECK(h.server.ws_frames.back().opcode == 0xA);
  CHECK(h.server.ws_frames.back().payload == Str("hi"));
  CHECK(h.server.ws_frames.back().masked);
  CHECK(h.core.stats().pings_rx == 1);

  const size_t before = h.server.ws_frames.size();
  h.clock.now += h.limits.keepalive_interval_ms;
  h.Pump();
  REQUIRE(h.server.ws_frames.size() == before + 1);
  CHECK(h.server.ws_frames.back().opcode == 0x9);
  CHECK(h.core.stats().pings_tx == 1);
  CHECK(h.core.stats().pongs_rx == 1);  // the server's auto pong

  h.server.auto_pong = false;
  h.clock.now += h.limits.rx_idle_timeout_ms;
  h.Pump();
  CHECK(h.core.close_reason() == CloseReason::RxIdleTimeout);
}

TEST(link_close_local_and_reuse) {
  Harness h;
  REQUIRE(h.ConnectWithControl());
  const int64_t id = h.Open(h.Options("GET", "/a"));
  h.Pump();
  h.core.Close();
  CHECK(h.core.close_reason() == CloseReason::LocalClose);
  CHECK(h.DoneCount(id) == 1);
  CHECK(h.closes.size() == 1);
  CHECK(h.AllBuffersZero());
  // A new connection on the same core and buffers.
  FakeStream io2;
  TestServer server2(io2);
  REQUIRE(h.core.Begin(io2, h.bufs, h.limits, h.cbs) == LinkResult::Ok);
  for (int i = 0; i < 100; ++i) {
    h.core.Poll();
    server2.Process();
  }
  CHECK(h.core.IsEstablished());
  CHECK(h.established == 2);
  CHECK(h.core.control_state() == ControlState::None);
  CHECK(h.core.Cancel(id) == LinkResult::NoStream);
}

}  // namespace giga::test
