/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Regression suite for the GIGA voice reply correlation (short-reply fix).
// Expected behaviour = the reference reader (linux/src/musegadget/service.py
// _ReplyReader._route + linux/tests/test_send_and_wait.py ANSWER), made stricter
// where the parent's design says so:
//   - the ack's session_id is the chat; rows of another chat are ignored before
//     any seq bookkeeping, and neither open nor close the answer window;
//   - the note's own message.user opens the window; any other message.user on
//     the same chat closes it;
//   - a parentless or self-parented assistant event is taken only while the
//     window is open AND the row's chat positively matches the ack's; its id is
//     then a bound reply (bounded set);
//   - an event naming the note (or a bound reply) as parent always counts; an
//     explicit foreign parent never does, even for a bound reply id;
//   - rows before the ack are held (bounded, FIFO) and replayed at the ack; an
//     overflow, a dropped, malformed or over-limit row closes the window (fail closed).
// Synthetic data only (fixtures from voice-reply-schema-review). Each TEST reports
// PASS/FAIL; the exit code is the number of failed tests.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "voice/giga_voice.h"

namespace gv = giga::voice;

static int g_checks = 0, g_failures = 0;
#define CHECK(c)                                                              \
  do {                                                                        \
    ++g_checks;                                                               \
    if (!(c)) {                                                               \
      ++g_failures;                                                           \
      std::printf("    CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #c);    \
    }                                                                         \
  } while (0)

#ifndef FIXTURES
#error FIXTURES must name the voice-reply-schema-review directory
#endif

static std::string Fixture(const char* name) {
  std::ifstream f(std::string(FIXTURES) + "/" + name, std::ios::binary);
  std::stringstream s;
  s << f.rdbuf();
  return s.str();
}

struct Req {
  uint64_t id;
  std::string path, body;
  bool ended{false}, cancelled{false};
};

class FakeTransport final : public gv::Transport {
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
    for (auto& r : reqs)
      if (r.id == id && !r.ended && !r.cancelled) {
        r.body.append(reinterpret_cast<const char*>(data), len);
        r.ended = end;
        return gv::Io::Ok;
      }
    return gv::Io::Failed;
  }
  void Cancel(uint64_t id) noexcept override {
    for (auto& r : reqs)
      if (r.id == id) r.cancelled = true;
  }
  uint64_t Random() noexcept override { return 7; }
  Req* ByPath(const char* p) {
    Req* last = nullptr;
    for (auto& r : reqs)
      if (r.path == p) last = &r;
    return last;
  }
  std::vector<Req> reqs;
  uint64_t next{11};
};

static const char kAck[] = "{\"message_id\":\"u1\",\"session_id\":\"main\"}";

struct Rig {
  Rig() {
    ringMem.resize(gv::kRingBytes);
    (void)ring.Init(ringMem.data(), ringMem.size());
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
    client.Step(now, 7, true, "homelink-rig");
  }
  // Press, 0.6 s of audio, release: the note is sent and the subscription open.
  void Note() {
    ctl.press.store(1);
    Step();
    int16_t pcm[320] = {};
    for (int i = 0; i < 30; ++i) {
      (void)ring.Push(1, pcm, 320);
      Step(20);
    }
    ctl.release.store(1);
    for (int i = 0; i < 6; ++i) Step();
    sub = t.ByPath("/chat/subscribe") ? t.ByPath("/chat/subscribe")->id : 0;
    note = t.ByPath("/chat/stream") ? t.ByPath("/chat/stream")->id : 0;
    client.OnHead(sub, 200);
  }
  void Ack(const char* json = kAck) {
    client.OnHead(note, 200);
    client.OnBody(note, reinterpret_cast<const uint8_t*>(json), std::strlen(json));
    client.OnEnd(note, true, false);
    Step();
  }
  // Feeds `s` on the subscription in chunks of `chunk` bytes (0: whole).
  void Rows(const std::string& s, size_t chunk = 0) {
    if (!chunk) chunk = s.size();
    for (size_t o = 0; o < s.size(); o += chunk) {
      const size_t n = std::min(chunk, s.size() - o);
      client.OnBody(sub, reinterpret_cast<const uint8_t*>(s.data() + o), n);
    }
    Step();
  }
  void Settle() {
    for (int i = 0; i < 40 && client.view().phase != gv::Phase::Done && client.view().phase != gv::Phase::Failed; ++i)
      Step(200);
  }
  void TimeOut() {
    for (int i = 0; i < 700 && client.view().phase != gv::Phase::Done && client.view().phase != gv::Phase::Failed; ++i)
      Step(100);
  }
  std::string reply() const { return client.view().reply; }
  std::string heard() const { return client.view().heard; }
  FakeTransport t;
  std::vector<uint8_t> ringMem, mem;
  gv::PcmRing ring;
  gv::Controls ctl;
  gv::Client client;
  uint64_t now{1000}, sub{0}, note{0};
};

// One NDJSON row. chat nullptr: no session_id. parent: parent_message_id; replyTo: reply_to_message_id.
static std::string Row(const char* event, const char* id, const char* chat, const char* text = nullptr,
                       const char* parent = nullptr, const char* replyTo = nullptr, const char* role = nullptr,
                       int seq = 0, const char* textKey = "text") {
  std::string s = "{\"type\":\"event\"";
  if (seq) s += ",\"seq\":" + std::to_string(seq);
  s += std::string(",\"event\":\"") + event + "\",\"payload\":{";
  bool first = true;
  auto add = [&](const char* k, const char* v) {
    if (!v) return;
    s += first ? "" : ",";
    first = false;
    s += std::string("\"") + k + "\":\"" + v + "\"";
  };
  add("session_id", chat);
  add("role", role);
  add("message_id", id);
  add("parent_message_id", parent);
  add("reply_to_message_id", replyTo);
  add(textKey, text);
  return s + "}}\n";
}
static std::string OwnUser(const char* chat = "main") {
  return Row("message.user", "u1", chat, "what time is it\\n[file:audio/wav note]", nullptr, nullptr, "user");
}
static std::string Answer(const char* id, const char* chat, const char* text) {
  std::string half(text, std::strlen(text) / 2);
  return Row("delta.message_start", id, chat) + Row("delta.text_append", id, chat, half.c_str(), id) +
         Row("delta.text_append", id, chat, text + half.size(), id) +
         Row("delta.message_done", id, chat, text, nullptr, nullptr, nullptr, 0, "display_text");
}

struct Test {
  const char* name;
  void (*fn)();
};
static std::vector<Test>& Tests() {
  static std::vector<Test> t;
  return t;
}
#define TEST(n)                                    \
  static void n();                                 \
  static const bool n##_reg = (Tests().push_back({#n, n}), true); \
  static void n()

// ---- The reference sequence and fixtures A-G ------------------------------------------------

TEST(A_reference_answer_main_chat) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(Fixture("A_reference_answer_main_chat.ndjson"));
  r.Settle();
  CHECK(r.reply() == "It's 3:27 PM");
  CHECK(r.heard() == "what time is it");
  CHECK(r.client.view().phase == gv::Phase::Done);
}

TEST(A_split_at_every_byte) {
  const std::string a = Fixture("A_reference_answer_main_chat.ndjson");
  int bad = 0;
  for (size_t cut = 1; cut < a.size(); ++cut) {
    Rig r;
    r.Note();
    r.Ack();
    r.client.OnBody(r.sub, reinterpret_cast<const uint8_t*>(a.data()), cut);
    r.client.OnBody(r.sub, reinterpret_cast<const uint8_t*>(a.data() + cut), a.size() - cut);
    r.Settle();
    if (r.reply() != "It's 3:27 PM") ++bad;
  }
  CHECK(bad == 0);
}

TEST(B_big_canonical_row_short_text) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(OwnUser());
  r.Rows(Fixture("B_big_canonical_row_short_text.ndjson"), 1500);  // 23.6 KB in WebSocket-sized pieces
  r.Settle();
  CHECK(r.reply() == "It's 3:27 PM");
  CHECK(r.client.view().phase == gv::Phase::Done);
}

TEST(C_transcript_only_not_shown_turn_not_broken) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(OwnUser());
  r.Rows(Fixture("C_big_canonical_row_transcript_only.ndjson"), 1500);
  r.Rows(Row("message.assistant", "r2", "main", "Later.", nullptr, "u1", nullptr, 0, "display_text"));
  r.Settle();
  CHECK(r.reply() == "Later.");  // the transcript-only row shows nothing and breaks nothing
}

TEST(D_huge_foreign_row_skipped_and_closes_window) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(OwnUser());
  r.Rows(Fixture("D_huge_unrelated_rows.ndjson"), 4096);  // 300 KB foreign row, then a parentless app answer
  r.Step(100);
  CHECK(r.reply().empty());  // the window closed at the over-limit row: "For the app" never shows
  r.Rows(Row("message.assistant", "r1", "main", "Four.", nullptr, "u1", nullptr, 0, "display_text"));
  r.Settle();
  CHECK(r.reply() == "Four.");  // an explicit reply to the note still counts
  const gv::Diagnostics d = r.client.diagnostics(r.now);
  CHECK(d.rows_parsed >= 2);
}

TEST(D_only_times_out_as_no_matching_reply) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(OwnUser());
  r.Rows(Fixture("D_huge_unrelated_rows.ndjson"), 4096);
  r.TimeOut();
  CHECK(r.client.view().phase == gv::Phase::Failed);
  CHECK(std::string(r.client.view().error) == "NO MATCHING REPLY FROM MUSE");  // not "REPLY TOO LONG"
  const gv::Diagnostics d = r.client.diagnostics(r.now);
  CHECK(d.rows_parsed > 0);  // diagnostics survive the terminal state
  CHECK(d.wire_records_over_limit >= 1 && d.wire_record_peak >= 300000u);
}

TEST(E_other_user_closes_window_known_reply_continues) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(Fixture("E_window_closed_by_other_user_message.ndjson"));
  r.Settle();
  CHECK(r.reply() == "Four.");
  CHECK(r.reply().find("For the app") == std::string::npos);
}

TEST(F_other_chat_ignored_even_naming_note) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(OwnUser());
  r.Rows(Fixture("F_other_chat.ndjson"));
  r.Step(100);
  CHECK(r.reply().empty());
}

TEST(G_escapes_utf8_surrogates_exact_every_split) {
  const std::string g = Fixture("G_escapes_and_utf8.ndjson");
  // Exact decode; \t may arrive as a tab or (sanitized for the screen) a space: see the control test.
  const std::string want = "Caf\xc3\xa9 \xe2\x98\x95 \xf0\x9f\x98\x80 \"q\" \\ tab end";
  int bad = 0;
  for (size_t cut = 0; cut < g.size(); ++cut) {
    Rig r;
    r.Note();
    r.Ack();
    r.Rows(OwnUser());
    if (cut) r.client.OnBody(r.sub, reinterpret_cast<const uint8_t*>(g.data()), cut);
    r.client.OnBody(r.sub, reinterpret_cast<const uint8_t*>(g.data() + cut), g.size() - cut);
    r.Settle();
    std::string got = r.reply();
    std::replace(got.begin(), got.end(), '\t', ' ');
    if (got != want) ++bad;
  }
  CHECK(bad == 0);
}

// Recommendation (not in the SDK contract): C0 controls other than \n, DEL and
// bidi overrides never reach the caption raw (the earlier client and
// muse_chat_link.c turned \t \r \b \f into spaces).
TEST(control_characters_not_rendered_raw) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(OwnUser());
  r.Rows("{\"type\":\"event\",\"event\":\"message.assistant\",\"payload\":{\"session_id\":\"main\",\"message_id\":"
         "\"r1\",\"reply_to_message_id\":\"u1\",\"display_text\":\"a\\u0007b\\u001bc\\rd\\be\\u007ff\\tg\"}}\n");
  r.Settle();
  const std::string out = r.reply();
  bool raw = false;
  for (unsigned char c : out) raw |= (c < 0x20 && c != '\n') || c == 0x7f;
  CHECK(!out.empty() && !raw);
}

// ---- Window, session and parent rules -------------------------------------------------------

TEST(no_ack_never_renders) {
  Rig r;
  r.Note();
  r.Rows(OwnUser() + Answer("r1", "main", "Four."));
  r.TimeOut();
  CHECK(r.reply().empty());
  CHECK(r.client.view().phase == gv::Phase::Failed);
}

TEST(no_own_user_row_parentless_never_renders) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(Answer("r1", "main", "Not ours."));
  r.Step(100);
  CHECK(r.reply().empty());
  r.Rows(Row("message.assistant", "r2", "main", "Ours.", nullptr, "u1", nullptr, 0, "display_text"));
  r.Settle();
  CHECK(r.reply() == "Ours.");  // explicit parent = the note: always counts
}

TEST(parentless_needs_positive_session_match) {
  {
    Rig r;  // rows carry no session_id: no positive match
    r.Note();
    r.Ack();
    r.Rows(OwnUser(nullptr) + Answer("r1", nullptr, "Unproven."));
    r.Step(100);
    CHECK(r.reply().empty());
  }
  {
    Rig r;  // the ack carries no session_id and no own user row: no chat known, refused
    r.Note();
    r.Ack("{\"message_id\":\"u1\"}");
    r.Rows(Answer("r1", "main", "Unproven."));
    r.Step(100);
    CHECK(r.reply().empty());
    const gv::Diagnostics d = r.client.diagnostics(r.now);
    CHECK(!d.ack_session_known && !d.scope_session_known);
  }
  {
    Rig r;  // no ack session: the exact own user row's chat is learned, then positively matched
    r.Note();
    r.Ack("{\"message_id\":\"u1\"}");
    r.Rows(OwnUser() + Answer("r1", "side", "Other chat.") + Answer("r2", "main", "Four."));
    r.Settle();
    CHECK(r.reply() == "Four.");
    const gv::Diagnostics d = r.client.diagnostics(r.now);
    CHECK(!d.ack_session_known && d.scope_session_known && d.session_from_user);
  }
  {
    Rig r;  // a chat is never learned from an unbound delta
    r.Note();
    r.Ack("{\"message_id\":\"u1\"}");
    r.Rows(Answer("r1", "main", "Unproven.") + OwnUser(nullptr) + Answer("r2", "main", "Still unproven."));
    r.Step(100);
    CHECK(r.reply().empty());
  }
  {
    Rig r;  // "main" vs "main-2": exact match only
    r.Note();
    r.Ack();
    r.Rows(OwnUser() + Answer("r1", "main-2", "Prefix chat."));
    r.Step(100);
    CHECK(r.reply().empty());
  }
}

TEST(ack_session_under_result) {
  Rig r;
  r.Note();
  r.Ack("{\"result\":{\"message_id\":\"u1\",\"session_id\":\"main\"}}");
  r.Rows(OwnUser() + Answer("r1", "main", "Four."));
  r.Settle();
  CHECK(r.reply() == "Four.");
}

TEST(other_chat_user_row_does_not_close_window) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(OwnUser() + Row("message.user", "s1", "side", nullptr, nullptr, nullptr, "user") +
         Answer("r1", "main", "Four."));
  r.Settle();
  CHECK(r.reply() == "Four.");
}

TEST(foreign_app_turn_interleaved) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(OwnUser() + Row("delta.message_start", "r1", "main") +
         Row("delta.text_append", "r1", "main", "Fo", "r1") +
         Row("message.user", "app-1", "main", nullptr, nullptr, nullptr, "user") +
         Answer("app-answer", "main", "For the app") +
         Row("delta.text_append", "r1", "main", "ur.", "r1") +
         Row("delta.message_done", "r1", "main", "Four.", nullptr, nullptr, nullptr, 0, "display_text"));
  r.Settle();
  CHECK(r.reply() == "Four.");
}

TEST(explicit_foreign_parent_rejected_even_for_bound_reply) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(OwnUser() + Row("delta.message_start", "r1", "main") + Row("delta.text_append", "r1", "main", "Mine", "r1"));
  r.Rows(Row("delta.text_append", "r1", "main", " LEAK", "other-note"));  // a bound id with a foreign parent
  r.Rows(Row("delta.message_done", "r1", "main", nullptr));
  r.Settle();
  CHECK(r.reply().find("LEAK") == std::string::npos);
}

TEST(self_parent_does_not_poison_later_reply) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(OwnUser() + Row("delta.text_append", "r1", "main", "Hi", "r1"));  // self-parent seen first
  r.Rows(Row("message.assistant", "r1", "main", "Hi there", nullptr, "u1", nullptr, 0, "display_text"));
  r.Settle();
  CHECK(r.reply() == "Hi there");
}

TEST(explicit_future_parent_reply_accepted) {
  Rig r;  // the note's id as parent, window never opened (no own user row seen)
  r.Note();
  r.Ack();
  r.Rows(Row("delta.message_start", "r1", "main", nullptr, "u1") + Row("delta.text_append", "r1", "main", "Yes", "u1") +
         Row("delta.message_done", "r1", "main", "Yes", "u1", nullptr, nullptr, 0, "display_text"));
  r.Settle();
  CHECK(r.reply() == "Yes");
}

TEST(id_prefix_collisions_blocked) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(OwnUser() + Row("delta.message_start", "r1", "main") + Row("delta.text_append", "r1", "main", "A", "r1"));
  r.Rows(Row("message.user", "u10", "main", nullptr, nullptr, nullptr, "user"));  // closes: u10 is not u1
  r.Rows(Row("delta.text_append", "r10", "main", "LEAK1", "r10") + Row("message.assistant", "x", "main", "LEAK2",
                                                                        nullptr, "u1x", nullptr, 0, "display_text"));
  std::string longId(200, 'r');  // over any id buffer, with the bound id as its prefix
  longId[1] = '1';
  longId[0] = 'r';
  r.Rows(Row("delta.text_append", longId.c_str(), "main", "LEAK3", longId.c_str()));
  r.Rows(Row("delta.message_done", "r1", "main", "A", nullptr, nullptr, nullptr, 0, "display_text"));
  r.Settle();
  CHECK(r.reply() == "A");
}

TEST(seq_of_other_chat_does_not_drop_ours) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(OwnUser() + Row("delta.message_start", "zz", "side", nullptr, nullptr, nullptr, nullptr, 900));
  r.Rows(Row("delta.message_start", "r1", "main", nullptr, nullptr, nullptr, nullptr, 5) +
         Row("delta.text_append", "r1", "main", "Four.", "r1", nullptr, nullptr, 6) +
         Row("delta.message_done", "r1", "main", "Four.", nullptr, nullptr, nullptr, 7, "display_text"));
  r.Settle();
  CHECK(r.reply() == "Four.");
}

TEST(malformed_row_closes_window) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(OwnUser() + Row("delta.message_start", "r1", "main") + Row("delta.text_append", "r1", "main", "Mine", "r1"));
  r.Rows("{\"type\":\"event\",\"event\":\"message.user\",\"payload\":{\"session_id\":\"main\",\"message_id\":\"a\n");
  r.Rows(Answer("app", "main", "LEAK"));  // parentless after an unreadable row: window closed
  r.Rows(Row("delta.message_done", "r1", "main", "Mine.", nullptr, nullptr, nullptr, 0, "display_text"));
  r.Settle();
  CHECK(r.reply().find("LEAK") == std::string::npos);
  CHECK(r.reply() == "Mine.");  // a known reply id stays safe
}

// ---- Before the ack -----------------------------------------------------------------------

TEST(pre_ack_rows_replayed_in_order) {
  Rig r;
  r.Note();
  r.Rows(OwnUser() + Row("delta.message_start", "r1", "main") + Row("delta.text_append", "r1", "main", "On", "r1") +
         Row("delta.text_append", "r1", "main", "e, t", "r1") + Row("delta.text_append", "r1", "main", "wo, ", "r1") +
         Row("delta.text_append", "r1", "main", "three.", "r1") +
         Row("delta.message_done", "r1", "main", "One, two, three.", nullptr, nullptr, nullptr, 0, "display_text"));
  r.Ack();
  r.Settle();
  CHECK(r.reply() == "One, two, three.");
}

TEST(pre_ack_overflow_fails_closed) {
  Rig r;
  r.Note();
  std::string rows = OwnUser();
  for (size_t i = 0; i < gv::kEarlyEvents + 4; ++i) rows += Row("delta.message_start", "s", "main");  // > kEarlyEvents
  rows += Answer("r1", "main", "Unproven.");
  r.Rows(rows);
  r.Ack();
  r.Step(100);
  CHECK(r.reply().empty());  // the backlog cannot be trusted after an overflow: nothing shown
  // The parent's design ends the turn at the ack (fail closed), with diagnostics kept.
  CHECK(r.client.view().phase == gv::Phase::Failed);
  r.Rows(Row("message.assistant", "r9", "main", "Explicit.", nullptr, "u1", nullptr, 0, "display_text"));
  r.Settle();
  CHECK(r.reply().empty());
  CHECK(r.client.diagnostics(r.now).early_event_overflows >= 1);
}

// ---- Bounds ---------------------------------------------------------------------------------

TEST(pre_ack_text_pool_overflow_fails_closed) {
  Rig r;
  r.Note();
  std::string chunk(1800, 'z');
  std::string rows = OwnUser() + Row("delta.message_start", "r1", "main");
  for (int i = 0; i < 6; ++i) rows += Row("delta.text_append", "r1", "main", chunk.c_str(), "r1");  // > 8 KiB of text
  rows += Row("delta.message_done", "r1", "main", nullptr);
  r.Rows(rows);
  r.Ack();
  r.Step(100);
  CHECK(r.reply().find("zzzz") == std::string::npos);  // nothing shown from an overflowed backlog
  const gv::Diagnostics d = r.client.diagnostics(r.now);
  CHECK(d.early_event_overflows >= 1);
}

TEST(pre_ack_long_text_within_pool_kept) {
  Rig r;
  r.Note();
  std::string chunk(1500, 'y');
  std::string rows = OwnUser() + Row("delta.message_start", "r1", "main") +
                     Row("delta.text_append", "r1", "main", chunk.c_str(), "r1") +
                     Row("delta.message_done", "r1", "main", nullptr);
  r.Rows(rows);
  r.Ack();
  r.Settle();
  CHECK(r.reply() == chunk);  // 1.5 KB before the ack is not clipped
}

TEST(diagnostics_counters_reasons) {
  Rig r;
  r.Note();
  r.Ack();
  r.Rows(OwnUser() + Row("message.assistant", "f1", "side", "x", nullptr, "u1") +
         Row("delta.text_append", "q1", "main", "x", "someone") +
         Row("message.user", "app", "main", nullptr, nullptr, nullptr, "user") + Answer("a2", "main", "x"));
  r.Step(50);
  const gv::Diagnostics d = r.client.diagnostics(r.now);
  CHECK(d.rows_other_chat >= 1 && d.rows_foreign_parent >= 1 && d.other_user_boundaries >= 1 && d.rows_unbound >= 1);
  CHECK(d.ack_session_known && d.scope_session_known && !d.answer_window);
}

TEST(reply_and_heard_bounds) {
  Rig r;
  r.Note();
  r.Ack();
  std::string big(3000, 'x');
  std::string user = Row("message.user", "u1", "main", std::string(400, 'h').c_str(), nullptr, nullptr, "user");
  r.Rows(user + Row("message.assistant", "r1", "main", big.c_str(), nullptr, "u1", nullptr, 0, "display_text"));
  r.Settle();
  CHECK(std::strlen(r.client.view().reply) <= gv::kReplyMax - 1 && r.client.view().reply_clipped);
  CHECK(std::strlen(r.client.view().heard) <= gv::kHeardMax - 1);
}

TEST(memory_gate_unchanged) {
  CHECK(gv::Client::kMemory <= 28725u + 1024u);  // the decoder lives in the existing row workspace
  CHECK(sizeof(gv::Client) <= 32u * 1024u);
}

int main() {
  int failed = 0;
  for (const Test& t : Tests()) {
    const int before = g_failures;
    t.fn();
    const bool ok = g_failures == before;
    failed += ok ? 0 : 1;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", t.name);
  }
  std::printf("%zu tests, %d failed, %d/%d checks failed\n", Tests().size(), failed, g_failures, g_checks);
  return failed;
}
