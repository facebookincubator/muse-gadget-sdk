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

// Host-only fakes for the GIGA avatar client tests: a scripted transport and
// file server, a manual clock, settable generations and a counting arena
// allocator with a capacity, a reserve and failure injection. Fixtures are
// synthetic (the SDK's own esp32/tests/avatar_webp/fixtures and
// tests/avatar/fixtures/make_fixtures.py); no real avatar or person.

#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "giga_avatar_alloc.h"
#include "giga_avatar_client.h"

namespace giga::avatar_test {

namespace av = giga::avatar;
using Bytes = std::vector<uint8_t>;

extern int g_failures;
extern const char* g_test;

#define CHECK(cond)                                                                          \
  do {                                                                                       \
    if (!(cond)) {                                                                           \
      std::printf("  FAIL [%s] %s:%d: %s\n", ::giga::avatar_test::g_test, __FILE__, __LINE__, \
                  #cond);                                                                    \
      ++::giga::avatar_test::g_failures;                                                     \
    }                                                                                        \
  } while (0)

#define REQUIRE(cond)                                                                        \
  do {                                                                                       \
    if (!(cond)) {                                                                           \
      std::printf("  FAIL [%s] %s:%d: %s (fatal)\n", ::giga::avatar_test::g_test, __FILE__,  \
                  __LINE__, #cond);                                                          \
      ++::giga::avatar_test::g_failures;                                                     \
      return;                                                                                \
    }                                                                                        \
  } while (0)

struct TestCase {
  const char* name;
  void (*fn)();
};
std::vector<TestCase>& Registry();
struct Register {
  Register(const char* n, void (*f)()) { Registry().push_back({n, f}); }
};
#define TEST(name)                                                           \
  static void test_##name();                                                 \
  static ::giga::avatar_test::Register register_##name(#name, &test_##name); \
  static void test_##name()

// ---- Arena -------------------------------------------------------------------------------

struct Arena {
  size_t capacity{8u * 1024u * 1024u};
  size_t live{0};
  size_t peak{0};
  long blocks{0};
  long fail_after{-1};  // successful allocations before failures; -1 never
  size_t taken_by_others{0};  // simulates other users of the arena
  std::map<void*, size_t> sizes;
  static void* Alloc(void* ctx, size_t n);
  static void Free(void* ctx, void* p);
  static size_t FreeSize(void* ctx);
};
Arena& TheArena();
constexpr size_t kReserve = 1024u * 1024u;

// ---- Transport, clock, generations ---------------------------------------------------------

struct OpenCall {
  std::string path;
  std::string range;  // "" when no Range header
  size_t max_body{0};
  uint64_t id{0};
};

class FakeTransport final : public av::Transport {
 public:
  av::OpenResult Open(const char* path, const av::HeaderField* headers, size_t count,
                      size_t maxBody) override;
  void Cancel(uint64_t id) override { cancels.push_back(id); }

  std::vector<OpenCall> opens;
  std::vector<uint64_t> cancels;
  int busy_next{0};       // the next N opens return Busy
  bool fail_next{false};  // the next open returns Failed
  uint64_t next_id{100};
};

class FakeClock final : public av::Clock {
 public:
  uint64_t NowMs() override { return now; }
  uint64_t now{10000};
};

class FakeGens final : public av::Generations {
 public:
  uint32_t Owner() override { return owner; }
  uint32_t Credential() override { return cred; }
  uint32_t owner{1};
  uint32_t cred{1};
};

// ---- Fixtures and responses ------------------------------------------------------------------

// File requests a download of `total` bytes takes: the 12-byte RIFF header,
// then chunks of `chunk` bytes.
size_t FileRequests(size_t total, size_t chunk = 4096);
// A RIFF/WEBP header announcing `total` bytes, padded with `fill` to `total`.
Bytes SyntheticRiff(size_t total, uint8_t fill = 0x5a);
Bytes LoadSdkFixture(const char* name);   // esp32/tests/avatar_webp/fixtures/<name>.webp
Bytes LoadTestFixture(const char* name);  // tests/avatar/fixtures/<name>.webp
void NoiseRgb(int x, int y, uint8_t& r, uint8_t& g, uint8_t& b);
uint16_t Rgb565(uint8_t r, uint8_t g, uint8_t b);

extern const char kStillUrl[];
extern const char kRangeErrorBody[];  // 78 bytes, synthetic
extern const char kDarkUrl[];
std::string IdentityJson(const std::string& light, const std::string& revisionMs,
                         const std::string& dark = "");

// The client, its buffers and fakes.
struct Rig {
  explicit Rig(av::AvatarLimits limits = av::AvatarLimits{});
  ~Rig();

  // Answers an identity request with `json` (status 200).
  void AnswerIdentity(const std::string& json, int status = 200);
  // Answers a Range request for `file` as a server would: 206 with
  // Content-Range (unless withContentRange is false), a start past the end
  // 416 "bytes */N". An end past the last byte is clamped (RFC 9110), or,
  // with strict_ranges, refused 416 "bytes */N" as some servers do.
  void AnswerRange(const Bytes& file, bool withContentRange = true);
  bool strict_ranges{false};
  bool content_range{true};  // SyncWith's answers carry Content-Range
  // The production server: 416 "bytes */N" (with a 78-byte JSON error body)
  // for every Range, a 200 with the whole file for a GET without one.
  bool refuse_ranges{false};
  // Answers a request without Range for `file`: 200, the whole body.
  void AnswerWhole(const Bytes& file);
  // Runs Poll and answers every request from `file` with `identity` until a
  // result comes. Returns the result.
  av::SyncResult SyncWith(const std::string& identity, const Bytes& file, int maxSteps = 400);
  // Poll until a request is open (or a result arrives).
  av::SyncResult PollUntilOpen();

  const OpenCall& Last() const { return transport.opens.back(); }
  static bool ParseRange(const std::string& range, size_t& first, size_t& last);

  FakeTransport transport;
  FakeClock clock;
  FakeGens gens;
  std::vector<uint8_t> identity = std::vector<uint8_t>(av::kIdentityMaxBytes);
  std::vector<uint8_t> chunk = std::vector<uint8_t>(av::kChunkMaxBytes);
  av::Client client;
};

// Responds to the last open with a raw head/body/end sequence.
void Respond(Rig& rig, int status, const std::vector<std::pair<std::string, std::string>>& headers,
             const Bytes& body, av::EndReason end = av::EndReason::Complete);

}  // namespace giga::avatar_test
