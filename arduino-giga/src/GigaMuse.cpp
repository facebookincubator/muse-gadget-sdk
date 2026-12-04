/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaMuse.h"

#include <cstdio>
#include <cstring>

#include "account/giga_account_json.h"
#include "cJSON.h"

namespace giga::muse {
namespace {

using account::SecureZero;

int Lower(int c) noexcept { return (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c; }

bool IEqual(const char* a, const char* b) noexcept {
  for (; *a != '\0' && *b != '\0'; ++a, ++b) {
    if (Lower(static_cast<unsigned char>(*a)) != Lower(static_cast<unsigned char>(*b))) return false;
  }
  return *a == '\0' && *b == '\0';
}

bool IEqualN(const char* a, size_t n, const char* b) noexcept {
  size_t i = 0;
  for (; i < n && b[i] != '\0'; ++i) {
    if (Lower(static_cast<unsigned char>(a[i])) != Lower(static_cast<unsigned char>(b[i]))) return false;
  }
  return i == n && b[i] == '\0';
}

bool TokenChar(char c) noexcept {
  if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
  return std::strchr("!#$%&'*+-.^_`|~", c) != nullptr && c != '\0';
}

bool ReadByte(HttpReader& in, uint8_t* b) noexcept { return in.Read(b, 1) == 1; }

bool ReadExact(HttpReader& in, uint8_t* out, size_t n) noexcept {
  while (n > 0) {
    int got = in.Read(out, n);
    if (got <= 0 || static_cast<size_t>(got) > n) return false;
    out += got;
    n -= static_cast<size_t>(got);
  }
  return true;
}

enum class Line : uint8_t { Ok, Overlong, Transport, Bad, Budget };

// One CRLF-terminated line. Keeps at most cap-1 bytes; an overlong line is
// consumed whole (within the budget) and reported. Bare CR/LF and control
// bytes other than HTAB are refused.
Line ReadLine(HttpReader& in, char* out, size_t cap, size_t* used, size_t budget) noexcept {
  size_t n = 0;
  bool overlong = false;
  for (;;) {
    uint8_t b = 0;
    if (*used >= budget) return Line::Budget;
    if (!ReadByte(in, &b)) return Line::Transport;
    ++*used;
    if (b == '\r') {
      if (*used >= budget) return Line::Budget;
      if (!ReadByte(in, &b)) return Line::Transport;
      ++*used;
      if (b != '\n') return Line::Bad;
      out[n < cap ? n : cap - 1] = '\0';
      return overlong ? Line::Overlong : Line::Ok;
    }
    if (b == '\n' || (b < 0x20 && b != '\t') || b == 0x7f) return Line::Bad;
    if (n + 1 < cap) {
      out[n++] = static_cast<char>(b);
    } else {
      overlong = true;
    }
  }
}

void Trim(char*& s) noexcept {
  while (*s == ' ' || *s == '\t') ++s;
  size_t n = std::strlen(s);
  while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) s[--n] = '\0';
}

bool CopyBounded(char* out, size_t cap, const char* value) noexcept {
  size_t n = std::strlen(value);
  if (n >= cap) return false;
  std::memcpy(out, value, n + 1);
  return true;
}

bool CriticalHeader(const char* name, size_t n) noexcept {
  static const char* const kCritical[] = {"content-length", "transfer-encoding", "content-encoding",
                                          "upgrade", "connection", "sec-websocket-accept"};
  for (const char* c : kCritical) {
    if (IEqualN(name, n, c)) return true;
  }
  return false;
}

bool ParseStatusLine(const char* s, int* status) noexcept {
  if (std::strncmp(s, "HTTP/1.", 7) != 0 || s[7] < '0' || s[7] > '9' || s[8] != ' ') return false;
  const char* d = s + 9;
  for (int i = 0; i < 3; ++i) {
    if (d[i] < '0' || d[i] > '9') return false;
  }
  if (d[3] != '\0' && d[3] != ' ') return false;
  int v = (d[0] - '0') * 100 + (d[1] - '0') * 10 + (d[2] - '0');
  if (v < 100 || v > 599) return false;
  *status = v;
  return true;
}

// A request id the result builder accepts: 1..128 printable, no space,
// quote or backslash.
bool ValidRequestId(const char* id) noexcept {
  if (id == nullptr) return false;
  size_t n = 0;
  for (; id[n] != '\0'; ++n) {
    unsigned char c = static_cast<unsigned char>(id[n]);
    if (n >= 128 || c <= 0x20 || c >= 0x7f || c == '"' || c == '\\') return false;
  }
  return n > 0;
}

bool ParseDecimal(const char*& p, uint64_t* out) noexcept {
  if (*p < '0' || *p > '9') return false;
  uint64_t v = 0;
  int digits = 0;
  while (*p >= '0' && *p <= '9') {
    if (++digits > 10) return false;
    v = v * 10 + static_cast<uint64_t>(*p - '0');
    ++p;
  }
  *out = v;
  return true;
}

}  // namespace

// ---- HTTP -----------------------------------------------------------------------------

HeadStatus ReadHttpHead(HttpReader& in, HttpHead& head) noexcept {
  head = HttpHead{};
  char line[kHttpLineMax];
  size_t used = 0;
  Line r = ReadLine(in, line, sizeof line, &used, kHttpHeadMax);
  if (r == Line::Transport) return HeadStatus::Transport;
  if (r != Line::Ok || !ParseStatusLine(line, &head.status)) {
    head.status = 0;
    return HeadStatus::NotHttp;
  }
  bool sawLength = false;
  HeadStatus verdict = HeadStatus::Ok;
  for (;;) {
    r = ReadLine(in, line, sizeof line, &used, kHttpHeadMax);
    if (r == Line::Transport) return HeadStatus::Transport;
    if (r == Line::Budget) return HeadStatus::TooLarge;
    if (r == Line::Bad) return HeadStatus::Malformed;
    if (r == Line::Ok && line[0] == '\0') break;
    if (line[0] == ' ' || line[0] == '\t') return HeadStatus::Malformed;  // obs-fold
    char* colon = std::strchr(line, ':');
    if (r == Line::Overlong) {
      // Kept only as a prefix. Skip it unless it is a header we rely on.
      if (colon != nullptr && CriticalHeader(line, static_cast<size_t>(colon - line))) {
        verdict = HeadStatus::Malformed;
      }
      if (colon != nullptr && IEqualN(line, static_cast<size_t>(colon - line), "location")) {
        head.has_location = true;
      }
      continue;
    }
    if (colon == nullptr || colon == line) return HeadStatus::Malformed;
    for (char* c = line; c < colon; ++c) {
      if (!TokenChar(*c)) return HeadStatus::Malformed;
    }
    *colon = '\0';
    char* value = colon + 1;
    Trim(value);
    if (IEqual(line, "Content-Length")) {
      const char* p = value;
      uint64_t n = 0;
      if (sawLength || !ParseDecimal(p, &n) || *p != '\0' || n > 0x7fffffffu) return HeadStatus::Malformed;
      sawLength = true;
      head.content_length = static_cast<int64_t>(n);
    } else if (IEqual(line, "Transfer-Encoding")) {
      if (head.chunked || !IEqual(value, "chunked")) return HeadStatus::Malformed;
      head.chunked = true;
    } else if (IEqual(line, "Content-Encoding")) {
      if (!IEqual(value, "identity")) return HeadStatus::Malformed;
    } else if (IEqual(line, "Date")) {
      if (!CopyBounded(head.date, sizeof head.date, value)) head.date[0] = '\0';
    } else if (IEqual(line, "Upgrade")) {
      if (head.upgrade[0] != '\0' || !CopyBounded(head.upgrade, sizeof head.upgrade, value)) return HeadStatus::Malformed;
    } else if (IEqual(line, "Connection")) {
      if (head.connection[0] != '\0' || !CopyBounded(head.connection, sizeof head.connection, value)) return HeadStatus::Malformed;
    } else if (IEqual(line, "Sec-WebSocket-Accept")) {
      if (head.accept[0] != '\0' || !CopyBounded(head.accept, sizeof head.accept, value)) return HeadStatus::Malformed;
    } else if (IEqual(line, "Location")) {
      head.has_location = true;
    }
  }
  SecureZero(line, sizeof line);
  if (verdict == HeadStatus::Ok && head.chunked && sawLength) verdict = HeadStatus::Malformed;
  return verdict;
}

BodyStatus ReadHttpBody(HttpReader& in, const HttpHead& head, uint8_t* out, size_t cap,
                        size_t* len) noexcept {
  *len = 0;
  if (out == nullptr && cap != 0) return BodyStatus::Malformed;
  if (head.chunked) {
    char line[kHttpChunkLineMax];
    for (;;) {
      size_t used = 0;
      Line r = ReadLine(in, line, sizeof line, &used, kHttpChunkLineMax + 2);
      if (r == Line::Transport) return BodyStatus::Transport;
      if (r != Line::Ok) return BodyStatus::Malformed;
      uint64_t size = 0;
      int digits = 0;
      const char* p = line;
      for (; *p != '\0' && *p != ';' && *p != ' ' && *p != '\t'; ++p) {
        int c = Lower(static_cast<unsigned char>(*p));
        int v = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
        if (v < 0 || ++digits > 8) return BodyStatus::Malformed;
        size = size * 16 + static_cast<uint64_t>(v);
      }
      if (digits == 0) return BodyStatus::Malformed;
      if (size == 0) {
        // Trailers, bounded, discarded.
        size_t trailerBytes = 0;
        for (;;) {
          r = ReadLine(in, line, sizeof line, &trailerBytes, 4096);
          if (r == Line::Transport) return BodyStatus::Transport;
          if (r == Line::Bad || r == Line::Budget) return BodyStatus::Malformed;
          if (r == Line::Ok && line[0] == '\0') return BodyStatus::Ok;
        }
      }
      if (size > cap - *len) {
        size_t room = cap - *len;
        if (!ReadExact(in, out + *len, room)) return BodyStatus::Transport;
        *len += room;
        return BodyStatus::Truncated;
      }
      if (!ReadExact(in, out + *len, static_cast<size_t>(size))) return BodyStatus::Transport;
      *len += static_cast<size_t>(size);
      uint8_t crlf[2];
      if (!ReadExact(in, crlf, 2)) return BodyStatus::Transport;
      if (crlf[0] != '\r' || crlf[1] != '\n') return BodyStatus::Malformed;
    }
  }
  if (head.content_length >= 0) {
    uint64_t want = static_cast<uint64_t>(head.content_length);
    size_t take = want > cap ? cap : static_cast<size_t>(want);
    if (!ReadExact(in, out, take)) return BodyStatus::Transport;
    *len = take;
    return want > cap ? BodyStatus::Truncated : BodyStatus::Ok;
  }
  // Delimited by the end of the stream (Connection: close).
  for (;;) {
    if (*len == cap) {
      uint8_t extra = 0;
      int got = in.Read(&extra, 1);
      if (got == 0) return BodyStatus::Ok;
      return got > 0 ? BodyStatus::Truncated : BodyStatus::Transport;
    }
    int got = in.Read(out + *len, cap - *len);
    if (got == 0) return BodyStatus::Ok;
    if (got < 0 || static_cast<size_t>(got) > cap - *len) return BodyStatus::Transport;
    *len += static_cast<size_t>(got);
  }
}

bool SplitApiUrl(const char* url, char* host, size_t hostCap, const char** path) noexcept {
  static constexpr char kScheme[] = "https://";
  if (url == nullptr || host == nullptr || path == nullptr || hostCap == 0 ||
      std::strncmp(url, kScheme, sizeof kScheme - 1) != 0) {
    return false;
  }
  const char* h = url + sizeof kScheme - 1;
  size_t n = 0;
  while (h[n] != '\0' && h[n] != '/') {
    char c = h[n];
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '-')) return false;
    ++n;
  }
  if (n == 0 || n >= hostCap || h[n] != '/') return false;
  for (const char* p = h + n; *p != '\0'; ++p) {
    unsigned char c = static_cast<unsigned char>(*p);
    if (c <= 0x20 || c >= 0x7f || c == '#' || c == '\\' || c == '"') return false;
  }
  char origin[account::kApiBaseCap];
  int w = std::snprintf(origin, sizeof origin, "%s%.*s", kScheme, static_cast<int>(n), h);
  if (w <= 0 || static_cast<size_t>(w) >= sizeof origin || !account::ApiBaseAllowed(origin)) return false;
  std::memcpy(host, h, n);
  host[n] = '\0';
  *path = h + n;
  return true;
}

int BuildHttpRequestHead(const account::HttpRequest& r, const char* host, const char* path,
                         char* out, size_t cap) noexcept {
  if (host == nullptr || path == nullptr || out == nullptr || cap == 0 || path[0] != '/') return -1;
  if (r.method == account::HttpMethod::Get && r.body_len != 0) return -1;
  if (r.body_len != 0 && r.body == nullptr) return -1;
  if (r.header_count != 0 && r.headers == nullptr) return -1;
  const char* method = r.method == account::HttpMethod::Post ? "POST" : "GET";
  size_t used = 0;
  auto put = [&](const char* text) -> bool {
    size_t n = std::strlen(text);
    if (n >= cap - used) return false;
    std::memcpy(out + used, text, n + 1);
    used += n;
    return true;
  };
  bool ok = put(method) && put(" ") && put(path) && put(" HTTP/1.1\r\nHost: ") && put(host) &&
            put("\r\nConnection: close\r\nAccept-Encoding: identity\r\n");
  for (size_t i = 0; ok && i < r.header_count; ++i) {
    const char* name = r.headers[i].name;
    const char* value = r.headers[i].value;
    if (name == nullptr || value == nullptr || name[0] == '\0') { ok = false; break; }
    for (const char* c = name; *c != '\0'; ++c) {
      if (!TokenChar(*c)) ok = false;
    }
    for (const char* c = value; *c != '\0'; ++c) {
      unsigned char u = static_cast<unsigned char>(*c);
      if ((u < 0x20 && u != '\t') || u == 0x7f) ok = false;
    }
    if (IEqual(name, "Host") || IEqual(name, "Content-Length") || IEqual(name, "Connection") ||
        IEqual(name, "Transfer-Encoding")) {
      ok = false;
    }
    ok = ok && put(name) && put(": ") && put(value) && put("\r\n");
  }
  char length[40];
  std::snprintf(length, sizeof length, "Content-Length: %u\r\n", static_cast<unsigned>(r.body_len));
  if (ok && r.method == account::HttpMethod::Post) ok = put(length);
  ok = ok && put("\r\n");
  if (!ok) {
    SecureZero(out, cap);
    return -1;
  }
  return static_cast<int>(used);
}

bool HeaderHasToken(const char* list, const char* token) noexcept {
  if (list == nullptr || token == nullptr) return false;
  size_t tn = std::strlen(token);
  const char* p = list;
  while (*p != '\0') {
    while (*p == ' ' || *p == '\t' || *p == ',') ++p;
    const char* start = p;
    while (*p != '\0' && *p != ',') ++p;
    const char* end = p;
    while (end > start && (end[-1] == ' ' || end[-1] == '\t')) --end;
    if (static_cast<size_t>(end - start) == tn && IEqualN(start, tn, token)) return true;
  }
  return false;
}

UpgradeVerdict ClassifyUpgrade(HeadStatus status, const HttpHead& head) noexcept {
  if (status != HeadStatus::NotHttp && status != HeadStatus::Transport &&
      (head.status == 401 || head.status == 403)) {
    return UpgradeVerdict::AuthRejected;
  }
  if (status != HeadStatus::Ok || head.status != 101 || head.chunked || head.content_length > 0 ||
      !IEqual(head.upgrade, "websocket") || !HeaderHasToken(head.connection, "upgrade") ||
      std::strcmp(head.accept, kSdkWebSocketAccept) != 0) {
    return UpgradeVerdict::Failed;
  }
  return UpgradeVerdict::Accepted;
}

// ---- Credentials ----------------------------------------------------------------------

namespace {
bool ConfigPrintable(const char* s, size_t maxLen) noexcept {
  if (s == nullptr) return false;
  size_t n = 0;
  for (; s[n] != '\0'; ++n) {
    unsigned char c = static_cast<unsigned char>(s[n]);
    if (n >= maxLen || c < 32 || c > 126 || c == '"' || c == '\\') return false;
  }
  return n > 0;
}
}  // namespace

ConfigCredentialStore::~ConfigCredentialStore() noexcept { SecureZero(&view_, sizeof view_); }

bool ConfigCredentialStore::StillBound() noexcept {
  ops_.Snapshot(view_);
  bool ok = !view_.unknown && view_.paired && view_.generation == generation_;
  SecureZero(&view_, sizeof view_);
  return ok;
}

account::StoreLoad ConfigCredentialStore::Load(account::StoredCredentials& out) {
  out = account::StoredCredentials{};
  ops_.Snapshot(view_);
  account::StoreLoad result = account::StoreLoad::Ok;
  size_t an = std::strlen(view_.access), rn = std::strlen(view_.refresh);
  if (view_.unknown || view_.generation != generation_) {
    result = account::StoreLoad::Error;
  } else if (!view_.paired || an == 0) {
    result = account::StoreLoad::Empty;
  } else if (an > kStoreAccessMax || rn > kStoreRefreshMax) {
    result = account::StoreLoad::Error;
  } else {
    std::memcpy(out.access_token, view_.access, an + 1);
    std::memcpy(out.refresh_token, view_.refresh, rn + 1);
    out.access_expires_at = view_.access_expires_at;
  }
  SecureZero(&view_, sizeof view_);
  return result;
}

account::StoreCommit ConfigCredentialStore::Replace(const account::StoredCredentials& next,
                                                    const char* expectedRefresh) {
  if (expectedRefresh == nullptr || !ConfigPrintable(next.access_token, kStoreAccessMax) ||
      !ConfigPrintable(next.refresh_token, kStoreRefreshMax)) {
    return account::StoreCommit::Failed;
  }
  ops_.Snapshot(view_);
  bool current = !view_.unknown && view_.paired && view_.generation == generation_;
  bool same = current && std::strcmp(view_.refresh, expectedRefresh) == 0;
  bool unknown = view_.unknown;
  SecureZero(&view_, sizeof view_);
  if (unknown) return account::StoreCommit::Failed;
  if (!same) return account::StoreCommit::Superseded;
  if (ops_.CommitTokens(next.access_token, next.refresh_token, next.access_expires_at, generation_,
                        expectedRefresh)) {
    return account::StoreCommit::Durable;
  }
  // Nothing was written by a refused commit; tell a race from a failure.
  ops_.Snapshot(view_);
  bool superseded = !view_.unknown &&
                    (view_.generation != generation_ || std::strcmp(view_.refresh, expectedRefresh) != 0);
  SecureZero(&view_, sizeof view_);
  return superseded ? account::StoreCommit::Superseded : account::StoreCommit::Failed;
}

account::StoreCommit ConfigCredentialStore::EraseIfCurrent(const char* expectedRefresh) {
  if (expectedRefresh == nullptr) return account::StoreCommit::Failed;
  ops_.Snapshot(view_);
  bool unknown = view_.unknown;
  bool same = !unknown && view_.paired && view_.generation == generation_ &&
              std::strcmp(view_.refresh, expectedRefresh) == 0;
  SecureZero(&view_, sizeof view_);
  if (unknown) return account::StoreCommit::Failed;
  if (!same) return account::StoreCommit::Superseded;
  if (ops_.ErasePair(expectedRefresh)) return account::StoreCommit::Durable;
  ops_.Snapshot(view_);
  bool superseded = !view_.unknown &&
                    (view_.generation != generation_ || std::strcmp(view_.refresh, expectedRefresh) != 0);
  SecureZero(&view_, sizeof view_);
  return superseded ? account::StoreCommit::Superseded : account::StoreCommit::Failed;
}

// ---- Events, health, guide ----------------------------------------------------------------

bool ParsePose(const char* text, Pose* out) noexcept {
  static const struct { const char* name; Pose pose; } kPoses[] = {
      {"idle", Pose::Idle}, {"thinking", Pose::Thinking}, {"listening", Pose::Listening},
      {"speaking", Pose::Speaking}, {"happy", Pose::Happy}};
  if (text == nullptr || out == nullptr) return false;
  for (const auto& p : kPoses) {
    if (std::strcmp(text, p.name) == 0) {
      *out = p.pose;
      return true;
    }
  }
  return false;
}

void EventLog::Add(uint64_t uptimeS, const char* event, const char* detail, int32_t code) noexcept {
  ring_[next_] = LinkEvent{uptimeS, event, detail, code};
  next_ = (next_ + 1) % kCapacity;
  if (count_ < kCapacity) ++count_;
}

const LinkEvent& EventLog::at(size_t i) const noexcept {
  return ring_[(next_ + kCapacity - count_ + (i % kCapacity)) % kCapacity];
}

namespace {
bool Print(cJSON* root, char* out, size_t cap, size_t* len) noexcept {
  // cJSON_PrintPreallocated wants 5 spare bytes to be exact.
  if (root == nullptr || cap < 8 || cap > 0x7fffffff) return false;
  bool ok = cJSON_PrintPreallocated(root, out, static_cast<int>(cap - 5), 0) != 0;
  if (ok) *len = std::strlen(out);
  else out[0] = '\0';
  return ok;
}
}  // namespace

bool BuildHealthJson(const HealthSnapshot& h, char* out, size_t cap, size_t* len) noexcept {
  if (out == nullptr || len == nullptr) return false;
  *len = 0;
  cJSON* root = cJSON_CreateObject();
  bool ok = root != nullptr;
  cJSON* warnings = nullptr;
  if (ok) {
    ok = cJSON_AddStringToObject(root, "overall", h.link_established ? "ok" : "degraded") != nullptr &&
         cJSON_AddObjectToObject(root, "levels") != nullptr &&
         cJSON_AddArrayToObject(root, "critical") != nullptr &&
         (warnings = cJSON_AddArrayToObject(root, "warnings")) != nullptr;
  }
  if (ok && !h.registered) {
    ok = cJSON_AddItemToArray(warnings, cJSON_CreateString("link registration not confirmed")) != 0;
  }
  if (ok && (h.results_dropped != 0 || h.control_dropped != 0)) {
    ok = cJSON_AddItemToArray(warnings, cJSON_CreateString("control messages dropped")) != 0;
  }
  cJSON* metrics = ok ? cJSON_AddObjectToObject(root, "metrics") : nullptr;
  ok = ok && metrics != nullptr &&
       cJSON_AddNumberToObject(metrics, "uptime_seconds", static_cast<double>(h.uptime_s)) != nullptr &&
       cJSON_AddNumberToObject(metrics, "sdram_free", static_cast<double>(h.sdram_free)) != nullptr &&
       cJSON_AddNumberToObject(metrics, "sdram_largest", static_cast<double>(h.sdram_largest)) != nullptr &&
       // The GIGA R1 has no battery gauge or supply sensing: not measurable.
       cJSON_AddNullToObject(metrics, "battery_pct") != nullptr &&
       cJSON_AddNullToObject(metrics, "battery_mv") != nullptr &&
       cJSON_AddNullToObject(metrics, "charging") != nullptr &&
       cJSON_AddNullToObject(metrics, "usb_power") != nullptr;
  cJSON* conn = ok ? cJSON_AddObjectToObject(root, "connectivity") : nullptr;
  ok = ok && conn != nullptr &&
       cJSON_AddBoolToObject(conn, "wifi_connected", h.wifi_connected) != nullptr &&
       (h.rssi_known ? cJSON_AddNumberToObject(conn, "wifi_rssi_dbm", h.rssi_dbm)
                     : cJSON_AddNullToObject(conn, "wifi_rssi_dbm")) != nullptr &&
       cJSON_AddBoolToObject(conn, "sdk_link", h.link_established) != nullptr &&
       cJSON_AddBoolToObject(conn, "registered", h.registered) != nullptr &&
       cJSON_AddNumberToObject(conn, "reconnects", h.reconnects) != nullptr &&
       cJSON_AddNumberToObject(conn, "results_dropped", h.results_dropped) != nullptr &&
       cJSON_AddNumberToObject(conn, "control_dropped", h.control_dropped) != nullptr;
  cJSON* events = ok ? cJSON_AddArrayToObject(root, "connectivity_events") : nullptr;
  ok = ok && events != nullptr;
  for (size_t i = 0; ok && h.events != nullptr && i < h.events->size(); ++i) {
    const LinkEvent& e = h.events->at(i);
    cJSON* item = cJSON_CreateObject();
    ok = item != nullptr && cJSON_AddItemToArray(events, item) != 0;
    if (!ok) {
      cJSON_Delete(item);
      break;
    }
    ok = cJSON_AddNumberToObject(item, "uptime_seconds", static_cast<double>(e.uptime_s)) != nullptr &&
         cJSON_AddStringToObject(item, "event", e.event ? e.event : "unknown") != nullptr &&
         (e.detail == nullptr || cJSON_AddStringToObject(item, "detail", e.detail) != nullptr) &&
         (e.code == 0 || cJSON_AddNumberToObject(item, "code", e.code) != nullptr);
  }
  ok = ok && cJSON_AddStringToObject(root, "version", h.version ? h.version : "unknown") != nullptr;
  ok = ok && Print(root, out, cap, len);
  cJSON_Delete(root);
  return ok;
}

const char kGigaDeviceGuide[] =
    "# Arduino GIGA R1 WiFi gadget\n\n"
    "An Arduino GIGA R1 WiFi with the GIGA Display Shield running the Muse Gadget SDK. It shows "
    "the paired personal avatar on its 800x480 touch display and talks to Muse over Wi-Fi. "
    "The personal still image has limited local scale/bounce effects, not separate facial animation clips.\n\n"
    "## Commands\n"
    "- `device.health`: uptime, memory, Wi-Fi and Muse link state and recent connectivity "
    "events. The board has no battery gauge, so the battery fields are null.\n"
    "- `device.guide`: this guide.\n"
    "- `avatar.pose` (when registered): show the avatar idle, thinking, listening, speaking or "
    "happy.\n"
    "- `avatar.refresh` (when registered): fetch the paired avatar again.\n\n"
    "## Push-to-talk\n"
    "- Default builds use the Display Shield's PDM microphone. Hold the grey touchscreen circle, "
    "speak when prompted, then release to send a voice note. An optional jack build uses A7 and "
    "requires an externally amplified, biased 0-3.3 V signal.\n"
    "- Muse's transcription and text reply appear on the display. Swipe the text window or drag "
    "its scrollbar to read long replies. Touching captions does not start or cancel recording. "
    "A fresh hold on the microphone circle can cancel a busy voice turn. BOOT0 remains recovery-only.\n\n"
    "## Limits\n"
    "- No speaker playback, camera, wake word, firmware update or network tunnel.\n"
    "- The builtin avatar is shown until the paired avatar is available.\n"
    "- Pairing happens from the Muse app over Bluetooth and must be confirmed by tapping the "
    "green circle on the display. Paired operation uses Wi-Fi; BLE is setup-only and normally silent. "
    "The grey PAIRED indicator is disabled while the Muse Link is registered; offline PAIR opens "
    "a deliberate setup window.\n";

bool BuildGuideJson(uint32_t capabilities, char* out, size_t cap, size_t* len) noexcept {
  (void)capabilities;  // the guide marks optional commands "when registered"
  if (out == nullptr || len == nullptr) return false;
  *len = 0;
  cJSON* root = cJSON_CreateObject();
  bool ok = root != nullptr && cJSON_AddStringToObject(root, "format", "markdown") != nullptr &&
            cJSON_AddStringToObject(root, "guide", kGigaDeviceGuide) != nullptr && Print(root, out, cap, len);
  cJSON_Delete(root);
  return ok;
}

// ---- MessageRing ----------------------------------------------------------------------------

bool MessageRing::Init(uint8_t* memory, size_t slotCap, size_t slots) noexcept {
  if (memory == nullptr || slotCap == 0 || slots == 0 ||
      reinterpret_cast<uintptr_t>(memory) % alignof(size_t) != 0) {
    return false;
  }
  lens_ = reinterpret_cast<size_t*>(memory);
  mem_ = memory + slots * sizeof(size_t);
  slotCap_ = slotCap;
  slots_ = slots;
  Clear();
  return true;
}

bool MessageRing::Push(const uint8_t* data, size_t len) noexcept {
  if (mem_ == nullptr || count_ == slots_ || len > slotCap_ || (len != 0 && data == nullptr)) return false;
  size_t slot = (head_ + count_) % slots_;
  if (len != 0) std::memcpy(mem_ + slot * slotCap_, data, len);
  lens_[slot] = len;
  ++count_;
  return true;
}

uint8_t* MessageRing::Back(size_t* cap) noexcept {
  if (mem_ == nullptr || count_ == slots_) return nullptr;
  *cap = slotCap_;
  return mem_ + ((head_ + count_) % slots_) * slotCap_;
}

bool MessageRing::CommitBack(size_t len) noexcept {
  if (mem_ == nullptr || count_ == slots_ || len > slotCap_) return false;
  lens_[(head_ + count_) % slots_] = len;
  ++count_;
  return true;
}

bool MessageRing::Front(const uint8_t** data, size_t* len) const noexcept {
  if (count_ == 0) return false;
  *data = mem_ + head_ * slotCap_;
  *len = lens_[head_];
  return true;
}

void MessageRing::Pop() noexcept {
  if (count_ == 0) return;
  SecureZero(mem_ + head_ * slotCap_, lens_[head_]);
  lens_[head_] = 0;
  head_ = (head_ + 1) % slots_;
  --count_;
}

void MessageRing::Clear() noexcept {
  if (mem_ != nullptr) {
    SecureZero(mem_, slots_ * slotCap_);
    for (size_t i = 0; i < slots_; ++i) lens_[i] = 0;
  }
  head_ = 0;
  count_ = 0;
}

// ---- ControlRuntime -------------------------------------------------------------------------

namespace {
const account::RegisterParam kPoseRequired[] = {
    {"pose", account::ParamType::String, "idle, thinking, listening, speaking or happy"}};

const account::RegisterCommand kAvatarPoseCommand = {
    "avatar.pose",
    "Show the avatar on this gadget's display in a pose: idle, thinking, listening, speaking or "
    "happy (a short bounce). Replies once the pose is queued for the display.",
    kPoseRequired, 1, nullptr, 0, 0};

const account::RegisterCommand kAvatarRefreshCommand = {
    "avatar.refresh",
    "Fetch this gadget's paired Muse avatar again through the Gadget API; the display keeps the "
    "current avatar until the new one is ready. Replies once the refresh is queued.",
    nullptr, 0, nullptr, 0, 0};
}  // namespace

size_t RegisterCommandsFor(uint32_t caps, account::RegisterCommand* out, size_t cap) noexcept {
  size_t n = 0;
  auto add = [&](const account::RegisterCommand& c) {
    if (n < cap) out[n] = c;
    ++n;
  };
  add(account::kDeviceHealthCommand);
  add(account::kDeviceGuideCommand);
  if ((caps & kCapAvatarRefresh) != 0) add(kAvatarRefreshCommand);
  if ((caps & kCapAvatarPose) != 0) add(kAvatarPoseCommand);
  return n;
}

size_t ControlRuntime::RingBytes(size_t slotCap, size_t slots) noexcept {
  return slots * (sizeof(size_t) + slotCap);
}

bool ControlRuntime::Init(const Buffers& b) noexcept {
  if (b.register_json == nullptr || b.register_cap < account::kRegisterMaxBytes + 1 ||
      b.scratch == nullptr || b.scratch_cap < 4096 || b.result_slot_cap < 1024) {
    return false;
  }
  buffers_ = b;
  if (!results_.Init(b.results, b.result_slot_cap, b.result_slots)) return false;
  Reset();
  return true;
}

void ControlRuntime::Reset() noexcept {
  results_.Clear();
  if (buffers_.register_json != nullptr) SecureZero(buffers_.register_json, buffers_.register_cap);
  if (buffers_.scratch != nullptr) SecureZero(buffers_.scratch, buffers_.scratch_cap);
  registerLen_ = 0;
  std::memset(registerId_, 0, sizeof registerId_);
  state_ = RegisterState::None;
  caps_ = 0;
  heartbeatSent_ = false;
  lastHeartbeatMs_ = 0;
}

account::RegisterError ControlRuntime::BuildRegister(const RegisterIdentity& who, uint32_t capabilities,
                                                     const uint8_t random16[16]) noexcept {
  account::RegisterCommand commands[4];
  size_t count = RegisterCommandsFor(capabilities | kCapHealth | kCapGuide, commands, 4);
  account::RegisterInfo info;
  info.node_id = who.node_id;
  info.display_name = who.display_name;
  info.version = who.version;
  info.network_ssid = nullptr;  // never sent: no SSID leaves the device
  info.commands = commands;
  info.command_count = count;
  info.random16 = random16;
  size_t len = 0;
  account::RegisterError e = account::BuildRegisterJson(info, buffers_.register_json, buffers_.register_cap,
                                                        &len, registerId_);
  if (e != account::RegisterError::None) {
    registerLen_ = 0;
    std::memset(registerId_, 0, sizeof registerId_);
    return e;
  }
  registerLen_ = len;
  caps_ = capabilities | kCapHealth | kCapGuide;
  state_ = RegisterState::Built;
  return e;
}

void ControlRuntime::NoteRegisterSent() noexcept {
  if (state_ == RegisterState::Built) state_ = RegisterState::Sent;
  SecureZero(buffers_.register_json, buffers_.register_cap);
  registerLen_ = 0;
}

bool ControlRuntime::HeartbeatDue(uint64_t nowMs) const noexcept {
  return state_ == RegisterState::Registered &&
         (!heartbeatSent_ || nowMs - lastHeartbeatMs_ >= kHeartbeatIntervalMs);
}

void ControlRuntime::NoteHeartbeatSent(uint64_t nowMs) noexcept {
  heartbeatSent_ = true;
  lastHeartbeatMs_ = nowMs;
}

bool ControlRuntime::QueueResult(const char* id, bool ok, const char* payload, size_t payloadLen,
                                 const char* error) noexcept {
  size_t cap = 0;
  uint8_t* slot = results_.Back(&cap);
  if (slot == nullptr) {
    ++resultsDropped_;
    return false;
  }
  size_t len = 0;
  account::ResultError e = account::BuildResultJson(id, true, ok, payload, payloadLen, error,
                                                    reinterpret_cast<char*>(slot), cap, &len);
  if (e != account::ResultError::None && payload != nullptr) {
    // The payload could not be framed: answer with the explicit failure.
    e = account::BuildResultJson(id, true, false, nullptr, 0, "result too large or invalid",
                                 reinterpret_cast<char*>(slot), cap, &len);
  }
  if (e != account::ResultError::None || !results_.CommitBack(len)) {
    SecureZero(slot, cap);
    ++resultsDropped_;
    return false;
  }
  return true;
}

InboundResult ControlRuntime::Handle(const char* json, size_t len, const HealthSnapshot& health) noexcept {
  InboundResult out;
  if (json == nullptr || len == 0) return out;
  if (state_ == RegisterState::Sent && registerId_[0] != '\0') {
    account::RegisterReply reply = account::ParseRegisterReply(json, len, registerId_);
    if (reply != account::RegisterReply::NotTheReply) {
      out.register_reply = true;
      out.reply = reply;
      state_ = reply == account::RegisterReply::Registered ? RegisterState::Registered
             : reply == account::RegisterReply::Rejected   ? RegisterState::Rejected
                                                           : RegisterState::Accepted;
      return out;
    }
  }
  account::JsonDoc doc;
  account::JsonLimits limits;
  limits.max_bytes = 32u * 1024u;
  limits.max_depth = 16;
  limits.max_nodes = 2048;
  if (doc.Parse(json, len, limits) != account::JsonError::None) return out;
  const cJSON* root = doc.root();
  const cJSON* type = cJSON_GetObjectItemCaseSensitive(root, "type");
  if (cJSON_IsString(type) && std::strcmp(type->valuestring, "event") == 0) {
    const cJSON* event = cJSON_GetObjectItemCaseSensitive(root, "event");
    out.unpaired = cJSON_IsString(event) && (std::strcmp(event->valuestring, "link.unpaired") == 0 ||
                                             std::strcmp(event->valuestring, "node.unpaired") == 0);
    return out;
  }
  const cJSON* method = cJSON_GetObjectItemCaseSensitive(root, "method");
  if (!cJSON_IsString(method) || std::strcmp(method->valuestring, "link.invoke") != 0) return out;
  out.invoke = true;
  ++invokes_;
  const cJSON* idItem = cJSON_GetObjectItemCaseSensitive(root, "id");
  const char* id = cJSON_IsString(idItem) ? idItem->valuestring : nullptr;
  if (!ValidRequestId(id) || results_.free_slots() == 0) {
    out.dropped = true;
    ++resultsDropped_;
    return out;
  }
  const cJSON* cmdItem = cJSON_GetObjectItemCaseSensitive(root, "command");
  const char* command = cJSON_IsString(cmdItem) ? cmdItem->valuestring : "";
  const cJSON* params = cJSON_GetObjectItemCaseSensitive(root, "params");
  if (!cJSON_IsObject(params)) params = nullptr;
  size_t n = 0;
  if (std::strcmp(command, "device.health") == 0) {
    if (BuildHealthJson(health, buffers_.scratch, buffers_.scratch_cap, &n)) {
      QueueResult(id, true, buffers_.scratch, n, nullptr);
    } else {
      QueueResult(id, false, nullptr, 0, "could not build device health");
    }
  } else if (std::strcmp(command, "device.guide") == 0) {
    if (BuildGuideJson(caps_, buffers_.scratch, buffers_.scratch_cap, &n)) {
      QueueResult(id, true, buffers_.scratch, n, nullptr);
    } else {
      QueueResult(id, false, nullptr, 0, "could not build the device guide");
    }
  } else if (std::strcmp(command, "avatar.refresh") == 0 && (caps_ & kCapAvatarRefresh) != 0) {
    out.pending.kind = PendingCommand::Kind::AvatarRefresh;
    std::memcpy(out.pending.id, id, std::strlen(id) + 1);
  } else if (std::strcmp(command, "avatar.pose") == 0 && (caps_ & kCapAvatarPose) != 0) {
    const cJSON* pose = params ? cJSON_GetObjectItemCaseSensitive(params, "pose") : nullptr;
    Pose p = Pose::Idle;
    if (cJSON_IsString(pose) && ParsePose(pose->valuestring, &p)) {
      out.pending.kind = PendingCommand::Kind::AvatarPose;
      out.pending.pose = p;
      std::memcpy(out.pending.id, id, std::strlen(id) + 1);
    } else {
      QueueResult(id, false, nullptr, 0, "pose must be one of idle, thinking, listening, speaking, happy");
    }
  } else {
    // The name is echoed bounded and reduced to [a-z0-9._-].
    char msg[96];
    char name[49];
    size_t k = 0;
    for (; command[k] != '\0' && k + 1 < sizeof name; ++k) {
      char c = command[k];
      bool keep = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
      name[k] = keep ? c : '?';
    }
    name[k] = '\0';
    std::snprintf(msg, sizeof msg, "unsupported command: %s", k ? name : "(none)");
    QueueResult(id, false, nullptr, 0, msg);
  }
  return out;
}

bool ControlRuntime::Reject(const char* requestId, const char* error) noexcept {
  if (!ValidRequestId(requestId)) return false;
  return QueueResult(requestId, false, nullptr, 0, error && error[0] ? error : "rejected");
}

bool ControlRuntime::Complete(const PendingCommand& cmd, bool ok, const char* payloadJson,
                              const char* error) noexcept {
  if (cmd.kind == PendingCommand::Kind::None || cmd.id[0] == '\0') return false;
  if (!ok && (error == nullptr || error[0] == '\0')) error = "command failed";
  return QueueResult(cmd.id, ok, payloadJson, payloadJson ? std::strlen(payloadJson) : 0, ok ? nullptr : error);
}

// ---- Bridge ---------------------------------------------------------------------------------

const char* BridgeErrorName(BridgeError e) noexcept {
  switch (e) {
    case BridgeError::None: return "none";
    case BridgeError::InvalidRequest: return "invalid_request";
    case BridgeError::NotReady: return "not_ready";
    case BridgeError::BindingChanged: return "binding_changed";
    case BridgeError::Busy: return "busy";
    case BridgeError::Timeout: return "timeout";
    case BridgeError::TooLarge: return "too_large";
    case BridgeError::Reset: return "reset";
    case BridgeError::SessionClosed: return "session_closed";
    case BridgeError::ProtocolError: return "protocol_error";
    case BridgeError::Unavailable: return "unavailable";
  }
  return "unknown";
}

BridgeError ValidateGadgetRequest(const GadgetRequest& r) noexcept {
  if (r.path == nullptr || r.timeout_ms == 0 || r.timeout_ms > kGadgetTimeoutMaxMs || r.max_body == 0) {
    return BridgeError::InvalidRequest;
  }
  size_t n = 0;
  for (; r.path[n] != '\0'; ++n) {
    unsigned char c = static_cast<unsigned char>(r.path[n]);
    if (n + 1 >= kGadgetPathCap || c <= ' ' || c >= 0x7f || c == '"' || c == '\\' || c == '#') {
      return BridgeError::InvalidRequest;
    }
  }
  if (std::strcmp(r.path, kGadgetIdentityPath) == 0) {
    return r.range == nullptr && r.max_body <= kGadgetIdentityMax ? BridgeError::None
                                                                  : BridgeError::InvalidRequest;
  }
  const size_t prefix = sizeof kGadgetAvatarPrefix - 1;
  if (n <= prefix || std::strncmp(r.path, kGadgetAvatarPrefix, prefix) != 0 || r.range == nullptr ||
      std::strlen(r.range) >= kGadgetRangeCap || std::strncmp(r.range, "bytes=", 6) != 0) {
    return BridgeError::InvalidRequest;
  }
  const char* p = r.range + 6;
  uint64_t first = 0, last = 0;
  if (!ParseDecimal(p, &first) || *p++ != '-' || !ParseDecimal(p, &last) || *p != '\0' ||
      last < first || last > 0x7fffffffu || last - first + 1 > kGadgetRangeMax ||
      r.max_body > last - first + 1) {
    return BridgeError::InvalidRequest;
  }
  return BridgeError::None;
}

void BridgeAccumulator::Begin(uint8_t* buffer, size_t cap) noexcept {
  buf_ = buffer;
  cap_ = cap;
  len_ = 0;
  status_ = 0;
  head_ = false;
  done_ = false;
  overflow_ = false;
  error_ = BridgeError::None;
}

void BridgeAccumulator::Append(nc::ConstByteSpan data) noexcept {
  if (data.size() == 0 || overflow_) return;
  if (buf_ == nullptr || data.size() > cap_ - len_) {
    overflow_ = true;
    return;
  }
  std::memcpy(buf_ + len_, data.data(), data.size());
  len_ += data.size();
}

void BridgeAccumulator::OnEvent(const link::RequestEvent& e) noexcept {
  if (done_) return;
  switch (e.kind) {
    case link::RequestEventKind::Head:
      head_ = true;
      status_ = e.status;
      Append(e.data);
      break;
    case link::RequestEventKind::Body:
      Append(e.data);
      break;
    case link::RequestEventKind::Done:
      done_ = true;
      switch (e.end) {
        case link::RequestEnd::Complete:
          error_ = overflow_ ? BridgeError::TooLarge : head_ ? BridgeError::None : BridgeError::ProtocolError;
          break;
        case link::RequestEnd::ResetByPeer: error_ = BridgeError::Reset; break;
        case link::RequestEnd::Timeout: error_ = BridgeError::Timeout; break;
        case link::RequestEnd::TooLarge: error_ = BridgeError::TooLarge; break;
        case link::RequestEnd::ProtocolError: error_ = BridgeError::ProtocolError; break;
        case link::RequestEnd::SessionClosed: error_ = BridgeError::SessionClosed; break;
      }
      if (error_ != BridgeError::None && buf_ != nullptr) {
        SecureZero(buf_, cap_);
        len_ = 0;
      }
      break;
  }
}

// ---- Backoff --------------------------------------------------------------------------------

uint32_t ReconnectBackoff::Next(Kind kind, uint32_t jitter) noexcept {
  uint32_t extra = jitter % (kReconnectJitterMs + 1);
  if (kind == Kind::Auth) return kReconnectAuthMs + extra;
  uint32_t delay = current_ + extra;
  current_ = current_ >= kReconnectMaxMs / 2 ? kReconnectMaxMs : current_ * 2;
  return delay;
}


// ---- Inbound gate ------------------------------------------------------------------------------

bool ExtractInvokeId(const char* json, size_t len, char* id, size_t cap) noexcept {
  if (id == nullptr || cap == 0) return false;
  id[0] = '\0';
  account::JsonDoc doc;
  account::JsonLimits limits;
  limits.max_bytes = 32u * 1024u;
  limits.max_depth = 16;
  limits.max_nodes = 2048;
  if (json == nullptr || doc.Parse(json, len, limits) != account::JsonError::None) return false;
  const cJSON* method = cJSON_GetObjectItemCaseSensitive(doc.root(), "method");
  const cJSON* item = cJSON_GetObjectItemCaseSensitive(doc.root(), "id");
  if (!cJSON_IsString(method) || std::strcmp(method->valuestring, "link.invoke") != 0 ||
      !cJSON_IsString(item) || !ValidRequestId(item->valuestring) || std::strlen(item->valuestring) >= cap) {
    return false;
  }
  std::memcpy(id, item->valuestring, std::strlen(item->valuestring) + 1);
  return true;
}

bool InboundGate::Init(uint8_t* memory, size_t slotCap, size_t slots) noexcept {
  if (!ring_.Init(memory, slotCap, slots)) return false;
  Clear();
  return true;
}

void InboundGate::Clear() noexcept {
  ring_.Clear();
  SecureZero(busy_, sizeof busy_);
  busyHead_ = busyCount_ = 0;
  skipped_ = 0;
  closeReason_ = nullptr;
}

void InboundGate::Fail(const char* why) noexcept {
  if (closeReason_ == nullptr) {
    closeReason_ = why;
    ++closes_;
  }
}

void InboundGate::OnMessage(const uint8_t* data, size_t len) noexcept {
  if (closeReason_ != nullptr) return;  // the session is ending anyway
  if (len <= ring_.slot_cap() && ring_.Push(data, len)) return;
  char id[129];
  if (busyCount_ < kBusyIds && ExtractInvokeId(reinterpret_cast<const char*>(data), len, id, sizeof id)) {
    std::memcpy(busy_[(busyHead_ + busyCount_) % kBusyIds], id, std::strlen(id) + 1);
    ++busyCount_;
    ++busyTotal_;
    SecureZero(id, sizeof id);
    return;
  }
  Fail(len > ring_.slot_cap() ? "control_message_too_large" : "control_queue_overflow");
}

void InboundGate::NoteSkipped(uint32_t totalSkipped) noexcept {
  if (totalSkipped > skipped_) {
    skipped_ = totalSkipped;
    Fail("control_message_too_large");
  }
}

bool InboundGate::PopBusyId(char* out, size_t cap) noexcept {
  if (busyCount_ == 0 || out == nullptr || cap == 0) return false;
  char* slot = busy_[busyHead_];
  size_t n = std::strlen(slot);
  if (n >= cap) return false;
  std::memcpy(out, slot, n + 1);
  SecureZero(slot, sizeof busy_[0]);
  busyHead_ = (busyHead_ + 1) % kBusyIds;
  --busyCount_;
  return true;
}

// ---- Heap budget -------------------------------------------------------------------------------

uint32_t HeapFreeEstimate(const HeapSnapshot& h) noexcept {
  uint64_t used = static_cast<uint64_t>(h.current) + h.overhead + static_cast<uint64_t>(h.allocations) * 8u;
  return used >= h.reserved ? 0u : static_cast<uint32_t>(h.reserved - used);
}

bool TlsHeapAdmit(uint32_t freeEstimate) noexcept { return freeEstimate >= kTlsHeapMinFree; }

bool CaParseAdmit(uint32_t freeEstimate, uint32_t lastParseBytes) noexcept {
  uint64_t need = static_cast<uint64_t>(kTlsHeapMinFree) + (lastParseBytes ? lastParseBytes : kCaParseFloor);
  return freeEstimate >= need;
}

// ---- Avatar sync ------------------------------------------------------------------------------

const char* SyncResultName(avatar::SyncResult r) noexcept {
  switch (r) {
    case avatar::SyncResult::None: return "none";
    case avatar::SyncResult::UpToDate: return "up_to_date";
    case avatar::SyncResult::Updated: return "updated";
    case avatar::SyncResult::Absent: return "absent";
    case avatar::SyncResult::InvalidIdentity: return "invalid_identity";
    case avatar::SyncResult::HttpError: return "http_error";
    case avatar::SyncResult::TransportError: return "transport_error";
    case avatar::SyncResult::Timeout: return "timeout";
    case avatar::SyncResult::BadResponse: return "bad_response";
    case avatar::SyncResult::NoMemory: return "no_memory";
    case avatar::SyncResult::DecodeFailed: return "decode_failed";
    case avatar::SyncResult::Cancelled: return "cancelled";
    case avatar::SyncResult::OwnerChanged: return "owner_changed";
  }
  return "unknown";
}

void AvatarSync::SetRequestsAllowed(bool allowed) noexcept {
  if (allowed && !allowed_) wantSync_ = true;  // each answered session checks once
  allowed_ = allowed;
}

bool AvatarSync::RequestRefresh() noexcept {
  if (!allowed_ || !client_.valid()) return false;
  wantSync_ = true;
  return true;
}

void AvatarSync::OwnerChanged() noexcept {
  client_.Clear();      // the client's image never survives its owner
  publisher_.Clear();   // nor the facade's (its pin comes back via Release)
  published_ = false;
  publishedOwner_ = 0;
  width_ = height_ = 0;
  alpha_ = false;
  wantSync_ = false;
  scheduled_ = false;
}

void AvatarSync::Release(const avatar::Image* image) noexcept {
  if (image == nullptr) return;
  if (pins_ > 0) --pins_;
  client_.Release(image);
}

avatar::SyncResult AvatarSync::Poll(uint64_t now) noexcept {
  if (!client_.valid()) return avatar::SyncResult::None;
  if (published_ && publishedOwner_ != gens_.Owner()) {
    // Another owner now: hide before anything else can show.
    publisher_.Clear();
    published_ = false;
  }
  if (allowed_ && scheduled_ && now - lastRequestMs_ >= kAvatarRefreshIntervalMs) wantSync_ = true;
  if (allowed_ && wantSync_ && !paused_) {
    wantSync_ = false;
    scheduled_ = true;
    lastRequestMs_ = now;
    client_.RequestSync();
  }
  avatar::SyncResult r = client_.Poll();
  if (r == avatar::SyncResult::Updated) {
    const avatar::Image* image = client_.Acquire();
    if (image != nullptr && image->owner_generation == gens_.Owner()) {
      ++pins_;
      if (publisher_.Publish(*image)) {
        ++publishes_;
        published_ = true;
        publishedOwner_ = image->owner_generation;
        width_ = image->width;
        height_ = image->height;
        alpha_ = image->alpha != nullptr;
      } else {
        ++publishFailures_;
        Release(image);
      }
    } else if (image != nullptr) {
      client_.Release(image);
    }
  } else if (r == avatar::SyncResult::OwnerChanged) {
    publisher_.Clear();
    published_ = false;
  }
  return r;
}

AvatarSyncStatus AvatarSync::status() const noexcept {
  AvatarSyncStatus s;
  const avatar::AvatarStats& st = client_.stats();
  s.last = client_.last_result();
  s.phase = client_.phase();
  s.completions = st.completions;
  s.failures = st.failures;
  s.publishes = publishes_;
  s.publish_failures = publishFailures_;
  s.http_status = st.last_http_status;
  s.bytes_received = st.bytes_received;
  s.identity_bytes = st.sync_identity_bytes;
  s.file_bytes = st.sync_file_bytes;
  s.encoded_bytes = st.last_encoded;
  s.reported_total = st.reported_total;
  s.failed_phase = st.failed_phase;
  s.failed_offset = st.failed_offset;
  s.failed_length = st.failed_length;
  s.whole_fallbacks = st.whole_fallbacks;
  s.accept_ranges = static_cast<uint8_t>(st.accept_ranges);
  std::memcpy(s.http_error_code, st.http_error_code, sizeof(s.http_error_code));
  s.width = width_;
  s.height = height_;
  s.has_alpha = alpha_;
  s.published = published_;
  s.decode_error = st.decode_error;
  return s;
}

// ---- Trust roots ----------------------------------------------------------------------------

namespace {
int B64Value(char c) noexcept {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}
// The DER element length at p[0..n): header + content, or 0 if malformed.
size_t DerElementLength(const uint8_t* p, size_t n) noexcept {
  if (n < 2 || p[0] != 0x30) return 0;
  if (p[1] < 0x80) return 2u + p[1];
  size_t bytes = p[1] & 0x7fu;
  if (bytes == 0 || bytes > 3 || n < 2 + bytes) return 0;
  size_t len = 0;
  for (size_t i = 0; i < bytes; ++i) len = (len << 8) | p[2 + i];
  return 2 + bytes + len;
}
}  // namespace

int PemBundleToDer(const char* pem, size_t pemLen, uint8_t* der, size_t derCap, size_t* derLen,
                   uint32_t* offsets, uint32_t* lengths, size_t maxCerts) noexcept {
  static constexpr char kBegin[] = "-----BEGIN CERTIFICATE-----";
  static constexpr char kEnd[] = "-----END CERTIFICATE-----";
  if (derLen != nullptr) *derLen = 0;
  if (pem == nullptr) return -1;
  size_t out = 0;
  int count = 0;
  size_t i = 0;
  const size_t bl = sizeof kBegin - 1, el = sizeof kEnd - 1;
  while (i + bl <= pemLen) {
    if (std::memcmp(pem + i, kBegin, bl) != 0) {
      ++i;
      continue;
    }
    i += bl;
    const size_t start = out;
    uint32_t acc = 0;
    int bits = 0, pad = 0;
    bool closed = false;
    while (i < pemLen) {
      if (i + el <= pemLen && std::memcmp(pem + i, kEnd, el) == 0) {
        i += el;
        closed = true;
        break;
      }
      const char c = pem[i++];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
      if (c == '=') { ++pad; continue; }
      const int v = B64Value(c);
      if (v < 0 || pad != 0) return -1;  // nothing may follow padding
      acc = (acc << 6) | static_cast<uint32_t>(v);
      bits += 6;
      if (bits >= 8) {
        bits -= 8;
        if (der != nullptr) {
          if (out >= derCap) return -1;
          der[out] = static_cast<uint8_t>((acc >> bits) & 0xffu);
        }
        ++out;
      }
    }
    if (!closed || pad > 2) return -1;
    const size_t len = out - start;
    if (der != nullptr && DerElementLength(der + start, len) != len) return -1;
    if (static_cast<size_t>(count) >= maxCerts) return -1;
    if (offsets != nullptr) offsets[count] = static_cast<uint32_t>(start);
    if (lengths != nullptr) lengths[count] = static_cast<uint32_t>(len);
    ++count;
  }
  if (derLen != nullptr) *derLen = out;
  return count;
}

}  // namespace giga::muse
