/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Native tests for the portable GIGA runtime logic (src/GigaMuse.*), with
// the real account module and cJSON. No network, no hardware, no real
// endpoints: every server reply here is a synthetic string.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "GigaMuse.h"
#include "voice/giga_voice.h"
#include "account/giga_account_json.h"
#include "avatar/giga_avatar_alloc.h"
#include "avatar/giga_avatar_client.h"
#include "cJSON.h"
#include <algorithm>
#include <fstream>
#include <iterator>

namespace gm = giga::muse;
namespace ga = giga::account;
namespace gl = giga::link;
namespace nc = musegadgets::noise::core;
namespace av = giga::avatar;

static int g_failures = 0;
static const char *g_test = "";
#define CHECK(c)                                                                 \
  do {                                                                           \
    if (!(c)) {                                                                  \
      std::printf("  FAIL [%s] %s:%d: %s\n", g_test, __FILE__, __LINE__, #c);   \
      ++g_failures;                                                              \
    }                                                                            \
  } while (0)
#define REQUIRE(c)                                                               \
  do {                                                                           \
    if (!(c)) {                                                                  \
      std::printf("  FAIL [%s] %s:%d: %s (fatal)\n", g_test, __FILE__, __LINE__, #c); \
      ++g_failures;                                                              \
      return;                                                                    \
    }                                                                            \
  } while (0)

struct TestCase { const char *name; void (*fn)(); };
static std::vector<TestCase> &Tests() { static std::vector<TestCase> t; return t; }
struct Reg { Reg(const char *n, void (*f)()) { Tests().push_back({n, f}); } };
#define TEST(name) static void t_##name(); static Reg r_##name(#name, &t_##name); static void t_##name()

// Counting allocator: every cJSON allocation is freed.
static long g_live = 0;
static void *Alloc(void *, size_t n) { ++g_live; return std::malloc(n); }
static void Free(void *, void *p) { if (p) { --g_live; std::free(p); } }

// ---- Fakes ------------------------------------------------------------------------------

struct StringReader final : gm::HttpReader {
  explicit StringReader(std::string s, size_t chunk = SIZE_MAX, bool eofError = false)
      : data(std::move(s)), max(chunk), error_at_end(eofError) {}
  int Read(uint8_t *out, size_t cap) override {
    if (pos >= data.size()) return error_at_end ? -1 : 0;
    size_t n = std::min({cap, max, data.size() - pos});
    std::memcpy(out, data.data() + pos, n);
    pos += n;
    return static_cast<int>(n);
  }
  std::string rest() const { return data.substr(pos); }
  std::string data;
  size_t pos{0};
  size_t max;
  bool error_at_end;
};

struct FakeOps final : gm::ConfigOps {
  bool unknown{false}, paired{true};
  uint32_t generation{7};
  std::string access{"A1"}, refresh{"R1"}, proofKey{"K"};
  uint64_t expires{111};
  bool failCommit{false}, raceOnCommit{false}, failErase{false};
  int commits{0}, erases{0};
  void Snapshot(gm::ConfigTokens &out) override {
    out = gm::ConfigTokens{};
    out.unknown = unknown;
    out.paired = paired;
    out.generation = generation;
    out.access_expires_at = expires;
    std::snprintf(out.access, sizeof out.access, "%s", access.c_str());
    std::snprintf(out.refresh, sizeof out.refresh, "%s", refresh.c_str());
  }
  bool CommitTokens(const char *a, const char *r, uint64_t e, uint32_t gen, const char *expected) override {
    ++commits;
    if (raceOnCommit) {  // another pair committed meanwhile (GigaConfig's atomic check refuses)
      refresh = "R-OTHER";
      return false;
    }
    if (failCommit || gen != generation || refresh != expected || !paired) return false;
    access = a;
    refresh = r;
    expires = e;
    return true;
  }
  bool ErasePair(const char *expected) override {
    ++erases;
    if (failErase || refresh != expected) return false;
    access.clear();
    refresh.clear();
    proofKey.clear();
    paired = false;
    ++generation;
    return true;
  }
};

struct FakeHttp final : ga::HttpJsonClient {
  struct Reply { int status; std::string body; };
  std::deque<Reply> replies;
  std::vector<std::string> urls, auths;
  void Perform(const ga::HttpRequest &r, uint8_t *out, size_t cap, ga::HttpResponse &resp) override {
    urls.push_back(r.url ? r.url : "");
    std::string auth;
    for (size_t i = 0; i < r.header_count; ++i) {
      if (std::strcmp(r.headers[i].name, "Authorization") == 0) auth = r.headers[i].value;
    }
    auths.push_back(auth);
    resp = ga::HttpResponse{};
    if (replies.empty()) return;
    Reply rep = replies.front();
    replies.pop_front();
    resp.status = rep.status;
    size_t n = std::min(cap, rep.body.size());
    std::memcpy(out, rep.body.data(), n);
    resp.body_len = n;
    resp.truncated = n < rep.body.size();
  }
};

struct FakeClock final : ga::AccountClock {
  uint64_t mono{1000};
  int64_t wall{0};
  uint64_t MonotonicMs() override { return mono; }
  int64_t WallUnixS() override { return wall; }
};

static std::string TokenJson(const char *a, const char *r) {
  return std::string("{\"access_token\":\"") + a + "\",\"refresh_token\":\"" + r + "\",\"expires_in\":3600}";
}
static const char kVms[] =
    "{\"vm_list\":[{\"vm_ws_url\":\"wss://vm0.example.test/\",\"vm_auth_token\":\"vmtok0\",\"default\":true}]}";

// ---- HTTP --------------------------------------------------------------------------------

TEST(http_content_length_body) {
  for (size_t chunk : {size_t(1), size_t(3), SIZE_MAX}) {
    StringReader in("HTTP/1.1 200 OK\r\nDate: Wed, 01 Jan 2025 00:00:00 GMT\r\nContent-Length: 5\r\n\r\nhelloEXTRA", chunk);
    gm::HttpHead h;
    REQUIRE(gm::ReadHttpHead(in, h) == gm::HeadStatus::Ok);
    CHECK(h.status == 200 && h.content_length == 5 && !h.chunked);
    CHECK(std::strcmp(h.date, "Wed, 01 Jan 2025 00:00:00 GMT") == 0);
    uint8_t body[16] = {};
    size_t len = 0;
    CHECK(gm::ReadHttpBody(in, h, body, sizeof body, &len) == gm::BodyStatus::Ok);
    CHECK(len == 5 && std::memcmp(body, "hello", 5) == 0);
  }
}

TEST(http_content_length_truncated) {
  StringReader in("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n0123456789");
  gm::HttpHead h;
  REQUIRE(gm::ReadHttpHead(in, h) == gm::HeadStatus::Ok);
  uint8_t body[4];
  size_t len = 0;
  CHECK(gm::ReadHttpBody(in, h, body, sizeof body, &len) == gm::BodyStatus::Truncated);
  CHECK(len == 4 && std::memcmp(body, "0123", 4) == 0);
}

TEST(http_chunked_with_extension_and_trailer) {
  StringReader in("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4;x=y\r\nWiki\r\n5\r\npedia\r\n0\r\nX-T: 1\r\n\r\nNEXT", 2);
  gm::HttpHead h;
  REQUIRE(gm::ReadHttpHead(in, h) == gm::HeadStatus::Ok);
  CHECK(h.chunked);
  uint8_t body[32];
  size_t len = 0;
  CHECK(gm::ReadHttpBody(in, h, body, sizeof body, &len) == gm::BodyStatus::Ok);
  CHECK(len == 9 && std::memcmp(body, "Wikipedia", 9) == 0);
  CHECK(in.rest() == "NEXT");
}

TEST(http_chunked_bounds_and_framing) {
  {
    StringReader in("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n8\r\n01234567\r\n0\r\n\r\n");
    gm::HttpHead h;
    REQUIRE(gm::ReadHttpHead(in, h) == gm::HeadStatus::Ok);
    uint8_t body[5];
    size_t len = 0;
    CHECK(gm::ReadHttpBody(in, h, body, sizeof body, &len) == gm::BodyStatus::Truncated);
    CHECK(len == 5);
  }
  for (const char *bad : {"zz\r\n", "4\r\nabcdXX", "123456789\r\n", "\r\n", "4\nabcd\r\n"}) {
    StringReader in(std::string("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n") + bad);
    gm::HttpHead h;
    REQUIRE(gm::ReadHttpHead(in, h) == gm::HeadStatus::Ok);
    uint8_t body[64];
    size_t len = 0;
    gm::BodyStatus b = gm::ReadHttpBody(in, h, body, sizeof body, &len);
    CHECK(b == gm::BodyStatus::Malformed || b == gm::BodyStatus::Transport);
  }
}

TEST(http_eof_delimited_body) {
  {
    StringReader in("HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nabc");
    gm::HttpHead h;
    REQUIRE(gm::ReadHttpHead(in, h) == gm::HeadStatus::Ok);
    uint8_t body[8];
    size_t len = 0;
    CHECK(gm::ReadHttpBody(in, h, body, sizeof body, &len) == gm::BodyStatus::Ok && len == 3);
  }
  {
    StringReader in("HTTP/1.1 200 OK\r\n\r\nabcdef");
    gm::HttpHead h;
    REQUIRE(gm::ReadHttpHead(in, h) == gm::HeadStatus::Ok);
    uint8_t body[3];
    size_t len = 0;
    CHECK(gm::ReadHttpBody(in, h, body, sizeof body, &len) == gm::BodyStatus::Truncated && len == 3);
  }
  {
    StringReader in("HTTP/1.1 200 OK\r\n\r\nabc", SIZE_MAX, /*eofError=*/true);  // no orderly close
    gm::HttpHead h;
    REQUIRE(gm::ReadHttpHead(in, h) == gm::HeadStatus::Ok);
    uint8_t body[8];
    size_t len = 0;
    CHECK(gm::ReadHttpBody(in, h, body, sizeof body, &len) == gm::BodyStatus::Transport);
  }
}

TEST(http_head_strictness) {
  struct Case { const char *text; gm::HeadStatus want; int status; };
  const Case cases[] = {
      {"HTTP/2 200 OK\r\n\r\n", gm::HeadStatus::NotHttp, 0},
      {"HTTP/1.1 20 OK\r\n\r\n", gm::HeadStatus::NotHttp, 0},
      {"ICY 200 OK\r\n\r\n", gm::HeadStatus::NotHttp, 0},
      {"HTTP/1.1 200 OK\n\n", gm::HeadStatus::NotHttp, 0},
      {"HTTP/1.1 200 OK\r\nA: b\nC: d\r\n\r\n", gm::HeadStatus::Malformed, 200},
      {"HTTP/1.1 200 OK\r\nA: b\r\n folded\r\n\r\n", gm::HeadStatus::Malformed, 200},
      {"HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\n", gm::HeadStatus::Malformed, 200},
      {"HTTP/1.1 200 OK\r\nContent-Length: -1\r\n\r\n", gm::HeadStatus::Malformed, 200},
      {"HTTP/1.1 200 OK\r\nContent-Length: 99999999999\r\n\r\n", gm::HeadStatus::Malformed, 200},
      {"HTTP/1.1 200 OK\r\nContent-Length: 2\r\nTransfer-Encoding: chunked\r\n\r\n", gm::HeadStatus::Malformed, 200},
      {"HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n", gm::HeadStatus::Malformed, 200},
      {"HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\n\r\n", gm::HeadStatus::Malformed, 200},
      {"HTTP/1.1 200 OK\r\nBad Name: x\r\n\r\n", gm::HeadStatus::Malformed, 200},
      {"HTTP/1.1 200 OK\r\nNoColon\r\n\r\n", gm::HeadStatus::Malformed, 200},
      {"HTTP/1.1 200 OK\r\nX: a\x01" "b\r\n\r\n", gm::HeadStatus::Malformed, 200},
      {"HTTP/1.1 200 OK\r\nX: y\r\n", gm::HeadStatus::Transport, 200},
  };
  for (const Case &c : cases) {
    StringReader in(c.text);
    gm::HttpHead h;
    gm::HeadStatus s = gm::ReadHttpHead(in, h);
    CHECK(s == c.want);
    CHECK(h.status == c.status);
    if (s != c.want) std::printf("    case: %s\n", c.text);
  }
}

TEST(http_overlong_lines) {
  // An edge Proxy-Status over the line cap is skipped; a 401 still shows.
  std::string big(1500, 'p');
  StringReader in("HTTP/1.1 401 Unauthorized\r\nProxy-Status: " + big + "\r\nContent-Length: 0\r\n\r\n");
  gm::HttpHead h;
  CHECK(gm::ReadHttpHead(in, h) == gm::HeadStatus::Ok);
  CHECK(h.status == 401 && h.content_length == 0);
  StringReader crit("HTTP/1.1 101 Switching\r\nSec-WebSocket-Accept: " + big + "\r\n\r\n");
  CHECK(gm::ReadHttpHead(crit, h) == gm::HeadStatus::Malformed);
  CHECK(h.status == 101);
  std::string many = "HTTP/1.1 200 OK\r\n";
  for (int i = 0; i < 40; ++i) many += "X-Pad: " + std::string(500, 'a') + "\r\n";
  StringReader huge(many + "\r\n");
  CHECK(gm::ReadHttpHead(huge, h) == gm::HeadStatus::TooLarge);
}

TEST(http_redirect_location_flagged) {
  StringReader in("HTTP/1.1 302 Found\r\nLocation: https://elsewhere.example/\r\nContent-Length: 0\r\n\r\n");
  gm::HttpHead h;
  CHECK(gm::ReadHttpHead(in, h) == gm::HeadStatus::Ok);
  CHECK(h.status == 302 && h.has_location);
}

TEST(upgrade_verdicts) {
  const std::string ok =
      "HTTP/1.1 101 Switching Protocols\r\nUpgrade: WebSocket\r\nConnection: keep-alive, Upgrade\r\n"
      "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n\x82\x05";
  {
    StringReader in(ok, 1);
    gm::HttpHead h;
    gm::HeadStatus s = gm::ReadHttpHead(in, h);
    CHECK(gm::ClassifyUpgrade(s, h) == gm::UpgradeVerdict::Accepted);
    CHECK(in.rest() == "\x82\x05");  // WebSocket bytes untouched
  }
  auto verdict = [](const std::string &text) {
    StringReader in(text);
    gm::HttpHead h;
    gm::HeadStatus s = gm::ReadHttpHead(in, h);
    return gm::ClassifyUpgrade(s, h);
  };
  CHECK(verdict("HTTP/1.1 101 X\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: AAAA\r\n\r\n") ==
        gm::UpgradeVerdict::Failed);
  CHECK(verdict("HTTP/1.1 101 X\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n") ==
        gm::UpgradeVerdict::Failed);
  CHECK(verdict("HTTP/1.1 101 X\r\nUpgrade: websocket\r\nConnection: Upgraded\r\nSec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n") ==
        gm::UpgradeVerdict::Failed);
  CHECK(verdict("HTTP/1.1 200 OK\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n") ==
        gm::UpgradeVerdict::Failed);
  CHECK(verdict("HTTP/1.1 401 Unauthorized\r\n\r\n") == gm::UpgradeVerdict::AuthRejected);
  CHECK(verdict("HTTP/1.1 403 Forbidden\r\nBad Header\r\n\r\n") == gm::UpgradeVerdict::AuthRejected);
  CHECK(verdict("garbage") == gm::UpgradeVerdict::Failed);
  CHECK(gm::HeaderHasToken("a, b ,Upgrade", "upgrade"));
  CHECK(!gm::HeaderHasToken("upgrades", "upgrade"));
}

TEST(api_url_policy) {
  char host[64];
  const char *path = nullptr;
  CHECK(gm::SplitApiUrl("https://api.muse.ai/vms", host, sizeof host, &path));
  CHECK(std::strcmp(host, "api.muse.ai") == 0 && std::strcmp(path, "/vms") == 0);
  CHECK(gm::SplitApiUrl("https://hatch-api.meta.ai/device_token/refresh", host, sizeof host, &path));
  for (const char *bad : {"http://api.muse.ai/vms", "https://evil.example/vms", "https://api.muse.ai.evil.example/x",
                          "https://user@api.muse.ai/x", "https://api.muse.ai:8443/x", "https://api.muse.ai",
                          "https://api.muse.ai/a b", "https://api.muse.ai/a#f", "https://API.muse.ai/x"}) {
    CHECK(!gm::SplitApiUrl(bad, host, sizeof host, &path));
  }
}

TEST(http_request_head) {
  ga::HttpHeader hs[] = {{"Authorization", "Bearer tok"}, {"X-API-Version", "1.0.0"}, {"Content-Type", "application/json"}};
  ga::HttpRequest r;
  r.method = ga::HttpMethod::Post;
  r.url = "https://api.muse.ai/device_token/refresh";
  r.headers = hs;
  r.header_count = 3;
  const uint8_t body[] = "{}";
  r.body = body;
  r.body_len = 2;
  char out[512];
  int n = gm::BuildHttpRequestHead(r, "api.muse.ai", "/device_token/refresh", out, sizeof out);
  REQUIRE(n > 0);
  CHECK(std::string(out, static_cast<size_t>(n)) ==
        "POST /device_token/refresh HTTP/1.1\r\nHost: api.muse.ai\r\nConnection: close\r\nAccept-Encoding: identity\r\n"
        "Authorization: Bearer tok\r\nX-API-Version: 1.0.0\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n");
  ga::HttpHeader inject[] = {{"Authorization", "Bearer a\r\nX-Evil: 1"}};
  r.headers = inject;
  r.header_count = 1;
  CHECK(gm::BuildHttpRequestHead(r, "api.muse.ai", "/x", out, sizeof out) == -1);
  ga::HttpHeader host[] = {{"Host", "evil.example"}};
  r.headers = host;
  CHECK(gm::BuildHttpRequestHead(r, "api.muse.ai", "/x", out, sizeof out) == -1);
  ga::HttpHeader name[] = {{"Bad:Name", "v"}};
  r.headers = name;
  CHECK(gm::BuildHttpRequestHead(r, "api.muse.ai", "/x", out, sizeof out) == -1);
  r.headers = hs;
  r.header_count = 3;
  CHECK(gm::BuildHttpRequestHead(r, "api.muse.ai", "/x", out, 40) == -1);
  r.method = ga::HttpMethod::Get;
  CHECK(gm::BuildHttpRequestHead(r, "api.muse.ai", "/x", out, sizeof out) == -1);  // GET with a body
}

// ---- Credential store ----------------------------------------------------------------------

TEST(store_load_states) {
  FakeOps ops;
  gm::ConfigCredentialStore store(ops);
  store.Bind(7);
  ga::StoredCredentials c;
  CHECK(store.Load(c) == ga::StoreLoad::Ok);
  CHECK(std::strcmp(c.access_token, "A1") == 0 && std::strcmp(c.refresh_token, "R1") == 0 && c.access_expires_at == 111);
  ops.generation = 8;  // another pairing since Bind(): fail closed
  CHECK(store.Load(c) == ga::StoreLoad::Error && c.access_token[0] == 0);
  ops.generation = 7;
  ops.paired = false;
  CHECK(store.Load(c) == ga::StoreLoad::Empty);
  ops.paired = true;
  ops.unknown = true;
  CHECK(store.Load(c) == ga::StoreLoad::Error);
  ops.unknown = false;
  ops.refresh = std::string(2048, 'r');  // fits GigaConfig, not StoredCredentials
  CHECK(store.Load(c) == ga::StoreLoad::Error);
}

TEST(store_replace_semantics) {
  FakeOps ops;
  gm::ConfigCredentialStore store(ops);
  store.Bind(7);
  ga::StoredCredentials next;
  std::snprintf(next.access_token, sizeof next.access_token, "A2");
  std::snprintf(next.refresh_token, sizeof next.refresh_token, "R2");
  next.access_expires_at = 222;
  CHECK(store.Replace(next, "R-stale") == ga::StoreCommit::Superseded && ops.commits == 0);
  ops.failCommit = true;
  CHECK(store.Replace(next, "R1") == ga::StoreCommit::Failed);
  CHECK(ops.access == "A1" && ops.refresh == "R1" && ops.expires == 111 && ops.proofKey == "K");
  ops.failCommit = false;
  ops.raceOnCommit = true;
  CHECK(store.Replace(next, "R1") == ga::StoreCommit::Superseded);
  ops.raceOnCommit = false;
  ops.refresh = "R1";
  CHECK(store.Replace(next, "R1") == ga::StoreCommit::Durable);
  CHECK(ops.access == "A2" && ops.refresh == "R2" && ops.expires == 222 && ops.proofKey == "K");
  ops.generation = 9;
  CHECK(store.Replace(next, "R2") == ga::StoreCommit::Superseded);
  ops.generation = 7;
  std::snprintf(next.access_token, sizeof next.access_token, "%s", std::string(1100, 'a').c_str());
  CHECK(store.Replace(next, "R2") == ga::StoreCommit::Failed);  // over GigaConfig's 1024
  std::snprintf(next.access_token, sizeof next.access_token, "A\"3");
  CHECK(store.Replace(next, "R2") == ga::StoreCommit::Failed);
}

TEST(store_erase_semantics) {
  FakeOps ops;
  gm::ConfigCredentialStore store(ops);
  store.Bind(7);
  CHECK(store.EraseIfCurrent("R-other") == ga::StoreCommit::Superseded && ops.erases == 0);
  ops.failErase = true;
  CHECK(store.EraseIfCurrent("R1") == ga::StoreCommit::Failed && ops.paired && ops.proofKey == "K");
  ops.failErase = false;
  CHECK(store.EraseIfCurrent("R1") == ga::StoreCommit::Durable && !ops.paired);
  CHECK(!store.StillBound());
}

TEST(store_with_credential_manager) {
  FakeOps ops;
  FakeHttp http;
  FakeClock clock;
  std::vector<uint8_t> buf(ga::kMaxResponseBytes);
  ga::VmApi api(http, buf.data(), buf.size());
  gm::ConfigCredentialStore store(ops);
  store.Bind(7);
  ga::CredentialManager creds(api, store, clock);
  REQUIRE(creds.SetDeviceId("homelink-0a0b0c"));
  ga::VmList *vms = new ga::VmList;
  // fetch_vms refused -> refresh (access leg) -> stored durably -> fetch_vms.
  http.replies.push_back({401, "{}"});
  http.replies.push_back({200, TokenJson("A2", "R2")});
  http.replies.push_back({200, kVms});
  ga::CredentialOutcome o = creds.BeginFetchVms(vms);
  for (int i = 0; i < 20 && o == ga::CredentialOutcome::InProgress; ++i) {
    if (clock.mono < creds.next_due_ms()) clock.mono = creds.next_due_ms();
    o = creds.Poll();
  }
  CHECK(o == ga::CredentialOutcome::Ready);
  CHECK(ops.access == "A2" && ops.refresh == "R2" && ops.proofKey == "K");
  REQUIRE(vms->count == 1);
  char id[ga::kVmIdCap];
  const char *token = nullptr;
  CHECK(ga::VmConnectParams(*ga::FindDefaultVm(*vms), id, sizeof id, &token));
  CHECK(std::strcmp(id, "vm0") == 0 && std::strcmp(token, "vmtok0") == 0);
  // The store fails: the old pair (and K) stay exactly as they were.
  ops.failCommit = true;
  http.replies.push_back({200, TokenJson("A3", "R3")});
  o = creds.BeginEnsure(true, false);
  for (int i = 0; i < 20 && o == ga::CredentialOutcome::InProgress; ++i) {
    if (clock.mono < creds.next_due_ms()) clock.mono = creds.next_due_ms();
    o = creds.Poll();
  }
  CHECK(o == ga::CredentialOutcome::StoreFailed);
  CHECK(ops.access == "A2" && ops.refresh == "R2" && ops.proofKey == "K");
  // Revocation (401 on both refresh legs) erases only this binding's pair.
  ops.failCommit = false;
  http.replies.push_back({401, "{}"});
  http.replies.push_back({401, "{}"});
  o = creds.BeginEnsure(true, false);
  for (int i = 0; i < 20 && o == ga::CredentialOutcome::InProgress; ++i) {
    if (clock.mono < creds.next_due_ms()) clock.mono = creds.next_due_ms();
    o = creds.Poll();
  }
  CHECK(o == ga::CredentialOutcome::Revoked);
  CHECK(!ops.paired && ops.access.empty() && ops.generation == 8);
  ga::Wipe(*vms);
  delete vms;
  for (const std::string &u : http.urls) CHECK(u.rfind("https://api.muse.ai/", 0) == 0);
}

// ---- Control runtime ---------------------------------------------------------------------

struct Runtime {
  std::vector<char> reg = std::vector<char>(ga::kRegisterMaxBytes + 1);
  std::vector<char> scratch = std::vector<char>(gm::kControlScratchCap);
  std::vector<size_t> ring = std::vector<size_t>(gm::ControlRuntime::RingBytes(gm::kResultSlotCap, 2) / sizeof(size_t) + 1);
  gm::ControlRuntime rt;
  gm::EventLog events;
  gm::HealthSnapshot health;
  Runtime() {
    gm::ControlRuntime::Buffers b;
    b.register_json = reg.data();
    b.register_cap = reg.size();
    b.scratch = scratch.data();
    b.scratch_cap = scratch.size();
    b.results = reinterpret_cast<uint8_t *>(ring.data());
    b.result_slot_cap = gm::kResultSlotCap;
    b.result_slots = 2;
    ok = rt.Init(b);
    health.uptime_s = 42;
    health.wifi_connected = true;
    health.rssi_known = true;
    health.rssi_dbm = -61;
    health.link_established = true;
    health.registered = true;
    health.version = "0.1.0";
    events.Add(3, "wifi_connected", nullptr, 0);
    events.Add(9, "link_closed", "rx_idle_timeout", 0);
    health.events = &events;
  }
  bool ok{false};
  std::string Register(uint32_t caps) {
    uint8_t rnd[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    gm::RegisterIdentity who{"homelink-0a0b0c", "MuseGadget-GIGA-0A0B0C", "0.1.0"};
    if (rt.BuildRegister(who, caps, rnd) != ga::RegisterError::None) return "";
    std::string s(rt.register_json(), rt.register_len());
    rt.NoteRegisterSent();
    return s;
  }
  gm::InboundResult In(const std::string &json) { return rt.Handle(json.data(), json.size(), health); }
  std::string Pop() {
    const uint8_t *p = nullptr;
    size_t n = 0;
    if (!rt.FrontResult(&p, &n)) return "";
    std::string s(reinterpret_cast<const char *>(p), n);
    rt.PopResult();
    return s;
  }
};

static std::string RegisterId(const std::string &json) {
  cJSON *root = cJSON_Parse(json.c_str());
  std::string id;
  const cJSON *i = cJSON_GetObjectItem(root, "id");
  if (cJSON_IsString(i)) id = i->valuestring;
  cJSON_Delete(root);
  return id;
}

TEST(register_advertises_only_real_capabilities) {
  Runtime r;
  REQUIRE(r.ok);
  std::string json = r.Register(gm::kCapAvatarPose);
  REQUIRE(!json.empty());
  CHECK(json.find("\"device.health\"") != std::string::npos);
  CHECK(json.find("\"device.guide\"") != std::string::npos);
  CHECK(json.find("\"avatar.pose\"") != std::string::npos);
  CHECK(json.find("avatar.refresh") == std::string::npos);  // no avatar client installed
  for (const char *never : {"audio", "camera", "ota", "tunnel", "network_ssid", "wakeword", "\"mic"}) {
    CHECK(json.find(never) == std::string::npos);
  }
  CHECK(json.find("\"platform\":\"arduino\"") != std::string::npos);
  CHECK(json.find("\"model_id\":\"muse-gadget-arduino-giga-r1\"") != std::string::npos);
  CHECK(r.rt.register_state() == gm::RegisterState::Sent);
  CHECK(r.rt.register_len() == 0);  // the buffer is wiped once LinkCore copied it
  Runtime r2;
  std::string with = r2.Register(gm::kCapAvatarPose | gm::kCapAvatarRefresh);
  CHECK(with.find("\"avatar.refresh\"") != std::string::npos);
}

TEST(register_reply_gates_heartbeat_and_requests) {
  Runtime r;
  std::string id = RegisterId(r.Register(0));
  REQUIRE(!id.empty());
  CHECK(!r.rt.RequestsAllowed() && !r.rt.HeartbeatDue(0));
  gm::InboundResult in = r.In("{\"type\":\"res\",\"id\":\"other\",\"result\":{\"status\":\"registered\"}}");
  CHECK(!in.register_reply);
  in = r.In("{\"type\":\"res\",\"id\":\"" + id + "\",\"result\":{\"status\":\"registered\"}}");
  CHECK(in.register_reply && in.reply == ga::RegisterReply::Registered);
  CHECK(r.rt.RequestsAllowed() && r.rt.HeartbeatDue(5000));
  r.rt.NoteHeartbeatSent(5000);
  CHECK(!r.rt.HeartbeatDue(5000 + gm::kHeartbeatIntervalMs - 1));
  CHECK(r.rt.HeartbeatDue(5000 + gm::kHeartbeatIntervalMs));
  // A second reply with the same id is not a register reply any more.
  in = r.In("{\"type\":\"res\",\"id\":\"" + id + "\",\"error\":{\"message\":\"x\"}}");
  CHECK(!in.register_reply && r.rt.register_state() == gm::RegisterState::Registered);

  Runtime a;
  id = RegisterId(a.Register(0));
  in = a.In("{\"type\":\"res\",\"id\":\"" + id + "\",\"result\":{\"status\":\"pending\"}}");
  CHECK(in.reply == ga::RegisterReply::AcceptedNotRegistered && a.rt.RequestsAllowed() && !a.rt.HeartbeatDue(1));

  Runtime j;
  id = RegisterId(j.Register(0));
  in = j.In("{\"type\":\"res\",\"id\":\"" + id + "\",\"error\":{\"code\":\"denied\"}}");
  CHECK(in.reply == ga::RegisterReply::Rejected && !j.rt.RequestsAllowed());
  j.rt.Reset();
  CHECK(j.rt.register_state() == gm::RegisterState::None);
}

TEST(invoke_health_and_guide) {
  Runtime r;
  r.Register(gm::kCapAvatarPose);
  gm::InboundResult in = r.In("{\"method\":\"link.invoke\",\"id\":\"req-1\",\"command\":\"device.health\",\"params\":{}}");
  CHECK(in.invoke && !in.dropped && in.pending.kind == gm::PendingCommand::Kind::None);
  std::string res = r.Pop();
  cJSON *root = cJSON_Parse(res.c_str());
  REQUIRE(root != nullptr);
  CHECK(std::strcmp(cJSON_GetObjectItem(root, "method")->valuestring, "link.result") == 0);
  CHECK(std::strcmp(cJSON_GetObjectItem(root, "id")->valuestring, "req-1") == 0);
  CHECK(cJSON_IsTrue(cJSON_GetObjectItem(root, "ok")));
  const cJSON *payload = cJSON_GetObjectItem(root, "payload");
  const cJSON *metrics = cJSON_GetObjectItem(payload, "metrics");
  CHECK(cJSON_IsNull(cJSON_GetObjectItem(metrics, "battery_pct")));
  CHECK(cJSON_IsNull(cJSON_GetObjectItem(metrics, "battery_mv")));
  CHECK(cJSON_IsNull(cJSON_GetObjectItem(metrics, "charging")));
  CHECK(cJSON_IsNull(cJSON_GetObjectItem(metrics, "usb_power")));
  const cJSON *conn = cJSON_GetObjectItem(payload, "connectivity");
  CHECK(cJSON_IsTrue(cJSON_GetObjectItem(conn, "wifi_connected")));
  CHECK(cJSON_GetObjectItem(conn, "wifi_rssi_dbm")->valuedouble == -61);
  CHECK(cJSON_IsTrue(cJSON_GetObjectItem(conn, "sdk_link")));
  CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(payload, "connectivity_events")) == 2);
  CHECK(res.find("ssid") == std::string::npos);
  cJSON_Delete(root);

  in = r.In("{\"method\":\"link.invoke\",\"id\":\"req-2\",\"command\":\"device.guide\"}");
  res = r.Pop();
  root = cJSON_Parse(res.c_str());
  REQUIRE(root != nullptr);
  payload = cJSON_GetObjectItem(root, "payload");
  CHECK(std::strcmp(cJSON_GetObjectItem(payload, "format")->valuestring, "markdown") == 0);
  CHECK(std::strstr(cJSON_GetObjectItem(payload, "guide")->valuestring, "GIGA R1") != nullptr);
  cJSON_Delete(root);
}

TEST(invoke_errors_are_explicit) {
  Runtime r;
  r.Register(gm::kCapAvatarPose);
  r.In("{\"method\":\"link.invoke\",\"id\":\"a\",\"command\":\"camera.snap<script>\"}");
  std::string res = r.Pop();
  CHECK(res.find("\"ok\":false") != std::string::npos);
  CHECK(res.find("unsupported command: camera.snap?script?") != std::string::npos);
  r.In("{\"method\":\"link.invoke\",\"id\":\"b\",\"command\":\"avatar.refresh\"}");  // not registered
  CHECK(r.Pop().find("unsupported command: avatar.refresh") != std::string::npos);
  r.In("{\"method\":\"link.invoke\",\"id\":\"c\",\"command\":\"avatar.pose\",\"params\":{\"pose\":\"dance\"}}");
  CHECK(r.Pop().find("pose must be one of") != std::string::npos);
  gm::InboundResult in = r.In("{\"method\":\"link.invoke\",\"command\":\"device.health\"}");
  CHECK(in.dropped);
  in = r.In("{\"method\":\"link.invoke\",\"id\":\"has space\",\"command\":\"device.health\"}");
  CHECK(in.dropped && r.Pop().empty());
  CHECK(!r.In("not json").invoke);
  CHECK(!r.In("{\"method\":\"link.other\",\"id\":\"x\"}").invoke);
}

TEST(invoke_pending_pose_and_refresh) {
  Runtime r;
  r.Register(gm::kCapAvatarPose | gm::kCapAvatarRefresh);
  gm::InboundResult in =
      r.In("{\"method\":\"link.invoke\",\"id\":\"p1\",\"command\":\"avatar.pose\",\"params\":{\"pose\":\"happy\"}}");
  CHECK(in.pending.kind == gm::PendingCommand::Kind::AvatarPose && in.pending.pose == gm::Pose::Happy);
  CHECK(std::strcmp(in.pending.id, "p1") == 0 && r.Pop().empty());
  CHECK(r.rt.Complete(in.pending, true, "{\"pose\":\"happy\",\"queued\":true}", nullptr));
  std::string res = r.Pop();
  CHECK(res.find("\"id\":\"p1\"") != std::string::npos && res.find("\"ok\":true") != std::string::npos);
  in = r.In("{\"method\":\"link.invoke\",\"id\":\"r1\",\"command\":\"avatar.refresh\"}");
  CHECK(in.pending.kind == gm::PendingCommand::Kind::AvatarRefresh);
  CHECK(r.rt.Complete(in.pending, false, nullptr, "avatar refresh could not be queued"));
  res = r.Pop();
  CHECK(res.find("\"ok\":false") != std::string::npos && res.find("could not be queued") != std::string::npos);
}

TEST(result_queue_is_bounded) {
  Runtime r;  // two result slots
  r.Register(0);
  r.In("{\"method\":\"link.invoke\",\"id\":\"1\",\"command\":\"device.guide\"}");
  r.In("{\"method\":\"link.invoke\",\"id\":\"2\",\"command\":\"device.guide\"}");
  CHECK(r.rt.ResultSpace() == 0);
  gm::InboundResult in = r.In("{\"method\":\"link.invoke\",\"id\":\"3\",\"command\":\"device.guide\"}");
  CHECK(in.dropped && r.rt.results_dropped() == 1);
  CHECK(r.Pop().find("\"id\":\"1\"") != std::string::npos);
  CHECK(r.Pop().find("\"id\":\"2\"") != std::string::npos);
  CHECK(r.Pop().empty());
}

TEST(server_unpair_event) {
  Runtime r;
  r.Register(0);
  CHECK(r.In("{\"type\":\"event\",\"event\":\"link.unpaired\"}").unpaired);
  CHECK(r.In("{\"type\":\"event\",\"event\":\"node.unpaired\"}").unpaired);
  CHECK(!r.In("{\"type\":\"event\",\"event\":\"other\"}").unpaired);
}

// ---- Bridge ------------------------------------------------------------------------------

TEST(bridge_request_rules) {
  gm::GadgetRequest r;
  r.path = gm::kGadgetIdentityPath;
  r.max_body = 8192;
  CHECK(gm::ValidateGadgetRequest(r) == gm::BridgeError::None);
  r.max_body = 8193;
  CHECK(gm::ValidateGadgetRequest(r) == gm::BridgeError::InvalidRequest);
  r.max_body = 100;
  r.range = "bytes=0-99";
  CHECK(gm::ValidateGadgetRequest(r) == gm::BridgeError::InvalidRequest);  // no Range on identity
  r.path = "/api/gadget/identity/avatar?file=light&v=1";
  r.range = "bytes=0-4095";
  r.max_body = 4096;
  CHECK(gm::ValidateGadgetRequest(r) == gm::BridgeError::None);
  r.range = "bytes=0-4096";
  CHECK(gm::ValidateGadgetRequest(r) == gm::BridgeError::InvalidRequest);
  r.range = "bytes=100-99";
  CHECK(gm::ValidateGadgetRequest(r) == gm::BridgeError::InvalidRequest);
  r.range = "bytes=4096-8191";
  CHECK(gm::ValidateGadgetRequest(r) == gm::BridgeError::None);
  r.range = "bytes=0-9";
  CHECK(gm::ValidateGadgetRequest(r) == gm::BridgeError::InvalidRequest);  // max_body > range
  r.max_body = 10;
  CHECK(gm::ValidateGadgetRequest(r) == gm::BridgeError::None);
  r.range = nullptr;
  CHECK(gm::ValidateGadgetRequest(r) == gm::BridgeError::InvalidRequest);
  r.range = "bytes=0-9";
  for (const char *bad : {"/api/gadget/identity/avatar?", "/api/daemon/identity", "/identity", "/api/gadget/identity/avatar?a b",
                          "/api/gadget/identity/avatar?a#b", "/api/gadget/identity/avatar?a\"b", "/api/gadget/identityX"}) {
    r.path = bad;
    CHECK(gm::ValidateGadgetRequest(r) == gm::BridgeError::InvalidRequest);
  }
  r.path = "/api/gadget/identity/avatar?x";
  r.timeout_ms = 0;
  CHECK(gm::ValidateGadgetRequest(r) == gm::BridgeError::InvalidRequest);
  r.timeout_ms = gm::kGadgetTimeoutMaxMs + 1;
  CHECK(gm::ValidateGadgetRequest(r) == gm::BridgeError::InvalidRequest);
}

static gl::RequestEvent Ev(gl::RequestEventKind k, const char *data = "", int32_t status = 0,
                           gl::RequestEnd end = gl::RequestEnd::Complete) {
  gl::RequestEvent e;
  e.kind = k;
  e.status = status;
  e.data = nc::ConstByteSpan(reinterpret_cast<const uint8_t *>(data), std::strlen(data));
  e.end = end;
  return e;
}

TEST(bridge_accumulator) {
  uint8_t buf[8];
  gm::BridgeAccumulator a;
  a.Begin(buf, sizeof buf);
  gm::BridgeAccumulator::Callback(&a, Ev(gl::RequestEventKind::Head, "RIFF", 206));
  gm::BridgeAccumulator::Callback(&a, Ev(gl::RequestEventKind::Body, "WEBP"));
  CHECK(!a.done());
  gm::BridgeAccumulator::Callback(&a, Ev(gl::RequestEventKind::Done));
  CHECK(a.done() && a.error() == gm::BridgeError::None && a.status() == 206 && a.length() == 8);
  CHECK(std::memcmp(buf, "RIFFWEBP", 8) == 0);

  a.Begin(buf, sizeof buf);
  a.OnEvent(Ev(gl::RequestEventKind::Head, "123456", 200));
  a.OnEvent(Ev(gl::RequestEventKind::Body, "789"));
  a.OnEvent(Ev(gl::RequestEventKind::Done));
  CHECK(a.error() == gm::BridgeError::TooLarge && a.length() == 0);

  const struct { gl::RequestEnd end; gm::BridgeError want; } ends[] = {
      {gl::RequestEnd::ResetByPeer, gm::BridgeError::Reset}, {gl::RequestEnd::Timeout, gm::BridgeError::Timeout},
      {gl::RequestEnd::TooLarge, gm::BridgeError::TooLarge}, {gl::RequestEnd::ProtocolError, gm::BridgeError::ProtocolError},
      {gl::RequestEnd::SessionClosed, gm::BridgeError::SessionClosed}};
  for (const auto &c : ends) {
    a.Begin(buf, sizeof buf);
    a.OnEvent(Ev(gl::RequestEventKind::Head, "ab", 200));
    a.OnEvent(Ev(gl::RequestEventKind::Done, "", 0, c.end));
    CHECK(a.error() == c.want && a.length() == 0 && buf[0] == 0);
  }
  a.Begin(buf, sizeof buf);
  a.OnEvent(Ev(gl::RequestEventKind::Done));  // Done without a head
  CHECK(a.error() == gm::BridgeError::ProtocolError);
  a.OnEvent(Ev(gl::RequestEventKind::Head, "late", 200));  // nothing after Done
  CHECK(a.length() == 0);
}

// ---- Misc --------------------------------------------------------------------------------

TEST(message_ring) {
  std::vector<size_t> mem(64);
  gm::MessageRing ring;
  REQUIRE(ring.Init(reinterpret_cast<uint8_t *>(mem.data()), 16, 3));
  CHECK(ring.Push(reinterpret_cast<const uint8_t *>("a"), 1));
  CHECK(ring.Push(reinterpret_cast<const uint8_t *>("bb"), 2));
  CHECK(!ring.Push(reinterpret_cast<const uint8_t *>("0123456789abcdefX"), 17));
  CHECK(ring.Push(reinterpret_cast<const uint8_t *>("ccc"), 3));
  CHECK(!ring.Push(reinterpret_cast<const uint8_t *>("d"), 1) && ring.free_slots() == 0);
  const uint8_t *p;
  size_t n;
  CHECK(ring.Front(&p, &n) && n == 1 && p[0] == 'a');
  ring.Pop();
  CHECK(ring.Push(reinterpret_cast<const uint8_t *>("dddd"), 4));
  for (const char *want : {"bb", "ccc", "dddd"}) {
    CHECK(ring.Front(&p, &n) && std::string(reinterpret_cast<const char *>(p), n) == want);
    ring.Pop();
  }
  CHECK(!ring.Front(&p, &n));
  CHECK(!ring.Init(reinterpret_cast<uint8_t *>(mem.data()) + 1, 16, 3));  // misaligned
}

TEST(backoff_policy) {
  gm::ReconnectBackoff b;
  const uint32_t want[] = {1000, 2000, 4000, 8000, 15000, 15000};
  for (uint32_t w : want) CHECK(b.Next(gm::ReconnectBackoff::Kind::Network, 0) == w);
  uint32_t d = b.Next(gm::ReconnectBackoff::Kind::Auth, 1000);
  CHECK(d >= 60000 && d <= 60250);
  b.Reset();
  d = b.Next(gm::ReconnectBackoff::Kind::Network, 0xffffffffu);
  CHECK(d >= 1000 && d <= 1250);
}

TEST(event_log_wraps) {
  gm::EventLog log;
  for (int i = 0; i < 11; ++i) log.Add(static_cast<uint64_t>(i), "e", nullptr, i);
  CHECK(log.size() == gm::EventLog::kCapacity);
  CHECK(log.at(0).code == 3 && log.at(gm::EventLog::kCapacity - 1).code == 10);
}

TEST(pose_names) {
  gm::Pose p;
  CHECK(gm::ParsePose("speaking", &p) && p == gm::Pose::Speaking);
  CHECK(!gm::ParsePose("Speaking", &p) && !gm::ParsePose("", &p) && !gm::ParsePose(nullptr, &p));
}


// ---- Avatar sync (real client + SDK WebP decoder, synthetic transport) ---------------------

#ifndef GIGA_TEST_FIXTURES
#error "GIGA_TEST_FIXTURES must name tests/avatar/fixtures"
#endif

static std::vector<uint8_t> Fixture(const char *name) {
  std::ifstream f(std::string(GIGA_TEST_FIXTURES) + "/" + name, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

static const char kStill[] = "/api/gadget/identity/avatar?appearance=light&kind=still&v=1";

static std::string Identity(const char *revision) {
  return std::string("{\"ok\":true,\"result\":{\"updated_ms\":") + revision +
         ",\"avatar\":{\"image\":{\"light\":\"" + kStill + "\"}}}}";
}

struct ScriptTransport final : av::Transport {
  struct Req { uint64_t id; std::string path, range; size_t max; };
  av::Client *client{nullptr};
  std::string identity = Identity("1700000000000");
  std::vector<uint8_t> file;
  int fileStatus{206};
  bool hold{false};  // keep requests open (not answered by Pump)
  std::deque<Req> open;
  std::vector<std::string> paths;
  uint64_t next{1};
  int cancels{0};
  av::OpenResult Open(const char *path, const av::HeaderField *h, size_t n, size_t maxBody) override {
    Req r{next++, path, "", maxBody};
    for (size_t i = 0; i < n; ++i) {
      if (std::string(h[i].name, h[i].name_len) == "Range") r.range.assign(h[i].value, h[i].value_len);
    }
    paths.push_back(r.path);
    open.push_back(r);
    return {av::OpenStatus::Opened, r.id};
  }
  void Cancel(uint64_t id) override {
    ++cancels;
    open.erase(std::remove_if(open.begin(), open.end(), [&](const Req &r) { return r.id == id; }), open.end());
  }
  // Answers every open request (as LinkCore events would arrive in Poll()).
  void Pump() {
    if (hold) return;
    while (!open.empty()) {
      Req r = open.front();
      open.pop_front();
      if (r.path == gm::kGadgetIdentityPath) {
        client->OnHead(r.id, 200, nullptr, 0, reinterpret_cast<const uint8_t *>(identity.data()), identity.size());
        client->OnEnd(r.id, av::EndReason::Complete);
        continue;
      }
      if (fileStatus != 206) {
        client->OnHead(r.id, fileStatus, nullptr, 0, nullptr, 0);
        client->OnEnd(r.id, av::EndReason::Complete);
        continue;
      }
      unsigned long a = 0, b = 0;
      if (std::sscanf(r.range.c_str(), "bytes=%lu-%lu", &a, &b) != 2 || a >= file.size()) {
        client->OnHead(r.id, 416, nullptr, 0, nullptr, 0);
        client->OnEnd(r.id, av::EndReason::Complete);
        continue;
      }
      if (b >= file.size()) b = file.size() - 1;
      char cr[96];
      std::snprintf(cr, sizeof cr, "bytes %lu-%lu/%zu", a, b, file.size());
      av::HeaderField hf{"Content-Range", 13, cr, std::strlen(cr)};
      client->OnHead(r.id, 206, &hf, 1, file.data() + a, b - a + 1);
      client->OnEnd(r.id, av::EndReason::Complete);
    }
  }
};

struct TestClock final : av::Clock {
  uint64_t now{5000};
  uint64_t NowMs() override { return now; }
};

struct TestGens final : av::Generations {
  uint32_t owner{1}, cred{1};
  uint32_t Owner() override { return owner; }
  uint32_t Credential() override { return cred; }
};

struct TestPublisher final : gm::AvatarPublisher {
  std::vector<const av::Image *> pins;  // the facade's pins, newest last
  int clears{0};
  bool refuse{false};
  int publishes{0};
  gm::AvatarSync *sync{nullptr};
  bool Publish(const av::Image &image) override {
    if (refuse) return false;
    ++publishes;
    // The facade replaces its current image: the old pin goes back.
    std::vector<const av::Image *> old;
    old.swap(pins);
    pins.push_back(&image);
    for (const av::Image *p : old) sync->Release(p);
    return true;
  }
  void Clear() override {
    ++clears;
    std::vector<const av::Image *> old;
    old.swap(pins);
    for (const av::Image *p : old) sync->Release(p);  // the facade's last reference dropped
  }
};

struct AvatarRig {
  std::vector<uint8_t> identityBuf = std::vector<uint8_t>(av::kIdentityMaxBytes);
  std::vector<uint8_t> chunkBuf = std::vector<uint8_t>(av::kChunkMaxBytes);
  ScriptTransport transport;
  TestClock clock;
  TestGens gens;
  TestPublisher publisher;
  av::Client client;
  gm::AvatarSync sync;
  explicit AvatarRig(const char *fixture = "noise_120x80.webp", bool matte = false)
      : client(transport, clock, gens, identityBuf.data(), identityBuf.size(), chunkBuf.data(), chunkBuf.size(),
               Limits(matte)),
        sync(client, gens, publisher) {
    transport.client = &client;
    transport.file = Fixture(fixture);
    publisher.sync = &sync;
  }
  static av::AvatarLimits Limits(bool matte) {
    av::AvatarLimits l;
    l.white_matte = matte;
    return l;
  }
  // Worker iterations: link events arrive, then avatar.Poll().
  av::SyncResult Run(int steps = 200) {
    for (int i = 0; i < steps; ++i) {
      transport.Pump();
      av::SyncResult r = sync.Poll(clock.now);
      if (r != av::SyncResult::None) return r;
    }
    return av::SyncResult::None;
  }
};

TEST(avatar_dormant_until_registration_answered) {
  AvatarRig rig;
  REQUIRE(rig.client.valid() && !rig.transport.file.empty());
  CHECK(!rig.sync.RequestRefresh());   // no registered session: nothing queued
  CHECK(rig.Run(20) == av::SyncResult::None);
  CHECK(rig.transport.paths.empty());  // not a single request before registration
}

TEST(avatar_sync_publishes_authenticated_image) {
  {
    AvatarRig rig;
    rig.sync.SetRequestsAllowed(true);
    CHECK(rig.Run() == av::SyncResult::Updated);
    REQUIRE(rig.publisher.pins.size() == 1);
    const av::Image *img = rig.publisher.pins[0];
    CHECK(img->width == 120 && img->height == 80 && img->pixels != nullptr && img->alpha == nullptr);
    CHECK(img->owner_generation == 1);
    CHECK(rig.transport.paths.front() == gm::kGadgetIdentityPath);
    for (size_t i = 1; i < rig.transport.paths.size(); ++i) CHECK(rig.transport.paths[i] == kStill);
    gm::AvatarSyncStatus st = rig.sync.status();
    CHECK(st.published && st.publishes == 1 && st.width == 120 && st.completions == 1);
    CHECK(rig.sync.outstanding_pins() == 1);
    // Same identity revision later: identity request only, nothing republished.
    size_t before = rig.transport.paths.size();
    CHECK(rig.sync.RequestRefresh());
    CHECK(rig.Run() == av::SyncResult::UpToDate);
    CHECK(rig.transport.paths.size() == before + 1 && rig.publisher.publishes == 1);
    rig.publisher.Clear();  // facade drops its pin
    CHECK(rig.sync.outstanding_pins() == 0);
  }
  CHECK(giga_avatar_backing_live_blocks() == 0);  // every pin and block returned
}

TEST(avatar_voice_pause_defers_without_extra_sync) {
  AvatarRig rig;
  rig.sync.SetRequestsAllowed(true);
  CHECK(rig.Run() == av::SyncResult::Updated);
  const size_t n = rig.transport.paths.size();
  // A voice turn pauses new starts and ends: no new identity request.
  for (int turn = 0; turn < 3; ++turn) {
    rig.sync.SetStartsPaused(true);
    rig.clock.now += 1000;
    CHECK(rig.Run(5) == av::SyncResult::None);
    rig.sync.SetStartsPaused(false);
    CHECK(rig.Run(5) == av::SyncResult::None);
  }
  CHECK(rig.transport.paths.size() == n);
  // The periodic refresh falling due during a pause waits for its end, once.
  rig.sync.SetStartsPaused(true);
  rig.clock.now += gm::kAvatarRefreshIntervalMs;
  CHECK(rig.Run(5) == av::SyncResult::None && rig.transport.paths.size() == n);
  rig.sync.SetStartsPaused(false);
  CHECK(rig.Run() == av::SyncResult::UpToDate && rig.transport.paths.size() == n + 1);
  CHECK(rig.Run(5) == av::SyncResult::None && rig.transport.paths.size() == n + 1);
  // A refresh asked during a pause is kept, then served.
  rig.sync.SetStartsPaused(true);
  CHECK(rig.sync.RequestRefresh());
  CHECK(rig.Run(5) == av::SyncResult::None && rig.transport.paths.size() == n + 1);
  rig.sync.SetStartsPaused(false);
  CHECK(rig.Run() == av::SyncResult::UpToDate && rig.transport.paths.size() == n + 2);
  rig.publisher.Clear();
}

TEST(avatar_periodic_refresh_only_while_allowed) {
  AvatarRig rig;
  rig.sync.SetRequestsAllowed(true);
  CHECK(rig.Run() == av::SyncResult::Updated);
  size_t n = rig.transport.paths.size();
  rig.clock.now += gm::kAvatarRefreshIntervalMs - 1;
  CHECK(rig.Run(5) == av::SyncResult::None && rig.transport.paths.size() == n);
  rig.sync.SetRequestsAllowed(false);   // session down
  rig.clock.now += 10;
  CHECK(rig.Run(5) == av::SyncResult::None && rig.transport.paths.size() == n);
  rig.sync.SetRequestsAllowed(true);    // a new registered session checks once
  CHECK(rig.Run() == av::SyncResult::UpToDate);
  rig.clock.now += gm::kAvatarRefreshIntervalMs;
  CHECK(rig.Run() == av::SyncResult::UpToDate);
  CHECK(rig.transport.paths.size() == n + 2);
  rig.publisher.Clear();
}

TEST(avatar_failure_keeps_last_good) {
  AvatarRig rig;
  rig.sync.SetRequestsAllowed(true);
  CHECK(rig.Run() == av::SyncResult::Updated);
  rig.transport.identity = Identity("1700000000001");  // a new revision...
  rig.transport.fileStatus = 404;                      // ...whose file fails
  CHECK(rig.sync.RequestRefresh());
  CHECK(rig.Run() == av::SyncResult::HttpError);
  CHECK(rig.publisher.pins.size() == 1 && rig.publisher.clears == 0 && rig.sync.status().published);
  CHECK(rig.sync.status().http_status == 404);
  rig.publisher.Clear();
}

TEST(avatar_owner_change_clears_immediately) {
  {
    AvatarRig rig;
    rig.sync.SetRequestsAllowed(true);
    CHECK(rig.Run() == av::SyncResult::Updated);
    rig.gens.owner = 2;  // pairing/account/VM changed (seen before the worker reacts)
    CHECK(rig.sync.Poll(rig.clock.now) == av::SyncResult::None);
    CHECK(rig.publisher.clears == 1 && rig.publisher.pins.empty() && !rig.sync.status().published);
    CHECK(rig.client.Acquire() == nullptr);
    rig.sync.OwnerChanged();
    CHECK(rig.sync.outstanding_pins() == 0);
  }
  CHECK(giga_avatar_backing_live_blocks() == 0);
}

TEST(avatar_owner_change_mid_download_publishes_nothing) {
  AvatarRig rig;
  rig.sync.SetRequestsAllowed(true);
  // Run until two file chunks were asked for, then leave the second open.
  for (int i = 0; i < 50 && rig.transport.paths.size() < 3; ++i) {
    rig.transport.Pump();
    CHECK(rig.sync.Poll(rig.clock.now) == av::SyncResult::None);
  }
  REQUIRE(rig.transport.paths.size() == 3 && rig.transport.open.size() == 1);
  rig.transport.hold = true;
  rig.gens.owner = 3;
  CHECK(rig.Run(5) == av::SyncResult::OwnerChanged);
  CHECK(rig.transport.cancels >= 1 && rig.publisher.publishes == 0);
  CHECK(giga_avatar_backing_live_blocks() == 0);
}

TEST(avatar_credential_rotation_cancels_download_keeps_image) {
  AvatarRig rig;
  rig.sync.SetRequestsAllowed(true);
  CHECK(rig.Run() == av::SyncResult::Updated);
  rig.transport.identity = Identity("1700000000002");
  CHECK(rig.sync.RequestRefresh());
  rig.transport.hold = true;
  CHECK(rig.sync.Poll(rig.clock.now) == av::SyncResult::None);
  rig.gens.cred = 2;
  CHECK(rig.Run(5) == av::SyncResult::Cancelled);
  CHECK(rig.publisher.pins.size() == 1 && rig.publisher.clears == 0);
  rig.publisher.Clear();
}

TEST(avatar_publisher_refusal_returns_pin) {
  {
    AvatarRig rig;
    rig.publisher.refuse = true;
    rig.sync.SetRequestsAllowed(true);
    CHECK(rig.Run() == av::SyncResult::Updated);
    CHECK(rig.sync.outstanding_pins() == 0 && !rig.sync.status().published);
    CHECK(rig.sync.status().publish_failures == 1);
    rig.sync.OwnerChanged();
  }
  CHECK(giga_avatar_backing_live_blocks() == 0);
}

TEST(avatar_white_matte_gives_alpha) {
  AvatarRig rig("white_bg_96.webp", /*matte=*/true);
  REQUIRE(!rig.transport.file.empty());
  rig.sync.SetRequestsAllowed(true);
  CHECK(rig.Run() == av::SyncResult::Updated);
  REQUIRE(rig.publisher.pins.size() == 1);
  CHECK(rig.publisher.pins[0]->alpha != nullptr && rig.sync.status().has_alpha);
  rig.publisher.Clear();
}

// ---- Review fixes: control queue, heap budget, credential limits --------------------------

static std::string Invoke(const std::string &id, const char *command = "device.guide") {
  return "{\"method\":\"link.invoke\",\"id\":\"" + id + "\",\"command\":\"" + command + "\"}";
}

struct Gate {
  std::vector<size_t> mem;
  gm::InboundGate gate;
  explicit Gate(size_t slotCap = 32768, size_t slots = 4)
      : mem(gm::ControlRuntime::RingBytes(slotCap, slots) / sizeof(size_t) + 1) {
    ok = gate.Init(reinterpret_cast<uint8_t *>(mem.data()), slotCap, slots);
  }
  void Feed(const std::string &m) { gate.OnMessage(reinterpret_cast<const uint8_t *>(m.data()), m.size()); }
  bool ok{false};
};

TEST(inbound_slot_holds_a_full_control_rx_message) {
  Gate g;
  REQUIRE(g.ok);
  std::string pad(32768 - 64, 'x');
  std::string big = "{\"method\":\"link.invoke\",\"id\":\"big\",\"command\":\"device.guide\",\"p\":\"" + pad + "\"}";
  big = big.substr(0, 32768 - 2) + "\"}";
  REQUIRE(big.size() == 32768);
  g.Feed(big);
  CHECK(!g.gate.MustClose() && g.gate.ring().count() == 1);
  const uint8_t *p;
  size_t n;
  CHECK(g.gate.ring().Front(&p, &n) && n == 32768);
  g.Feed(std::string(32769, 'y'));  // longer than control_rx: LinkCore never delivers this; fail closed
  CHECK(g.gate.MustClose() && std::strcmp(g.gate.close_reason(), "control_message_too_large") == 0);
}

TEST(inbound_burst_gets_correlated_busy_errors) {
  Gate g;
  for (int i = 0; i < 4; ++i) g.Feed(Invoke("q" + std::to_string(i)));
  CHECK(g.gate.ring().free_slots() == 0 && !g.gate.MustClose());
  g.Feed(Invoke("fifth"));  // the review's case: answered, not dropped
  CHECK(!g.gate.MustClose() && g.gate.busy_pending() == 1);
  Runtime r;
  r.Register(0);
  char id[129];
  REQUIRE(g.gate.PopBusyId(id, sizeof id));
  CHECK(std::strcmp(id, "fifth") == 0);
  CHECK(r.rt.Reject(id, "device control queue full; retry the command"));
  std::string res = r.Pop();
  CHECK(res.find("\"id\":\"fifth\"") != std::string::npos && res.find("\"ok\":false") != std::string::npos);
  CHECK(res.find("queue full") != std::string::npos);
  CHECK(!r.rt.Reject("bad id", "x"));  // an id the result builder refuses
  for (int i = 0; i < 8; ++i) g.Feed(Invoke("b" + std::to_string(i)));
  CHECK(g.gate.busy_pending() == 8 && !g.gate.MustClose());
  g.Feed(Invoke("overflow"));  // no room for its busy reply: the session ends explicitly
  CHECK(g.gate.MustClose() && std::strcmp(g.gate.close_reason(), "control_queue_overflow") == 0);
  CHECK(g.gate.overflow_closes() == 1);
  g.gate.Clear();
  CHECK(!g.gate.MustClose() && g.gate.busy_pending() == 0 && g.gate.ring().count() == 0);
}

TEST(inbound_full_queue_never_drops_non_invokes_silently) {
  Gate g;
  for (int i = 0; i < 4; ++i) g.Feed(Invoke("q" + std::to_string(i)));
  g.Feed("{\"type\":\"event\",\"event\":\"link.unpaired\"}");
  CHECK(g.gate.MustClose());
  Gate h;
  for (int i = 0; i < 4; ++i) h.Feed(Invoke("q" + std::to_string(i)));
  h.Feed("{\"method\":\"link.invoke\",\"command\":\"device.guide\"}");  // no id to answer
  CHECK(h.gate.MustClose());
  Gate k;
  k.gate.NoteSkipped(0);
  CHECK(!k.gate.MustClose());
  k.gate.NoteSkipped(1);  // LinkCore skipped a message longer than control_rx
  CHECK(k.gate.MustClose() && std::strcmp(k.gate.close_reason(), "control_message_too_large") == 0);
}

TEST(extract_invoke_id) {
  char id[129];
  std::string m = Invoke("abc-123");
  CHECK(gm::ExtractInvokeId(m.data(), m.size(), id, sizeof id) && std::strcmp(id, "abc-123") == 0);
  for (const char *bad : {"{\"method\":\"link.result\",\"id\":\"x\"}", "{\"method\":\"link.invoke\",\"id\":7}",
                          "{\"method\":\"link.invoke\",\"id\":\"a b\"}", "not json", "{\"method\":\"link.invoke\"}"}) {
    CHECK(!gm::ExtractInvokeId(bad, std::strlen(bad), id, sizeof id));
  }
  std::string longId = Invoke(std::string(129, 'i'));
  CHECK(!gm::ExtractInvokeId(longId.data(), longId.size(), id, sizeof id));
}

TEST(heap_budget_gates) {
  gm::HeapSnapshot h;
  h.reserved = 400000;
  h.current = 200000;
  h.overhead = 1000;
  h.allocations = 100;
  CHECK(gm::HeapFreeEstimate(h) == 400000 - 200000 - 1000 - 800);
  h.current = 400000;
  CHECK(gm::HeapFreeEstimate(h) == 0);  // never underflows
  CHECK(!gm::TlsHeapAdmit(gm::kTlsHeapMinFree - 1) && gm::TlsHeapAdmit(gm::kTlsHeapMinFree));
  CHECK(!gm::CaParseAdmit(gm::kTlsHeapMinFree + gm::kCaParseFloor - 1, 0));
  CHECK(gm::CaParseAdmit(gm::kTlsHeapMinFree + gm::kCaParseFloor, 0));
  // Once measured (e.g. ~200 KiB for the bundle), the measured size gates.
  CHECK(!gm::CaParseAdmit(gm::kTlsHeapMinFree + 200000 - 1, 200000));
  CHECK(gm::CaParseAdmit(gm::kTlsHeapMinFree + 200000, 200000));
}

TEST(store_token_length_boundaries) {
  FakeOps ops;
  gm::ConfigCredentialStore store(ops);
  store.Bind(7);
  ops.refresh = std::string(2047, 'r');
  ops.access = std::string(1024, 'a');
  ga::StoredCredentials c;
  CHECK(store.Load(c) == ga::StoreLoad::Ok);
  CHECK(std::strlen(c.refresh_token) == 2047 && std::strlen(c.access_token) == 1024);
  ops.refresh = std::string(2048, 'r');  // fits GigaConfig, not the account module: fail closed
  CHECK(store.Load(c) == ga::StoreLoad::Error && c.refresh_token[0] == 0);
  ops.refresh = "R1";
  ga::StoredCredentials next;
  std::snprintf(next.access_token, sizeof next.access_token, "%s", std::string(1024, 'A').c_str());
  std::snprintf(next.refresh_token, sizeof next.refresh_token, "%s", std::string(2047, 'R').c_str());
  CHECK(store.Replace(next, "R1") == ga::StoreCommit::Durable);
  CHECK(ops.access.size() == 1024 && ops.refresh.size() == 2047);
  CHECK(store.Load(c) == ga::StoreLoad::Ok && std::strlen(c.refresh_token) == 2047);
  std::snprintf(next.access_token, sizeof next.access_token, "%s", std::string(1025, 'A').c_str());
  CHECK(store.Replace(next, ops.refresh.c_str()) == ga::StoreCommit::Failed && ops.access.size() == 1024);
  CHECK(gm::kStoreRefreshMax == ga::kTokenCap - 1 && gm::kStoreRefreshMax < gm::kConfigRefreshCap - 1);
}

TEST(store_2047_refresh_through_credential_manager) {
  FakeOps ops;
  ops.refresh = std::string(2047, 'r');
  FakeHttp http;
  FakeClock clock;
  std::vector<uint8_t> buf(ga::kMaxResponseBytes);
  ga::VmApi api(http, buf.data(), buf.size());
  gm::ConfigCredentialStore store(ops);
  store.Bind(7);
  ga::CredentialManager creds(api, store, clock);
  REQUIRE(creds.SetDeviceId("homelink-0a0b0c"));
  std::string fresh(2047, 'n');
  // The access token was just refused: only the refresh-token leg runs.
  http.replies.push_back({200, TokenJson("A2", fresh.c_str())});
  ga::CredentialOutcome o = creds.BeginEnsure(true, false);
  for (int i = 0; i < 20 && o == ga::CredentialOutcome::InProgress; ++i) {
    if (clock.mono < creds.next_due_ms()) clock.mono = creds.next_due_ms();
    o = creds.Poll();
  }
  CHECK(o == ga::CredentialOutcome::Ready);
  CHECK(ops.refresh == fresh && ops.access == "A2" && ops.proofKey == "K");
  bool sawRefreshLeg = false;
  for (const std::string &a : http.auths) {
    if (a == "Bearer hatch_refresh:" + std::string(2047, 'r')) sawRefreshLeg = true;
  }
  CHECK(sawRefreshLeg && http.auths.size() == 1);  // the full 2047-char token, never truncated
}

// ---- Trust roots: PEM -> DER (the device's own bundle) ----------------------------------------

#include "GigaTrustRoots.h"

TEST(trust_roots_pem_to_der) {
  size_t derLen = 0;
  int n = gm::PemBundleToDer(kGigaTrustRoots, sizeof kGigaTrustRoots - 1, nullptr, 0, &derLen, nullptr, nullptr, 256);
  int blocks = 0;
  for (const char *p = kGigaTrustRoots; (p = std::strstr(p, "-----BEGIN CERTIFICATE-----")) != nullptr; ++p) ++blocks;
  REQUIRE(n == blocks && n == GIGA_TEST_ROOTS && derLen == GIGA_TEST_ROOTS_DER_BYTES);
  std::vector<uint8_t> der(derLen);
  std::vector<uint32_t> off(256), len(256);
  REQUIRE(gm::PemBundleToDer(kGigaTrustRoots, sizeof kGigaTrustRoots - 1, der.data(), der.size(), &derLen, off.data(),
                             len.data(), 256) == n);
  size_t total = 0;
  for (int i = 0; i < n; ++i) {
    CHECK(off[i] == total && der[off[i]] == 0x30);
    total += len[i];
  }
  CHECK(total == derLen);
  // Sized exactly: one byte short fails, never overflows.
  CHECK(gm::PemBundleToDer(kGigaTrustRoots, sizeof kGigaTrustRoots - 1, der.data(), der.size() - 1, &derLen, off.data(),
                           len.data(), 256) == -1);
  CHECK(gm::PemBundleToDer(kGigaTrustRoots, sizeof kGigaTrustRoots - 1, der.data(), der.size(), &derLen, off.data(),
                           len.data(), 10) == -1);
  // Malformed blocks fail closed.
  const char bad1[] = "-----BEGIN CERTIFICATE-----\nMII*\n-----END CERTIFICATE-----\n";
  const char bad2[] = "-----BEGIN CERTIFICATE-----\nMIIB\n";
  const char bad3[] = "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n";  // not a DER SEQUENCE
  uint8_t small[64];
  for (const char *b : {bad1, bad2}) CHECK(gm::PemBundleToDer(b, std::strlen(b), nullptr, 0, &derLen, nullptr, nullptr, 4) == -1);
  CHECK(gm::PemBundleToDer(bad3, std::strlen(bad3), small, sizeof small, &derLen, nullptr, nullptr, 4) == -1);
  CHECK(gm::PemBundleToDer("no certificates", 15, nullptr, 0, &derLen, nullptr, nullptr, 4) == 0);
}

// ---- Reconnect policy and the inbound memory profile -------------------------------------------

TEST(session_backoff_policy) {
  CHECK(!gm::SessionWasStable(true, gm::kStableSessionMs - 1, false));
  CHECK(gm::SessionWasStable(true, gm::kStableSessionMs, false));
  CHECK(!gm::SessionWasStable(false, 10 * gm::kStableSessionMs, false));
  CHECK(!gm::SessionWasStable(true, 10 * gm::kStableSessionMs, true));  // FrameTooLarge never resets it
  CHECK(gm::TooLargeBackoffFloorMs(0) == 0 && gm::TooLargeBackoffFloorMs(1) == 0);
  CHECK(gm::TooLargeBackoffFloorMs(2) == 30000 && gm::TooLargeBackoffFloorMs(3) == 60000);
  CHECK(gm::TooLargeBackoffFloorMs(4) == 120000 && gm::TooLargeBackoffFloorMs(5) == 240000);
  CHECK(gm::TooLargeBackoffFloorMs(6) == 300000 && gm::TooLargeBackoffFloorMs(1000) == 300000);
  // 35 sessions in 3 minutes (the device's reported storm) cannot recur:
  // after the first two, every attempt waits at least 30 s, growing.
  uint64_t t = 0;
  int attempts = 0;
  gm::ReconnectBackoff b;
  for (uint32_t streak = 1; t < 180000; ++streak, ++attempts) {
    uint32_t d = b.Next(gm::ReconnectBackoff::Kind::Network, 0);
    uint32_t floor = gm::TooLargeBackoffFloorMs(streak);
    t += d > floor ? d : floor;
  }
  CHECK(attempts <= 6);
}

TEST(inbound_profile_fits_sdram_budget) {
  // The profile GigaNetwork allocates (mirrors its constants).
  constexpr size_t wsRx = gl::kMaxInboundWsPayloadCeiling, transport = wsRx - 16;
  constexpr size_t reassembly = av::kEncodedMaxBytes + 16u * 1024u;
  static_assert(wsRx == 65535 && transport == 65519 && reassembly == 540672, "inbound profile");
  // A whole 512 KiB file in one service message, with up to 16 KiB of headers.
  static_assert(reassembly >= av::kEncodedMaxBytes + 1024, "a whole avatar file fits");
  // SDRAM: two DSI frames AND the GFX drawing buffer are outside the arena.
  constexpr size_t sdram = 8u * 1024u * 1024u, frames = 3u * 480u * 800u * 2u, arena = 5632u * 1024u;
  static_assert(sdram - frames - arena == 317440, "physical spare");
  static_assert(sdram - frames - arena >= 256u * 1024u, "external spare differs from in-arena reserve");
  // In the arena: the session's buffers + the avatar client's 1 MiB reserve
  // still leave the decoder its 1.5 MiB peak (the 4 MiB matte peak is capped
  // by what is free, as on the ESP32).
  constexpr size_t link = 16448 + wsRx + transport + reassembly + 12288 + 12352 + 8200 + 32768;
  constexpr size_t fixed = link + 4 * (32768 + sizeof(size_t)) + 4 * (8192 + sizeof(size_t)) + 8193 + 8192 + 8192 +
                           32768 + 8192 + 4096 + 127103 /* trust-root DER */ + 466 * 466 * 3 /* one published image */;
  constexpr size_t voiceFixed=giga::voice::kRingBytes+giga::voice::Client::kMemory+sizeof(giga::voice::Client);
  constexpr size_t captureMargin=64u*1024u; // capture FIFO/preroll plus allocator/layout allowance
  CHECK(arena - fixed - voiceFixed - captureMargin - 1024u * 1024u >= av::kPeakBytes);
}

int main() {
  if (!ga::InstallJsonAllocator({nullptr, &Alloc, &Free})) return 2;
  giga_avatar_allocator_t avatarAlloc = {nullptr, &Alloc, &Free, nullptr, 0};
  if (!giga_avatar_set_allocator(&avatarAlloc)) return 2;
  int failedTests = 0;
  for (const TestCase &t : Tests()) {
    g_test = t.name;
    int before = g_failures;
    long live = g_live;
    t.fn();
    if (g_live != live) {
      std::printf("  FAIL [%s] cJSON leak: %ld allocations\n", t.name, g_live - live);
      ++g_failures;
    }
    bool ok = g_failures == before;
    failedTests += ok ? 0 : 1;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", t.name);
  }
  std::printf("%zu tests, %d failed, %d checks failed\n", Tests().size(), failedTests, g_failures);
  return g_failures == 0 ? 0 : 1;
}
