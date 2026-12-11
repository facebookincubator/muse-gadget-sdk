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

// The GIGA avatar client: syncs the owner's normal personal avatar still over
// the VM's Gadget API and decodes it with the SDK's own code.
//
//   1. GET /api/gadget/identity (Gadget service), body <= 8 KiB, parsed by
//      main's avatar_identity_parse(): the still's URL (light, else dark)
//      under /api/gadget/identity/avatar? and the identity's revision.
//   2. Unchanged URL and non-empty revision: nothing to download.
//   3. Else GET that URL in Range chunks of <= 4 KiB: the first must start
//      with a RIFF/WEBP header whose total size is 12..512 KiB; every chunk
//      must be exactly the bytes asked for (206, or 200 only for a whole file
//      at offset 0), any Content-Range must agree, and nothing may be short,
//      long or out of place.
//   4. Decode with esp32/main/avatar_webp.c (libwebp 1.6.0 scalar, scaled to
//      at most 466 px, RGB565; alpha composited onto black, alpha images at
//      most 320 px) inside the SDK's budget (peak 1.5 MiB, 4 MiB with the
//      optional white matte; the arena's reserve always kept).
//   5. Publish a refcounted image; identical pixels are not republished.
//
// Failures (transport, HTTP status, timeout, bad response, no memory, decode
// failure, invalid identity) and an absent avatar keep the last good image.
// A change of the owner generation (pairing, account or VM) cancels any
// download and drops the published image: it never survives its owner. A
// change of the credential generation (token rotation) cancels the download
// only. The client keeps everything in RAM: it has no cache (see
// CheckCacheCapacity) and never writes storage.
//
// Threading: one serialized worker. On*() calls only record what arrived;
// all requests, cancels, parsing and decoding happen in Poll(), so it is safe
// to feed On*() from inside a transport callback that forbids re-entry.

#pragma once

#include <cstddef>
#include <cstdint>

namespace giga::avatar {

inline constexpr size_t kIdentityMaxBytes = 8192;
inline constexpr size_t kChunkMaxBytes = 4096;
inline constexpr size_t kEncodedMaxBytes = 512u * 1024u;
inline constexpr size_t kRiffHeaderBytes = 12;
inline constexpr int kMaxEdge = 466;
inline constexpr size_t kPathCap = 512;
inline constexpr size_t kRevisionCap = 128;
inline constexpr size_t kPeakBytes = 1536u * 1024u;        // AVATAR_PEAK
inline constexpr size_t kPeakBytesMatte = 4u * 1024u * 1024u;
inline constexpr size_t kWorkspaceBytes = 16u * 1024u;     // AVATAR_WORKSPACE

// ---- Injected interfaces ----------------------------------------------------------

struct HeaderField {
  const char* name;
  size_t name_len;
  const char* value;
  size_t value_len;
};

enum class OpenStatus : uint8_t {
  Opened,  // id is valid; events follow and end with exactly one OnEnd
  Busy,    // try again on a later Poll (e.g. the session's send slot is busy)
  Failed,  // not now (no session, too many streams): a transient failure
};

struct OpenResult {
  OpenStatus status{OpenStatus::Failed};
  uint64_t id{0};
};

// GET requests on the VM's Gadget service (ServiceType::Gadget) over the
// established Noise session. `path` is sent as is; header values are copied
// before Open returns. max_body: the most body bytes the client accepts; a
// transport that can enforce it should end the request with TooLarge.
class Transport {
 public:
  virtual ~Transport() = default;
  virtual OpenResult Open(const char* path, const HeaderField* headers, size_t count,
                          size_t maxBody) = 0;
  // After Cancel the transport delivers nothing more for `id`.
  virtual void Cancel(uint64_t id) = 0;
};

class Clock {
 public:
  virtual ~Clock() = default;
  virtual uint64_t NowMs() = 0;
};

class Generations {
 public:
  virtual ~Generations() = default;
  virtual uint32_t Owner() = 0;       // changes on pairing / account / VM changes
  virtual uint32_t Credential() = 0;  // changes when the device token rotates
};

enum class EndReason : uint8_t { Complete, Failed, TooLarge, Timeout, Reset };

// ---- Results --------------------------------------------------------------------

enum class SyncResult : uint8_t {
  None,
  UpToDate,         // same URL and revision (or identical pixels): kept
  Updated,          // a new image is published
  Absent,           // the identity has no still (yet): last good kept
  InvalidIdentity,  // the identity reply did not parse/validate: kept
  HttpError,        // non-200/206 status (see last_http_status): kept
  TransportError,   // open refused or the request ended without completing
  Timeout,          // a request or the whole download ran out of time
  BadResponse,      // short/long/inconsistent/out-of-range/not RIFF-WEBP/oversized
  NoMemory,         // the budget or the arena's reserve refused: kept
  DecodeFailed,     // avatar_webp_decode() failed (see decode_error): kept
  Cancelled,        // credential generation changed, or Cancel()
  OwnerChanged,     // owner generation changed: download dropped, image dropped
};

enum class Phase : uint8_t { Idle, Identity, Download };

struct Image {
  const uint16_t* pixels{nullptr};  // RGB565, native byte order, width*height
  const uint8_t* alpha{nullptr};    // A8 from the optional white matte, else NULL
  int width{0};
  int height{0};
  uint32_t revision{0};             // changes with each published image
  uint32_t owner_generation{0};
};

struct AvatarLimits {
  uint32_t request_timeout_ms{10000};    // avatar_request's 10 s per request
  uint32_t download_deadline_ms{60000};  // fetch_webp's 60 s per download
  size_t chunk_bytes{kChunkMaxBytes};    // 1..4096
  bool white_matte{false};               // SDK white-background matte (A8)
};

struct AvatarStats {
  uint32_t identity_reads{0};
  uint32_t file_reads{0};
  uint32_t completions{0};
  uint32_t failures{0};
  size_t bytes_received{0};  // every body byte received, all syncs
  size_t last_peak{0};       // decoder peak + encoded + workspace (as avatar_sync.c)
  size_t last_encoded{0};    // the RIFF total of the last file started
  int last_http_status{0};
  const char* decode_error{nullptr};  // avatar_webp_result_t.error, static strings
  // The latest sync only (reset when it starts). Sizes and offsets, never a
  // URL, revision, header value or byte of the file.
  size_t sync_identity_bytes{0};  // identity body bytes received
  size_t sync_file_bytes{0};      // avatar-file body bytes received (error bodies included)
  size_t reported_total{0};       // complete length a Content-Range named ("a-b/N" or "*/N"); 0 none
  // The request that ended a failed sync: phase 1 identity, 2 file (0: none
  // failed); the first byte and the byte count it asked for.
  uint8_t failed_phase{0};
  size_t failed_offset{0};
  size_t failed_length{0};
  // Downloads that fell back to one GET without Range after the server
  // refused the header range with 416 "bytes */N" (all syncs).
  uint32_t whole_fallbacks{0};
  // The latest non-2xx file or identity response of the latest sync: its
  // body's JSON "code" string when that is a plain token ([A-Za-z0-9_.-],
  // 1..48 chars; "" otherwise; never a message or other value), and the
  // Accept-Ranges of the latest file response.
  char http_error_code[49]{};
  enum class AcceptRanges : uint8_t { Unknown, Bytes, None, Other } accept_ranges{AcceptRanges::Unknown};
};

// The ESP32 A/B cache needs two image slots and a metadata record; this
// returns whether a storage area of `capacityBytes` could hold them for a
// width x height image. The client implements no cache: a parent that has
// the room still needs a reviewed cache implementation; one that does not
// (the GIGA's 128 KiB third QSPI partition) runs RAM-only and refetches after
// a reset.
bool CacheCapacitySufficient(size_t capacityBytes, int width, int height) noexcept;

// ---- The client -------------------------------------------------------------------

class Client {
 public:
  // identityBuffer >= kIdentityMaxBytes, chunkBuffer >= limits.chunk_bytes;
  // both caller-owned, zeroed after use. The allocator must be installed
  // (giga_avatar_set_allocator) before the first Poll.
  Client(Transport& transport, Clock& clock, Generations& generations,
         uint8_t* identityBuffer, size_t identityCap, uint8_t* chunkBuffer, size_t chunkCap,
         const AvatarLimits& limits = AvatarLimits{}) noexcept;
  ~Client() noexcept;
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  [[nodiscard]] bool valid() const noexcept { return valid_; }

  // Asks for a sync; coalesced with one in progress (a new one follows it).
  void RequestSync() noexcept;
  // Does the work: starts requests, enforces deadlines and generations,
  // validates and decodes. Returns the result of a sync that finished in
  // this call, else SyncResult::None.
  SyncResult Poll() noexcept;
  // Stops a sync in progress (Cancelled) and drops any pending request.
  void Cancel() noexcept;
  // Drops the published image (the person chose the built-in character).
  void Clear() noexcept;

  // Transport events for the current request (others are ignored).
  void OnHead(uint64_t id, int status, const HeaderField* headers, size_t count,
              const uint8_t* body, size_t len) noexcept;
  void OnBody(uint64_t id, const uint8_t* data, size_t len) noexcept;
  void OnEnd(uint64_t id, EndReason reason) noexcept;

  // The published image for the current owner, pinned until Release. NULL
  // when none (or it belonged to a previous owner, which drops it).
  const Image* Acquire() noexcept;
  void Release(const Image* image) noexcept;

  [[nodiscard]] Phase phase() const noexcept { return phase_; }
  [[nodiscard]] bool sync_pending() const noexcept { return pending_; }
  [[nodiscard]] SyncResult last_result() const noexcept { return last_; }
  [[nodiscard]] const AvatarStats& stats() const noexcept { return stats_; }
  [[nodiscard]] bool has_image() const noexcept { return published_ != nullptr; }

 private:
  struct Record;  // Image + ownership

  enum class ReqState : uint8_t { None, WantOpen, Open, Done };

  void StartIdentity(uint64_t now) noexcept;
  void StartChunk(uint64_t now) noexcept;
  void StartWhole() noexcept;
  SyncResult OnWholeDone() noexcept;
  bool OpenCurrent(uint64_t now) noexcept;  // false: finished with a failure
  SyncResult OnIdentityDone() noexcept;
  SyncResult OnChunkDone() noexcept;
  SyncResult DecodeAndPublish() noexcept;
  SyncResult Finish(SyncResult r) noexcept;
  void AbortRequest() noexcept;
  void FreeDownload() noexcept;
  void DropPublished() noexcept;
  void Unref(Record* r) noexcept;
  size_t AllocationBudget(size_t pending) const noexcept;
  bool ContentRangeOk(size_t first, size_t last, size_t total) const noexcept;
  size_t ReportedTotal() const noexcept;
  void NoteErrorResponse(const uint8_t* body, size_t len) noexcept;

  Transport& transport_;
  Clock& clock_;
  Generations& gens_;
  uint8_t* identity_;
  size_t identityCap_;
  uint8_t* chunk_;
  size_t chunkCap_;
  AvatarLimits limits_;
  bool valid_{false};

  Phase phase_{Phase::Idle};
  bool pending_{false};
  SyncResult last_{SyncResult::None};
  uint32_t ownerGen_{0};
  uint32_t credGen_{0};
  uint64_t downloadDeadline_{0};

  // Current request.
  ReqState req_{ReqState::None};
  uint64_t reqId_{0};
  uint64_t reqDeadline_{0};
  int reqStatus_{0};
  bool reqHead_{false};
  bool reqOverflow_{false};
  bool reqProtocolError_{false};
  EndReason reqEnd_{EndReason::Failed};
  size_t reqLen_{0};
  size_t reqWant_{0};   // bytes the Range asks for (identity: its cap)
  size_t reqCap_{0};    // body bytes accepted (and LinkCore's max_response_body)
  char contentRange_[96]{};
  AvatarStats::AcceptRanges reqAcceptRanges_{AvatarStats::AcceptRanges::Unknown};
  bool reqLengthBad_{false};      // Content-Length repeated or not a decimal
  bool reqLengthPresent_{false};
  size_t reqContentLength_{0};
  bool contentRangePresent_{false};
  bool contentRangeTooLong_{false};
  char range_[48]{};

  // Identity and download.
  char path_[kPathCap]{};
  char revision_[kRevisionCap]{};
  char goodPath_[kPathCap]{};       // identity of the published image
  char goodRevision_[kRevisionCap]{};
  uint8_t* encoded_{nullptr};
  size_t total_{0};
  size_t offset_{0};
  bool whole_{false};       // the current request is the whole-file GET (no Range)
  bool wholeTried_{false};  // this download already fell back once
  size_t budget_{0};

  Record* published_{nullptr};
  uint32_t nextRevision_{0};
  AvatarStats stats_{};
};

}  // namespace giga::avatar
