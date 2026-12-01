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

#include "giga_vm_api.h"

#include <cstdio>
#include <cstring>

#include "cJSON.h"
#include "giga_account_json.h"

#ifndef GIGA_ACCOUNT_CUSTOM_SERVER_HOSTS
#define GIGA_ACCOUNT_CUSTOM_SERVER_HOSTS 0
#endif

namespace giga::account {
namespace {

constexpr char kFetchPath[] = "/fetch_vms";
constexpr char kMintPath[] = "/device_token/mint";
constexpr char kRefreshPath[] = "/device_token/refresh";
constexpr char kRefreshBearerPrefix[] = "Bearer hatch_refresh:";

constexpr JsonLimits kFetchLimits{kMaxResponseBytes, 12, 4096};
constexpr JsonLimits kTokenLimits{16u * 1024u, 8, 256};

[[nodiscard]] bool Listed(const char* value, const char* const* list, size_t n) noexcept {
  if (value == nullptr || value[0] == '\0') {
    return true;
  }
#if GIGA_ACCOUNT_CUSTOM_SERVER_HOSTS
  (void)list;
  (void)n;
  return true;
#else
  for (size_t i = 0; i < n; ++i) {
    if (std::strcmp(value, list[i]) == 0) {
      return true;
    }
  }
  return false;
#endif
}

// Printable ASCII without '"' or '\\' (and, for tokens, without space).
[[nodiscard]] bool SafeAscii(const char* s, size_t maxLen, bool allowSpace) noexcept {
  if (s == nullptr || s[0] == '\0') {
    return false;
  }
  size_t n = 0;
  for (; s[n] != '\0'; ++n) {
    if (n >= maxLen) {
      return false;
    }
    const unsigned char c = static_cast<unsigned char>(s[n]);
    if (c < 0x20 || c > 0x7E || c == '"' || c == '\\' || (c == ' ' && !allowSpace)) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] int64_t DaysFromCivil(int64_t y, int m, int d) noexcept {
  y -= m <= 2 ? 1 : 0;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const int64_t yoe = y - era * 400;
  const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468;
}

[[nodiscard]] int TwoDigits(const char* s) noexcept {
  return s[0] >= '0' && s[0] <= '9' && s[1] >= '0' && s[1] <= '9'
      ? (s[0] - '0') * 10 + (s[1] - '0')
      : -1;
}

}  // namespace

bool ApiBaseAllowed(const char* url) noexcept {
  static const char* const kAllowed[] = {kDefaultApiBase, kLegacyApiBase};
  return Listed(url, kAllowed, 2);
}

bool NoiseHostAllowed(const char* host) noexcept {
  static const char* const kAllowed[] = {kDefaultNoiseHost};
  return Listed(host, kAllowed, 1);
}

int64_t ParseHttpDate(const char* s) noexcept {
  static const char kDays[7][4] = {"Thu", "Fri", "Sat", "Sun", "Mon", "Tue", "Wed"};
  static const char kMonths[12][4] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  if (s == nullptr || std::strlen(s) != 29 || s[3] != ',' || s[4] != ' ' || s[7] != ' ' ||
      s[11] != ' ' || s[16] != ' ' || s[19] != ':' || s[22] != ':' || s[25] != ' ' ||
      std::strcmp(s + 26, "GMT") != 0) {
    return 0;
  }
  const int day = TwoDigits(s + 5), hh = TwoDigits(s + 17), mm = TwoDigits(s + 20),
            ss = TwoDigits(s + 23);
  const int yHi = TwoDigits(s + 12), yLo = TwoDigits(s + 14);
  int month = -1;
  for (int i = 0; i < 12; ++i) {
    if (std::memcmp(s + 8, kMonths[i], 3) == 0) {
      month = i + 1;
    }
  }
  if (day < 1 || hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60 || yHi < 0 ||
      yLo < 0 || month < 1) {
    return 0;
  }
  const int year = yHi * 100 + yLo;
  static const int kMdays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
  if (day > kMdays[month - 1] + (month == 2 && leap ? 1 : 0)) {
    return 0;
  }
  const int64_t d = DaysFromCivil(year, month, day);
  const int64_t wd = ((d % 7) + 7) % 7;
  if (std::memcmp(s, kDays[wd], 3) != 0) {
    return 0;
  }
  return d * 86400 + hh * 3600 + mm * 60 + (ss == 60 ? 59 : ss);
}

bool HttpStatusRetryable(int status) noexcept {
  return status <= 0 || status == 408 || status == 429 || (status >= 500 && status < 600);
}

bool ValidSdkToken(const char* token) noexcept {
  return SafeAscii(token, kSdkTokenCap - 1, false);
}
bool ValidDeviceId(const char* id) noexcept { return SafeAscii(id, kDeviceIdCap - 1, false); }
bool ValidToken(const char* token) noexcept { return SafeAscii(token, kTokenCap - 1, false); }

void Wipe(DeviceTokens& t) noexcept { SecureZero(&t, sizeof(t)); }

void Wipe(VmList& l) noexcept {
  SecureZero(&l, sizeof(l));
}

// ---- Parsers -----------------------------------------------------------------------

ApiResult ParseFetchVms(const uint8_t* body, size_t len, VmList& out,
                        FormatError* why) noexcept {
  Wipe(out);
  FormatError dummy;
  FormatError& e = why != nullptr ? *why : dummy;
  e = FormatError::None;
  JsonDoc doc;
  const JsonError je = doc.Parse(reinterpret_cast<const char*>(body), len, kFetchLimits);
  if (je != JsonError::None) {
    e = je == JsonError::NotAnObject ? FormatError::NotAnObject : FormatError::Json;
    return ApiResult::Failed;
  }
  const cJSON* root = doc.root();
  if (cJSON_IsString(cJSON_GetObjectItemCaseSensitive(root, "error_title")) ||
      cJSON_IsString(cJSON_GetObjectItemCaseSensitive(root, "backend_error_code"))) {
    e = FormatError::ErrorReported;
    return ApiResult::Failed;
  }
  const cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "vm_list");
  if (!cJSON_IsArray(list)) {
    e = FormatError::MissingVmList;
    return ApiResult::Failed;
  }
  const cJSON* entry = nullptr;
  cJSON_ArrayForEach(entry, list) {
    if (out.count >= kMaxVms) {
      out.truncated = true;
      break;
    }
    if (!cJSON_IsObject(entry)) {
      ++out.skipped;
      continue;
    }
    VmEntry& v = out.entries[out.count];
    const cJSON* url = cJSON_GetObjectItemCaseSensitive(entry, "vm_ws_url");
    if (!cJSON_IsString(url)) {
      url = cJSON_GetObjectItemCaseSensitive(entry, "vm_url");
    }
    const cJSON* id = cJSON_GetObjectItemCaseSensitive(entry, "vm_id");
    const bool idPresent = cJSON_IsString(id) && id->valuestring != nullptr &&
        id->valuestring[0] != '\0';
    // A clipped url, token or id could name another VM: skip, never truncate.
    const bool ok = CopyJsonString(url, v.url, sizeof(v.url)) &&
        CopyJsonString(cJSON_GetObjectItemCaseSensitive(entry, "vm_auth_token"),
                       v.auth_token, sizeof(v.auth_token)) &&
        (!idPresent || CopyJsonString(id, v.id, sizeof(v.id)));
    if (!ok) {
      SecureZero(&v, sizeof(v));
      ++out.skipped;
      continue;
    }
    const cJSON* name = cJSON_GetObjectItemCaseSensitive(entry, "vm_name");
    if (cJSON_IsString(name) && !CopyJsonString(name, v.name, sizeof(v.name), true)) {
      v.name[0] = '\0';  // display only: the url stands in for it
      v.name_truncated = true;
    }
    v.is_default = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(entry, "default"));
    ++out.count;
  }
  return ApiResult::Ok;
}

ApiResult ParseTokenPair(const uint8_t* body, size_t len, int64_t serverDateS,
                         DeviceTokens& out, FormatError* why) noexcept {
  Wipe(out);
  FormatError dummy;
  FormatError& e = why != nullptr ? *why : dummy;
  e = FormatError::None;
  JsonDoc doc;
  const JsonError je = doc.Parse(reinterpret_cast<const char*>(body), len, kTokenLimits);
  if (je != JsonError::None) {
    e = je == JsonError::NotAnObject ? FormatError::NotAnObject : FormatError::Json;
    return ApiResult::Failed;
  }
  const cJSON* root = doc.root();
  if (!CopyJsonString(cJSON_GetObjectItemCaseSensitive(root, "access_token"),
                      out.access_token, sizeof(out.access_token)) ||
      !CopyJsonString(cJSON_GetObjectItemCaseSensitive(root, "refresh_token"),
                      out.refresh_token, sizeof(out.refresh_token)) ||
      !ValidToken(out.access_token) || !ValidToken(out.refresh_token)) {
    Wipe(out);
    e = FormatError::MissingTokens;
    return ApiResult::Failed;
  }
  const cJSON* exp = cJSON_GetObjectItemCaseSensitive(root, "expires_in");
  if (cJSON_IsNumber(exp)) {
    const double v = exp->valuedouble;
    if (v >= 1 && v <= static_cast<double>(kMaxExpiresInS) &&
        v == static_cast<double>(static_cast<int64_t>(v))) {
      out.expires_in_s = static_cast<int64_t>(v);
    }
  }
  out.server_date_s = serverDateS >= kHttpDateAfter ? serverDateS : 0;
  return ApiResult::Ok;
}

const VmEntry* FindDefaultVm(const VmList& list) noexcept {
  for (size_t i = 0; i < list.count; ++i) {
    if (list.entries[i].is_default) {
      return &list.entries[i];
    }
  }
  return list.count > 0 ? &list.entries[0] : nullptr;
}

const VmEntry* FindVmByUrl(const VmList& list, const char* url) noexcept {
  if (url == nullptr || url[0] == '\0') {
    return nullptr;
  }
  for (size_t i = 0; i < list.count; ++i) {
    if (std::strcmp(list.entries[i].url, url) == 0) {
      return &list.entries[i];
    }
  }
  return nullptr;
}

bool VmConnectParams(const VmEntry& entry, char* idOut, size_t idCap,
                     const char** tokenOut) noexcept {
  if (idOut == nullptr || idCap == 0 || tokenOut == nullptr || entry.url[0] == '\0' ||
      entry.auth_token[0] == '\0') {
    return false;
  }
  if (entry.id[0] != '\0') {
    const size_t n = std::strlen(entry.id);
    if (n + 1 > idCap) {
      return false;
    }
    std::memcpy(idOut, entry.id, n + 1);
  } else {
    const char* p = std::strstr(entry.url, "://");
    if (p == nullptr) {
      return false;
    }
    p += 3;
    const char* dot = std::strchr(p, '.');
    if (dot == nullptr) {
      return false;
    }
    const size_t n = static_cast<size_t>(dot - p);
    if (n == 0 || n + 1 > idCap ||
        std::strspn(p, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != n) {
      return false;
    }
    std::memcpy(idOut, p, n);
    idOut[n] = '\0';
  }
  *tokenOut = entry.auth_token;
  return true;
}

// ---- VmApi ---------------------------------------------------------------------------

VmApi::VmApi(HttpJsonClient& http, uint8_t* responseBuffer, size_t responseCap) noexcept
    : http_(http), resp_(responseBuffer), respCap_(responseBuffer != nullptr ? responseCap : 0) {
  std::memcpy(apiBase_, kDefaultApiBase, sizeof(kDefaultApiBase));
}

VmApi::~VmApi() noexcept {
  WipeScratch();
  SecureZero(sdkToken_, sizeof(sdkToken_));
}

ApiResult VmApi::SetApiBase(const char* url) noexcept {
  std::memcpy(apiBase_, kDefaultApiBase, sizeof(kDefaultApiBase));
  if (url == nullptr || url[0] == '\0') {
    return ApiResult::Ok;
  }
  if (!ApiBaseAllowed(url) || std::strlen(url) >= sizeof(apiBase_) ||
      std::strncmp(url, "https://", 8) != 0) {
    return ApiResult::InvalidArgument;
  }
  std::memcpy(apiBase_, url, std::strlen(url) + 1);
  return ApiResult::Ok;
}

ApiResult VmApi::SetSdkToken(const char* token) noexcept {
  SecureZero(sdkToken_, sizeof(sdkToken_));
  if (token == nullptr || token[0] == '\0') {
    return ApiResult::Ok;
  }
  if (!ValidSdkToken(token)) {
    return ApiResult::InvalidArgument;
  }
  std::memcpy(sdkToken_, token, std::strlen(token) + 1);
  return ApiResult::Ok;
}

bool VmApi::BuildBearer(const char* prefix, const char* token) noexcept {
  const int n = std::snprintf(auth_, sizeof(auth_), "%s%s", prefix, token);
  return n > 0 && static_cast<size_t>(n) < sizeof(auth_);
}

bool VmApi::BuildDeviceBody(const char* deviceId) noexcept {
  // Both values are validated printable ASCII without '"' or '\\': this is
  // byte for byte what cJSON_PrintUnformatted makes of the same object.
  const int n = sdkToken_[0] != '\0'
      ? std::snprintf(body_, sizeof(body_), "{\"device_id\":\"%s\",\"sdk_token\":\"%s\"}",
                      deviceId, sdkToken_)
      : std::snprintf(body_, sizeof(body_), "{\"device_id\":\"%s\"}", deviceId);
  if (n <= 0 || static_cast<size_t>(n) >= sizeof(body_)) {
    return false;
  }
  bodyLen_ = static_cast<size_t>(n);
  return true;
}

bool VmApi::BuildUrl(const char* path) noexcept {
  const int n = std::snprintf(url_, sizeof(url_), "%s%s", apiBase_, path);
  return n > 0 && static_cast<size_t>(n) < sizeof(url_);
}

void VmApi::WipeScratch() noexcept {
  SecureZero(auth_, sizeof(auth_));
  SecureZero(body_, sizeof(body_));
  SecureZero(refresh_, sizeof(refresh_));
  SecureZero(deviceId_, sizeof(deviceId_));
  SecureZero(url_, sizeof(url_));
  SecureZero(resp_, respCap_);
  bodyLen_ = 0;
}

ApiResult VmApi::BeginRequest(Op op, uint64_t nowMs) noexcept {
  op_ = op;
  attempt_ = 0;
  backoffMs_ = kInitialBackoffMs;
  dueMs_ = nowMs;
  return ApiResult::InProgress;
}

ApiResult VmApi::Finish(ApiResult r) noexcept {
  op_ = Op::None;
  WipeScratch();
  vmOut_ = nullptr;
  tokOut_ = nullptr;
  return r;
}

void VmApi::Cancel() noexcept {
  if (op_ != Op::None) {
    if (vmOut_ != nullptr) Wipe(*vmOut_);
    if (tokOut_ != nullptr) Wipe(*tokOut_);
  }
  (void)Finish(ApiResult::Failed);
}

ApiResult VmApi::StartFetchVms(const char* accessToken, VmList* out, uint64_t nowMs) noexcept {
  if (op_ != Op::None) return ApiResult::Busy;
  if (out == nullptr || !ValidToken(accessToken) || respCap_ == 0) return ApiResult::InvalidArgument;
  method_ = RefreshMethod::None;
  formatError_ = FormatError::None;
  lastStatus_ = 0;
  attemptsTotal_ = 0;
  if (!BuildBearer("Bearer ", accessToken) || !BuildUrl(kFetchPath)) {
    WipeScratch();
    return ApiResult::InvalidArgument;
  }
  bodyLen_ = 0;
  vmOut_ = out;
  Wipe(*out);
  return BeginRequest(Op::FetchVms, nowMs);
}

ApiResult VmApi::StartMint(const char* sourceToken, const char* deviceId, DeviceTokens* out,
                           uint64_t nowMs) noexcept {
  if (op_ != Op::None) return ApiResult::Busy;
  if (out == nullptr || !ValidToken(sourceToken) || !ValidDeviceId(deviceId) || respCap_ == 0) {
    return ApiResult::InvalidArgument;
  }
  method_ = RefreshMethod::None;
  formatError_ = FormatError::None;
  lastStatus_ = 0;
  attemptsTotal_ = 0;
  if (!BuildBearer("Bearer ", sourceToken) || !BuildDeviceBody(deviceId) || !BuildUrl(kMintPath)) {
    WipeScratch();
    return ApiResult::InvalidArgument;
  }
  tokOut_ = out;
  Wipe(*out);
  return BeginRequest(Op::Mint, nowMs);
}

ApiResult VmApi::StartRefresh(const char* accessToken, const char* refreshToken,
                              const char* deviceId, DeviceTokens* out, uint64_t nowMs) noexcept {
  if (op_ != Op::None) return ApiResult::Busy;
  const bool haveAccess = accessToken != nullptr && accessToken[0] != '\0';
  const bool haveRefresh = refreshToken != nullptr && refreshToken[0] != '\0';
  if (out == nullptr || !ValidDeviceId(deviceId) || (!haveAccess && !haveRefresh) ||
      (haveAccess && !ValidToken(accessToken)) || (haveRefresh && !ValidToken(refreshToken)) ||
      respCap_ == 0) {
    return ApiResult::InvalidArgument;
  }
  method_ = RefreshMethod::None;
  formatError_ = FormatError::None;
  lastStatus_ = 0;
  attemptsTotal_ = 0;
  if (!BuildDeviceBody(deviceId) || !BuildUrl(kRefreshPath)) {
    WipeScratch();
    return ApiResult::InvalidArgument;
  }
  if (haveRefresh) {
    std::memcpy(refresh_, refreshToken, std::strlen(refreshToken) + 1);
  }
  std::memcpy(deviceId_, deviceId, std::strlen(deviceId) + 1);
  tokOut_ = out;
  Wipe(*out);
  if (haveAccess) {
    if (!BuildBearer("Bearer ", accessToken)) {
      return Finish(ApiResult::InvalidArgument);
    }
    return BeginRequest(Op::RefreshAccessLeg, nowMs);
  }
  // The caller says the access token was just refused: straight to the
  // refresh token (re-presenting a refused access token can mint a pair that
  // is dead on arrival).
  const char* colon = std::strrchr(refresh_, ':');
  const char* raw = colon != nullptr ? colon + 1 : refresh_;
  if (raw[0] == '\0' || !BuildBearer(kRefreshBearerPrefix, raw)) {
    return Finish(ApiResult::Failed);
  }
  return BeginRequest(Op::RefreshTokenLeg, nowMs);
}

ApiResult VmApi::Poll(uint64_t nowMs) noexcept {
  if (op_ == Op::None) {
    return ApiResult::InvalidArgument;
  }
  if (nowMs < dueMs_) {
    return ApiResult::InProgress;
  }
  return Attempt(nowMs);
}

ApiResult VmApi::Attempt(uint64_t nowMs) noexcept {
  ++attempt_;
  ++attemptsTotal_;
  HttpHeader headers[3];
  size_t n = 0;
  headers[n++] = HttpHeader{"Authorization", auth_};
  headers[n++] = HttpHeader{"X-API-Version", "1.0.0"};
  if (bodyLen_ != 0) {
    headers[n++] = HttpHeader{"Content-Type", "application/json"};
  }
  HttpRequest req;
  req.method = op_ == Op::FetchVms ? HttpMethod::Get : HttpMethod::Post;
  req.url = url_;
  req.headers = headers;
  req.header_count = n;
  req.body = bodyLen_ != 0 ? reinterpret_cast<const uint8_t*>(body_) : nullptr;
  req.body_len = bodyLen_;
  const size_t cap = respCap_ < kMaxResponseBytes ? respCap_ : kMaxResponseBytes;
  HttpResponse resp;
  http_.Perform(req, resp_, cap, resp);
  const int status = resp.status;
  lastStatus_ = status;

  if (status == 401 || status == 403) {
    switch (op_) {
      case Op::FetchVms:
        return Finish(ApiResult::Auth);
      case Op::RefreshAccessLeg:
        if (status == 401 && refresh_[0] != '\0') {
          const char* colon = std::strrchr(refresh_, ':');
          const char* raw = colon != nullptr ? colon + 1 : refresh_;
          if (raw[0] == '\0' || !BuildBearer(kRefreshBearerPrefix, raw)) {
            return Finish(ApiResult::Failed);
          }
          SecureZero(resp_, cap);
          return BeginRequest(Op::RefreshTokenLeg, nowMs);
        }
        return Finish(status == 401 ? ApiResult::Revoked : ApiResult::Auth);
      default:  // Mint, RefreshTokenLeg: a 401 is final, a 403 is not proof of it
        return Finish(status == 401 ? ApiResult::Revoked : ApiResult::Auth);
    }
  }

  if (status >= 200 && status < 300) {
    if (resp.truncated || resp.body_len > cap) {
      formatError_ = FormatError::TruncatedBody;
      return Finish(ApiResult::Failed);
    }
    if (op_ == Op::FetchVms) {
      return Finish(ParseFetchVms(resp_, resp.body_len, *vmOut_, &formatError_));
    }
    resp.date[sizeof(resp.date) - 1] = '\0';
    const int64_t date = ParseHttpDate(resp.date);
    const ApiResult r = ParseTokenPair(resp_, resp.body_len, date, *tokOut_, &formatError_);
    if (r == ApiResult::Ok) {
      method_ = op_ == Op::RefreshAccessLeg ? RefreshMethod::AccessToken
          : op_ == Op::RefreshTokenLeg      ? RefreshMethod::RefreshToken
                                            : RefreshMethod::None;
    }
    return Finish(r);
  }

  if (status >= 300 && status < 400) {
    formatError_ = FormatError::Redirect;  // the adapter must not follow it
    return Finish(ApiResult::Failed);
  }
  if (!HttpStatusRetryable(status) || attempt_ >= kMaxAttempts) {
    return Finish(ApiResult::Failed);
  }
  SecureZero(resp_, cap);
  dueMs_ = nowMs + backoffMs_;
  backoffMs_ *= 2;
  return ApiResult::InProgress;
}

}  // namespace giga::account
