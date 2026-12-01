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

// Host-only fakes for the account module tests: a scripted HTTP adapter that
// records every request, a manual clock, a durable-store fake with failure
// injection, and a counting cJSON allocator with failure injection. No real
// HTTP, no server, no personal data: every token and id here is synthetic.

#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "giga_account_json.h"
#include "giga_credentials.h"
#include "giga_register.h"
#include "giga_vm_api.h"

namespace giga::acct_test {

namespace ga = giga::account;

extern int g_failures;
extern const char* g_test;

#define CHECK(cond)                                                                       \
  do {                                                                                    \
    if (!(cond)) {                                                                        \
      std::printf("  FAIL [%s] %s:%d: %s\n", ::giga::acct_test::g_test, __FILE__, __LINE__, \
                  #cond);                                                                 \
      ++::giga::acct_test::g_failures;                                                    \
    }                                                                                     \
  } while (0)

#define REQUIRE(cond)                                                                     \
  do {                                                                                    \
    if (!(cond)) {                                                                        \
      std::printf("  FAIL [%s] %s:%d: %s (fatal)\n", ::giga::acct_test::g_test, __FILE__, \
                  __LINE__, #cond);                                                       \
      ++::giga::acct_test::g_failures;                                                    \
      return;                                                                             \
    }                                                                                     \
  } while (0)

struct TestCase {
  const char* name;
  void (*fn)();
};
std::vector<TestCase>& Registry();
struct Register {
  Register(const char* n, void (*f)()) { Registry().push_back({n, f}); }
};
#define TEST(name)                                                         \
  static void test_##name();                                               \
  static ::giga::acct_test::Register register_##name(#name, &test_##name); \
  static void test_##name()

// ---- Counting allocator --------------------------------------------------------------

struct CountingAllocator {
  long live{0};
  long total{0};
  long fail_after{-1};  // allocations that succeed before failures start; -1 never
  static void* Alloc(void* ctx, size_t n);
  static void Free(void* ctx, void* p);
};
CountingAllocator& Allocator();  // installed for every test by main

// ---- HTTP ------------------------------------------------------------------------------

struct Recorded {
  ga::HttpMethod method;
  std::string url;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  std::string Header(const char* name) const {
    for (const auto& h : headers) {
      if (h.first == name) return h.second;
    }
    return std::string("<absent>");
  }
};

struct Scripted {
  int status{200};
  std::string body;
  std::string date;
  bool truncated{false};
};

class FakeHttp final : public ga::HttpJsonClient {
 public:
  void Perform(const ga::HttpRequest& req, uint8_t* out, size_t cap, ga::HttpResponse& resp) override;
  void Push(int status, const std::string& body = "", const std::string& date = "") {
    script.push_back(Scripted{status, body, date, false});
  }
  std::deque<Scripted> script;
  std::vector<Recorded> requests;
};

// ---- Clock -----------------------------------------------------------------------------

class FakeClock final : public ga::AccountClock {
 public:
  uint64_t MonotonicMs() override { return mono; }
  int64_t WallUnixS() override { return wall; }
  uint64_t mono{5000};
  int64_t wall{0};  // unset
};

// ---- Store -----------------------------------------------------------------------------

class FakeStore final : public ga::CredentialStore {
 public:
  ga::StoreLoad Load(ga::StoredCredentials& out) override;
  ga::StoreCommit Replace(const ga::StoredCredentials& next, const char* expectedRefresh) override;
  ga::StoreCommit EraseIfCurrent(const char* expectedRefresh) override;

  void Set(const std::string& access, const std::string& refresh, uint64_t exp = 0) {
    has = !access.empty();
    access_token = access;
    refresh_token = refresh;
    expires = exp;
  }
  bool has{false};
  std::string access_token, refresh_token;
  uint64_t expires{0};
  std::string proof_key{"K-synthetic-proof-key"};  // the rest of the set: never touched
  bool fail_replace{false};
  bool fail_erase{false};
  bool load_error{false};
  int replaces{0};
  int erases{0};
};

// ---- Helpers -----------------------------------------------------------------------------

std::string TokenJson(const std::string& access, const std::string& refresh,
                      const std::string& extra = ",\"expires_in\":14400");
std::string VmJson(int n, int defaultIndex = -1);

// Runs an api operation to completion, advancing the clock to each due time.
ga::ApiResult RunApi(ga::VmApi& api, FakeClock& clock, int maxSteps = 32);
ga::CredentialOutcome RunManager(ga::CredentialManager& m, FakeClock& clock,
                                 ga::CredentialOutcome first, int maxSteps = 64);

bool AllZero(const uint8_t* p, size_t n);

}  // namespace giga::acct_test
