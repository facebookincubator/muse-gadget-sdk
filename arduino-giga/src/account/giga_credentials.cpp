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

#include "giga_credentials.h"

#include <cstring>

#include "giga_account_json.h"

namespace giga::account {

CredentialManager::CredentialManager(VmApi& api, CredentialStore& store, AccountClock& clock,
                                     const CredentialPolicy& policy) noexcept
    : api_(api), store_(store), clock_(clock), policy_(policy) {
  refusalIntervalMs_ = policy_.refusal_base_ms;
  // The periodic refresh counts uptime from here, as app.c counts it from boot.
  lastPeriodicMs_ = clock_.MonotonicMs();
}

CredentialManager::~CredentialManager() noexcept {
  SecureZero(&current_, sizeof(current_));
  SecureZero(&next_, sizeof(next_));
  Wipe(fresh_);
}

bool CredentialManager::SetDeviceId(const char* deviceId) noexcept {
  SecureZero(deviceId_, sizeof(deviceId_));
  if (!ValidDeviceId(deviceId)) {
    return false;
  }
  std::memcpy(deviceId_, deviceId, std::strlen(deviceId) + 1);
  return true;
}

uint64_t CredentialManager::AccessExpiresFrom(int64_t expiresInS, int64_t serverDateS,
                                              int64_t wallUnixS) noexcept {
  if (expiresInS <= 0) {
    return 0;
  }
  if (wallUnixS >= kHttpDateAfter) {
    return static_cast<uint64_t>(wallUnixS) + static_cast<uint64_t>(expiresInS);
  }
  if (serverDateS >= kHttpDateAfter) {
    return static_cast<uint64_t>(serverDateS) + static_cast<uint64_t>(expiresInS);
  }
  return 0;
}

// ---- Refusal backoff --------------------------------------------------------------

bool CredentialManager::BackoffActive() noexcept {
  return refusals_ > 0 && haveRefusal_ &&
      clock_.MonotonicMs() - lastRefusalMs_ < refusalIntervalMs_;
}

void CredentialManager::CountRefusal() noexcept {
  if (refusals_ < 255) {
    ++refusals_;
  }
  unsigned doublings = refusals_ - 1u;
  if (doublings > 5u) {
    doublings = 5u;
  }
  uint64_t interval = policy_.refusal_base_ms << doublings;
  if (interval > policy_.refusal_max_ms) {
    interval = policy_.refusal_max_ms;
  }
  refusalIntervalMs_ = interval;
  lastRefusalMs_ = clock_.MonotonicMs();
  haveRefusal_ = true;
}

void CredentialManager::NoteVmCredentialsAccepted() noexcept {
  refusals_ = 0;
  refusalIntervalMs_ = policy_.refusal_base_ms;
  lastRefusalMs_ = 0;
  haveRefusal_ = false;
}

void CredentialManager::NoteVmCredentialsRefused() noexcept { CountRefusal(); }

// ---- Ensure -------------------------------------------------------------------------

CredentialOutcome CredentialManager::BeginEnsure(bool accessTokenRejected,
                                                 bool allowStaleOnRefreshFailure) noexcept {
  if (flow_ != Flow::Idle) {
    return CredentialOutcome::Busy;
  }
  flow_ = Flow::Ensure;
  const CredentialOutcome o = StartEnsure(accessTokenRejected, allowStaleOnRefreshFailure);
  return o == CredentialOutcome::InProgress ? o : Done(o);
}

CredentialOutcome CredentialManager::StartEnsure(bool rejected, bool allowStale) noexcept {
  ensureRejected_ = rejected;
  ensureAllowStale_ = allowStale;
  SecureZero(&current_, sizeof(current_));
  const StoreLoad load = store_.Load(current_);
  if (load == StoreLoad::Error) {
    return CredentialOutcome::Failed;
  }
  if (load == StoreLoad::Empty || current_.access_token[0] == '\0') {
    return CredentialOutcome::NeedsPairing;
  }
  const uint64_t now = clock_.MonotonicMs();
  if (current_.refresh_token[0] == '\0') {
    // An access token without a refresh token: mint the device pair from it,
    // unless a mint was refused moments ago.
    if (BackoffActive()) {
      return CredentialOutcome::BackingOff;
    }
    if (api_.StartMint(current_.access_token, deviceId_, &fresh_, now) != ApiResult::InProgress) {
      return CredentialOutcome::Failed;
    }
    purpose_ = ApiPurpose::Mint;
    return CredentialOutcome::InProgress;
  }
  const bool periodicDue = policy_.periodic_refresh_ms != 0 &&
      now - lastPeriodicMs_ >= policy_.periodic_refresh_ms;
  if (!rejected && !periodicDue) {
    return CredentialOutcome::Ready;  // nothing has complained: keep using it
  }
  if (rejected && BackoffActive()) {
    return CredentialOutcome::BackingOff;
  }
  if (periodicDue && !rejected) {
    lastPeriodicMs_ = now;  // stamp the attempt, not the success
  }
  if (api_.StartRefresh(nullptr, current_.refresh_token, deviceId_, &fresh_, now) !=
      ApiResult::InProgress) {
    return CredentialOutcome::Failed;
  }
  purpose_ = ApiPurpose::Refresh;
  return CredentialOutcome::InProgress;
}

CredentialOutcome CredentialManager::Commit(const char* expectedRefresh,
                                            uint64_t expiresAt) noexcept {
  SecureZero(&next_, sizeof(next_));
  std::memcpy(next_.access_token, fresh_.access_token, sizeof(next_.access_token));
  std::memcpy(next_.refresh_token, fresh_.refresh_token, sizeof(next_.refresh_token));
  next_.access_expires_at = expiresAt;
  Wipe(fresh_);
  const StoreCommit c = store_.Replace(next_, expectedRefresh);
  CredentialOutcome o = CredentialOutcome::StoreFailed;
  if (c == StoreCommit::Durable) {
    std::memcpy(&current_, &next_, sizeof(current_));
    lastExpiresAt_ = expiresAt;
    lastPeriodicMs_ = clock_.MonotonicMs();  // note_access_token_fresh()
    o = CredentialOutcome::Ready;
  } else if (c == StoreCommit::Superseded) {
    // A newer pair was stored meanwhile: keep it and use it.
    SecureZero(&current_, sizeof(current_));
    o = store_.Load(current_) == StoreLoad::Ok && current_.access_token[0] != '\0'
        ? CredentialOutcome::Ready
        : CredentialOutcome::Failed;
  }
  // Failed: the store kept the old pair; so do we (current_ unchanged).
  SecureZero(&next_, sizeof(next_));
  return o;
}

CredentialOutcome CredentialManager::Revoke(const char* expectedRefresh) noexcept {
  const StoreCommit c = store_.EraseIfCurrent(expectedRefresh);
  if (c == StoreCommit::Superseded) {
    // The revocation was for a pair since replaced: keep the new one.
    SecureZero(&current_, sizeof(current_));
    return store_.Load(current_) == StoreLoad::Ok ? CredentialOutcome::Ready
                                                  : CredentialOutcome::Failed;
  }
  eraseUnverified_ = c != StoreCommit::Durable;
  NoteVmCredentialsAccepted();  // the refusal count belongs to the dead pair
  SecureZero(&current_, sizeof(current_));
  return CredentialOutcome::Revoked;
}

CredentialOutcome CredentialManager::OnEnsureApiDone(ApiResult r) noexcept {
  const ApiPurpose purpose = purpose_;
  purpose_ = ApiPurpose::None;
  if (purpose == ApiPurpose::Mint) {
    switch (r) {
      case ApiResult::Ok:
        // As app.c's store_token_pair: a minted pair carries no expiry.
        return Commit("", 0);
      case ApiResult::Revoked:
        return Revoke("");
      case ApiResult::Auth:
        CountRefusal();
        return CredentialOutcome::Refused;
      default:
        Wipe(fresh_);
        return CredentialOutcome::Failed;
    }
  }
  // Refresh.
  switch (r) {
    case ApiResult::Ok: {
      const uint64_t exp =
          AccessExpiresFrom(fresh_.expires_in_s, fresh_.server_date_s, clock_.WallUnixS());
      char used[kTokenCap];
      std::memcpy(used, current_.refresh_token, sizeof(used));
      const CredentialOutcome o = Commit(used, exp);
      SecureZero(used, sizeof(used));
      return o;
    }
    case ApiResult::Auth:
    case ApiResult::Revoked:
      Wipe(fresh_);
      if (ensureAllowStale_) {
        return CredentialOutcome::Ready;  // keep the stale pair
      }
      if (r == ApiResult::Revoked) {
        char used[kTokenCap];
        std::memcpy(used, current_.refresh_token, sizeof(used));
        const CredentialOutcome o = Revoke(used);
        SecureZero(used, sizeof(used));
        return o;
      }
      CountRefusal();  // a 403 is not proof the pair is dead: keep it
      return CredentialOutcome::Refused;
    default:
      Wipe(fresh_);
      return ensureAllowStale_ ? CredentialOutcome::Ready : CredentialOutcome::Failed;
  }
}

// ---- fetch_vms with one refresh -------------------------------------------------------

CredentialOutcome CredentialManager::BeginFetchVms(VmList* out) noexcept {
  if (flow_ != Flow::Idle) {
    return CredentialOutcome::Busy;
  }
  if (out == nullptr) {
    return CredentialOutcome::Failed;
  }
  fetchOut_ = out;
  flow_ = Flow::FetchEnsure1;
  return AfterEnsure(StartEnsure(false, true));
}

CredentialOutcome CredentialManager::StartFetch(Flow flow) noexcept {
  flow_ = flow;
  if (api_.StartFetchVms(current_.access_token, fetchOut_, clock_.MonotonicMs()) !=
      ApiResult::InProgress) {
    return Done(CredentialOutcome::Failed);
  }
  purpose_ = ApiPurpose::Fetch;
  return CredentialOutcome::InProgress;
}

CredentialOutcome CredentialManager::AfterEnsure(CredentialOutcome o) noexcept {
  if (o == CredentialOutcome::InProgress) {
    return o;
  }
  if (o != CredentialOutcome::Ready) {
    return Done(o);
  }
  return StartFetch(flow_ == Flow::FetchEnsure1 ? Flow::Fetch1 : Flow::Fetch2);
}

CredentialOutcome CredentialManager::OnFetchDone(ApiResult r) noexcept {
  purpose_ = ApiPurpose::None;
  if (r == ApiResult::Ok) {
    NoteVmCredentialsAccepted();
    return Done(CredentialOutcome::Ready);
  }
  if (r == ApiResult::Auth && flow_ == Flow::Fetch1) {
    flow_ = Flow::FetchEnsure2;
    return AfterEnsure(StartEnsure(true, false));
  }
  if (r == ApiResult::Auth) {
    // Refused again right after a refresh: the new credential does not
    // work, which is not proof the pairing is gone. Back off; keep it.
    NoteVmCredentialsRefused();
    return Done(CredentialOutcome::Refused);
  }
  return Done(CredentialOutcome::Failed);
}

// ---- Driving -----------------------------------------------------------------------

CredentialOutcome CredentialManager::Poll() noexcept {
  if (flow_ == Flow::Idle || purpose_ == ApiPurpose::None) {
    return CredentialOutcome::Failed;
  }
  const ApiResult r = api_.Poll(clock_.MonotonicMs());
  if (r == ApiResult::InProgress) {
    return CredentialOutcome::InProgress;
  }
  lastApi_ = r;
  if (purpose_ == ApiPurpose::Fetch) {
    return OnFetchDone(r);
  }
  const CredentialOutcome o = OnEnsureApiDone(r);
  if (flow_ == Flow::Ensure) {
    return Done(o);
  }
  return AfterEnsure(o);
}

void CredentialManager::Cancel() noexcept {
  api_.Cancel();
  (void)Done(CredentialOutcome::Failed);
}

CredentialOutcome CredentialManager::Done(CredentialOutcome o) noexcept {
  flow_ = Flow::Idle;
  purpose_ = ApiPurpose::None;
  fetchOut_ = nullptr;
  SecureZero(&current_, sizeof(current_));
  SecureZero(&next_, sizeof(next_));
  Wipe(fresh_);
  return o;
}

}  // namespace giga::account
