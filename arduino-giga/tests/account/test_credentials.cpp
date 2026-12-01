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

// CredentialManager: the app.c token lifecycle on a fake durable store.

#include "account_test_support.h"

namespace giga::acct_test {
namespace {

using O = ga::CredentialOutcome;

struct Mgr {
  Mgr() {
    m.SetDeviceId("gadget-1a2b3c");
    store.Set("A1", "R1", 111);
  }
  O Ensure(bool rejected, bool allowStale) {
    return RunManager(m, clock, m.BeginEnsure(rejected, allowStale));
  }
  O Fetch() { return RunManager(m, clock, m.BeginFetchVms(&vms)); }

  FakeHttp http;
  FakeClock clock;
  std::vector<uint8_t> resp = std::vector<uint8_t>(ga::kMaxResponseBytes);
  ga::VmApi api{http, resp.data(), resp.size()};
  FakeStore store;
  ga::CredentialManager m{api, store, clock};
  ga::VmList vms;
};

const char* kDate = "Wed, 01 Jan 2025 00:00:00 GMT";  // 1735689600

}  // namespace

TEST(cred_needs_pairing_and_load_error) {
  Mgr g;
  g.store.Set("", "");
  CHECK(g.Ensure(false, true) == O::NeedsPairing);
  g.store.load_error = true;
  CHECK(g.Ensure(false, true) == O::Failed);
  CHECK(g.http.requests.empty());
}

TEST(cred_ready_without_request_until_periodic) {
  Mgr g;
  CHECK(g.Ensure(false, true) == O::Ready);
  CHECK(g.http.requests.empty());
  g.clock.mono += 30ull * 24 * 3600 * 1000 - 1;
  CHECK(g.Ensure(false, true) == O::Ready);
  CHECK(g.http.requests.empty());
  g.clock.mono += 1;  // 30 days of uptime: proactive refresh
  g.clock.wall = 1800000000;
  g.http.Push(200, TokenJson("A2", "R2"), kDate);
  CHECK(g.Ensure(false, true) == O::Ready);
  REQUIRE(g.http.requests.size() == 1);
  CHECK(g.http.requests[0].Header("Authorization") == "Bearer hatch_refresh:R1");  // refresh leg only
  CHECK(g.store.access_token == "A2" && g.store.refresh_token == "R2");
  CHECK(g.store.expires == 1800000000ull + 14400);  // wall clock set: now + expires_in
  CHECK(g.Ensure(false, true) == O::Ready);  // the clock restarted with the new pair
  CHECK(g.http.requests.size() == 1);
}

TEST(cred_periodic_failure_keeps_token_and_stamps_attempt) {
  Mgr g;
  g.clock.mono += 30ull * 24 * 3600 * 1000;
  for (int i = 0; i < 4; ++i) g.http.Push(503);
  CHECK(g.Ensure(false, true) == O::Ready);  // not urgent: the token still works
  CHECK(g.store.access_token == "A1");
  CHECK(g.http.requests.size() == 4);
  CHECK(g.Ensure(false, true) == O::Ready);  // not retried on every call
  CHECK(g.http.requests.size() == 4);
}

TEST(cred_rejected_refresh_stores_with_server_date_expiry) {
  Mgr g;
  g.http.Push(200, TokenJson("A2", "R2"), kDate);
  CHECK(g.Ensure(true, false) == O::Ready);
  CHECK(g.store.access_token == "A2" && g.store.refresh_token == "R2");
  CHECK(g.store.expires == 1735689600ull + 14400);  // wall clock unset: Date + expires_in
  CHECK(g.m.access_expires_at() == g.store.expires);
  CHECK(g.store.proof_key == "K-synthetic-proof-key");
  g.store.Set("A2", "R2");
  g.http.Push(200, TokenJson("A3", "R3"));  // no Date, no wall clock
  CHECK(g.Ensure(true, false) == O::Ready);
  CHECK(g.store.expires == 0);
}

TEST(cred_store_failure_preserves_old_set) {
  Mgr g;
  g.store.fail_replace = true;
  g.http.Push(200, TokenJson("A2", "R2"), kDate);
  CHECK(g.Ensure(true, false) == O::StoreFailed);
  CHECK(g.store.access_token == "A1" && g.store.refresh_token == "R1" && g.store.expires == 111);
  CHECK(g.store.proof_key == "K-synthetic-proof-key");
  CHECK(g.store.replaces == 1 && g.store.erases == 0);
  // The next ensure still works from the old pair (and asks again).
  g.store.fail_replace = false;
  g.http.Push(200, TokenJson("A3", "R3"));
  CHECK(g.Ensure(true, false) == O::Ready);
  CHECK(g.http.requests.back().Header("Authorization") == "Bearer hatch_refresh:R1");
  CHECK(g.store.access_token == "A3");
}

TEST(cred_superseded_pair_is_kept) {
  Mgr g;
  g.http.Push(200, TokenJson("A2", "R2"));
  REQUIRE(g.m.BeginEnsure(true, false) == O::InProgress);
  g.store.Set("PHONE-A", "PHONE-R");  // the device session stored a newer pair meanwhile
  CHECK(RunManager(g.m, g.clock, O::InProgress) == O::Ready);
  CHECK(g.store.access_token == "PHONE-A" && g.store.refresh_token == "PHONE-R");
}

TEST(cred_revoked_401_erases_only_its_pair) {
  {
    Mgr g;
    g.http.Push(401);
    CHECK(g.Ensure(true, false) == O::Revoked);
    CHECK(!g.store.has && g.store.erases == 1);
    CHECK(!g.m.erase_unverified());
  }
  {
    Mgr g;
    g.http.Push(401);
    REQUIRE(g.m.BeginEnsure(true, false) == O::InProgress);
    g.store.Set("NEW-A", "NEW-R");
    CHECK(RunManager(g.m, g.clock, O::InProgress) == O::Ready);  // a newer pair survives
    CHECK(g.store.access_token == "NEW-A");
  }
  {
    Mgr g;
    g.store.fail_erase = true;
    g.http.Push(401);
    CHECK(g.Ensure(true, false) == O::Revoked);
    CHECK(g.m.erase_unverified());
  }
  {
    Mgr g;  // allowStale: a refused refresh keeps the stale pair
    g.http.Push(401);
    CHECK(g.Ensure(true, true) == O::Ready);
    CHECK(g.store.has && g.store.erases == 0);
  }
}

TEST(cred_403_refused_backoff_doubles_to_cap) {
  Mgr g;
  g.http.Push(403);
  CHECK(g.Ensure(true, false) == O::Refused);
  CHECK(g.store.has && g.store.access_token == "A1");  // kept: not proof of revocation
  CHECK(g.m.refusals() == 1 && g.m.refusal_interval_ms() == 60000);
  CHECK(g.Ensure(true, false) == O::BackingOff);
  CHECK(g.http.requests.size() == 1);
  CHECK(g.Ensure(false, true) == O::Ready);  // unrefused use is not blocked
  const uint64_t expect[] = {120000, 240000, 480000, 960000, 1800000, 1800000};
  for (uint64_t want : expect) {
    g.clock.mono += g.m.refusal_interval_ms();
    g.http.Push(403);
    CHECK(g.Ensure(true, false) == O::Refused);
    CHECK(g.m.refusal_interval_ms() == want);
  }
  g.m.NoteVmCredentialsAccepted();
  CHECK(g.m.refusals() == 0 && !g.m.BackoffActive());
}

TEST(cred_transient_failure) {
  Mgr g;
  for (int i = 0; i < 4; ++i) g.http.Push(500);
  CHECK(g.Ensure(true, false) == O::Failed);
  for (int i = 0; i < 4; ++i) g.http.Push(500);
  CHECK(g.Ensure(true, true) == O::Ready);
  CHECK(g.store.access_token == "A1");
  CHECK(g.m.refusals() == 0);
}

TEST(cred_mint_when_no_refresh_token) {
  {
    Mgr g;
    g.store.Set("SETUP-ACCESS", "");
    g.http.Push(200, TokenJson("A2", "R2"), kDate);
    CHECK(g.Ensure(false, true) == O::Ready);
    CHECK(g.http.requests[0].url == "https://api.muse.ai/device_token/mint");
    CHECK(g.http.requests[0].Header("Authorization") == "Bearer SETUP-ACCESS");
    CHECK(g.http.requests[0].body == "{\"device_id\":\"gadget-1a2b3c\"}");
    CHECK(g.store.access_token == "A2" && g.store.refresh_token == "R2");
    CHECK(g.store.expires == 0);  // as app.c: a minted pair carries no expiry
  }
  {
    Mgr g;
    g.store.Set("SETUP-ACCESS", "");
    g.http.Push(401);
    CHECK(g.Ensure(false, true) == O::Revoked);
    CHECK(!g.store.has);
  }
  {
    Mgr g;
    g.store.Set("SETUP-ACCESS", "");
    g.http.Push(403);
    CHECK(g.Ensure(false, true) == O::Refused);
    CHECK(g.store.has);
    CHECK(g.Ensure(false, true) == O::BackingOff);  // a refused mint waits out the backoff
    CHECK(g.http.requests.size() == 1);
  }
  {
    Mgr g;
    g.store.Set("SETUP-ACCESS", "");
    CHECK(g.m.SetDeviceId("bad id") == false);
    CHECK(g.Ensure(false, true) == O::Failed);  // no device id: no request
    CHECK(g.http.requests.empty());
  }
}

TEST(cred_fetch_ok_resets_backoff) {
  Mgr g;
  g.m.NoteVmCredentialsRefused();
  g.http.Push(200, VmJson(2, 0));
  CHECK(g.Fetch() == O::Ready);
  CHECK(g.vms.count == 2);
  CHECK(g.http.requests[0].Header("Authorization") == "Bearer A1");
  CHECK(g.m.refusals() == 0);
}

TEST(cred_fetch_refreshes_once_on_401) {
  Mgr g;
  g.http.Push(401);                                     // fetch with A1
  g.http.Push(200, TokenJson("A2", "R2"), kDate);       // refresh leg with R1
  g.http.Push(200, VmJson(1));                          // fetch with A2
  CHECK(g.Fetch() == O::Ready);
  REQUIRE(g.http.requests.size() == 3);
  CHECK(g.http.requests[1].Header("Authorization") == "Bearer hatch_refresh:R1");
  CHECK(g.http.requests[2].Header("Authorization") == "Bearer A2");
  CHECK(g.vms.count == 1);
  CHECK(g.store.access_token == "A2");
}

TEST(cred_fetch_refused_twice_is_not_revocation) {
  Mgr g;
  g.http.Push(403);
  g.http.Push(200, TokenJson("A2", "R2"));
  g.http.Push(401);
  CHECK(g.Fetch() == O::Refused);
  CHECK(g.store.has && g.store.access_token == "A2");  // the new pair stays stored
  CHECK(g.m.refusals() == 1 && g.m.BackoffActive());
  CHECK(g.vms.count == 0);
  // During the backoff another refused fetch does not refresh again.
  g.http.Push(401);
  CHECK(g.Fetch() == O::BackingOff);
  CHECK(g.http.requests.size() == 4);
}

TEST(cred_fetch_refresh_revoked_or_store_failure) {
  {
    Mgr g;
    g.http.Push(401);
    g.http.Push(401);
    CHECK(g.Fetch() == O::Revoked);
    CHECK(!g.store.has);
    CHECK(g.http.requests.size() == 2);
  }
  {
    Mgr g;
    g.store.fail_replace = true;
    g.http.Push(401);
    g.http.Push(200, TokenJson("A2", "R2"));
    CHECK(g.Fetch() == O::StoreFailed);
    CHECK(g.store.access_token == "A1" && g.store.refresh_token == "R1");
    CHECK(g.http.requests.size() == 2);  // no fetch with an unstored pair
  }
  {
    Mgr g;
    for (int i = 0; i < 4; ++i) g.http.Push(503);
    CHECK(g.Fetch() == O::Failed);
    CHECK(g.store.access_token == "A1");
  }
}

TEST(cred_busy_and_cancel) {
  Mgr g;
  g.http.Push(503);
  REQUIRE(g.m.BeginEnsure(true, false) == O::InProgress);
  CHECK(g.m.BeginFetchVms(&g.vms) == O::Busy);
  CHECK(g.m.Poll() == O::InProgress);
  g.m.Cancel();
  CHECK(!g.m.busy() && !g.api.busy());
  CHECK(g.store.access_token == "A1");
  CHECK(g.m.BeginEnsure(false, true) == O::Ready);
}

}  // namespace giga::acct_test
