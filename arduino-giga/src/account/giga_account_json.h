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

// Bounded JSON handling for the GIGA account module, on cJSON 1.7.19
// (third_party/cjson).
//
// cJSON's allocator hooks are process-global: InstallJsonAllocator() sets
// them once at boot to the parent's allocator (SDRAM heap). Every parse here
// first passes a shape check that bounds input size, nesting and node count,
// so the cJSON tree a response can build is bounded before cJSON allocates;
// every parse is strict (whole input, no trailing bytes, no NUL bytes or
// \u0000 escapes). No cJSON object escapes this module: results are copied
// into caller-owned fixed buffers and the tree is freed before returning.

#pragma once

#include <cstddef>
#include <cstdint>

struct cJSON;

namespace giga::account {

struct JsonAllocator {
  void* ctx{nullptr};
  void* (*alloc)(void* ctx, size_t size){nullptr};
  void (*free)(void* ctx, void* ptr){nullptr};
};

// Routes every cJSON allocation through `allocator` (cJSON_InitHooks). Call
// once before any other cJSON use; false (and nothing changed) if either
// function is missing. Not thread-safe, like cJSON_InitHooks itself.
bool InstallJsonAllocator(const JsonAllocator& allocator) noexcept;

// True if a cJSON allocation through the installed hooks failed since the
// last reset (reset=true clears it). Lets builders report NoMemory exactly.
bool JsonAllocationFailedSinceReset(bool reset) noexcept;

struct JsonLimits {
  size_t max_bytes{32u * 1024u};
  unsigned max_depth{12};
  unsigned max_nodes{512};  // values, keys and separators counted together
};

enum class JsonError : uint8_t {
  None,
  Empty,
  TooLarge,
  EmbeddedNul,     // a NUL byte or a \u0000 escape
  TooDeep,
  TooManyNodes,
  Unbalanced,
  Syntax,          // cJSON refused it
  TrailingBytes,   // non-whitespace after the value
  NoMemory,
  NotAnObject,
};

// Shape check without parsing: size, NUL, nesting, node count, balance.
JsonError CheckJsonShape(const char* json, size_t len,
                         const JsonLimits& limits) noexcept;

// Strict, bounded parse of exactly `len` bytes into an object. On success
// *out owns the tree: free it with cJSON_Delete (JsonDoc does).
JsonError ParseJsonObject(const char* json, size_t len,
                          const JsonLimits& limits, cJSON** out) noexcept;

// Owns one parsed tree.
class JsonDoc {
 public:
  JsonDoc() noexcept = default;
  ~JsonDoc() noexcept;
  JsonDoc(const JsonDoc&) = delete;
  JsonDoc& operator=(const JsonDoc&) = delete;
  JsonError Parse(const char* json, size_t len, const JsonLimits& limits) noexcept;
  [[nodiscard]] const cJSON* root() const noexcept { return root_; }

 private:
  cJSON* root_{nullptr};
};

// Copies a JSON string member into `out` (NUL-terminated). False when the
// item is missing, not a string, empty (unless allowEmpty), longer than
// cap - 1, or holds a control character.
bool CopyJsonString(const cJSON* item, char* out, size_t cap,
                    bool allowEmpty = false) noexcept;

// Zeroes `len` bytes in a way the compiler keeps.
void SecureZero(void* p, size_t len) noexcept;

}  // namespace giga::account
