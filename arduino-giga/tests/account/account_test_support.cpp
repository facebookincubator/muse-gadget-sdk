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

#include "account_test_support.h"

namespace giga::acct_test {

int g_failures = 0;
const char* g_test = "";

std::vector<TestCase>& Registry() {
  static std::vector<TestCase> tests;
  return tests;
}

void* CountingAllocator::Alloc(void* ctx, size_t n) {
  auto* a = static_cast<CountingAllocator*>(ctx);
  if (a->fail_after == 0) {
    return nullptr;
  }
  if (a->fail_after > 0) {
    --a->fail_after;
  }
  void* p = std::malloc(n);
  if (p != nullptr) {
    ++a->live;
    ++a->total;
  }
  return p;
}

void CountingAllocator::Free(void* ctx, void* p) {
  auto* a = static_cast<CountingAllocator*>(ctx);
  if (p != nullptr) {
    --a->live;
    std::free(p);
  }
}

CountingAllocator& Allocator() {
  static CountingAllocator a;
  return a;
}

void FakeHttp::Perform(const ga::HttpRequest& req, uint8_t* out, size_t cap, ga::HttpResponse& resp) {
  Recorded r;
  r.method = req.method;
  r.url = req.url != nullptr ? req.url : "";
  for (size_t i = 0; i < req.header_count; ++i) {
    r.headers.emplace_back(req.headers[i].name, req.headers[i].value);
  }
  if (req.body != nullptr) r.body.assign(reinterpret_cast<const char*>(req.body), req.body_len);
  requests.push_back(r);
  resp = ga::HttpResponse{};
  if (script.empty()) {
    resp.status = 0;  // nothing scripted: a transport failure
    return;
  }
  Scripted s = script.front();
  script.pop_front();
  resp.status = s.status;
  const size_t n = s.body.size() < cap ? s.body.size() : cap;
  if (n > 0) std::memcpy(out, s.body.data(), n);
  resp.body_len = n;
  resp.truncated = s.truncated || s.body.size() > cap;
  std::snprintf(resp.date, sizeof(resp.date), "%s", s.date.c_str());
}

ga::StoreLoad FakeStore::Load(ga::StoredCredentials& out) {
  if (load_error) return ga::StoreLoad::Error;
  if (!has) return ga::StoreLoad::Empty;
  std::snprintf(out.access_token, sizeof(out.access_token), "%s", access_token.c_str());
  std::snprintf(out.refresh_token, sizeof(out.refresh_token), "%s", refresh_token.c_str());
  out.access_expires_at = expires;
  return ga::StoreLoad::Ok;
}

ga::StoreCommit FakeStore::Replace(const ga::StoredCredentials& next, const char* expectedRefresh) {
  ++replaces;
  if (refresh_token != (expectedRefresh ? expectedRefresh : "")) return ga::StoreCommit::Superseded;
  if (fail_replace) return ga::StoreCommit::Failed;  // nothing changed
  access_token = next.access_token;
  refresh_token = next.refresh_token;
  expires = next.access_expires_at;
  has = true;
  return ga::StoreCommit::Durable;
}

ga::StoreCommit FakeStore::EraseIfCurrent(const char* expectedRefresh) {
  ++erases;
  if (refresh_token != (expectedRefresh ? expectedRefresh : "")) return ga::StoreCommit::Superseded;
  if (fail_erase) return ga::StoreCommit::Failed;
  has = false;
  access_token.clear();
  refresh_token.clear();
  expires = 0;
  return ga::StoreCommit::Durable;
}

std::string TokenJson(const std::string& access, const std::string& refresh, const std::string& extra) {
  return "{\"access_token\":\"" + access + "\",\"refresh_token\":\"" + refresh + "\"" + extra + "}";
}

std::string VmJson(int n, int defaultIndex) {
  std::string s = "{\"vm_list\":[";
  for (int i = 0; i < n; ++i) {
    if (i) s += ",";
    s += "{\"vm_ws_url\":\"wss://vm" + std::to_string(i) + ".example.test/\",\"vm_auth_token\":\"vmtok" +
         std::to_string(i) + "\",\"vm_name\":\"VM " + std::to_string(i) + "\"";
    if (i == defaultIndex) s += ",\"default\":true";
    s += "}";
  }
  return s + "]}";
}

ga::ApiResult RunApi(ga::VmApi& api, FakeClock& clock, int maxSteps) {
  for (int i = 0; i < maxSteps; ++i) {
    if (clock.mono < api.next_due_ms()) clock.mono = api.next_due_ms();
    ga::ApiResult r = api.Poll(clock.mono);
    if (r != ga::ApiResult::InProgress) return r;
  }
  return ga::ApiResult::InProgress;
}

ga::CredentialOutcome RunManager(ga::CredentialManager& m, FakeClock& clock,
                                 ga::CredentialOutcome first, int maxSteps) {
  ga::CredentialOutcome o = first;
  for (int i = 0; i < maxSteps && o == ga::CredentialOutcome::InProgress; ++i) {
    if (clock.mono < m.next_due_ms()) clock.mono = m.next_due_ms();
    o = m.Poll();
  }
  return o;
}

bool AllZero(const uint8_t* p, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    if (p[i] != 0) return false;
  }
  return true;
}

}  // namespace giga::acct_test

int main(int argc, char** argv) {
  using namespace giga::acct_test;
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  ga::JsonAllocator alloc{&Allocator(), &CountingAllocator::Alloc, &CountingAllocator::Free};
  if (!ga::InstallJsonAllocator(alloc)) return 2;
  const char* filter = argc > 1 ? argv[1] : nullptr;
  int ran = 0, failed = 0;
  for (const auto& t : Registry()) {
    if (filter && !std::strstr(t.name, filter)) continue;
    g_test = t.name;
    const int before = g_failures;
    Allocator().fail_after = -1;
    const long liveBefore = Allocator().live;
    t.fn();
    Allocator().fail_after = -1;
    if (Allocator().live != liveBefore) {
      std::printf("  FAIL [%s] cJSON allocations leaked: %ld\n", t.name, Allocator().live - liveBefore);
      ++g_failures;
    }
    ++ran;
    const bool ok = g_failures == before;
    failed += ok ? 0 : 1;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", t.name);
  }
  std::printf("%d tests, %d failed, %d failed checks, %ld cJSON allocations\n", ran, failed,
              g_failures, Allocator().total);
  return g_failures == 0 && ran > 0 ? 0 : 1;
}
