/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaNetwork.h"
#include "GigaVersion.h"
#include "GigaTime.h"
#include "network/giga_wifi_settings.h"
#include "network/giga_wifi_commit_barrier.h"
#include <cJSON.h>

#include <mbed.h>
#include <atomic>
#include <WiFi.h>
#include <new>
#include <string.h>
#include <time.h>

#include <mg_link_setup.h>

#include "GigaAvatar.h"
#include "GigaConfig.h"
#include "GigaCrypto.h"
#include "GigaDisplay.h"
#include "GigaMbedIO.h"
#include "GigaMemory.h"
#include "GigaPairing.h"
#include "account/giga_account_json.h"
#include "avatar/giga_avatar_alloc.h"
#include "avatar/giga_avatar_client.h"
#include "avatar/giga_avatar_link_transport.h"
#include "voice/giga_voice.h"
#include "voice/giga_voice_link_transport.h"
#include "sdkconfig.h"

namespace gm = giga::muse;
namespace ga = giga::account;
namespace gl = giga::link;
namespace av = giga::avatar;
namespace gv = giga::voice;
namespace nc = musegadgets::noise::core;
using ga::SecureZero;

namespace {

constexpr const char *kFirmwareVersion = MG_GIGA_FIRMWARE_VERSION;
constexpr uint32_t kWakeKick = 1u << 0;
constexpr uint32_t kWakeBridge = 1u << 1;
// Inbound profile: any Noise transport message the server may send (65535 B
// WebSocket payload), and a split service message up to a whole 512 KiB avatar
// file plus 16 KiB of service headers/envelope. Outbound and control are
// unchanged.
constexpr size_t kWsRx = gl::kMaxInboundWsPayloadCeiling;                 // 65535
constexpr size_t kTransportScratch = gl::kMaxInboundWsPayloadCeiling - 16;  // 65519
constexpr size_t kReassembly = av::kEncodedMaxBytes + 16u * 1024u;       // 540672
constexpr size_t kControlRx = 32768;          // LinkBuffers::control_rx: the longest inbound control message
constexpr size_t kInboundSlotCap = kControlRx;  // every message LinkCore delivers fits one slot
constexpr size_t kInboundSlots = 4;
constexpr size_t kResultSlots = 4;
constexpr uint32_t kRssiRefreshMs = 10000;
constexpr uint32_t kEligibilityCheckMs = 250;

uint64_t nowMs();
void note(const char *event, const char *detail, int32_t code = 0);

class AvatarClock final : public av::Clock {
 public:
  uint64_t NowMs() override { return nowMs(); }
};

// Owner: the binding serial, and immediately different once GigaConfig's
// generation moved past the one the worker bound (pair/unpair/revocation),
// before the worker even noticed. Credential: durable token rotations.
class NetGenerations final : public av::Generations {
 public:
  uint32_t Owner() override;
  uint32_t Credential() override;
};

class FacadePublisher final : public gm::AvatarPublisher {
 public:
  bool Publish(const av::Image &image) override;
  void Clear() override { muse_avatar_clear(); }
};

av::AvatarLimits avatarLimits() {
  av::AvatarLimits l;
  l.white_matte = CONFIG_MUSE_AVATAR_WHITE_MATTE != 0;  // as avatar_sync.c's new_image()
  return l;
}

uint64_t voiceRandom();
void serviceWifiScan();
bool serviceWifiJoin();

// Everything large lives here, in SDRAM (placement-new into giga_alloc).
struct Runtime {
  Runtime(uint8_t *httpBuffer, uint8_t *identityBuffer, uint8_t *chunkBuffer)
      : store(ops), api(http, httpBuffer, ga::kMaxResponseBytes), creds(api, store, clock), link(crypto, linkClock),
        transport(link, 10000),
        avatar(transport, avatarClock, generations, identityBuffer, av::kIdentityMaxBytes, chunkBuffer,
               av::kChunkMaxBytes, avatarLimits()),
        sync(avatar, generations, publisher), voiceTransport(link, &voiceRandom) {
    transport.SetClient(&avatar);
    voiceTransport.SetClient(&voice);
  }
  GigaClock clock;
  GigaHttpClient http;
  GigaConfigOps ops;
  gm::ConfigCredentialStore store;
  ga::VmApi api;
  ga::CredentialManager creds;
  ga::VmList vms;
  mg_giga::GigaCrypto crypto;
  gm::LatchedClock linkClock;  // LinkCore's clock: latched by the worker before each LinkCore call
  gl::LinkCore link;
  GigaTlsStream stream;
  gm::ControlRuntime control;
  gm::InboundGate inbound;
  gm::EventLog events;
  gm::ReconnectBackoff backoff;
  gm::ConfigTokens tokens;  // unpair snapshot scratch, wiped after use
  gl::LinkBuffers buffers{};
  GigaConfig config{};      // eligibility snapshot, wiped after use
  char vmId[ga::kVmIdCap]{};
  char vmToken[ga::kTokenCap]{};
  char lastVmId[ga::kVmIdCap]{};  // the VM this binding last used (VM change = new owner)
  // Avatar sync, on the same LinkCore and worker.
  AvatarClock avatarClock;
  NetGenerations generations;
  FacadePublisher publisher;
  av::LinkTransport transport;
  av::Client avatar;
  gm::AvatarSync sync;
  // Push-to-talk voice notes, on the same LinkCore and worker (src/voice).
  gv::LinkTransport voiceTransport;
  gv::Client voice;
};

struct BridgeSlot {
  enum class State : uint8_t { Free, Submitted, InFlight, Done, Abandoned };
  State state{State::Free};
  uint32_t ticket{0};
  uint32_t binding{0};
  char path[gm::kGadgetPathCap]{};
  char range[gm::kGadgetRangeCap]{};
  bool hasRange{false};
  size_t maxBody{0};
  uint32_t timeoutMs{0};
  int64_t stream{0};
  gm::BridgeAccumulator acc;
  uint8_t *buffer{nullptr};  // SDRAM, kGadgetIdentityMax
  gm::BridgeError result{gm::BridgeError::None};
  int32_t status{0};
  size_t len{0};
};

// Shared with other threads under `guard`.
struct Shared {
  GigaNetworkStatus status;
  bool refreshWanted{false};
  bool reconnectWanted{false};
  int pendingPose{-1};
  bool requestsReady{false};
  uint32_t binding{1};
  uint32_t boundConfigGeneration{0};
  // Facade pins coming back to the worker (any thread pushes).
  const av::Image *releases[8]{};
  size_t releaseCount{0};
  uint32_t releaseOverflow{0};
};

Runtime *rt = nullptr;
rtos::Thread *worker = nullptr;
rtos::Mutex guard;
rtos::EventFlags wake;
rtos::Semaphore bridgeDone(0, 1);
rtos::Semaphore trustDone(0, 1);
volatile bool trustCheckWanted = false;
Shared shared;
BridgeSlot slot;
bool running = false;
uint32_t controlDropped = 0;
const char *lastClose = "none";
bool sessionRegisteredOnce = false;
bool avatarReady = false;
constexpr size_t kWifiScanCap=1024;
enum class WifiScanState : uint8_t {Idle,Pending,Running,Ready,Failed};
WifiScanState wifiScanState=WifiScanState::Idle; // under guard
char *wifiScanJson=nullptr;size_t wifiScanLen=0;uint32_t wifiScanTicket=0;
std::atomic<bool> wifiScanRunning{false};
enum class WifiJoinState : uint8_t {Idle,Pending,Running,Ready,Failed};
WifiJoinState wifiJoinState=WifiJoinState::Idle;
giga::wifi::CommitBarrier wifiCommitBarrier;
uint32_t wifiJoinConfigGeneration=0;
uint32_t wifiJoinTicket=0;
char wifiJoinSsid[33]{},wifiJoinPassword[64]{};
uint8_t wifiJoinSecurity=0;
std::atomic<bool> wifiSetupBusy{false},wifiJoinRunning{false};

// Voice: the main thread's side (giga_voice_*) and the view it copies.
gv::PcmRing voiceRing;
gv::Controls voiceCtl;
gv::Front voiceFront;                     // the giga_voice_* calls' state (lock-free)
std::atomic<bool> voiceReady{false};
gv::View voiceView;                       // under guard
gv::Diagnostics voiceDiag;                // worker-owned metadata, copied under guard
uint32_t voiceViewSeq = 0;                // worker: the last seq published

uint64_t nowMs() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(rtos::Kernel::Clock::now().time_since_epoch()).count());
}

void *jsonAlloc(void *, size_t n) { return giga_alloc(n); }
void jsonFree(void *, void *p) { giga_free(p); }
size_t arenaFree(void *) { return giga_memory_free(); }

uint32_t randomU32() {
  uint32_t v = 0;
  if (giga_secure_random(nullptr, reinterpret_cast<uint8_t *>(&v), sizeof v) != 0) v = static_cast<uint32_t>(nowMs());
  return v;
}

uint64_t voiceRandom() { return static_cast<uint64_t>(randomU32()) << 32 | randomU32(); }

// Worker: the voice side of one loop iteration (never draws: the UI copies
// the view with giga_voice_view()).
void voiceStep(bool requestsAllowed) {
  if (!voiceReady.load(std::memory_order_acquire)) return;
  // Owner()+1: any binding change (unpair, re-pair, VM change) is a new
  // owner. A saved configuration newer than the session's binding (the top
  // bit) is not the session's yet: no turn starts until the worker rebinds.
  const uint32_t owner = rt->generations.Owner();
  const bool current = !(owner & 0x80000000u);
  const bool allowed = requestsAllowed && current;
  if (voiceFront.TakeClear()) rt->voice.ClearText();
  const uint64_t voiceNow = nowMs();
  rt->voice.Step(voiceNow, owner + 1u, allowed, giga_node_id());
  // Publish diagnostics every step, even when the text view is unchanged:
  // stalled progress must remain observable without reading worker state.
  const gv::Diagnostics diagnostics = rt->voice.diagnostics(voiceNow);
  guard.lock();
  voiceDiag = diagnostics;
  guard.unlock();
  // Press is accepted only while a turn could start: registered on the
  // current binding (Step re-checks the same fence when it takes the press).
  voiceFront.Publish(rt->voice.last_press(), rt->voice.Active(), allowed, rt->voice.talking_press(),
                     rt->voice.view().phase);
  const gv::View &v = rt->voice.view();
  if (v.seq != voiceViewSeq) {
    voiceViewSeq = v.seq;
    guard.lock();
    voiceView = v;
    guard.unlock();
  }
}

const char *phaseName(GigaNetPhase p) {
  switch (p) {
    case GigaNetPhase::Off: return "off";
    case GigaNetPhase::Dormant: return "dormant";
    case GigaNetPhase::WifiJoin: return "wifi_join";
    case GigaNetPhase::Credentials: return "credentials";
    case GigaNetPhase::Connecting: return "connecting";
    case GigaNetPhase::Handshake: return "handshake";
    case GigaNetPhase::Online: return "online";
    case GigaNetPhase::Backoff: return "backoff";
  }
  return "unknown";
}

const char *closeName(gl::CloseReason r) {
  switch (r) {
    case gl::CloseReason::None: return "none";
    case gl::CloseReason::LocalClose: return "local_close";
    case gl::CloseReason::PeerClosed: return "peer_closed";
    case gl::CloseReason::IoError: return "io_error";
    case gl::CloseReason::HandshakeFailed: return "handshake_failed";
    case gl::CloseReason::HandshakeTimeout: return "handshake_timeout";
    case gl::CloseReason::ProtocolError: return "protocol_error";
    case gl::CloseReason::FrameTooLarge: return "frame_too_large";
    case gl::CloseReason::RxIdleTimeout: return "rx_idle_timeout";
    case gl::CloseReason::WriteStall: return "write_stall";
    case gl::CloseReason::CryptoFailure: return "crypto_failure";
    case gl::CloseReason::ControlRejected: return "control_rejected";
    case gl::CloseReason::ControlReset: return "control_reset";
    case gl::CloseReason::ControlEnded: return "control_ended";
    case gl::CloseReason::ControlTimeout: return "control_timeout";
    case gl::CloseReason::InternalError: return "internal_error";
  }
  return "unknown";
}

uint32_t NetGenerations::Owner() {
  // Read GigaConfig first: its lock can wait on a flash commit, and the
  // network guard must never be held across that.
  uint32_t configGeneration = giga_config_generation();
  guard.lock();
  uint32_t owner = shared.binding;
  bool moved = configGeneration != shared.boundConfigGeneration;
  guard.unlock();
  return moved ? (owner | 0x80000000u) : owner;
}

uint32_t NetGenerations::Credential() { return rt ? rt->ops.commits() : 0; }

// The facade's last reference dropped (any thread): queue the pin back.
void facadeReleased(void *, const void *token) {
  guard.lock();
  if (shared.releaseCount < sizeof shared.releases / sizeof shared.releases[0]) {
    shared.releases[shared.releaseCount++] = static_cast<const av::Image *>(token);
  } else {
    ++shared.releaseOverflow;  // never expected: at most current + replaced pins exist
  }
  guard.unlock();
  wake.set(kWakeKick);
}

bool FacadePublisher::Publish(const av::Image &image) {
  return giga_avatar_publish_borrowed(image.pixels, image.alpha, image.width, image.height,
                                      GigaAvatarOrigin::AuthenticatedSync, &facadeReleased, nullptr, &image);
}

// Worker: return queued facade pins to the client.
void drainReleases() {
  const av::Image *batch[8];
  size_t n = 0;
  guard.lock();
  n = shared.releaseCount;
  for (size_t i = 0; i < n; ++i) batch[i] = shared.releases[i];
  shared.releaseCount = 0;
  guard.unlock();
  for (size_t i = 0; i < n; ++i) rt->sync.Release(batch[i]);
}

void publishAvatarStatus() {
  gm::AvatarSyncStatus a = rt->sync.status();
  guard.lock();
  GigaNetworkStatus &st = shared.status;
  st.avatar_ready = avatarReady;
  st.avatar_result = gm::SyncResultName(a.last);
  st.avatar_phase = a.phase == av::Phase::Idle ? "idle" : a.phase == av::Phase::Identity ? "identity" : "download";
  st.avatar_completions = a.completions;
  st.avatar_failures = a.failures;
  st.avatar_publishes = a.publishes;
  st.avatar_http = a.http_status;
  st.avatar_bytes = a.bytes_received;
  st.avatar_identity_bytes = a.identity_bytes;
  st.avatar_file_bytes = a.file_bytes;
  st.avatar_encoded_bytes = a.encoded_bytes;
  st.avatar_reported_total = a.reported_total;
  st.avatar_failed_phase = a.failed_phase;
  st.avatar_failed_offset = a.failed_offset;
  st.avatar_failed_length = a.failed_length;
  st.avatar_whole_fallbacks = a.whole_fallbacks;
  st.avatar_accept_ranges = a.accept_ranges;
  std::memcpy(st.avatar_http_error_code, a.http_error_code, sizeof(st.avatar_http_error_code));
  st.avatar_width = a.width;
  st.avatar_height = a.height;
  st.avatar_alpha = a.has_alpha;
  st.avatar_published = a.published;
  st.avatar_decode_error = a.decode_error ? a.decode_error : "none";
  guard.unlock();
}

// Worker: the avatar side of one loop iteration.
void avatarStep(bool requestsAllowed, bool pauseStarts = false) {
  drainReleases();
  if (!avatarReady) return;
  rt->sync.SetRequestsAllowed(requestsAllowed);
  rt->sync.SetStartsPaused(pauseStarts);
  bool want = false;
  guard.lock();
  want = shared.refreshWanted;
  guard.unlock();
  if (want && rt->sync.RequestRefresh()) {
    guard.lock();
    shared.refreshWanted = false;
    guard.unlock();
  }
  gm::AvatarSyncStatus before = rt->sync.status();
  av::SyncResult r = rt->sync.Poll(nowMs());
  if (r != av::SyncResult::None) {
    note(r == av::SyncResult::Updated || r == av::SyncResult::UpToDate ? "avatar_synced" : "avatar_sync_failed",
         gm::SyncResultName(r), r == av::SyncResult::HttpError ? rt->sync.status().http_status : 0);
  }
  gm::AvatarSyncStatus after = rt->sync.status();
  if (r != av::SyncResult::None || before.phase != after.phase || before.published != after.published) {
    publishAvatarStatus();
  }
}

void setPhase(GigaNetPhase phase, const char *reason, uint32_t backoffMs = 0) {
  guard.lock();
  shared.status.phase = phase;
  shared.status.phase_name = phaseName(phase);
  shared.status.reason = reason ? reason : "none";
  shared.status.backoff_ms = backoffMs;
  guard.unlock();
}

void note(const char *event, const char *detail, int32_t code) {
  rt->events.Add(nowMs() / 1000, event, detail, code);
}

void setLink(bool up, bool registered, bool heartbeatRegistered) {
  guard.lock();
  shared.status.link = up;
  shared.status.registered = registered;
  shared.status.heartbeat_registered = heartbeatRegistered;
  shared.requestsReady = up && registered;
  guard.unlock();
}

// ---- Bridge (worker side) ------------------------------------------------------------------

void bridgeFinishLocked(gm::BridgeError e, int32_t status, size_t len) {
  slot.result = e;
  slot.status = status;
  slot.len = e == gm::BridgeError::None ? len : 0;
  if (e != gm::BridgeError::None && slot.buffer) SecureZero(slot.buffer, gm::kGadgetIdentityMax);
  slot.state = BridgeSlot::State::Done;
  bridgeDone.release();
}

// Without a session: nothing can be in flight; fail what waits.
void bridgeServiceIdle(gm::BridgeError why) {
  guard.lock();
  if (slot.state == BridgeSlot::State::Submitted || slot.state == BridgeSlot::State::InFlight) {
    bridgeFinishLocked(why, 0, 0);
  } else if (slot.state == BridgeSlot::State::Abandoned) {
    if (slot.buffer) SecureZero(slot.buffer, gm::kGadgetIdentityMax);
    slot.state = BridgeSlot::State::Free;
  }
  guard.unlock();
}

bool bridgeService(bool requestsAllowed) {
  bool progress = false;
  guard.lock();
  switch (slot.state) {
    case BridgeSlot::State::Submitted:
      if (slot.binding != shared.binding) {
        bridgeFinishLocked(gm::BridgeError::BindingChanged, 0, 0);
        progress = true;
      } else if (!requestsAllowed) {
        bridgeFinishLocked(gm::BridgeError::NotReady, 0, 0);
        progress = true;
      } else if (rt->link.CanStartSend()) {
        nc::HeaderView headers[1] = {{nc::StringView("Range"), nc::StringView(slot.range)}};
        gl::RequestOptions o;
        o.service = nc::ServiceType::Gadget;
        o.verb = nc::StringView("GET");
        o.path = nc::StringView(slot.path);
        o.headers = nc::Span<const nc::HeaderView>(headers, slot.hasRange ? 1 : 0);
        o.timeout_ms = slot.timeoutMs;
        o.idle_timeout_ms = slot.timeoutMs;
        o.max_response_body = slot.maxBody;
        o.callback = &gm::BridgeAccumulator::Callback;
        o.ctx = &slot.acc;
        slot.acc.Begin(slot.buffer, slot.maxBody);
        gl::OpenRequestResult r = rt->link.OpenRequest(o);  // copies its inputs; no callback runs here
        if (r.result == gl::LinkResult::Ok) {
          slot.stream = r.stream_id;
          slot.state = BridgeSlot::State::InFlight;
          progress = true;
        } else if (r.result != gl::LinkResult::Busy && r.result != gl::LinkResult::NoStream) {
          bridgeFinishLocked(gm::BridgeError::NotReady, 0, 0);
          progress = true;
        }
      }
      break;
    case BridgeSlot::State::InFlight:
      if (slot.acc.done()) {
        bridgeFinishLocked(slot.acc.error(), slot.acc.status(), slot.acc.length());
        progress = true;
      }
      break;
    case BridgeSlot::State::Abandoned:
      if (slot.stream && !slot.acc.done()) (void)rt->link.Cancel(slot.stream);  // no more callbacks
      if (slot.buffer) SecureZero(slot.buffer, gm::kGadgetIdentityMax);
      slot.stream = 0;
      slot.state = BridgeSlot::State::Free;
      progress = true;
      break;
    default:
      break;
  }
  guard.unlock();
  return progress;
}

// ---- Binding ---------------------------------------------------------------------------------

// A pair/unpair/revocation happened: hide personal surfaces immediately and
// start a new binding (outstanding bridge requests fail).
void bindingChanged(const char *why, uint32_t configGeneration) {
  muse_avatar_clear();
  guard.lock();
  if (++shared.binding == 0) ++shared.binding;
  shared.binding &= 0x7fffffffu;  // NetGenerations uses the top bit
  if (shared.binding == 0) shared.binding = 1;
  shared.boundConfigGeneration = configGeneration;
  shared.status.binding = shared.binding;
  shared.requestsReady = false;
  shared.refreshWanted = false;
  shared.reconnectWanted = false;
  shared.pendingPose = -1;
  guard.unlock();
  if (avatarReady) rt->sync.OwnerChanged();
  drainReleases();
  bridgeServiceIdle(gm::BridgeError::BindingChanged);
  SecureZero(rt->lastVmId, sizeof rt->lastVmId);
  publishAvatarStatus();
  note("binding_changed", why);
}

struct Eligibility {
  bool ok{false};
  const char *reason{"unknown"};
  uint32_t generation{0};
  uint8_t security{0};
};

Eligibility checkEligible() {
  Eligibility e;
  uint32_t before = giga_config_generation();
  bool unknown = giga_config_unknown();
  giga_config_copy(rt->config);
  e.generation = before;
  if (giga_config_generation() != before) e.reason = "config_changing";
  else if (unknown) e.reason = "storage_unknown";
  else if (!(rt->config.setupFlags & 1) || !rt->config.accessToken[0]) e.reason = "not_paired";
  else if (!rt->config.ssid[0]) e.reason = "no_wifi_config";
  else if (!giga_node_id()[0]) e.reason = "no_identity";
  else {
    e.ok = true;
    e.reason = "none";
    e.security = rt->config.security;
  }
  // Keep the snapshot only while the caller joins Wi-Fi.
  if (!e.ok) SecureZero(&rt->config, sizeof rt->config);
  return e;
}

bool stillBound(uint32_t generation) {
  return giga_config_generation() == generation && !giga_config_unknown() && giga_config_provisioned();
}

// Worker: a console trust-root check (RAM parse only; trust state and its
// metrics belong to this thread).
void serviceTrustCheck() {
  if (!trustCheckWanted) return;
  (void)giga_tls_trust_ready();
  trustCheckWanted = false;
  trustDone.release();
}

// Sleeps up to `ms`, serving the bridge; false if the binding moved.
bool idleWait(uint32_t ms, uint32_t generation, bool checkBinding) {
  uint64_t end = nowMs() + ms;
  for (;;) {
    bridgeServiceIdle(gm::BridgeError::NotReady);
    avatarStep(false);
    voiceStep(false);
    (void)serviceWifiJoin();
    serviceWifiScan();
    serviceTrustCheck();
    if (checkBinding && !stillBound(generation)) return false;
    uint64_t now = nowMs();
    if (now >= end) return true;
    uint64_t left = end - now;
    uint32_t flags = wake.wait_any(kWakeKick | kWakeBridge, static_cast<uint32_t>(left > 200 ? 200 : left));
    if (!(flags & osFlagsError) && (flags & kWakeKick) && !checkBinding) return true;
  }
}

// ---- Wi-Fi and clock -----------------------------------------------------------------------

bool ensureWifi(uint8_t security) {
  // A re-setup may replace Wi-Fi without changing the physical identity.
  // Do not keep a connection to an old SSID simply because it has an IP.
  if (WiFi.status() == WL_CONNECTED && WiFi.SSID() && !strcmp(WiFi.SSID(), rt->config.ssid)) {
    SecureZero(&rt->config, sizeof rt->config);
    return true;
  }
  if (WiFi.status() == WL_CONNECTED) WiFi.disconnect();
  setPhase(GigaNetPhase::WifiJoin, "joining");
  WiFi.setTimeout(15000);
  uint64_t joinedAt=nowMs();
  int st = security == 0 ? WiFi.begin(rt->config.ssid) : WiFi.begin(rt->config.ssid, rt->config.password, ENC_TYPE_CCMP);
  SecureZero(&rt->config, sizeof rt->config);
  bool ok = st == WL_CONNECTED;
  guard.lock();
  ++shared.status.wifi_join_attempts;shared.status.wifi_join_result=st;
  uint64_t duration=nowMs()-joinedAt;shared.status.wifi_join_ms=static_cast<uint32_t>(duration>0xffffffffull?0xffffffffull:duration);
  shared.status.wifi = ok;
  guard.unlock();
  note(ok ? "wifi_connected" : "wifi_join_failed", nullptr, ok ? 0 : st);
  return ok;
}

bool ensureClock() {
  bool valid = giga_clock_ensure();
  GigaClockStatus clock;
  giga_clock_status(clock);
  note(valid ? "clock_ready" : "clock_unset", valid ? clock.source : clock.error);
  return valid;
}

void serviceWifiScan() {
  if(!wifiScanJson || rt->voice.Active() || wifiSetupBusy.load(std::memory_order_acquire))return;
  guard.lock();
  if(wifiScanState!=WifiScanState::Pending) {guard.unlock();return;}
  uint32_t ticket=wifiScanTicket;
  wifiScanState=WifiScanState::Running;wifiScanRunning.store(true,std::memory_order_release);
  guard.unlock();
  int count=WiFi.scanNetworks();
  cJSON *networks=cJSON_CreateArray();bool ok=count>=0 && networks;
  unsigned emitted=0;
  for(int i=0;ok && i<count && i<32 && emitted<8;++i) {
    char *ssid=WiFi.SSID(static_cast<uint8_t>(i));size_t n=ssid?strlen(ssid):0;
    if(!giga::wifi::valid(ssid,n,nullptr,0))continue;
    cJSON *entry=cJSON_CreateObject();
    ok=entry && cJSON_AddStringToObject(entry,"ssid",ssid) &&
       cJSON_AddNumberToObject(entry,"rssi",WiFi.RSSI(static_cast<uint8_t>(i))) &&
       cJSON_AddBoolToObject(entry,"secure",WiFi.encryptionType(static_cast<uint8_t>(i))!=ENC_TYPE_NONE);
    if(ok) {cJSON_AddItemToArray(networks,entry);++emitted;}else cJSON_Delete(entry);
  }
  char result[kWifiScanCap]{};
  if(ok)ok=cJSON_PrintPreallocated(networks,result,sizeof(result),0)!=0;
  size_t len=ok?strlen(result):0;cJSON_Delete(networks);
  guard.lock();
  if(ticket==wifiScanTicket && wifiScanState==WifiScanState::Running) {
    if(ok)memcpy(wifiScanJson,result,len+1);
    wifiScanLen=len;wifiScanState=ok?WifiScanState::Ready:WifiScanState::Failed;
    shared.status.wifi_scan_pending=false;++shared.status.wifi_scan_completions;
  }
  wifiScanRunning.store(false,std::memory_order_release);guard.unlock();
  SecureZero(result,sizeof(result));
}

bool serviceWifiJoin() {
  guard.lock();
  if(wifiJoinState==WifiJoinState::Ready && !wifiCommitBarrier.waiting(giga_config_generation())) {
    wifiJoinState=WifiJoinState::Idle;wifiCommitBarrier.completed();wifiSetupBusy.store(false,std::memory_order_release);
  }
  if(wifiJoinState!=WifiJoinState::Pending) {
    bool active=wifiJoinState==WifiJoinState::Running || wifiJoinState==WifiJoinState::Ready;
    guard.unlock();return active;
  }
  if(rt->voice.Active() || wifiScanRunning.load(std::memory_order_acquire)) {guard.unlock();return true;}
  uint32_t ticket=wifiJoinTicket;uint8_t security=wifiJoinSecurity;
  char ssid[33],password[64];memcpy(ssid,wifiJoinSsid,sizeof(ssid));memcpy(password,wifiJoinPassword,sizeof(password));
  SecureZero(wifiJoinSsid,sizeof(wifiJoinSsid));SecureZero(wifiJoinPassword,sizeof(wifiJoinPassword));
  wifiJoinState=WifiJoinState::Running;wifiJoinRunning.store(true,std::memory_order_release);guard.unlock();
  rt->link.Close();rt->stream.Close();
  WiFi.disconnect();WiFi.setTimeout(15000);
  uint64_t start=nowMs();
  int st=security==0?WiFi.begin(ssid):WiFi.begin(ssid,password,ENC_TYPE_CCMP);
  SecureZero(ssid,sizeof(ssid));SecureZero(password,sizeof(password));
  guard.lock();
  bool current=ticket==wifiJoinTicket && wifiJoinState==WifiJoinState::Running;
  if(current) {
    wifiJoinState=st==WL_CONNECTED?WifiJoinState::Ready:WifiJoinState::Failed;
    if(st==WL_CONNECTED)wifiCommitBarrier.joined(wifiJoinConfigGeneration);
    ++shared.status.wifi_join_attempts;shared.status.wifi_join_result=st;
    uint64_t took=nowMs()-start;shared.status.wifi_join_ms=static_cast<uint32_t>(took>0xffffffffull?0xffffffffull:took);
    shared.status.wifi=st==WL_CONNECTED;
    if(st!=WL_CONNECTED)wifiSetupBusy.store(false,std::memory_order_release);
  }
  wifiJoinRunning.store(false,std::memory_order_release);
  guard.unlock();
  if(!current && st==WL_CONNECTED)WiFi.disconnect();
  return current && st==WL_CONNECTED;
}


void refreshRssi(uint64_t now, uint64_t &last) {
  if (now - last < kRssiRefreshMs && last != 0) return;
  last = now;
  bool connected = WiFi.status() == WL_CONNECTED;
  int32_t rssi = connected ? WiFi.RSSI() : 0;
  guard.lock();
  shared.status.wifi = connected;
  shared.status.rssi_known = connected && rssi < 0;
  shared.status.rssi_dbm = rssi;
  guard.unlock();
}

// ---- Credentials -----------------------------------------------------------------------------

ga::CredentialOutcome drive(ga::CredentialOutcome o, uint32_t generation, bool *cancelled) {
  *cancelled = false;
  while (o == ga::CredentialOutcome::InProgress) {
    if (!stillBound(generation)) {
      rt->creds.Cancel();
      *cancelled = true;
      return ga::CredentialOutcome::Failed;
    }
    uint64_t due = rt->creds.next_due_ms(), now = nowMs();
    if (due > now) {
      (void)idleWait(static_cast<uint32_t>(due - now > 500 ? 500 : due - now), generation, true);
      continue;
    }
    o = rt->creds.Poll();
  }
  return o;
}

// ---- Session ---------------------------------------------------------------------------------

struct SessionResult {
  gl::CloseReason reason{gl::CloseReason::None};
  uint64_t upMs{0};  // established until closed
  int32_t controlStatus{0};
  bool registered{false};
  bool rejected{false};
  bool unbound{false};
};

gm::HealthSnapshot health(bool established, bool registered) {
  gm::HealthSnapshot h;
  h.uptime_s = nowMs() / 1000;
  guard.lock();
  h.wifi_connected = shared.status.wifi;
  h.rssi_known = shared.status.rssi_known;
  h.rssi_dbm = shared.status.rssi_dbm;
  h.reconnects = shared.status.reconnects;
  guard.unlock();
  h.link_established = established;
  h.registered = registered;
  h.sdram_free = giga_memory_free();
  h.sdram_largest = giga_memory_largest();
  h.results_dropped = rt->control.results_dropped();
  h.control_dropped = controlDropped;
  h.version = kFirmwareVersion;
  h.events = &rt->events;
  return h;
}

void onControlMessage(void *, nc::ConstByteSpan message) {
  // Inside LinkCore::Poll(): copy only.
  // Copy, or record an explicit busy reply / session end (never a silent drop).
  rt->inbound.OnMessage(message.data(), message.size());
}
void onClosed(void *, gl::CloseReason reason) { lastClose = closeName(reason); }

// The server unpaired this node: erase only the pair this binding holds
// (Wi-Fi kept), as reset_setup_from_control(SETUP_RESET_KEEP_WIFI) does.
void serverUnpair(uint32_t generation) {
  muse_avatar_clear();
  rt->ops.Snapshot(rt->tokens);
  bool same = !rt->tokens.unknown && rt->tokens.paired && rt->tokens.generation == generation;
  bool erased = same && rt->ops.ErasePair(rt->tokens.refresh);
  SecureZero(&rt->tokens, sizeof rt->tokens);
  note("server_unpaired", erased ? "erased" : same ? "erase_failed" : "already_changed");
}

uint32_t capabilities() {
  uint32_t caps = gm::kCapHealth | gm::kCapGuide | gm::kCapAvatarPose;
  if (avatarReady) caps |= gm::kCapAvatarRefresh;  // the integrated client really syncs
  return caps;
}

void executePending(const gm::PendingCommand &cmd) {
  if (cmd.kind == gm::PendingCommand::Kind::AvatarPose) {
    static const char *const kNames[] = {"idle", "thinking", "listening", "speaking", "happy"};
    guard.lock();
    shared.pendingPose = static_cast<int>(cmd.pose);
    guard.unlock();
    char payload[64];
    snprintf(payload, sizeof payload, "{\"pose\":\"%s\",\"queued\":true}", kNames[static_cast<int>(cmd.pose)]);
    (void)rt->control.Complete(cmd, true, payload, nullptr);
  } else if (cmd.kind == gm::PendingCommand::Kind::AvatarRefresh) {
    bool queued = avatarReady && rt->sync.RequestRefresh();
    (void)rt->control.Complete(cmd, queued, queued ? "{\"refresh\":\"queued\"}" : nullptr,
                               queued ? nullptr : "avatar sync needs a registered link session");
  }
}

SessionResult runSession(uint32_t generation) {
  SessionResult result;
  guard.lock();shared.reconnectWanted=false;guard.unlock();
  rt->control.Reset();
  rt->inbound.Clear();
  lastClose = "none";
  gl::LinkCallbacks callbacks;
  callbacks.ctx = rt;
  callbacks.on_control_message = &onControlMessage;
  callbacks.on_closed = &onClosed;
  gl::LinkLimits limits;
  limits.max_inbound_ws_payload = kWsRx;
  uint64_t establishedAt = 0;
  rt->linkClock.Latch(nowMs());
  if (rt->link.Begin(rt->stream, rt->buffers, limits, callbacks) != gl::LinkResult::Ok) {
    result.reason = gl::CloseReason::InternalError;
    return result;
  }
  setPhase(GigaNetPhase::Handshake, "noise_xx");
  guard.lock();
  ++shared.status.sessions;
  guard.unlock();
  bool controlOpened = false, announced = false;
  uint64_t lastCheck = 0, lastRssi = 0;
  char displayName[32] = {};
  uint8_t address[6] = {};
  for (;;) {
    // One instant for everything LinkCore stamps in this iteration (Poll, then
    // control sends, Gadget requests and the avatar client's opens).
    rt->linkClock.Latch(nowMs());
    guard.lock();
    bool reconnectRequested=shared.reconnectWanted;
    shared.reconnectWanted=false;
    guard.unlock();
    if(reconnectRequested) {
      note("link_reconnect_requested", "local_diagnostic");
      rt->link.Close();
      break;
    }
    gl::LinkState st = rt->link.Poll();
    if (st == gl::LinkState::Closed) break;
    uint64_t now = nowMs();
    bool progress = false;
    if (now - lastCheck >= kEligibilityCheckMs) {
      lastCheck = now;
      if (!stillBound(generation)) {
        result.unbound = true;
        rt->link.Close();
        continue;
      }
      if (WiFi.status() != WL_CONNECTED) {
        note("wifi_lost", nullptr);
        rt->link.Close();
        continue;
      }
      refreshRssi(now, lastRssi);
    }
    if (rt->link.IsEstablished()) {
      if (!announced) {
        announced = true;
        establishedAt = nowMs();
        setPhase(GigaNetPhase::Online, "established");
        setLink(true, false, false);
        note("link_established", nullptr);
      }
      if (!controlOpened && rt->link.control_state() == gl::ControlState::None) {
        if (rt->link.OpenControl(nc::StringView("/api/gadget/control"), {}) == gl::LinkResult::Ok) {
          controlOpened = true;
          progress = true;
        }
      }
      if (controlOpened && rt->control.register_state() == gm::RegisterState::None) {
        uint8_t random16[16];
        GigaConfig *cfg = &rt->config;
        giga_config_copy(*cfg);
        memcpy(address, cfg->bdAddress, 6);
        SecureZero(cfg, sizeof *cfg);
        if (!mgls_format_name(displayName, sizeof displayName, "GIGA", address)) {
          snprintf(displayName, sizeof displayName, "%s", giga_node_id());
        }
        gm::RegisterIdentity who{giga_node_id(), displayName, kFirmwareVersion};
        ga::RegisterError e = giga_secure_random(nullptr, random16, sizeof random16) == 0
                                  ? rt->control.BuildRegister(who, capabilities(), random16)
                                  : ga::RegisterError::NoRandom;
        SecureZero(random16, sizeof random16);
        if (e != ga::RegisterError::None) {
          note("register_build_failed", nullptr, static_cast<int32_t>(e));
          rt->link.Close();
          continue;
        }
      }
      if (rt->control.register_state() == gm::RegisterState::Built && rt->link.ControlSendIdle()) {
        gl::LinkResult r = rt->link.SendControlMessage(
            nc::ConstByteSpan(reinterpret_cast<const uint8_t *>(rt->control.register_json()), rt->control.register_len()));
        if (r == gl::LinkResult::Ok) {
          rt->control.NoteRegisterSent();
          progress = true;
        } else if (r != gl::LinkResult::Busy) {
          rt->link.Close();
          continue;
        }
      }
    }
    // Messages LinkCore skipped (longer than control_rx) or that did not fit
    // the queue end the session explicitly: the VM then fails what it sent.
    rt->inbound.NoteSkipped(rt->link.stats().control_skipped);
    if (rt->inbound.MustClose()) {
      ++controlDropped;
      note("control_closed", rt->inbound.close_reason());
      rt->link.Close();
      continue;
    }
    // Invokes the full queue turned away get a correlated busy error.
    char busyId[129];
    while (rt->control.ResultSpace() > 0 && rt->inbound.PopBusyId(busyId, sizeof busyId)) {
      progress = true;
      (void)rt->control.Reject(busyId, "device control queue full; retry the command");
      SecureZero(busyId, sizeof busyId);
    }
    // Inbound control messages, only while every invoke can be answered.
    const uint8_t *msg = nullptr;
    size_t msgLen = 0;
    while (rt->control.ResultSpace() > 0 && rt->inbound.ring().Front(&msg, &msgLen)) {
      progress = true;
      gm::InboundResult in = rt->control.Handle(reinterpret_cast<const char *>(msg), msgLen,
                                                health(true, rt->control.RequestsAllowed()));
      rt->inbound.ring().Pop();
      if (in.register_reply) {
        bool ok = in.reply == ga::RegisterReply::Registered || in.reply == ga::RegisterReply::AcceptedNotRegistered;
        note(ok ? "link_registered" : "register_rejected",
             in.reply == ga::RegisterReply::Registered ? "registered" : ok ? "accepted" : nullptr);
        if (!ok) {
          result.rejected = true;
          rt->link.Close();
          break;
        }
        result.registered = true;
        setLink(true, true, in.reply == ga::RegisterReply::Registered);
      }
      if (in.unpaired) {
        serverUnpair(generation);
        result.unbound = true;
        rt->link.Close();
        break;
      }
      if (in.pending.kind != gm::PendingCommand::Kind::None) executePending(in.pending);
    }
    if (rt->link.state() == gl::LinkState::Closed) break;
    gm::RegisterState rs = rt->control.register_state();
    bool controlReady = rs != gm::RegisterState::None && rs != gm::RegisterState::Built;
    if (controlReady && rt->link.ControlSendIdle()) {
      const uint8_t *json = nullptr;
      size_t len = 0;
      if (rt->control.FrontResult(&json, &len)) {
        gl::LinkResult r = rt->link.SendControlMessage(nc::ConstByteSpan(json, len));
        if (r == gl::LinkResult::Ok) {
          rt->control.PopResult();
          progress = true;
        } else if (r != gl::LinkResult::Busy) {
          rt->link.Close();
          continue;
        }
      } else if (rt->control.HeartbeatDue(now)) {
        gl::LinkResult r = rt->link.SendControlMessage(
            nc::ConstByteSpan(reinterpret_cast<const uint8_t *>(ga::kHeartbeatJson), sizeof(ga::kHeartbeatJson) - 1));
        if (r == gl::LinkResult::Ok) {
          rt->control.NoteHeartbeatSent(now);
          guard.lock();++shared.status.heartbeats;guard.unlock();
          progress = true;
        }
      }
    }
    // link.Poll(); avatar.Poll(): the client opens/cancels/decodes here,
    // never from inside a LinkCore callback.
    // The avatar starts no download while a voice turn holds the session's
    // streams (3 at most: note, subscription, a Gadget bridge request).
    avatarStep(rt->control.RequestsAllowed(), rt->voice.Active());
    voiceStep(rt->control.RequestsAllowed());
    (void)serviceWifiJoin();
    serviceWifiScan();
    serviceTrustCheck();
    progress = bridgeService(rt->control.RequestsAllowed()) || progress;
    // Sample LinkCore only on its owning worker, then publish under the
    // shared-status lock. The display must not inspect mutable stream state.
    {
      const gl::LinkStats &stats=rt->link.stats();
      const GigaStreamMetrics &tx=rt->stream.stream_metrics();
      uint64_t txAge=tx.tx_pending && tx.tx_progress_ms && nowMs()>=tx.tx_progress_ms?nowMs()-tx.tx_progress_ms:0;
      guard.lock();
      shared.status.link_tx_bytes=tx.tx_bytes;shared.status.link_tx_would_block=tx.tx_would_block;
      shared.status.link_tx_errors=tx.tx_errors;shared.status.link_tx_pending=tx.tx_pending;
      shared.status.link_tx_stall_ms=static_cast<uint32_t>(txAge>0xffffffffull?0xffffffffull:txAge);
      shared.status.link_max_ws_rx=stats.max_ws_message_rx;
      shared.status.link_max_service_rx=stats.max_service_message_rx;
      shared.status.control_dropped=controlDropped;
      shared.status.results_dropped=rt->control.results_dropped();
      shared.status.control_busy_replies=rt->inbound.busy_replies();
      shared.status.control_overflow_closes=rt->inbound.overflow_closes();
      guard.unlock();
    }
    if (!progress) (void)wake.wait_any(kWakeBridge, 2);
  }
  result.reason = rt->link.close_reason();
  result.controlStatus = rt->link.control_status();
  result.upMs = establishedAt ? nowMs() - establishedAt : 0;
  {
    const gl::LinkStats &st = rt->link.stats();
    guard.lock();
    shared.status.link_max_ws_rx = st.max_ws_message_rx;
    shared.status.link_max_service_rx = st.max_service_message_rx;
    if (result.reason == gl::CloseReason::FrameTooLarge) {
      ++shared.status.frame_too_large;
      shared.status.too_large_where = st.too_large_where;
      shared.status.too_large_bytes = st.too_large_bytes > 0xffffffffull ? 0xffffffffu : static_cast<uint32_t>(st.too_large_bytes);
    }
    guard.unlock();
    if (result.reason == gl::CloseReason::FrameTooLarge) {
      note("frame_too_large", st.too_large_where == 1 ? "websocket" : st.too_large_where == 2 ? "transport"
                              : st.too_large_where == 3 ? "reassembly" : st.too_large_where == 4 ? "handshake" : "unknown",
           static_cast<int32_t>(st.too_large_bytes > 0x7fffffff ? 0x7fffffff : st.too_large_bytes));
    }
  }
  setLink(false, false, false);
  avatarStep(false);  // its open request already ended with the session
  voiceStep(false);   // a turn in flight fails: LOST CONNECTION TO MUSE
  bridgeServiceIdle(gm::BridgeError::SessionClosed);
  rt->stream.Close();
  rt->inbound.Clear();
  rt->control.Reset();
  note("link_closed", lastClose);
  return result;
}

// ---- Worker ----------------------------------------------------------------------------------

void backoffWait(gm::ReconnectBackoff::Kind kind, const char *why, uint32_t generation, uint32_t floorMs = 0) {
  uint32_t ms = rt->backoff.Next(kind, randomU32());
  if (ms < floorMs) ms = floorMs;
  setPhase(GigaNetPhase::Backoff, why, ms);
  (void)idleWait(ms, generation, true);
}

void workerMain() {
  uint32_t tooLargeStreak = 0;
  uint32_t lastGeneration = 0;
  bool seen = false;
  for (;;) {
    if(serviceWifiJoin()) {(void)idleWait(200,giga_config_generation(),false);continue;}
    Eligibility e = checkEligible();
    if (seen && e.generation != lastGeneration) bindingChanged("config_generation", e.generation);
    if (!seen) {
      guard.lock();
      shared.boundConfigGeneration = e.generation;
      guard.unlock();
    }
    lastGeneration = e.generation;
    seen = true;
    if (!e.ok) {
      setPhase(GigaNetPhase::Dormant, e.reason);
      if (!strcmp(e.reason, "not_paired") && WiFi.status() == WL_CONNECTED) {
        WiFi.disconnect();
        guard.lock();
        shared.status.wifi = false;
        guard.unlock();
      }
      (void)idleWait(1000, e.generation, false);
      continue;
    }
    if (!ensureWifi(e.security)) {
      backoffWait(gm::ReconnectBackoff::Kind::Network, "wifi_join_failed", e.generation);
      continue;
    }
    if(wifiSetupBusy.load(std::memory_order_acquire))continue;
    if (!ensureClock()) {
      // Do not contact account endpoints with an unset clock, and never
      // mistake a TLS/time failure for permission to erase the pairing.
      backoffWait(gm::ReconnectBackoff::Kind::Network, "clock_unset", e.generation, 30000);
      continue;
    }

    // Device token + fetch_vms for this binding only.
    setPhase(GigaNetPhase::Credentials, "fetch_vms");
    rt->store.Bind(e.generation);
    giga_config_copy(rt->config);
    bool sdkOk = rt->api.SetSdkToken(rt->config.sdkToken[0] ? rt->config.sdkToken : nullptr) == ga::ApiResult::Ok;
    SecureZero(&rt->config, sizeof rt->config);
    if (!sdkOk) note("sdk_token_invalid", nullptr);
    if (!rt->creds.SetDeviceId(giga_node_id())) {
      setPhase(GigaNetPhase::Dormant, "no_identity");
      (void)idleWait(5000, e.generation, true);
      continue;
    }
    bool cancelled = false;
    ga::CredentialOutcome o = drive(rt->creds.BeginFetchVms(&rt->vms), e.generation, &cancelled);
    if (cancelled) continue;
    if (o != ga::CredentialOutcome::Ready) {
      ga::Wipe(rt->vms);
      switch (o) {
        case ga::CredentialOutcome::Revoked:
          note("credentials_revoked", nullptr);
          muse_avatar_clear();  // the store erased the pair: next pass rebinds
          continue;
        case ga::CredentialOutcome::NeedsPairing:
          continue;
        case ga::CredentialOutcome::BackingOff:
        case ga::CredentialOutcome::Refused: {
          note("credentials_refused", nullptr);
          uint64_t wait = rt->creds.refusal_interval_ms();
          backoffWait(gm::ReconnectBackoff::Kind::Auth, "credentials_refused", e.generation,
                      static_cast<uint32_t>(wait > 1800000 ? 1800000 : wait));
          continue;
        }
        case ga::CredentialOutcome::StoreFailed:
          note("credential_store_failed", nullptr);
          backoffWait(gm::ReconnectBackoff::Kind::Network, "credential_store_failed", e.generation);
          continue;
        default:
          note("credentials_failed", nullptr, rt->api.last_status());
          backoffWait(gm::ReconnectBackoff::Kind::Network, "credentials_failed", e.generation);
          continue;
      }
    }
    const ga::VmEntry *vm = ga::FindDefaultVm(rt->vms);
    const char *token = nullptr;
    bool params = vm && ga::VmConnectParams(*vm, rt->vmId, sizeof rt->vmId, &token) && token &&
                  strlen(token) < sizeof rt->vmToken;
    if (params) memcpy(rt->vmToken, token, strlen(token) + 1);
    ga::Wipe(rt->vms);
    if (params && rt->lastVmId[0] && strcmp(rt->lastVmId, rt->vmId) != 0) {
      bindingChanged("vm_changed", e.generation);  // another VM: another owner for the avatar
    }
    if (params) memcpy(rt->lastVmId, rt->vmId, sizeof rt->lastVmId);
    if (!params) {
      note("no_usable_vm", nullptr);
      backoffWait(gm::ReconnectBackoff::Kind::Auth, "no_usable_vm", e.generation);
      continue;
    }

    // Verified TLS to the allowlisted noise host + /v1/noise upgrade.
    setPhase(GigaNetPhase::Connecting, "noise_upgrade");
    int httpStatus = 0;
    gm::UpgradeVerdict v = rt->stream.OpenNoise(ga::kDefaultNoiseHost, rt->vmId, rt->vmToken, &httpStatus);
    SecureZero(rt->vmToken, sizeof rt->vmToken);
    SecureZero(rt->vmId, sizeof rt->vmId);
    if (v == gm::UpgradeVerdict::AuthRejected) {
      note("upgrade_auth_rejected", nullptr, httpStatus);
      // app.c after ws_auth_failed: refresh, never re-present the refused token.
      (void)drive(rt->creds.BeginEnsure(true, false), e.generation, &cancelled);
      backoffWait(gm::ReconnectBackoff::Kind::Auth, "upgrade_auth_rejected", e.generation);
      continue;
    }
    if (v != gm::UpgradeVerdict::Accepted) {
      note("upgrade_failed", nullptr, httpStatus);
      backoffWait(gm::ReconnectBackoff::Kind::Network, "upgrade_failed", e.generation);
      continue;
    }
    rt->creds.NoteVmCredentialsAccepted();

    SessionResult s = runSession(e.generation);
    guard.lock();
    ++shared.status.reconnects;
    shared.status.last_close = lastClose;
    guard.unlock();
    if (s.unbound) continue;  // next pass rebinds (and clears) immediately
    const bool tooLarge = s.reason == gl::CloseReason::FrameTooLarge;
    tooLargeStreak = tooLarge ? tooLargeStreak + 1 : 0;
    guard.lock();
    shared.status.frame_too_large_streak = tooLargeStreak;
    guard.unlock();
    if (s.registered) sessionRegisteredOnce = true;
    // Only a session that registered and stayed up resets the backoff.
    if (gm::SessionWasStable(s.registered, s.upMs, tooLarge)) rt->backoff.Reset();
    bool auth = s.rejected || s.reason == gl::CloseReason::HandshakeFailed ||
                (s.reason == gl::CloseReason::ControlRejected && (s.controlStatus == 401 || s.controlStatus == 403));
    if (auth && !s.rejected) (void)drive(rt->creds.BeginEnsure(true, false), e.generation, &cancelled);
    backoffWait(auth ? gm::ReconnectBackoff::Kind::Auth : gm::ReconnectBackoff::Kind::Network, lastClose, e.generation,
                gm::TooLargeBackoffFloorMs(tooLargeStreak));
  }
}

// LinkCore's buffer rules (src/core/README.md), checked at compile time.
constexpr size_t kWsTx = 16448, kEnv = 12352, kControlTx = 8200;
static_assert(kWsTx >= gl::kWsTxHeadroom + kEnv + gl::kOutboundFrameOverhead, "ws_tx too small");
static_assert(kControlTx >= 4 + ga::kRegisterMaxBytes && kControlTx >= 4 + gm::kResultSlotCap, "control_tx too small");
// A voice body chunk (8192 B of base64 + the note tail) fits one SendBody():
// LinkCore::MaxBodyChunk() with these scratches is > 11 KiB (tests/core).
static_assert(gv::kChunkBytes + 8 + 1024 <= kEnv && gv::kChunkBytes + 8 + 1024 <= 12288, "voice chunk");

bool allocBuffers() {
  struct Want { nc::ByteSpan *span; size_t size; } wants[] = {
      {&rt->buffers.ws_tx, kWsTx},       {&rt->buffers.ws_rx, kWsRx},     {&rt->buffers.transport_scratch, kTransportScratch},
      {&rt->buffers.reassembly, kReassembly},  {&rt->buffers.svc_scratch, 12288}, {&rt->buffers.env_scratch, kEnv},
      {&rt->buffers.control_tx, kControlTx},   {&rt->buffers.control_rx, kControlRx}};
  for (auto &w : wants) {
    auto *p = static_cast<uint8_t *>(giga_alloc(w.size));
    if (!p) return false;
    memset(p, 0, w.size);
    *w.span = nc::ByteSpan(p, w.size);
  }
  auto *inbound = static_cast<uint8_t *>(giga_alloc(gm::ControlRuntime::RingBytes(kInboundSlotCap, kInboundSlots)));
  auto *results = static_cast<uint8_t *>(giga_alloc(gm::ControlRuntime::RingBytes(gm::kResultSlotCap, kResultSlots)));
  auto *reg = static_cast<char *>(giga_alloc(ga::kRegisterMaxBytes + 1));
  auto *scratch = static_cast<char *>(giga_alloc(gm::kControlScratchCap));
  slot.buffer = static_cast<uint8_t *>(giga_alloc(gm::kGadgetIdentityMax));
  if (!inbound || !results || !reg || !scratch || !slot.buffer) return false;
  gm::ControlRuntime::Buffers b;
  b.register_json = reg;
  b.register_cap = ga::kRegisterMaxBytes + 1;
  b.scratch = scratch;
  b.scratch_cap = gm::kControlScratchCap;
  b.results = results;
  b.result_slot_cap = gm::kResultSlotCap;
  b.result_slots = kResultSlots;
  return rt->control.Init(b) && rt->inbound.Init(inbound, kInboundSlotCap, kInboundSlots);
}

void uiRefreshRequested() {
  guard.lock();
  shared.refreshWanted = true;
  guard.unlock();
  wake.set(kWakeKick);
}

}  // namespace

// ---- Public API ------------------------------------------------------------------------------

bool giga_network_begin() {
  if (running) return true;
  if (!ga::InstallJsonAllocator({nullptr, &jsonAlloc, &jsonFree})) return false;
  // The avatar client and the SDK WebP decoder share the SDRAM arena and
  // always leave its 1 MiB reserve free.
  giga_avatar_allocator_t avatarAlloc = {nullptr, &jsonAlloc, &jsonFree, &arenaFree, 1024u * 1024u};
  bool allocatorOk = giga_avatar_set_allocator(&avatarAlloc);
  auto *httpBuffer = static_cast<uint8_t *>(giga_alloc(ga::kMaxResponseBytes));
  auto *identityBuffer = static_cast<uint8_t *>(giga_alloc(av::kIdentityMaxBytes));
  auto *chunkBuffer = static_cast<uint8_t *>(giga_alloc(av::kChunkMaxBytes));
  void *mem = giga_alloc(sizeof(Runtime));
  if (!httpBuffer || !identityBuffer || !chunkBuffer || !mem) {
    giga_free(httpBuffer);
    giga_free(identityBuffer);
    giga_free(chunkBuffer);
    giga_free(mem);
    return false;
  }
  rt = new (mem) Runtime(httpBuffer, identityBuffer, chunkBuffer);
  avatarReady = allocatorOk && rt->avatar.valid();
  if (!rt->http.ready() || !rt->stream.ready() || !rt->ops.ready() || !allocBuffers()) {
    // Partially allocated SDRAM stays reserved; the runtime remains off.
    setPhase(GigaNetPhase::Off, "allocation_failed");
    return false;
  }
  // The 1 MiB capture ring holds a whole supported 20 s note through
  // temporary upload backpressure. It is allocated once in SDRAM, keeping
  // decoder headroom; failure disables voice, never steals the avatar reserve.
  {
    constexpr size_t voiceBytes=gv::kRingBytes+gv::Client::kMemory;
    bool budget=giga_memory_admit(voiceBytes,2u*1024u*1024u);
    auto *ring = budget?static_cast<uint8_t *>(giga_alloc(gv::kRingBytes)):nullptr;
    auto *vmem = ring?static_cast<uint8_t *>(giga_alloc(gv::Client::kMemory)):nullptr;
    if (ring && vmem && voiceRing.Init(ring, gv::kRingBytes)) {
      gv::Memory m;
      m.stage = vmem;
      m.chunk = reinterpret_cast<char *>(m.stage + gv::kWavHeader + gv::kStageBytes);
      m.ack = m.chunk + gv::kChunkBytes + 8;
      m.row = m.ack + gv::kAckMax + 1;
      rt->voice.Init(rt->voiceTransport, voiceRing, voiceCtl, m);
      voiceFront.Init(voiceRing, voiceCtl);
      voiceReady.store(true, std::memory_order_release);
    } else {
      giga_free(ring);
      giga_free(vmem);
    }
  }
  wifiScanJson=static_cast<char *>(giga_alloc(kWifiScanCap));
  if(wifiScanJson)memset(wifiScanJson,0,kWifiScanCap);
  worker = new (std::nothrow) rtos::Thread(osPriorityNormal, 20 * 1024, nullptr, "muse-net");
  if (!worker || worker->start(mbed::callback(workerMain)) != osOK) {
    setPhase(GigaNetPhase::Off, "thread_failed");
    return false;
  }
  guard.lock();
  running = true;
  shared.status.binding = shared.binding;
  shared.boundConfigGeneration = giga_config_generation();
  guard.unlock();
  publishAvatarStatus();
  // muse_avatar_refresh() (pairing/UI) asks the worker for a sync.
  if (avatarReady) giga_avatar_set_refresh(&uiRefreshRequested);
  setPhase(GigaNetPhase::Dormant, "starting");
  return true;
}

void giga_network_kick() { wake.set(kWakeKick); }
int giga_network_wifi_scan(bool start,char *json,size_t cap) {
  guard.lock();
  if(!running || !wifiScanJson) {guard.unlock();return -1;}
  if(start) {
    if(wifiScanRunning.load(std::memory_order_acquire) || wifiSetupBusy.load(std::memory_order_acquire)) {guard.unlock();return -1;}
    ++wifiScanTicket;wifiScanState=WifiScanState::Pending;wifiScanLen=0;
    SecureZero(wifiScanJson,kWifiScanCap);shared.status.wifi_scan_pending=true;
    guard.unlock();wake.set(kWakeKick);return 0;
  }
  int result=1;
  if(wifiScanState==WifiScanState::Ready) {
    if(!json || wifiScanLen>=cap)result=-1;
    else {memcpy(json,wifiScanJson,wifiScanLen+1);result=static_cast<int>(wifiScanLen);}
    wifiScanState=WifiScanState::Idle;SecureZero(wifiScanJson,kWifiScanCap);wifiScanLen=0;
  } else if(wifiScanState==WifiScanState::Failed || wifiScanState==WifiScanState::Idle)result=-1;
  guard.unlock();return result;
}
int giga_network_wifi_join(bool start,const char *ssid,size_t sn,const char *password,size_t pn) {
  if(start && !giga::wifi::valid(ssid,sn,password,pn))return -1;
  guard.lock();
  if(!running) {guard.unlock();return -1;}
  if(start) {
    if(wifiScanRunning.load(std::memory_order_acquire) || wifiJoinState==WifiJoinState::Pending ||
       wifiJoinState==WifiJoinState::Running || wifiJoinState==WifiJoinState::Ready) {guard.unlock();return -1;}
    ++wifiJoinTicket;wifiJoinState=WifiJoinState::Pending;wifiJoinSecurity=pn?2:0;
    wifiJoinConfigGeneration=giga_config_generation();wifiCommitBarrier.completed();
    SecureZero(wifiJoinSsid,sizeof(wifiJoinSsid));SecureZero(wifiJoinPassword,sizeof(wifiJoinPassword));
    memcpy(wifiJoinSsid,ssid,sn);if(pn)memcpy(wifiJoinPassword,password,pn);
    wifiSetupBusy.store(true,std::memory_order_release);shared.reconnectWanted=shared.requestsReady;
    guard.unlock();wake.set(kWakeKick);return 0;
  }
  int result=wifiJoinState==WifiJoinState::Ready?0:
             wifiJoinState==WifiJoinState::Pending || wifiJoinState==WifiJoinState::Running?1:-1;
  guard.unlock();return result;
}
void giga_network_wifi_commit_finished() {
  guard.lock();wifiCommitBarrier.completed();
  if(wifiJoinState==WifiJoinState::Ready)wifiJoinState=WifiJoinState::Idle;
  wifiSetupBusy.store(false,std::memory_order_release);guard.unlock();wake.set(kWakeKick);
}
void giga_network_wifi_cancel() {
  guard.lock();++wifiScanTicket;++wifiJoinTicket;wifiCommitBarrier.completed();
  wifiScanState=WifiScanState::Idle;wifiJoinState=WifiJoinState::Idle;wifiScanLen=0;
  if(wifiScanJson)SecureZero(wifiScanJson,kWifiScanCap);
  SecureZero(wifiJoinSsid,sizeof(wifiJoinSsid));SecureZero(wifiJoinPassword,sizeof(wifiJoinPassword));
  shared.status.wifi_scan_pending=false;wifiSetupBusy.store(false,std::memory_order_release);
  guard.unlock();wake.set(kWakeKick);
}

bool giga_network_request_reconnect() {
  guard.lock();
  bool ok=running && shared.requestsReady;
  if(ok)shared.reconnectWanted=true;
  guard.unlock();
  if(ok)wake.set(kWakeKick);
  return ok;
}

bool giga_network_trust_check(uint32_t timeoutMs, GigaNetworkStatus *out) {
  if (!running || !worker || rtos::ThisThread::get_id() == worker->get_id()) return false;
  (void)trustDone.try_acquire();  // a stale answer from an earlier timed-out check
  trustCheckWanted = true;
  wake.set(kWakeKick);
  bool answered = trustDone.try_acquire_for(std::chrono::milliseconds(timeoutMs > 60000 ? 60000 : timeoutMs));
  GigaNetworkStatus st;
  giga_network_status(st);
  if (out) *out = st;
  return answered && st.ca_ready;
}

void giga_network_status(GigaNetworkStatus &out) {
  guard.lock();
  out = shared.status;
  out.link_ws_rx_cap = static_cast<uint32_t>(kWsRx);
  out.link_reassembly_cap = static_cast<uint32_t>(kReassembly);
  guard.unlock();
  out.sdram_arena = static_cast<uint32_t>(giga_memory_capacity());
  gm::HeapSnapshot h = giga_heap_snapshot();
  out.heap_reserved = h.reserved;
  out.heap_used = h.current;
  out.heap_peak = h.peak;
  out.heap_free = gm::HeapFreeEstimate(h);
  out.heap_alloc_failures = h.failures;
  GigaTlsMetrics t;
  giga_tls_metrics(t);
  out.ca_ready = t.trust_ready;
  out.ca_parsed = t.ca_parsed;
  out.ca_failed = t.ca_failed;
  out.ca_parse_rc = t.ca_parse_rc;
  out.ca_heap_bytes = t.ca_heap_bytes;
  out.ca_der_bytes = t.ca_der_bytes;
  out.heap_free_before_ca = t.heap_free_before_ca;
  out.heap_free_after_ca = t.heap_free_after_ca;
  out.heap_free_tls_last = t.heap_free_tls_last;
  out.heap_free_tls_min = t.heap_free_tls_min;
  out.heap_peak_tls = t.heap_peak_tls;
  out.tls_budget_refusals = t.budget_refusals;
  out.tls_connects = t.tls_connects;
  out.tls_failures = t.tls_failures;
  out.tls_last_error = t.last_error;
  if (worker) {
    out.worker_stack_size = worker->stack_size();
    out.worker_stack_max = worker->max_stack();  // RTX watermark (MBED_ALL_STATS_ENABLED)
  }
}

const char *giga_network_phase_name() {
  guard.lock();
  const char *n = shared.status.phase_name;
  guard.unlock();
  return n;
}

void giga_network_main_poll() {
  guard.lock();
  int pose = shared.pendingPose;
  shared.pendingPose = -1;
  guard.unlock();
  switch (pose) {
    case static_cast<int>(gm::Pose::Idle): giga_display_mode(MUSE_MODE_IDLE); break;
    case static_cast<int>(gm::Pose::Thinking): giga_display_mode(MUSE_MODE_THINKING); break;
    case static_cast<int>(gm::Pose::Listening): giga_display_mode(MUSE_MODE_LISTENING); break;
    case static_cast<int>(gm::Pose::Speaking): giga_display_mode(MUSE_MODE_SPEAKING, 0.5f); break;
    case static_cast<int>(gm::Pose::Happy): giga_display_mode(MUSE_MODE_IDLE); giga_display_happy(); break;
    default: break;
  }
}

uint32_t giga_network_binding() {
  guard.lock();
  uint32_t b = shared.requestsReady ? shared.binding : 0;
  guard.unlock();
  return b;
}

gm::BridgeError giga_gadget_get(uint32_t binding, const gm::GadgetRequest &request, uint8_t *out, size_t cap,
                                int32_t *status, size_t *len) {
  if (status) *status = 0;
  if (len) *len = 0;
  gm::BridgeError e = gm::ValidateGadgetRequest(request);
  if (e != gm::BridgeError::None) return e;
  if (!out || cap < request.max_body || request.max_body > gm::kGadgetIdentityMax) return gm::BridgeError::InvalidRequest;
  guard.lock();
  if (!running || !worker) {
    guard.unlock();
    return gm::BridgeError::Unavailable;
  }
  if (rtos::ThisThread::get_id() == worker->get_id()) {
    guard.unlock();
    return gm::BridgeError::Busy;  // would wait on itself
  }
  if (slot.state != BridgeSlot::State::Free) {
    guard.unlock();
    return gm::BridgeError::Busy;
  }
  if (binding == 0 || binding != shared.binding) {
    guard.unlock();
    return gm::BridgeError::BindingChanged;
  }
  if (!shared.requestsReady) {
    guard.unlock();
    return gm::BridgeError::NotReady;
  }
  snprintf(slot.path, sizeof slot.path, "%s", request.path);
  slot.hasRange = request.range != nullptr;
  snprintf(slot.range, sizeof slot.range, "%s", request.range ? request.range : "");
  slot.maxBody = request.max_body;
  slot.timeoutMs = request.timeout_ms;
  slot.binding = binding;
  slot.stream = 0;
  slot.result = gm::BridgeError::None;
  uint32_t ticket = ++slot.ticket;
  slot.state = BridgeSlot::State::Submitted;
  (void)bridgeDone.try_acquire();  // drop a stale token from an abandoned request
  guard.unlock();
  wake.set(kWakeBridge);

  uint64_t deadline = nowMs() + request.timeout_ms + 3000;
  for (;;) {
    uint64_t now = nowMs();
    if (now < deadline) {
      uint64_t wait = deadline - now;
      (void)bridgeDone.try_acquire_for(std::chrono::milliseconds(wait > 1000 ? 1000 : wait));
    }
    guard.lock();
    if (slot.ticket == ticket && slot.state == BridgeSlot::State::Done) {
      e = slot.result;
      if (e == gm::BridgeError::None) {
        memcpy(out, slot.buffer, slot.len);
        if (len) *len = slot.len;
      }
      if (status) *status = slot.status;
      SecureZero(slot.buffer, gm::kGadgetIdentityMax);
      slot.state = BridgeSlot::State::Free;
      guard.unlock();
      return e;
    }
    if (nowMs() >= deadline) {
      if (slot.state == BridgeSlot::State::Submitted) slot.state = BridgeSlot::State::Free;
      else if (slot.state == BridgeSlot::State::InFlight) slot.state = BridgeSlot::State::Abandoned;
      guard.unlock();
      wake.set(kWakeBridge);
      return gm::BridgeError::Timeout;
    }
    guard.unlock();
  }
}

// ---- Voice: main-thread API (src/voice/giga_voice.h) -----------------------------------------

bool giga_voice_press() {
  if (!running || wifiJoinRunning.load(std::memory_order_acquire) || wifiSetupBusy.load(std::memory_order_acquire) || wifiScanRunning.load(std::memory_order_acquire) || !voiceFront.Press()) return false;
  wake.set(kWakeBridge);
  return true;
}

bool giga_voice_audio(const int16_t *pcm, size_t frames) { return voiceFront.Audio(pcm, frames); }

bool giga_voice_accepting_audio() { return voiceFront.AcceptingAudio(); }

gv::Phase giga_voice_phase() { return voiceFront.phase(); }

void giga_voice_release() {
  voiceFront.Release();
  wake.set(kWakeBridge);
}

void giga_voice_cancel() {
  voiceFront.Cancel();
  wake.set(kWakeBridge);
}

uint32_t giga_voice_view(gv::View &out, uint32_t since) {
  guard.lock();
  const uint32_t seq = voiceView.seq;
  if (since == 0 || seq != since) {
    out = voiceView;
    out.dropped_audio_bytes += voiceFront.dropped_bytes();
  }
  guard.unlock();
  return seq;
}

void giga_voice_diagnostics(gv::Diagnostics &out) {
  guard.lock();
  out = voiceDiag;
  guard.unlock();
}
