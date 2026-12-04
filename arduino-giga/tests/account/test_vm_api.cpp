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

// VmApi against the scripted HTTP adapter: request shapes, retry policy,
// status semantics, the two refresh legs, and scratch wiping.

#include "account_test_support.h"

namespace giga::acct_test {
namespace {

struct ApiHarness {
  FakeHttp http;
  FakeClock clock;
  std::vector<uint8_t> resp = std::vector<uint8_t>(ga::kMaxResponseBytes, 0xAA);
  ga::VmApi api{http, resp.data(), resp.size()};
  ga::VmList vms;
  ga::DeviceTokens tokens;
};

const char* kDate = "Wed, 01 Jan 2025 00:00:00 GMT";  // 1735689600

}  // namespace

TEST(api_fetch_request_shape) {
  ApiHarness h;
  h.http.Push(200, VmJson(2, 1));
  REQUIRE(h.api.StartFetchVms("acc-1", &h.vms, h.clock.mono) == ga::ApiResult::InProgress);
  CHECK(h.api.StartFetchVms("acc-1", &h.vms, h.clock.mono) == ga::ApiResult::Busy);
  CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Ok);
  REQUIRE(h.http.requests.size() == 1);
  const Recorded& r = h.http.requests[0];
  CHECK(r.method == ga::HttpMethod::Get);
  CHECK(r.url == "https://api.muse.ai/fetch_vms");
  CHECK(r.Header("Authorization") == "Bearer acc-1");
  CHECK(r.Header("X-API-Version") == "1.0.0");
  CHECK(r.Header("Content-Type") == "<absent>");
  CHECK(r.body.empty());
  CHECK(h.vms.count == 2 && ga::FindDefaultVm(h.vms) == &h.vms.entries[1]);
  CHECK(AllZero(h.resp.data(), h.resp.size()));  // the response (tokens) wiped
  CHECK(h.api.attempts() == 1 && h.api.last_status() == 200);
}

TEST(api_base_policy) {
  ApiHarness h;
  CHECK(h.api.SetApiBase("https://hatch-api.meta.ai") == ga::ApiResult::Ok);
  h.http.Push(200, VmJson(1));
  REQUIRE(h.api.StartFetchVms("a", &h.vms, 0) == ga::ApiResult::InProgress);
  CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Ok);
  CHECK(h.http.requests.back().url == "https://hatch-api.meta.ai/fetch_vms");
  CHECK(h.api.SetApiBase("https://attacker.test") == ga::ApiResult::InvalidArgument);
  CHECK(std::string(h.api.api_base()) == "https://api.muse.ai");  // the default, not the old one
  CHECK(h.api.SetApiBase(nullptr) == ga::ApiResult::Ok);
  CHECK(std::string(h.api.api_base()) == "https://api.muse.ai");
}

TEST(api_retry_backoff_without_sleeping) {
  ApiHarness h;
  h.http.Push(503);
  h.http.Push(0);
  h.http.Push(429);
  h.http.Push(200, VmJson(1));
  REQUIRE(h.api.StartFetchVms("a", &h.vms, 1000) == ga::ApiResult::InProgress);
  CHECK(h.api.Poll(1000) == ga::ApiResult::InProgress);  // attempt 1: 503
  CHECK(h.api.next_due_ms() == 1500);
  CHECK(h.api.Poll(1499) == ga::ApiResult::InProgress);  // not due: no request
  CHECK(h.http.requests.size() == 1);
  CHECK(h.api.Poll(1500) == ga::ApiResult::InProgress);  // attempt 2: transport failure
  CHECK(h.api.next_due_ms() == 2500);
  CHECK(h.api.Poll(2500) == ga::ApiResult::InProgress);  // attempt 3: 429
  CHECK(h.api.next_due_ms() == 4500);
  CHECK(h.api.Poll(4500) == ga::ApiResult::Ok);          // attempt 4
  CHECK(h.http.requests.size() == 4);
  CHECK(h.api.attempts() == 4);
}

TEST(api_retry_limit_and_non_retryable) {
  {
    ApiHarness h;
    for (int i = 0; i < 6; ++i) h.http.Push(500);
    REQUIRE(h.api.StartFetchVms("a", &h.vms, 0) == ga::ApiResult::InProgress);
    CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Failed);
    CHECK(h.http.requests.size() == 4);
  }
  const int statuses[] = {404, 400, 409, 302, 401, 403};
  for (int s : statuses) {
    ApiHarness h;
    h.http.Push(s);
    h.http.Push(200, VmJson(1));
    REQUIRE(h.api.StartFetchVms("a", &h.vms, 0) == ga::ApiResult::InProgress);
    const ga::ApiResult r = RunApi(h.api, h.clock);
    CHECK(h.http.requests.size() == 1);
    CHECK(r == (s == 401 || s == 403 ? ga::ApiResult::Auth : ga::ApiResult::Failed));
    if (s == 302) CHECK(h.api.format_error() == ga::FormatError::Redirect);
  }
}

TEST(api_truncated_and_malformed_bodies_fail) {
  ApiHarness h;
  Scripted s{200, VmJson(1), "", true};
  h.http.script.push_back(s);
  REQUIRE(h.api.StartFetchVms("a", &h.vms, 0) == ga::ApiResult::InProgress);
  CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Failed);
  CHECK(h.api.format_error() == ga::FormatError::TruncatedBody);
  h.http.Push(200, "{\"vm_list\":[] } trailing");
  REQUIRE(h.api.StartFetchVms("a", &h.vms, 0) == ga::ApiResult::InProgress);
  CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Failed);
  CHECK(h.http.requests.size() == 2);  // a bad 2xx body is not retried
  // A body larger than the adapter's span is reported truncated.
  ga::VmList l;
  FakeHttp http;
  std::vector<uint8_t> small(64);
  ga::VmApi api(http, small.data(), small.size());
  http.Push(200, VmJson(4));
  REQUIRE(api.StartFetchVms("a", &l, 0) == ga::ApiResult::InProgress);
  FakeClock c;
  CHECK(RunApi(api, c) == ga::ApiResult::Failed);
  CHECK(api.format_error() == ga::FormatError::TruncatedBody);
}

TEST(api_mint_body_and_status_semantics) {
  ApiHarness h;
  CHECK(h.api.SetSdkToken("mgst_synthetic") == ga::ApiResult::Ok);
  h.http.Push(200, TokenJson("A2", "R2"), kDate);
  REQUIRE(h.api.StartMint("user-token", "gadget-1a2b3c", &h.tokens, 0) == ga::ApiResult::InProgress);
  CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Ok);
  const Recorded& r = h.http.requests[0];
  CHECK(r.method == ga::HttpMethod::Post);
  CHECK(r.url == "https://api.muse.ai/device_token/mint");
  CHECK(r.Header("Authorization") == "Bearer user-token");
  CHECK(r.Header("Content-Type") == "application/json");
  CHECK(r.body == "{\"device_id\":\"gadget-1a2b3c\",\"sdk_token\":\"mgst_synthetic\"}");
  CHECK(std::string(h.tokens.access_token) == "A2");
  CHECK(h.tokens.server_date_s == 1735689600 && h.tokens.expires_in_s == 14400);

  CHECK(h.api.SetSdkToken(std::string(64, 'm').c_str()) == ga::ApiResult::InvalidArgument);
  CHECK(!h.api.has_sdk_token());  // refused: none sent, not the old one
  h.http.Push(401);
  REQUIRE(h.api.StartMint("u", "gadget-1", &h.tokens, 0) == ga::ApiResult::InProgress);
  CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Revoked);
  CHECK(h.http.requests.back().body == "{\"device_id\":\"gadget-1\"}");
  h.http.Push(403);
  REQUIRE(h.api.StartMint("u", "gadget-1", &h.tokens, 0) == ga::ApiResult::InProgress);
  CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Auth);
  CHECK(h.api.StartMint("u", "bad id", &h.tokens, 0) == ga::ApiResult::InvalidArgument);
  CHECK(h.api.StartMint("u\r\nX: y", "gadget-1", &h.tokens, 0) == ga::ApiResult::InvalidArgument);
}

TEST(api_refresh_access_leg_ok) {
  ApiHarness h;
  h.http.Push(200, TokenJson("A2", "R2"));
  REQUIRE(h.api.StartRefresh("A1", "svc:R1", "gadget-1", &h.tokens, 0) == ga::ApiResult::InProgress);
  CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Ok);
  CHECK(h.api.method() == ga::RefreshMethod::AccessToken);
  REQUIRE(h.http.requests.size() == 1);
  CHECK(h.http.requests[0].url == "https://api.muse.ai/device_token/refresh");
  CHECK(h.http.requests[0].Header("Authorization") == "Bearer A1");
}

TEST(api_refresh_falls_to_refresh_leg_on_401_only) {
  {
    ApiHarness h;
    h.http.Push(401);
    h.http.Push(200, TokenJson("A3", "R3"));
    REQUIRE(h.api.StartRefresh("A1", "hatch_refresh:svc:RAW1", "gadget-1", &h.tokens, 0) ==
            ga::ApiResult::InProgress);
    CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Ok);
    CHECK(h.api.method() == ga::RefreshMethod::RefreshToken);
    REQUIRE(h.http.requests.size() == 2);
    CHECK(h.http.requests[1].Header("Authorization") == "Bearer hatch_refresh:RAW1");
    CHECK(h.http.requests[1].body == h.http.requests[0].body);
  }
  {
    ApiHarness h;  // the refresh leg refused with 401: revoked
    h.http.Push(401);
    h.http.Push(401);
    REQUIRE(h.api.StartRefresh("A1", "R1", "gadget-1", &h.tokens, 0) == ga::ApiResult::InProgress);
    CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Revoked);
    CHECK(h.http.requests.size() == 2);
  }
  {
    ApiHarness h;  // the refresh leg refused with 403: refused, not revoked
    h.http.Push(401);
    h.http.Push(403);
    REQUIRE(h.api.StartRefresh("A1", "R1", "gadget-1", &h.tokens, 0) == ga::ApiResult::InProgress);
    CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Auth);
  }
  {
    ApiHarness h;  // a 403 on the access leg ends it there
    h.http.Push(403);
    REQUIRE(h.api.StartRefresh("A1", "R1", "gadget-1", &h.tokens, 0) == ga::ApiResult::InProgress);
    CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Auth);
    CHECK(h.http.requests.size() == 1);
  }
  {
    ApiHarness h;  // a transient access-leg failure never reaches the refresh leg
    for (int i = 0; i < 4; ++i) h.http.Push(502);
    REQUIRE(h.api.StartRefresh("A1", "R1", "gadget-1", &h.tokens, 0) == ga::ApiResult::InProgress);
    CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Failed);
    CHECK(h.http.requests.size() == 4);
  }
  {
    ApiHarness h;  // 401 on the access leg and no refresh token: revoked
    h.http.Push(401);
    REQUIRE(h.api.StartRefresh("A1", nullptr, "gadget-1", &h.tokens, 0) == ga::ApiResult::InProgress);
    CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Revoked);
  }
}

TEST(api_refresh_skips_refused_access_leg) {
  ApiHarness h;
  h.http.Push(503);
  h.http.Push(200, TokenJson("A4", "R4"), kDate);
  REQUIRE(h.api.StartRefresh(nullptr, "R1", "gadget-1", &h.tokens, 0) == ga::ApiResult::InProgress);
  CHECK(RunApi(h.api, h.clock) == ga::ApiResult::Ok);
  REQUIRE(h.http.requests.size() == 2);  // one retry, both on the refresh leg
  CHECK(h.http.requests[0].Header("Authorization") == "Bearer hatch_refresh:R1");
  CHECK(h.http.requests[1].Header("Authorization") == "Bearer hatch_refresh:R1");
  CHECK(h.api.method() == ga::RefreshMethod::RefreshToken);
  CHECK(h.tokens.server_date_s == 1735689600);
  // A refresh token with nothing after its last ':' is refused without a request.
  REQUIRE(h.api.StartRefresh(nullptr, "svc:", "gadget-1", &h.tokens, 0) == ga::ApiResult::Failed);
  CHECK(h.http.requests.size() == 2);
  CHECK(h.api.StartRefresh(nullptr, nullptr, "gadget-1", &h.tokens, 0) ==
        ga::ApiResult::InvalidArgument);
}

TEST(api_cancel_wipes) {
  ApiHarness h;
  h.http.Push(503);
  REQUIRE(h.api.StartRefresh("A1", "R1", "gadget-1", &h.tokens, 0) == ga::ApiResult::InProgress);
  CHECK(h.api.Poll(0) == ga::ApiResult::InProgress);
  h.api.Cancel();
  CHECK(!h.api.busy());
  CHECK(h.api.Poll(10000) == ga::ApiResult::InvalidArgument);
  CHECK(AllZero(h.resp.data(), h.resp.size()));
  CHECK(h.http.requests.size() == 1);
}

}  // namespace giga::acct_test
