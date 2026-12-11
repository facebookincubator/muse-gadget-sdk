/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Mbed/Arduino adapters for the portable account, Link and runtime code:
// clock, verified TLS (Mbed TLS TLSSocket with SNI, hostname verification
// and the public Mozilla roots), the account HTTPS client, the /v1/noise
// WebSocket byte stream and the GigaConfig credential operations.
//
// Threading: every object here except GigaClock and GigaConfigOps belongs to
// the single network worker (GigaNetwork). TLSSocket is used directly, never
// WiFiSSLClient: its background reader thread would run mbedtls_ssl_read
// concurrently with the worker's writes on the same SSL context.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "GigaMuse.h"
#include "account/giga_credentials.h"
#include "account/giga_vm_api.h"
#include "core/giga_link.h"

class TLSSocket;

class GigaClock final : public giga::link::Clock, public giga::account::AccountClock {
 public:
  uint64_t NowMs() override;
  uint64_t MonotonicMs() override;
  int64_t WallUnixS() override;
};

// One verified TLS connection to host:443 (worker thread only).
class GigaTlsConnection {
 public:
  GigaTlsConnection() = default;
  ~GigaTlsConnection() { Close(); }
  GigaTlsConnection(const GigaTlsConnection&) = delete;
  GigaTlsConnection& operator=(const GigaTlsConnection&) = delete;

  // DNS, TCP and the TLS handshake with SNI, hostname verification and the
  // public root bundle, bounded by timeoutMs. False: nothing left open.
  bool Connect(const char* host, uint32_t timeoutMs);
  void Close();
  bool open() const { return sock_ != nullptr; }
  bool SendAll(const uint8_t* data, size_t len, uint64_t deadlineMs);
  // Blocking read until deadline: >0 bytes, 0 orderly close, <0 error/timeout.
  int Read(uint8_t* out, size_t cap, uint64_t deadlineMs);
  void SetNonBlocking();
  TLSSocket* socket() { return sock_; }
  int last_error() const { return lastError_; }

 private:
  TLSSocket* sock_{nullptr};
  int lastError_{0};
};

// Parses the public root bundle once (Mbed TLS heap), shared by every
// connection, only when the internal heap has room for it and for a TLS
// connection afterwards. False when no root parsed or the budget refused
// it: TLS then fails closed (certificate and hostname checks unchanged).
bool giga_tls_trust_ready();

// The internal heap now (mbed_stats_heap_get; MBED_ALL_STATS_ENABLED=1).
giga::muse::HeapSnapshot giga_heap_snapshot();

// Numbers only, for status/console (no hosts, no certificate contents).
struct GigaTlsMetrics {
  bool trust_ready{false};
  uint32_t ca_parsed{0};          // roots in the chain
  uint32_t ca_failed{0};          // roots this Mbed TLS build could not parse
  int32_t ca_parse_rc{0};         // mbedtls_x509_crt_parse result (0, >0 failed count, <0 error)
  uint32_t ca_parse_attempts{0};
  uint32_t ca_heap_bytes{0};      // internal heap the parsed chain holds (current_size delta)
  uint32_t ca_der_bytes{0};       // DER the chain points at, in the SDRAM arena
  uint32_t heap_free_before_ca{0};
  uint32_t heap_free_after_ca{0};
  uint32_t heap_free_tls_last{0};  // estimate right after the last TLS handshake
  uint32_t heap_free_tls_min{0};   // lowest of those (0: no connection yet)
  uint32_t heap_peak_tls{0};       // heap max_size seen after a handshake
  uint32_t budget_refusals{0};     // connections/parses refused by the heap gate
  uint32_t tls_connects{0};
  uint32_t tls_failures{0};
  int32_t last_error{0};           // last nsapi error (0: none)
};
void giga_tls_metrics(GigaTlsMetrics &out);

class GigaHttpClient final : public giga::account::HttpJsonClient {
 public:
  GigaHttpClient();
  ~GigaHttpClient() override;
  bool ready() const { return head_ != nullptr; }
  void Perform(const giga::account::HttpRequest& request, uint8_t* body, size_t cap,
               giga::account::HttpResponse& response) override;

 private:
  static constexpr size_t kHeadCap = 6144;  // request line + Authorization (<= 2 KiB token)
  char* head_{nullptr};                     // SDRAM, wiped after every request
  GigaTlsConnection tls_;
};

struct GigaStreamMetrics {
  uint32_t tx_bytes=0,tx_would_block=0,tx_errors=0,tx_pending=0;
  uint64_t tx_progress_ms=0;
};
class GigaTlsStream final : public giga::link::ByteStream {
 public:
  GigaTlsStream();
  ~GigaTlsStream() override;
  bool ready() const { return request_ != nullptr; }
  // TLS to an allowlisted noise host, GET /v1/noise?vm_id=... with that VM's
  // own bearer (noise_upgrade_build_request), then the strict 101 check.
  // httpStatus receives the response status (0: none).
  giga::muse::UpgradeVerdict OpenNoise(const char* host, const char* vmId, const char* token,
                                       int* httpStatus);
  void Close();
  giga::link::IoStatus Write(musegadgets::noise::core::ConstByteSpan data, size_t& written) override;
  giga::link::IoStatus Read(musegadgets::noise::core::ByteSpan out, size_t& read) override;
  const GigaStreamMetrics& stream_metrics() const {return streamMetrics_;} // owning worker only

 private:
  static constexpr size_t kRequestCap = 4096;
  char* request_{nullptr};  // SDRAM, wiped after the upgrade request
  GigaTlsConnection tls_;
  GigaStreamMetrics streamMetrics_;
};

// giga::muse::ConfigOps over the parent's GigaConfig (thread-safe there).
class GigaConfigOps final : public giga::muse::ConfigOps {
 public:
  GigaConfigOps();
  ~GigaConfigOps() override;
  bool ready() const { return view_ != nullptr; }
  void Snapshot(giga::muse::ConfigTokens& out) override;
  bool CommitTokens(const char* access, const char* refresh, uint64_t expiresAt, uint32_t generation,
                    const char* expectedRefresh) override;
  bool ErasePair(const char* expectedRefresh) override;
  // Durable token rotations so far (the avatar client's credential generation).
  uint32_t commits() const { return commits_; }

 private:
  struct GigaConfig* view_{nullptr};
  volatile uint32_t commits_{0};  // SDRAM scratch, wiped after each snapshot
};
