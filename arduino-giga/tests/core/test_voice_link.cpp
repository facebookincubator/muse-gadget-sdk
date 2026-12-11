/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// A whole voice-note turn end to end: the voice client and its LinkCore
// transport on a real Noise session with the test server (GigaNetwork's
// buffer profile), checking the service frames the server receives
// (ServiceType::Daemon, /chat/stream note, /chat/subscribe) and the reply.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "test_registry.h"
#include "test_support.h"
#include "voice/giga_voice.h"
#include "voice/giga_voice_link_transport.h"

namespace gv = giga::voice;
using namespace giga::test;

namespace {

uint64_t Rand() { return 0x1122334455667788ull; }

struct VoiceRig {
  VoiceRig() : server(io), core(crypto, clock), transport(core, &Rand) {
    const size_t s[8] = {16448, 65535, 65519, 540672, 12288, 12352, 8200, 32768};
    for (int i = 0; i < 8; ++i) mem[i].assign(s[i], 0);
    bufs.ws_tx = Span(0);
    bufs.ws_rx = Span(1);
    bufs.transport_scratch = Span(2);
    bufs.reassembly = Span(3);
    bufs.svc_scratch = Span(4);
    bufs.env_scratch = Span(5);
    bufs.control_tx = Span(6);
    bufs.control_rx = Span(7);
    limits.max_inbound_ws_payload = gl::kMaxInboundWsPayloadCeiling;
    ringMem.resize(gv::kRingBytes);
    (void)ring.Init(ringMem.data(), ringMem.size());
    vmem.resize(gv::Client::kMemory);
    gv::Memory m;
    m.stage = vmem.data();
    m.chunk = reinterpret_cast<char*>(m.stage + gv::kWavHeader + gv::kStageBytes);
    m.ack = m.chunk + gv::kChunkBytes + 8;
    m.row = m.ack + gv::kAckMax + 1;
    client.Init(transport, ring, ctl, m);
    transport.SetClient(&client);
  }
  ~VoiceRig() { core.Close(); }
  nc::ByteSpan Span(int i) { return nc::ByteSpan(mem[i].data(), mem[i].size()); }
  // One worker iteration: LinkCore first (events into the client), then the client.
  void Iterate(uint64_t dt = 20) {
    now += dt;
    clock.now += dt;
    core.Poll();
    server.Process();
    core.Poll();
    client.Step(now, 3, core.IsEstablished(), "homelink-e2e001");
  }
  bool Connect() {
    gl::LinkCallbacks cbs;
    if (core.Begin(io, bufs, limits, cbs) != gl::LinkResult::Ok) return false;
    for (int i = 0; i < 200 && !core.IsEstablished(); ++i) {
      core.Poll();
      server.Process();
    }
    return core.IsEstablished();
  }
  std::vector<const ServerSeen*> Frames(int64_t id) const {
    std::vector<const ServerSeen*> out;
    for (const auto& f : server.seen) if (f.stream_id == id) out.push_back(&f);
    return out;
  }
  int64_t RequestFor(const char* path) const {
    for (const auto& f : server.seen) {
      if (f.kind == nc::ServiceFrameKind::Request && f.path == path) return f.stream_id;
    }
    return 0;
  }

  OpenSslBackend crypto;
  FakeClock clock;
  FakeStream io;
  TestServer server;
  gl::LinkCore core;
  gv::LinkTransport transport;
  std::vector<uint8_t> mem[8];
  gl::LinkBuffers bufs;
  gl::LinkLimits limits;
  std::vector<uint8_t> ringMem, vmem;
  gv::PcmRing ring;
  gv::Controls ctl;
  gv::Client client;
  uint64_t now{5000};
};

Bytes Unb64(const std::string& s) {
  Bytes out;
  uint32_t acc = 0;
  int bits = 0;
  for (char c : s) {
    int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52
          : c == '+' ? 62 : c == '/' ? 63 : -1;
    if (c == '=') break;
    if (v < 0) return {};
    acc = acc << 6 | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<uint8_t>(acc >> bits));
    }
  }
  return out;
}

Bytes Text(const std::string& s) { return Bytes(s.begin(), s.end()); }

}  // namespace

TEST(voice_note_turn_over_link_session) {
  VoiceRig r;
  REQUIRE(r.Connect());
  const size_t maxChunk = r.core.MaxBodyChunk();
  CHECK(maxChunk >= gv::kChunkBytes + 8);
  r.ctl.press.store(1);
  r.Iterate();
  Bytes pcm;
  for (int k = 0; k < 75; ++k) {  // 1.5 s, 20 ms at a time
    int16_t f[320];
    for (int i = 0; i < 320; ++i) f[i] = static_cast<int16_t>((k * 320 + i) * 13);
    REQUIRE(r.ring.Push(1, f, 320));
    pcm.insert(pcm.end(), reinterpret_cast<uint8_t*>(f), reinterpret_cast<uint8_t*>(f) + sizeof f);
    r.Iterate();
  }
  r.ctl.release.store(1);
  for (int i = 0; i < 20; ++i) r.Iterate();
  CHECK(r.client.view().phase == gv::Phase::Sending);

  const int64_t noteId = r.RequestFor("/chat/stream");
  const int64_t subId = r.RequestFor("/chat/subscribe");
  REQUIRE(noteId != 0 && subId != 0);
  auto note = r.Frames(noteId);
  CHECK(note[0]->service == nc::ServiceType::Daemon && note[0]->verb == "POST" && !note[0]->end_body);
  bool appId = false, json = false;
  for (const auto& h : note[0]->headers) {
    appId |= h.first == "x-app-id" && h.second == "hatch-web";
    json |= h.first == "Content-Type" && h.second == "application/json";
  }
  CHECK(appId && json);
  std::string body(note[0]->data.begin(), note[0]->data.end());
  for (size_t i = 1; i < note.size(); ++i) {
    CHECK(note[i]->kind == nc::ServiceFrameKind::BodyChunk && note[i]->data.size() <= maxChunk);
    body.append(note[i]->data.begin(), note[i]->data.end());
  }
  CHECK(note.back()->end_body);
  const std::string head = "{\"node_id\":\"homelink-e2e001\",\"message\":\"\",\"output_modality\":\"text\","
                           "\"device\":\"mcu-wearable\",\"items\":[{\"type\":\"file\",\"mime_type\":\"audio/wav\","
                           "\"filename\":\"voice_note.wav\",\"data_base64\":\"";
  REQUIRE(body.compare(0, head.size(), head) == 0 && body.compare(body.size() - 4, 4, "\"}]}") == 0);
  Bytes wav = Unb64(body.substr(head.size(), body.size() - head.size() - 4));
  CHECK(wav.size() == 44 + pcm.size() && std::equal(pcm.begin(), pcm.end(), wav.begin() + 44));
  auto sub = r.Frames(subId);
  CHECK(sub[0]->service == nc::ServiceType::Daemon && sub[0]->end_body && sub[0]->data == Text("{}"));
  // The subscription went up before the note's last chunk.
  size_t subAt = 0, lastAt = 0;
  for (size_t i = 0; i < r.server.seen.size(); ++i) {
    if (&r.server.seen[i] == sub[0]) subAt = i;
    if (&r.server.seen[i] == note.back()) lastAt = i;
  }
  CHECK(subAt < lastAt);

  r.server.SendResponse(noteId, 200, {{"content-type", "application/json"}},
                        Text("{\"result\":{\"message_id\":\"u-77\",\"reply_to_message_id\":\"\"}}"), true);
  r.server.SendResponse(subId, 200, {{"content-type", "application/x-ndjson"}}, {}, false);
  r.Iterate();
  CHECK(r.client.view().phase == gv::Phase::Waiting);
  r.server.SendBody(subId, Text("{\"type\":\"event\",\"seq\":1,\"event\":\"message.user\",\"payload\":"
                                "{\"message_id\":\"u-77\",\"content\":\"turn on the lights\\n[file:audio/wav x]\"}}\n"
                                "{\"type\":\"event\",\"seq\":2,\"event\":\"delta.message_start\",\"payload\":"
                                "{\"message_id\":\"a-1\",\"reply_to_message_id\":\"u-77\"}}\n{\"type\":\"event\",\"seq\""),
                    false);
  r.server.SendBody(subId, Text(":3,\"event\":\"delta.text_append\",\"payload\":{\"message_id\":\"a-1\","
                                "\"reply_to_message_id\":\"u-77\",\"text\":\"Lights are on.\"}}\n"),
                    false);
  r.Iterate();
  CHECK(std::string(r.client.view().heard) == "turn on the lights");
  CHECK(std::string(r.client.view().reply) == "Lights are on." && r.client.view().phase == gv::Phase::Replying);
  r.server.SendBody(subId, Text("{\"type\":\"event\",\"seq\":4,\"event\":\"delta.message_done\",\"payload\":"
                                "{\"message_id\":\"a-1\",\"reply_to_message_id\":\"u-77\"}}\n"),
                    false);
  for (int i = 0; i < 200 && r.client.view().phase != gv::Phase::Done; ++i) r.Iterate();
  CHECK(r.client.view().phase == gv::Phase::Done && std::string(r.client.view().reply) == "Lights are on.");
  r.Iterate();
  CHECK(r.server.CountKind(subId, nc::ServiceFrameKind::Reset) == 1);  // the subscription ends with the turn
  CHECK(r.core.IsEstablished() && r.server.decode_failures == 0);
}

TEST(voice_note_session_loss_fails_turn) {
  VoiceRig r;
  REQUIRE(r.Connect());
  r.ctl.press.store(1);
  r.Iterate();
  int16_t f[320] = {};
  REQUIRE(r.ring.Push(1, f, 320));
  r.Iterate();
  r.io.read_closed = true;  // the server goes away mid-note
  for (int i = 0; i < 10; ++i) r.Iterate();
  CHECK(r.client.view().phase == gv::Phase::Failed &&
        std::string(r.client.view().error) == "LOST CONNECTION TO MUSE");
}

namespace {
size_t EndsOf(const VoiceRig& r, int64_t id) {
  size_t n = 0;
  for (const auto& f : r.server.seen) n += f.stream_id == id && f.end_body ? 1 : 0;
  return n;
}
}  // namespace

TEST(voice_note_under_control_traffic_and_blocked_writes) {
  // The GIGA's session: control stream open with Gadget traffic, a socket
  // that accepts small writes and blocks every other poll, the ack sent in
  // the same server pass that sees the note's EOF.
  VoiceRig r;
  REQUIRE(r.Connect());
  REQUIRE(r.core.OpenControl(nc::StringView("/api/gadget/control"), {}) == gl::LinkResult::Ok);
  r.Iterate();
  r.server.SendResponse(gl::kControlStreamId, 200, {}, {}, false);
  r.Iterate();
  REQUIRE(r.core.control_state() == gl::ControlState::Open);
  r.io.max_write = 1500;
  int k = 0;
  auto tick = [&](uint64_t dt = 20) {
    r.io.write_block = (++k % 2) == 0;
    if (k % 5 == 0) {
      const char hb[] = "{\"type\":\"link.heartbeat\"}";
      (void)r.core.SendControlMessage(nc::ConstByteSpan(reinterpret_cast<const uint8_t*>(hb), sizeof hb - 1));
    }
    r.Iterate(dt);
    const int64_t note = r.RequestFor("/chat/stream");
    if (note && EndsOf(r, note) == 1 && !r.server.FindRequest(note + 1000)) {
      static int64_t acked = 0;
      if (acked != note) {
        acked = note;
        r.server.SendResponse(note, 200, {}, Text("{\"result\":{\"message_id\":\"u-9\"}}"), true);
      }
    }
  };
  r.ctl.press.store(1);
  tick();
  for (int f = 0; f < 150; ++f) {  // 3 s
    int16_t pcm[320];
    for (int i = 0; i < 320; ++i) pcm[i] = static_cast<int16_t>(f * 7 + i);
    REQUIRE(r.ring.Push(1, pcm, 320));
    tick();
  }
  r.ctl.release.store(1);
  for (int i = 0; i < 400 && r.client.view().phase != gv::Phase::Waiting; ++i) tick();
  gv::Diagnostics d = r.client.diagnostics(r.now);
  CHECK(r.client.view().phase == gv::Phase::Waiting && d.phase == d.view_phase);
  CHECK(d.final_sent && d.released && d.ack_parsed && d.note_http == 200 && d.final_attempts >= 1);
  const int64_t note = r.RequestFor("/chat/stream");
  const int64_t sub = r.RequestFor("/chat/subscribe");
  CHECK(EndsOf(r, note) == 1);  // the EOF went out exactly once
  r.server.SendResponse(sub, 200, {}, {}, false);
  r.server.SendBody(sub, Text("{\"type\":\"event\",\"seq\":1,\"event\":\"message.assistant\",\"payload\":"
                              "{\"message_id\":\"a-2\",\"reply_to_message_id\":\"u-9\",\"text\":\"Done.\"}}\n"),
                    false);
  for (int i = 0; i < 400 && r.client.view().phase != gv::Phase::Done; ++i) tick();
  CHECK(r.client.view().phase == gv::Phase::Done && std::string(r.client.view().reply) == "Done.");
  CHECK(r.core.IsEstablished() && r.server.decode_failures == 0);
}

TEST(voice_note_never_draining_socket_cannot_stay_talking) {
  VoiceRig r;
  REQUIRE(r.Connect());
  r.ctl.press.store(1);
  r.Iterate();
  int16_t pcm[320] = {};
  for (int f = 0; f < 50; ++f) {
    REQUIRE(r.ring.Push(1, pcm, 320));
    r.Iterate();
  }
  r.io.write_block = true;  // the socket stops taking bytes for good
  r.ctl.release.store(1);
  // The EOF may be queued in LinkCore (Sending) before its bytes reach the
  // wire; the session's write-stall deadline then ends it, and the turn.
  for (int i = 0; i < 2000 && r.client.view().phase != gv::Phase::Failed; ++i) r.Iterate();
  gv::Diagnostics d = r.client.diagnostics(r.now);
  std::printf("  diag phase=%s view=%s released=%d note_open=%d sub_open=%d pend=%d last=%d final=%d sends_ok=%u send_busy=%u sub_busy=%u prog_age=%llu rel_age=%llu turn_age=%llu link=%d err=%s\n",
              gv::PhaseName(d.phase), gv::PhaseName(d.view_phase), d.released, d.note_open, d.sub_open, d.chunk_pending,
              d.chunk_last, d.final_sent, d.sends_ok, d.send_busy, d.sub_busy, (unsigned long long)d.progress_age_ms,
              (unsigned long long)d.release_age_ms, (unsigned long long)d.turn_age_ms, (int)r.core.state(), r.client.view().error);
  CHECK(r.client.view().phase == gv::Phase::Failed);
  CHECK(d.phase == gv::Phase::Failed && d.view_phase == gv::Phase::Failed);
}
