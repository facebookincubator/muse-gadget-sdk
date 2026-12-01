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

// The Muse account API for the GIGA target: fetch_vms, device_token/mint and
// device_token/refresh, as esp32/main/vm_api.c does them, minus ESP-IDF.
//
//   - Server policy (esp32/components/muse/muse_server_hosts.h): the API base
//     is exactly https://api.muse.ai (or the older https://hatch-api.meta.ai)
//     and the Noise host exactly hatch.metaaivm.com, unless the build sets
//     GIGA_ACCOUNT_CUSTOM_SERVER_HOSTS=1 for development.
//   - HTTP goes through an injected synchronous HttpJsonClient that must not
//     follow redirects (a 3xx is returned as is and fails here), so
//     Authorization never reaches another origin.
//   - Retries: at most 4 attempts per request, 500 ms / 1 s / 2 s apart, for a
//     transport failure (status 0), 408, 429 and 5xx only; 401/403 never.
//     Nothing sleeps: VmApi::Poll(now) runs the next attempt once it is due.
//   - Status semantics: fetch_vms maps 401 and 403 to Auth ("refresh
//     first"); mint and refresh map 401 to Revoked (the credential will never
//     work again) and 403 to Auth (refused, keep it, back off).
//   - Refresh: the access-token leg first (skipped when the caller passes no
//     access token because it was just refused), then, only if that leg got
//     a 401, the refresh-token leg with "Bearer hatch_refresh:<raw>".
//
// Tokens, ids, bodies and headers are never logged (this module has no
// logging at all) and every scratch buffer holding them is zeroed after use.

#pragma once

#include <cstddef>
#include <cstdint>

namespace giga::account {

// ---- Limits (from vm_api.c / app.c) ---------------------------------------------

inline constexpr size_t kMaxVms = 8;               // VM_API_MAX_VMS
inline constexpr size_t kTokenCap = 2048;          // TOKEN_BUF_BYTES, NUL included
inline constexpr size_t kVmUrlCap = 256;
inline constexpr size_t kVmIdCap = 128;
inline constexpr size_t kVmNameCap = 128;
inline constexpr size_t kSdkTokenCap = 64;         // s_sdk_token[64]
inline constexpr size_t kDeviceIdCap = 64;
inline constexpr size_t kApiBaseCap = 256;
inline constexpr size_t kMaxResponseBytes = 32u * 1024u;  // MAX_RESPONSE_BYTES
inline constexpr int kMaxAttempts = 4;             // MAX_FETCH_ATTEMPTS
inline constexpr uint32_t kInitialBackoffMs = 500;  // INITIAL_BACKOFF_MS
inline constexpr int64_t kHttpDateAfter = 1704067200;  // 2024-01-01
inline constexpr int64_t kMaxExpiresInS = 10LL * 366 * 86400;

inline constexpr char kDefaultApiBase[] = "https://api.muse.ai";
inline constexpr char kLegacyApiBase[] = "https://hatch-api.meta.ai";
inline constexpr char kDefaultNoiseHost[] = "hatch.metaaivm.com";

// ---- Server policy ------------------------------------------------------------------

// Empty or NULL means the default and always passes.
bool ApiBaseAllowed(const char* url) noexcept;
bool NoiseHostAllowed(const char* host) noexcept;

// An HTTP Date header in RFC 7231 IMF-fixdate form ("Sun, 06 Nov 1994
// 08:49:37 GMT", the weekday matching the date) as unix seconds; 0 for
// anything else. vm_api_parse_http_date's rules exactly.
int64_t ParseHttpDate(const char* s) noexcept;

// ---- HTTP adapter (supplied by the platform) --------------------------------------------

enum class HttpMethod : uint8_t { Get, Post };

struct HttpHeader {
  const char* name;
  const char* value;
};

struct HttpRequest {
  HttpMethod method{HttpMethod::Get};
  const char* url{nullptr};          // absolute https URL on an allowed API base
  const HttpHeader* headers{nullptr};  // Authorization, X-API-Version, ...
  size_t header_count{0};
  const uint8_t* body{nullptr};      // JSON for POST
  size_t body_len{0};
};

struct HttpResponse {
  int status{0};          // 0: no HTTP response (DNS, TCP, TLS, timeout)
  size_t body_len{0};     // bytes written to the response span
  bool truncated{false};  // the body did not fit the span
  char date[40]{};        // the raw Date header, "" if none
};

// Synchronous HTTPS. Requirements on the adapter:
//   - verify the server certificate; send the given headers only;
//   - never follow redirects: return the 3xx itself;
//   - write at most response_body.size() bytes and set truncated if more
//     arrived; never log headers or bodies.
class HttpJsonClient {
 public:
  virtual ~HttpJsonClient() = default;
  virtual void Perform(const HttpRequest& request, uint8_t* responseBody,
                       size_t responseCap, HttpResponse& response) = 0;
};

// ---- Results --------------------------------------------------------------------------

enum class ApiResult : uint8_t {
  Ok,
  Failed,           // transport/server/format failure (VM_API_ERR_FAILED)
  Auth,             // 401/403 on fetch_vms, 403 on mint/refresh (VM_API_ERR_AUTH)
  Revoked,          // 401 on mint/refresh (VM_API_ERR_REVOKED)
  InvalidArgument,  // refused before any request
  Busy,             // another operation is in flight
  InProgress,
};

enum class RefreshMethod : uint8_t { None, AccessToken, RefreshToken };

enum class FormatError : uint8_t {
  None,
  Json,             // see json_error()
  NotAnObject,
  ErrorReported,    // error_title / backend_error_code present
  MissingVmList,
  MissingTokens,
  TruncatedBody,
  Redirect,         // a 3xx reached us
};

// ---- Parsed data (caller-owned, fixed size) -------------------------------------------------

struct VmEntry {
  char url[kVmUrlCap]{};          // vm_ws_url, else vm_url
  char auth_token[kTokenCap]{};   // this VM's own token
  char name[kVmNameCap]{};        // may be "" (absent, or too long: see name_truncated)
  char id[kVmIdCap]{};            // may be "" (then derived from url)
  bool is_default{false};
  bool name_truncated{false};
};

struct VmList {
  VmEntry entries[kMaxVms];
  size_t count{0};
  size_t skipped{0};    // entries without a usable url/token, or with overlong fields
  bool truncated{false};  // more than kMaxVms usable entries: the rest ignored
};

struct DeviceTokens {
  char access_token[kTokenCap]{};
  char refresh_token[kTokenCap]{};
  int64_t expires_in_s{0};   // 0: absent or not a whole number in range
  int64_t server_date_s{0};  // 0: no valid Date at or after 2024
};

// Zeroes a token set / VM list (tokens included).
void Wipe(DeviceTokens& t) noexcept;
void Wipe(VmList& l) noexcept;

// Pure parsers, also used by the tests. `body` need not be NUL-terminated.
ApiResult ParseFetchVms(const uint8_t* body, size_t len, VmList& out,
                        FormatError* why = nullptr) noexcept;
ApiResult ParseTokenPair(const uint8_t* body, size_t len, int64_t serverDateS,
                         DeviceTokens& out, FormatError* why = nullptr) noexcept;

// The default entry, else the first; NULL for an empty list (vm_find_default).
const VmEntry* FindDefaultVm(const VmList& list) noexcept;
const VmEntry* FindVmByUrl(const VmList& list, const char* url) noexcept;

// The VM id and this entry's own token (vm_connect.h): the entry's id, else
// the first label of a wss://<id>.<domain>/ URL in [A-Za-z0-9-]; false (and
// nothing written) when the entry cannot supply both. Never another entry's
// token, never a truncated id.
bool VmConnectParams(const VmEntry& entry, char* idOut, size_t idCap,
                     const char** tokenOut) noexcept;

// Retry classification (http_status_retryable).
bool HttpStatusRetryable(int status) noexcept;

// Validation of runtime inputs: printable ASCII without '"' or '\\'.
bool ValidSdkToken(const char* token) noexcept;   // 1..63 chars
bool ValidDeviceId(const char* id) noexcept;      // 1..63 chars
bool ValidToken(const char* token) noexcept;      // 1..2047 chars

// ---- The API client ---------------------------------------------------------------------

// One operation at a time, driven by Poll(): each Poll performs at most one
// HTTP request, and only once its attempt is due, so the caller's worker
// never blocks on a backoff. Results go to the caller's structures given at
// Start*; tokens passed to Start* are copied, so the caller may wipe them.
class VmApi {
 public:
  // `responseBuffer` holds one response body (<= kMaxResponseBytes used).
  VmApi(HttpJsonClient& http, uint8_t* responseBuffer, size_t responseCap) noexcept;
  ~VmApi() noexcept;
  VmApi(const VmApi&) = delete;
  VmApi& operator=(const VmApi&) = delete;

  // The provisioned api_url_v2. Empty/NULL restores the default. A base the
  // policy refuses leaves the default in place and returns InvalidArgument.
  ApiResult SetApiBase(const char* url) noexcept;
  // Optional SDK token sent with mint and refresh. NULL/empty: none. An
  // invalid one is refused (InvalidArgument) and none is sent.
  ApiResult SetSdkToken(const char* token) noexcept;
  [[nodiscard]] bool has_sdk_token() const noexcept { return sdkToken_[0] != '\0'; }
  [[nodiscard]] const char* api_base() const noexcept { return apiBase_; }

  ApiResult StartFetchVms(const char* accessToken, VmList* out, uint64_t nowMs) noexcept;
  ApiResult StartMint(const char* sourceToken, const char* deviceId,
                      DeviceTokens* out, uint64_t nowMs) noexcept;
  // accessToken NULL/empty skips the access-token leg.
  ApiResult StartRefresh(const char* accessToken, const char* refreshToken,
                         const char* deviceId, DeviceTokens* out,
                         uint64_t nowMs) noexcept;

  // InProgress until the operation finishes; then its result (once).
  ApiResult Poll(uint64_t nowMs) noexcept;
  [[nodiscard]] bool busy() const noexcept { return op_ != Op::None; }
  // When Poll() will next do work (only meaningful while busy()).
  [[nodiscard]] uint64_t next_due_ms() const noexcept { return dueMs_; }
  // Drops the operation and wipes its scratch.
  void Cancel() noexcept;

  // About the last finished operation (no secrets).
  [[nodiscard]] RefreshMethod method() const noexcept { return method_; }
  [[nodiscard]] int last_status() const noexcept { return lastStatus_; }
  [[nodiscard]] int attempts() const noexcept { return attemptsTotal_; }
  [[nodiscard]] FormatError format_error() const noexcept { return formatError_; }

 private:
  enum class Op : uint8_t { None, FetchVms, Mint, RefreshAccessLeg, RefreshTokenLeg };

  ApiResult BeginRequest(Op op, uint64_t nowMs) noexcept;
  ApiResult Attempt(uint64_t nowMs) noexcept;
  ApiResult Finish(ApiResult r) noexcept;
  bool BuildBearer(const char* prefix, const char* token) noexcept;
  bool BuildDeviceBody(const char* deviceId) noexcept;
  bool BuildUrl(const char* path) noexcept;
  void WipeScratch() noexcept;

  HttpJsonClient& http_;
  uint8_t* resp_;
  size_t respCap_;

  char apiBase_[kApiBaseCap]{};
  char sdkToken_[kSdkTokenCap]{};

  Op op_{Op::None};
  uint64_t dueMs_{0};
  int attempt_{0};
  uint32_t backoffMs_{kInitialBackoffMs};
  int lastStatus_{0};
  int attemptsTotal_{0};
  FormatError formatError_{FormatError::None};
  RefreshMethod method_{RefreshMethod::None};

  VmList* vmOut_{nullptr};
  DeviceTokens* tokOut_{nullptr};

  char url_[kApiBaseCap + 64]{};
  char auth_[kTokenCap + 32]{};
  char body_[256]{};
  size_t bodyLen_{0};
  char refresh_[kTokenCap]{};   // kept for the second refresh leg
  char deviceId_[kDeviceIdCap]{};
};

}  // namespace giga::account
