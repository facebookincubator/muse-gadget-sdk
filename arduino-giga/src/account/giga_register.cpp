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

#include "giga_register.h"

#include <cstdio>
#include <cstring>

#include "cJSON.h"
#include "giga_account_json.h"

namespace giga::account {
namespace {

constexpr size_t kMaxDescription = 1536;
constexpr size_t kMaxParamDescription = 512;
constexpr uint32_t kMaxTimeoutMs = 600000;
constexpr JsonLimits kReplyLimits{32u * 1024u, 16, 2048};
constexpr JsonLimits kPayloadLimits{16u * 1024u, 16, 2048};

// Capabilities this target does not implement: never advertised.
constexpr const char* kForbiddenPrefixes[] = {
    "voice.",  "audio.",     "mic.", "speaker.", "call.", "camera.",
    "wakeword.", "ota.", "firmware.", "tunnel.", "net."};
constexpr const char* kForbiddenNames[] = {"device.discover"};

[[nodiscard]] bool Printable(const char* s, size_t minLen, size_t maxLen, bool allowSpace,
                             bool allowQuote) noexcept {
  if (s == nullptr) {
    return false;
  }
  size_t n = 0;
  for (; s[n] != '\0'; ++n) {
    if (n >= maxLen) {
      return false;
    }
    const unsigned char c = static_cast<unsigned char>(s[n]);
    if (c < 0x20 || c > 0x7E || (c == ' ' && !allowSpace) ||
        (!allowQuote && (c == '"' || c == '\\'))) {
      return false;
    }
  }
  return n >= minLen;
}

[[nodiscard]] bool LowerDashId(const char* s, size_t maxLen) noexcept {
  if (s == nullptr || s[0] == '\0') {
    return false;
  }
  size_t n = 0;
  for (; s[n] != '\0'; ++n) {
    const char c = s[n];
    if (n >= maxLen || !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
      return false;
    }
  }
  return true;
}

// UTF-8 text without control characters (bytes >= 0x80 allowed).
[[nodiscard]] bool Text(const char* s, size_t minLen, size_t maxLen) noexcept {
  if (s == nullptr) {
    return false;
  }
  size_t n = 0;
  for (; s[n] != '\0'; ++n) {
    if (n >= maxLen) {
      return false;
    }
    const unsigned char c = static_cast<unsigned char>(s[n]);
    if (c < 0x20 || c == 0x7F) {
      return false;
    }
  }
  return n >= minLen;
}

[[nodiscard]] bool ParamName(const char* s) noexcept {
  if (s == nullptr || s[0] == '\0') {
    return false;
  }
  size_t n = 0;
  for (; s[n] != '\0'; ++n) {
    const char c = s[n];
    if (n >= 32 || !((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
      return false;
    }
  }
  return true;
}

// segment(.segment)+, each [a-z0-9_]+, at most 64 bytes.
[[nodiscard]] bool CommandName(const char* s) noexcept {
  if (s == nullptr) {
    return false;
  }
  size_t n = 0;
  size_t segment = 0;
  size_t dots = 0;
  for (; s[n] != '\0'; ++n) {
    const char c = s[n];
    if (n >= 64) {
      return false;
    }
    if (c == '.') {
      if (segment == 0) {
        return false;
      }
      ++dots;
      segment = 0;
    } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') {
      ++segment;
    } else {
      return false;
    }
  }
  return dots >= 1 && segment > 0;
}

[[nodiscard]] bool Forbidden(const char* name) noexcept {
  for (const char* p : kForbiddenPrefixes) {
    if (std::strncmp(name, p, std::strlen(p)) == 0) {
      return true;
    }
  }
  for (const char* f : kForbiddenNames) {
    if (std::strcmp(name, f) == 0) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] const char* TypeName(ParamType t) noexcept {
  switch (t) {
    case ParamType::String: return "string";
    case ParamType::Integer: return "integer";
    case ParamType::Number: return "number";
    case ParamType::Boolean: return "boolean";
    case ParamType::Object: return "object";
    case ParamType::Array: return "array";
  }
  return nullptr;
}

[[nodiscard]] bool ValidParams(const RegisterParam* p, size_t n) noexcept {
  if (n > kMaxCommandParams || (n != 0 && p == nullptr)) {
    return false;
  }
  for (size_t i = 0; i < n; ++i) {
    if (!ParamName(p[i].name) || TypeName(p[i].type) == nullptr ||
        (p[i].description != nullptr && !Text(p[i].description, 1, kMaxParamDescription))) {
      return false;
    }
    for (size_t j = 0; j < i; ++j) {
      if (std::strcmp(p[i].name, p[j].name) == 0) {
        return false;
      }
    }
  }
  return true;
}

[[nodiscard]] cJSON* ParamsObject(const RegisterParam* p, size_t n) noexcept {
  cJSON* obj = cJSON_CreateObject();
  if (obj == nullptr) {
    return nullptr;
  }
  for (size_t i = 0; i < n; ++i) {
    cJSON* param = cJSON_CreateObject();
    if (param == nullptr || !cJSON_AddItemToObject(obj, p[i].name, param)) {
      cJSON_Delete(param);
      cJSON_Delete(obj);
      return nullptr;
    }
    if (cJSON_AddStringToObject(param, "type", TypeName(p[i].type)) == nullptr ||
        (p[i].description != nullptr &&
         cJSON_AddStringToObject(param, "description", p[i].description) == nullptr)) {
      cJSON_Delete(obj);
      return nullptr;
    }
  }
  return obj;
}

// Prints `root` into out; false if it does not fit cap (cJSON needs 5 bytes
// of slack) or the limit.
[[nodiscard]] bool PrintInto(cJSON* root, char* out, size_t cap, size_t limit,
                             size_t* len) noexcept {
  if (cap < 6 || cap > static_cast<size_t>(INT32_MAX)) {
    return false;
  }
  if (!cJSON_PrintPreallocated(root, out, static_cast<int>(cap), 0)) {
    SecureZero(out, cap);
    return false;
  }
  const size_t n = std::strlen(out);
  if (n > limit) {
    SecureZero(out, cap);
    return false;
  }
  if (len != nullptr) {
    *len = n;
  }
  return true;
}

}  // namespace

const RegisterCommand kDeviceHealthCommand = {
    "device.health",
    "Report Link health: battery level (percent), voltage, whether it is charging or on USB "
    "power (each null if not measurable), and connectivity_events, recent Wi-Fi and session "
    "outages with causes",
    nullptr, 0, nullptr, 0, 0};

const RegisterCommand kDeviceGuideCommand = {
    "device.guide",
    "This device's usage guide (Markdown): what it is, its controls and limits.",
    nullptr, 0, nullptr, 0, 0};

bool FormatUuid(const uint8_t r[16], char* out, size_t cap) noexcept {
  if (r == nullptr || out == nullptr || cap < kUuidCap) {
    return false;
  }
  auto u32 = [&](int i) -> unsigned long {
    return static_cast<unsigned long>(r[i]) | static_cast<unsigned long>(r[i + 1]) << 8 |
        static_cast<unsigned long>(r[i + 2]) << 16 | static_cast<unsigned long>(r[i + 3]) << 24;
  };
  const unsigned long a = u32(0), b = u32(4), c = u32(8), d = u32(12);
  const int n = std::snprintf(out, cap, "%08lx-%04lx-%04lx-%04lx-%04lx%08lx", a, b & 0xffffUL,
                              ((b >> 16) & 0x0fffUL) | 0x4000UL, (c & 0x3fffUL) | 0x8000UL,
                              (c >> 16) & 0xffffUL, d);
  return n == 36;
}

RegisterError BuildRegisterJson(const RegisterInfo& info, char* out, size_t cap, size_t* len,
                                char* idOut) noexcept {
  if (out == nullptr || cap == 0 || idOut == nullptr) {
    return RegisterError::TooLarge;
  }
  out[0] = '\0';
  idOut[0] = '\0';
  if (!Printable(info.node_id, 1, 63, false, false) ||
      !Printable(info.display_name, 1, 64, true, false) ||
      !Printable(info.version, 1, 32, false, false) || !LowerDashId(info.platform, 32) ||
      !LowerDashId(info.model_id, 64) || !Printable(info.model_name, 1, 128, true, false)) {
    return RegisterError::InvalidIdentity;
  }
  if (info.command_count > kMaxRegisterCommands ||
      (info.command_count != 0 && info.commands == nullptr)) {
    return RegisterError::InvalidCommand;
  }
  bool guide = false;
  for (size_t i = 0; i < info.command_count; ++i) {
    const RegisterCommand& c = info.commands[i];
    if (!CommandName(c.name) || !Text(c.description, 1, kMaxDescription) ||
        !ValidParams(c.required, c.required_count) || !ValidParams(c.optional, c.optional_count) ||
        c.timeout_ms > kMaxTimeoutMs) {
      return RegisterError::InvalidCommand;
    }
    if (Forbidden(c.name)) {
      return RegisterError::ForbiddenCommand;
    }
    for (size_t j = 0; j < i; ++j) {
      if (std::strcmp(c.name, info.commands[j].name) == 0) {
        return RegisterError::DuplicateCommand;
      }
    }
    for (size_t r = 0; r < c.required_count; ++r) {  // one name, one meaning
      for (size_t o = 0; o < c.optional_count; ++o) {
        if (std::strcmp(c.required[r].name, c.optional[o].name) == 0) {
          return RegisterError::InvalidCommand;
        }
      }
    }
    guide = guide || std::strcmp(c.name, "device.guide") == 0;
  }
  if (!guide) {
    return RegisterError::MissingGuide;
  }
  char id[kUuidCap];
  if (!FormatUuid(info.random16, id, sizeof(id))) {
    return RegisterError::NoRandom;
  }

  // Key order as noise_control.cpp: type, id, method, then params.
  cJSON* root = cJSON_CreateObject();
  bool ok = root != nullptr && cJSON_AddStringToObject(root, "type", "req") != nullptr &&
      cJSON_AddStringToObject(root, "id", id) != nullptr &&
      cJSON_AddStringToObject(root, "method", "link.register") != nullptr;
  cJSON* params = ok ? cJSON_AddObjectToObject(root, "params") : nullptr;
  ok = ok && params != nullptr;
  ok = ok && cJSON_AddStringToObject(params, "node_id", info.node_id) != nullptr &&
      cJSON_AddStringToObject(params, "display_name", info.display_name) != nullptr &&
      cJSON_AddStringToObject(params, "platform", info.platform) != nullptr &&
      cJSON_AddStringToObject(params, "version", info.version) != nullptr &&
      cJSON_AddStringToObject(params, "device_family", kDeviceFamily) != nullptr &&
      cJSON_AddStringToObject(params, "model_id", info.model_id) != nullptr &&
      cJSON_AddBoolToObject(params, "is_wakeup_supported", 0) != nullptr;
  if (ok) {
    cJSON* metadata = cJSON_AddObjectToObject(params, "metadata");
    ok = metadata != nullptr &&
        cJSON_AddStringToObject(metadata, "model_name", info.model_name) != nullptr;
    // An SSID may hold any byte; one with a control byte is left out, as on
    // the ESP32, rather than failing registration.
    if (ok && info.network_ssid != nullptr && info.network_ssid[0] != '\0' &&
        std::strlen(info.network_ssid) <= 32) {
      bool clean = true;
      for (const unsigned char* p = reinterpret_cast<const unsigned char*>(info.network_ssid);
           *p != 0; ++p) {
        clean = clean && *p >= 0x20;
      }
      if (clean) {
        ok = cJSON_AddStringToObject(metadata, "network_ssid", info.network_ssid) != nullptr;
      }
    }
  }
  cJSON* commands = ok ? cJSON_AddObjectToObject(params, "commands_v2") : nullptr;
  ok = ok && commands != nullptr;
  for (size_t i = 0; ok && i < info.command_count; ++i) {
    const RegisterCommand& c = info.commands[i];
    cJSON* cmd = cJSON_CreateObject();
    if (cmd == nullptr || !cJSON_AddItemToObject(commands, c.name, cmd)) {
      cJSON_Delete(cmd);
      ok = false;
      break;
    }
    cJSON* req = ParamsObject(c.required, c.required_count);
    cJSON* opt = req != nullptr ? ParamsObject(c.optional, c.optional_count) : nullptr;
    ok = cJSON_AddStringToObject(cmd, "description", c.description) != nullptr && req != nullptr &&
        opt != nullptr;
    if (ok && !cJSON_AddItemToObject(cmd, "required", req)) {
      ok = false;
    } else if (ok) {
      req = nullptr;
    }
    if (ok && !cJSON_AddItemToObject(cmd, "optional", opt)) {
      ok = false;
    } else if (ok) {
      opt = nullptr;
    }
    cJSON_Delete(req);
    cJSON_Delete(opt);
    if (ok && c.timeout_ms != 0) {
      ok = cJSON_AddNumberToObject(cmd, "timeout_ms", static_cast<double>(c.timeout_ms)) != nullptr;
    }
  }
  if (!ok) {
    cJSON_Delete(root);
    return RegisterError::NoMemory;
  }
  const bool printed = PrintInto(root, out, cap, kRegisterMaxBytes, len);
  cJSON_Delete(root);
  if (!printed) {
    return RegisterError::TooLarge;
  }
  std::memcpy(idOut, id, sizeof(id));
  return RegisterError::None;
}

RegisterReply ParseRegisterReply(const char* json, size_t len, const char* registerId) noexcept {
  if (registerId == nullptr || registerId[0] == '\0') {
    return RegisterReply::NotTheReply;
  }
  JsonDoc doc;
  if (doc.Parse(json, len, kReplyLimits) != JsonError::None) {
    return RegisterReply::NotTheReply;
  }
  const cJSON* root = doc.root();
  const cJSON* id = cJSON_GetObjectItemCaseSensitive(root, "id");
  if (!cJSON_IsString(id) || id->valuestring == nullptr ||
      std::strcmp(id->valuestring, registerId) != 0) {
    return RegisterReply::NotTheReply;
  }
  const cJSON* failure = cJSON_GetObjectItemCaseSensitive(root, "error");
  if (failure != nullptr && !cJSON_IsNull(failure) && !cJSON_IsFalse(failure)) {
    return RegisterReply::Rejected;
  }
  const cJSON* type = cJSON_GetObjectItemCaseSensitive(root, "type");
  const cJSON* result = cJSON_GetObjectItemCaseSensitive(root, "result");
  const cJSON* status = cJSON_GetObjectItemCaseSensitive(result, "status");
  const bool registered = cJSON_IsString(type) && std::strcmp(type->valuestring, "res") == 0 &&
      cJSON_IsString(status) && std::strcmp(status->valuestring, "registered") == 0 &&
      failure == nullptr;
  return registered ? RegisterReply::Registered : RegisterReply::AcceptedNotRegistered;
}

ResultError BuildResultJson(const char* requestId, bool okPresent, bool ok,
                            const char* payloadJson, size_t payloadLen, const char* errorMessage,
                            char* out, size_t cap, size_t* len) noexcept {
  if (out == nullptr || cap == 0) {
    return ResultError::TooLarge;
  }
  out[0] = '\0';
  if (!Printable(requestId, 1, 128, false, false) ||
      (errorMessage != nullptr && !Text(errorMessage, 1, 1024))) {
    return ResultError::InvalidArgument;
  }
  cJSON* payload = nullptr;
  if (payloadJson != nullptr) {
    if (CheckJsonShape(payloadJson, payloadLen, kPayloadLimits) != JsonError::None) {
      return ResultError::InvalidPayload;
    }
    const char* end = nullptr;
    JsonAllocationFailedSinceReset(true);
    payload = cJSON_ParseWithLengthOpts(payloadJson, payloadLen, &end, 0);
    if (payload == nullptr) {
      return JsonAllocationFailedSinceReset(true) ? ResultError::NoMemory
                                                  : ResultError::InvalidPayload;
    }
    while (end != nullptr && end < payloadJson + payloadLen &&
           (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r')) {
      ++end;
    }
    if (end != payloadJson + payloadLen) {
      cJSON_Delete(payload);
      return ResultError::InvalidPayload;
    }
  }
  cJSON* root = cJSON_CreateObject();
  bool good = root != nullptr && cJSON_AddStringToObject(root, "method", "link.result") != nullptr &&
      cJSON_AddStringToObject(root, "id", requestId) != nullptr &&
      (!okPresent || cJSON_AddBoolToObject(root, "ok", ok ? 1 : 0) != nullptr);
  if (good && payload != nullptr) {
    good = cJSON_AddItemToObject(root, "payload", payload) != 0;
    if (good) {
      payload = nullptr;
    }
  }
  good = good && (errorMessage == nullptr ||
                  cJSON_AddStringToObject(root, "error", errorMessage) != nullptr);
  cJSON_Delete(payload);
  if (!good) {
    cJSON_Delete(root);
    return ResultError::NoMemory;
  }
  const bool printed = PrintInto(root, out, cap, cap - 1, len);
  cJSON_Delete(root);
  return printed ? ResultError::None : ResultError::TooLarge;
}

}  // namespace giga::account
