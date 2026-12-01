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

#include "giga_account_json.h"

#include <cstring>

#include "cJSON.h"

namespace giga::account {
namespace {

JsonAllocator g_allocator;
bool g_allocFailed = false;  // an allocation failed since the last reset

void* HookMalloc(size_t n) {
  void* p = g_allocator.alloc != nullptr ? g_allocator.alloc(g_allocator.ctx, n) : nullptr;
  if (p == nullptr) {
    g_allocFailed = true;
  }
  return p;
}
void HookFree(void* p) {
  if (p != nullptr && g_allocator.free != nullptr) {
    g_allocator.free(g_allocator.ctx, p);
  }
}

[[nodiscard]] bool IsJsonSpace(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

}  // namespace

bool JsonAllocationFailedSinceReset(bool reset) noexcept {
  const bool failed = g_allocFailed;
  if (reset) {
    g_allocFailed = false;
  }
  return failed;
}

bool InstallJsonAllocator(const JsonAllocator& allocator) noexcept {
  if (allocator.alloc == nullptr || allocator.free == nullptr) {
    return false;
  }
  g_allocator = allocator;
  cJSON_Hooks hooks;
  hooks.malloc_fn = &HookMalloc;
  hooks.free_fn = &HookFree;
  cJSON_InitHooks(&hooks);
  return true;
}

void SecureZero(void* p, size_t len) noexcept {
  if (p == nullptr) {
    return;
  }
  volatile uint8_t* b = static_cast<volatile uint8_t*>(p);
  for (size_t i = 0; i < len; ++i) {
    b[i] = 0;
  }
}

JsonError CheckJsonShape(const char* json, size_t len,
                         const JsonLimits& limits) noexcept {
  if (json == nullptr || len == 0) {
    return JsonError::Empty;
  }
  if (len > limits.max_bytes) {
    return JsonError::TooLarge;
  }
  unsigned depth = 0;
  unsigned nodes = 0;
  bool quoted = false;
  bool escape = false;
  for (size_t i = 0; i < len; ++i) {
    const char c = json[i];
    if (c == '\0') {
      return JsonError::EmbeddedNul;
    }
    if (quoted) {
      if (escape) {
        escape = false;
        continue;
      }
      if (c == '\\') {
        if (i + 5 < len && std::memcmp(json + i, "\\u0000", 6) == 0) {
          return JsonError::EmbeddedNul;
        }
        escape = true;
      } else if (c == '"') {
        quoted = false;
      }
      continue;
    }
    if (c == '"') {
      quoted = true;
      if (++nodes > limits.max_nodes) {
        return JsonError::TooManyNodes;
      }
    } else if (c == '{' || c == '[') {
      if (++depth > limits.max_depth) {
        return JsonError::TooDeep;
      }
      if (++nodes > limits.max_nodes) {
        return JsonError::TooManyNodes;
      }
    } else if (c == '}' || c == ']') {
      if (depth == 0) {
        return JsonError::Unbalanced;
      }
      --depth;
    } else if (c == ',' || c == ':') {
      if (++nodes > limits.max_nodes) {
        return JsonError::TooManyNodes;
      }
    }
  }
  if (quoted || depth != 0) {
    return JsonError::Unbalanced;
  }
  return JsonError::None;
}

JsonError ParseJsonObject(const char* json, size_t len,
                          const JsonLimits& limits, cJSON** out) noexcept {
  if (out == nullptr) {
    return JsonError::Empty;
  }
  *out = nullptr;
  const JsonError shape = CheckJsonShape(json, len, limits);
  if (shape != JsonError::None) {
    return shape;
  }
  const char* end = nullptr;
  g_allocFailed = false;
  cJSON* root = cJSON_ParseWithLengthOpts(json, len, &end, 0);
  if (root == nullptr) {
    // cJSON reports allocation failure and syntax errors alike: tell them
    // apart by the hook (with the default allocator, both read as Syntax).
    return g_allocFailed ? JsonError::NoMemory : JsonError::Syntax;
  }
  while (end != nullptr && end < json + len && IsJsonSpace(*end)) {
    ++end;
  }
  if (end != json + len) {
    cJSON_Delete(root);
    return JsonError::TrailingBytes;
  }
  if (!cJSON_IsObject(root)) {
    cJSON_Delete(root);
    return JsonError::NotAnObject;
  }
  *out = root;
  return JsonError::None;
}

JsonDoc::~JsonDoc() noexcept { cJSON_Delete(root_); }

JsonError JsonDoc::Parse(const char* json, size_t len,
                         const JsonLimits& limits) noexcept {
  cJSON_Delete(root_);
  root_ = nullptr;
  return ParseJsonObject(json, len, limits, &root_);
}

bool CopyJsonString(const cJSON* item, char* out, size_t cap,
                    bool allowEmpty) noexcept {
  if (out == nullptr || cap == 0) {
    return false;
  }
  out[0] = '\0';
  if (!cJSON_IsString(item) || item->valuestring == nullptr) {
    return false;
  }
  const char* s = item->valuestring;
  const size_t n = std::strlen(s);
  if ((n == 0 && !allowEmpty) || n >= cap) {
    return false;
  }
  for (size_t i = 0; i < n; ++i) {
    if (static_cast<unsigned char>(s[i]) < 0x20 || s[i] == 0x7F) {
      return false;
    }
  }
  std::memcpy(out, s, n + 1);
  return true;
}

}  // namespace giga::account
