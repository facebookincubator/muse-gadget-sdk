/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Shared helpers for the event decoder's host tests (synthetic data only).
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "giga_voice_event_decoder.h"

namespace evtest {

using giga::voice::EventDecoder;
using giga::voice::WireEvent;

inline int failures = 0, checks = 0;
#define CHECK(c)                                                         \
  do {                                                                   \
    ++evtest::checks;                                                    \
    if (!(c)) {                                                          \
      ++evtest::failures;                                                \
      std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);         \
    }                                                                    \
  } while (0)

// Every field of an event, in one comparable string.
inline std::string Show(const WireEvent& e) {
  char head[128];
  std::snprintf(head, sizeof head, "seq=%llu bytes=%u ready=%d clip=%d ids=%d drop=%d over=%d bad=%d",
                static_cast<unsigned long long>(e.seq), e.wire_bytes, e.ready, e.clipped, e.usable_ids, e.dropped,
                e.over_limit, e.malformed);
  return std::string(head) + " type=" + e.type + " event=" + e.event + " msg=" + e.msg + " reply=" + e.reply_to +
         " session=" + e.session + " role=" + e.role + " text=" + e.text;
}

struct Got {
  std::vector<WireEvent> events;
  static void Emit(void* ctx, const WireEvent& e) { static_cast<Got*>(ctx)->events.push_back(e); }
  std::vector<std::string> Shown() const {
    std::vector<std::string> out;
    for (const auto& e : events) out.push_back(Show(e));
    return out;
  }
};

// The stream fed in chunks of the given sizes (cycled), then end.
inline Got Run(const std::string& s, const std::vector<size_t>& sizes, bool end = true,
               EventDecoder* keep = nullptr) {
  static EventDecoder local;
  EventDecoder& d = keep ? *keep : local;
  d.Reset();
  Got g;
  size_t i = 0, k = 0;
  const uint8_t* p = reinterpret_cast<const uint8_t*>(s.data());
  while (i < s.size()) {
    size_t n = sizes.empty() ? s.size() : sizes[k++ % sizes.size()];
    if (n == 0) n = 1;
    if (n > s.size() - i) n = s.size() - i;
    d.Feed(p + i, n, &g, Got::Emit, false);
    i += n;
  }
  d.Feed(nullptr, 0, &g, Got::Emit, end);
  return g;
}

inline Got Once(const std::string& s, bool end = true) { return Run(s, {}, end); }

struct Lcg {
  uint64_t s;
  explicit Lcg(uint64_t seed) : s(seed * 6364136223846793005ull + 1442695040888963407ull) {}
  uint32_t Next() {
    s = s * 6364136223846793005ull + 1442695040888963407ull;
    return static_cast<uint32_t>(s >> 33);
  }
  uint32_t Below(uint32_t n) { return n ? Next() % n : 0; }
};

// One-shot, byte by byte (every boundary) and random chunkings agree.
inline bool SplitInvariant(const std::string& s, int seeds = 20) {
  const auto ref = Once(s).Shown();
  if (Run(s, {1}).Shown() != ref) return false;
  for (int seed = 0; seed < seeds; ++seed) {
    Lcg r(static_cast<uint64_t>(seed) + 1);
    std::vector<size_t> sizes;
    for (int i = 0; i < 64; ++i) sizes.push_back(1 + r.Below(seed % 3 == 0 ? 7 : 300));
    if (Run(s, sizes).Shown() != ref) return false;
  }
  return true;
}

}  // namespace evtest
