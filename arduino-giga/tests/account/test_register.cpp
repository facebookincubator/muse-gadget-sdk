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

// link.register, link.result, link.heartbeat and the register reply.

#include "account_test_support.h"
#include "cJSON.h"

namespace giga::acct_test {
namespace {

using RE = ga::RegisterError;

const uint8_t kRandom[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};

const ga::RegisterParam kShowParams[] = {
    {"path", ga::ParamType::String, "Path of the JPEG on this VM."}};
const ga::RegisterParam kShowOptional[] = {
    {"duration_ms", ga::ParamType::Integer, "How long to show it, in ms."}};
const ga::RegisterCommand kShowImage = {"display.show_image", "Show a picture on the 800x480 screen.",
                                        kShowParams, 1, kShowOptional, 1, 60000};
const ga::RegisterCommand kShowAnimation = {"display.show_animation",
                                            "Clear the image and bring back the avatar.", nullptr, 0,
                                            nullptr, 0, 0};

struct Reg {
  ga::RegisterInfo info;
  std::vector<ga::RegisterCommand> cmds{ga::kDeviceHealthCommand, ga::kDeviceGuideCommand,
                                        kShowAnimation, kShowImage};
  char out[ga::kRegisterMaxBytes + 64];
  char id[ga::kUuidCap];
  size_t len{0};
  Reg() {
    info.node_id = "gadget-1a2b3c";
    info.display_name = "MuseGadget-1A2B3C";
    info.version = "0.1.0-giga";
    info.random16 = kRandom;
  }
  RE Build(size_t cap = sizeof(out)) {
    info.commands = cmds.data();
    info.command_count = cmds.size();
    return ga::BuildRegisterJson(info, out, cap, &len, id);
  }
};

const cJSON* Get(const cJSON* o, const char* k) { return cJSON_GetObjectItemCaseSensitive(o, k); }
std::string Str(const cJSON* o, const char* k) {
  const cJSON* v = Get(o, k);
  return cJSON_IsString(v) ? v->valuestring : "<none>";
}

}  // namespace

TEST(register_shape_matches_sdk) {
  Reg r;
  r.info.network_ssid = "Home \"Net\"";
  REQUIRE(r.Build() == RE::None);
  CHECK(r.len == std::strlen(r.out) && r.len <= ga::kRegisterMaxBytes);
  CHECK(std::string(r.id) == "03020100-0504-4706-8908-0b0a0f0e0d0c");
  ga::JsonDoc doc;
  REQUIRE(doc.Parse(r.out, r.len, ga::JsonLimits{16384, 12, 1024}) == ga::JsonError::None);
  const cJSON* root = doc.root();
  CHECK(Str(root, "type") == "req");
  CHECK(Str(root, "id") == r.id);
  CHECK(Str(root, "method") == "link.register");
  const cJSON* p = Get(root, "params");
  CHECK(Str(p, "node_id") == "gadget-1a2b3c");
  CHECK(Str(p, "display_name") == "MuseGadget-1A2B3C");
  CHECK(Str(p, "platform") == "arduino");
  CHECK(Str(p, "version") == "0.1.0-giga");
  CHECK(Str(p, "device_family") == "gadget");
  CHECK(Str(p, "model_id") == "muse-gadget-arduino-giga-r1");
  CHECK(cJSON_IsFalse(Get(p, "is_wakeup_supported")));
  CHECK(Str(Get(p, "metadata"), "model_name") == "Arduino GIGA R1 WiFi");
  CHECK(Str(Get(p, "metadata"), "network_ssid") == "Home \"Net\"");
  const cJSON* c = Get(p, "commands_v2");
  CHECK(cJSON_GetArraySize(c) == 4);
  const cJSON* guide = Get(c, "device.guide");
  CHECK(Str(guide, "description") == ga::kDeviceGuideCommand.description);
  CHECK(cJSON_IsObject(Get(guide, "required")) && cJSON_GetArraySize(Get(guide, "required")) == 0);
  CHECK(cJSON_IsObject(Get(guide, "optional")) && Get(guide, "timeout_ms") == nullptr);
  const cJSON* show = Get(c, "display.show_image");
  CHECK(Str(Get(Get(show, "required"), "path"), "type") == "string");
  CHECK(Str(Get(Get(show, "optional"), "duration_ms"), "type") == "integer");
  CHECK(cJSON_GetNumberValue(Get(show, "timeout_ms")) == 60000);
  // Key order as noise_control.cpp.
  const std::string s(r.out, r.len);
  CHECK(s.rfind("{\"type\":\"req\",\"id\":\"", 0) == 0);
  CHECK(s.find("\"method\":\"link.register\",\"params\":{\"node_id\"") != std::string::npos);
  CHECK(s.find("\"device_family\":\"gadget\",\"model_id\":\"muse-gadget-arduino-giga-r1\","
               "\"is_wakeup_supported\":false,\"metadata\":") != std::string::npos);
  // Nothing this target does not implement.
  for (const char* no : {"voice", "camera", "wakeword", "net.forward", "device.discover", "ota",
                         "tunnel", "lan_ipv4"}) {
    CHECK(s.find(no) == std::string::npos);
  }
}

TEST(register_refuses_unimplemented_capabilities) {
  for (const char* name : {"voice.configure", "camera.capture", "wakeword.disable", "net.forward",
                           "device.discover", "ota.update", "firmware.update", "audio.play",
                           "tunnel.open", "call.start", "mic.mute", "speaker.volume"}) {
    Reg r;
    r.cmds.push_back(ga::RegisterCommand{name, "x", nullptr, 0, nullptr, 0, 0});
    CHECK(r.Build() == RE::ForbiddenCommand);
    CHECK(r.out[0] == '\0' && r.id[0] == '\0');
  }
}

TEST(register_command_validation) {
  {
    Reg r;
    r.cmds.push_back(kShowImage);
    CHECK(r.Build() == RE::DuplicateCommand);
  }
  {
    Reg r;
    r.cmds.erase(r.cmds.begin() + 1);  // no device.guide
    CHECK(r.Build() == RE::MissingGuide);
  }
  for (const char* bad : {"Display.show", "display", "display..x", ".x", "x.", "a.b-c", "a b.c"}) {
    Reg r;
    r.cmds.push_back(ga::RegisterCommand{bad, "x", nullptr, 0, nullptr, 0, 0});
    CHECK(r.Build() == RE::InvalidCommand);
  }
  {
    Reg r;
    r.cmds.push_back(ga::RegisterCommand{"display.x", "line\nbreak", nullptr, 0, nullptr, 0, 0});
    CHECK(r.Build() == RE::InvalidCommand);
  }
  {
    Reg r;
    r.cmds.push_back(ga::RegisterCommand{"display.x", "", nullptr, 0, nullptr, 0, 0});
    CHECK(r.Build() == RE::InvalidCommand);
  }
  {
    Reg r;
    static const ga::RegisterParam badType[] = {{"p", static_cast<ga::ParamType>(42), nullptr}};
    r.cmds.push_back(ga::RegisterCommand{"display.x", "d", badType, 1, nullptr, 0, 0});
    CHECK(r.Build() == RE::InvalidCommand);
  }
  {
    Reg r;
    static const ga::RegisterParam p[] = {{"path", ga::ParamType::String, nullptr}};
    r.cmds.push_back(ga::RegisterCommand{"display.x", "d", p, 1, p, 1, 0});  // both lists
    CHECK(r.Build() == RE::InvalidCommand);
  }
  {
    Reg r;
    static const ga::RegisterParam dup[] = {{"a", ga::ParamType::String, nullptr},
                                            {"a", ga::ParamType::Integer, nullptr}};
    r.cmds.push_back(ga::RegisterCommand{"display.x", "d", dup, 2, nullptr, 0, 0});
    CHECK(r.Build() == RE::InvalidCommand);
  }
  {
    Reg r;
    r.cmds.push_back(ga::RegisterCommand{"display.x", "d", nullptr, 0, nullptr, 0, 600001});
    CHECK(r.Build() == RE::InvalidCommand);
  }
  {
    Reg r;
    static std::vector<std::string> names;
    names.clear();
    for (int i = 0; i < 40; ++i) names.push_back("display.c" + std::to_string(i));
    for (const auto& n : names) r.cmds.push_back(ga::RegisterCommand{n.c_str(), "d", nullptr, 0, nullptr, 0, 0});
    CHECK(r.Build() == RE::InvalidCommand);  // over 32 commands
  }
}

TEST(register_identity_validation) {
  struct Case {
    const char* field;
    const char* value;
  } cases[] = {{"model_id", "Muse-Gadget"}, {"model_id", ""},         {"model_name", "Bad \"name\""},
               {"node_id", "gadget 1"},     {"version", "1.0 beta"}, {"platform", "Arduino"},
               {"display_name", ""},        {"node_id", nullptr}};
  for (const auto& c : cases) {
    Reg r;
    if (!std::strcmp(c.field, "model_id")) r.info.model_id = c.value;
    if (!std::strcmp(c.field, "model_name")) r.info.model_name = c.value;
    if (!std::strcmp(c.field, "node_id")) r.info.node_id = c.value;
    if (!std::strcmp(c.field, "version")) r.info.version = c.value;
    if (!std::strcmp(c.field, "platform")) r.info.platform = c.value;
    if (!std::strcmp(c.field, "display_name")) r.info.display_name = c.value;
    CHECK(r.Build() == RE::InvalidIdentity);
  }
  Reg r;
  r.info.random16 = nullptr;
  CHECK(r.Build() == RE::NoRandom);
}

TEST(register_ssid_with_control_byte_left_out) {
  Reg r;
  r.info.network_ssid = "bad\x01ssid";
  REQUIRE(r.Build() == RE::None);
  CHECK(std::string(r.out).find("network_ssid") == std::string::npos);
  Reg r2;
  r2.info.network_ssid = "0123456789012345678901234567890123";  // over 32 bytes
  REQUIRE(r2.Build() == RE::None);
  CHECK(std::string(r2.out).find("network_ssid") == std::string::npos);
}

TEST(register_size_limits) {
  {
    Reg r;  // a buffer too small for this registration
    CHECK(r.Build(200) == RE::TooLarge);
    CHECK(r.out[0] == '\0' && r.id[0] == '\0');
  }
  {
    Reg r;  // over the 8 KB link.register limit even with room
    static std::vector<std::string> names;
    names.clear();
    for (int i = 0; i < 8; ++i) names.push_back("display.long" + std::to_string(i));
    static const std::string desc(1500, 'd');
    for (const auto& n : names) r.cmds.push_back(ga::RegisterCommand{n.c_str(), desc.c_str(), nullptr, 0, nullptr, 0, 0});
    std::vector<char> big(64 * 1024);
    r.info.commands = r.cmds.data();
    r.info.command_count = r.cmds.size();
    CHECK(ga::BuildRegisterJson(r.info, big.data(), big.size(), &r.len, r.id) == RE::TooLarge);
    CHECK(big[0] == '\0');
  }
}

TEST(register_allocation_failures_are_clean) {
  int noMemory = 0, built = 0;
  for (long n = 0; n < 200; ++n) {
    Reg r;
    Allocator().fail_after = n;
    const RE e = r.Build();
    Allocator().fail_after = -1;
    CHECK(e == RE::None || e == RE::NoMemory);
    if (e == RE::NoMemory) {
      ++noMemory;
      CHECK(r.out[0] == '\0' && r.id[0] == '\0');
    } else {
      ++built;
    }
  }
  CHECK(noMemory > 20 && built > 0);  // every allocation point failed once
}

TEST(register_reply_parse) {
  const char* id = "03020100-0504-4706-8908-0b0a0f0e0d0c";
  auto P = [&](const std::string& s) { return ga::ParseRegisterReply(s.data(), s.size(), id); };
  CHECK(P(std::string("{\"type\":\"res\",\"id\":\"") + id + "\",\"result\":{\"status\":\"registered\"}}") ==
        ga::RegisterReply::Registered);
  CHECK(P(std::string("{\"type\":\"res\",\"id\":\"") + id + "\",\"result\":{\"status\":\"pending\"}}") ==
        ga::RegisterReply::AcceptedNotRegistered);
  CHECK(P(std::string("{\"type\":\"res\",\"id\":\"") + id + "\",\"error\":{\"message\":\"no\"}}") ==
        ga::RegisterReply::Rejected);
  CHECK(P(std::string("{\"id\":\"") + id + "\",\"error\":\"bad token\"}") == ga::RegisterReply::Rejected);
  // As noise_control.cpp: a null error is no failure, but its presence keeps
  // the heartbeat's "registered" flag off.
  CHECK(P(std::string("{\"type\":\"res\",\"id\":\"") + id +
          "\",\"error\":null,\"result\":{\"status\":\"registered\"}}") ==
        ga::RegisterReply::AcceptedNotRegistered);
  CHECK(P("{\"type\":\"res\",\"id\":\"other\",\"result\":{\"status\":\"registered\"}}") ==
        ga::RegisterReply::NotTheReply);
  CHECK(P("{\"method\":\"link.invoke\"}") == ga::RegisterReply::NotTheReply);
  CHECK(P("not json") == ga::RegisterReply::NotTheReply);
  CHECK(P(std::string("{\"id\":\"") + id + "\"} trailing") == ga::RegisterReply::NotTheReply);
}

TEST(result_and_heartbeat_json) {
  CHECK(std::string(ga::kHeartbeatJson) == "{\"method\":\"link.heartbeat\"}");
  char out[256];
  size_t len = 0;
  const std::string payload = "{\"format\":\"markdown\",\"guide\":\"# GIGA\"}";
  CHECK(ga::BuildResultJson("req-7", true, true, payload.data(), payload.size(), nullptr, out,
                            sizeof(out), &len) == ga::ResultError::None);
  CHECK(std::string(out, len) ==
        "{\"method\":\"link.result\",\"id\":\"req-7\",\"ok\":true,\"payload\":{\"format\":"
        "\"markdown\",\"guide\":\"# GIGA\"}}");
  CHECK(ga::BuildResultJson("req-8", true, false, nullptr, 0, "no such file", out, sizeof(out),
                            &len) == ga::ResultError::None);
  CHECK(std::string(out, len) ==
        "{\"method\":\"link.result\",\"id\":\"req-8\",\"ok\":false,\"error\":\"no such file\"}");
  CHECK(ga::BuildResultJson("req-9", false, false, "1", 1, nullptr, out, sizeof(out), &len) ==
        ga::ResultError::None);
  CHECK(std::string(out, len) == "{\"method\":\"link.result\",\"id\":\"req-9\",\"payload\":1}");
  CHECK(ga::BuildResultJson("r", true, true, "{", 1, nullptr, out, sizeof(out), &len) ==
        ga::ResultError::InvalidPayload);
  CHECK(ga::BuildResultJson("r", true, true, "1 2", 3, nullptr, out, sizeof(out), &len) ==
        ga::ResultError::InvalidPayload);
  CHECK(ga::BuildResultJson("r\"x", true, true, nullptr, 0, nullptr, out, sizeof(out), &len) ==
        ga::ResultError::InvalidArgument);
  CHECK(ga::BuildResultJson("r", true, true, payload.data(), payload.size(), nullptr, out, 30,
                            &len) == ga::ResultError::TooLarge);
}

}  // namespace giga::acct_test
