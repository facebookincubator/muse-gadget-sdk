/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// The GIGA network runtime: one serialized Mbed worker thread that owns
// Wi-Fi, the account API, the verified TLS /v1/noise upgrade and the Link
// session (LinkCore + ControlRuntime), and a bounded synchronous Gadget
// request bridge for the avatar client.
//
// Dormant until GigaConfig holds a real committed pairing (setupFlags bit 0)
// and Wi-Fi settings: no Wi-Fi join, account or device request happens
// while unpaired. Credentials and SSIDs are never logged or sent in health.
// Any pair/unpair/revocation (a GigaConfig generation change) clears the
// personal avatar surface at once, ends the session, fails outstanding
// bridge requests and starts a new binding.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "GigaMuse.h"

enum class GigaNetPhase : uint8_t {
  Off,          // giga_network_begin() not called / failed
  Dormant,      // not paired, no Wi-Fi settings, storage unknown
  WifiJoin,
  Credentials,  // device token ensure + fetch_vms
  Connecting,   // TLS + /v1/noise upgrade
  Handshake,    // Noise XX
  Online,       // established; see registered
  Backoff,
};

struct GigaNetworkStatus {
  GigaNetPhase phase{GigaNetPhase::Off};
  const char *phase_name{"off"};
  const char *reason{"none"};        // why dormant/backing off (static text, no secrets)
  bool wifi{false};
  uint32_t wifi_join_attempts{0},wifi_join_ms{0};
  int32_t wifi_join_result{0};
  uint32_t wifi_scan_completions{0};
  bool wifi_scan_pending{false};
  bool link{false};                  // Noise session established
  bool registered{false};            // the VM answered link.register (requests allowed)
  bool heartbeat_registered{false};  // ... with status "registered"
  bool rssi_known{false};
  int32_t rssi_dbm{0};
  uint32_t binding{0};               // current binding serial (0: none yet)
  uint32_t sessions{0};
  uint32_t reconnects{0};
  uint32_t heartbeats{0};
  uint32_t results_dropped{0};
  uint32_t control_dropped{0};
  uint32_t backoff_ms{0};
  const char *last_close{"none"};
  // Avatar sync readback (no URLs, revisions or pixels).
  bool avatar_ready{false};          // client + allocator initialised
  const char *avatar_result{"none"};  // last finished sync (SyncResultName)
  const char *avatar_phase{"idle"};
  uint32_t avatar_completions{0};
  uint32_t avatar_failures{0};
  uint32_t avatar_publishes{0};
  int avatar_http{0};
  size_t avatar_bytes{0};
  size_t avatar_identity_bytes{0},avatar_file_bytes{0},avatar_encoded_bytes{0},avatar_reported_total{0};
  uint8_t avatar_failed_phase{0};
  size_t avatar_failed_offset{0},avatar_failed_length{0};
  uint32_t avatar_whole_fallbacks{0};
  uint8_t avatar_accept_ranges{0};
  char avatar_http_error_code[49]{};
  int avatar_width{0};
  int avatar_height{0};
  bool avatar_alpha{false};
  bool avatar_published{false};
  const char *avatar_decode_error{"none"};
  // Control queue: busy errors sent for invokes the full queue turned away,
  // and sessions ended because a message could not be queued or was skipped.
  uint32_t control_busy_replies{0};
  uint32_t control_overflow_closes{0};
  // Internal heap (Mbed TLS lives here), sampled on each status call. Free is
  // a conservative estimate; fragmentation is not visible.
  uint32_t heap_reserved{0};
  uint32_t heap_used{0};
  uint32_t heap_peak{0};
  uint32_t heap_free{0};
  uint32_t heap_alloc_failures{0};
  // Trust roots and TLS (numbers only).
  bool ca_ready{false};
  uint32_t ca_parsed{0};
  uint32_t ca_failed{0};
  int32_t ca_parse_rc{0};
  uint32_t ca_heap_bytes{0};
  uint32_t ca_der_bytes{0};          // SDRAM holding the roots' DER (parsed without copies)
  uint32_t heap_free_before_ca{0};
  uint32_t heap_free_after_ca{0};
  uint32_t heap_free_tls_last{0};
  uint32_t heap_free_tls_min{0};
  uint32_t heap_peak_tls{0};
  uint32_t tls_budget_refusals{0};
  uint32_t tls_connects{0};
  uint32_t tls_failures{0};
  int32_t tls_last_error{0};
  // Inbound size profile and the last FrameTooLarge (numbers only).
  uint32_t link_ws_rx_cap{0};        // largest WebSocket message accepted (bytes)
  uint32_t link_reassembly_cap{0};   // largest split service message accepted (bytes)
  uint32_t link_max_ws_rx{0};        // largest WebSocket message seen (last session)
  uint32_t link_max_service_rx{0};   // largest complete service message seen (last session)
  uint32_t link_tx_bytes{0},link_tx_would_block{0},link_tx_errors{0},link_tx_pending{0},link_tx_stall_ms{0};
  uint32_t frame_too_large{0};       // sessions ended FrameTooLarge (since boot)
  uint32_t frame_too_large_streak{0};
  uint8_t too_large_where{0};        // giga::link::TooLargeWhere of the last one
  uint32_t too_large_bytes{0};       // the size it needed
  uint32_t sdram_arena{0};           // SDK SDRAM arena bytes
  // The network worker's stack (bytes).
  uint32_t worker_stack_size{0};
  uint32_t worker_stack_max{0};
};

// Allocates the runtime in SDRAM and starts the worker (after
// giga_display_begin/giga_memory_begin, giga_config_begin and
// giga_pairing_begin). Installs the cJSON allocator (giga_alloc).
bool giga_network_begin();
// Re-check the configuration now (after a config/pairing commit).
void giga_network_kick();
// Main-thread setup callback: queues/polls one worker-owned Wi-Fi scan. No
// network operation, blocking wait or credential access occurs in this API.
// start=true queues it; false returns MGLS_AGAIN (1), JSON byte count, or -1.
int giga_network_wifi_scan(bool start,char *json,size_t cap);
int giga_network_wifi_join(bool start,const char *ssid,size_t ssidBytes,const char *password,size_t passwordBytes);
void giga_network_wifi_cancel();
// Main-thread receipt after the durable commit attempt, on success OR failure.
void giga_network_wifi_commit_finished();
// Close only the local Link transport and reconnect with the saved pairing.
// Queued to its owning worker; never unpairs or rewrites credentials.
bool giga_network_request_reconnect();
void giga_network_status(GigaNetworkStatus &out);
const char *giga_network_phase_name();
// Main (display) thread: applies a queued avatar.pose to the display.
void giga_network_main_poll();
// Copies worker-owned voice metadata only; never reads PCM/text or stream state.
namespace giga::voice { struct Diagnostics; }
void giga_voice_diagnostics(giga::voice::Diagnostics &out);
// Diagnostic: has the network worker parse the public root bundle now (RAM
// only, under the heap budget gate; no network, no connection) and waits up
// to timeoutMs. True when the trust chain is ready. `out` (optional) gets the
// status afterwards (ca_* and heap fields). False also when the runtime is
// not running or the worker did not answer in time.
bool giga_network_trust_check(uint32_t timeoutMs, GigaNetworkStatus *out);

// ---- Avatar sync ----------------------------------------------------------------------------
//
// The avatar client (src/avatar) runs inside the worker on the same LinkCore
// (link.Poll(); avatar.Poll()). It syncs once per registered session and
// every 15 minutes, on avatar.refresh and on muse_avatar_refresh(); a newly
// synced image goes to the GigaAvatar facade as AuthenticatedSync without a
// copy. Owner (pair/unpair/revocation/VM) changes drop it at once. RAM only:
// nothing is cached in flash; it refetches after a reset.

// The binding serial while a registered session can serve Gadget requests,
// else 0.
uint32_t giga_network_binding();

// Synchronous, bounded GET on the Gadget service through LinkCore, from any
// thread except the network worker: kGadgetIdentityPath (<= 8 KiB) or an
// avatar file under kGadgetAvatarPrefix with Range "bytes=a-b" (<= 4 KiB).
// One request at a time (Busy otherwise). `out` (cap >= max_body) receives
// the body only on BridgeError::None; status is the HTTP status (200/206...),
// which the caller validates. Nothing is replayed across reconnects.
giga::muse::BridgeError giga_gadget_get(uint32_t binding, const giga::muse::GadgetRequest &request,
                                        uint8_t *out, size_t cap, int32_t *status, size_t *len);
