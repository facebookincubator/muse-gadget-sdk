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

// Control-stream JSON for the GIGA target, in the shapes
// esp32/main/noise_control.cpp sends and reads (and zephyr/src/mg_vm_link.c
// mirrors):
//
//   link.register  {"type":"req","id":"<uuid v4>","method":"link.register",
//                   "params":{"node_id","display_name","platform","version",
//                   "device_family":"gadget","model_id","is_wakeup_supported":false,
//                   "metadata":{"model_name"[,"network_ssid"]},
//                   "commands_v2":{"<name>":{"description","required":{..},
//                   "optional":{..}[,"timeout_ms"]}}}}       at most 8192 bytes
//   link.heartbeat {"method":"link.heartbeat"}
//   link.result    {"method":"link.result","id","ok"[,"payload"][,"error"]}
//   the register reply: same id; "error" (non-null, non-false) = rejected;
//                   registered when type "res" and result.status "registered".
//
// Identity follows protocols/DEVICE.md: device_family is always "gadget";
// model_id [a-z0-9-]{1,64} (muse-gadget-arduino-giga-r1); model_name 1..128
// printable ASCII without '"' or '\\'. Commands come from the parent, for
// what this build really implements. The builder refuses the families this
// target does not implement (audio/voice, camera, wake word, OTA/firmware,
// tunnel/network forwarding, LAN discovery), duplicates, and malformed
// names, types or descriptions, rather than advertising them.
//
// Output goes to the caller's buffer, NUL-terminated; cJSON (with the
// installed allocator) builds the tree and is freed before returning.

#pragma once

#include <cstddef>
#include <cstdint>

namespace giga::account {

inline constexpr char kGigaModelId[] = "muse-gadget-arduino-giga-r1";
inline constexpr char kGigaModelName[] = "Arduino GIGA R1 WiFi";
inline constexpr char kGigaPlatform[] = "arduino";
inline constexpr char kDeviceFamily[] = "gadget";
inline constexpr size_t kRegisterMaxBytes = 8192;
inline constexpr size_t kMaxRegisterCommands = 32;
inline constexpr size_t kMaxCommandParams = 8;
inline constexpr size_t kUuidCap = 37;  // 36 chars + NUL

inline constexpr char kHeartbeatJson[] = "{\"method\":\"link.heartbeat\"}";

enum class ParamType : uint8_t { String, Integer, Number, Boolean, Object, Array };

struct RegisterParam {
  const char* name;         // [a-z0-9_]{1,32}
  ParamType type;
  const char* description;  // optional (NULL), <= 512 bytes
};

struct RegisterCommand {
  const char* name;          // dotted lowercase: "display.show_animation"
  const char* description;   // 1..1536 bytes, no control characters
  const RegisterParam* required;
  size_t required_count;
  const RegisterParam* optional;
  size_t optional_count;
  uint32_t timeout_ms;       // 0: not sent
};

// The ESP32 descriptions of the two commands every gadget registers. The
// parent answers them: device.guide with {"format":"markdown","guide":...};
// device.health with the battery fields (null when not measurable, as on
// the GIGA) and its connectivity events.
extern const RegisterCommand kDeviceHealthCommand;
extern const RegisterCommand kDeviceGuideCommand;

struct RegisterInfo {
  const char* node_id{nullptr};       // the paired node id
  const char* display_name{nullptr};  // its advertised name
  const char* version{nullptr};       // firmware version
  const char* platform{kGigaPlatform};
  const char* model_id{kGigaModelId};
  const char* model_name{kGigaModelName};
  const char* network_ssid{nullptr};  // optional; left out if it has a control byte
  const RegisterCommand* commands{nullptr};
  size_t command_count{0};
  const uint8_t* random16{nullptr};   // 16 CSPRNG bytes for the request id
};

enum class RegisterError : uint8_t {
  None,
  InvalidIdentity,       // node_id/display_name/version/platform/model fields
  InvalidCommand,        // name, description, params or count
  ForbiddenCommand,      // a capability this target does not implement
  DuplicateCommand,
  MissingGuide,          // device.guide is required (DEVICE.md discovery)
  TooLarge,              // over kRegisterMaxBytes or the caller's buffer
  NoMemory,
  NoRandom,
};

// Builds link.register into out (cap bytes, NUL-terminated); *len excludes
// the NUL. idOut (kUuidCap) receives the request id to match the reply.
RegisterError BuildRegisterJson(const RegisterInfo& info, char* out, size_t cap,
                                size_t* len, char* idOut) noexcept;

// Formats 16 random bytes as noise_control.cpp's make_uuid does.
bool FormatUuid(const uint8_t random16[16], char* out, size_t cap) noexcept;

enum class RegisterReply : uint8_t {
  NotTheReply,             // another message (or not JSON)
  Registered,              // type "res", result.status "registered", no error
  AcceptedNotRegistered,   // the reply, no error, but not "registered"
  Rejected,                // "error" present and not null/false
};

RegisterReply ParseRegisterReply(const char* json, size_t len,
                                 const char* registerId) noexcept;

// link.result for a command id. payloadJson (optional) must be one JSON
// value; errorMessage (optional) becomes "error". okPresent=false omits "ok".
enum class ResultError : uint8_t { None, InvalidArgument, InvalidPayload, TooLarge, NoMemory };
ResultError BuildResultJson(const char* requestId, bool okPresent, bool ok,
                            const char* payloadJson, size_t payloadLen,
                            const char* errorMessage, char* out, size_t cap,
                            size_t* len) noexcept;

}  // namespace giga::account
