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

#include "test_support.h"

#include <algorithm>
#include <cstring>

namespace giga::test {

int g_failures = 0;
const char* g_test = "";

Bytes Hex(const char* s) {
  Bytes out;
  for (size_t i = 0; s[i] && s[i + 1]; i += 2) {
    auto nib = [](char c) -> uint8_t {
      return static_cast<uint8_t>(c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10);
    };
    out.push_back(static_cast<uint8_t>(nib(s[i]) << 4 | nib(s[i + 1])));
  }
  return out;
}

Bytes Str(const std::string& s) { return Bytes(s.begin(), s.end()); }

// ---- FakeStream -------------------------------------------------------------------

gl::IoStatus FakeStream::Write(nc::ConstByteSpan data, size_t& written) {
  written = 0;
  ++writes;
  if (write_error) return gl::IoStatus::Error;
  if (write_closed) return gl::IoStatus::Closed;
  if (write_block) return gl::IoStatus::WouldBlock;
  const size_t n = std::min(data.size(), max_write);
  to_server.insert(to_server.end(), data.data(), data.data() + n);
  written = n;
  return gl::IoStatus::Ok;
}

gl::IoStatus FakeStream::Read(nc::ByteSpan out, size_t& read) {
  read = 0;
  ++reads;
  if (read_error) return gl::IoStatus::Error;
  if (to_client.empty()) {
    return read_closed ? gl::IoStatus::Closed : gl::IoStatus::WouldBlock;
  }
  if (read_block) return gl::IoStatus::WouldBlock;
  const size_t n = std::min({out.size(), max_read, to_client.size()});
  std::memcpy(out.data(), to_client.data(), n);
  to_client.erase(to_client.begin(), to_client.begin() + static_cast<long>(n));
  read = n;
  return gl::IoStatus::Ok;
}

// ---- Symmetric ----------------------------------------------------------------------

Symmetric::Symmetric(nc::CryptoBackend& backend) : b(backend) {
  const char name[] = "Noise_XX_25519_AESGCM_SHA256";
  std::memcpy(h.data(), name, sizeof(name) - 1);
  ck = h;
}

void Symmetric::MixHash(const Bytes& data) {
  Key out{};
  ok = ok && b.Sha256Concat(nc::ConstByteSpan(h), nc::ConstByteSpan(data.data(), data.size()),
                            nc::ByteSpan(out)).ok();
  h = out;
}

void Symmetric::MixKey(const Key& ikm) {
  Key nextCk{}, tempK{};
  std::array<nc::ByteSpan, 2> outs = {{nc::ByteSpan(nextCk), nc::ByteSpan(tempK)}};
  ok = ok && b.HkdfSha256(nc::ConstByteSpan(ck), nc::ConstByteSpan(ikm), nc::ConstByteSpan(),
                          nc::Span<nc::ByteSpan>(outs)).ok();
  ck = nextCk;
  k = tempK;
  hasKey = true;
  n = 0;
}

std::array<uint8_t, 12> Symmetric::Nonce(uint64_t n) {
  std::array<uint8_t, 12> out{};
  for (int i = 0; i < 8; i++) {
    out[static_cast<size_t>(4 + i)] = static_cast<uint8_t>(n >> (56 - 8 * i));
  }
  return out;
}

Bytes Symmetric::EncryptAndHash(const Bytes& pt) {
  Bytes ct = pt;
  if (hasKey) {
    ct.assign(pt.size() + 16, 0);
    ok = ok && b.Aes256GcmSeal(nc::ConstByteSpan(k), nc::ConstByteSpan(Nonce(n++)), nc::ConstByteSpan(h),
                               nc::ConstByteSpan(pt.data(), pt.size()),
                               nc::ByteSpan(ct.data(), ct.size())).ok();
  }
  MixHash(ct);
  return ct;
}

Bytes Symmetric::DecryptAndHash(const Bytes& ct) {
  Bytes pt = ct;
  if (hasKey) {
    if (ct.size() < 16) {
      ok = false;
      return {};
    }
    pt.assign(ct.size() - 16, 0);
    ok = ok && b.Aes256GcmOpen(nc::ConstByteSpan(k), nc::ConstByteSpan(Nonce(n++)), nc::ConstByteSpan(h),
                               nc::ConstByteSpan(ct.data(), ct.size()),
                               nc::ByteSpan(pt.data(), pt.size())).ok();
  }
  MixHash(ct);
  return pt;
}

void Symmetric::Split(Key& c1, Key& c2) {
  std::array<nc::ByteSpan, 2> outs = {{nc::ByteSpan(c1), nc::ByteSpan(c2)}};
  ok = ok && b.HkdfSha256(nc::ConstByteSpan(ck), nc::ConstByteSpan(), nc::ConstByteSpan(),
                          nc::Span<nc::ByteSpan>(outs)).ok();
}

Key Dh(nc::CryptoBackend& b, const Key& priv, const Key& pub, bool& ok) {
  Key out{};
  ok = ok && b.X25519Dh(nc::ConstByteSpan(priv), nc::ConstByteSpan(pub), nc::ByteSpan(out)).ok();
  return out;
}

Key Pub(nc::CryptoBackend& b, const Key& priv, bool& ok) {
  Key out{};
  ok = ok && b.X25519PublicFromPrivate(nc::ConstByteSpan(priv), nc::ByteSpan(out)).ok();
  return out;
}

// ---- TestServer ---------------------------------------------------------------------

TestServer::TestServer(FakeStream& io)
    : io_(io), sym_(crypto_), inFramer_(&crypto_), outFramer_(&crypto_), reassembly_(1u << 20) {
  bool ok = true;
  ok = crypto_.X25519GenerateKeypair(nc::ByteSpan(re_), nc::ByteSpan(rePub_)).ok() && ok;
  ok = crypto_.X25519GenerateKeypair(nc::ByteSpan(rs_), nc::ByteSpan(rsPub_)).ok() && ok;
  if (!ok) {
    ++decode_failures;
  }
  sym_.MixHash(Bytes());  // the empty prologue, as InitiatorHandshake mixes it
}

bool TestServer::ParseClientFrame(ClientWsFrame& out) {
  const Bytes& in = io_.to_server;
  if (in.size() < 2) return false;
  size_t at = 2;
  uint64_t len = in[1] & 0x7Fu;
  if (len == 126) {
    if (in.size() < 4) return false;
    len = static_cast<uint64_t>(in[2]) << 8 | in[3];
    at = 4;
  } else if (len == 127) {
    if (in.size() < 10) return false;
    len = 0;
    for (int i = 0; i < 8; ++i) len = len << 8 | in[static_cast<size_t>(2 + i)];
    at = 10;
  }
  out.masked = (in[1] & 0x80u) != 0;
  if (out.masked) {
    if (in.size() < at + 4) return false;
    std::memcpy(out.mask, in.data() + at, 4);
    at += 4;
  }
  if (in.size() < at + len) return false;
  out.fin = (in[0] & 0x80u) != 0;
  out.opcode = in[0] & 0x0Fu;
  out.payload.assign(in.begin() + static_cast<long>(at), in.begin() + static_cast<long>(at + len));
  if (out.masked) {
    for (size_t i = 0; i < out.payload.size(); ++i) out.payload[i] ^= out.mask[i & 3];
  } else {
    ++client_frame_violations;  // RFC 6455 5.1: every client frame is masked
  }
  io_.to_server.erase(io_.to_server.begin(), io_.to_server.begin() + static_cast<long>(at + len));
  return true;
}

void TestServer::Process() {
  ClientWsFrame f;
  while (ParseClientFrame(f)) {
    ws_frames.push_back(f);
    if (!f.fin) ++client_frame_violations;  // the core never fragments
    switch (f.opcode) {
      case 0x2:
        OnBinary(f.payload);
        break;
      case 0x9:
        if (auto_pong) SendWs(0xA, f.payload);
        break;
      case 0xA:
      case 0x8:
        break;
      default:
        ++client_frame_violations;
    }
  }
}

void TestServer::OnBinary(const Bytes& payload) {
  if (stage_ == 0) {  // msg1: -> e
    if (payload.size() != 32) {
      ++decode_failures;
      return;
    }
    std::memcpy(ie_.data(), payload.data(), 32);
    sym_.MixHash(payload);
    (void)sym_.DecryptAndHash(Bytes());  // empty payload, no key yet
    // msg2: <- e, ee, s, es, payload
    bool ok = true;
    Bytes m2(rePub_.begin(), rePub_.end());
    sym_.MixHash(m2);
    sym_.MixKey(Dh(crypto_, re_, ie_, ok));
    Bytes s = sym_.EncryptAndHash(Bytes(rsPub_.begin(), rsPub_.end()));
    sym_.MixKey(Dh(crypto_, rs_, ie_, ok));
    Bytes p = sym_.EncryptAndHash(Bytes(msg2_payload, 0x5A));
    m2.insert(m2.end(), s.begin(), s.end());
    m2.insert(m2.end(), p.begin(), p.end());
    if (!ok || !sym_.ok) ++decode_failures;
    if (corrupt_msg2) m2[40] ^= 0x01;  // inside the encrypted static key
    SendWs(0x2, m2);
    stage_ = 1;
    return;
  }
  if (stage_ == 1) {  // msg3: -> s, se, payload
    if (payload.size() < 64) {
      ++decode_failures;
      return;
    }
    bool ok = true;
    Bytes isCt(payload.begin(), payload.begin() + 48);
    Bytes is = sym_.DecryptAndHash(isCt);
    if (is.size() != 32) {
      ++decode_failures;
      return;
    }
    Key isKey{};
    std::memcpy(isKey.data(), is.data(), 32);
    sym_.MixKey(Dh(crypto_, re_, isKey, ok));
    Bytes p = sym_.DecryptAndHash(Bytes(payload.begin() + 48, payload.end()));
    if (!ok || !sym_.ok) {
      ++decode_failures;
      return;
    }
    msg3_payload_len = p.size();
    Key c1{}, c2{};
    sym_.Split(c1, c2);
    transport_.emplace(crypto_, nc::ConstByteSpan(c2), nc::ConstByteSpan(c1));
    stage_ = 2;
    return;
  }
  // Established: one encrypted transport frame.
  Bytes plain(payload.size());
  nc::StatusWithSize open = transport_->Open(nc::ConstByteSpan(payload.data(), payload.size()),
                                             nc::ByteSpan(plain.data(), plain.size()));
  if (!open.ok()) {
    ++decode_failures;
    return;
  }
  nc::ConstByteSpan message;
  nc::InboundFrameResult fr = inFramer_.DecodeInboundFrame(
      nc::ConstByteSpan(plain.data(), open.size()), nc::ByteSpan(reassembly_.data(), reassembly_.size()),
      message);
  if (fr.frame_status == nc::InboundFrameStatus::NeedMore && fr.status.ok()) return;
  if (fr.frame_status != nc::InboundFrameStatus::Complete) {
    ++decode_failures;
    return;
  }
  nc::DecodedServiceRequestEnvelope env;
  if (!nc::DecodeServiceRequestEnvelopeDetailed(message, env).ok()) {
    ++decode_failures;
    return;
  }
  nc::HeaderView hv[32];
  nc::DecodedServiceFrame frame;
  if (!nc::DecodeServiceFrameDetailed(env.payload, nc::Span<nc::HeaderView>(hv, 32), frame).ok()) {
    ++decode_failures;
    return;
  }
  ServerSeen s;
  s.service = env.service;
  s.stream_id = frame.stream_id;
  s.kind = frame.kind;
  switch (frame.kind) {
    case nc::ServiceFrameKind::Request:
      s.verb.assign(frame.request.verb.data(), frame.request.verb.size());
      s.path.assign(frame.request.path.data(), frame.request.path.size());
      for (size_t i = 0; i < frame.request.headers.size(); ++i) {
        const auto& h = frame.request.headers[i];
        s.headers.emplace_back(std::string(h.key.data(), h.key.size()),
                               std::string(h.value.data(), h.value.size()));
      }
      s.data.assign(frame.request.body.data(), frame.request.body.data() + frame.request.body.size());
      s.end_body = frame.request.end_body;
      break;
    case nc::ServiceFrameKind::BodyChunk:
      s.data.assign(frame.body_chunk.data.data(), frame.body_chunk.data.data() + frame.body_chunk.data.size());
      s.end_body = frame.body_chunk.end_body;
      break;
    case nc::ServiceFrameKind::Reset:
      s.reset_code = frame.reset.code;
      s.reset_reason.assign(frame.reset.reason.data(), frame.reset.reason.size());
      break;
    default:
      ++decode_failures;
      return;
  }
  seen.push_back(std::move(s));
}

void TestServer::SendWs(uint8_t opcode, const Bytes& payload, bool fin, bool masked) {
  Bytes f;
  f.push_back(static_cast<uint8_t>((fin ? 0x80 : 0x00) | opcode));
  const uint8_t m = masked ? 0x80 : 0x00;
  if (payload.size() <= 125) {
    f.push_back(static_cast<uint8_t>(m | payload.size()));
  } else if (payload.size() <= 0xFFFF) {
    f.push_back(static_cast<uint8_t>(m | 126));
    f.push_back(static_cast<uint8_t>(payload.size() >> 8));
    f.push_back(static_cast<uint8_t>(payload.size()));
  } else {
    f.push_back(static_cast<uint8_t>(m | 127));
    for (int i = 0; i < 8; ++i) f.push_back(static_cast<uint8_t>(static_cast<uint64_t>(payload.size()) >> (56 - 8 * i)));
  }
  Bytes body = payload;
  if (masked) {
    const uint8_t key[4] = {1, 2, 3, 4};
    f.insert(f.end(), key, key + 4);
    for (size_t i = 0; i < body.size(); ++i) body[i] ^= key[i & 3];
  }
  f.insert(f.end(), body.begin(), body.end());
  SendRaw(f);
}

void TestServer::SendFrame(const nc::ServiceFrameView& frame) {
  Bytes svc(nc::EncodedServiceFrameSize(frame) + 16);
  nc::StatusWithSize s = nc::EncodeServiceFrame(frame, nc::ByteSpan(svc.data(), svc.size()));
  Bytes env(s.size() + 32);
  nc::StatusWithSize e = nc::EncodeServiceResponseEnvelope(nc::ConstByteSpan(svc.data(), s.size()),
                                                           nc::ByteSpan(env.data(), env.size()));
  if (!s.ok() || !e.ok() ||
      !outFramer_.StartOutboundMessage(nc::ConstByteSpan(env.data(), e.size())).ok()) {
    ++decode_failures;
    return;
  }
  while (outFramer_.HasOutboundMessage()) {
    Bytes tf(e.size() + 64);
    nc::StatusWithSize t = outFramer_.EncodeNextOutboundFrame(nc::ByteSpan(tf.data(), tf.size()));
    Bytes ct(t.size() + 16);
    nc::StatusWithSize c = transport_->Seal(nc::ConstByteSpan(tf.data(), t.size()), nc::ByteSpan(ct.data(), ct.size()));
    if (!t.ok() || !c.ok()) {
      ++decode_failures;
      return;
    }
    ct.resize(c.size());
    SendWs(0x2, ct);
  }
}

void TestServer::SendFrameSplit(const nc::ServiceFrameView& frame, size_t chunk) {
  Bytes svc(nc::EncodedServiceFrameSize(frame) + 16);
  nc::StatusWithSize s = nc::EncodeServiceFrame(frame, nc::ByteSpan(svc.data(), svc.size()));
  Bytes env(s.size() + 32);
  nc::StatusWithSize e = nc::EncodeServiceResponseEnvelope(nc::ConstByteSpan(svc.data(), s.size()),
                                                           nc::ByteSpan(env.data(), env.size()));
  if (!s.ok() || !e.ok() || chunk == 0) {
    ++decode_failures;
    return;
  }
  const uint32_t total = static_cast<uint32_t>((e.size() + chunk - 1) / chunk);
  const uint64_t id = 0x1234567890ABCDEFull;
  for (uint32_t i = 0; i < total; ++i) {
    const size_t off = i * chunk;
    const size_t n = std::min(chunk, e.size() - off);
    nc::TransportFrameView tv{id, i, total, nc::ConstByteSpan(env.data() + off, n)};
    Bytes tf(nc::EncodedTransportFrameSize(tv));
    nc::StatusWithSize t = nc::EncodeTransportFrame(tv, nc::ByteSpan(tf.data(), tf.size()));
    Bytes ct(t.size() + 16);
    nc::StatusWithSize c = transport_->Seal(nc::ConstByteSpan(tf.data(), t.size()), nc::ByteSpan(ct.data(), ct.size()));
    if (!t.ok() || !c.ok()) {
      ++decode_failures;
      return;
    }
    SendWs(0x2, ct);
  }
}

void TestServer::SendResponse(int64_t stream, int32_t status,
                              const std::vector<std::pair<std::string, std::string>>& headers,
                              const Bytes& body, bool end) {
  std::vector<nc::HeaderView> hv;
  for (const auto& h : headers) hv.push_back({nc::StringView(h.first), nc::StringView(h.second)});
  nc::ServiceFrameView f;
  f.stream_id = stream;
  f.kind = nc::ServiceFrameKind::Response;
  f.response.status = status;
  f.response.headers = nc::Span<const nc::HeaderView>(hv.data(), hv.size());
  f.response.body = nc::ConstByteSpan(body.data(), body.size());
  f.response.end_body = end;
  SendFrame(f);
}

void TestServer::SendBody(int64_t stream, const Bytes& data, bool end) {
  nc::ServiceFrameView f;
  f.stream_id = stream;
  f.kind = nc::ServiceFrameKind::BodyChunk;
  f.body_chunk.data = nc::ConstByteSpan(data.data(), data.size());
  f.body_chunk.end_body = end;
  SendFrame(f);
}

void TestServer::SendReset(int64_t stream, nc::ResetCode code) {
  nc::ServiceFrameView f;
  f.stream_id = stream;
  f.kind = nc::ServiceFrameKind::Reset;
  f.reset.code = code;
  f.reset.reason = nc::StringView("server");
  SendFrame(f);
}

void TestServer::SendSealedGarbage(const Bytes& plaintext) {
  Bytes ct(plaintext.size() + 16);
  nc::StatusWithSize c = transport_->Seal(nc::ConstByteSpan(plaintext.data(), plaintext.size()),
                                          nc::ByteSpan(ct.data(), ct.size()));
  if (!c.ok()) {
    ++decode_failures;
    return;
  }
  SendWs(0x2, ct);
}

Bytes TestServer::Framed(const std::string& json) {
  Bytes out(4);
  const uint32_t n = static_cast<uint32_t>(json.size());
  out[0] = static_cast<uint8_t>(n);
  out[1] = static_cast<uint8_t>(n >> 8);
  out[2] = static_cast<uint8_t>(n >> 16);
  out[3] = static_cast<uint8_t>(n >> 24);
  out.insert(out.end(), json.begin(), json.end());
  return out;
}

std::vector<std::string> TestServer::ControlMessagesSent() const {
  Bytes stream;
  for (const auto& s : seen) {
    if (s.stream_id == gl::kControlStreamId && s.kind == nc::ServiceFrameKind::BodyChunk) {
      stream.insert(stream.end(), s.data.begin(), s.data.end());
    }
  }
  std::vector<std::string> out;
  size_t at = 0;
  while (at + 4 <= stream.size()) {
    const uint32_t n = static_cast<uint32_t>(stream[at]) | static_cast<uint32_t>(stream[at + 1]) << 8 |
        static_cast<uint32_t>(stream[at + 2]) << 16 | static_cast<uint32_t>(stream[at + 3]) << 24;
    if (at + 4 + n > stream.size()) break;
    out.emplace_back(stream.begin() + static_cast<long>(at + 4), stream.begin() + static_cast<long>(at + 4 + n));
    at += 4 + n;
  }
  return out;
}

const ServerSeen* TestServer::FindRequest(int64_t stream) const {
  for (const auto& s : seen) {
    if (s.stream_id == stream && s.kind == nc::ServiceFrameKind::Request) return &s;
  }
  return nullptr;
}

size_t TestServer::CountKind(int64_t stream, nc::ServiceFrameKind kind) const {
  size_t n = 0;
  for (const auto& s : seen) n += (s.stream_id == stream && s.kind == kind) ? 1 : 0;
  return n;
}

}  // namespace giga::test
