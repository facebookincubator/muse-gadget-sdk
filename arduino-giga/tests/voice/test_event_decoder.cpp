/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Event decoder: the public-schema fixtures A-G and adversarial lines.
#include <fstream>
#include <sstream>

#include "event_test_support.h"

using namespace evtest;

static std::string dir;
static std::string Load(const char* name) {
  std::ifstream f(dir + "/" + name, std::ios::binary);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}
static std::string Line(const std::string& json) { return json + "\n"; }
// The only event of a run, kept past the run (the runs are temporaries).
static const WireEvent* One(const Got& g) {
  static WireEvent last;
  if (g.events.size() != 1) return nullptr;
  last = g.events[0];
  return &last;
}

static void Fixtures() {
  // A: the reference answer (linux/tests/test_send_and_wait.py ANSWER shape).
  std::string a = Load("A_reference_answer_main_chat.ndjson");
  Got g = Once(a);
  CHECK(g.events.size() == 7);
  if (g.events.size() == 7) {
    const auto& u = g.events[0];
    CHECK(!std::strcmp(u.event, "message.user") && !std::strcmp(u.msg, "u1") && !std::strcmp(u.role, "user") &&
          !std::strcmp(u.session, "main") && !std::strcmp(u.text, "what time is it\n[file:audio/wav note]"));
    CHECK(!std::strcmp(g.events[2].event, "delta.message_start") && !std::strcmp(g.events[2].msg, "r1") &&
          !g.events[2].reply_to[0]);
    CHECK(!std::strcmp(g.events[3].event, "delta.text_append") && !std::strcmp(g.events[3].reply_to, "r1") &&
          !std::strcmp(g.events[3].text, "It's 3:27"));  // self-parent, as the source sends it
    CHECK(!std::strcmp(g.events[5].event, "delta.message_done") && !std::strcmp(g.events[5].text, "It's 3:27 PM") &&
          !g.events[5].reply_to[0] && g.events[5].ready);
    for (const auto& e : g.events) CHECK(!e.dropped && !std::strcmp(e.type, "event"));
  }
  CHECK(SplitInvariant(a));
  // B: 23.6 KiB canonical row (widgets + transcript) around a short display_text.
  std::string b = Load("B_big_canonical_row_short_text.ndjson");
  g = Once(b);
  const WireEvent* e = One(g);
  CHECK(e && !e->dropped && !std::strcmp(e->event, "message.assistant") && !std::strcmp(e->msg, "r1") &&
        !std::strcmp(e->reply_to, "u1") && !std::strcmp(e->text, "It's 3:27 PM") && !e->clipped && e->ready &&
        e->wire_bytes == b.size() - 1);
  CHECK(SplitInvariant(b, 6));
  // C: transcript only: a valid event with no text (no flattening).
  g = Once(Load("C_big_canonical_row_transcript_only.ndjson"));
  e = One(g);
  CHECK(e && !e->dropped && !std::strcmp(e->msg, "r1") && !e->text[0] && !std::strcmp(e->reply_to, "u1"));
  // D: a 300 KiB foreign row: dropped (over the line limit), no text; the next rows parse.
  std::string d = Load("D_huge_unrelated_rows.ndjson");
  EventDecoder keep;
  g = Run(d, {4096}, true, &keep);
  CHECK(g.events.size() == 3);
  if (g.events.size() == 3) {
    CHECK(g.events[0].dropped && g.events[0].over_limit && !g.events[0].malformed && !g.events[0].text[0] &&
          !g.events[0].msg[0] && !g.events[0].usable_ids);
    CHECK(!g.events[1].dropped && !std::strcmp(g.events[1].msg, "app-answer"));
    CHECK(!g.events[2].dropped && !std::strcmp(g.events[2].text, "For the app"));
  }
  CHECK(keep.metrics().over_limit == 1 && keep.metrics().largest_dropped > EventDecoder::kLineMax &&
        !std::strcmp(keep.metrics().largest_dropped_event, "message.assistant"));
  // E: interleaved message.user of another client.
  g = Once(Load("E_window_closed_by_other_user_message.ndjson"));
  CHECK(g.events.size() == 8);
  if (g.events.size() == 8) CHECK(!std::strcmp(g.events[3].msg, "app-1") && !std::strcmp(g.events[3].role, "user"));
  // F: another chat's row carries its session.
  e = One(Once(Load("F_other_chat.ndjson")));
  CHECK(e && !std::strcmp(e->session, "side"));
  // G: escapes, \u, surrogate pair, tab.
  std::string gg = Load("G_escapes_and_utf8.ndjson");
  e = One(Once(gg));
  CHECK(e && !std::strcmp(e->text, "Caf\xc3\xa9 \xe2\x98\x95 \xf0\x9f\x98\x80 \"q\" \\ tab\tend"));
  CHECK(SplitInvariant(gg));
  std::printf("fixtures A-G: projected; byte-by-byte and random chunkings agree\n");
}

static void Precedence() {
  // Payload over root whatever the key order; text rank; root "id" is never msg.
  const char* orders[] = {
      R"({"type":"event","event":"delta.message_done","message_id":"root","id":"rid","session_id":"rs","text":"root text","payload":{"id":"pid","display_text":"best","content":"c","session_id":"ps","role":"assistant","display_text_ready":false},"display_text_ready":true})",
      R"({"payload":{"content":"c","display_text":"best","session_id":"ps","display_text_ready":false,"role":"assistant","id":"pid"},"text":"root text","session_id":"rs","id":"rid","message_id":"root","event":"delta.message_done","display_text_ready":true,"type":"event"})"};
  for (const char* j : orders) {
    const WireEvent* e = One(Once(Line(j)));
    CHECK(e && !std::strcmp(e->msg, "root") && !std::strcmp(e->session, "ps") && !std::strcmp(e->text, "best") &&
          !e->ready && !std::strcmp(e->role, "assistant"));
  }
  const WireEvent* e = One(Once(Line(R"({"type":"event","payload":{"id":"pid"},"id":"rid"})")));
  CHECK(e && !std::strcmp(e->msg, "pid"));
  e = One(Once(Line(R"({"type":"event","payload":{"message_id":"pm","id":"pid"},"message_id":"rm"})")));
  CHECK(e && !std::strcmp(e->msg, "pm"));
  e = One(Once(Line(
      R"({"reply_to_message_id":"rr","parent_message_id":"rp","payload":{"parent_message_id":"pp","reply_to_message_id":""}})")));
  CHECK(e && !std::strcmp(e->reply_to, "pp"));  // "" is absent, as `or`
  e = One(Once(Line(R"({"payload":{"reply_to_message_id":null,"session_id":null},"session_id":"rs"})")));
  CHECK(e && !e->dropped && !e->reply_to[0] && !std::strcmp(e->session, "rs"));
  e = One(Once(Line(R"({"event_name":"b","event":"a"})")));
  CHECK(e && !std::strcmp(e->event, "a"));
  e = One(Once(Line(R"({"event_name":"b"})")));
  CHECK(e && !std::strcmp(e->event, "b"));
  e = One(Once(Line(R"({"payload":{"display_text":"","content":"x"}})")));
  CHECK(e && !e->text[0]);  // display_text present (even empty) outranks content
  e = One(Once(Line(R"({"payload":{"display_text":7,"content":"x"}})")));
  CHECK(e && !std::strcmp(e->text, "x"));  // a non-string text is ignored
  e = One(Once(Line(R"({"payload":{"widgets":[{"message_id":"inner","payload":{"text":"no"}}],"x":{"display_text":"no"}}})")));
  CHECK(e && !e->msg[0] && !e->text[0]);  // nested members never count
  e = One(Once(Line(R"({"payload":"str","text":"t"})")));
  CHECK(e && !std::strcmp(e->text, "t"));
  const char* seqs[][2] = {{"7", "7"}, {"0", "0"}, {"18446744073709551615", "18446744073709551615"},
                           {"18446744073709551616", "0"}, {"7.0", "0"}, {"-7", "0"}, {"7e2", "0"}, {"\"7\"", "0"}};
  for (const auto& s : seqs) {
    e = One(Once(Line(std::string(R"({"seq":)") + s[0] + "}")));
    CHECK(e && !e->dropped && std::to_string(e->seq) == s[1]);
  }
  e = One(Once(Line(R"({"payload":{"seq":5},"seq":3})")));
  CHECK(e && e->seq == 3);
  std::printf("precedence: payload over root in any order, aliases, ranks, empty/null absent, seq forms\n");
}

static void Dropped(const std::string& line, bool over, const char* what) {
  Got g = Once(line);
  const WireEvent* e = One(g);
  const bool ok = e && e->dropped && e->over_limit == over && e->malformed == !over && !e->text[0] && !e->msg[0] &&
                  !e->reply_to[0] && !e->session[0];
  CHECK(ok);
  if (!ok) std::printf("    (%s)\n", what);
}

static void Malformed() {
  const char* bad[] = {
      R"({"type":"event","type":"event"})", R"({"payload":{"id":"a","id":"b"}})", R"({"payload":{},"payload":{}})",
      R"({"text":"a","text":"b"})", R"({"a":1,})", R"({"a":1 "b":2})", R"({"a" 1})", R"({a:1})", R"({"a":01})",
      R"({"a":-})", R"({"a":1.})", R"({"a":.5})", R"({"a":1e})", R"({"a":+1})", R"({"a":tru})", R"({"a":nul})",
      R"({"a":"\x"})", R"({"a":"\u12G4"})", R"({"a":"\ud800"})", R"({"a":"\udc00"})", R"({"a":"\ud800\u0041"})",
      R"({"a":"\u0000"})", R"({"a":[1,]})", R"({"a":[1 2]})", R"({"a":}})", R"({"a":1}})", R"({"a":1}x)",
      R"({"a":1}{"b":2})", R"([1])", R"("s")", R"(42)", R"(})", R"({"a":1)", R"({"a":"unterminated)", "{\"a\":\"\x01\"}",
      "{\"a\":\"\xc0\xaf\"}", "{\"a\":\"\xe0\x80\x80\"}", "{\"a\":\"\xed\xa0\x80\"}", "{\"a\":\"\xf4\x90\x80\x80\"}",
      "{\"a\":\"\xf5\x80\x80\x80\"}", "{\"a\":\"\x80\"}", "{\"a\":\"\xc3\"}", "{\"a\":\xc3\xa9}", "\xef\xbb\xbf{}",
      "{\"a\":1}\x0b"};
  for (const char* j : bad) Dropped(Line(j), false, j);
  // Depth: 32 levels parse, 33 don't.
  std::string ok32 = std::string(31, '[') + std::string(31, ']');
  const WireEvent* e = One(Once(Line("{\"a\":" + ok32 + "}")));
  CHECK(e && !e->dropped);
  Dropped(Line("{\"a\":" + std::string(32, '[') + std::string(32, ']') + "}"), false, "depth 33");
  Dropped(Line("{\"a\":" + std::string(5000, '[')), false, "deep, unclosed");
  // A raw newline inside a string ends the line: both halves dropped, then resync.
  Got g = Once("{\"text\":\"a\nb\"}\n{\"event\":\"ok\"}\n");
  CHECK(g.events.size() == 3 && g.events[0].dropped && g.events[1].dropped && !g.events[2].dropped &&
        !std::strcmp(g.events[2].event, "ok"));
  // Ids: 79 bytes fit, 80 make the line's identity unusable; a non-string id too.
  std::string id79(79, 'i'), id80(80, 'i');
  e = One(Once(Line(R"({"payload":{"message_id":")" + id79 + "\"}}")));
  CHECK(e && !e->dropped && std::strlen(e->msg) == 79);
  const char* unusable[] = {"{\"payload\":{\"message_id\":\"ID80\"}}", "{\"reply_to_message_id\":\"ID80\"}",
                            "{\"payload\":{\"session_id\":\"ID80\"}}", "{\"payload\":{\"id\":5}}",
                            "{\"message_id\":true}", "{\"payload\":{\"parent_message_id\":{}}}",
                            "{\"session_id\":[\"s\"]}"};
  for (std::string j : unusable) {
    const size_t at = j.find("ID80");
    if (at != std::string::npos) j.replace(at, 4, id80);
    e = One(Once(Line(j)));
    CHECK(e && e->dropped && !e->over_limit && !e->malformed && !e->usable_ids && !e->msg[0]);
  }
  // A key longer than the buffer, or with a recognized prefix, is unknown (never a prefix match).
  e = One(Once(Line(R"({"message_id_and_more_characters_here":"x","message_idX":"y","payload":{"display_text_ready_x":false}})")));
  CHECK(e && !e->dropped && !e->msg[0] && e->ready);
  e = One(Once(Line(R"({"\u006dessage_id":"esc","\u0074ype":"event"})")));
  CHECK(e && !std::strcmp(e->msg, "esc") && !std::strcmp(e->type, "event"));  // escaped keys decode
  // Names too long for type/event/role are absent (not an id: no drop).
  e = One(Once(Line(R"({"type":"0123456789abcdefX","event":"0123456789012345678901234","payload":{"role":"0123456789abcdefg"}})")));
  CHECK(e && !e->dropped && !e->type[0] && !e->event[0] && !e->role[0]);
  std::printf("malformed: %zu syntax/UTF-8/escape/duplicate lines dropped; depth 32 ok, 33 dropped; ids fail closed\n",
              sizeof bad / sizeof bad[0]);
}

static void Text() {
  std::string a2047(2047, 'a'), a3000(3000, 'a');
  const WireEvent* e = One(Once(Line(R"({"text":")" + a2047 + "\"}")));
  CHECK(e && std::strlen(e->text) == 2047 && !e->clipped);
  e = One(Once(Line(R"({"text":")" + a3000 + "\"}")));
  CHECK(e && std::strlen(e->text) == 2047 && e->clipped);
  // A character that doesn't fit is left out whole, and nothing after it is added.
  std::string s = R"({"text":")" + std::string(2045, 'a') + "\xe2\x82\xac" + "b\"}";
  e = One(Once(Line(s)));
  CHECK(e && std::strlen(e->text) == 2045 && e->clipped);
  s = R"({"text":")" + std::string(2044, 'a') + "\\ud83d\\ude00z\"}";
  e = One(Once(Line(s)));
  CHECK(e && std::strlen(e->text) == 2044 && e->clipped);
  s = R"({"text":")" + std::string(2043, 'a') + "\\ud83d\\ude00\"}";
  e = One(Once(Line(s)));
  CHECK(e && std::strlen(e->text) == 2047 && !e->clipped && !std::strcmp(e->text + 2043, "\xf0\x9f\x98\x80"));
  CHECK(SplitInvariant(Line(s), 4));
  // A lower-ranked text after a clipped better one doesn't replace it.
  e = One(Once(Line(R"({"payload":{"display_text":")" + a3000 + R"(","text":"short"}})")));
  CHECK(e && e->clipped && std::strlen(e->text) == 2047);
  std::printf("text: 2047-byte cap on character boundaries (3- and 4-byte), clipped flag, rank kept\n");
}

static void Lines() {
  Got g = Once("\n  \r\n\t\n{\"event\":\"a\"}\r\n\n{\"event\":\"b\"}");  // CRLF; no final newline + end
  CHECK(g.events.size() == 2 && !std::strcmp(g.events[1].event, "b"));
  g = Once("{\"event\":\"b\"}", false);  // without end: nothing yet
  CHECK(g.events.empty());
  g = Once("{\"event\":\"b\"", true);  // a truncated last line at the end: dropped
  CHECK(g.events.size() == 1 && g.events[0].dropped && g.events[0].malformed);
  // Exactly the limit parses; one byte more is over it; the next line parses.
  const std::string pre = R"({"event":"big","x":")", post = "\"}";
  std::string fit = pre + std::string(EventDecoder::kLineMax - pre.size() - post.size(), 'x') + post;
  CHECK(fit.size() == EventDecoder::kLineMax);
  const WireEvent* e = One(Once(Line(fit)));
  CHECK(e && !e->dropped && !std::strcmp(e->event, "big") && e->wire_bytes == EventDecoder::kLineMax);
  std::string over = pre + std::string(EventDecoder::kLineMax - pre.size() - post.size() + 1, 'x') + post;
  g = Run(Line(over) + Line(R"({"event":"next"})"), {1000});
  CHECK(g.events.size() == 2 && g.events[0].over_limit && g.events[0].wire_bytes == over.size() &&
        !std::strcmp(g.events[1].event, "next"));
  // Non-event types are delivered for the caller to ignore.
  e = One(Once(Line(R"({"ok":true,"status":200})")));
  CHECK(e && !e->dropped && !e->type[0]);
  // Metrics carry counts and class names only.
  EventDecoder d;
  Got m = Run(Line(R"({"event":"x","payload":{"message_id":5}})") + Line("{bad") + "\n" + Line(R"({"text":"t"})"),
              {3}, true, &d);
  const auto& mt = d.metrics();
  CHECK(m.events.size() == 3 && mt.lines == 3 && mt.empty_lines == 1 && mt.events == 1 && mt.dropped == 2 &&
        mt.unusable_ids == 1 && mt.malformed == 1 && !std::strcmp(mt.last_dropped_event, ""));
  // Reset restores defaults, also after the object's bytes were zeroed (placement in a workspace).
  alignas(EventDecoder) static unsigned char raw[sizeof(EventDecoder)];
  std::memset(raw, 0, sizeof raw);
  EventDecoder* z = new (raw) EventDecoder;
  z->Feed(reinterpret_cast<const uint8_t*>("{\"text\":\"secret\""), 15, nullptr, nullptr);
  std::memset(raw, 0, sizeof raw);
  z->Reset();
  Got r;
  z->Feed(reinterpret_cast<const uint8_t*>("{\"event\":\"z\"}\n"), 14, &r, Got::Emit);
  CHECK(r.events.size() == 1 && !std::strcmp(r.events[0].event, "z") && r.events[0].ready);
  z->Feed(reinterpret_cast<const uint8_t*>("{\"text\":\"secret"), 15, nullptr, nullptr);
  z->Reset();
  bool clean = true;
  for (size_t i = 0; i + 6 <= sizeof raw; ++i) clean &= std::memcmp(raw + i, "secret", 6) != 0;
  CHECK(clean);  // Reset wipes held text
  z->~EventDecoder();
  std::printf("lines: CRLF, empty, end flag, exact limit vs one over, non-event, metrics, Reset after zeroing\n");
}

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  dir = argc > 1 ? argv[1] : "fixtures";
  Fixtures();
  Precedence();
  Malformed();
  Text();
  Lines();
  std::printf("sizeof(EventDecoder) %zu, alignof %zu, sizeof(WireEvent) %zu\n", sizeof(EventDecoder),
              alignof(EventDecoder), sizeof(WireEvent));
  std::printf("%d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
