/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// The GIGA voice-note client against a scripted transport: the SDK's
// /chat/stream voice note and /chat/subscribe reply contract
// (esp32/components/muse/muse_chat_link.c, muse_chat_priv.h). Host only.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "voice/giga_voice.h"

extern "C" {
#include "muse_chat_priv.h"  // the SDK's own note strings (inline helpers and macros only)
}

namespace gv = giga::voice;

static int g_failures = 0;
#define CHECK(c)                                                   \
  do {                                                             \
    if (!(c)) {                                                    \
      std::printf("  CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #c); \
      ++g_failures;                                                \
    }                                                              \
  } while (0)
#define TEST(name) static void name()

using Bytes = std::vector<uint8_t>;

struct Req {
  uint64_t id;
  std::string verb, path;
  std::map<std::string, std::string> headers;
  std::string body;
  bool ended{false}, cancelled{false};
  size_t maxBody{0};
};

class FakeTransport final : public gv::Transport {
 public:
  gv::Io Open(const char* verb, const char* path, const gv::Header* h, size_t n, const uint8_t* body, size_t len,
              bool end, size_t maxBody, uint64_t& id) noexcept override {
    if (openBusy > 0) {
      --openBusy;
      return gv::Io::Busy;
    }
    if (openFail) return gv::Io::Failed;
    Req r;
    r.id = id = next++;
    r.verb = verb;
    r.path = path;
    for (size_t i = 0; i < n; ++i) r.headers[h[i].key] = h[i].value;
    r.body.assign(reinterpret_cast<const char*>(body), len);
    r.ended = end;
    r.maxBody = maxBody;
    reqs.push_back(r);
    log.push_back("open " + r.path);
    return gv::Io::Ok;
  }
  gv::Io Send(uint64_t id, const uint8_t* data, size_t len, bool end) noexcept override {
    if (sendBusy > 0) {
      --sendBusy;
      return gv::Io::Busy;
    }
    Req* r = Find(id);
    if (!r || r->ended || r->cancelled) return gv::Io::Failed;
    r->body.append(reinterpret_cast<const char*>(data), len);
    r->ended = end;
    log.push_back(std::string("send ") + r->path + (end ? " end" : ""));
    return gv::Io::Ok;
  }
  void Cancel(uint64_t id) noexcept override {
    if (Req* r = Find(id)) r->cancelled = true;
    log.push_back("cancel");
  }
  uint64_t Random() noexcept override { return 0x0123456789abcdefull; }
  Req* Find(uint64_t id) {
    for (auto& r : reqs) if (r.id == id) return &r;
    return nullptr;
  }
  Req* ByPath(const char* p) {
    Req* last = nullptr;
    for (auto& r : reqs) if (r.path == p) last = &r;
    return last;
  }
  std::vector<Req> reqs;
  std::vector<std::string> log;
  uint64_t next{5};
  int openBusy{0}, sendBusy{0};
  bool openFail{false};
};

struct Rig {
  Rig() {
    ringMem.resize(gv::kRingBytes);
    CHECK(ring.Init(ringMem.data(), ringMem.size()));
    mem.resize(gv::Client::kMemory);
    gv::Memory m;
    m.stage = mem.data();
    m.chunk = reinterpret_cast<char*>(m.stage + gv::kWavHeader + gv::kStageBytes);
    m.ack = m.chunk + gv::kChunkBytes + 8;
    m.row = m.ack + gv::kAckMax + 1;
    client.Init(t, ring, ctl, m);
  }
  void Step(uint64_t dt = 10) {
    now += dt;
    client.Step(now, owner, ready, "homelink-abc123");
  }
  void Press() { press = ++ctl.press; }
  void Release() { ctl.release.store(press); }
  // Pushes `ms` of a known PCM pattern, stepping as a live mic would.
  void Talk(uint32_t ms, int16_t seed = 1) {
    for (uint32_t t0 = 0; t0 < ms; t0 += 20) {
      int16_t pcm[320];
      for (int i = 0; i < 320; ++i) pcm[i] = static_cast<int16_t>(seed * 7 + static_cast<int>(sent.size() / 2) * 3 + i);
      CHECK(ring.Push(press, pcm, 320));
      sent.insert(sent.end(), reinterpret_cast<uint8_t*>(pcm), reinterpret_cast<uint8_t*>(pcm) + sizeof pcm);
      Step(20);
    }
  }
  void Head(uint64_t id, int status) { client.OnHead(id, status); }
  void Body(uint64_t id, const std::string& s) { client.OnBody(id, reinterpret_cast<const uint8_t*>(s.data()), s.size()); }
  void End(uint64_t id, bool ok = true, bool big = false) { client.OnEnd(id, ok, big); }
  void Ack(const char* json = "{\"result\":{\"message_id\":\"m1\",\"reply_to_message_id\":\"p0\"}}") {
    Req* note = t.ByPath("/chat/stream");
    Head(note->id, 200);
    Body(note->id, json);
    End(note->id);
  }
  const gv::View& v() const { return client.view(); }
  FakeTransport t;
  std::vector<uint8_t> ringMem, mem;
  gv::PcmRing ring;
  gv::Controls ctl;
  gv::Client client;
  uint64_t now{1000};
  uint32_t owner{7}, press{0};
  bool ready{true};
  Bytes sent;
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
    if (v < 0) { out.clear(); return out; }
    acc = acc << 6 | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 8) { bits -= 8; out.push_back(static_cast<uint8_t>(acc >> bits)); }
  }
  return out;
}

static std::string Event(const char* event, const char* msg, const char* replyTo, const char* text, int seq) {
  std::string s = "{\"type\":\"event\",\"seq\":" + std::to_string(seq) + ",\"" + ((seq % 2) ? "event" : "event_name") +
                  "\":\"" + event + "\",\"payload\":{\"message_id\":\"" + msg + "\"";
  if (replyTo) s += std::string(",\"reply_to_message_id\":\"") + replyTo + "\"";
  if (text) s += std::string(",\"text\":\"") + text + "\"";
  return s + "}}\n";
}

// ---- The SDK's own strings and encodings -------------------------------------------------------

TEST(note_head_matches_sdk) {
  char ours[256], sdk[MUSE_NOTE_HEAD_MAX];
  for (const char* node : {"homelink-abc123", "", "bad id\"<>!x", "0123456789012345678901234567890123456789012345678901234567890123456789"}) {
    size_t a = gv::NoteHead(ours, sizeof ours, node);
    size_t b = muse_note_head(sdk, sizeof sdk, node);
    CHECK(a == b && a && std::memcmp(ours, sdk, a) == 0);
  }
  CHECK(std::strcmp(gv::kNoteTail, MUSE_HATCH_NOTE_TAIL) == 0);
  CHECK(gv::kWavHeader == MUSE_HATCH_WAV_HEADER);
  CHECK(gv::NoteHead(ours, 20, "x") == 0);
}

TEST(wav_header_and_base64) {
  uint8_t h[44];
  gv::WavHeader(h, 16000);
  CHECK(!std::memcmp(h, "RIFF\xff\xff\xff\xffWAVEfmt \x10\0\0\0\x01\0\x01\0\x80\x3e\0\0\0\x7d\0\0\x02\0\x10\0data\xff\xff\xff\xff", 44));
  char out[16];
  CHECK(gv::Base64(reinterpret_cast<const uint8_t*>("Man"), 3, out) == 4 && !std::memcmp(out, "TWFu", 4));
  CHECK(gv::Base64(reinterpret_cast<const uint8_t*>("Ma"), 2, out) == 4 && !std::memcmp(out, "TWE=", 4));
  CHECK(gv::Base64(reinterpret_cast<const uint8_t*>("M"), 1, out) == 4 && !std::memcmp(out, "TQ==", 4));
  static_assert(gv::kStageBytes % 3 == 0, "whole base64 groups per chunk");
}

TEST(pcm_ring_tags_presses_and_bounds) {
  std::vector<uint8_t> mem(128);
  gv::PcmRing r;
  CHECK(!r.Init(mem.data(), 100));          // not a power of two
  CHECK(!r.Init(mem.data(), size_t{1} << 31));  // too large
  CHECK(r.Init(mem.data(), mem.size()));
  int16_t a[10], b[10];
  for (int i = 0; i < 10; ++i) a[i] = static_cast<int16_t>(i), b[i] = static_cast<int16_t>(100 + i);
  CHECK(r.Push(1, a, 10));
  CHECK(r.Push(2, b, 10));
  CHECK(!r.Push(2, b, 50));  // does not fit: counted
  CHECK(r.dropped_bytes() == 100);
  uint8_t out[64];
  size_t n = r.Pop(2, out, sizeof out);  // press 1's audio is dropped, never returned
  CHECK(n == 20 && !std::memcmp(out, b, 20));
  // Wrap-around and partial reads.
  for (int k = 0; k < 20; ++k) {
    CHECK(r.Push(3, a, 10));
    uint8_t o[20];
    CHECK(r.Pop(3, o, 7) == 7 && r.Pop(3, o + 7, 13) == 13 && !std::memcmp(o, a, 20));
  }
}

TEST(pcm_ring_cursor_wraps_at_2_pow_32) {
  // Cursors start just below 2^32: framed records straddle both the buffer
  // end and the 32-bit cursor wrap, and still come back intact and in order.
  std::vector<uint8_t> mem(256);
  gv::PcmRing r;
  CHECK(r.Init(mem.data(), mem.size(), 0xFFFFFF00u));
  uint16_t next = 0, expect = 0;
  for (int round = 0; round < 200; ++round) {
    const size_t frames = 1 + static_cast<size_t>(round % 37);
    int16_t f[64];
    for (size_t i = 0; i < frames; ++i) f[i] = static_cast<int16_t>(next++);
    if (!r.Push(7, f, frames)) {
      next = static_cast<uint16_t>(next - frames);
    }
    int16_t o[64];
    const size_t want = static_cast<size_t>(round % 3 == 0 ? 0 : 1 + round % 50);
    const size_t got = r.Pop(7, reinterpret_cast<uint8_t*>(o), want * 2) / 2;
    for (size_t i = 0; i < got; ++i) CHECK(static_cast<uint16_t>(o[i]) == expect++);
  }
  int16_t o[64];
  size_t got;
  while ((got = r.Pop(7, reinterpret_cast<uint8_t*>(o), sizeof o) / 2) != 0) {
    for (size_t i = 0; i < got; ++i) CHECK(static_cast<uint16_t>(o[i]) == expect++);
  }
  CHECK(expect == next && next > 1000);
}

TEST(front_refuses_unless_allowed_and_idle) {
  std::vector<uint8_t> mem(gv::kRingBytes);
  gv::PcmRing ring;
  CHECK(ring.Init(mem.data(), mem.size()));
  gv::Controls ctl;
  gv::Front f;
  int16_t pcm[320] = {};
  CHECK(!f.Press());  // not initialized
  f.Init(ring, ctl);
  CHECK(!f.Press());  // offline: not allowed yet
  CHECK(ctl.press.load() == 0);
  f.Publish(0, false, true, 0);
  CHECK(f.Press() && ctl.press.load() == 1);
  CHECK(!f.Press());  // the worker has not taken press 1 yet
  CHECK(f.Audio(pcm, 320));
  f.Publish(1, true, true, 1);
  CHECK(!f.Press());  // busy
  f.Release();
  CHECK(ctl.release.load() == 1 && !f.Audio(pcm, 320));  // released: audio refused and counted
  CHECK(f.dropped_bytes() == 640);
  f.Publish(1, false, false, 0);
  CHECK(!f.Press());  // idle but offline: refused, the view stays
  f.Publish(1, false, true, 0);
  CHECK(f.Press() && ctl.press.load() == 2);
  f.Cancel();
  CHECK(ctl.cancel.load() == 2 && !f.Audio(pcm, 320));
  f.Cancel();  // nothing new to cancel: asks the worker to clear the last text
  CHECK(f.TakeClear() && !f.TakeClear());
}

// ---- A whole turn -------------------------------------------------------------------------------

TEST(full_turn_note_subscribe_reply) {
  Rig g;
  g.Press();
  g.Step();
  Req* note = g.t.ByPath("/chat/stream");
  CHECK(note && note->verb == "POST" && !note->ended && note->maxBody == gv::kAckMax);
  CHECK(note->headers["x-app-id"] == "hatch-web" && note->headers["Content-Type"] == "application/json" &&
        note->headers["Accept"] == "application/json" && note->headers["x-request-id"] == "muse-01234567-89abcdef");
  CHECK(g.v().phase == gv::Phase::Talking);
  g.Talk(1500);
  CHECK(!g.t.ByPath("/chat/subscribe"));  // subscribe only after recording (SDK order)
  g.Release();
  for (int i = 0; i < 5; ++i) g.Step();
  Req* sub = g.t.ByPath("/chat/subscribe");
  note = g.t.ByPath("/chat/stream");
  CHECK(sub && sub->body == "{}" && sub->ended && sub->headers["Accept"] == "application/x-ndjson");
  CHECK(note->ended && g.v().phase == gv::Phase::Sending);
  // The subscription is opened before the note's last chunk.
  size_t openSub = 0, lastSend = 0;
  for (size_t i = 0; i < g.t.log.size(); ++i) {
    if (g.t.log[i] == "open /chat/subscribe") openSub = i;
    if (g.t.log[i] == "send /chat/stream end") lastSend = i;
  }
  CHECK(openSub && lastSend > openSub);
  // The body is the SDK's note JSON around a WAV of exactly the PCM pushed.
  char head[MUSE_NOTE_HEAD_MAX];
  size_t hl = muse_note_head(head, sizeof head, "homelink-abc123");
  CHECK(note->body.compare(0, hl, std::string(head, hl)) == 0);
  CHECK(note->body.size() > hl + 4 && note->body.compare(note->body.size() - 4, 4, MUSE_HATCH_NOTE_TAIL) == 0);
  Bytes wav = B64Decode(note->body.substr(hl, note->body.size() - hl - 4));
  CHECK(wav.size() == 44 + g.sent.size());
  uint8_t h[44];
  gv::WavHeader(h, 16000);
  CHECK(!std::memcmp(wav.data(), h, 44) && !std::memcmp(wav.data() + 44, g.sent.data(), g.sent.size()));
  CHECK(g.v().talk_ms == 1500);
  // Ack, then the reply on the subscription.
  g.Ack();
  g.Step();
  CHECK(g.v().phase == gv::Phase::Waiting);
  g.Head(sub->id, 200);
  g.Body(sub->id, Event("message.user", "m1", nullptr, "hello there\\n[file:audio/wav voice_note.wav]", 1));
  g.Body(sub->id, Event("delta.message_start", "x9", "other", nullptr, 2));
  g.Body(sub->id, Event("delta.text_append", "x9", "other", "WRONG OWNER", 3));
  g.Body(sub->id, Event("delta.message_start", "a1", "m1", nullptr, 4));
  g.Body(sub->id, Event("delta.text_append", "a1", "m1", "Hi ", 5));
  g.Body(sub->id, Event("delta.text_append", "a1", "m1", "there \\u00e9\\ud83d\\ude00", 6));
  g.Step();
  CHECK(std::string(g.v().heard) == "hello there" && g.v().heard_final);
  CHECK(std::string(g.v().reply) == "Hi there \xc3\xa9\xf0\x9f\x98\x80");
  CHECK(g.v().phase == gv::Phase::Replying);
  g.Body(sub->id, Event("delta.message_done", "a1", "m1", nullptr, 7));
  g.Body(sub->id, Event("message.assistant", "x9", "other", "WRONG OWNER", 8));
  g.Step();
  CHECK(std::string(g.v().reply) == "Hi there \xc3\xa9\xf0\x9f\x98\x80");
  g.Step(2000);
  CHECK(g.v().phase == gv::Phase::Replying);
  g.Step(1100);  // 3 s quiet after the reply
  CHECK(g.v().phase == gv::Phase::Done && g.v().completed == 1 && g.v().failures == 0);
  CHECK(g.t.Find(sub->id)->cancelled);  // the subscription ends with the turn
  CHECK(std::strstr(g.v().reply, "WRONG") == nullptr);
}

TEST(rows_split_oversized_and_early) {
  Rig g;
  g.Press();
  g.Step();
  g.Talk(600);
  g.Release();
  for (int i = 0; i < 5; ++i) g.Step();
  Req* sub = g.t.ByPath("/chat/subscribe");
  g.Head(sub->id, 200);
  // Before the ack: provisional, kept, filtered once the ack names the note.
  std::string early = Event("message.assistant", "a0", "m1", "early reply", 1);
  g.Body(sub->id, early.substr(0, 17));
  g.Body(sub->id, early.substr(17));
  g.Body(sub->id, Event("message.assistant", "z0", "zz", "not ours", 2));
  // A line over kRowMax is skipped through its newline.
  std::string big(gv::kRowMax + 100, 'x');
  g.Body(sub->id, big);
  g.Body(sub->id, "\n");
  g.Ack();
  g.Step();
  CHECK(std::string(g.v().reply) == "early reply" && g.v().phase == gv::Phase::Replying);
  g.Body(sub->id, Event("message.assistant", "a2", "m1", "second", 3));
  g.Step();
  CHECK(std::string(g.v().reply) == "early reply second");
  // Repeated seq numbers are ignored.
  g.Body(sub->id, Event("message.assistant", "a3", "m1", "dup", 3));
  g.Step();
  CHECK(std::string(g.v().reply) == "early reply second");
  // Live events and message rows are numbered apart: a row after a higher live seq still counts.
  g.Body(sub->id, Event("delta.message_start", "a4", "m1", nullptr, 50));
  g.Body(sub->id, Event("message.assistant", "a5", "m1", "third", 4));
  g.Step();
  CHECK(std::string(g.v().reply) == "early reply second third");
}

TEST(short_note_and_not_ready) {
  Rig g;
  g.Press();
  g.Step();
  g.Talk(200);
  g.Release();
  for (int i = 0; i < 3; ++i) g.Step();
  CHECK(g.v().phase == gv::Phase::Failed && std::string(g.v().error) == "DIDN'T CATCH THAT");
  CHECK(g.t.ByPath("/chat/stream")->cancelled && !g.t.ByPath("/chat/subscribe"));
  Rig n;
  n.ready = false;
  n.Press();
  n.Step();
  CHECK(std::string(n.v().error) == "CAN'T REACH MUSE" && n.t.reqs.empty());
  // A press that races the session going down keeps the last reply on screen.
  Rig k;
  k.Press();
  k.Step();
  k.Talk(600);
  k.Release();
  for (int i = 0; i < 5; ++i) k.Step();
  k.Ack();
  Req* sub = k.t.ByPath("/chat/subscribe");
  k.Head(sub->id, 200);
  k.Body(sub->id, Event("message.assistant", "a1", "m1", "kept reply", 1));
  k.Step();
  k.Step(3100);
  CHECK(k.v().phase == gv::Phase::Done);
  k.ready = false;
  k.Press();
  k.Step();
  CHECK(k.v().phase == gv::Phase::Failed && std::string(k.v().error) == "CAN'T REACH MUSE" &&
        std::string(k.v().reply) == "kept reply");
  Rig u;
  u.owner = 0;
  u.Press();
  u.Step();
  CHECK(std::string(u.v().error) == "MUSE NOT SET UP" && u.t.reqs.empty());
}

TEST(cancel_and_replaced_press_never_mix_audio) {
  Rig g;
  g.Press();
  g.Step();
  g.Talk(400, 1);
  g.ctl.cancel.store(g.press);
  g.Step();
  CHECK(g.v().phase == gv::Phase::Idle && g.t.ByPath("/chat/stream")->cancelled);
  // Audio of a press the worker has not seen yet, then a newer press.
  int16_t old[320] = {};
  for (int i = 0; i < 320; ++i) old[i] = 0x5555;
  g.Press();
  CHECK(g.ring.Push(g.press, old, 320));
  g.Press();  // replaced before the worker ran
  g.sent.clear();
  g.Step();
  g.Talk(500, 9);
  g.Release();
  for (int i = 0; i < 5; ++i) g.Step();
  Req* note = g.t.ByPath("/chat/stream");
  char head[MUSE_NOTE_HEAD_MAX];
  size_t hl = muse_note_head(head, sizeof head, "homelink-abc123");
  Bytes wav = B64Decode(note->body.substr(hl, note->body.size() - hl - 4));
  CHECK(wav.size() == 44 + g.sent.size() && !std::memcmp(wav.data() + 44, g.sent.data(), g.sent.size()));
}

TEST(owner_change_clears_everything) {
  Rig g;
  g.Press();
  g.Step();
  g.Talk(600);
  g.Release();
  for (int i = 0; i < 5; ++i) g.Step();
  g.Ack();
  Req* sub = g.t.ByPath("/chat/subscribe");
  g.Head(sub->id, 200);
  g.Body(sub->id, Event("message.assistant", "a1", "m1", "private reply", 1));
  g.Step();
  CHECK(std::string(g.v().reply) == "private reply");
  g.owner = 8;  // re-paired / another binding
  g.Step();
  CHECK(g.v().phase == gv::Phase::Idle && g.v().reply[0] == '\0' && g.v().heard[0] == '\0');
  CHECK(g.t.Find(sub->id)->cancelled);
  // Late events of the old streams are ignored.
  g.Body(sub->id, Event("message.assistant", "a2", "m1", "late", 2));
  g.Step();
  CHECK(g.v().reply[0] == '\0');
}

TEST(stream_table_full_waits_then_fails) {
  Rig g;
  g.t.openBusy = 3;  // a few polls: then it opens
  g.Press();
  for (int i = 0; i < 5; ++i) g.Step();
  CHECK(g.t.ByPath("/chat/stream") && g.v().phase == gv::Phase::Talking);
  Rig f;
  f.t.openBusy = 1000000;
  f.Press();
  f.Step();
  for (int i = 0; i < 600 && f.v().phase == gv::Phase::Talking; ++i) f.Step(10);
  CHECK(f.v().phase == gv::Phase::Failed && std::string(f.v().error) == "CAN'T REACH MUSE");
  CHECK(f.now - 1000 >= gv::kOpenRetryMs);
}

TEST(backpressure_and_overflow) {
  Rig g;
  g.Press();
  g.Step();
  g.t.sendBusy = 40;  // the outbound slot stays busy for a while: audio waits in the backlog
  g.Talk(1000);
  g.Release();
  for (int i = 0; i < 60; ++i) g.Step();
  Req* note = g.t.ByPath("/chat/stream");
  char head[MUSE_NOTE_HEAD_MAX];
  size_t hl = muse_note_head(head, sizeof head, "homelink-abc123");
  Bytes wav = B64Decode(note->body.substr(hl, note->body.size() - hl - 4));
  CHECK(note->ended && wav.size() == 44 + g.sent.size() && !std::memcmp(wav.data() + 44, g.sent.data(), g.sent.size()));
  // A backlog that overflows fails the turn instead of sending a gapped note.
  Rig o;
  o.Press();
  o.Step();
  o.t.sendBusy = 1000000;
  int16_t pcm[2048] = {};
  bool refused = false;
  for (size_t i = 0; i < gv::kRingBytes / sizeof(pcm) + 2 && !refused; ++i) refused = !o.ring.Push(o.press, pcm, 2048);
  CHECK(refused);
  o.Step();
  CHECK(o.v().phase == gv::Phase::Failed && std::string(o.v().error) == "CAN'T KEEP UP" && o.v().dropped_audio_bytes > 0);
  CHECK(o.t.ByPath("/chat/stream")->cancelled);
}

TEST(twenty_second_cap_finishes_without_release) {
  Rig g;
  g.Press();
  g.Step();
  g.Talk(21000);
  for (int i = 0; i < 5; ++i) g.Step();
  CHECK(g.v().phase == gv::Phase::Sending && g.v().talk_ms == 20000);
  Req* note = g.t.ByPath("/chat/stream");
  char head[MUSE_NOTE_HEAD_MAX];
  size_t hl = muse_note_head(head, sizeof head, "homelink-abc123");
  CHECK(B64Decode(note->body.substr(hl, note->body.size() - hl - 4)).size() == 44 + gv::kNoteMaxBytes);
}

TEST(errors_use_sdk_wording) {
  auto toWaiting = [](Rig& g) {
    g.Press();
    g.Step();
    g.Talk(600);
    g.Release();
    for (int i = 0; i < 5; ++i) g.Step();
  };
  {
    Rig g;
    toWaiting(g);
    Req* sub = g.t.ByPath("/chat/subscribe");
    g.Head(sub->id, 403);
    g.End(sub->id);
    g.Step();
    CHECK(std::string(g.v().error) == "MUSE REPLY ACCESS DENIED (403)");
  }
  {
    Rig g;
    toWaiting(g);
    Req* note = g.t.ByPath("/chat/stream");
    g.Head(note->id, 500);
    g.End(note->id);
    g.Step();
    CHECK(std::string(g.v().error) == "MUSE DIDN'T TAKE IT");
  }
  {
    Rig g;
    toWaiting(g);
    g.Ack();
    Req* sub = g.t.ByPath("/chat/subscribe");
    g.Head(sub->id, 200);
    g.End(sub->id, false);  // the session closed
    g.Step();
    CHECK(std::string(g.v().error) == "LOST CONNECTION TO MUSE");
  }
  {
    Rig g;
    toWaiting(g);
    g.Ack();
    g.Head(g.t.ByPath("/chat/subscribe")->id, 200);
    g.Step(gv::kReplyTimeoutMs + 10);
    CHECK(std::string(g.v().error) == "NO MATCHING REPLY FROM MUSE" && g.v().failures == 1);
  }
  {
    Rig g;
    toWaiting(g);
    g.Ack("{\"ok\":true}");
    g.Step();
    CHECK(std::string(g.v().error) == "MUSE DIDN'T TAKE IT");
  }
  {
    Rig g;  // the session drops while talking
    g.Press();
    g.Step();
    g.Talk(300);
    g.End(g.t.ByPath("/chat/stream")->id, false);
    g.Step();
    CHECK(std::string(g.v().error) == "LOST CONNECTION TO MUSE");
  }
}

TEST(cancel_names_the_press_it_ends) {
  Rig g;
  g.Press();             // press 1
  g.ctl.cancel.store(1);  // cancelled before the worker saw it: never starts
  g.Step();
  CHECK(g.t.reqs.empty() && g.v().phase == gv::Phase::Idle);
  g.Press();             // press 2: newer than the cancel
  g.Step();
  CHECK(g.t.reqs.size() == 1 && g.v().phase == gv::Phase::Talking && g.v().turn == 2);
  // A press never released (the capture thread died) still ends.
  g.Talk(600);
  g.Step(gv::kHoldMaxMs);
  for (int i = 0; i < 5; ++i) g.Step();
  CHECK(g.v().phase == gv::Phase::Sending);
}

TEST(long_replies_clip_visibly) {
  auto start = [](Rig& g) -> uint64_t {
    g.Press();
    g.Step();
    g.Talk(600);
    g.Release();
    for (int i = 0; i < 5; ++i) g.Step();
    g.Ack();
    Req* sub = g.t.ByPath("/chat/subscribe");
    g.Head(sub->id, 200);
    return sub->id;
  };
  // 1.5 KB of three-byte characters (each \u00e9 is 2 bytes; mix in \u4e2d, 3 bytes): fits the 2 KB reply whole.
  std::string mid;
  for (int i = 0; i < 500; ++i) mid += "\\u4e2d";
  {
    Rig g;
    uint64_t sub = start(g);
    g.Body(sub, Event("message.assistant", "a1", "m1", mid.c_str(), 1));
    g.Step();
    CHECK(std::strlen(g.v().reply) == 1500 && !g.v().reply_clipped);
  }
  // A full message over 2 KB: cut on a character boundary, flagged.
  {
    std::string big;
    for (int i = 0; i < 1000; ++i) big += "\\u4e2d";
    Rig g;
    uint64_t sub = start(g);
    g.Body(sub, Event("message.assistant", "a1", "m1", big.c_str(), 1));
    g.Step();
    const size_t n = std::strlen(g.v().reply);
    CHECK(n == 2046 && n % 3 == 0 && g.v().reply_clipped);
  }
  // Deltas accumulating past 2 KB: the streaming text and the final are flagged.
  {
    Rig g;
    uint64_t sub = start(g);
    g.Body(sub, Event("delta.message_start", "a1", "m1", nullptr, 1));
    for (int k = 0; k < 10; ++k) {
      std::string part;
      for (int i = 0; i < 100; ++i) part += "\\u4e2d";
      g.Body(sub, Event("delta.text_append", "a1", "m1", part.c_str(), 2 + k));
    }
    g.Step();
    CHECK(g.v().reply_clipped && std::strlen(g.v().reply) <= gv::kReplyMax - 1);
    g.Body(sub, Event("delta.message_done", "a1", "m1", nullptr, 20));
    g.Step();
    CHECK(g.v().reply_clipped && std::strlen(g.v().reply) % 3 == 0);
  }
}

// Front + Client together, as GigaNetwork runs them.
struct FrontRig : Rig {
  FrontRig() { front.Init(ring, ctl); }
  void Work(uint64_t dt = 10) {
    Step(dt);
    front.Publish(client.last_press(), client.Active(), ready, client.talking_press(), client.view().phase);
  }
  bool RingZero() const {
    for (uint8_t b : ringMem) if (b) return false;
    return true;
  }
  gv::Front front;
};

TEST(no_pcm_waits_after_a_turn_ends) {
  int16_t pcm[320];
  for (int16_t& x : pcm) x = 0x1234;
  {
    FrontRig g;
    g.Work();
    CHECK(!g.front.AcceptingAudio());  // no press held
    CHECK(g.front.Press());
    CHECK(g.front.AcceptingAudio());  // taken by nobody yet: pre-roll accepted
    CHECK(g.front.Audio(pcm, 320));  // pre-roll before the worker takes the press: kept
    g.Work();
    CHECK(g.v().phase == gv::Phase::Talking && g.front.AcceptingAudio() && g.front.Audio(pcm, 320));
    // The turn fails (the session drops mid-note).
    g.End(g.t.ByPath("/chat/stream")->id, false);
    g.Work();
    CHECK(g.v().phase == gv::Phase::Failed);
    CHECK(!g.front.AcceptingAudio());  // the capture stops here, without a cancel
    CHECK(!g.front.Audio(pcm, 320));  // refused once the worker said the note stopped
    CHECK(g.mem[0] == 0 && std::all_of(g.mem.begin(), g.mem.end(), [](uint8_t b) { return b == 0; }));  // stage/chunk/ack/row
    CHECK(std::string(g.v().error) == "LOST CONNECTION TO MUSE");  // the error stays
    CHECK(g.RingZero());  // nothing of the press is left in the backlog
  }
  {
    // Audio pushed in the instant before the worker published the end is dropped next step.
    FrontRig g;
    g.Work();
    CHECK(g.front.Press());
    g.Work();
    g.End(g.t.ByPath("/chat/stream")->id, false);
    g.Step();  // ended, not yet published
    CHECK(g.front.Audio(pcm, 320));
    g.front.Publish(g.client.last_press(), g.client.Active(), true, g.client.talking_press());
    g.Work();
    CHECK(g.RingZero());
  }
  {
    // The 20 s cap: audio beyond it is dropped, not kept for later.
    FrontRig g;
    g.Work();
    CHECK(g.front.Press());
    g.Work();
    for (int i = 0; i < 1100 && g.v().phase == gv::Phase::Talking; ++i) {
      (void)g.front.Audio(pcm, 320);
      g.Work(20);
    }
    g.Work();
    CHECK(g.v().phase == gv::Phase::Sending && !g.front.Audio(pcm, 320));
    CHECK(g.RingZero());
  }
  {
    // A cancel zeroes the press's queued audio but keeps a newer press's pre-roll.
    FrontRig g;
    g.Work();
    CHECK(g.front.Press());
    g.Work();
    CHECK(g.front.Audio(pcm, 320));
    g.front.Cancel();
    g.Work();
    CHECK(g.v().phase == gv::Phase::Idle && g.RingZero());
  }
}

TEST(pre_roll_of_a_press_never_started_is_zeroed) {
  int16_t pcm[320];
  for (int16_t& x : pcm) x = 0x2222;
  {
    // Cancelled before the worker picked it up.
    FrontRig g;
    g.Work();
    CHECK(g.front.Press());
    for (int i = 0; i < 5; ++i) CHECK(g.front.Audio(pcm, 320));  // 100 ms pre-roll
    g.front.Cancel();
    g.Work();
    CHECK(g.t.reqs.empty() && g.RingZero() && g.front.phase() == gv::Phase::Idle);
  }
  {
    // The session dropped before pickup: refused, the old reply kept, the pre-roll zeroed.
    FrontRig g;
    g.Work();
    CHECK(g.front.Press());
    for (int i = 0; i < 5; ++i) CHECK(g.front.Audio(pcm, 320));
    g.ready = false;
    g.Work();
    CHECK(g.front.phase() == gv::Phase::Failed && std::string(g.v().error) == "CAN'T REACH MUSE");
    CHECK(g.RingZero());
  }
  {
    // Another owner and a dropped session before pickup: no text of the old owner survives.
    FrontRig g;
    g.Work();
    CHECK(g.front.Press());
    g.press = g.ctl.press.load();  // Talk() pushes for this press
    g.Work();
    g.Talk(600);
    g.Release();
    for (int i = 0; i < 5; ++i) g.Work();
    g.Ack();
    Req* sub = g.t.ByPath("/chat/subscribe");
    g.Head(sub->id, 200);
    g.Body(sub->id, Event("message.assistant", "a1", "m1", "old owner's reply", 1));
    g.Work();
    g.Work(3100);
    CHECK(g.front.phase() == gv::Phase::Done && std::string(g.v().reply) == "old owner's reply");
    CHECK(g.front.Press());
    for (int i = 0; i < 5; ++i) CHECK(g.front.Audio(pcm, 320));
    g.owner = 99;
    g.ready = false;
    g.Work();
    CHECK(g.v().reply[0] == '\0' && g.v().heard[0] == '\0' && g.RingZero());
    CHECK(std::string(g.v().error) == "CAN'T REACH MUSE");
  }
  {
    // A newer press not yet taken keeps its pre-roll while the older one is dropped.
    FrontRig g;
    g.Work();
    CHECK(g.front.Press());  // press 1
    CHECK(g.front.Audio(pcm, 320));
    g.front.Cancel();
    g.Work();  // press 1 taken (cancelled), its audio zeroed
    CHECK(g.RingZero() && g.front.Press());  // press 2, not yet taken
    CHECK(g.front.Audio(pcm, 320));
    g.Step();  // before Publish: the worker takes press 2 and starts it
    g.front.Publish(g.client.last_press(), g.client.Active(), true, g.client.talking_press(), g.v().phase);
    CHECK(g.v().phase == gv::Phase::Talking && g.v().turn == 2);
  }
}

TEST(backlog_drop_before_pickup_fails_that_press) {
  int16_t pcm[2048] = {};
  {
    FrontRig g;
    g.Work();
    CHECK(g.front.Press());
    bool refused = false;
    for (size_t i = 0; i < gv::kRingBytes / sizeof(pcm) + 2 && !refused; ++i) refused = !g.front.Audio(pcm, 2048);  // worker stalled
    CHECK(refused && g.ring.last_drop_press() == 1);
    g.Work();  // the worker takes press 1: the gap is not forgiven
    CHECK(g.v().phase == gv::Phase::Failed && std::string(g.v().error) == "CAN'T KEEP UP");
    CHECK(g.t.reqs.empty() && !g.front.AcceptingAudio() && g.RingZero());
    // The next press is not failed by the older press's drop.
    CHECK(g.front.Press());
    CHECK(g.front.Audio(pcm, 320));
    g.Work();
    CHECK(g.v().phase == gv::Phase::Talking && g.v().turn == 2);
  }
  {
    // A drop while talking still fails the turn at once (no 30 s wait for a release).
    FrontRig g;
    g.Work();
    CHECK(g.front.Press());
    g.Work();
    g.t.sendBusy = 1000000;
    bool refused = false;
    for (size_t i = 0; i < gv::kRingBytes / sizeof(pcm) + 8 && !refused; ++i) {
      refused = !g.front.Audio(pcm, 2048);
      if (i % 4 == 0) g.Work();
    }
    CHECK(refused);
    g.Work();
    CHECK(g.v().phase == gv::Phase::Failed && std::string(g.v().error) == "CAN'T KEEP UP");
    CHECK(g.t.ByPath("/chat/stream")->cancelled && g.RingZero());
  }
}

TEST(send_stall_after_release_fails_and_eof_once) {
  {
    // The outbound slot never frees after the release: failed in 15 s, not Talking for minutes.
    Rig g;
    g.Press();
    g.Step();
    g.Talk(1000);
    g.t.sendBusy = 100000000;
    g.Release();
    uint64_t released = g.now;
    for (int i = 0; i < 3000 && g.v().phase == gv::Phase::Talking; ++i) g.Step(10);
    CHECK(g.v().phase == gv::Phase::Failed && std::string(g.v().error) == "CAN'T KEEP UP");
    CHECK(g.now - released >= gv::kSendStallMs && g.now - released < gv::kSendStallMs + 100);
    CHECK(g.t.ByPath("/chat/stream")->cancelled);
  }
  {
    // Never released and nothing arriving: the hold cap releases at 30 s; a stuck send ends by 45 s.
    Rig g;
    g.Press();
    g.Step();
    g.Talk(600);
    g.t.sendBusy = 100000000;
    for (int i = 0; i < 6000 && g.v().phase == gv::Phase::Talking; ++i) g.Step(10);
    CHECK(g.v().phase == gv::Phase::Failed && g.now - 1000 <= gv::kTalkCapMs + 100);
  }
  {
    // The EOF is sent once; diagnostics describe the turn without ids or text.
    Rig g;
    g.Press();
    g.Step();
    g.Talk(600);
    g.Release();
    for (int i = 0; i < 10; ++i) g.Step();
    gv::Diagnostics d = g.client.diagnostics(g.now);
    CHECK(d.phase == gv::Phase::Sending && d.view_phase == gv::Phase::Sending && d.released && d.final_sent);
    CHECK(d.note_open && d.sub_open && !d.chunk_pending && d.pcm_bytes == 600u * 32u && d.final_attempts == 1);
    CHECK(d.press == 1 && d.release_seen == 1 && d.end_age_ms > 0 && d.turn_age_ms > d.end_age_ms);
    size_t ends = 0;
    for (const auto& line : g.t.log) ends += line == "send /chat/stream end" ? 1 : 0;
    CHECK(ends == 1);
    g.Ack();
    g.Step();
    d = g.client.diagnostics(g.now);
    CHECK(d.phase == gv::Phase::Waiting && d.ack_parsed && d.note_http == 200 && d.note_done && d.note_complete);
  }
}

TEST(unthreaded_assistant_rows_are_not_shown) {
  Rig g;
  g.Press();
  g.Step();
  g.Talk(600);
  g.Release();
  for (int i = 0; i < 5; ++i) g.Step();
  g.Ack();
  Req* sub = g.t.ByPath("/chat/subscribe");
  g.Head(sub->id, 200);
  // Another chat turn's reply naming no request: never shown.
  g.Body(sub->id, Event("message.assistant", "zz", nullptr, "someone else's reply", 1));
  g.Body(sub->id, Event("delta.message_start", "yy", nullptr, nullptr, 2));
  g.Body(sub->id, Event("delta.text_append", "yy", nullptr, "also not ours", 3));
  g.Body(sub->id, Event("delta.message_done", "yy", nullptr, nullptr, 4));
  g.Step();
  CHECK(g.v().reply[0] == '\0' && g.v().phase == gv::Phase::Waiting);
  // A message whose start named the note: its later unparented deltas belong to it.
  g.Body(sub->id, Event("delta.message_start", "a1", "m1", nullptr, 5));
  g.Body(sub->id, Event("delta.text_append", "a1", nullptr, "ours", 6));
  g.Body(sub->id, Event("delta.message_done", "a1", nullptr, nullptr, 7));
  g.Step();
  CHECK(std::string(g.v().reply) == "ours");
}

int main() {
  struct { const char* name; void (*fn)(); } tests[] = {
      {"note_head_matches_sdk", note_head_matches_sdk},
      {"wav_header_and_base64", wav_header_and_base64},
      {"pcm_ring_tags_presses_and_bounds", pcm_ring_tags_presses_and_bounds},
      {"pcm_ring_cursor_wraps_at_2_pow_32", pcm_ring_cursor_wraps_at_2_pow_32},
      {"front_refuses_unless_allowed_and_idle", front_refuses_unless_allowed_and_idle},
      {"full_turn_note_subscribe_reply", full_turn_note_subscribe_reply},
      {"rows_split_oversized_and_early", rows_split_oversized_and_early},
      {"short_note_and_not_ready", short_note_and_not_ready},
      {"cancel_and_replaced_press_never_mix_audio", cancel_and_replaced_press_never_mix_audio},
      {"owner_change_clears_everything", owner_change_clears_everything},
      {"stream_table_full_waits_then_fails", stream_table_full_waits_then_fails},
      {"backpressure_and_overflow", backpressure_and_overflow},
      {"twenty_second_cap_finishes_without_release", twenty_second_cap_finishes_without_release},
      {"errors_use_sdk_wording", errors_use_sdk_wording},
      {"cancel_names_the_press_it_ends", cancel_names_the_press_it_ends},
      {"long_replies_clip_visibly", long_replies_clip_visibly},
      {"no_pcm_waits_after_a_turn_ends", no_pcm_waits_after_a_turn_ends},
      {"unthreaded_assistant_rows_are_not_shown", unthreaded_assistant_rows_are_not_shown},
      {"pre_roll_of_a_press_never_started_is_zeroed", pre_roll_of_a_press_never_started_is_zeroed},
      {"backlog_drop_before_pickup_fails_that_press", backlog_drop_before_pickup_fails_that_press},
      {"send_stall_after_release_fails_and_eof_once", send_stall_after_release_fails_and_eof_once},
  };
  int failed = 0;
  for (auto& t : tests) {
    int before = g_failures;
    t.fn();
    bool ok = g_failures == before;
    failed += ok ? 0 : 1;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", t.name);
  }
  std::printf("%zu tests, %d failed\n", sizeof tests / sizeof tests[0], failed);
  return failed ? 1 : 0;
}
