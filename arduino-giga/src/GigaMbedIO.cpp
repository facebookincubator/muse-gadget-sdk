/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaMbedIO.h"

#include <mbed.h>
#include <WiFi.h>
#include <netsocket/TLSSocket.h>
#include <mbedtls/x509_crt.h>
#include <platform/mbed_stats.h>
#include <new>
#include <string.h>
#include <time.h>

#include <noise_upgrade.h>

#include "GigaConfig.h"
#include "GigaMemory.h"
#include "GigaTrustRoots.h"
#include "account/giga_account_json.h"

using giga::account::SecureZero;
namespace gm = giga::muse;
namespace gl = giga::link;

static uint64_t clockMs() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(rtos::Kernel::Clock::now().time_since_epoch()).count());
}

uint64_t GigaClock::NowMs() { return clockMs(); }
uint64_t GigaClock::MonotonicMs() { return clockMs(); }
int64_t GigaClock::WallUnixS() { return static_cast<int64_t>(time(nullptr)); }

// ---- Trust roots ------------------------------------------------------------------

static mbedtls_x509_crt *trustChain = nullptr;
static constexpr size_t kMaxRoots = 256;
static GigaTlsMetrics metrics;  // written by the network worker only

gm::HeapSnapshot giga_heap_snapshot() {
  mbed_stats_heap_t h = {};
  mbed_stats_heap_get(&h);
  gm::HeapSnapshot out;
  out.reserved = h.reserved_size;
  out.current = h.current_size;
  out.peak = h.max_size;
  out.overhead = h.overhead_size;
  out.allocations = h.alloc_cnt;
  out.failures = h.alloc_fail_cnt;
  return out;
}

void giga_tls_metrics(GigaTlsMetrics &out) { out = metrics; }

bool giga_tls_trust_ready() {
  if (trustChain) return true;
  gm::HeapSnapshot before = giga_heap_snapshot();
  uint32_t freeBefore = gm::HeapFreeEstimate(before);
  metrics.heap_free_before_ca = freeBefore;
  if (!gm::CaParseAdmit(freeBefore, metrics.ca_heap_bytes)) {
    ++metrics.budget_refusals;
    return false;
  }
  ++metrics.ca_parse_attempts;
  // Decode the PEM bundle (flash) to DER in the SDRAM arena once, then parse
  // each root with mbedtls_x509_crt_parse_der_nocopy: the parsed chain points
  // at that DER instead of copying it to the internal heap (Mbed TLS here has
  // no platform allocator hook: MBEDTLS_PLATFORM_MEMORY is off). Same parser,
  // same roots, same verification.
  size_t derLen = 0;
  int certs = gm::PemBundleToDer(kGigaTrustRoots, sizeof(kGigaTrustRoots) - 1, nullptr, 0, &derLen, nullptr,
                                 nullptr, kMaxRoots);
  if (certs <= 0 || !derLen) {
    metrics.ca_parse_rc = -1;
    return false;
  }
  auto *der = static_cast<uint8_t *>(giga_alloc(derLen));
  auto *offsets = static_cast<uint32_t *>(giga_alloc(2 * kMaxRoots * sizeof(uint32_t)));
  if (!der || !offsets) {
    giga_free(der);
    giga_free(offsets);
    metrics.ca_parse_rc = -2;
    return false;
  }
  uint32_t *lengths = offsets + kMaxRoots;
  certs = gm::PemBundleToDer(kGigaTrustRoots, sizeof(kGigaTrustRoots) - 1, der, derLen, &derLen, offsets, lengths,
                             kMaxRoots);
  auto *chain = certs > 0 ? new (std::nothrow) mbedtls_x509_crt : nullptr;
  if (!chain) {
    giga_free(der);
    giga_free(offsets);
    metrics.ca_parse_rc = -3;
    return false;
  }
  mbedtls_x509_crt_init(chain);
  // As mbedtls_x509_crt_parse(): a root this build cannot parse (an
  // unsupported curve or algorithm) is skipped and counted.
  int rc = 0;
  for (int i = 0; i < certs; ++i) {
    if (mbedtls_x509_crt_parse_der_nocopy(chain, der + offsets[i], lengths[i]) != 0) ++rc;
  }
  giga_free(offsets);
  metrics.ca_der_bytes = static_cast<uint32_t>(derLen);
  metrics.ca_parse_rc = rc;
  uint32_t parsed = 0;
  for (const mbedtls_x509_crt *c = chain; c && c->version != 0; c = c->next) ++parsed;
  gm::HeapSnapshot after = giga_heap_snapshot();
  metrics.ca_parsed = parsed;
  metrics.ca_failed = rc > 0 ? static_cast<uint32_t>(rc) : 0;
  metrics.ca_heap_bytes = after.current > before.current ? after.current - before.current : 0;
  metrics.heap_free_after_ca = gm::HeapFreeEstimate(after);
  // An unsupported root may be skipped, but an allocation failure must
  // never silently leave a reduced trust set. Mbed heap stats cover the
  // parser's allocations as well as the temporary certificate structures.
  const bool allocationFailed = after.failures > before.failures;
  if (allocationFailed) metrics.ca_parse_rc = MBEDTLS_ERR_X509_ALLOC_FAILED;
  // Keep the chain only if a TLS connection still fits beside it.
  if (rc < 0 || allocationFailed || parsed == 0 || !gm::TlsHeapAdmit(metrics.heap_free_after_ca)) {
    if (rc >= 0 && parsed) ++metrics.budget_refusals;
    mbedtls_x509_crt_free(chain);
    delete chain;
    giga_free(der);
    metrics.ca_der_bytes = 0;
    metrics.ca_parsed = 0;
    metrics.trust_ready = false;
    return false;
  }
  trustChain = chain;  // keeps `der` (SDRAM) for the life of the program
  metrics.trust_ready = true;
  return true;
}

// ---- TLS connection -----------------------------------------------------------------

bool GigaTlsConnection::Connect(const char *host, uint32_t timeoutMs) {
  Close();
  lastError_ = 0;
  NetworkInterface *net = WiFi.getNetwork();
  if (!host || !*host || !net || !giga_tls_trust_ready()) {
    lastError_ = NSAPI_ERROR_NO_CONNECTION;
    metrics.last_error = lastError_;
    ++metrics.tls_failures;
    return false;
  }
  if (!gm::TlsHeapAdmit(gm::HeapFreeEstimate(giga_heap_snapshot()))) {
    // Not enough internal heap for the record buffers and handshake.
    lastError_ = NSAPI_ERROR_NO_MEMORY;
    metrics.last_error = lastError_;
    ++metrics.budget_refusals;
    ++metrics.tls_failures;
    return false;
  }
  SocketAddress address;
  nsapi_error_t e = net->gethostbyname(host, &address);
  if (e != NSAPI_ERROR_OK) {
    lastError_ = e;
    metrics.last_error = e;
    ++metrics.tls_failures;
    return false;
  }
  address.set_port(443);
  sock_ = new (std::nothrow) TLSSocket();
  if (!sock_) {
    lastError_ = NSAPI_ERROR_NO_MEMORY;
    return false;
  }
  e = sock_->open(net);
  if (e == NSAPI_ERROR_OK) {
    sock_->set_hostname(host);       // SNI + certificate name check
    sock_->set_ca_chain(trustChain); // shared, not owned by the socket
    sock_->set_timeout(static_cast<int>(timeoutMs));
    e = sock_->connect(address);
  }
  if (e != NSAPI_ERROR_OK && e != NSAPI_ERROR_IS_CONNECTED) {
    lastError_ = e;
    metrics.last_error = e;
    ++metrics.tls_failures;
    Close();
    return false;
  }
  // The handshake is done and its record buffers are live: the heap now is
  // what an active TLS session leaves.
  gm::HeapSnapshot h = giga_heap_snapshot();
  uint32_t freeNow = gm::HeapFreeEstimate(h);
  metrics.heap_free_tls_last = freeNow;
  if (metrics.heap_free_tls_min == 0 || freeNow < metrics.heap_free_tls_min) metrics.heap_free_tls_min = freeNow;
  if (h.peak > metrics.heap_peak_tls) metrics.heap_peak_tls = h.peak;
  ++metrics.tls_connects;
  metrics.last_error = 0;
  return true;
}

void GigaTlsConnection::Close() {
  if (!sock_) return;
  sock_->set_timeout(1000);
  sock_->close();
  delete sock_;
  sock_ = nullptr;
}

bool GigaTlsConnection::SendAll(const uint8_t *data, size_t len, uint64_t deadline) {
  while (sock_ && len) {
    uint64_t now = clockMs();
    if (now >= deadline) return false;
    sock_->set_timeout(static_cast<int>(deadline - now));
    nsapi_size_or_error_t n = sock_->send(data, len);
    if (n > 0 && static_cast<size_t>(n) <= len) {
      data += n;
      len -= static_cast<size_t>(n);
    } else if (n != NSAPI_ERROR_WOULD_BLOCK) {
      lastError_ = n;
      return false;
    }
  }
  return sock_ && len == 0;
}

int GigaTlsConnection::Read(uint8_t *out, size_t cap, uint64_t deadline) {
  if (!sock_ || !out || !cap) return -1;
  for (;;) {
    uint64_t now = clockMs();
    if (now >= deadline) return -1;
    uint64_t wait = deadline - now;
    sock_->set_timeout(static_cast<int>(wait > 1000 ? 1000 : wait));
    nsapi_size_or_error_t n = sock_->recv(out, cap);
    if (n > 0) return n > static_cast<nsapi_size_or_error_t>(cap) ? -1 : n;
    if (n == 0) return 0;
    if (n != NSAPI_ERROR_WOULD_BLOCK) {
      lastError_ = n;
      return -1;
    }
  }
}

void GigaTlsConnection::SetNonBlocking() {
  if (sock_) sock_->set_blocking(false);
}

namespace {
class TlsReader final : public gm::HttpReader {
 public:
  TlsReader(GigaTlsConnection &tls, uint64_t deadline) : tls_(tls), deadline_(deadline) {}
  int Read(uint8_t *out, size_t cap) override { return tls_.Read(out, cap, deadline_); }

 private:
  GigaTlsConnection &tls_;
  uint64_t deadline_;
};
}  // namespace

// ---- Account HTTPS -----------------------------------------------------------------------

GigaHttpClient::GigaHttpClient() { head_ = static_cast<char *>(giga_alloc(kHeadCap)); }
GigaHttpClient::~GigaHttpClient() {
  if (head_) {
    SecureZero(head_, kHeadCap);
    giga_free(head_);
  }
}

void GigaHttpClient::Perform(const giga::account::HttpRequest &r, uint8_t *body, size_t cap,
                             giga::account::HttpResponse &response) {
  response = giga::account::HttpResponse{};
  char host[128];
  const char *path = nullptr;
  if (!head_ || !body || !cap || !gm::SplitApiUrl(r.url, host, sizeof host, &path)) return;
  int n = gm::BuildHttpRequestHead(r, host, path, head_, kHeadCap);
  if (n <= 0) return;
  bool ok = tls_.Connect(host, 15000);
  uint64_t deadline = clockMs() + 20000;
  ok = ok && tls_.SendAll(reinterpret_cast<const uint8_t *>(head_), static_cast<size_t>(n), deadline);
  SecureZero(head_, kHeadCap);
  if (ok && r.body_len) ok = tls_.SendAll(r.body, r.body_len, deadline);
  gm::HttpHead h;
  TlsReader reader(tls_, deadline);
  // A transport failure, a malformed head or an interim 1xx (never asked
  // for) is status 0: the caller's retry policy applies.
  if (!ok || gm::ReadHttpHead(reader, h) != gm::HeadStatus::Ok || h.status < 200) {
    tls_.Close();
    return;
  }
  response.status = h.status;
  memcpy(response.date, h.date, sizeof response.date);
  response.date[sizeof response.date - 1] = 0;
  if (h.status >= 300 && h.status < 400) {
    // Never followed: Authorization must not reach another origin. The
    // body (and Location) are not read.
    tls_.Close();
    return;
  }
  if (h.status != 204 && h.status != 304) {
    size_t len = 0;
    gm::BodyStatus b = gm::ReadHttpBody(reader, h, body, cap, &len);
    if (b == gm::BodyStatus::Ok || b == gm::BodyStatus::Truncated) {
      response.body_len = len;
      response.truncated = b == gm::BodyStatus::Truncated;
    } else {
      SecureZero(body, cap);
      response = giga::account::HttpResponse{};
    }
  }
  tls_.Close();
}

// ---- /v1/noise WebSocket stream ------------------------------------------------------------

GigaTlsStream::GigaTlsStream() { request_ = static_cast<char *>(giga_alloc(kRequestCap)); }
GigaTlsStream::~GigaTlsStream() {
  Close();
  if (request_) {
    SecureZero(request_, kRequestCap);
    giga_free(request_);
  }
}

gm::UpgradeVerdict GigaTlsStream::OpenNoise(const char *host, const char *vmId, const char *token,
                                            int *httpStatus) {
  Close();
  streamMetrics_=GigaStreamMetrics{};
  if (httpStatus) *httpStatus = 0;
  if (!request_ || !host || !vmId || !token || !giga::account::NoiseHostAllowed(host) || !*host) {
    return gm::UpgradeVerdict::Failed;
  }
  int n = noise_upgrade_build_request("/v1/noise", vmId, host, token, request_, kRequestCap);
  if (n <= 0) {
    SecureZero(request_, kRequestCap);
    return gm::UpgradeVerdict::Failed;
  }
  bool ok = tls_.Connect(host, 15000);
  uint64_t deadline = clockMs() + 15000;
  ok = ok && tls_.SendAll(reinterpret_cast<const uint8_t *>(request_), static_cast<size_t>(n), deadline);
  SecureZero(request_, kRequestCap);
  if (!ok) {
    tls_.Close();
    return gm::UpgradeVerdict::Failed;
  }
  gm::HttpHead h;
  TlsReader reader(tls_, deadline);
  gm::HeadStatus hs = gm::ReadHttpHead(reader, h);  // byte-wise: no WebSocket bytes consumed
  if (httpStatus) *httpStatus = h.status;
  gm::UpgradeVerdict verdict = gm::ClassifyUpgrade(hs, h);
  if (verdict != gm::UpgradeVerdict::Accepted) {
    tls_.Close();
    return verdict;
  }
  tls_.SetNonBlocking();
  return verdict;
}

void GigaTlsStream::Close() { tls_.Close(); }

gl::IoStatus GigaTlsStream::Write(musegadgets::noise::core::ConstByteSpan p, size_t &written) {
  written = 0;
  TLSSocket *s = tls_.socket();
  if (!s) return gl::IoStatus::Closed;
  if (p.size() == 0) return gl::IoStatus::Ok;
  nsapi_size_or_error_t n = s->send(p.data(), p.size());
  streamMetrics_.tx_pending=static_cast<uint32_t>(p.size());
  if (n > 0 && static_cast<size_t>(n) <= p.size()) {
    written = static_cast<size_t>(n);
    streamMetrics_.tx_bytes+=static_cast<uint32_t>(written);
    streamMetrics_.tx_progress_ms=clockMs();
    streamMetrics_.tx_pending=static_cast<uint32_t>(p.size()-written);
    return gl::IoStatus::Ok;
  }
  if (n == 0 || n == NSAPI_ERROR_WOULD_BLOCK) {
    ++streamMetrics_.tx_would_block;return gl::IoStatus::WouldBlock;
  }
  ++streamMetrics_.tx_errors;
  return gl::IoStatus::Error;
}

gl::IoStatus GigaTlsStream::Read(musegadgets::noise::core::ByteSpan p, size_t &read) {
  read = 0;
  TLSSocket *s = tls_.socket();
  if (!s) return gl::IoStatus::Closed;
  if (p.size() == 0) return gl::IoStatus::Ok;
  nsapi_size_or_error_t n = s->recv(p.data(), p.size());
  if (n > 0 && static_cast<size_t>(n) <= p.size()) {
    read = static_cast<size_t>(n);
    return gl::IoStatus::Ok;
  }
  if (n == 0) return gl::IoStatus::Closed;
  if (n == NSAPI_ERROR_WOULD_BLOCK) return gl::IoStatus::WouldBlock;
  return gl::IoStatus::Error;
}

// ---- GigaConfig credential operations ------------------------------------------------------

GigaConfigOps::GigaConfigOps() { view_ = static_cast<GigaConfig *>(giga_alloc(sizeof(GigaConfig))); }
GigaConfigOps::~GigaConfigOps() {
  if (view_) {
    SecureZero(view_, sizeof(GigaConfig));
    giga_free(view_);
  }
}

void GigaConfigOps::Snapshot(gm::ConfigTokens &out) {
  out = gm::ConfigTokens{};
  if (!view_) return;  // unknown
  static_assert(sizeof(out.access) == sizeof(view_->accessToken), "access token size");
  static_assert(sizeof(out.refresh) == sizeof(view_->refreshToken), "refresh token size");
  // The generation read on both sides of the copy makes the pair coherent.
  for (int attempt = 0; attempt < 3; ++attempt) {
    uint32_t before = giga_config_generation();
    bool unknown = giga_config_unknown();
    giga_config_copy(*view_);
    if (giga_config_generation() != before) continue;
    out.unknown = unknown;
    out.generation = before;
    out.paired = (view_->setupFlags & 1) != 0;
    out.access_expires_at = view_->accessExpiresAt;
    memcpy(out.access, view_->accessToken, sizeof out.access);
    memcpy(out.refresh, view_->refreshToken, sizeof out.refresh);
    out.access[sizeof out.access - 1] = 0;
    out.refresh[sizeof out.refresh - 1] = 0;
    break;
  }
  SecureZero(view_, sizeof(GigaConfig));
}

bool GigaConfigOps::CommitTokens(const char *access, const char *refresh, uint64_t expiresAt,
                                 uint32_t generation, const char *expectedRefresh) {
  if (!access || !refresh || !expectedRefresh) return false;
  bool ok = giga_config_tokens(access, strlen(access), refresh, strlen(refresh), expiresAt, generation,
                               expectedRefresh);
  if (ok) commits_ = commits_ + 1;
  return ok;
}

bool GigaConfigOps::ErasePair(const char *expectedRefresh) {
  return expectedRefresh && giga_config_unpair(expectedRefresh);
}
