/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Independent upload-backpressure regression for the GIGA voice client.
// A scripted transport refuses Send (Busy) for a stretch while a synthetic mic
// keeps producing in real time (PDM-style 32 ms / 512-frame blocks or
// ADC-style 20 ms / 320-frame blocks); the worker steps every 10 ms. The ring
// size is the test's choice (the Client takes any PcmRing), so the same cases
// show the 0.4.2 4 s ring failing and a full-note backlog completing.
// Checks: byte-exact WAV PCM, one EOF, fail-closed cancel/owner/stall/send
// failure, no stale audio of a cancelled press, 32-bit cursor wrap, and a
// two-thread producer/worker run (TSan). Synthetic data only.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "voice/giga_voice.h"

namespace gv = giga::voice;
using Bytes = std::vector<uint8_t>;

static int g_checks = 0, g_failures = 0, g_caseFail = 0;
#define CHECK(c)                                                          \
  do {                                                                    \
    ++g_checks;                                                           \
    if (!(c)) {                                                           \
      ++g_failures;                                                       \
      ++g_caseFail;                                                       \
      std::printf("    CHECK failed line %d: %s\n", __LINE__, #c);        \
    }                                                                     \
  } while (0)

struct Req {
  uint64_t id;
  std::string path, body;
  bool ended{false}, cancelled{false};
  int ends{0};
};

class ScriptedTransport final : public gv::Transport {
 public:
  gv::Io Open(const char*, const char* path, const gv::Header*, size_t, const uint8_t* body, size_t len, bool end,
              size_t, uint64_t& id) noexcept override {
    Req r;
    r.id = id = next++;
    r.path = path;
    r.body.assign(reinterpret_cast<const char*>(body), len);
    r.ended = end;
    reqs.push_back(r);
    return gv::Io::Ok;
  }
  gv::Io Send(uint64_t id, const uint8_t* data, size_t len, bool end) noexcept override {
    ++sendCalls;
    Req* r = Find(id);
    if (!r || r->cancelled) return gv::Io::Failed;
    if (r->ended) {
      ++sendsAfterEnd;
      return gv::Io::Failed;
    }
    if (failSends) return gv::Io::Failed;
    if (oks >= allowFirst && now >= blockFrom && now < blockUntil) {
      ++busy;
      return gv::Io::Busy;
    }
    ++oks;
    r->body.append(reinterpret_cast<const char*>(data), len);
    if (end) {
      r->ended = true;
      ++r->ends;
    }
    return gv::Io::Ok;
  }
  void Cancel(uint64_t id) noexcept override {
    if (Req* r = Find(id)) r->cancelled = true;
  }
  uint64_t Random() noexcept override { return 0x0123456789abcdefull; }
  Req* Find(uint64_t id) {
    for (auto& r : reqs)
      if (r.id == id) return &r;
    return nullptr;
  }
  Req* Note(size_t nth = 0) {
    size_t k = 0;
    for (auto& r : reqs)
      if (r.path == "/chat/stream" && k++ == nth) return &r;
    return nullptr;
  }
  std::vector<Req> reqs;
  uint64_t next{5}, now{0};
  // Send is Busy while blockFrom <= now < blockUntil, once `allowFirst` sends went out.
  uint64_t blockFrom{0}, blockUntil{0};
  int allowFirst{0}, oks{0}, busy{0}, sendCalls{0}, sendsAfterEnd{0};
  bool failSends{false};
};

static Bytes B64Decode(const std::string& s) {
  auto val = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
  };
  Bytes out;
  uint32_t acc = 0;
  int bits = 0;
  for (char c : s) {
    if (c == '=') break;
    int v = val(c);
    if (v < 0) return Bytes();
    acc = acc << 6 | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<uint8_t>(acc >> bits));
    }
  }
  return out;
}

// The note's WAV (header + PCM) from its body; empty if the body is not complete.
static Bytes NoteWav(const Req* note) {
  if (!note) return Bytes();
  const std::string key = "\"data_base64\":\"";
  const size_t at = note->body.find(key);
  if (at == std::string::npos) return Bytes();
  const size_t start = at + key.size();
  const std::string tail = gv::kNoteTail;
  if (note->body.size() < start + tail.size() ||
      note->body.compare(note->body.size() - tail.size(), tail.size(), tail) != 0)
    return Bytes();
  return B64Decode(note->body.substr(start, note->body.size() - start - tail.size()));
}

static int16_t Sample(uint32_t press, uint32_t i) {
  return static_cast<int16_t>((press * 7919u + i * 31u + (i >> 9) * 17u) & 0xffffu);
}

struct Rig {
  explicit Rig(size_t ringBytes, uint32_t startCursor = 0) {
    ringMem.assign(ringBytes, 0);
    ok = ring.Init(ringMem.data(), ringBytes, startCursor);
    mem.assign(gv::Client::kMemory, 0);
    gv::Memory m;
    m.stage = mem.data();
    m.chunk = reinterpret_cast<char*>(m.stage + gv::kWavHeader + gv::kStageBytes);
    m.ack = m.chunk + gv::kChunkBytes + 8;
    m.row = m.ack + gv::kAckMax + 1;
    client.Init(t, ring, ctl, m);
  }
  void Step() {
    t.now = now;
    client.Step(now, owner, true, "homelink-rig");
  }
  // Holds press `p` for `talkMs` while producing `blockFrames`-frame blocks
  // every `blockMs`; the worker steps every 10 ms; then steps up to `afterMs`.
  void Talk(uint32_t p, uint64_t talkMs, uint32_t blockFrames, uint32_t blockMs, uint64_t afterMs) {
    ctl.press.store(p);
    const uint64_t t0 = now;
    uint64_t nextBlock = t0 + blockMs;
    std::vector<int16_t> pcm(blockFrames);
    while (now - t0 < talkMs + afterMs) {
      now += 2;
      if (now - t0 <= talkMs && now >= nextBlock) {
        for (uint32_t i = 0; i < blockFrames; ++i) pcm[i] = Sample(p, produced + i);
        if (ring.Push(p, pcm.data(), blockFrames)) {
          const auto* b = reinterpret_cast<const uint8_t*>(pcm.data());
          pushed.insert(pushed.end(), b, b + blockFrames * 2);
        } else {
          ++refused;
        }
        produced += blockFrames;
        nextBlock += blockMs;
      }
      if (now - t0 == talkMs) ctl.release.store(p);
      if ((now - t0) % 10 == 0) Step();
      const gv::Phase ph = client.view().phase;
      if (now - t0 > talkMs && (ph == gv::Phase::Failed || (t.Note(notes) && t.Note(notes)->ends))) break;
    }
  }
  gv::Phase phase() const { return client.view().phase; }
  std::string error() const { return client.view().error; }
  bool ok{false};
  ScriptedTransport t;
  std::vector<uint8_t> ringMem, mem;
  gv::PcmRing ring;
  gv::Controls ctl;
  gv::Client client;
  uint64_t now{1000};
  uint32_t owner{7}, produced{0}, refused{0};
  size_t notes{0};  // index of the note this Talk() expects
  bool completed() const {
    const Req* n = const_cast<ScriptedTransport&>(t).Note(notes);
    return n && n->ends == 1 && client.view().phase != gv::Phase::Failed;
  }
  Bytes pushed;
};

static constexpr size_t kOld = 131072;  // the 0.4.2 ring (4 s)
static constexpr size_t kFull = 1u << 20;       // the proposed full-note backlog

// What the note must carry: the first kNoteMaxBytes of the pushed PCM.
static bool PcmExact(const Bytes& wav, const Bytes& pushed) {
  if (wav.size() < 44) return false;
  const size_t pcm = wav.size() - 44;
  const size_t want = std::min(pushed.size(), gv::kNoteMaxBytes);
  return pcm == want && std::equal(wav.begin() + 44, wav.end(), pushed.begin()) &&
         std::memcmp(wav.data(), "RIFF", 4) == 0;
}

struct Case {
  const char* name;
  void (*fn)();
};
static std::vector<Case>& Cases() {
  static std::vector<Case> c;
  return c;
}
#define CASE(n)                                                     \
  static void n();                                                  \
  static const bool n##_r = (Cases().push_back({#n, n}), true);     \
  static void n()

// The owner's metadata: 4 sends, then no progress ~4.5 s while talking ~5.25 s.
static void OwnerShape(Rig& r, uint32_t frames, uint32_t blockMs) {
  r.t.allowFirst = 4;
  r.t.blockFrom = 0;
  r.t.blockUntil = r.now + 6500;
  r.Talk(1, 5250, frames, blockMs, 20000);
}

CASE(old_ring_owner_shape_fails_cant_keep_up_adc20) {
  Rig r(kOld);
  CHECK(r.ok);
  OwnerShape(r, 320, 20);
  CHECK(r.phase() == gv::Phase::Failed);
  CHECK(r.error() == "CAN'T KEEP UP");
  CHECK(r.ring.dropped_bytes() > 0);
  CHECK(r.t.Note() == nullptr || r.t.Note()->ends == 0);  // never an EOF for a gapped note
}

CASE(old_ring_owner_shape_fails_cant_keep_up_pdm32) {
  Rig r(kOld);
  OwnerShape(r, 512, 32);
  CHECK(r.phase() == gv::Phase::Failed && r.error() == "CAN'T KEEP UP");
  CHECK(r.t.Note() == nullptr || r.t.Note()->ends == 0);
}

CASE(full_ring_owner_shape_completes_exact_adc20) {
  Rig r(kFull);
  CHECK(r.ok);
  OwnerShape(r, 320, 20);
  CHECK(r.completed());
  CHECK(r.refused == 0 && r.ring.dropped_bytes() == 0);
  CHECK(r.t.Note() && r.t.Note()->ends == 1 && r.t.sendsAfterEnd == 0);
  CHECK(PcmExact(NoteWav(r.t.Note()), r.pushed));
}

CASE(full_ring_20s_blocked_whole_talk_pdm32_then_recovers) {
  Rig r(kFull);
  r.t.allowFirst = 0;
  r.t.blockUntil = r.now + 21000;  // nothing goes out for the whole 20 s note
  r.Talk(1, 20000, 512, 32, 30000);
  CHECK(r.completed());
  CHECK(r.ring.dropped_bytes() == 0);
  CHECK(r.t.Note() && r.t.Note()->ends == 1 && r.t.sendsAfterEnd == 0);
  const Bytes wav = NoteWav(r.t.Note());
  CHECK(wav.size() == 44 + gv::kNoteMaxBytes);
  CHECK(PcmExact(wav, r.pushed));
}

CASE(full_ring_20s_blocked_adc20_then_recovers) {
  Rig r(kFull);
  r.t.allowFirst = 2;
  r.t.blockUntil = r.now + 19000;
  r.Talk(1, 20000, 320, 20, 30000);
  CHECK(r.completed());
  CHECK(r.t.Note() && r.t.Note()->ends == 1);
  CHECK(PcmExact(NoteWav(r.t.Note()), r.pushed));
}

CASE(full_ring_past_20s_cap_sends_exactly_20s_and_next_press_clean) {
  Rig r(kFull);
  r.t.allowFirst = 0;
  r.t.blockUntil = r.now + 23000;
  r.Talk(1, 24000, 512, 32, 30000);  // 4 s past the note cap, still held
  CHECK(r.t.Note() && r.t.Note()->ends == 1);
  const Bytes wav = NoteWav(r.t.Note());
  CHECK(wav.size() == 44 + gv::kNoteMaxBytes);
  CHECK(PcmExact(wav, r.pushed));
  CHECK(r.ring.used() == 0);  // audio past the cap was discarded, not kept
}

CASE(full_ring_near_uint32_cursor_wrap_exact) {
  Rig r(kFull, 0xffffffffu - 300000u);
  CHECK(r.ok);
  r.t.allowFirst = 1;
  r.t.blockUntil = r.now + 12000;
  r.Talk(1, 15000, 512, 32, 30000);  // the cursors wrap mid-backlog
  CHECK(r.completed());
  CHECK(PcmExact(NoteWav(r.t.Note()), r.pushed));
}

CASE(cancel_during_blocked_backlog_drops_it_and_next_press_has_only_its_audio) {
  Rig r(kFull);
  r.t.allowFirst = 1;
  r.t.blockUntil = r.now + 60000;
  r.ctl.press.store(1);
  std::vector<int16_t> pcm(512);
  for (int b = 0; b < 300; ++b) {  // ~9.6 s queued behind the blocked transport
    for (int i = 0; i < 512; ++i) pcm[i] = Sample(1, static_cast<uint32_t>(b * 512 + i));
    CHECK(r.ring.Push(1, pcm.data(), 512));
    r.now += 32;
    if (b % 3 == 0) r.Step();
  }
  CHECK(r.ring.used() > 250000u);
  r.ctl.cancel.store(1);
  for (int i = 0; i < 20; ++i) {
    r.now += 10;
    r.Step();
  }
  CHECK(r.phase() != gv::Phase::Talking && r.phase() != gv::Phase::Sending);
  CHECK(r.t.Note() && r.t.Note()->ends == 0);  // the cancelled note never got an EOF
  CHECK(r.ring.used() == 0);                    // its backlog is gone (zeroed)
  bool residue = false;
  for (uint8_t b : r.ringMem) residue |= b != 0;
  CHECK(!residue);
  // Press 2 on a working transport: only its own audio.
  r.t.blockUntil = 0;
  r.pushed.clear();
  r.produced = 0;
  r.notes = 1;
  r.Talk(2, 3000, 512, 32, 20000);
  CHECK(r.completed());
  CHECK(PcmExact(NoteWav(r.t.Note(1)), r.pushed));
}

CASE(owner_change_during_blocked_backlog_fails_closed) {
  Rig r(kFull);
  r.t.allowFirst = 1;
  r.t.blockUntil = r.now + 60000;
  r.ctl.press.store(1);
  std::vector<int16_t> pcm(320, 5);
  for (int b = 0; b < 200; ++b) {
    (void)r.ring.Push(1, pcm.data(), 320);
    r.now += 20;
    if (b % 2 == 0) r.Step();
  }
  r.owner = 8;  // unpair / re-pair
  for (int i = 0; i < 5; ++i) {
    r.now += 10;
    r.Step();
  }
  CHECK(r.phase() != gv::Phase::Talking && r.phase() != gv::Phase::Sending);
  CHECK(r.t.Note() && r.t.Note()->ends == 0);
  r.t.blockUntil = 0;
  const int before = r.t.oks;
  for (int i = 0; i < 50; ++i) {
    r.now += 10;
    r.Step();
  }
  CHECK(r.t.oks == before);  // nothing of the old owner's backlog goes out later
}

CASE(released_stall_beyond_send_stall_fails_without_eof) {
  Rig r(kFull);
  r.t.allowFirst = 1;
  r.t.blockUntil = r.now + 100000;
  r.Talk(1, 3000, 512, 32, gv::kSendStallMs + 2000);
  CHECK(r.phase() == gv::Phase::Failed);
  CHECK(r.t.Note() && r.t.Note()->ends == 0);
}

CASE(send_failure_mid_backlog_fails_and_stops_sending) {
  Rig r(kFull);
  r.t.allowFirst = 2;
  r.t.blockUntil = r.now + 60000;  // a chunk is pending when the transport starts refusing
  r.ctl.press.store(1);
  std::vector<int16_t> pcm(512, 3);
  for (int b = 0; b < 120; ++b) {
    (void)r.ring.Push(1, pcm.data(), 512);
    r.now += 32;
    r.Step();
  }
  r.t.failSends = true;
  r.t.blockUntil = 0;
  for (int i = 0; i < 20; ++i) {
    r.now += 10;
    r.Step();
  }
  if (r.phase() != gv::Phase::Failed)
    std::printf("    phase=%s err=%s oks=%d calls=%d busy=%d\n", gv::PhaseName(r.phase()), r.error().c_str(), r.t.oks,
                r.t.sendCalls, r.t.busy);
  CHECK(r.phase() == gv::Phase::Failed);
  const int calls = r.t.sendCalls;
  for (int i = 0; i < 20; ++i) {
    r.now += 10;
    r.Step();
  }
  CHECK(r.t.sendCalls == calls);
  CHECK(r.t.Note()->ends == 0);
}

// Two threads: a producer pushing 32 ms blocks against a worker whose transport
// is blocked for the first 6 s of a 12 s press (simulated clock shared atomically).
CASE(threads_producer_vs_blocked_worker_exact) {
  Rig r(kFull, 0xffffffffu - 200000u);
  r.t.allowFirst = 0;
  r.t.blockUntil = 1000 + 6000;
  std::atomic<uint64_t> clock{1000};
  std::atomic<bool> producing{true};
  r.ctl.press.store(1);
  Bytes pushed;
  std::thread producer([&] {
    std::vector<int16_t> pcm(512);
    uint32_t n = 0;
    for (int b = 0; b < 375; ++b) {  // 12 s
      for (int i = 0; i < 512; ++i) pcm[i] = Sample(1, n + static_cast<uint32_t>(i));
      while (!r.ring.Push(1, pcm.data(), 512)) std::this_thread::yield();  // never happens with 1 MiB
      const auto* p = reinterpret_cast<const uint8_t*>(pcm.data());
      pushed.insert(pushed.end(), p, p + 1024);
      n += 512;
      clock.fetch_add(32);
      std::this_thread::yield();
    }
    r.ctl.release.store(1);
    producing.store(false);
  });
  uint64_t last = 0;
  for (int i = 0; i < 2000000; ++i) {
    const uint64_t c = clock.load();
    r.now = c > last ? c : last + 1;
    last = r.now;
    r.Step();
    if (!producing.load() && (r.completed() || r.phase() == gv::Phase::Failed)) break;
    if (!producing.load()) clock.fetch_add(10);
    std::this_thread::yield();
  }
  producer.join();
  CHECK(r.completed());
  CHECK(r.ring.dropped_bytes() == 0);
  CHECK(PcmExact(NoteWav(r.t.Note()), pushed));
}

#if defined(HAVE_UPLOAD_METRICS)
static gv::Diagnostics Diag(Rig& r) { return r.client.diagnostics(r.now); }

CASE(metrics_success_none_and_body_bytes_exact) {
  Rig r(kFull);
  OwnerShape(r, 320, 20);
  CHECK(r.completed());
  const gv::Diagnostics d = Diag(r);
  CHECK(d.upload_failure == static_cast<uint8_t>(gv::UploadFailure::None));
  CHECK(d.ring_capacity == kFull);
  CHECK(d.capture_pcm_bytes == r.pushed.size());
  CHECK(d.ring_peak > 100000u && d.ring_peak <= kFull);  // the 6.5 s block built a real backlog
  const Req* n = r.t.Note();
  const size_t head = n->body.find("\"data_base64\":\"") + std::strlen("\"data_base64\":\"");
  CHECK(d.accepted_body_bytes == n->body.size() - head);  // only Send()-accepted bytes, tail included
}

CASE(metrics_backlog_full_classified_and_retained) {
  Rig r(kOld);
  OwnerShape(r, 320, 20);
  const gv::Diagnostics d = Diag(r);
  CHECK(d.upload_failure == static_cast<uint8_t>(gv::UploadFailure::BacklogFull));
  CHECK(d.ring_peak > kOld - 2000u);
  CHECK(d.accepted_body_bytes == 4u * gv::kChunkBytes);  // the owner's sendsOk=4 shape
  const uint32_t stall = d.upload_stall_ms;
  r.now += 5000;
  r.Step();
  CHECK(Diag(r).upload_stall_ms == stall);  // frozen at the failure, not growing after it
  CHECK(Diag(r).upload_failure == static_cast<uint8_t>(gv::UploadFailure::BacklogFull));
}

CASE(metrics_send_rejected_and_no_progress) {
  {
    Rig r(kFull);
    r.t.allowFirst = 2;
    r.t.blockUntil = r.now + 60000;
    r.ctl.press.store(1);
    std::vector<int16_t> pcm(512, 3);
    for (int b = 0; b < 60; ++b) {
      (void)r.ring.Push(1, pcm.data(), 512);
      r.now += 32;
      r.Step();
    }
    r.t.failSends = true;
    for (int i = 0; i < 5; ++i) {
      r.now += 10;
      r.Step();
    }
    CHECK(Diag(r).upload_failure == static_cast<uint8_t>(gv::UploadFailure::SendRejected));
  }
  {
    Rig r(kFull);
    r.t.allowFirst = 1;
    r.t.blockUntil = r.now + 100000;
    r.Talk(1, 3000, 512, 32, gv::kSendStallMs + 2000);
    const gv::Diagnostics d = Diag(r);
    CHECK(d.upload_failure == static_cast<uint8_t>(gv::UploadFailure::NoProgress));
    CHECK(d.upload_stall_ms >= gv::kSendStallMs);
  }
}

CASE(metrics_reset_for_a_new_press) {
  Rig r(kOld);
  OwnerShape(r, 320, 20);  // fails BacklogFull with a full ring peak
  CHECK(Diag(r).upload_failure == static_cast<uint8_t>(gv::UploadFailure::BacklogFull));
  r.t.blockUntil = 0;
  r.t.allowFirst = 0;
  r.ctl.press.store(2);
  r.now += 10;
  r.Step();  // the worker takes press 2 before any of its audio
  gv::Diagnostics d = Diag(r);
  CHECK(d.upload_failure == static_cast<uint8_t>(gv::UploadFailure::None));
  CHECK(d.ring_peak == 0 && d.capture_pcm_bytes == 0 && d.accepted_body_bytes == 0);
  r.pushed.clear();
  r.produced = 0;
  r.notes = 1;
  r.Talk(2, 2000, 320, 20, 10000);
  d = Diag(r);
  CHECK(r.completed());
  CHECK(d.capture_pcm_bytes == r.pushed.size());
  CHECK(d.ring_peak < 20000u);  // press 2's own peak, not press 1's full ring
}
#endif

int main() {
  int failed = 0;
  for (const Case& c : Cases()) {
    g_caseFail = 0;
    c.fn();
    failed += g_caseFail ? 1 : 0;
    std::printf("%s %s\n", g_caseFail ? "FAIL" : "PASS", c.name);
  }
  std::printf("%zu cases, %d failed, %d/%d checks failed\n", Cases().size(), failed, g_failures, g_checks);
  return failed;
}
