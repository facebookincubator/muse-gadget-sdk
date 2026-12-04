/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// The worker's LinkCore clock (GigaMuse LatchedClock) against the real
// LinkCore and noise_core: a frame queued inside Poll() after the clock moved
// used to end the session as WriteStall at once. A deterministic stand-in
// backend is enough: the session never authenticates a peer here (only msg1
// and WebSocket control frames are exercised). Host only.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#include "GigaMuse.h"
#include "core/giga_link.h"

namespace gm = giga::muse;
namespace gl = giga::link;
namespace nc = musegadgets::noise::core;

namespace {
class StandInCrypto final : public nc::CryptoBackend {
 public:
  nc::Status Random(nc::ByteSpan out) noexcept override { Fill(out, 0x11); return nc::OkStatus(); }
  nc::Status X25519GenerateKeypair(nc::ByteSpan priv, nc::ByteSpan pub) noexcept override {
    Fill(priv, 0x22); Fill(pub, 0x33); return nc::OkStatus();
  }
  nc::Status X25519PublicFromPrivate(nc::ConstByteSpan, nc::ByteSpan pub) noexcept override { Fill(pub, 0x33); return nc::OkStatus(); }
  nc::Status X25519Dh(nc::ConstByteSpan, nc::ConstByteSpan, nc::ByteSpan out) noexcept override { Fill(out, 0x44); return nc::OkStatus(); }
  nc::Status Sha256(nc::ConstByteSpan, nc::ByteSpan d) noexcept override { Fill(d, 0x55); return nc::OkStatus(); }
  nc::Status Sha256Concat(nc::ConstByteSpan, nc::ConstByteSpan, nc::ByteSpan d) noexcept override { Fill(d, 0x66); return nc::OkStatus(); }
  nc::Status HkdfSha256(nc::ConstByteSpan, nc::ConstByteSpan, nc::ConstByteSpan, nc::Span<nc::ByteSpan> outs) noexcept override {
    for (size_t i = 0; i < outs.size(); ++i) Fill(outs[i], 0x77);
    return nc::OkStatus();
  }
  nc::Status Aes256GcmSeal(nc::ConstByteSpan, nc::ConstByteSpan, nc::ConstByteSpan, nc::ConstByteSpan p,
                           nc::ByteSpan out) noexcept override {
    if (out.size() != p.size() + 16) return nc::Status::InvalidArgument();
    if (p.size()) std::memcpy(out.data(), p.data(), p.size());
    std::memset(out.data() + p.size(), 0, 16);
    return nc::OkStatus();
  }
  nc::Status Aes256GcmOpen(nc::ConstByteSpan, nc::ConstByteSpan, nc::ConstByteSpan, nc::ConstByteSpan,
                           nc::ByteSpan) noexcept override { return nc::Status::Unauthenticated(); }
 private:
  static void Fill(nc::ByteSpan s, uint8_t v) { if (s.size()) std::memset(s.data(), v, s.size()); }
};

// Every reading is 1 ms later than the one before (time passes during work).
class AdvancingClock final : public gl::Clock {
 public:
  uint64_t NowMs() override { return ++now; }
  uint64_t now{1000};
};

// The worker's arrangement: a LatchedClock fed by a real clock between calls.
class LatchedFromAdvancing final : public gl::Clock {
 public:
  uint64_t NowMs() override { return latched.NowMs(); }
  void Tick() { latched.Latch(source.NowMs()); }
  AdvancingClock source;
  gm::LatchedClock latched;
};

class Stream final : public gl::ByteStream {
 public:
  gl::IoStatus Write(nc::ConstByteSpan d, size_t& w) override {
    w = 0;
    if (acceptWrites == 0) return gl::IoStatus::WouldBlock;   // TLS send buffer full
    --acceptWrites;
    w = d.size();
    return gl::IoStatus::Ok;
  }
  gl::IoStatus Read(nc::ByteSpan out, size_t& r) override {
    r = 0;
    if (toClient.empty()) return gl::IoStatus::WouldBlock;
    r = toClient.size() < out.size() ? toClient.size() : out.size();
    std::memcpy(out.data(), toClient.data(), r);
    toClient.erase(toClient.begin(), toClient.begin() + static_cast<long>(r));
    return gl::IoStatus::Ok;
  }
  int acceptWrites{1};          // msg1 goes out, then the socket is full
  std::vector<uint8_t> toClient;
};

struct Buffers {
  std::vector<uint8_t> tx = std::vector<uint8_t>(16448), rx = std::vector<uint8_t>(12288),
      ts = std::vector<uint8_t>(12288), re = std::vector<uint8_t>(32768), svc = std::vector<uint8_t>(12288),
      env = std::vector<uint8_t>(12352), ctx = std::vector<uint8_t>(8200), crx = std::vector<uint8_t>(32768);
  gl::LinkBuffers Get() {
    gl::LinkBuffers b;
    b.ws_tx = nc::ByteSpan(tx.data(), tx.size()); b.ws_rx = nc::ByteSpan(rx.data(), rx.size());
    b.transport_scratch = nc::ByteSpan(ts.data(), ts.size()); b.reassembly = nc::ByteSpan(re.data(), re.size());
    b.svc_scratch = nc::ByteSpan(svc.data(), svc.size()); b.env_scratch = nc::ByteSpan(env.data(), env.size());
    b.control_tx = nc::ByteSpan(ctx.data(), ctx.size()); b.control_rx = nc::ByteSpan(crx.data(), crx.size());
    return b;
  }
};

gl::CloseReason closed = gl::CloseReason::None;
void OnClosed(void*, gl::CloseReason r) { closed = r; }

// A server ping arrives while the client's socket cannot take more: the pong
// is queued inside Poll() and stays pending.
template <class ClockT, class TickFn>
gl::LinkState PingWhileBlocked(ClockT& clock, TickFn tick, gl::LinkCore*& keep) {
  static StandInCrypto crypto;
  static Buffers bufs;
  static Stream stream;
  stream = Stream{};
  closed = gl::CloseReason::None;
  keep = new gl::LinkCore(crypto, clock);
  gl::LinkCallbacks cb;
  cb.on_closed = &OnClosed;
  tick();
  assert(keep->Begin(stream, bufs.Get(), gl::LinkLimits{}, cb) == gl::LinkResult::Ok);
  tick();
  assert(keep->Poll() == gl::LinkState::Handshaking);  // msg1 written
  stream.toClient = {0x89, 0x00};                       // FIN + ping, no payload, unmasked
  tick();
  return keep->Poll();
}
}  // namespace

int main() {
  {
    // The defect, with a clock read fresh on every call (as GigaClock was).
    AdvancingClock clock;
    gl::LinkCore* core = nullptr;
    gl::LinkState s = PingWhileBlocked(clock, [] {}, core);
    assert(s == gl::LinkState::Closed && closed == gl::CloseReason::WriteStall);
    std::puts("PASS reproduces the defect: a fresh clock ends the session as WriteStall within one Poll");
    delete core;
  }
  {
    // The fix: one latched instant per worker iteration.
    LatchedFromAdvancing clock;
    gl::LinkCore* core = nullptr;
    gl::LinkState s = PingWhileBlocked(clock, [&] { clock.Tick(); }, core);
    assert(s == gl::LinkState::Handshaking && closed == gl::CloseReason::None);
    // A real stall is still detected: 15 s of latched time with nothing moving.
    for (int i = 0; i < 100 && core->state() != gl::LinkState::Closed; ++i) {
      clock.source.now += 200;
      clock.Tick();
      (void)core->Poll();
      if (clock.latched.NowMs() < 1000 + 14000) assert(core->state() == gl::LinkState::Handshaking);
    }
    assert(closed == gl::CloseReason::WriteStall || closed == gl::CloseReason::HandshakeTimeout);
    std::printf("PASS latched clock: no false stall; a real 15 s stall still ends it (%s)\n",
                closed == gl::CloseReason::WriteStall ? "WriteStall" : "HandshakeTimeout");
    delete core;
  }
  {
    gm::LatchedClock c;
    c.Latch(50);
    c.Latch(40);  // never moves back
    assert(c.NowMs() == 50);
    c.Latch(60);
    assert(c.NowMs() == 60);
    std::puts("PASS latched clock is monotonic");
  }
  std::puts("PASS all link clock tests");
}
