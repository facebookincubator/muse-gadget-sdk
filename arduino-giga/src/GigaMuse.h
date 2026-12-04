/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Portable Muse runtime logic for the GIGA target: everything the network
// worker decides that does not need Arduino, Mbed or a radio, so it is
// host-tested (tests/runtime). No heap of its own (cJSON goes through the
// allocator installed with account::InstallJsonAllocator), no threads, no
// logging; tokens, SSIDs and payloads are never printed.
//
//   - bounded HTTP/1.1 response parsing over an injected verified-TLS
//     reader (status line, headers, Content-Length / chunked / EOF bodies),
//     request building for the account API, and the /v1/noise upgrade
//     verdict (101 + Upgrade + Connection + the SDK key's exact Accept);
//   - ConfigCredentialStore: account::CredentialStore on the parent's
//     two-slot GigaConfig through ConfigOps, pinned to one binding
//     generation, preserving the old pair and K on every failure;
//   - ControlRuntime: link.register / register reply / heartbeat timing,
//     link.invoke dispatch for the commands this build really implements
//     (device.health, device.guide, avatar.refresh when an avatar client is
//     installed, avatar.pose), bounded result queue, server unpair events;
//   - the bounded Gadget-request bridge rules (paths, Range, size caps) and
//     the response accumulator fed by LinkCore request events;
//   - reconnect backoff and a connectivity event log for device.health;
//   - AvatarSync: drives the avatar client (src/avatar) on the worker, asks
//     for a sync when a session's registration is answered and every 15
//     minutes, and hands each newly synced image to the display facade
//     without copying (the facade's pin comes back through Release()).
#pragma once

#include <cstddef>
#include <cstdint>

#include "account/giga_credentials.h"
#include "account/giga_register.h"
#include "account/giga_vm_api.h"
#include "avatar/giga_avatar_client.h"
#include "core/giga_link.h"

namespace giga::muse {

namespace nc = musegadgets::noise::core;

// ---- HTTP/1.1 over a verified TLS stream --------------------------------------

// The platform's verified TLS connection, blocking with the caller's
// deadline. Read: >0 bytes read, 0 orderly end of stream, <0 error or
// deadline passed.
class HttpReader {
 public:
  virtual ~HttpReader() = default;
  virtual int Read(uint8_t* out, size_t cap) = 0;
};

inline constexpr size_t kHttpLineMax = 1024;   // one kept header line
inline constexpr size_t kHttpHeadMax = 16384;  // the whole head, skipped lines included
inline constexpr size_t kHttpChunkLineMax = 128;

struct HttpHead {
  int status{0};              // set as soon as the status line parsed
  bool chunked{false};
  int64_t content_length{-1};
  bool has_location{false};   // a redirect target was offered (never followed)
  char date[40]{};
  char upgrade[32]{};
  char connection[128]{};
  char accept[64]{};
};

enum class HeadStatus : uint8_t {
  Ok,
  Transport,   // the stream failed or ended before the head did
  NotHttp,     // no valid status line (status stays 0)
  Malformed,   // a header we rely on is malformed, duplicated or overlong
  TooLarge,    // the head exceeded kHttpHeadMax
};

// Reads the response head one byte at a time, so nothing after the blank
// line is consumed (the WebSocket stream starts right there). Unknown
// overlong lines (an edge Proxy-Status, say) are skipped, never stored; a
// critical overlong line is Malformed. `status` is valid whenever the status
// line parsed, even if a later header failed, so a 401/403 still classifies.
HeadStatus ReadHttpHead(HttpReader& in, HttpHead& head) noexcept;

enum class BodyStatus : uint8_t {
  Ok,
  Truncated,   // more body than `cap`: `cap` bytes kept, the rest not read
  Transport,
  Malformed,   // bad chunk framing
};

// The body after ReadHttpHead: Content-Length, chunked (extensions and
// trailers bounded and discarded), or until end of stream. 1xx/204/304 and
// HEAD-like empty bodies are the caller's (status checked first).
BodyStatus ReadHttpBody(HttpReader& in, const HttpHead& head, uint8_t* out,
                        size_t cap, size_t* len) noexcept;

// https://host/path on an allowlisted API origin (account::ApiBaseAllowed),
// no userinfo, port, fragment or whitespace. `path` points into `url`.
bool SplitApiUrl(const char* url, char* host, size_t hostCap,
                 const char** path) noexcept;

// The request head for one account API call: request line, Host,
// Connection: close, Accept-Encoding: identity, exactly the given headers
// (names are tokens, values without CR/LF/NUL), Content-Length for POST,
// blank line. Returns the length, or -1 (nothing usable written).
int BuildHttpRequestHead(const account::HttpRequest& request, const char* host,
                         const char* path, char* out, size_t cap) noexcept;

// Case-insensitive token in a comma-separated header list.
bool HeaderHasToken(const char* list, const char* token) noexcept;

// noise_upgrade_build_request() always sends the RFC 6455 sample key; this
// is its only valid Sec-WebSocket-Accept.
inline constexpr char kSdkWebSocketAccept[] = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";

enum class UpgradeVerdict : uint8_t { Accepted, AuthRejected, Failed };
UpgradeVerdict ClassifyUpgrade(HeadStatus status, const HttpHead& head) noexcept;

// ---- Durable credentials on GigaConfig ------------------------------------------------

inline constexpr size_t kConfigAccessCap = 1025;   // GigaConfig::accessToken
inline constexpr size_t kConfigRefreshCap = 2049;  // GigaConfig::refreshToken
// What the adapter accepts and loads: the smaller of the persisted field
// and the account module's buffers (account::kTokenCap holds 2047 chars).
// A stored 2048-char refresh token fits the record but never loads: it fails
// closed instead of being truncated. The record layout is unchanged.
inline constexpr size_t kStoreAccessMax = kConfigAccessCap - 1 < account::kTokenCap - 1
                                              ? kConfigAccessCap - 1 : account::kTokenCap - 1;   // 1024
inline constexpr size_t kStoreRefreshMax = kConfigRefreshCap - 1 < account::kTokenCap - 1
                                               ? kConfigRefreshCap - 1 : account::kTokenCap - 1;  // 2047
static_assert(kStoreAccessMax == 1024 && kStoreRefreshMax == 2047, "credential store limits");

struct ConfigTokens {
  bool unknown{true};        // storage state unknown: refuse everything
  bool paired{false};        // setupFlags bit 0 (a real committed pairing)
  uint32_t generation{0};    // giga_config_generation()
  uint64_t access_expires_at{0};
  char access[kConfigAccessCap]{};
  char refresh[kConfigRefreshCap]{};
};

// The parent's store (GigaConfig) as the credential adapter needs it.
class ConfigOps {
 public:
  virtual ~ConfigOps() = default;
  virtual void Snapshot(ConfigTokens& out) = 0;
  // giga_config_tokens(): one durable two-slot commit, only while the
  // generation and the stored refresh token still match.
  virtual bool CommitTokens(const char* access, const char* refresh,
                            uint64_t expiresAt, uint32_t generation,
                            const char* expectedRefresh) = 0;
  // giga_config_unpair(expectedRefresh): erase the pair and K, keep Wi-Fi.
  virtual bool ErasePair(const char* expectedRefresh) = 0;
};

// account::CredentialStore pinned to the binding generation the worker
// started with. A pair or unpair since then (another owner, a new setup)
// makes every call fail closed or report Superseded; nothing is written
// across bindings. Large: allocate it in SDRAM.
class ConfigCredentialStore final : public account::CredentialStore {
 public:
  explicit ConfigCredentialStore(ConfigOps& ops) noexcept : ops_(ops) {}
  ~ConfigCredentialStore() noexcept override;
  void Bind(uint32_t generation) noexcept { generation_ = generation; }
  [[nodiscard]] uint32_t bound_generation() const noexcept { return generation_; }

  account::StoreLoad Load(account::StoredCredentials& out) override;
  account::StoreCommit Replace(const account::StoredCredentials& next,
                               const char* expectedRefresh) override;
  account::StoreCommit EraseIfCurrent(const char* expectedRefresh) override;
  // The binding is still the one stored (no pair/unpair since Bind()).
  bool StillBound() noexcept;

 private:
  ConfigOps& ops_;
  uint32_t generation_{0};
  ConfigTokens view_{};
};

// ---- Control stream runtime ---------------------------------------------------------------

enum Capability : uint32_t {
  kCapHealth = 1u << 0,
  kCapGuide = 1u << 1,
  kCapAvatarRefresh = 1u << 2,  // only with an installed avatar client
  kCapAvatarPose = 1u << 3,
};

enum class Pose : uint8_t { Idle, Thinking, Listening, Speaking, Happy };
bool ParsePose(const char* text, Pose* out) noexcept;

// Connectivity events for device.health: static strings only, never
// payloads, hosts, SSIDs or tokens.
struct LinkEvent {
  uint64_t uptime_s{0};
  const char* event{nullptr};
  const char* detail{nullptr};
  int32_t code{0};
};

class EventLog {
 public:
  static constexpr size_t kCapacity = 8;
  void Add(uint64_t uptimeS, const char* event, const char* detail, int32_t code) noexcept;
  [[nodiscard]] size_t size() const noexcept { return count_; }
  // i = 0 is the oldest kept event.
  [[nodiscard]] const LinkEvent& at(size_t i) const noexcept;

 private:
  LinkEvent ring_[kCapacity]{};
  size_t next_{0};
  size_t count_{0};
};

struct HealthSnapshot {
  uint64_t uptime_s{0};
  bool wifi_connected{false};
  bool rssi_known{false};
  int32_t rssi_dbm{0};
  bool link_established{false};
  bool registered{false};
  uint32_t reconnects{0};
  size_t sdram_free{0};
  size_t sdram_largest{0};
  uint32_t results_dropped{0};
  uint32_t control_dropped{0};
  const char* version{"unknown"};
  const EventLog* events{nullptr};
};

// {"overall","levels","critical","warnings","metrics":{uptime, SDRAM,
// battery_pct/battery_mv/charging/usb_power: null (not measurable on the
// GIGA)},"connectivity":{wifi, sdk link},"connectivity_events","version"}.
// No SSID, no user or avatar data.
bool BuildHealthJson(const HealthSnapshot& health, char* out, size_t cap,
                     size_t* len) noexcept;

// The generic GIGA usage guide (Markdown): no user, owner or avatar names.
extern const char kGigaDeviceGuide[];
bool BuildGuideJson(uint32_t capabilities, char* out, size_t cap, size_t* len) noexcept;

// Fixed-slot message ring in caller memory (SDRAM). Single thread.
class MessageRing {
 public:
  bool Init(uint8_t* memory, size_t slotCap, size_t slots) noexcept;
  bool Push(const uint8_t* data, size_t len) noexcept;   // false: full/too long
  // Write in place: the next free slot (nullptr when full), then commit it.
  uint8_t* Back(size_t* cap) noexcept;
  bool CommitBack(size_t len) noexcept;
  bool Front(const uint8_t** data, size_t* len) const noexcept;
  void Pop() noexcept;   // zeroes the slot
  void Clear() noexcept;
  [[nodiscard]] size_t count() const noexcept { return count_; }
  [[nodiscard]] size_t free_slots() const noexcept { return slots_ - count_; }
  [[nodiscard]] size_t slot_cap() const noexcept { return slotCap_; }

 private:
  uint8_t* mem_{nullptr};
  size_t* lens_{nullptr};  // inside mem_
  size_t slotCap_{0};
  size_t slots_{0};
  size_t head_{0};
  size_t count_{0};
};

enum class RegisterState : uint8_t {
  None,          // nothing sent on this session yet
  Built,         // JSON built, not yet accepted by LinkCore
  Sent,          // waiting for the reply
  Registered,    // type res, status registered: heartbeats and requests go
  Accepted,      // replied without error but not "registered": requests go, no heartbeat
  Rejected,      // the VM refused this registration
};

// One command needing the platform (refresh / pose): the runtime answers
// after the platform calls Complete().
struct PendingCommand {
  enum class Kind : uint8_t { None, AvatarRefresh, AvatarPose } kind{Kind::None};
  Pose pose{Pose::Idle};
  char id[129]{};
};

struct InboundResult {
  bool register_reply{false};
  account::RegisterReply reply{account::RegisterReply::NotTheReply};
  bool unpaired{false};          // link.unpaired / node.unpaired event
  bool invoke{false};
  bool dropped{false};           // could not be answered (no id / queue full)
  PendingCommand pending{};      // kind None unless the platform must act
};

struct RegisterIdentity {
  const char* node_id{nullptr};
  const char* display_name{nullptr};
  const char* version{nullptr};
};

inline constexpr uint64_t kHeartbeatIntervalMs = 24ull * 60 * 60 * 1000;  // NOISE_CTRL_HEARTBEAT_INTERVAL_US
inline constexpr size_t kResultSlotCap = 8192;
inline constexpr size_t kControlScratchCap = 8192;

class ControlRuntime {
 public:
  struct Buffers {
    char* register_json{nullptr};     // >= account::kRegisterMaxBytes + 1
    size_t register_cap{0};
    char* scratch{nullptr};           // payload scratch, >= 4096
    size_t scratch_cap{0};
    uint8_t* results{nullptr};        // result ring memory (MessageRing)
    size_t result_slot_cap{0};
    size_t result_slots{0};
  };
  // Memory MessageRing::Init needs for `slots` of `slotCap` bytes.
  static size_t RingBytes(size_t slotCap, size_t slots) noexcept;

  bool Init(const Buffers& buffers) noexcept;
  // A new Noise session: drops queued results, the register id and state.
  void Reset() noexcept;

  account::RegisterError BuildRegister(const RegisterIdentity& who, uint32_t capabilities,
                                       const uint8_t random16[16]) noexcept;
  [[nodiscard]] const char* register_json() const noexcept { return buffers_.register_json; }
  [[nodiscard]] size_t register_len() const noexcept { return registerLen_; }
  void NoteRegisterSent() noexcept;
  [[nodiscard]] RegisterState register_state() const noexcept { return state_; }
  [[nodiscard]] uint32_t capabilities() const noexcept { return caps_; }
  // Requests (Gadget API) may go once the VM answered the registration.
  [[nodiscard]] bool RequestsAllowed() const noexcept {
    return state_ == RegisterState::Registered || state_ == RegisterState::Accepted;
  }

  // Heartbeat only after a "registered" reply: right away, then daily.
  [[nodiscard]] bool HeartbeatDue(uint64_t nowMs) const noexcept;
  void NoteHeartbeatSent(uint64_t nowMs) noexcept;

  // One inbound control JSON message. Answers device.health/device.guide,
  // invalid parameters and unsupported commands into the result queue
  // itself; returns refresh/pose for the platform (answer with Complete()).
  InboundResult Handle(const char* json, size_t len, const HealthSnapshot& health) noexcept;
  // An explicit failure for an invoke the device could not take (control
  // queue full). False: the result queue is full too.
  bool Reject(const char* requestId, const char* error) noexcept;
  // The platform's answer to a PendingCommand: ok, or the explicit error.
  bool Complete(const PendingCommand& cmd, bool ok, const char* payloadJson,
                const char* error) noexcept;
  // Results the queue can still take (the worker stops reading inbound
  // messages while this is 0, so every invoke it reads can be answered).
  [[nodiscard]] size_t ResultSpace() const noexcept { return results_.free_slots(); }
  bool FrontResult(const uint8_t** json, size_t* len) const noexcept { return results_.Front(json, len); }
  void PopResult() noexcept { results_.Pop(); }

  [[nodiscard]] uint32_t results_dropped() const noexcept { return resultsDropped_; }
  [[nodiscard]] uint32_t invokes() const noexcept { return invokes_; }

 private:
  bool QueueResult(const char* id, bool ok, const char* payload, size_t payloadLen,
                   const char* error) noexcept;

  Buffers buffers_{};
  MessageRing results_{};
  size_t registerLen_{0};
  char registerId_[account::kUuidCap]{};
  RegisterState state_{RegisterState::None};
  uint32_t caps_{0};
  bool heartbeatSent_{false};
  uint64_t lastHeartbeatMs_{0};
  uint32_t resultsDropped_{0};
  uint32_t invokes_{0};
};

// The id of a well-formed link.invoke (what BuildResultJson can answer),
// without keeping the message. False for anything else.
bool ExtractInvokeId(const char* json, size_t len, char* id, size_t cap) noexcept;

// Inbound control messages between LinkCore's callback (copy only) and the
// worker. Nothing is dropped silently: a message that does not fit the
// queue is answered with an explicit, correlated busy error when it is an
// invoke with an id; anything else (a register reply, an unpair event, an
// invoke whose busy reply cannot be queued) and any message LinkCore had to
// skip because it exceeded control_rx makes MustClose() true, and the worker
// ends the session explicitly (the VM fails what was pending).
class InboundGate {
 public:
  static constexpr size_t kBusyIds = 8;
  bool Init(uint8_t* memory, size_t slotCap, size_t slots) noexcept;
  void Clear() noexcept;   // a new session
  void OnMessage(const uint8_t* data, size_t len) noexcept;   // callback context
  // LinkCore's cumulative stats().control_skipped for this session.
  void NoteSkipped(uint32_t totalSkipped) noexcept;
  [[nodiscard]] bool MustClose() const noexcept { return closeReason_ != nullptr; }
  [[nodiscard]] const char* close_reason() const noexcept { return closeReason_; }
  MessageRing& ring() noexcept { return ring_; }
  bool PopBusyId(char* out, size_t cap) noexcept;
  [[nodiscard]] size_t busy_pending() const noexcept { return busyCount_; }
  [[nodiscard]] uint32_t busy_replies() const noexcept { return busyTotal_; }
  [[nodiscard]] uint32_t overflow_closes() const noexcept { return closes_; }

 private:
  void Fail(const char* why) noexcept;
  MessageRing ring_{};
  char busy_[kBusyIds][129]{};
  size_t busyHead_{0};
  size_t busyCount_{0};
  uint32_t busyTotal_{0};
  uint32_t skipped_{0};
  uint32_t closes_{0};
  const char* closeReason_{nullptr};
};

// ---- Internal heap budget (Mbed TLS uses the internal heap) -------------------------------

struct HeapSnapshot {
  uint32_t reserved{0};     // mbed_stats_heap_t.reserved_size
  uint32_t current{0};      // current_size
  uint32_t peak{0};         // max_size
  uint32_t overhead{0};     // overhead_size (stats headers)
  uint32_t allocations{0};  // alloc_cnt
  uint32_t failures{0};     // alloc_fail_cnt
};
// A conservative free estimate: reserved - in use - stats headers - 8 bytes
// of allocator overhead per live block. Fragmentation is not visible here.
uint32_t HeapFreeEstimate(const HeapSnapshot& h) noexcept;
// Room a new TLS connection needs: two 16 KiB record buffers, contexts and
// the handshake's certificate/ECDHE work.
inline constexpr uint32_t kTlsHeapMinFree = 64u * 1024u;
inline constexpr uint32_t kCaParseFloor = 32u * 1024u;
bool TlsHeapAdmit(uint32_t freeEstimate) noexcept;
// Parse the root bundle only with room for it (its measured size, once
// known) plus a TLS connection afterwards.
bool CaParseAdmit(uint32_t freeEstimate, uint32_t lastParseBytes) noexcept;

// The commands BuildRegister advertises for `capabilities` (device.health
// and device.guide always). Exposed for tests.
size_t RegisterCommandsFor(uint32_t capabilities, account::RegisterCommand* out,
                           size_t cap) noexcept;

// ---- Gadget request bridge ---------------------------------------------------------------

inline constexpr char kGadgetIdentityPath[] = "/api/gadget/identity";
inline constexpr char kGadgetAvatarPrefix[] = "/api/gadget/identity/avatar?";
inline constexpr size_t kGadgetIdentityMax = 8192;
inline constexpr size_t kGadgetRangeMax = 4096;
inline constexpr size_t kGadgetPathCap = 512;
inline constexpr size_t kGadgetRangeCap = 48;
inline constexpr uint32_t kGadgetTimeoutMaxMs = 30000;

enum class BridgeError : uint8_t {
  None,
  InvalidRequest,   // path/Range/cap outside the bridge's rules
  NotReady,         // no registered Link session right now
  BindingChanged,   // the owner/credential binding is not the caller's
  Busy,             // another bridge request is outstanding
  Timeout,
  TooLarge,         // the response exceeded the caller's cap
  Reset,            // the server reset the stream
  SessionClosed,    // the Link ended mid-request
  ProtocolError,
  Unavailable,      // the network runtime is not running
};
const char* BridgeErrorName(BridgeError e) noexcept;

struct GadgetRequest {
  const char* path{nullptr};   // kGadgetIdentityPath, or kGadgetAvatarPrefix + query
  const char* range{nullptr};  // "bytes=a-b": required for avatar files, refused for identity
  size_t max_body{0};          // <= 8 KiB identity, <= 4 KiB and <= the range for files
  uint32_t timeout_ms{15000};  // 1..kGadgetTimeoutMaxMs
};

// The bridge's rules (mirrors main's avatar_sync / avatar_identity_url_ok).
BridgeError ValidateGadgetRequest(const GadgetRequest& r) noexcept;

// Collects one LinkCore request into a bounded buffer. Callback-safe: it
// only copies.
class BridgeAccumulator {
 public:
  void Begin(uint8_t* buffer, size_t cap) noexcept;
  void OnEvent(const link::RequestEvent& event) noexcept;
  [[nodiscard]] bool done() const noexcept { return done_; }
  [[nodiscard]] int32_t status() const noexcept { return status_; }
  [[nodiscard]] size_t length() const noexcept { return len_; }
  [[nodiscard]] BridgeError error() const noexcept { return error_; }
  static void Callback(void* ctx, const link::RequestEvent& event) noexcept {
    static_cast<BridgeAccumulator*>(ctx)->OnEvent(event);
  }

 private:
  void Append(nc::ConstByteSpan data) noexcept;
  uint8_t* buf_{nullptr};
  size_t cap_{0};
  size_t len_{0};
  int32_t status_{0};
  bool head_{false};
  bool done_{false};
  bool overflow_{false};
  BridgeError error_{BridgeError::None};
};

// ---- Reconnect backoff ---------------------------------------------------------------------

inline constexpr uint32_t kReconnectMinMs = 1000;       // RECONNECT_MIN_MS
inline constexpr uint32_t kReconnectMaxMs = 15000;      // RECONNECT_MAX_MS
inline constexpr uint32_t kReconnectAuthMs = 60000;     // RECONNECT_AUTH_FAILED_MS
inline constexpr uint32_t kReconnectJitterMs = 250;     // RECONNECT_DELAY_STEP_MS

class ReconnectBackoff {
 public:
  enum class Kind : uint8_t { Network, Auth };
  // The delay before the next attempt; `jitter` is any random value.
  uint32_t Next(Kind kind, uint32_t jitter) noexcept;
  void Reset() noexcept { current_ = kReconnectMinMs; }
  [[nodiscard]] uint32_t current() const noexcept { return current_; }

 private:
  uint32_t current_{kReconnectMinMs};
};


// ---- Avatar sync coordination --------------------------------------------------------------

// The display side of AvatarSync (the GigaAvatar facade on the device).
class AvatarPublisher {
 public:
  virtual ~AvatarPublisher() = default;
  // Show `image` as an authenticated Gadget-API sync. True: the publisher
  // keeps the client's pin and returns it later through AvatarSync::Release
  // (on the worker). False: nothing kept; AvatarSync releases the pin.
  virtual bool Publish(const avatar::Image& image) = 0;
  // Hide every personal surface now (the owner changed).
  virtual void Clear() = 0;
};

inline constexpr uint64_t kAvatarRefreshIntervalMs = 15ull * 60 * 1000;

struct AvatarSyncStatus {
  avatar::SyncResult last{avatar::SyncResult::None};
  avatar::Phase phase{avatar::Phase::Idle};
  uint32_t completions{0};
  uint32_t failures{0};
  uint32_t publishes{0};
  uint32_t publish_failures{0};
  int http_status{0};
  size_t bytes_received{0};
  size_t identity_bytes{0},file_bytes{0},encoded_bytes{0},reported_total{0};
  uint8_t failed_phase{0};
  size_t failed_offset{0},failed_length{0};
  uint32_t whole_fallbacks{0};
  uint8_t accept_ranges{0};
  char http_error_code[49]{};
  int width{0};
  int height{0};
  bool has_alpha{false};
  bool published{false};       // an image of the current owner is on the facade
  const char* decode_error{nullptr};
};

const char* SyncResultName(avatar::SyncResult r) noexcept;

// Single worker thread, like the client it drives.
class AvatarSync {
 public:
  AvatarSync(avatar::Client& client, avatar::Generations& generations, AvatarPublisher& publisher) noexcept
      : client_(client), gens_(generations), publisher_(publisher) {}

  // Whether the Link session can serve Gadget requests right now (its
  // link.register was answered). A new allowed session asks for one sync.
  void SetRequestsAllowed(bool allowed) noexcept;
  // While paused (a voice turn holds the session's streams), no new sync
  // begins; one due (timer, refresh, new session) waits and begins once
  // unpaused. A sync in flight continues. Pausing never schedules, cancels
  // or re-arms anything (unlike SetRequestsAllowed).
  void SetStartsPaused(bool paused) noexcept { paused_ = paused; }
  // avatar.refresh / the UI: false (nothing queued) unless allowed.
  bool RequestRefresh() noexcept;
  // Pairing, account or VM changed: drop the client's image and hide the
  // facade's at once; no sync until the next allowed session.
  void OwnerChanged() noexcept;
  // The facade returned a pin it got from Publish().
  void Release(const avatar::Image* image) noexcept;
  // Periodic sync, client work, publishing. Returns the finished sync's
  // result (SyncResult::None while nothing finished).
  avatar::SyncResult Poll(uint64_t nowMs) noexcept;
  [[nodiscard]] AvatarSyncStatus status() const noexcept;
  [[nodiscard]] uint32_t outstanding_pins() const noexcept { return pins_; }

 private:
  avatar::Client& client_;
  avatar::Generations& gens_;
  AvatarPublisher& publisher_;
  bool allowed_{false};
  bool paused_{false};
  bool wantSync_{false};
  bool scheduled_{false};
  uint64_t lastRequestMs_{0};
  uint32_t publishedOwner_{0};
  bool published_{false};
  int width_{0}, height_{0};
  bool alpha_{false};
  uint32_t publishes_{0}, publishFailures_{0};
  uint32_t pins_{0};
};

// ---- Link clock ---------------------------------------------------------------------------

// The clock the worker lends LinkCore: it returns the time the worker latched
// before its last LinkCore call, so every timestamp LinkCore takes inside one
// call is the same instant. LinkCore::Poll() reads the time once, then
// QueueWsFrame() re-reads it for each frame it queues inside that Poll (msg3,
// a pong, a keepalive); a later fresh stamp made CheckTimeouts(now) compute
// now - txProgressMs_ below zero, i.e. ~2^64 ms, and end the session as
// WriteStall whenever the frame could not go out at once. Never moves back.
class LatchedClock final : public link::Clock {
 public:
  void Latch(uint64_t nowMs) noexcept { if (nowMs > now_) now_ = nowMs; }
  uint64_t NowMs() override { return now_; }
 private:
  uint64_t now_{0};
};

// ---- Trust roots: PEM bundle -> DER ---------------------------------------------------------

// Decodes every "-----BEGIN CERTIFICATE-----" block of a PEM bundle into
// `der` (strict base64, whitespace allowed), recording each certificate's
// offset and length. `der` may be nullptr to size the output first. Each
// result starts with a DER SEQUENCE whose encoded length matches. Returns the
// number of certificates, or -1 on a malformed block or a full buffer/table.
int PemBundleToDer(const char* pem, size_t pemLen, uint8_t* der, size_t derCap, size_t* derLen,
                   uint32_t* offsets, uint32_t* lengths, size_t maxCerts) noexcept;

// ---- Reconnect policy after a session ends -------------------------------------------------

// A session counts as stable (it resets the reconnect backoff) only when it
// registered and stayed up this long; a session that ends sooner keeps the
// backoff growing, so a fault that recurs right after registration cannot
// reconnect every second.
inline constexpr uint64_t kStableSessionMs = 60000;
inline bool SessionWasStable(bool registered, uint64_t upMs, bool frameTooLarge) noexcept {
  return registered && !frameTooLarge && upMs >= kStableSessionMs;
}
// The least delay before reconnecting after `consecutive` sessions in a row
// ended FrameTooLarge (an inbound message over this device's buffers will be
// sent again on the next session): 0 for the first, then 30 s doubling to
// 5 min.
inline constexpr uint32_t kTooLargeFloorMs = 30000;
inline constexpr uint32_t kTooLargeFloorMaxMs = 300000;
inline uint32_t TooLargeBackoffFloorMs(uint32_t consecutive) noexcept {
  if (consecutive < 2) return 0;
  uint64_t floor = kTooLargeFloorMs;
  for (uint32_t i = 2; i < consecutive && floor < kTooLargeFloorMaxMs; ++i) floor *= 2;
  return floor > kTooLargeFloorMaxMs ? kTooLargeFloorMaxMs : static_cast<uint32_t>(floor);
}

}  // namespace giga::muse
