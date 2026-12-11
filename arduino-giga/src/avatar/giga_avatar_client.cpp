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

#include "giga_avatar_client.h"

#include <cstdio>
#include <cstring>
#include <new>
#include <type_traits>

#include "giga_avatar_alloc.h"

extern "C" {
#include "../../third_party/sdk_avatar/muse_avatar_matte.h"
#include "../../third_party/sdk_avatar/avatar_webp.h"

// src/avatar/shared/giga_avatar_identity.c (main's Gadget-API parser).
int giga_avatar_identity_parse(const char* json, size_t len, char* path, size_t path_cap,
                               char* revision, size_t revision_cap);
bool giga_avatar_identity_url_ok(const char* url, size_t cap);
const char* giga_avatar_identity_path(void);
}

namespace giga::avatar {
namespace {

constexpr size_t kCacheHeaderBytes = 704;  // sizeof(avatar_cache_header_t), PR539

void Zero(void* p, size_t n) noexcept {
  if (p == nullptr) return;
  volatile uint8_t* b = static_cast<volatile uint8_t*>(p);
  for (size_t i = 0; i < n; ++i) b[i] = 0;
}

[[nodiscard]] bool IEquals(const char* a, size_t alen, const char* b) noexcept {
  const size_t blen = std::strlen(b);
  if (alen != blen) return false;
  for (size_t i = 0; i < alen; ++i) {
    char x = a[i], y = b[i];
    if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
    if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
    if (x != y) return false;
  }
  return true;
}

// Strict decimal: one or more digits, no sign, no overflow.
[[nodiscard]] bool ParseSize(const char*& p, size_t& out) noexcept {
  if (*p < '0' || *p > '9') return false;
  size_t v = 0;
  while (*p >= '0' && *p <= '9') {
    const size_t d = static_cast<size_t>(*p - '0');
    if (v > (SIZE_MAX - d) / 10) return false;
    v = v * 10 + d;
    ++p;
  }
  out = v;
  return true;
}

[[nodiscard]] uint32_t Le32(const uint8_t* p) noexcept {
  return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 |
      static_cast<uint32_t>(p[2]) << 16 | static_cast<uint32_t>(p[3]) << 24;
}

}  // namespace

struct Client::Record {
  Image image;              // first: Release() maps the pointer back
  uint16_t* raw_pixels;     // decoder output (muse_webp_malloc)
  uint16_t* display;        // matted copy (muse_webp_malloc), or NULL
  uint8_t* alpha;           // matte A8 (muse_webp_malloc), or NULL
  int refs;
  bool matte_pending;
};
static_assert(std::is_trivially_destructible<Image>::value, "Record is freed as raw memory");

bool CacheCapacitySufficient(size_t capacityBytes, int width, int height) noexcept {
  if (width < 1 || height < 1 || width > kMaxEdge || height > kMaxEdge) return false;
  const size_t slot = kCacheHeaderBytes + static_cast<size_t>(width) * static_cast<size_t>(height) * 2;
  return capacityBytes >= 2 * slot + kCacheHeaderBytes;
}

Client::Client(Transport& transport, Clock& clock, Generations& generations,
               uint8_t* identityBuffer, size_t identityCap, uint8_t* chunkBuffer, size_t chunkCap,
               const AvatarLimits& limits) noexcept
    : transport_(transport),
      clock_(clock),
      gens_(generations),
      identity_(identityBuffer),
      identityCap_(identityCap),
      chunk_(chunkBuffer),
      chunkCap_(chunkCap),
      limits_(limits) {
  valid_ = identity_ != nullptr && identityCap_ >= kIdentityMaxBytes && chunk_ != nullptr &&
      limits_.chunk_bytes >= kRiffHeaderBytes && limits_.chunk_bytes <= kChunkMaxBytes &&
      chunkCap_ >= limits_.chunk_bytes && limits_.request_timeout_ms != 0 &&
      limits_.download_deadline_ms != 0;
  if (valid_) {
    identityCap_ = kIdentityMaxBytes;  // the parser's bound, whatever was lent
  }
}

Client::~Client() noexcept {
  AbortRequest();
  FreeDownload();
  DropPublished();
}

// ---- Public API ---------------------------------------------------------------------

void Client::RequestSync() noexcept { pending_ = true; }

void Client::Cancel() noexcept {
  pending_ = false;
  if (phase_ != Phase::Idle) {
    AbortRequest();
    (void)Finish(SyncResult::Cancelled);
  }
}

void Client::Clear() noexcept {
  DropPublished();
}

const Image* Client::Acquire() noexcept {
  if (published_ == nullptr) return nullptr;
  if (published_->image.owner_generation != gens_.Owner()) {
    DropPublished();  // never shown to the next owner
    return nullptr;
  }
  ++published_->refs;
  return &published_->image;
}

void Client::Release(const Image* image) noexcept {
  if (image == nullptr) return;
  // Image is Record's first member.
  Unref(reinterpret_cast<Record*>(const_cast<Image*>(image)));
}

// ---- Transport events (record only) ------------------------------------------------------

void Client::OnHead(uint64_t id, int status, const HeaderField* headers, size_t count,
                    const uint8_t* body, size_t len) noexcept {
  if (req_ != ReqState::Open || id != reqId_) return;
  if (reqHead_) {
    reqProtocolError_ = true;
    return;
  }
  reqHead_ = true;
  reqStatus_ = status;
  for (size_t i = 0; headers != nullptr && i < count; ++i) {
    const HeaderField& h = headers[i];
    if (h.name != nullptr && h.value != nullptr && IEquals(h.name, h.name_len, "accept-ranges")) {
      reqAcceptRanges_ = IEquals(h.value, h.value_len, "bytes")  ? AvatarStats::AcceptRanges::Bytes
                         : IEquals(h.value, h.value_len, "none") ? AvatarStats::AcceptRanges::None
                                                                 : AvatarStats::AcceptRanges::Other;
      continue;
    }
    if (h.name != nullptr && h.value != nullptr && IEquals(h.name, h.name_len, "content-length")) {
      char digits[24];
      size_t v = 0;
      const char* p = digits;
      if (reqLengthPresent_ || h.value_len == 0 || h.value_len >= sizeof(digits)) {
        reqLengthBad_ = true;
      } else {
        std::memcpy(digits, h.value, h.value_len);
        digits[h.value_len] = '\0';
        if (!ParseSize(p, v) || *p != '\0') reqLengthBad_ = true;
      }
      reqLengthPresent_ = true;
      reqContentLength_ = v;
      continue;
    }
    if (h.name == nullptr || !IEquals(h.name, h.name_len, "content-range")) continue;
    if (contentRangePresent_ || h.value == nullptr || h.value_len >= sizeof(contentRange_)) {
      contentRangeTooLong_ = true;  // repeated or unusable: refused at completion
      continue;
    }
    std::memcpy(contentRange_, h.value, h.value_len);
    contentRange_[h.value_len] = '\0';
    contentRangePresent_ = true;
  }
  OnBody(id, body, len);
}

void Client::OnBody(uint64_t id, const uint8_t* data, size_t len) noexcept {
  if (req_ != ReqState::Open || id != reqId_ || len == 0) return;
  if (!reqHead_ || data == nullptr) {
    reqProtocolError_ = true;
    return;
  }
  uint8_t* buf = phase_ == Phase::Identity ? identity_ : whole_ ? encoded_ : chunk_;
  if (reqOverflow_ || buf == nullptr || len > reqCap_ - reqLen_) {
    reqOverflow_ = true;  // more than asked for: refused at completion
    return;
  }
  std::memcpy(buf + reqLen_, data, len);
  reqLen_ += len;
  if (whole_) reqDeadline_ = clock_.NowMs() + limits_.request_timeout_ms;  // progress
  stats_.bytes_received += len;
  (phase_ == Phase::Identity ? stats_.sync_identity_bytes : stats_.sync_file_bytes) += len;
}

void Client::OnEnd(uint64_t id, EndReason reason) noexcept {
  if (req_ != ReqState::Open || id != reqId_) return;
  reqEnd_ = reason;
  req_ = ReqState::Done;
}

// ---- Poll --------------------------------------------------------------------------------

SyncResult Client::Poll() noexcept {
  if (!valid_) return SyncResult::None;
  const uint32_t owner = gens_.Owner();
  const uint32_t cred = gens_.Credential();
  if (published_ != nullptr && published_->image.owner_generation != owner) {
    DropPublished();
  }
  if (phase_ != Phase::Idle) {
    if (owner != ownerGen_) {
      AbortRequest();
      return Finish(SyncResult::OwnerChanged);
    }
    if (cred != credGen_) {
      AbortRequest();
      return Finish(SyncResult::Cancelled);
    }
  }
  const uint64_t now = clock_.NowMs();
  if (phase_ == Phase::Idle) {
    if (!pending_) return SyncResult::None;
    pending_ = false;
    ownerGen_ = owner;
    credGen_ = cred;
    stats_.sync_identity_bytes = stats_.sync_file_bytes = stats_.reported_total = 0;
    stats_.failed_phase = 0;
    stats_.failed_offset = stats_.failed_length = 0;
    stats_.http_error_code[0] = '\0';
    stats_.accept_ranges = AvatarStats::AcceptRanges::Unknown;
    StartIdentity(now);
  }

  if (req_ == ReqState::WantOpen && !OpenCurrent(now)) {
    return last_;
  }
  if (req_ == ReqState::Open) {
    if (now >= reqDeadline_ || (phase_ == Phase::Download && now >= downloadDeadline_)) {
      AbortRequest();
      return Finish(SyncResult::Timeout);
    }
    return SyncResult::None;
  }
  if (req_ == ReqState::Done) {
    req_ = ReqState::None;
    return phase_ == Phase::Identity ? OnIdentityDone() : OnChunkDone();
  }
  return SyncResult::None;
}

void Client::StartIdentity(uint64_t now) noexcept {
  (void)now;
  phase_ = Phase::Identity;
  req_ = ReqState::WantOpen;
  reqWant_ = reqCap_ = identityCap_;
  range_[0] = '\0';
}

// Every Range names bytes that exist. The file's length is unknown until its
// RIFF header arrives, so the first request asks for exactly that header
// (bytes=0-11: present in any WebP); every later one ends at or before the
// last byte the header announced. A server that refuses ranges reaching past
// the end of the file (416, not clamped as RFC 9110 allows) then serves the
// whole download. The first request still takes a whole-file 200 of up to
// one chunk from a server that ignores Range.
void Client::StartChunk(uint64_t now) noexcept {
  (void)now;
  const size_t chunk = limits_.chunk_bytes;
  if (offset_ == 0) {
    reqWant_ = kRiffHeaderBytes;
    reqCap_ = chunk;
  } else {
    reqWant_ = total_ - offset_ < chunk ? total_ - offset_ : chunk;
    reqCap_ = reqWant_;
  }
  std::snprintf(range_, sizeof(range_), "bytes=%zu-%zu", offset_, offset_ + reqWant_ - 1);
  req_ = ReqState::WantOpen;
}

bool Client::OpenCurrent(uint64_t now) noexcept {
  if (phase_ == Phase::Download && now >= downloadDeadline_) {
    (void)Finish(SyncResult::Timeout);
    return false;
  }
  HeaderField range{"Range", 5, range_, std::strlen(range_)};
  const bool download = phase_ == Phase::Download;
  const bool ranged = download && !whole_;
  const char* path = download ? path_ : giga_avatar_identity_path();
  const OpenResult r = transport_.Open(path, ranged ? &range : nullptr, ranged ? 1 : 0, reqCap_);
  if (r.status == OpenStatus::Busy) {
    return true;  // still WantOpen: next Poll
  }
  if (r.status != OpenStatus::Opened || r.id == 0) {
    (void)Finish(SyncResult::TransportError);
    return false;
  }
  req_ = ReqState::Open;
  reqId_ = r.id;
  reqDeadline_ = now + limits_.request_timeout_ms;
  reqStatus_ = 0;
  reqHead_ = reqOverflow_ = reqProtocolError_ = false;
  reqLen_ = 0;
  contentRangePresent_ = contentRangeTooLong_ = false;
  contentRange_[0] = '\0';
  reqAcceptRanges_ = AvatarStats::AcceptRanges::Unknown;
  reqLengthBad_ = reqLengthPresent_ = false;
  reqContentLength_ = 0;
  if (download) {
    ++stats_.file_reads;
  } else {
    ++stats_.identity_reads;
  }
  return true;
}

SyncResult Client::OnIdentityDone() noexcept {
  stats_.last_http_status = reqStatus_;
  if (reqEnd_ != EndReason::Complete) {
    return Finish(reqEnd_ == EndReason::TooLarge ? SyncResult::BadResponse
                  : reqEnd_ == EndReason::Timeout ? SyncResult::Timeout
                                                  : SyncResult::TransportError);
  }
  if (reqProtocolError_ || reqOverflow_ || !reqHead_) return Finish(SyncResult::BadResponse);
  if (reqStatus_ != 200) {
    NoteErrorResponse(identity_, reqLen_);
    return Finish(SyncResult::HttpError);
  }
  char path[kPathCap];
  char revision[kRevisionCap];
  const int available = giga_avatar_identity_parse(reinterpret_cast<const char*>(identity_),
                                                   reqLen_, path, sizeof(path), revision,
                                                   sizeof(revision));
  Zero(identity_, identityCap_);
  if (available == 0) return Finish(SyncResult::Absent);
  if (available != 1 || !giga_avatar_identity_url_ok(path, sizeof(path))) {
    return Finish(SyncResult::InvalidIdentity);
  }
  if (published_ != nullptr && revision[0] != '\0' && std::strcmp(path, goodPath_) == 0 &&
      std::strcmp(revision, goodRevision_) == 0) {
    return Finish(SyncResult::UpToDate);
  }
  std::memcpy(path_, path, sizeof(path_));
  std::memcpy(revision_, revision, sizeof(revision_));
  phase_ = Phase::Download;
  offset_ = 0;
  total_ = 0;
  whole_ = wholeTried_ = false;
  downloadDeadline_ = clock_.NowMs() + limits_.download_deadline_ms;
  StartChunk(clock_.NowMs());
  return SyncResult::None;
}

bool Client::ContentRangeOk(size_t first, size_t last, size_t total) const noexcept {
  if (contentRangeTooLong_) return false;
  if (!contentRangePresent_) return true;  // as avatar_sync.c: lengths are checked instead
  const char* p = contentRange_;
  if (std::strncmp(p, "bytes ", 6) != 0) return false;
  p += 6;
  size_t a = 0, b = 0, c = 0;
  if (!ParseSize(p, a) || *p++ != '-' || !ParseSize(p, b) || *p++ != '/' || !ParseSize(p, c) ||
      *p != '\0') {
    return false;
  }
  return a == first && b == last && c == total;
}

// The complete length a Content-Range names: "bytes a-b/N" (206) or
// "bytes */N" (416). 0 when absent, repeated, unknown ("/*") or malformed.
size_t Client::ReportedTotal() const noexcept {
  if (!contentRangePresent_ || contentRangeTooLong_) return 0;
  const char* p = contentRange_;
  if (std::strncmp(p, "bytes ", 6) != 0) return 0;
  p += 6;
  size_t a = 0, b = 0, n = 0;
  if (*p == '*') {
    ++p;
  } else if (!ParseSize(p, a) || *p++ != '-' || !ParseSize(p, b)) {
    return 0;
  }
  if (*p++ != '/' || !ParseSize(p, n) || *p != '\0') return 0;
  return n;
}

SyncResult Client::OnChunkDone() noexcept {
  stats_.last_http_status = reqStatus_;
  if (reqEnd_ != EndReason::Complete) {
    return Finish(reqEnd_ == EndReason::TooLarge ? SyncResult::BadResponse
                  : reqEnd_ == EndReason::Timeout ? SyncResult::Timeout
                                                  : SyncResult::TransportError);
  }
  if (reqProtocolError_ || reqOverflow_ || !reqHead_) return Finish(SyncResult::BadResponse);
  const size_t reported = ReportedTotal();
  if (reported != 0) stats_.reported_total = reported;
  if (whole_) return OnWholeDone();
  const bool whole = reqStatus_ == 200;
  stats_.accept_ranges = reqAcceptRanges_;
  if (reqStatus_ == 416 && offset_ == 0 && !wholeTried_ && reported >= kRiffHeaderBytes &&
      reported <= kEncodedMaxBytes) {
    // The server refused even bytes=0-11 of a file it says holds N bytes
    // (observed: 416 "bytes */N" for every range). Fetch it once with a plain
    // GET instead, streamed into a buffer of exactly N bytes; the reply must
    // be a 200 of exactly N bytes whose RIFF header announces N.
    NoteErrorResponse(chunk_, reqLen_);  // the 416's code, kept for diagnostics
    total_ = reported;
    budget_ = AllocationBudget(total_ + kWorkspaceBytes);
    encoded_ = budget_ != 0 ? static_cast<uint8_t*>(giga_avatar_backing_alloc(total_)) : nullptr;
    if (encoded_ == nullptr) return Finish(SyncResult::NoMemory);
    wholeTried_ = true;
    ++stats_.whole_fallbacks;
    Zero(chunk_, reqCap_);
    StartWhole();
    return SyncResult::None;
  }
  if (!(reqStatus_ == 206 || (whole && offset_ == 0))) {
    NoteErrorResponse(chunk_, reqLen_);
    return Finish(SyncResult::HttpError);
  }
  const size_t len = reqLen_;
  if (offset_ == 0) {
    if (len < kRiffHeaderBytes || std::memcmp(chunk_, "RIFF", 4) != 0 ||
        std::memcmp(chunk_ + 8, "WEBP", 4) != 0) {
      return Finish(SyncResult::BadResponse);
    }
    const uint32_t riff = Le32(chunk_ + 4);
    if (riff < 4 || riff > kEncodedMaxBytes - 8) return Finish(SyncResult::BadResponse);
    const size_t total = static_cast<size_t>(riff) + 8;
    stats_.last_encoded = total;
    // A 200 carries the whole file; a 206 exactly the 12 header bytes asked
    // for, and its Content-Range (when sent) the RIFF total as the length.
    if (whole ? len != total
              : (len != kRiffHeaderBytes || !ContentRangeOk(0, kRiffHeaderBytes - 1, total))) {
      return Finish(SyncResult::BadResponse);
    }
    total_ = total;
    budget_ = AllocationBudget(total + kWorkspaceBytes);
    encoded_ = budget_ != 0 ? static_cast<uint8_t*>(giga_avatar_backing_alloc(total)) : nullptr;
    if (encoded_ == nullptr) return Finish(SyncResult::NoMemory);
  } else if (len != reqWant_ || !ContentRangeOk(offset_, offset_ + len - 1, total_)) {
    return Finish(SyncResult::BadResponse);
  }
  std::memcpy(encoded_ + offset_, chunk_, len);
  offset_ += len;
  Zero(chunk_, reqCap_);
  if (offset_ < total_) {
    StartChunk(clock_.NowMs());
    return SyncResult::None;
  }
  return DecodeAndPublish();
}

// A non-2xx body's JSON "code" (top level, or inside "error"), kept only when
// it is a plain token; the body itself is never kept or logged.
void Client::NoteErrorResponse(const uint8_t* body, size_t len) noexcept {
  stats_.http_error_code[0] = '\0';
  if (body == nullptr) return;
  static const char kKey[] = "\"code\"";
  const size_t keyLen = sizeof(kKey) - 1;
  for (size_t i = 0; i + keyLen < len; ++i) {
    if (std::memcmp(body + i, kKey, keyLen) != 0) continue;
    size_t p = i + keyLen;
    while (p < len && (body[p] == ' ' || body[p] == '\t')) ++p;
    if (p >= len || body[p++] != ':') continue;
    while (p < len && (body[p] == ' ' || body[p] == '\t')) ++p;
    if (p >= len || body[p++] != '"') continue;
    size_t n = 0;
    while (p + n < len && n < sizeof(stats_.http_error_code) - 1) {
      const uint8_t ch = body[p + n];
      const bool token = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                         (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' || ch == '-';
      if (!token) break;
      ++n;
    }
    if (n == 0 || p + n >= len || body[p + n] != '"') return;  // not a plain token
    std::memcpy(stats_.http_error_code, body + p, n);
    stats_.http_error_code[n] = '\0';
    return;
  }
}

void Client::StartWhole() noexcept {
  whole_ = true;
  reqWant_ = reqCap_ = total_;  // LinkCore resets the stream past N bytes
  range_[0] = '\0';
  req_ = ReqState::WantOpen;
}

SyncResult Client::OnWholeDone() noexcept {
  // Called with the head, end and bounds already checked by OnChunkDone().
  stats_.accept_ranges = reqAcceptRanges_;
  if (reqStatus_ != 200) {
    if (reqStatus_ < 200 || reqStatus_ >= 300) {
      // The error body went into the file buffer: classify, then wipe it.
      NoteErrorResponse(encoded_, reqLen_ < total_ ? reqLen_ : total_);
      return Finish(SyncResult::HttpError);
    }
    return Finish(SyncResult::BadResponse);
  }
  if (reqLen_ != total_ || std::memcmp(encoded_, "RIFF", 4) != 0 ||
      std::memcmp(encoded_ + 8, "WEBP", 4) != 0 ||
      static_cast<size_t>(Le32(encoded_ + 4)) + 8 != total_ ||
      (contentRangePresent_ && !ContentRangeOk(0, total_ - 1, total_)) || contentRangeTooLong_ ||
      reqLengthBad_ || (reqLengthPresent_ && reqContentLength_ != total_)) {
    return Finish(SyncResult::BadResponse);
  }
  stats_.last_encoded = total_;
  offset_ = total_;
  return DecodeAndPublish();
}

size_t Client::AllocationBudget(size_t pending) const noexcept {
  // avatar_sync.c's allocation_budget(), on the arena instead of PSRAM.
  const size_t peak = limits_.white_matte ? kPeakBytesMatte : kPeakBytes;
  const size_t available = giga_avatar_backing_available();  // free - reserve
  const size_t live = avatar_webp_live_bytes();
  size_t budget = 0;
  if (pending < peak && live < peak - pending && pending < available) {
    const size_t additional = available - pending;
    const size_t room = peak - pending - live;
    budget = live + (additional < room ? additional : room);
  }
  avatar_webp_set_budget(budget);  // zero fails closed, never unlimited
  return budget;
}

SyncResult Client::DecodeAndPublish() noexcept {
  avatar_webp_result_t res;
  const bool ok = avatar_webp_decode(encoded_, total_, kMaxEdge, budget_, &res);
  FreeDownload();
  stats_.last_peak = res.peak_bytes + total_ + kWorkspaceBytes;
  stats_.decode_error = ok ? nullptr : res.error;
  if (!ok) {
    return Finish(res.error != nullptr && std::strcmp(res.error, "no_memory") == 0
                      ? SyncResult::NoMemory
                      : SyncResult::DecodeFailed);
  }
  if (gens_.Owner() != ownerGen_ || gens_.Credential() != credGen_ || res.width < 1 ||
      res.height < 1 || res.width > kMaxEdge || res.height > kMaxEdge) {
    muse_webp_free(res.pixels);
    return Finish(gens_.Owner() != ownerGen_ ? SyncResult::OwnerChanged
                  : gens_.Credential() != credGen_ ? SyncResult::Cancelled
                                                   : SyncResult::DecodeFailed);
  }
  void* mem = giga_avatar_backing_alloc(sizeof(Record));
  if (mem == nullptr) {
    muse_webp_free(res.pixels);
    return Finish(SyncResult::NoMemory);
  }
  Record* rec = new (mem) Record();  // trivially destructible: freed as raw memory
  rec->raw_pixels = res.pixels;
  rec->refs = 1;
  rec->image.pixels = res.pixels;
  rec->image.width = res.width;
  rec->image.height = res.height;
  rec->image.owner_generation = ownerGen_;
  const size_t count = static_cast<size_t>(res.width) * static_cast<size_t>(res.height);
  if (limits_.white_matte && muse_avatar_white_candidate(res.pixels, res.width, res.height)) {
    // avatar_sync.c's new_image() with CONFIG_MUSE_AVATAR_WHITE_MATTE.
    uint16_t* display = static_cast<uint16_t*>(muse_webp_malloc(count * 2));
    uint8_t* alpha = static_cast<uint8_t*>(muse_webp_malloc(count));
    uint32_t* queue = static_cast<uint32_t*>(muse_webp_malloc(count * sizeof(uint32_t)));
    rec->matte_pending = true;
    muse_avatar_matte_stats_t ms;
    if (display != nullptr && alpha != nullptr && queue != nullptr &&
        muse_avatar_white_mask(res.pixels, res.width, res.height, alpha, queue, count, &ms)) {
      rec->matte_pending = false;
      if (ms.applied) {
        std::memcpy(display, res.pixels, count * 2);
        muse_avatar_matte_decontaminate(display, alpha, count);
        rec->display = display;
        rec->alpha = alpha;
        rec->image.pixels = display;
        rec->image.alpha = alpha;
        display = nullptr;
        alpha = nullptr;
      }
    }
    muse_webp_free(queue);
    muse_webp_free(display);
    muse_webp_free(alpha);
    if (rec->matte_pending && published_ != nullptr) {
      // As avatar_sync.c: a replacement that could not get its matte planes
      // does not replace a valid image.
      Unref(rec);
      return Finish(SyncResult::NoMemory);
    }
  }
  Record* old = published_;
  const bool samePixels = old != nullptr && old->image.width == res.width &&
      old->image.height == res.height &&
      std::memcmp(old->raw_pixels, rec->raw_pixels, count * 2) == 0;
  const bool sameDisplay = samePixels &&
      (rec->matte_pending ||
       ((old->alpha == nullptr) == (rec->alpha == nullptr) &&
        (old->alpha == nullptr || std::memcmp(old->alpha, rec->alpha, count) == 0)));
  std::memcpy(goodPath_, path_, sizeof(goodPath_));
  std::memcpy(goodRevision_, revision_, sizeof(goodRevision_));
  if (sameDisplay) {
    Unref(rec);
    return Finish(SyncResult::UpToDate);
  }
  rec->image.revision = ++nextRevision_;
  published_ = rec;
  if (old != nullptr) Unref(old);
  return Finish(SyncResult::Updated);
}

// ---- Teardown helpers ----------------------------------------------------------------

SyncResult Client::Finish(SyncResult r) noexcept {
  if (r != SyncResult::UpToDate && r != SyncResult::Updated && r != SyncResult::Absent &&
      phase_ != Phase::Idle) {
    stats_.failed_phase = phase_ == Phase::Identity ? 1 : 2;
    stats_.failed_offset = phase_ == Phase::Download ? offset_ : 0;
    stats_.failed_length = phase_ == Phase::Download ? reqWant_ : 0;
  }
  phase_ = Phase::Idle;
  req_ = ReqState::None;
  reqId_ = 0;
  FreeDownload();
  Zero(identity_, identityCap_);
  Zero(chunk_, chunkCap_);
  Zero(path_, sizeof(path_));
  Zero(revision_, sizeof(revision_));
  last_ = r;
  if (r == SyncResult::UpToDate || r == SyncResult::Updated || r == SyncResult::Absent) {
    ++stats_.completions;
  } else {
    ++stats_.failures;
  }
  if (r == SyncResult::OwnerChanged) {
    DropPublished();
  }
  return r;
}

void Client::AbortRequest() noexcept {
  if (req_ == ReqState::Open && reqId_ != 0) {
    transport_.Cancel(reqId_);
  }
  req_ = ReqState::None;
  reqId_ = 0;
}

void Client::FreeDownload() noexcept {
  if (encoded_ != nullptr) {
    Zero(encoded_, total_);
    giga_avatar_backing_free(encoded_);
    encoded_ = nullptr;
  }
  budget_ = 0;
  offset_ = 0;
  whole_ = false;
}

void Client::DropPublished() noexcept {
  Record* old = published_;
  published_ = nullptr;
  Zero(goodPath_, sizeof(goodPath_));
  Zero(goodRevision_, sizeof(goodRevision_));
  if (old != nullptr) Unref(old);
}

void Client::Unref(Record* r) noexcept {
  if (r == nullptr || --r->refs > 0) return;
  muse_webp_free(r->alpha);
  muse_webp_free(r->display);
  muse_webp_free(r->raw_pixels);
  giga_avatar_backing_free(r);
}

}  // namespace giga::avatar
