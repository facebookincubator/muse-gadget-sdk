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

#include "avatar_test_support.h"

extern "C" size_t avatar_webp_live_bytes(void);

namespace giga::avatar_test {

int g_failures = 0;
const char* g_test = "";

std::vector<TestCase>& Registry() {
  static std::vector<TestCase> tests;
  return tests;
}

Arena& TheArena() {
  static Arena a;
  return a;
}

void* Arena::Alloc(void* ctx, size_t n) {
  auto* a = static_cast<Arena*>(ctx);
  if (a->fail_after == 0) return nullptr;
  if (a->fail_after > 0) --a->fail_after;
  if (n > a->capacity - a->live - a->taken_by_others) return nullptr;
  void* p = std::malloc(n);
  if (p == nullptr) return nullptr;
  std::memset(p, 0xA5, n);  // never hand out zeroed memory: catches reads of unset bytes
  a->sizes[p] = n;
  a->live += n;
  a->peak = a->live > a->peak ? a->live : a->peak;
  ++a->blocks;
  return p;
}

void Arena::Free(void* ctx, void* p) {
  auto* a = static_cast<Arena*>(ctx);
  if (p == nullptr) return;
  auto it = a->sizes.find(p);
  if (it == a->sizes.end()) {
    std::printf("  FAIL [%s] arena: free of unknown block\n", g_test);
    ++g_failures;
    return;
  }
  a->live -= it->second;
  a->sizes.erase(it);
  --a->blocks;
  std::free(p);
}

size_t Arena::FreeSize(void* ctx) {
  auto* a = static_cast<Arena*>(ctx);
  const size_t used = a->live + a->taken_by_others;
  return used < a->capacity ? a->capacity - used : 0;
}

av::OpenResult FakeTransport::Open(const char* path, const av::HeaderField* headers, size_t count,
                                   size_t maxBody) {
  if (busy_next > 0) {
    --busy_next;
    return {av::OpenStatus::Busy, 0};
  }
  if (fail_next) {
    fail_next = false;
    return {av::OpenStatus::Failed, 0};
  }
  OpenCall c;
  c.path = path;
  for (size_t i = 0; i < count; ++i) {
    if (std::string(headers[i].name, headers[i].name_len) == "Range") {
      c.range.assign(headers[i].value, headers[i].value_len);
    }
  }
  c.max_body = maxBody;
  c.id = next_id++;
  opens.push_back(c);
  return {av::OpenStatus::Opened, c.id};
}

static Bytes LoadFile(const std::string& path) {
  Bytes out;
  FILE* f = std::fopen(path.c_str(), "rb");
  if (f == nullptr) {
    std::printf("  missing fixture %s\n", path.c_str());
    return out;
  }
  int c;
  while ((c = std::fgetc(f)) != EOF) out.push_back(static_cast<uint8_t>(c));
  std::fclose(f);
  return out;
}

Bytes LoadSdkFixture(const char* name) {
  return LoadFile(std::string(GIGA_SDK_FIXTURES) + "/" + name + ".webp");
}
Bytes LoadTestFixture(const char* name) {
  return LoadFile(std::string(GIGA_TEST_FIXTURES) + "/" + name + ".webp");
}

void NoiseRgb(int x, int y, uint8_t& r, uint8_t& g, uint8_t& b) {
  uint32_t h = (static_cast<uint32_t>(x) * 73856093u) ^ (static_cast<uint32_t>(y) * 19349663u);
  h *= 2654435761u;
  r = static_cast<uint8_t>(h >> 24);
  g = static_cast<uint8_t>(h >> 16);
  b = static_cast<uint8_t>(h >> 8);
}

uint16_t Rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return static_cast<uint16_t>((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
}

const char kStillUrl[] = "/api/gadget/identity/avatar?appearance=light&kind=still&v=1";
const char kDarkUrl[] = "/api/gadget/identity/avatar?appearance=dark&kind=still&v=1";

std::string IdentityJson(const std::string& light, const std::string& revisionMs,
                         const std::string& dark) {
  std::string image = "{\"light\":\"" + light + "\"";
  if (!dark.empty()) image += ",\"dark\":\"" + dark + "\"";
  image += "}";
  std::string s = "{\"ok\":true,\"result\":{";
  if (!revisionMs.empty()) s += "\"updated_ms\":" + revisionMs + ",";
  s += "\"name\":\"Synthetic\",\"avatar\":{\"image\":" + image + "}}}";
  return s;
}

Rig::Rig(av::AvatarLimits limits)
    : client(transport, clock, gens, identity.data(), identity.size(), chunk.data(), chunk.size(),
             limits) {}

Rig::~Rig() = default;

void Respond(Rig& rig, int status, const std::vector<std::pair<std::string, std::string>>& headers,
             const Bytes& body, av::EndReason end) {
  const uint64_t id = rig.Last().id;
  std::vector<av::HeaderField> h;
  for (const auto& kv : headers) {
    h.push_back(av::HeaderField{kv.first.data(), kv.first.size(), kv.second.data(), kv.second.size()});
  }
  // Inline body up to 1000 bytes in the head, the rest in chunks of 1500.
  const size_t inlineLen = body.size() < 1000 ? body.size() : 1000;
  rig.client.OnHead(id, status, h.data(), h.size(), body.data(), inlineLen);
  for (size_t off = inlineLen; off < body.size(); off += 1500) {
    const size_t n = body.size() - off < 1500 ? body.size() - off : 1500;
    rig.client.OnBody(id, body.data() + off, n);
  }
  rig.client.OnEnd(id, end);
}

bool Rig::ParseRange(const std::string& range, size_t& first, size_t& last) {
  unsigned long a = 0, b = 0;
  char tail = 0;
  if (std::sscanf(range.c_str(), "bytes=%lu-%lu%c", &a, &b, &tail) != 2) return false;
  first = a;
  last = b;
  return true;
}

void Rig::AnswerIdentity(const std::string& json, int status) {
  Respond(*this, status, {}, Bytes(json.begin(), json.end()));
}

size_t FileRequests(size_t total, size_t chunk) {
  return 1 + (total - 12 + chunk - 1) / chunk;
}

Bytes SyntheticRiff(size_t total, uint8_t fill) {
  Bytes b(total, fill);
  std::memcpy(b.data(), "RIFF", 4);
  const uint32_t riff = static_cast<uint32_t>(total - 8);
  for (int i = 0; i < 4; ++i) b[4 + i] = static_cast<uint8_t>(riff >> (8 * i));
  std::memcpy(b.data() + 8, "WEBP", 4);
  return b;
}

const char kRangeErrorBody[] =
    "{\"ok\":false,\"error\":{\"code\":\"range_not_satisfiable\",\"message\":\"synthetic...\"}}";

void Rig::AnswerWhole(const Bytes& file) {
  Respond(*this, 200, {{"Content-Type", "image/webp"}, {"Content-Length", std::to_string(file.size())}}, file);
}

void Rig::AnswerRange(const Bytes& file, bool withContentRange) {
  size_t first = 0, last = 0;
  const std::string unsatisfied = "bytes */" + std::to_string(file.size());
  if (refuse_ranges) {
    const std::string body = kRangeErrorBody;
    Respond(*this, 416, {{"Content-Range", unsatisfied}, {"Content-Type", "application/json"}},
            Bytes(body.begin(), body.end()));
    return;
  }
  if (!ParseRange(Last().range, first, last) || first > last || first >= file.size() ||
      (strict_ranges && last >= file.size())) {
    Respond(*this, 416, {{"Content-Range", unsatisfied}}, {});
    return;
  }
  if (last >= file.size()) last = file.size() - 1;
  Bytes body(file.begin() + static_cast<long>(first), file.begin() + static_cast<long>(last + 1));
  std::vector<std::pair<std::string, std::string>> h;
  if (withContentRange) {
    h.emplace_back("Content-Range", "bytes " + std::to_string(first) + "-" + std::to_string(last) +
                                        "/" + std::to_string(file.size()));
  }
  h.emplace_back("ETag", "\"synthetic\"");
  Respond(*this, 206, h, body);
}

av::SyncResult Rig::PollUntilOpen() {
  const size_t before = transport.opens.size();
  for (int i = 0; i < 20; ++i) {
    const av::SyncResult r = client.Poll();
    if (r != av::SyncResult::None) return r;
    if (transport.opens.size() > before) return av::SyncResult::None;
  }
  return av::SyncResult::None;
}

av::SyncResult Rig::SyncWith(const std::string& identityJson, const Bytes& file, int maxSteps) {
  client.RequestSync();
  size_t answered = transport.opens.size();
  for (int i = 0; i < maxSteps; ++i) {
    const av::SyncResult r = client.Poll();
    if (r != av::SyncResult::None) return r;
    while (answered < transport.opens.size()) {
      ++answered;
      if (Last().path == "/api/gadget/identity") {
        AnswerIdentity(identityJson);
      } else if (Last().range.empty()) {
        AnswerWhole(file);
      } else {
        AnswerRange(file, content_range);
      }
    }
  }
  return av::SyncResult::None;
}

}  // namespace giga::avatar_test

int main(int argc, char** argv) {
  using namespace giga::avatar_test;
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  giga_avatar_allocator_t alloc{&TheArena(), &Arena::Alloc, &Arena::Free, &Arena::FreeSize, kReserve};
  if (!giga_avatar_set_allocator(&alloc)) return 2;
  const char* filter = argc > 1 ? argv[1] : nullptr;
  int ran = 0, failed = 0;
  for (const auto& t : Registry()) {
    if (filter && !std::strstr(t.name, filter)) continue;
    g_test = t.name;
    const int before = g_failures;
    Arena& a = TheArena();
    a.capacity = 8u * 1024u * 1024u;
    a.fail_after = -1;
    a.taken_by_others = 0;
    t.fn();
    if (a.blocks != 0 || a.live != 0 || giga_avatar_backing_live_blocks() != 0 ||
        avatar_webp_live_bytes() != 0) {
      std::printf("  FAIL [%s] leak: arena blocks=%ld bytes=%zu backing=%zu webp_live=%zu\n", t.name,
                  a.blocks, a.live, giga_avatar_backing_live_blocks(), avatar_webp_live_bytes());
      ++g_failures;
    }
    ++ran;
    const bool ok = g_failures == before;
    failed += ok ? 0 : 1;
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", t.name);
  }
  std::printf("%d tests, %d failed, %d failed checks, arena peak %zu bytes\n", ran, failed,
              g_failures, TheArena().peak);
  return g_failures == 0 && ran > 0 ? 0 : 1;
}
