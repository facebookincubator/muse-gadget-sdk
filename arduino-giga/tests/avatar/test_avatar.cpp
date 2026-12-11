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

// The GIGA avatar client against scripted Gadget-API responses: identity,
// URL policy, Range chunks, RIFF/WEBP bounds, generations, deadlines, decode
// through the SDK's avatar_webp.c + libwebp 1.6.0, budget and retention.

#include "avatar_test_support.h"

extern "C" {
size_t avatar_webp_live_bytes(void);
int giga_avatar_identity_parse(const char* json, size_t len, char* path, size_t path_cap,
                               char* revision, size_t revision_cap);
bool giga_avatar_identity_url_ok(const char* url, size_t cap);
}

namespace giga::avatar_test {
namespace {

using R = av::SyncResult;

// Publishes the noise image (120x80, 28,906 bytes: header + 8 chunks) as last good.
bool Seed(Rig& rig, const Bytes& noise, const char* revision = "1700000000000") {
  return rig.SyncWith(IdentityJson(kStillUrl, revision), noise) == R::Updated;
}

bool NoisePixelsExact(const av::Image* img) {
  if (img == nullptr || img->width != 120 || img->height != 80) return false;
  for (int y = 0; y < 80; ++y) {
    for (int x = 0; x < 120; ++x) {
      uint8_t r, g, b;
      NoiseRgb(x, y, r, g, b);
      if (img->pixels[y * 120 + x] != Rgb565(r, g, b)) return false;
    }
  }
  return true;
}

// Starts a sync and answers the identity; leaves the first chunk request open.
void StartDownload(Rig& rig, const char* revision = "1700000000001") {
  rig.client.RequestSync();
  rig.PollUntilOpen();
  rig.AnswerIdentity(IdentityJson(kStillUrl, revision));
  rig.PollUntilOpen();
}

// The last good image is the same one (same revision and pixels).
bool StillGood(Rig& rig, uint32_t revision) {
  const av::Image* img = rig.client.Acquire();
  const bool ok = img != nullptr && img->revision == revision && NoisePixelsExact(img);
  rig.client.Release(img);
  return ok;
}

}  // namespace

// ---- Identity ------------------------------------------------------------------------------

TEST(identity_parser_contract) {
  char path[512], rev[128];
  const std::string ok = IdentityJson(kStillUrl, "1700000000123", kDarkUrl);
  CHECK(giga_avatar_identity_parse(ok.data(), ok.size(), path, sizeof(path), rev, sizeof(rev)) == 1);
  CHECK(std::string(path) == kStillUrl && std::string(rev) == "1700000000123");
  const std::string darkOnly = IdentityJson("http://evil.test/a.webp", "5", kDarkUrl);
  CHECK(giga_avatar_identity_parse(darkOnly.data(), darkOnly.size(), path, 512, rev, 128) == 1);
  CHECK(std::string(path) == kDarkUrl);
  const char* absent[] = {
      "{\"ok\":true,\"result\":{\"avatar\":null}}",
      "{\"ok\":true,\"result\":{\"avatar\":{\"image\":null}}}",
      "{\"ok\":true,\"result\":{}}"};
  for (const char* a : absent) {
    CHECK(giga_avatar_identity_parse(a, std::strlen(a), path, 512, rev, 128) == 0);
  }
  const std::string bad[] = {
      IdentityJson(kStillUrl, "1") + "x",                                  // trailing bytes
      "{\"ok\":false,\"result\":{\"avatar\":{\"image\":{\"light\":\"/api/gadget/identity/avatar?x\"}}}}",
      IdentityJson("/api/gadget/identity/avatar?", "1"),                    // prefix only
      IdentityJson("/identity", "1"),                                       // old Daemon route
      IdentityJson("/fs/raw/avatar.webp", "1"),                             // raw file route
      IdentityJson("https://cdn.example.test/a.webp", "1"),
      IdentityJson("/api/gadget/identity/avatar?a#frag", "1"),
      IdentityJson("/api/gadget/identity/avatar?a b", "1"),
      IdentityJson(std::string("/api/gadget/identity/avatar?") + std::string(500, 'a'), "1"),
      IdentityJson(kStillUrl, "\"123\""),                                   // updated_ms not a number
      std::string(13, '[') + std::string(13, ']'),
      std::string("{\"ok\":true,\"result\":{\"avatar\":null},\"pad\":\"") + std::string(8200, 'p') + "\"}",
      std::string("{\"ok\":true,\"a\":\"x\\u0000\"}")};
  for (const auto& b : bad) {
    CHECK(giga_avatar_identity_parse(b.data(), b.size(), path, 512, rev, 128) == -1);
  }
  // A revision beyond exact doubles is left empty (always revalidated).
  const std::string huge = IdentityJson(kStillUrl, "9007199254740993");
  CHECK(giga_avatar_identity_parse(huge.data(), huge.size(), path, 512, rev, 128) == 1);
  CHECK(rev[0] == '\0');
  CHECK(!giga_avatar_identity_url_ok("/api/gadget/identity/avatar?x", 29));  // does not fit cap
}

TEST(sync_downloads_chunks_and_decodes_exactly) {
  Rig rig;
  const Bytes noise = LoadTestFixture("noise_120x80");
  REQUIRE(noise.size() == 28906);
  CHECK(rig.SyncWith(IdentityJson(kStillUrl, "1700000000000"), noise) == R::Updated);
  REQUIRE(rig.transport.opens.size() == 1 + 1 + 8);
  CHECK(rig.transport.opens[0].path == "/api/gadget/identity");
  CHECK(rig.transport.opens[0].range.empty());
  CHECK(rig.transport.opens[0].max_body == av::kIdentityMaxBytes);
  // The RIFF header first (a whole-file 200 of up to one chunk is accepted)...
  CHECK(rig.transport.opens[1].path == kStillUrl);
  CHECK(rig.transport.opens[1].range == "bytes=0-11");
  CHECK(rig.transport.opens[1].max_body == 4096);
  // ...then chunks that never reach past the announced end.
  for (size_t i = 2; i <= 9; ++i) {
    const OpenCall& c = rig.transport.opens[i];
    const size_t first = 12 + (i - 2) * 4096;
    const size_t last = i < 9 ? first + 4095 : noise.size() - 1;
    CHECK(c.path == kStillUrl);
    CHECK(c.range == "bytes=" + std::to_string(first) + "-" + std::to_string(last));
    CHECK(c.max_body == last - first + 1);
  }
  CHECK(rig.client.stats().sync_file_bytes == noise.size());
  CHECK(rig.client.stats().reported_total == noise.size());
  CHECK(rig.client.stats().failed_phase == 0);
  const av::Image* img = rig.client.Acquire();
  CHECK(NoisePixelsExact(img));
  CHECK(img != nullptr && img->alpha == nullptr && img->owner_generation == 1 && img->revision == 1);
  rig.client.Release(img);
  CHECK(rig.client.stats().file_reads == 9 && rig.client.stats().identity_reads == 1);
  CHECK(rig.client.stats().bytes_received >= noise.size());
  CHECK(rig.client.stats().last_encoded == noise.size());
  CHECK(rig.client.stats().last_peak > noise.size() + av::kWorkspaceBytes);
  // Only the retained pixels stay live, plus avatar_webp.c's size header
  // (sizeof(max_align_t): 8 on Cortex-M7, 16 on x86-64, 48 on i386).
  const size_t live = avatar_webp_live_bytes();
  if (live < 120u * 80u * 2u || live > 120u * 80u * 2u + 64u) std::printf("  live=%zu\n", live);
  CHECK(live >= 120u * 80u * 2u && live <= 120u * 80u * 2u + 64u);
  CHECK(rig.client.phase() == av::Phase::Idle);
  CHECK(rig.chunk[0] == 0 && rig.identity[0] == 0);  // scratch wiped
}

TEST(sync_up_to_date_and_revalidation) {
  Rig rig;
  const Bytes noise = LoadTestFixture("noise_120x80");
  REQUIRE(Seed(rig, noise));
  const size_t opens = rig.transport.opens.size();
  CHECK(rig.SyncWith(IdentityJson(kStillUrl, "1700000000000"), noise) == R::UpToDate);
  CHECK(rig.transport.opens.size() == opens + 1);  // identity only
  // A new revision with identical pixels: downloaded, not republished.
  CHECK(rig.SyncWith(IdentityJson(kStillUrl, "1700000000999"), noise) == R::UpToDate);
  CHECK(rig.transport.opens.size() == opens + 1 + 1 + 9);
  CHECK(StillGood(rig, 1));
  // Without updated_ms there is no revision: always revalidated by bytes.
  const size_t before = rig.transport.opens.size();
  CHECK(rig.SyncWith(IdentityJson(kStillUrl, ""), noise) == R::UpToDate);
  CHECK(rig.transport.opens.size() == before + 10);
  CHECK(rig.SyncWith(IdentityJson(kStillUrl, ""), noise) == R::UpToDate);
  CHECK(rig.transport.opens.size() == before + 20);
}

TEST(sync_replaces_and_old_image_stays_pinned) {
  Rig rig;
  const Bytes noise = LoadTestFixture("noise_120x80");
  REQUIRE(Seed(rig, noise));
  const av::Image* old = rig.client.Acquire();
  REQUIRE(old != nullptr);
  const Bytes red = LoadSdkFixture("red");
  CHECK(rig.SyncWith(IdentityJson(kStillUrl, "1800000000000"), red) == R::Updated);
  CHECK(NoisePixelsExact(old));  // still readable while pinned
  const av::Image* now = rig.client.Acquire();
  REQUIRE(now != nullptr);
  CHECK(now->width == 16 && now->height == 8 && now->pixels[0] == 0xf800 && now->revision == 2);
  rig.client.Release(now);
  const size_t live = avatar_webp_live_bytes();
  rig.client.Release(old);
  CHECK(avatar_webp_live_bytes() < live);  // the old pixels freed with the last pin
}

TEST(identity_failures_keep_last_good) {
  Rig rig;
  const Bytes noise = LoadTestFixture("noise_120x80");
  REQUIRE(Seed(rig, noise));
  struct Case {
    std::string body;
    int status;
    R expect;
  } cases[] = {
      {IdentityJson(kStillUrl, "2") + " trailing", 200, R::InvalidIdentity},
      {IdentityJson("/fs/raw/avatar.webp", "2"), 200, R::InvalidIdentity},
      {IdentityJson("/identity", "2"), 200, R::InvalidIdentity},
      {"not json", 200, R::InvalidIdentity},
      {IdentityJson(kStillUrl, "2"), 500, R::HttpError},
      {IdentityJson(kStillUrl, "2"), 401, R::HttpError},
      {"{\"ok\":true,\"result\":{\"avatar\":null}}", 200, R::Absent},
      {"{\"ok\":true,\"result\":{\"avatar\":{\"image\":null}}}", 200, R::Absent},
      {std::string(av::kIdentityMaxBytes + 1, ' '), 200, R::BadResponse},  // over 8 KiB
  };
  for (const auto& c : cases) {
    rig.client.RequestSync();
    rig.PollUntilOpen();
    rig.AnswerIdentity(c.body, c.status);
    R r = R::None;
    for (int i = 0; i < 5 && r == R::None; ++i) r = rig.client.Poll();
    CHECK(r == c.expect);
    CHECK(StillGood(rig, 1));
  }
  // Every identity request went to the Gadget identity route.
  for (const auto& o : rig.transport.opens) {
    CHECK(o.path == "/api/gadget/identity" || o.path == kStillUrl);
  }
}

TEST(identity_transport_endings) {
  Rig rig;
  const Bytes noise = LoadTestFixture("noise_120x80");
  REQUIRE(Seed(rig, noise));
  const std::pair<av::EndReason, R> ends[] = {{av::EndReason::Failed, R::TransportError},
                                              {av::EndReason::Reset, R::TransportError},
                                              {av::EndReason::Timeout, R::Timeout},
                                              {av::EndReason::TooLarge, R::BadResponse}};
  for (const auto& e : ends) {
    rig.client.RequestSync();
    rig.PollUntilOpen();
    const std::string json = IdentityJson(kStillUrl, "3");
    Respond(rig, 200, {}, Bytes(json.begin(), json.end()), e.first);
    CHECK(rig.client.Poll() == e.second);
    CHECK(StillGood(rig, 1));
  }
}

// ---- Range chunks and RIFF ----------------------------------------------------------------------

TEST(range_responses_rejected) {
  Rig rig;
  const Bytes noise = LoadTestFixture("noise_120x80");
  REQUIRE(Seed(rig, noise));
  using H = std::vector<std::pair<std::string, std::string>>;
  auto first = [&](size_t n) { return Bytes(noise.begin(), noise.begin() + static_cast<long>(n)); };
  struct Case {
    const char* what;
    int status;
    H headers;
    Bytes body;
    R expect;
  } cases[] = {
      {"short header", 206, {}, first(11), R::BadResponse},
      {"long header", 206, {}, first(13), R::BadResponse},
      {"a whole chunk for the header", 206, {}, first(4096), R::BadResponse},
      {"200 partial", 200, {}, first(4096), R::BadResponse},
      {"200 header only", 200, {}, first(12), R::BadResponse},
      {"wrong range start", 206, {{"Content-Range", "bytes 1-12/28906"}}, first(12), R::BadResponse},
      {"wrong range end", 206, {{"Content-Range", "bytes 0-4095/28906"}}, first(12), R::BadResponse},
      {"total below RIFF", 206, {{"Content-Range", "bytes 0-11/20000"}}, first(12), R::BadResponse},
      {"total above RIFF", 206, {{"Content-Range", "bytes 0-11/30000"}}, first(12), R::BadResponse},
      {"star total", 206, {{"Content-Range", "bytes 0-11/*"}}, first(12), R::BadResponse},
      {"garbage range", 206, {{"Content-Range", "bytes=0-11/28906"}}, first(12), R::BadResponse},
      {"signed range", 206, {{"Content-Range", "bytes +0-11/28906"}}, first(12), R::BadResponse},
      {"two ranges", 206, {{"Content-Range", "bytes 0-11/28906"}, {"content-range", "bytes 0-11/28906"}},
       first(12), R::BadResponse},
      {"416", 416, {}, {}, R::HttpError},
      {"416 naming over 512 KiB", 416, {{"Content-Range", "bytes */600000"}}, {}, R::HttpError},
      {"404", 404, {}, {}, R::HttpError},
      {"503", 503, {}, first(4096), R::HttpError},
      {"empty 206", 206, {}, {}, R::BadResponse},
  };
  for (const auto& c : cases) {
    StartDownload(rig);
    Respond(rig, c.status, c.headers, c.body);
    const R r = rig.client.Poll();
    if (r != c.expect) std::printf("  case: %s\n", c.what);
    CHECK(r == c.expect);
    CHECK(StillGood(rig, 1));
  }
}

TEST(riff_header_bounds) {
  Rig rig;
  const Bytes noise = LoadTestFixture("noise_120x80");
  REQUIRE(Seed(rig, noise));
  auto riff = [](uint32_t size, const char* fourcc, size_t len) {
    Bytes b(len < 12 ? 12 : len, 0x11);
    std::memcpy(b.data(), "RIFF", 4);
    b[4] = static_cast<uint8_t>(size);
    b[5] = static_cast<uint8_t>(size >> 8);
    b[6] = static_cast<uint8_t>(size >> 16);
    b[7] = static_cast<uint8_t>(size >> 24);
    std::memcpy(b.data() + 8, fourcc, 4);
    b.resize(len);
    return b;
  };
  struct Case {
    const char* what;
    Bytes body;
  } cases[] = {
      {"not RIFF", Bytes(12, 0x42)},
      {"not WEBP", riff(28898, "WAVE", 12)},
      {"over 512 KiB", riff(512u * 1024u - 7u, "WEBP", 12)},
      {"huge", riff(0xFFFFFFF0u, "WEBP", 12)},
      {"too small", riff(3, "WEBP", 11)},
      {"shorter than header", Bytes(noise.begin(), noise.begin() + 11)},
      {"total smaller than chunk but body longer", riff(100, "WEBP", 200)},
  };
  for (const auto& c : cases) {
    const size_t opens = rig.transport.opens.size();
    StartDownload(rig);
    Respond(rig, 206, {}, c.body);
    const R r = rig.client.Poll();
    if (r != R::BadResponse) std::printf("  case: %s\n", c.what);
    CHECK(r == R::BadResponse);
    CHECK(rig.transport.opens.size() == opens + 2);  // no further chunk requested
    CHECK(StillGood(rig, 1));
  }
  // Exactly 512 KiB total is allowed by the header check (then fails as data).
  StartDownload(rig);
  Respond(rig, 206, {}, riff(512u * 1024u - 8u, "WEBP", 12));
  CHECK(rig.client.Poll() == R::None);  // accepted: the first chunk follows
  CHECK(rig.PollUntilOpen() == R::None);
  CHECK(rig.Last().range == "bytes=12-4107");
  rig.client.Cancel();
}

TEST(middle_chunk_errors) {
  Rig rig;
  const Bytes noise = LoadTestFixture("noise_120x80");
  REQUIRE(Seed(rig, noise));
  using H = std::vector<std::pair<std::string, std::string>>;
  struct Case {
    int status;
    H headers;
    size_t from, to;  // body = noise[from, to)
    R expect;
  } cases[] = {
      {200, {}, 12, 4108, R::HttpError},                                    // 200 after offset 0
      {206, {}, 12, 4000, R::BadResponse},                                  // short
      {206, {{"Content-Range", "bytes 0-4095/28906"}}, 12, 4108, R::BadResponse},  // wrong place
      {206, {{"Content-Range", "bytes 12-4107/28907"}}, 12, 4108, R::BadResponse},
      {206, {}, 12, 4109, R::BadResponse},                                  // long
      {416, {{"Content-Range", "bytes */28906"}}, 0, 0, R::HttpError},
  };
  for (const auto& c : cases) {
    StartDownload(rig);
    rig.AnswerRange(noise);
    CHECK(rig.PollUntilOpen() == R::None);
    CHECK(rig.Last().range == "bytes=12-4107");
    Respond(rig, c.status, c.headers,
            Bytes(noise.begin() + static_cast<long>(c.from), noise.begin() + static_cast<long>(c.to)));
    CHECK(rig.client.Poll() == c.expect);
    CHECK(StillGood(rig, 1));
  }
}

TEST(small_file_whole_200_and_206) {
  const Bytes red = LoadSdkFixture("red");
  REQUIRE(red.size() == 36);
  {
    Rig rig;
    rig.client.RequestSync();
    rig.PollUntilOpen();
    rig.AnswerIdentity(IdentityJson(kStillUrl, "7"));
    rig.PollUntilOpen();
    CHECK(rig.Last().range == "bytes=0-11");
    Respond(rig, 200, {}, red);  // a server ignoring Range: the whole file
    CHECK(rig.client.Poll() == R::Updated);
  }
  {
    Rig rig;  // without Content-Range (as avatar_sync.c accepts): lengths decide
    rig.client.RequestSync();
    rig.PollUntilOpen();
    rig.AnswerIdentity(IdentityJson(kStillUrl, "7"));
    rig.PollUntilOpen();
    Respond(rig, 206, {}, Bytes(red.begin(), red.begin() + 12));
    CHECK(rig.PollUntilOpen() == R::None);
    CHECK(rig.Last().range == "bytes=12-35");
    Respond(rig, 206, {}, Bytes(red.begin() + 12, red.end()));
    CHECK(rig.client.Poll() == R::Updated);
  }
  {
    Rig rig;  // a body past the RIFF total is refused, as a 200 or a 206
    for (int status : {200, 206}) {
      rig.client.RequestSync();
      rig.PollUntilOpen();
      rig.AnswerIdentity(IdentityJson(kStillUrl, "7"));
      rig.PollUntilOpen();
      Bytes padded = red;
      padded.push_back(0);
      Respond(rig, status, {}, padded);
      CHECK(rig.client.Poll() == R::BadResponse);
      CHECK(!rig.client.has_image());
    }
  }
}

TEST(event_order_and_stale_ids) {
  Rig rig;
  const Bytes red = LoadSdkFixture("red");
  rig.client.RequestSync();
  rig.PollUntilOpen();
  const uint64_t id = rig.Last().id;
  // Body before the head.
  rig.client.OnBody(id, red.data(), 4);
  rig.client.OnEnd(id, av::EndReason::Complete);
  CHECK(rig.client.Poll() == R::BadResponse);
  // Events for an old id are ignored entirely.
  rig.client.RequestSync();
  rig.PollUntilOpen();
  rig.client.OnHead(id, 500, nullptr, 0, nullptr, 0);
  rig.client.OnEnd(id, av::EndReason::Failed);
  CHECK(rig.client.Poll() == R::None);
  // A second head on the right id is a protocol error.
  const std::string json = IdentityJson(kStillUrl, "1");
  rig.client.OnHead(rig.Last().id, 200, nullptr, 0, reinterpret_cast<const uint8_t*>(json.data()), json.size());
  rig.client.OnHead(rig.Last().id, 200, nullptr, 0, nullptr, 0);
  rig.client.OnEnd(rig.Last().id, av::EndReason::Complete);
  CHECK(rig.client.Poll() == R::BadResponse);
}

// ---- Servers that refuse ranges past the end (production HTTP 416) ----------------------------

// Every Range the client sent for `file` stayed inside it.
bool RangesInside(const Rig& rig, size_t fromOpen, size_t size) {
  for (size_t i = fromOpen; i < rig.transport.opens.size(); ++i) {
    const OpenCall& c = rig.transport.opens[i];
    if (c.range.empty()) continue;
    size_t first = 0, last = 0;
    if (!Rig::ParseRange(c.range, first, last) || first > last || last >= size) return false;
    if (c.max_body < last - first + 1) return false;
  }
  return true;
}

TEST(strict_server_real_files_never_asked_past_end) {
  struct F { const char* name; Bytes file; } files[] = {
      {"red 36 B", LoadSdkFixture("red")},
      {"white_bg_96 148 B", LoadTestFixture("white_bg_96")},
      {"gradient1600 17,292 B", LoadSdkFixture("gradient1600")},
      {"noise 28,906 B", LoadTestFixture("noise_120x80")},
  };
  for (const auto& f : files) {
    Rig rig;
    rig.strict_ranges = true;
    const R r = rig.SyncWith(IdentityJson(kStillUrl, "1700000000000"), f.file);
    if (r != R::Updated) std::printf("  file: %s result %d\n", f.name, static_cast<int>(r));
    CHECK(r == R::Updated);
    CHECK(RangesInside(rig, 0, f.file.size()));
    CHECK(rig.transport.opens.size() == 1 + FileRequests(f.file.size()));
    CHECK(rig.client.stats().last_http_status == 206 && rig.client.stats().failed_phase == 0);
  }
}

TEST(strict_server_chunk_boundaries) {
  // Synthetic RIFF files (they fail to decode; only the ranges matter here):
  // sizes on and around the header + n*4096 boundaries.
  for (size_t size : {13u, 4095u, 4096u, 4107u, 4108u, 4109u, 8203u, 8204u, 8205u, 65536u}) {
    Rig rig;
    rig.strict_ranges = true;
    const R r = rig.SyncWith(IdentityJson(kStillUrl, "1"), SyntheticRiff(size));
    if (r != R::DecodeFailed) std::printf("  size %zu result %d\n", size, static_cast<int>(r));
    CHECK(r == R::DecodeFailed);  // the download completed; not 416, not BadResponse
    CHECK(RangesInside(rig, 0, size));
    CHECK(rig.transport.opens.size() == 1 + FileRequests(size));
    CHECK(rig.client.stats().sync_file_bytes == size);
  }
  {
    Rig rig;  // exactly the 12-byte header: nothing more is requested
    rig.strict_ranges = true;
    CHECK(rig.SyncWith(IdentityJson(kStillUrl, "1"), SyntheticRiff(12)) == R::DecodeFailed);
    CHECK(rig.transport.opens.size() == 2);
  }
}

TEST(server_length_disagrees_with_riff_fails_closed) {
  const Bytes noise = LoadTestFixture("noise_120x80");
  const Bytes truncated(noise.begin(), noise.begin() + 20000);  // RIFF still says 28,906
  {
    Rig rig;  // Content-Range names the real length at the header: refused at once
    REQUIRE(Seed(rig, noise));
    const size_t opens = rig.transport.opens.size();
    CHECK(rig.SyncWith(IdentityJson(kStillUrl, "2"), truncated) == R::BadResponse);
    CHECK(rig.transport.opens.size() == opens + 2);
    const av::AvatarStats& st = rig.client.stats();
    CHECK(st.reported_total == 20000 && st.last_encoded == noise.size());
    CHECK(st.failed_phase == 2 && st.failed_offset == 0 && st.failed_length == 12);
    CHECK(StillGood(rig, 1));
  }
  {
    Rig rig;  // no Content-Range, strict server: the range past 20,000 gets 416 */20000
    REQUIRE(Seed(rig, noise));
    rig.strict_ranges = true;
    rig.content_range = false;
    CHECK(rig.SyncWith(IdentityJson(kStillUrl, "2"), truncated) == R::HttpError);
    const av::AvatarStats& st = rig.client.stats();
    CHECK(st.last_http_status == 416 && st.reported_total == 20000);
    CHECK(st.failed_phase == 2 && st.failed_offset == 12 + 4 * 4096 && st.failed_length == 4096);
    CHECK(st.sync_file_bytes == 12 + 4 * 4096);
    CHECK(StillGood(rig, 1));
  }
  {
    Rig rig;  // no Content-Range, clamping server: the short chunk is refused
    REQUIRE(Seed(rig, noise));
    rig.content_range = false;
    CHECK(rig.SyncWith(IdentityJson(kStillUrl, "2"), truncated) == R::BadResponse);
    CHECK(rig.client.stats().failed_offset == 12 + 4 * 4096);
    CHECK(StillGood(rig, 1));
  }
  {
    Rig rig;  // trailing bytes after the RIFF data: the lengths disagree, refused
    REQUIRE(Seed(rig, noise));
    Bytes longer = noise;
    longer.resize(noise.size() + 10, 0);
    CHECK(rig.SyncWith(IdentityJson(kStillUrl, "2"), longer) == R::BadResponse);
    CHECK(rig.client.stats().reported_total == noise.size() + 10);
    CHECK(StillGood(rig, 1));
  }
}

TEST(sync_diagnostics_split_identity_and_file) {
  Rig rig;
  const Bytes noise = LoadTestFixture("noise_120x80");
  const std::string json = IdentityJson(kStillUrl, "1700000000000");
  CHECK(rig.SyncWith(json, noise) == R::Updated);
  CHECK(rig.client.stats().sync_identity_bytes == json.size());
  CHECK(rig.client.stats().sync_file_bytes == noise.size());
  CHECK(rig.client.stats().bytes_received == json.size() + noise.size());
  // A 416 for the header: phase 2, offset 0, 12 bytes asked; nothing kept.
  StartDownload(rig);
  Respond(rig, 416, {{"Content-Range", "bytes */0"}}, {});
  CHECK(rig.client.Poll() == R::HttpError);
  const av::AvatarStats& st = rig.client.stats();
  CHECK(st.last_http_status == 416 && st.failed_phase == 2 && st.failed_offset == 0 && st.failed_length == 12);
  CHECK(st.reported_total == 0 && st.sync_file_bytes == 0);
  CHECK(st.sync_identity_bytes == IdentityJson(kStillUrl, "1700000000001").size());
  CHECK(StillGood(rig, 1));
  // An identity failure: phase 1; the counters restart with each sync.
  rig.client.RequestSync();
  rig.PollUntilOpen();
  rig.AnswerIdentity("{}", 503);
  CHECK(rig.client.Poll() == R::HttpError);
  CHECK(rig.client.stats().failed_phase == 1 && rig.client.stats().sync_file_bytes == 0);
}

// ---- A server that refuses every range (production: 416 "bytes */167936") ----------------------

TEST(range_refusing_server_falls_back_to_one_whole_get) {
  REQUIRE(std::strlen(kRangeErrorBody) == 78);
  const Bytes noise = LoadTestFixture("noise_120x80");
  Rig rig;
  rig.refuse_ranges = true;
  const std::string json = IdentityJson(kStillUrl, "1700000000000");
  CHECK(rig.SyncWith(json, noise) == R::Updated);
  const av::Image* img = rig.client.Acquire();
  CHECK(NoisePixelsExact(img));
  rig.client.Release(img);
  REQUIRE(rig.transport.opens.size() == 3);
  CHECK(rig.transport.opens[1].range == "bytes=0-11");  // refused 416
  CHECK(rig.transport.opens[2].path == kStillUrl);
  CHECK(rig.transport.opens[2].range.empty());          // the plain GET
  CHECK(rig.transport.opens[2].max_body == noise.size());  // exactly N: LinkCore resets past it
  const av::AvatarStats& st = rig.client.stats();
  CHECK(st.whole_fallbacks == 1 && st.reported_total == noise.size() && st.last_encoded == noise.size());
  CHECK(st.sync_identity_bytes == json.size() && st.sync_file_bytes == 78 + noise.size());
  CHECK(st.failed_phase == 0 && st.last_http_status == 200);
}

TEST(range_refusing_server_production_size) {
  // The production numbers: N = 167,936 (synthetic bytes: the download must
  // complete and reach the decoder, which then refuses the synthetic data).
  Rig rig;
  rig.refuse_ranges = true;
  const Bytes file = SyntheticRiff(167936);
  CHECK(rig.SyncWith(IdentityJson(kStillUrl, "1"), file) == R::DecodeFailed);
  CHECK(rig.client.stats().whole_fallbacks == 1);
  CHECK(rig.client.stats().sync_file_bytes == 78 + 167936);
  CHECK(rig.client.stats().last_encoded == 167936);
}

TEST(whole_get_fallback_stays_strict) {
  const Bytes noise = LoadTestFixture("noise_120x80");
  const std::string unsat = "bytes */" + std::to_string(noise.size());
  const Bytes err(kRangeErrorBody, kRangeErrorBody + 78);
  using H = std::vector<std::pair<std::string, std::string>>;
  // Leaves the plain GET open (after the 416 for the header range).
  auto toWhole = [&](Rig& rig, const char* rev) {
    StartDownload(rig, rev);
    Respond(rig, 416, {{"Content-Range", unsat}}, err);
    CHECK(rig.PollUntilOpen() == R::None);
    CHECK(rig.Last().range.empty());
  };
  struct Case {
    const char* what;
    int status;
    H headers;
    Bytes body;
    R expect;
  } cases[] = {
      {"short", 200, {}, Bytes(noise.begin(), noise.end() - 1), R::BadResponse},
      {"long", 200, {}, [&] { Bytes b = noise; b.push_back(0); return b; }(), R::BadResponse},
      {"206 to a GET without Range", 206, {}, noise, R::BadResponse},
      {"416 again", 416, {{"Content-Range", unsat}}, err, R::HttpError},
      {"500", 500, {}, err, R::HttpError},
      {"inconsistent Content-Range", 200, {{"Content-Range", "bytes 0-28905/28907"}}, noise, R::BadResponse},
      {"RIFF disagrees with N", 200, {}, SyntheticRiff(noise.size() - 4), R::BadResponse},
      {"Content-Length disagrees", 200, {{"Content-Length", "28907"}}, noise, R::BadResponse},
      {"Content-Length garbage", 200, {{"Content-Length", "28906x"}}, noise, R::BadResponse},
      {"Content-Length twice", 200, {{"Content-Length", "28906"}, {"content-length", "28906"}}, noise,
       R::BadResponse},
  };
  Rig rig;
  REQUIRE(Seed(rig, noise));
  int n = 0;
  for (const auto& c : cases) {
    toWhole(rig, std::to_string(1700000000100 + n++).c_str());
    Respond(rig, c.status, c.headers, c.body);
    const R r = rig.client.Poll();
    if (r != c.expect) std::printf("  case: %s -> %d\n", c.what, static_cast<int>(r));
    CHECK(r == c.expect);
    CHECK(StillGood(rig, 1));
    CHECK(rig.client.phase() == av::Phase::Idle);  // one fallback per download: no loop
  }
  {
    Rig r2;  // a 416 without Content-Range, or naming more than 512 KiB: no fallback
    for (const char* cr : {"", "bytes */524289", "bytes */11", "bytes */*"}) {
      StartDownload(r2);
      H h;
      if (*cr) h.emplace_back("Content-Range", cr);
      Respond(r2, 416, h, err);
      CHECK(r2.client.Poll() == R::HttpError);
      CHECK(r2.client.stats().whole_fallbacks == 0);
    }
  }
  {
    Rig r5;  // no room for N bytes: NoMemory before anything is opened
    REQUIRE(Seed(r5, noise));
    StartDownload(r5, "1700000000997");
    const size_t opens = r5.transport.opens.size();
    TheArena().taken_by_others = TheArena().capacity - TheArena().live - kReserve - 1000;
    Respond(r5, 416, {{"Content-Range", unsat}}, err);
    CHECK(r5.client.Poll() == R::NoMemory);
    TheArena().taken_by_others = 0;
    CHECK(r5.transport.opens.size() == opens);
    CHECK(StillGood(r5, 1));
  }
  {
    Rig r6;  // a credential rotation during the plain GET: cancelled, image kept
    REQUIRE(Seed(r6, noise));
    toWhole(r6, "1700000000996");
    r6.gens.cred = 7;
    CHECK(r6.client.Poll() == R::Cancelled);
    CHECK(r6.transport.cancels.back() == r6.Last().id);
    CHECK(StillGood(r6, 1));
  }
  {
    Rig r3;  // the owner changes during the plain GET: cancelled, nothing shown
    REQUIRE(Seed(r3, noise));
    toWhole(r3, "1700000000999");
    r3.gens.owner = 2;
    CHECK(r3.client.Poll() == R::OwnerChanged);
    CHECK(r3.transport.cancels.back() == r3.Last().id);
    CHECK(!r3.client.has_image());
  }
  {
    Rig r4;  // a slow body that keeps arriving is not cut at 10 s; a stalled one is
    REQUIRE(Seed(r4, noise));
    toWhole(r4, "1700000000998");
    const uint64_t id = r4.Last().id;
    r4.client.OnHead(id, 200, nullptr, 0, noise.data(), 1000);
    for (size_t off = 1000; off < 20000; off += 1000) {
      r4.clock.now += 3000;  // 57 s in total, under the 60 s download deadline
      CHECK(r4.client.Poll() == R::None);
      r4.client.OnBody(id, noise.data() + off, 1000);
    }
    r4.clock.now += 10000;  // then nothing for 10 s
    CHECK(r4.client.Poll() == R::Timeout);
    CHECK(StillGood(r4, 1));
  }
}

TEST(error_code_and_accept_ranges_diagnostics) {
  const Bytes noise = LoadTestFixture("noise_120x80");
  {
    Rig rig;
    rig.refuse_ranges = true;
    CHECK(rig.SyncWith(IdentityJson(kStillUrl, "1"), noise) == R::Updated);
    CHECK(std::string(rig.client.stats().http_error_code) == "range_not_satisfiable");
  }
  struct Case {
    const char* body;
    const char* code;
  } cases[] = {
      {"{\"ok\":false,\"error\":{\"code\":\"not_found\",\"message\":\"x\"}}", "not_found"},
      {"{\"code\" : \"E.range-1\"}", "E.range-1"},
      {"{\"code\":\"has space\"}", ""},
      {"{\"code\":\"/api/gadget/identity/avatar?x\"}", ""},  // never a URL
      {"{\"code\":12}", ""},
      {"{\"code\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}", ""},  // > 48
      {"not json", ""},
  };
  for (const auto& c : cases) {
    Rig rig;
    StartDownload(rig);
    Respond(rig, 404, {{"Accept-Ranges", "none"}}, Bytes(c.body, c.body + std::strlen(c.body)));
    CHECK(rig.client.Poll() == R::HttpError);
    if (std::string(rig.client.stats().http_error_code) != c.code) std::printf("  body: %s\n", c.body);
    CHECK(std::string(rig.client.stats().http_error_code) == c.code);
    CHECK(rig.client.stats().accept_ranges == av::AvatarStats::AcceptRanges::None);
  }
  {
    Rig rig;  // identity errors classify too; a new sync clears both
    rig.client.RequestSync();
    rig.PollUntilOpen();
    rig.AnswerIdentity("{\"ok\":false,\"error\":{\"code\":\"unauthorized\"}}", 401);
    CHECK(rig.client.Poll() == R::HttpError);
    CHECK(std::string(rig.client.stats().http_error_code) == "unauthorized");
    CHECK(rig.SyncWith(IdentityJson(kStillUrl, "1"), noise) == R::Updated);
    CHECK(rig.client.stats().http_error_code[0] == '\0');
  }
}

// ---- Deadlines, open failures, coalescing ----------------------------------------------------

TEST(request_and_download_deadlines) {
  Rig rig;
  const Bytes noise = LoadTestFixture("noise_120x80");
  REQUIRE(Seed(rig, noise));
  rig.client.RequestSync();
  rig.PollUntilOpen();
  rig.clock.now += 9999;
  CHECK(rig.client.Poll() == R::None);
  rig.clock.now += 1;
  CHECK(rig.client.Poll() == R::Timeout);
  REQUIRE(!rig.transport.cancels.empty());
  CHECK(rig.transport.cancels.back() == rig.Last().id);
  CHECK(StillGood(rig, 1));
  // The whole download: 60 s even when each chunk comes in time.
  StartDownload(rig);
  for (int i = 0; i < 6; ++i) {
    rig.clock.now += 9000;
    rig.AnswerRange(noise);
    CHECK(rig.PollUntilOpen() == R::None);
  }
  rig.clock.now += 6000;  // 60 s since the download began
  CHECK(rig.client.Poll() == R::Timeout);
  CHECK(StillGood(rig, 1));
}

TEST(open_busy_retries_failed_reports) {
  Rig rig;
  rig.transport.busy_next = 3;
  rig.client.RequestSync();
  for (int i = 0; i < 3; ++i) CHECK(rig.client.Poll() == R::None);
  CHECK(rig.transport.opens.empty());
  CHECK(rig.client.Poll() == R::None);
  CHECK(rig.transport.opens.size() == 1);
  rig.client.Cancel();
  CHECK(rig.client.last_result() == R::Cancelled);
  rig.transport.fail_next = true;
  rig.client.RequestSync();
  CHECK(rig.client.Poll() == R::TransportError);
}

TEST(sync_requests_coalesce) {
  Rig rig;
  const Bytes red = LoadSdkFixture("red");
  rig.client.RequestSync();
  rig.PollUntilOpen();
  rig.client.RequestSync();
  rig.client.RequestSync();
  CHECK(rig.client.sync_pending());
  rig.AnswerIdentity(IdentityJson(kStillUrl, "9"));
  rig.PollUntilOpen();
  rig.AnswerRange(red);  // the RIFF header
  rig.PollUntilOpen();
  rig.AnswerRange(red);  // the rest
  CHECK(rig.client.Poll() == R::Updated);
  CHECK(rig.client.Poll() == R::None);  // the queued sync starts
  CHECK(rig.transport.opens.back().path == "/api/gadget/identity");
  rig.AnswerIdentity(IdentityJson(kStillUrl, "9"));
  CHECK(rig.client.Poll() == R::UpToDate);
  CHECK(!rig.client.sync_pending());
}

// ---- Generations ------------------------------------------------------------------------------

TEST(owner_change_cancels_and_drops) {
  Rig rig;
  const Bytes noise = LoadTestFixture("noise_120x80");
  REQUIRE(Seed(rig, noise));
  StartDownload(rig);
  rig.AnswerRange(noise);
  rig.PollUntilOpen();  // second chunk open; the encoded buffer is held
  CHECK(giga_avatar_backing_live_blocks() >= 2);
  rig.gens.owner = 2;
  CHECK(rig.client.Poll() == R::OwnerChanged);
  CHECK(rig.transport.cancels.back() == rig.Last().id);
  CHECK(!rig.client.has_image());
  CHECK(rig.client.Acquire() == nullptr);
  CHECK(giga_avatar_backing_live_blocks() == 0);
  // Late events for the cancelled request change nothing.
  rig.AnswerRange(noise);
  CHECK(rig.client.Poll() == R::None);
}

TEST(owner_change_while_idle_drops_on_acquire) {
  Rig rig;
  const Bytes noise = LoadTestFixture("noise_120x80");
  REQUIRE(Seed(rig, noise));
  const av::Image* pinned = rig.client.Acquire();
  rig.gens.owner = 7;
  CHECK(rig.client.Acquire() == nullptr);  // never handed to the next owner
  CHECK(!rig.client.has_image());
  CHECK(NoisePixelsExact(pinned));         // a reader's pin stays valid
  rig.client.Release(pinned);
}

TEST(credential_change_cancels_keeps_image) {
  Rig rig;
  const Bytes noise = LoadTestFixture("noise_120x80");
  REQUIRE(Seed(rig, noise));
  StartDownload(rig);
  rig.gens.cred = 5;
  CHECK(rig.client.Poll() == R::Cancelled);
  CHECK(rig.transport.cancels.back() == rig.Last().id);
  CHECK(StillGood(rig, 1));
  CHECK(rig.SyncWith(IdentityJson(kStillUrl, "1700000000000"), noise) == R::UpToDate);
}

TEST(clear_drops_image_and_identity) {
  Rig rig;
  const Bytes noise = LoadTestFixture("noise_120x80");
  REQUIRE(Seed(rig, noise));
  rig.client.Clear();
  CHECK(!rig.client.has_image());
  const size_t opens = rig.transport.opens.size();
  CHECK(rig.SyncWith(IdentityJson(kStillUrl, "1700000000000"), noise) == R::Updated);
  CHECK(rig.transport.opens.size() == opens + 10);  // not "up to date" from the old identity
}

// ---- Decode, budget, matte ------------------------------------------------------------------------

TEST(decode_sdk_fixtures) {
  {
    Rig rig;
    const Bytes g = LoadSdkFixture("gradient1600");
    REQUIRE(g.size() == 17292);
    CHECK(rig.SyncWith(IdentityJson(kStillUrl, "1"), g) == R::Updated);
    const av::Image* img = rig.client.Acquire();
    CHECK(img != nullptr && img->width == 466 && img->height == 466);  // scaled, never cropped
    rig.client.Release(img);
    CHECK(rig.transport.opens.size() == 1 + FileRequests(g.size()));
  }
  {
    Rig rig;
    CHECK(rig.SyncWith(IdentityJson(kStillUrl, "1"), LoadSdkFixture("alpha")) == R::Updated);
    const av::Image* img = rig.client.Acquire();
    CHECK(img != nullptr && img->pixels[0] == 0x0010 && img->alpha == nullptr);  // onto black
    rig.client.Release(img);
  }
  {
    Rig rig;
    const Bytes noise = LoadTestFixture("noise_120x80");
    REQUIRE(Seed(rig, noise));
    CHECK(rig.SyncWith(IdentityJson(kStillUrl, "2"), LoadSdkFixture("animated")) == R::DecodeFailed);
    CHECK(rig.client.stats().decode_error != nullptr);
    CHECK(StillGood(rig, 1));
    // Valid RIFF/WEBP framing around corrupt data.
    Bytes broken = noise;
    for (size_t i = 40; i < broken.size(); i += 7) broken[i] ^= 0x5A;
    CHECK(rig.SyncWith(IdentityJson(kStillUrl, "3"), broken) == R::DecodeFailed);
    CHECK(StillGood(rig, 1));
  }
}

TEST(budget_and_reserve_fail_closed) {
  Rig rig;
  const Bytes noise = LoadTestFixture("noise_120x80");
  REQUIRE(Seed(rig, noise));
  // The arena can hold the download but not the reserve on top.
  TheArena().taken_by_others = TheArena().capacity - TheArena().live - kReserve - 20000;
  CHECK(rig.SyncWith(IdentityJson(kStillUrl, "2"), LoadSdkFixture("gradient1600")) == R::NoMemory);
  CHECK(StillGood(rig, 1));
  TheArena().taken_by_others = 0;
  // Allocation failures at every point (encoded buffer, decoder, output,
  // image record): never a partial image, never a leak, last good kept.
  // libwebp reports some internal allocation failures as a bitstream error,
  // which avatar_webp.c maps to "decode_failed": both outcomes fail closed.
  const Bytes g = LoadSdkFixture("gradient1600");
  int noMemory = 0;
  for (long n = 0; n < 40; ++n) {
    TheArena().fail_after = n;
    const R r = rig.SyncWith(IdentityJson(kStillUrl, std::to_string(100 + n)), g);
    TheArena().fail_after = -1;
    CHECK(r == R::NoMemory || r == R::DecodeFailed || r == R::Updated);
    if (r == R::Updated) break;
    noMemory += r == R::NoMemory ? 1 : 0;
    CHECK(StillGood(rig, 1));
  }
  CHECK(noMemory >= 1);
  const av::Image* img = rig.client.Acquire();
  CHECK(img != nullptr && img->width == 466);  // the sweep ended in a good decode
  rig.client.Release(img);
  CHECK(noMemory >= 3);
}

TEST(matte_option_reuses_sdk_matte) {
  const Bytes white = LoadTestFixture("white_bg_96");
  {
    av::AvatarLimits l;
    l.white_matte = true;
    Rig rig(l);
    CHECK(rig.SyncWith(IdentityJson(kStillUrl, "1"), white) == R::Updated);
    const av::Image* img = rig.client.Acquire();
    REQUIRE(img != nullptr);
    CHECK(img->width == 96 && img->height == 96);
    REQUIRE(img->alpha != nullptr);
    CHECK(img->alpha[0] == 0 && img->alpha[95] == 0);        // background removed
    CHECK(img->alpha[48 * 96 + 48] == 255);                  // figure kept
    CHECK(img->pixels[48 * 96 + 48] == Rgb565(32, 64, 160));
    rig.client.Release(img);
  }
  {
    Rig rig;  // off by default: no alpha, original pixels
    CHECK(rig.SyncWith(IdentityJson(kStillUrl, "1"), white) == R::Updated);
    const av::Image* img = rig.client.Acquire();
    CHECK(img != nullptr && img->alpha == nullptr && img->pixels[0] == 0xFFFF);
    rig.client.Release(img);
  }
}

// ---- Construction, allocator, cache capacity ---------------------------------------------------

TEST(client_and_allocator_validation) {
  FakeTransport t;
  FakeClock c;
  FakeGens g;
  std::vector<uint8_t> small(100), chunk(4096);
  av::Client bad(t, c, g, small.data(), small.size(), chunk.data(), chunk.size());
  CHECK(!bad.valid());
  bad.RequestSync();
  CHECK(bad.Poll() == R::None && t.opens.empty());
  av::AvatarLimits big;
  big.chunk_bytes = 4097;
  std::vector<uint8_t> id(av::kIdentityMaxBytes);
  av::Client bad2(t, c, g, id.data(), id.size(), chunk.data(), chunk.size(), big);
  CHECK(!bad2.valid());
  // The allocator cannot change under live blocks.
  void* p = giga_avatar_backing_alloc(10);
  REQUIRE(p != nullptr);
  giga_avatar_allocator_t other{&TheArena(), &Arena::Alloc, &Arena::Free, nullptr, 0};
  CHECK(!giga_avatar_set_allocator(&other));
  giga_avatar_backing_free(p);
  giga_avatar_allocator_t missing{nullptr, nullptr, nullptr, nullptr, 0};
  CHECK(!giga_avatar_set_allocator(&missing));
  CHECK(giga_avatar_backing_alloc(0) == nullptr);
}

TEST(cache_capacity_limits) {
  CHECK(!av::CacheCapacitySufficient(128u * 1024u, 466, 466));  // the GIGA's third QSPI partition
  const size_t need = 2 * (704 + 466u * 466u * 2u) + 704;
  CHECK(av::CacheCapacitySufficient(need, 466, 466));
  CHECK(!av::CacheCapacitySufficient(need - 1, 466, 466));
  CHECK(!av::CacheCapacitySufficient(1u << 30, 467, 10));
  CHECK(!av::CacheCapacitySufficient(1u << 30, 0, 10));
}

}  // namespace giga::avatar_test
