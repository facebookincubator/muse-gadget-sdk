/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Event decoder: randomized differential test. Random valid event lines
// (recognized keys in both scopes, random order, escapes, raw and escaped
// UTF-8, astral pairs, nested and large unknown members, decoy keys inside
// them) against an independent model of the projection rules, fed in random
// chunks; then random corruptions must be dropped or decode, never crash.
#include <algorithm>

#include "event_test_support.h"

using namespace evtest;

namespace {

Lcg rng(2026);

enum Kind { kStr, kNull, kNum, kTrue, kFalse, kObj };
struct Val {
  Kind kind = kStr;
  std::vector<uint32_t> cps;  // a string's code points
  std::string raw;            // a number's or an object's JSON text
};

std::string Utf8(const std::vector<uint32_t>& cps) {
  std::string s;
  for (uint32_t c : cps) {
    if (c < 0x80) {
      s += static_cast<char>(c);
    } else if (c < 0x800) {
      s += static_cast<char>(0xC0 | (c >> 6));
      s += static_cast<char>(0x80 | (c & 63));
    } else if (c < 0x10000) {
      s += static_cast<char>(0xE0 | (c >> 12));
      s += static_cast<char>(0x80 | ((c >> 6) & 63));
      s += static_cast<char>(0x80 | (c & 63));
    } else {
      s += static_cast<char>(0xF0 | (c >> 18));
      s += static_cast<char>(0x80 | ((c >> 12) & 63));
      s += static_cast<char>(0x80 | ((c >> 6) & 63));
      s += static_cast<char>(0x80 | (c & 63));
    }
  }
  return s;
}

uint32_t RandCp() {
  static const uint32_t pool[] = {'a', 'Z', ' ', '"', '\\', '/', '\n', '\t', 0x01, 0x1F, 0x7F, 0xE9, 0x7FF,
                                  0x800, 0x20AC, 0x2615, 0xFFFD, 0xFFFF, 0x10000, 0x1F600, 0x10FFFF};
  return rng.Below(3) ? 'a' + rng.Below(26) : pool[rng.Below(sizeof pool / sizeof pool[0])];
}

std::vector<uint32_t> RandStr(size_t maxLen) {
  std::vector<uint32_t> v;
  size_t n = rng.Below(10) == 0 ? 0 : rng.Below(static_cast<uint32_t>(maxLen) + 1);
  for (size_t i = 0; i < n; ++i) v.push_back(RandCp());
  return v;
}

void Hex4(std::string& s, uint32_t v) {
  char b[8];
  std::snprintf(b, sizeof b, rng.Below(2) ? "\\u%04x" : "\\u%04X", v);
  s += b;
}

std::string Enc(const std::vector<uint32_t>& cps) {
  std::string s = "\"";
  for (uint32_t c : cps) {
    const bool esc = rng.Below(4) == 0;
    if (c == '"') s += rng.Below(2) ? "\\\"" : "\\u0022";
    else if (c == '\\') s += "\\\\";
    else if (c == '\n') s += "\\n";
    else if (c == '\t') s += rng.Below(2) ? "\\t" : "\\u0009";
    else if (c < 0x20) Hex4(s, c);
    else if (c == '/' && esc) s += "\\/";
    else if (esc && c >= 0x10000) {
      Hex4(s, 0xD800 + ((c - 0x10000) >> 10));
      Hex4(s, 0xDC00 + ((c - 0x10000) & 0x3FF));
    } else if (esc) Hex4(s, c);
    else s += Utf8({c});
  }
  return s + "\"";
}

std::vector<uint32_t> Cps(const char* a) {
  std::vector<uint32_t> v;
  for (; *a; ++a) v.push_back(static_cast<unsigned char>(*a));
  return v;
}

std::string Ws() {
  static const char* w[] = {"", "", "", " ", "\t", "\r", "  \t "};
  return w[rng.Below(7)];
}

// Junk: nested objects/arrays with decoy keys, numbers, literals, long strings.
std::string Junk(int depth) {
  switch (rng.Below(depth > 4 ? 4 : 7)) {
    case 0: return Enc(RandStr(rng.Below(8) == 0 ? 6000 : 20));
    case 1: { static const char* n[] = {"0", "-0", "12", "-3.25", "1e9", "2E-3", "0.5e+2", "18446744073709551616"};
              return n[rng.Below(8)]; }
    case 2: { static const char* l[] = {"true", "false", "null"}; return l[rng.Below(3)]; }
    case 3: return "[]";
    case 4: case 5: {
      std::string s = "{" + Ws();
      int n = static_cast<int>(rng.Below(4));
      static const char* decoys[] = {"message_id", "text", "display_text", "payload", "type", "seq", "id", "k"};
      for (int i = 0; i < n; ++i) {
        if (i) s += "," + Ws();
        s += Enc(Cps(decoys[rng.Below(8)])) + Ws() + ":" + Ws() + Junk(depth + 1);
      }
      return s + Ws() + "}";
    }
    default: {
      std::string s = "[" + Ws();
      int n = static_cast<int>(rng.Below(4));
      for (int i = 0; i < n; ++i) s += (i ? "," + Ws() : "") + Junk(depth + 1);
      return s + Ws() + "]";
    }
  }
}

// ---- One random event and the model of its projection ----
struct Member {
  std::string key;  // the decoded key
  Val v;
};

enum F { fType, fEvent, fEventName, fSeq, fMsg, fId, fReply, fParent, fSession, fRole, fReady, fDisplay, fContent,
         fText, fCount };
const char* const kNames[fCount] = {"type", "event", "event_name", "seq", "message_id", "id",
                                    "reply_to_message_id", "parent_message_id", "session_id", "role",
                                    "display_text_ready", "display_text", "content", "text"};
const bool kInRoot[fCount] = {1, 1, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1};
const bool kInPayload[fCount] = {0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};

Val RandVal(int f) {
  Val v;
  const uint32_t r = rng.Below(20);
  const bool idLike = f == fMsg || f == fId || f == fReply || f == fParent || f == fSession;
  if (f == fReady) {
    v.kind = r < 8 ? kTrue : r < 16 ? kFalse : kNull;
    return v;
  }
  if (f == fSeq) {
    static const char* n[] = {"0", "1", "42", "18446744073709551615", "18446744073709551616", "-1", "3.0", "1e2"};
    if (r < 18) {
      v.kind = kNum;
      v.raw = n[rng.Below(8)];
    } else {
      v.kind = kStr;
      v.cps = Cps("9");
    }
    return v;
  }
  if (r == 0) v.kind = kNull;
  else if (r == 1 && rng.Below(idLike ? 6 : 1) == 0) v.kind = kNum, v.raw = "17";
  else if (r == 2 && rng.Below(idLike ? 6 : 1) == 0) v.kind = kObj, v.raw = rng.Below(2) ? "{\"k\":" + Junk(3) + "}" : "[" + Junk(3) + "]";
  else {
    v.kind = kStr;
    size_t maxLen = (f >= fDisplay) ? (rng.Below(6) == 0 ? 2600 : 40) : idLike ? (rng.Below(15) == 0 ? 90 : 20) : 18;
    if (idLike && rng.Below(25) == 0) {  // exactly at / past the 79-byte bound
      v.cps.assign(rng.Below(2) ? 79 : 80, 'q');
      return v;
    }
    v.cps = RandStr(maxLen);
  }
  return v;
}

std::string Bounded(const Val& v, size_t cap, bool& over) {  // a decoded name/id within cap bytes
  std::string s = Utf8(v.cps);
  over = s.size() > cap;
  return over ? "" : s;
}

std::string Clip(const std::vector<uint32_t>& cps, bool& clipped) {
  std::string out;
  clipped = false;
  for (uint32_t c : cps) {
    std::string b = Utf8({c});
    if (out.size() + b.size() > 2047) {
      clipped = true;
      break;
    }
    out += b;
  }
  return out;
}

std::string g_debug;
struct Case {
  std::string debug;
  std::string line;
  WireEvent want;
};

Case MakeCase() {
  const Val* root[fCount] = {};
  const Val* pay[fCount] = {};
  std::vector<Member> rootM, payM;
  bool havePayload = rng.Below(5) != 0;
  for (int f = 0; f < fCount; ++f) {
    if (kInRoot[f] && rng.Below(f == fType || f == fEvent ? 6 : 3) != 0 && (f != fEventName || rng.Below(3) == 0))
      rootM.push_back({kNames[f], RandVal(f)});
    if (havePayload && kInPayload[f] && rng.Below(3) != 0) payM.push_back({kNames[f], RandVal(f)});
  }
  // Unknown members, a root "id" decoy among them.
  for (uint32_t i = rng.Below(4); i > 0; --i) {
    Member m{rng.Below(3) == 0 ? std::string("id") : "x" + std::to_string(i), {}};
    m.v.kind = kObj;
    m.v.raw = Junk(1);
    if (m.key == "id") m.v = Val{kStr, Cps("root-id-decoy"), ""};
    bool dup = false;
    for (auto& r : rootM) dup |= r.key == m.key;
    if (!dup) rootM.push_back(m);
  }
  for (uint32_t i = rng.Below(3); havePayload && i > 0; --i) {
    Member m{"widgets" + std::to_string(i), {}};
    m.v.kind = kObj;
    m.v.raw = Junk(2);
    payM.push_back(m);
  }
  for (auto& m : rootM)
    for (int f = 0; f < fCount; ++f)
      if (m.key == kNames[f] && kInRoot[f]) root[f] = &m.v;
  for (auto& m : payM)
    for (int f = 0; f < fCount; ++f)
      if (m.key == kNames[f]) pay[f] = &m.v;
  auto serialize = [](std::vector<Member>& ms, const std::string& extra) {
    std::vector<std::string> parts;
    for (auto& m : ms) {
      std::string v = m.v.kind == kStr ? Enc(m.v.cps) : m.v.kind == kNull ? "null" : m.v.kind == kTrue ? "true"
                      : m.v.kind == kFalse ? "false" : m.v.raw;
      parts.push_back(Enc(Cps(m.key.c_str())) + Ws() + ":" + Ws() + v);
    }
    if (!extra.empty()) parts.push_back(extra);
    for (size_t i = parts.size(); i > 1; --i) std::swap(parts[i - 1], parts[rng.Below(static_cast<uint32_t>(i))]);
    std::string s = "{" + Ws();
    for (size_t i = 0; i < parts.size(); ++i) s += (i ? Ws() + "," + Ws() : "") + parts[i];
    return s + Ws() + "}";
  };
  std::string payload = havePayload ? "\"payload\"" + Ws() + ":" + Ws() + serialize(payM, "") : "";
  Case c;
  c.line = Ws() + serialize(rootM, payload) + Ws();

  // The model.
  g_debug.clear();
  for (int f = 0; f < fCount; ++f) {
    if (root[f]) g_debug += std::string(" r.") + kNames[f] + "=" + std::to_string(root[f]->kind);
    if (pay[f]) g_debug += std::string(" p.") + kNames[f] + "=" + std::to_string(pay[f]->kind);
  }
  WireEvent& w = c.want;
  bool idBad = false, over = false;
  auto str = [](const Val* v) { return v && v->kind == kStr; };
  auto idCheck = [&](const Val* v) {
    if (!v) return;
    if (v->kind == kNum || v->kind == kTrue || v->kind == kFalse || v->kind == kObj) idBad = true;
    if (v->kind == kStr && Utf8(v->cps).size() > 79) idBad = true;
  };
  for (int f : {fMsg, fReply, fParent, fSession}) idCheck(root[f]);
  for (int f : {fMsg, fId, fReply, fParent, fSession}) idCheck(pay[f]);
  auto firstId = [&](std::initializer_list<const Val*> order, char* out, size_t cap) {
    for (const Val* v : order) {
      if (!str(v) || v->cps.empty()) continue;
      std::string s = Bounded(*v, cap - 1, over);
      if (over) continue;
      std::snprintf(out, cap, "%s", s.c_str());
      return;
    }
  };
  if (str(root[fType])) {
    std::string s = Bounded(*root[fType], 15, over);
    std::snprintf(w.type, sizeof w.type, "%s", s.c_str());
  }
  firstId({root[fEvent], root[fEventName]}, w.event, sizeof w.event);
  firstId({pay[fMsg], root[fMsg], pay[fId]}, w.msg, sizeof w.msg);
  firstId({pay[fReply], pay[fParent], root[fReply], root[fParent]}, w.reply_to, sizeof w.reply_to);
  firstId({pay[fSession], root[fSession]}, w.session, sizeof w.session);
  firstId({pay[fRole], root[fRole]}, w.role, sizeof w.role);
  for (const Val* v : {pay[fReady], root[fReady]}) {
    if (v && (v->kind == kTrue || v->kind == kFalse)) {
      w.ready = v->kind == kTrue;
      break;
    }
  }
  for (const Val* v : {pay[fDisplay], pay[fContent], pay[fText], root[fDisplay], root[fContent], root[fText]}) {
    if (!str(v)) continue;
    std::string t = Clip(v->cps, w.clipped);
    std::snprintf(w.text, sizeof w.text, "%s", t.c_str());
    break;
  }
  const Val* seq = root[fSeq];
  if (seq && seq->kind == kNum && seq->raw.find_first_of(".eE-") == std::string::npos && seq->raw.size() < 21 &&
      seq->raw != "18446744073709551616")
    w.seq = std::stoull(seq->raw);
  c.debug = g_debug;
  w.wire_bytes = static_cast<uint32_t>(c.line.size());
  if (idBad || c.line.size() > EventDecoder::kLineMax) {
    const bool overLimit = c.line.size() > EventDecoder::kLineMax;
    w = WireEvent{};
    w.dropped = true;
    w.over_limit = overLimit;
    w.usable_ids = false;
    w.ready = false;
    w.wire_bytes = static_cast<uint32_t>(c.line.size());
  }
  return c;
}

}  // namespace

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  // 1. Valid events against the model, in streams of many lines, randomly chunked.
  int cases = 0, dropped = 0, clipped = 0, mismatches = 0;
  size_t largest = 0;
  for (int stream = 0; stream < 60; ++stream) {
    std::vector<Case> batch;
    std::string s;
    for (int i = 0; i < 50; ++i) {
      batch.push_back(MakeCase());
      s += batch.back().line + (rng.Below(4) == 0 ? "\r\n" : "\n");
      largest = std::max(largest, batch.back().line.size());
    }
    std::vector<size_t> sizes;
    for (int i = 0; i < 32; ++i) sizes.push_back(1 + rng.Below(stream % 4 == 0 ? 3 : 2000));
    Got g = Run(s, sizes);
    CHECK(g.events.size() == batch.size());
    for (size_t i = 0; i < batch.size() && i < g.events.size(); ++i) {
      WireEvent want = batch[i].want;
      if (batch[i].line.back() == '\r' || s.empty()) {}
      ++cases;
      dropped += want.dropped;
      clipped += want.clipped;
      // A line ending "\r\n": the CR counts in the line's bytes.
      const std::string got = Show(g.events[i]);
      std::string exp = Show(want), alt;
      if (got != exp) {
        WireEvent w2 = want;
        w2.wire_bytes += 1;
        alt = Show(w2);
      }
      if (got != exp && got != alt) {
        if (++mismatches <= 3) std::printf("  MISMATCH\n   model %s\n   got  %s\n   want %s\n", batch[i].debug.c_str(),
                                           got.c_str(), exp.c_str());
      }
    }
  }
  CHECK(mismatches == 0);
  std::printf("differential: %d random events (%d dropped as unusable, %d clipped, largest line %zu B), "
              "random chunks: %d mismatches\n", cases, dropped, clipped, largest, mismatches);

  // 2. Corruptions: a random byte changed, inserted or removed: never a crash, never text on a drop,
  //    the stream resyncs at the next line, and chunking never changes the result.
  int corrupted = 0, droppedAfter = 0;
  for (int i = 0; i < 4000; ++i) {
    Case c = MakeCase();
    std::string line = c.line;
    if (line.empty()) continue;
    const size_t at = rng.Below(static_cast<uint32_t>(line.size()));
    static const char bytes[] = {'"', '\\', '{', '}', '[', ']', ',', ':', '\x01', '\x80', '\xc0', '\xff', 'x', '0', '\n'};
    const char b = bytes[rng.Below(sizeof bytes)];
    switch (rng.Below(3)) {
      case 0: line[at] = b; break;
      case 1: line.insert(at, 1, b); break;
      default: line.erase(at, 1); break;
    }
    const std::string s = line + "\n" + R"({"event":"after"})" + "\n";
    Got g = Run(s, {1 + rng.Below(64)});
    CHECK(!g.events.empty() && !std::strcmp(g.events.back().event, "after") && !g.events.back().dropped);
    for (size_t k = 0; k + 1 < g.events.size(); ++k) {
      if (g.events[k].dropped) {
        ++droppedAfter;
        CHECK(!g.events[k].text[0] && !g.events[k].msg[0] && !g.events[k].reply_to[0] && !g.events[k].session[0]);
      }
    }
    if (i % 50 == 0) CHECK(SplitInvariant(s, 3));
    ++corrupted;
  }
  std::printf("corruption: %d mutated lines (%d dropped), resync and split invariance held\n", corrupted, droppedAfter);
  std::printf("%d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
