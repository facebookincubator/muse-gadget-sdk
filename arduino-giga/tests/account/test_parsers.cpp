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

// JSON bounds, HTTP Date, server policy and the pure parsers.

#include "account_test_support.h"
#include "cJSON.h"

namespace giga::acct_test {
namespace {

ga::JsonError Shape(const std::string& s, ga::JsonLimits l = ga::JsonLimits{}) {
  return ga::CheckJsonShape(s.data(), s.size(), l);
}
ga::JsonError Parse(const std::string& s, ga::JsonLimits l = ga::JsonLimits{}) {
  ga::JsonDoc d;
  return d.Parse(s.data(), s.size(), l);
}
ga::ApiResult Vms(const std::string& s, ga::VmList& l, ga::FormatError* e = nullptr) {
  return ga::ParseFetchVms(reinterpret_cast<const uint8_t*>(s.data()), s.size(), l, e);
}
ga::ApiResult Tokens(const std::string& s, ga::DeviceTokens& t, int64_t date = 0,
                     ga::FormatError* e = nullptr) {
  return ga::ParseTokenPair(reinterpret_cast<const uint8_t*>(s.data()), s.size(), date, t, e);
}

}  // namespace

TEST(json_shape_and_strict_parse) {
  using E = ga::JsonError;
  CHECK(Shape("") == E::Empty);
  CHECK(Shape(std::string(33 * 1024, ' ')) == E::TooLarge);
  CHECK(Shape(std::string("{\"a\":\"x\0y\"}", 11)) == E::EmbeddedNul);
  CHECK(Shape("{\"a\":\"x\\u0000\"}") == E::EmbeddedNul);
  CHECK(Shape("{\"a\":\"\\\\u0000\"}") == E::None);  // an escaped backslash, then text
  CHECK(Shape(std::string(13, '[') + std::string(13, ']')) == E::TooDeep);
  ga::JsonLimits small{1024, 12, 8};
  CHECK(Shape("{\"a\":1,\"b\":2,\"c\":3}", small) == E::TooManyNodes);
  CHECK(Shape("{\"a\":[1}") == E::Unbalanced);
  CHECK(Shape("{\"a\":[1}]") == E::None);  // the shape check counts, cJSON matches kinds
  CHECK(Shape("{\"a\":1") == E::Unbalanced);
  CHECK(Shape("{\"a\":\"open}") == E::Unbalanced);
  CHECK(Shape("}{") == E::Unbalanced);
  CHECK(Parse("{\"a\":[1}]") == E::Syntax);
  CHECK(Parse("{\"a\":1}x") == E::TrailingBytes);
  CHECK(Parse("{\"a\":1}{}") == E::TrailingBytes);
  CHECK(Parse("{\"a\":1} \r\n\t") == E::None);
  CHECK(Parse("[1,2]") == E::NotAnObject);
  CHECK(Parse("\"s\"") == E::NotAnObject);
  CHECK(Parse("{\"a\":tru}") == E::Syntax);
}

TEST(json_allocation_failure_is_reported) {
  Allocator().fail_after = 2;
  CHECK(Parse("{\"a\":{\"b\":{\"c\":[1,2,3]}}}") == ga::JsonError::NoMemory);
  Allocator().fail_after = -1;
  CHECK(Parse("{\"a\":{\"b\":{\"c\":[1,2,3]}}}") == ga::JsonError::None);
}

TEST(json_copy_string_bounds) {
  ga::JsonDoc d;
  const std::string s = "{\"ok\":\"abc\",\"empty\":\"\",\"ctl\":\"a\\nb\",\"num\":5}";
  REQUIRE(d.Parse(s.data(), s.size(), ga::JsonLimits{}) == ga::JsonError::None);
  char buf[4];
  CHECK(ga::CopyJsonString(cJSON_GetObjectItem(d.root(), "ok"), buf, sizeof(buf)));
  CHECK(std::string(buf) == "abc");
  char tiny[3];
  CHECK(!ga::CopyJsonString(cJSON_GetObjectItem(d.root(), "ok"), tiny, sizeof(tiny)));
  CHECK(tiny[0] == '\0');
  CHECK(!ga::CopyJsonString(cJSON_GetObjectItem(d.root(), "empty"), buf, sizeof(buf)));
  CHECK(ga::CopyJsonString(cJSON_GetObjectItem(d.root(), "empty"), buf, sizeof(buf), true));
  CHECK(!ga::CopyJsonString(cJSON_GetObjectItem(d.root(), "ctl"), buf, sizeof(buf)));
  CHECK(!ga::CopyJsonString(cJSON_GetObjectItem(d.root(), "num"), buf, sizeof(buf)));
  CHECK(!ga::CopyJsonString(cJSON_GetObjectItem(d.root(), "missing"), buf, sizeof(buf)));
}

TEST(http_date_rules) {
  CHECK(ga::ParseHttpDate("Sun, 06 Nov 1994 08:49:37 GMT") == 784111777);
  CHECK(ga::ParseHttpDate("Mon, 01 Jan 2024 00:00:00 GMT") == ga::kHttpDateAfter);
  CHECK(ga::ParseHttpDate("Thu, 29 Feb 2024 12:00:00 GMT") == 1709208000);
  CHECK(ga::ParseHttpDate("Wed, 29 Feb 2023 12:00:00 GMT") == 0);   // no such day
  CHECK(ga::ParseHttpDate("Mon, 06 Nov 1994 08:49:37 GMT") == 0);   // wrong weekday
  CHECK(ga::ParseHttpDate("Sat, 31 Dec 2016 23:59:60 GMT") == 1483228799);  // leap second
  CHECK(ga::ParseHttpDate("Sun, 06 Nov 1994 08:49:37 UTC") == 0);
  CHECK(ga::ParseHttpDate("Sun, 6 Nov 1994 08:49:37 GMT") == 0);
  CHECK(ga::ParseHttpDate("Sunday, 06-Nov-94 08:49:37 GMT") == 0);
  CHECK(ga::ParseHttpDate("Sun, 06 Nov 1994 24:00:00 GMT") == 0);
  CHECK(ga::ParseHttpDate("Sun, 06 Foo 1994 08:49:37 GMT") == 0);
  CHECK(ga::ParseHttpDate("") == 0);
  CHECK(ga::ParseHttpDate(nullptr) == 0);
}

TEST(server_policy_allowlists) {
  CHECK(ga::ApiBaseAllowed("https://api.muse.ai"));
  CHECK(ga::ApiBaseAllowed("https://hatch-api.meta.ai"));
  CHECK(ga::ApiBaseAllowed(""));
  CHECK(ga::ApiBaseAllowed(nullptr));
  CHECK(!ga::ApiBaseAllowed("https://api.muse.ai/"));
  CHECK(!ga::ApiBaseAllowed("http://api.muse.ai"));
  CHECK(!ga::ApiBaseAllowed("https://evil.api.muse.ai"));
  CHECK(!ga::ApiBaseAllowed("https://api.muse.ai.evil.test"));
  CHECK(ga::NoiseHostAllowed("hatch.metaaivm.com"));
  CHECK(ga::NoiseHostAllowed(""));
  CHECK(!ga::NoiseHostAllowed("other.metaaivm.com"));
  CHECK(!ga::NoiseHostAllowed("hatch.metaaivm.com:443"));
}

TEST(input_validation) {
  CHECK(ga::ValidSdkToken("mgst_abc123"));
  CHECK(!ga::ValidSdkToken(std::string(64, 'a').c_str()));
  CHECK(ga::ValidSdkToken(std::string(63, 'a').c_str()));
  CHECK(!ga::ValidSdkToken("mgst \"x"));
  CHECK(!ga::ValidSdkToken("a\\b"));
  CHECK(!ga::ValidSdkToken("a\r\nX-Evil: 1"));
  CHECK(!ga::ValidSdkToken(""));
  CHECK(ga::ValidDeviceId("gadget-1a2b3c"));
  CHECK(!ga::ValidDeviceId("gadget 1"));
  CHECK(ga::ValidToken(std::string(2047, 't').c_str()));
  CHECK(!ga::ValidToken(std::string(2048, 't').c_str()));
  CHECK(!ga::ValidToken("tok\nen"));
}

TEST(fetch_vms_parse_default_and_fields) {
  ga::VmList l;
  const std::string s =
      "{\"vm_list\":[{\"vm_url\":\"wss://aa.example.test/\",\"vm_auth_token\":\"t1\"},"
      "{\"vm_ws_url\":\"wss://bb.example.test/\",\"vm_url\":\"https://ignored/\","
      "\"vm_auth_token\":\"t2\",\"vm_id\":\"vm-bb\",\"vm_name\":\"Home\",\"default\":true}],"
      "\"unknown\":{\"x\":[1,2]}}";
  REQUIRE(Vms(s, l) == ga::ApiResult::Ok);
  REQUIRE(l.count == 2);
  CHECK(std::string(l.entries[0].url) == "wss://aa.example.test/");
  CHECK(std::string(l.entries[1].url) == "wss://bb.example.test/");  // vm_ws_url wins
  const ga::VmEntry* d = ga::FindDefaultVm(l);
  REQUIRE(d == &l.entries[1]);
  CHECK(std::string(d->name) == "Home");
  char id[ga::kVmIdCap];
  const char* tok = nullptr;
  CHECK(ga::VmConnectParams(*d, id, sizeof(id), &tok));
  CHECK(std::string(id) == "vm-bb" && tok == d->auth_token);
  CHECK(ga::VmConnectParams(l.entries[0], id, sizeof(id), &tok));
  CHECK(std::string(id) == "aa" && std::string(tok) == "t1");  // derived from the URL
  CHECK(ga::FindVmByUrl(l, "wss://aa.example.test/") == &l.entries[0]);
  CHECK(ga::FindVmByUrl(l, "wss://zz.example.test/") == nullptr);
  char small[2];
  CHECK(!ga::VmConnectParams(*d, small, sizeof(small), &tok));  // never a clipped id
}

TEST(fetch_vms_absent_default_and_empty) {
  ga::VmList l;
  REQUIRE(Vms(VmJson(3), l) == ga::ApiResult::Ok);
  CHECK(l.count == 3);
  CHECK(ga::FindDefaultVm(l) == &l.entries[0]);  // vm_find_default: the first
  REQUIRE(Vms("{\"vm_list\":[]}", l) == ga::ApiResult::Ok);
  CHECK(l.count == 0);
  CHECK(ga::FindDefaultVm(l) == nullptr);
}

TEST(fetch_vms_too_many_and_skipped) {
  ga::VmList l;
  REQUIRE(Vms(VmJson(11, 9), l) == ga::ApiResult::Ok);
  CHECK(l.count == ga::kMaxVms);
  CHECK(l.truncated);
  CHECK(ga::FindDefaultVm(l) == &l.entries[0]);  // the default was past the 8 kept
  const std::string longTok(2048, 'x');
  const std::string longId(128, 'i');
  const std::string longName(200, 'n');
  const std::string s = "{\"vm_list\":[{\"vm_url\":\"wss://a.x/\"},"           // no token
                        "{\"vm_auth_token\":\"t\"},"                           // no url
                        "{\"vm_url\":5,\"vm_auth_token\":\"t\"},"              // not a string
                        "{\"vm_url\":\"wss://b.x/\",\"vm_auth_token\":\"\"},"  // empty token
                        "{\"vm_url\":\"wss://c.x/\",\"vm_auth_token\":\"" + longTok + "\"},"
                        "{\"vm_url\":\"wss://d.x/\",\"vm_auth_token\":\"t\",\"vm_id\":\"" + longId + "\"},"
                        "7,"
                        "{\"vm_url\":\"wss://e.x/\",\"vm_auth_token\":\"t\",\"vm_name\":\"" + longName + "\"}]}";
  REQUIRE(Vms(s, l) == ga::ApiResult::Ok);
  CHECK(l.count == 1);
  CHECK(l.skipped == 7);
  CHECK(std::string(l.entries[0].url) == "wss://e.x/");
  CHECK(l.entries[0].name[0] == '\0' && l.entries[0].name_truncated);
}

TEST(fetch_vms_malformed_and_errors) {
  ga::VmList l;
  ga::FormatError e;
  CHECK(Vms("{\"error_title\":\"x\",\"error_summary\":\"y\"}", l, &e) == ga::ApiResult::Failed);
  CHECK(e == ga::FormatError::ErrorReported);
  CHECK(Vms("{\"backend_error_code\":\"E1\",\"vm_list\":[]}", l, &e) == ga::ApiResult::Failed);
  CHECK(e == ga::FormatError::ErrorReported);
  CHECK(Vms("{\"vm_list\":{}}", l, &e) == ga::ApiResult::Failed);
  CHECK(e == ga::FormatError::MissingVmList);
  CHECK(Vms("{}", l, &e) == ga::ApiResult::Failed);
  CHECK(Vms("[]", l, &e) == ga::ApiResult::Failed);
  CHECK(e == ga::FormatError::NotAnObject);
  CHECK(Vms(VmJson(2) + "garbage", l, &e) == ga::ApiResult::Failed);
  CHECK(e == ga::FormatError::Json);
  CHECK(l.count == 0);
  CHECK(Vms(VmJson(2).substr(0, 30), l, &e) == ga::ApiResult::Failed);
  std::string big = "{\"vm_list\":[],\"pad\":\"" + std::string(33 * 1024, 'p') + "\"}";
  CHECK(Vms(big, l, &e) == ga::ApiResult::Failed && e == ga::FormatError::Json);
}

TEST(token_pair_parse_bounds) {
  ga::DeviceTokens t;
  CHECK(Tokens(TokenJson("acc", "ref"), t, 1800000000) == ga::ApiResult::Ok);
  CHECK(std::string(t.access_token) == "acc" && std::string(t.refresh_token) == "ref");
  CHECK(t.expires_in_s == 14400 && t.server_date_s == 1800000000);
  CHECK(Tokens(TokenJson("a", "r"), t, 1600000000) == ga::ApiResult::Ok);
  CHECK(t.server_date_s == 0);  // before 2024: not a server clock
  const char* bad[] = {",\"expires_in\":1.5", ",\"expires_in\":0", ",\"expires_in\":-5",
                       ",\"expires_in\":316224001", ",\"expires_in\":\"14400\"",
                       ",\"expires_in\":1e300"};
  for (const char* x : bad) {
    CHECK(Tokens(TokenJson("a", "r", x), t) == ga::ApiResult::Ok);
    CHECK(t.expires_in_s == 0);
  }
  CHECK(Tokens(TokenJson("a", "r", ",\"expires_in\":316224000"), t) == ga::ApiResult::Ok);
  CHECK(t.expires_in_s == 316224000);
  ga::FormatError e;
  CHECK(Tokens("{\"access_token\":\"a\"}", t, 0, &e) == ga::ApiResult::Failed);
  CHECK(e == ga::FormatError::MissingTokens);
  CHECK(t.access_token[0] == '\0');  // nothing half-filled
  CHECK(Tokens(TokenJson("", "r"), t, 0, &e) == ga::ApiResult::Failed);
  CHECK(Tokens(TokenJson("a b", "r"), t, 0, &e) == ga::ApiResult::Failed);
  CHECK(Tokens(TokenJson("a", std::string(2048, 'r')), t, 0, &e) == ga::ApiResult::Failed);
  CHECK(Tokens(TokenJson("a", "r") + " x", t, 0, &e) == ga::ApiResult::Failed);
  CHECK(e == ga::FormatError::Json);
}

TEST(access_expiry_sources) {
  using M = ga::CredentialManager;
  CHECK(M::AccessExpiresFrom(14400, 1800000000, 1900000000) == 1900014400ull);  // wall clock
  CHECK(M::AccessExpiresFrom(14400, 1800000000, 1000) == 1800014400ull);        // server Date
  CHECK(M::AccessExpiresFrom(14400, 0, 0) == 0);                                // neither
  CHECK(M::AccessExpiresFrom(14400, 1600000000, 1600000000) == 0);              // both pre-2024
  CHECK(M::AccessExpiresFrom(0, 1800000000, 1900000000) == 0);                  // no lifetime
}

}  // namespace giga::acct_test
