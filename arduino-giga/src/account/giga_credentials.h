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

// The device-token lifecycle of esp32/main/app.c for the GIGA target, on an
// injected durable store:
//
//   EnsureAccessToken  (ensure_access_token_ready_with_gate_held)
//     no access token          -> NeedsPairing
//     access, no refresh token -> mint a pair from it (unless refusal backoff)
//     nothing refused and the periodic refresh (30 days of uptime) not due
//                              -> Ready, no request
//     refused but backing off  -> BackingOff
//     otherwise refresh on the refresh-token leg only (never re-present a
//     refused access token), then store the new pair:
//       Durable    -> Ready (new pair in use)
//       Superseded -> Ready (a newer pair was stored meanwhile; reloaded)
//       Failed     -> StoreFailed (the old pair, its proof key K and the rest
//                     of the parent's set stay exactly as they were)
//     refresh refused: allowStale keeps the stale pair (Ready); otherwise a
//       401 erases the pair it was for (Revoked; a newer pair survives) and a
//       403 keeps it and backs off 1, 2, 4 ... 30 min (Refused).
//     refresh failed otherwise: Ready with allowStale, else Failed.
//
//   FetchVms  (fetch_vms_with_refresh_with_gate_held)
//     ensure (allowStale) -> fetch_vms; on 401/403 ensure(rejected,
//     !allowStale) and fetch once more; a second refusal is NOT a revocation
//     (the API can mint dead tokens): it backs off and reports Refused.
//
// Access expiry (access_expires_from): now + expires_in while the wall clock
// is set (>= 2024), else the response's Date + expires_in, else 0. It is
// stored with the pair; refreshes are reactive, not timed from it.
//
// One operation at a time; Poll() drives it and never blocks.

#pragma once

#include <cstddef>
#include <cstdint>

#include "giga_vm_api.h"

namespace giga::account {

struct StoredCredentials {
  char access_token[kTokenCap]{};
  char refresh_token[kTokenCap]{};  // "" when the pair has none yet
  uint64_t access_expires_at{0};    // unix seconds, 0: unknown
};

enum class StoreLoad : uint8_t { Ok, Empty, Error };
enum class StoreCommit : uint8_t { Durable, Superseded, Failed };

// The parent's durable credential store (flash/KVStore, journalled).
class CredentialStore {
 public:
  virtual ~CredentialStore() = default;
  // The current pair. Empty: no access token stored.
  virtual StoreLoad Load(StoredCredentials& out) = 0;
  // Replace the pair (and its expiry) in one durable commit, only if the
  // stored refresh token still equals `expectedRefresh` ("" = none stored).
  // Durable: written and read back. Superseded: another pair is stored;
  // nothing written. Failed: nothing changed - the old pair, K, node id and
  // the rest of the setup intact.
  virtual StoreCommit Replace(const StoredCredentials& next,
                              const char* expectedRefresh) = 0;
  // Revocation: erase the pair (Wi-Fi kept) only if it still holds
  // `expectedRefresh`. Durable: erased. Superseded: a newer pair, kept.
  virtual StoreCommit EraseIfCurrent(const char* expectedRefresh) = 0;
};

class AccountClock {
 public:
  virtual ~AccountClock() = default;
  virtual uint64_t MonotonicMs() = 0;
  // Unix seconds, or anything before 2024 when the wall clock is not set.
  virtual int64_t WallUnixS() = 0;
};

struct CredentialPolicy {
  uint64_t refusal_base_ms{60u * 1000u};        // VM_AUTH_REFRESH_RETRY_INTERVAL
  uint64_t refusal_max_ms{30u * 60u * 1000u};   // VM_AUTH_REFRESH_MAX_INTERVAL
  uint64_t periodic_refresh_ms{30ull * 24 * 60 * 60 * 1000};  // 0: off
};

enum class CredentialOutcome : uint8_t {
  InProgress,
  Ready,         // a stored access token is usable (or fetch_vms succeeded)
  NeedsPairing,  // no access token stored
  BackingOff,    // refused recently: not asking again yet
  Refused,       // 403 on mint/refresh, or VM credentials refused twice
  Revoked,       // 401 on mint/refresh: the pair was erased; pair again
  Failed,        // transport/server/format failure, or bad input
  StoreFailed,   // a new pair could not be stored durably; the old one kept
  Busy,
};

class CredentialManager {
 public:
  CredentialManager(VmApi& api, CredentialStore& store, AccountClock& clock,
                    const CredentialPolicy& policy = CredentialPolicy{}) noexcept;
  ~CredentialManager() noexcept;
  CredentialManager(const CredentialManager&) = delete;
  CredentialManager& operator=(const CredentialManager&) = delete;

  // The node id the tokens are for (identity_node_id()): device_id in mint
  // and refresh bodies.
  bool SetDeviceId(const char* deviceId) noexcept;

  CredentialOutcome BeginEnsure(bool accessTokenRejected,
                                bool allowStaleOnRefreshFailure) noexcept;
  CredentialOutcome BeginFetchVms(VmList* out) noexcept;
  // Drives the operation; InProgress until done, then its outcome (once).
  CredentialOutcome Poll() noexcept;
  [[nodiscard]] bool busy() const noexcept { return flow_ != Flow::Idle; }
  [[nodiscard]] uint64_t next_due_ms() const noexcept { return api_.next_due_ms(); }
  void Cancel() noexcept;

  // fetch_vms accepted the credentials: clears the refusal backoff.
  void NoteVmCredentialsAccepted() noexcept;
  // Freshly obtained VM credentials were refused: widens the backoff.
  void NoteVmCredentialsRefused() noexcept;
  [[nodiscard]] bool BackoffActive() noexcept;
  [[nodiscard]] unsigned refusals() const noexcept { return refusals_; }
  [[nodiscard]] uint64_t refusal_interval_ms() const noexcept { return refusalIntervalMs_; }
  // From the last successful refresh stored (0: unknown).
  [[nodiscard]] uint64_t access_expires_at() const noexcept { return lastExpiresAt_; }
  [[nodiscard]] bool erase_unverified() const noexcept { return eraseUnverified_; }
  [[nodiscard]] ApiResult last_api_result() const noexcept { return lastApi_; }

  // access_expires_from(), exposed for tests and the parent.
  static uint64_t AccessExpiresFrom(int64_t expiresInS, int64_t serverDateS,
                                    int64_t wallUnixS) noexcept;

 private:
  enum class Flow : uint8_t { Idle, Ensure, FetchEnsure1, Fetch1, FetchEnsure2, Fetch2 };
  enum class ApiPurpose : uint8_t { None, Mint, Refresh, Fetch };

  CredentialOutcome StartEnsure(bool rejected, bool allowStale) noexcept;
  CredentialOutcome OnEnsureApiDone(ApiResult r) noexcept;
  CredentialOutcome AfterEnsure(CredentialOutcome o) noexcept;  // fetch flow
  CredentialOutcome OnFetchDone(ApiResult r) noexcept;
  CredentialOutcome StartFetch(Flow flow) noexcept;
  CredentialOutcome Commit(const char* expectedRefresh, uint64_t expiresAt) noexcept;
  CredentialOutcome Done(CredentialOutcome o) noexcept;
  CredentialOutcome Revoke(const char* expectedRefresh) noexcept;
  void CountRefusal() noexcept;

  VmApi& api_;
  CredentialStore& store_;
  AccountClock& clock_;
  CredentialPolicy policy_;

  char deviceId_[kDeviceIdCap]{};
  Flow flow_{Flow::Idle};
  ApiPurpose purpose_{ApiPurpose::None};
  bool ensureRejected_{false};
  bool ensureAllowStale_{false};
  VmList* fetchOut_{nullptr};

  StoredCredentials current_{};
  StoredCredentials next_{};
  DeviceTokens fresh_{};

  unsigned refusals_{0};
  uint64_t refusalIntervalMs_{0};
  uint64_t lastRefusalMs_{0};
  bool haveRefusal_{false};
  uint64_t lastPeriodicMs_{0};
  uint64_t lastExpiresAt_{0};
  bool eraseUnverified_{false};
  ApiResult lastApi_{ApiResult::Ok};
};

}  // namespace giga::account
