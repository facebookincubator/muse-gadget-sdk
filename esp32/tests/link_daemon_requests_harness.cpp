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

// The daemon request API (noise_ctrl_req_* in main/noise_control.cpp) in a
// Link-only build: no Muse UI (CONFIG_MUSE_ENABLED 0), requests on. The
// production request section and public functions are compiled from the
// source (test_link_daemon_requests.py slices them in) and run over a real,
// established ClientSession; FreeRTOS and the heap are host stand-ins.

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "link_noise_control_test_support.h"

#define CONFIG_MUSE_ENABLED 0
#define CONFIG_HOMEHUB_DAEMON_REQUESTS 1
#define CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN 4096
#define SMALL_CONTROL_SESSION 0
#define SVC_FRAME_SCRATCH (64 * 1024)  // noise_control.cpp's inbound frame scratch with CONFIG_SPIRAM=1, as here (#250)
#define OUT_SVC_SCRATCH 12288
#define OUT_ENV_SCRATCH 12288
#define MALLOC_CAP_8BIT 2
#define pdTRUE 1
#define pdFALSE 0
#define pdMS_TO_TICKS(ms) (ms)
#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGD(tag, ...) ((void)(tag))
#define ESP_LOGI(tag, ...) ((void)(tag))
typedef int TickType_t;
typedef int BaseType_t;
typedef struct esp_tls esp_tls_t;

static const char *TAG = "test";
static volatile bool s_connected = true;
static uint32_t req_session_live(void) { return s_connected ? 1 : 0; }   // noise_control.cpp's, outside the region
static bool s_req_too_large;

// ---- FreeRTOS queue (one item size, FIFO) and timing ----
// Fires once at the next take from a request queue (the session task draining it).
static std::function<void()> s_on_receive;
struct fake_queue {
    size_t item, cap;
    std::deque<std::vector<uint8_t>> items;
};
typedef fake_queue *QueueHandle_t;
static QueueHandle_t xQueueCreate(unsigned length, unsigned item) { return new fake_queue{item, length, {}}; }
__attribute__((unused)) static void vQueueDelete(QueueHandle_t q) { delete q; }
static BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t) {
    if (q->items.size() >= q->cap) return pdFALSE;
    const uint8_t *p = static_cast<const uint8_t *>(item);
    q->items.emplace_back(p, p + q->item);
    return pdTRUE;
}
static BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t) {
    if (q->items.empty()) return pdFALSE;
    memcpy(item, q->items.front().data(), q->item);
    q->items.pop_front();
    if (s_on_receive && q->item != sizeof(void *)) {   /* (a request queue's ops: once its slot is free) */
        auto f = std::move(s_on_receive);
        s_on_receive = nullptr;
        f();
    }
    return pdTRUE;
}
static unsigned uxQueueMessagesWaiting(QueueHandle_t q) { return (unsigned)q->items.size(); }
#define portMAX_DELAY (-1)
// s_req_put_lock: one holder; another task's put while it's held waits for its release (the harness runs that
// put at the release, as the scheduler would let it in then).
typedef int *SemaphoreHandle_t;
static int s_lock_obj, s_lock_held;
static std::vector<std::function<void()>> s_lock_waiters;
static bool s_mutex_fail;   // xSemaphoreCreateMutex finds no memory
static bool s_lock_other;   // another task holds the lock (a take waits out its time and fails)
static int64_t s_lock_busy_us;   // ...or holds it this much longer (us), then lets go: a take that waits that long gets it
static int64_t s_lock_now;  // the fake clock's ticks for xSemaphoreTake's wait (esp_timer's below, in us)
static int64_t *s_lock_clock = &s_lock_now;
static std::function<void()> s_on_take;   // fires once at the next take (another task's work before it)
static SemaphoreHandle_t xSemaphoreCreateMutex() { return s_mutex_fail ? nullptr : &s_lock_obj; }
__attribute__((unused)) static void vSemaphoreDelete(SemaphoreHandle_t) {}
static BaseType_t xSemaphoreTake(SemaphoreHandle_t m, TickType_t t) {
    if (!m) abort();   // a lock that doesn't exist
    if (s_on_take) {
        auto f = std::move(s_on_take);
        s_on_take = nullptr;
        f();
    }
    if (s_lock_other) {
        *s_lock_clock += (t < 0 ? 1000000 : (int64_t)t) * 1000;   // (portMAX_DELAY: a long wait, then fails)
        return pdFALSE;
    }
    if (s_lock_busy_us > 0) {
        int64_t wait_us = t < 0 ? INT64_MAX : (int64_t)t * 1000;
        if (wait_us < s_lock_busy_us) {
            *s_lock_clock += wait_us;
            s_lock_busy_us -= wait_us;
            return pdFALSE;
        }
        *s_lock_clock += s_lock_busy_us;
        s_lock_busy_us = 0;
    }
    s_lock_held++;
    return pdTRUE;
}
static BaseType_t xSemaphoreGive(SemaphoreHandle_t) {
    if (--s_lock_held == 0 && !s_lock_waiters.empty()) {
        auto w = std::move(s_lock_waiters);
        s_lock_waiters.clear();
        for (auto &f : w) f();
    }
    return pdTRUE;
}
// Another task's work, now or (while the lock is held) at its release.
__attribute__((unused)) static void other_task(std::function<void()> f) {
    if (s_lock_held) s_lock_waiters.push_back(std::move(f)); else f();
}
static int64_t s_now;
__attribute__((unused)) static int s_lock_clock_set = (s_lock_clock = &s_now, 0);   // the lock's waits on this clock
__attribute__((unused)) static TickType_t xTaskGetTickCount(void) { return (TickType_t)(s_now / 1000); }   // (a tick: 1 ms)
static int64_t esp_timer_get_time(void) { return s_now; }
static void vTaskDelay(TickType_t ticks) { s_now += (int64_t)ticks * 1000; }

// ---- TX gates and the wire ----
static bool s_headroom = true;
static size_t heap_caps_get_largest_free_block(int) { return 32768; }
static bool noise_tx_has_dma_headroom_reclaiming(size_t) { return s_headroom; }
static bool noise_tx_has_contiguous_dma_headroom(void) { return s_headroom; }
// noise_control.cpp's own (outside the request section): the sessions here
// wait for the TLS path's DMA reserve, as a Wi-Fi gadget's do.
template <typename Session>
struct tx_needs_dma_reserve {
    static constexpr bool value = true;
};

static std::string s_wire;   // plaintext of everything sent (TestCrypto seals as identity)
struct sent_frame { ServiceType service; int64_t stream; ServiceFrameKind kind; };
static std::vector<sent_frame> s_sent;   // each whole message, through the real decoders
static void record_sent(const uint8_t *data, size_t len) {
    DecodedTransportFrame transport;
    if (len <= Transport::kTagSize ||
        !DecodeTransportFrame(ConstByteSpan(data, len - Transport::kTagSize), transport).ok()) return;
    DecodedServiceRequestEnvelope envelope;
    HeaderView headers[8];
    DecodedServiceFrame frame;
    if (DecodeServiceRequestEnvelopeDetailed(transport.payload, envelope).ok() &&
        DecodeServiceFrameDetailed(envelope.payload, Span<HeaderView>(headers, 8), frame).ok())
        s_sent.push_back({envelope.service, frame.stream_id, frame.kind});
}
static bool flush_outbound(esp_tls_t *, ClientSession &session, uint8_t *buf) {
    while (session.HasOutboundWebSocketPayload()) {
        auto r = session.WriteNextOutboundWebSocketPayload(ByteSpan(buf, ClientSession::kMaxOutboundWebSocketPayloadSize));
        if (!r.ok()) return false;
        s_wire.append(reinterpret_cast<const char *>(buf), r.size());
        record_sent(buf, r.size());
    }
    return true;
}

#include "noise_control.h"
#include "daemon_requests.inc"   // the request section: queue, streams, pump, frames
#include "daemon_requests_api.inc"   // noise_ctrl_req_open/send/cancel

// ---- Callback log ----
struct event {
    void *ctx;
    int status;
    std::string data;
    bool end;
};
static std::vector<event> s_events;
static void on_event(void *ctx, int status, const uint8_t *data, size_t len, bool end) {
    s_events.push_back({ctx, status, std::string(reinterpret_cast<const char *>(data ? data : (const uint8_t *)""), len), end});
}

static std::vector<std::string> s_heads;   // "name=value", with how many events came before it
static void on_header(void *ctx, const char *name, size_t nl, const char *value, size_t vl) {
    (void)ctx;
    s_heads.push_back(std::string(name, nl) + "=" + std::string(value, vl) + "@" + std::to_string(s_events.size()));
}

static void pump_all() {
    for (int i = 0; i < 32; i++) {
        bool did = false;
        assert(req_pump_tx(nullptr, *noise_session, svc_scratch, env_scratch, ws_buf, &did));
        if (!did) return;
    }
}

static void respond(int64_t id, int status, const char *body, bool end) {
    DecodedServiceFrame f;
    f.stream_id = id;
    f.kind = ServiceFrameKind::Response;
    f.response.status = status;
    f.response.body = ConstByteSpan(reinterpret_cast<const uint8_t *>(body), strlen(body));
    f.response.end_body = end;
    assert(req_on_frame(f));
}

static void chunk(int64_t id, const char *body, bool end) {
    DecodedServiceFrame f;
    f.stream_id = id;
    f.kind = ServiceFrameKind::BodyChunk;
    f.body_chunk.data = ConstByteSpan(reinterpret_cast<const uint8_t *>(body), strlen(body));
    f.body_chunk.end_body = end;
    assert(req_on_frame(f));
}

static void reset_frame(int64_t id) {
    DecodedServiceFrame f;
    f.stream_id = id;
    f.kind = ServiceFrameKind::Reset;
    assert(req_on_frame(f));
}

static void fresh() {
    reset_noise_session();
    s_wire.clear();
    s_sent.clear();
    s_events.clear();
    s_connected = true;
    s_headroom = true;
    s_req_too_large = false;
}

int main() {
    int a = 1, b = 2, c = 3, d = 4;
    // No memory for the queue's lock: no queue either, every request refused, and nothing takes a lock that doesn't
    // exist (the fake aborts on a NULL one).
    s_connected = true;
    s_mutex_fail = true;
    req_init();
    assert(!s_req_q && !s_req_put_lock);
    assert(noise_ctrl_req_open("GET", "/chat/history", nullptr, true, on_event, &a) == 0);
    assert(!noise_ctrl_req_send(REQ_STREAM_BASE, "x", 1, true, 0));
    noise_ctrl_req_cancel(REQ_STREAM_BASE);
    s_mutex_fail = false;
    req_init();
    assert(s_req_q && s_req_put_lock);

    // The lock's wait is inside the caller's time, at least REQ_LOCK_FLOOR_TICKS: held by another task for good, a
    // send with wait 0 gives up after the floor (2 ms), a cancel (100 ms) after its 100 ms, and nothing is queued.
    {
        int64_t r0 = noise_ctrl_req_open("GET", "/chat/history", nullptr, true, on_event, &a);
        assert(r0 >= REQ_STREAM_BASE && uxQueueMessagesWaiting(s_req_q) == 1);
        s_lock_other = true;
        int64_t t0 = s_now;
        assert(!noise_ctrl_req_send(r0, "x", 1, true, 0) && s_now - t0 == REQ_LOCK_FLOOR_TICKS * 1000);
        t0 = s_now;
        assert(noise_ctrl_req_open("GET", "/x", nullptr, true, on_event, &a) == 0 && s_now - t0 == REQ_LOCK_FLOOR_TICKS * 1000);
        t0 = s_now;
        noise_ctrl_req_cancel(r0);
        assert(s_now - t0 <= 101000 && uxQueueMessagesWaiting(s_req_q) == 1);
        s_lock_other = false;
        // Held only briefly (a take or a pass, here 1 ms) with room in the queue: a send and an open with wait 0 get in,
        // as with main's plain xQueueSend(..., 0).
        s_lock_busy_us = 1000;
        assert(noise_ctrl_req_send(r0, "y", 1, true, 0) && uxQueueMessagesWaiting(s_req_q) == 2);
        s_lock_busy_us = 1000;
        int64_t r1 = noise_ctrl_req_open("GET", "/z", nullptr, true, on_event, &a);
        assert(r1 >= REQ_STREAM_BASE && uxQueueMessagesWaiting(s_req_q) == 3);
        // A full queue with wait 0 refuses at once, the lock free (no wait beyond the take).
        while (uxQueueMessagesWaiting(s_req_q) < REQ_QUEUE_LEN) assert(noise_ctrl_req_send(r0, "f", 1, false, 0));
        t0 = s_now;
        assert(!noise_ctrl_req_send(r0, "g", 1, true, 0) && s_now == t0);
        req_op op;
        while (req_take(&op)) req_drop(op);
        assert(s_req_queued_bytes == 0);
    }

    // GET /chat/history: one request, the head and a later chunk, then done.
    fresh();
    int64_t h = noise_ctrl_req_open("GET", "/chat/history?limit=20", nullptr, true, on_event, &a);
    assert(h >= REQ_STREAM_BASE);
    pump_all();
    assert(s_wire.find("/chat/history?limit=20") != std::string::npos);
    assert(s_wire.find("GET") != std::string::npos);
    respond(h, 200, "{\"messages\":[", false);
    chunk(h, "]}", true);
    assert(s_events.size() == 2 && s_events[0].status == 200 && !s_events[0].end);
    assert(s_events[1].status == 0 && s_events[1].data == "]}" && s_events[1].end);
    chunk(h, "late", true);   // the stream is done: dropped
    assert(s_events.size() == 2);
    assert(!req_find(h));

    // POST /fs/upload (a gadget's file write) with a multipart body sent after the open, and a header.
    fresh();
    const char *headers[] = {"content-type", "multipart/form-data; boundary=mgb", nullptr};
    int64_t r = noise_ctrl_req_open("POST", "/fs/upload", headers, false, on_event, &b);
    assert(r > h);
    const char *body = "--mgb\r\ncontent-disposition: form-data; name=\"path\"\r\n\r\nnotes/today.md\r\n"
                       "--mgb\r\ncontent-disposition: form-data; name=\"file\"; filename=\"today.md\"\r\n\r\nhi\r\n"
                       "--mgb--\r\n";
    assert(noise_ctrl_req_send(r, body, strlen(body), true, 0));
    pump_all();
    assert(s_wire.find("/fs/upload") != std::string::npos);
    assert(s_wire.find("multipart/form-data; boundary=mgb") != std::string::npos);
    assert(s_wire.find(body) != std::string::npos);
    respond(r, 404, "{\"error\":\"not found\"}", true);
    assert(s_events.size() == 1 && s_events[0].ctx == &b && s_events[0].status == 404 && s_events[0].end);

    // A server reset ends the request with -1; a cancel resets it and drops later frames.
    fresh();
    const char *range[] = {"range", "bytes=0-4095", nullptr};
    int64_t x = noise_ctrl_req_open("GET", "/fs/raw/notes/today.md", range, true, on_event, &a);
    int64_t y = noise_ctrl_req_open("GET", "/chat/history", nullptr, true, on_event, &b);
    pump_all();
    reset_frame(x);
    assert(s_events.size() == 1 && s_events[0].ctx == &a && s_events[0].status == -1 && s_events[0].end);
    noise_ctrl_req_cancel(y);
    size_t wire_before = s_wire.size();
    pump_all();
    assert(s_wire.size() > wire_before);   // the reset went out
    respond(y, 200, "{}", true);
    assert(s_events.size() == 1);   // nothing for the cancelled one

    // At most 3 at once: a 4th is refused with -1, and the first 3 keep going.
    fresh();
    int64_t ids[4];
    void *ctxs[4] = {&a, &b, &c, &d};
    for (int i = 0; i < 4; i++) {
        ids[i] = noise_ctrl_req_open("GET", "/chat/history", nullptr, true, on_event, ctxs[i]);
        assert(ids[i]);
    }
    pump_all();
    assert(s_events.size() == 1 && s_events[0].ctx == &d && s_events[0].status == -1);
    for (int i = 0; i < 3; i++) respond(ids[i], 200, "{}", true);
    assert(s_events.size() == 4);

    // The session ending fails every request, open or still queued; a frame
    // too large reports NOISE_CTRL_REQ_TOO_LARGE.
    fresh();
    int64_t o = noise_ctrl_req_open("GET", "/chat/history", nullptr, true, on_event, &a);
    pump_all();
    s_headroom = false;   // this one stays queued
    int64_t q = noise_ctrl_req_open("GET", "/chat/history", nullptr, true, on_event, &b);
    pump_all();
    assert(o && q && s_events.empty());
    s_req_too_large = true;
    req_end_all();
    assert(s_events.size() == 2);
    for (auto &e : s_events) assert(e.end && (e.ctx == &b ? e.status == -1 : e.status == NOISE_CTRL_REQ_TOO_LARGE));

    // Refusals at the API: down, bad arguments, odd or too many headers, and
    // sends or cancels for ids that aren't requests.
    fresh();
    s_connected = false;
    assert(!noise_ctrl_req_open("GET", "/chat/history", nullptr, true, on_event, &a));
    s_connected = true;
    assert(!noise_ctrl_req_open(nullptr, "/chat/history", nullptr, true, on_event, &a));
    assert(!noise_ctrl_req_open("GET", "/chat/history", nullptr, true, nullptr, &a));
    const char *odd[] = {"x-a", nullptr};
    assert(!noise_ctrl_req_open("GET", "/chat/history", odd, true, on_event, &a));
    const char *many[] = {"a", "1", "b", "2", "c", "3", "d", "4", "e", "5", "f", "6", "g", "7", nullptr};
    assert(!noise_ctrl_req_open("GET", "/chat/history", many, true, on_event, &a));
    assert(!noise_ctrl_req_send(1, "x", 1, true, 0));   // Link's own streams are below REQ_STREAM_BASE
    noise_ctrl_req_cancel(1);
    assert(uxQueueMessagesWaiting(s_req_q) == 0);
    // Frames on Link's own streams aren't the request API's.
    DecodedServiceFrame link_frame;
    link_frame.stream_id = 1;
    link_frame.kind = ServiceFrameKind::Response;
    assert(!req_on_frame(link_frame));

    // Queued body bytes are bounded (16 KB with PSRAM): a send past it waits,
    // then fails, and the request carries on once the queue drains.
    fresh();
    int64_t w = noise_ctrl_req_open("POST", "/fs/upload", nullptr, false, on_event, &a);
    pump_all();
    s_headroom = false;
    static char big[REQ_QUEUE_BYTES + 1];
    memset(big, 'x', sizeof(big));
    assert(noise_ctrl_req_send(w, big, 8192, false, 0));
    assert(noise_ctrl_req_send(w, big, 8192, false, 0));
    assert(!noise_ctrl_req_send(w, big, 2, false, 50));
    s_headroom = true;
    pump_all();
    assert(s_events.empty());
    assert(noise_ctrl_req_send(w, big, 2, true, 0));
    pump_all();
    respond(w, 200, "{\"ok\":true}", true);
    assert(s_events.size() == 1 && s_events[0].status == 200);

    // One send larger than the outbound scratch can't be framed: that request
    // ends with -1 (callers send in pieces of at most 8 KB), the session doesn't.
    fresh();
    int64_t v = noise_ctrl_req_open("POST", "/fs/upload", nullptr, false, on_event, &a);
    int64_t u = noise_ctrl_req_open("GET", "/chat/history", nullptr, true, on_event, &b);
    pump_all();
    assert(noise_ctrl_req_send(v, big, OUT_SVC_SCRATCH, true, 0));
    pump_all();
    assert(s_events.size() == 1 && s_events[0].ctx == &a && s_events[0].status == -1);
    respond(u, 200, "{}", true);
    assert(s_events.size() == 2 && s_events[1].ctx == &b && s_events[1].status == 200);

    // A session that can no longer send: the open fails, and only that request ends.
    fresh();
    poison_noise_session();
    int64_t z = noise_ctrl_req_open("GET", "/chat/history", nullptr, true, on_event, &a);
    pump_all();
    assert(z && s_events.size() == 1 && s_events[0].status == -1 && s_events[0].end);

    // A Gadget API request names ServiceType::Gadget on its open, its body and
    // its cancel's reset; a daemon request beside it keeps the daemon.
    fresh();
    int64_t g = noise_ctrl_req_open_gadget_api("GET", "/api/gadget/identity/events", nullptr, false, on_event, &a);
    int64_t dmn = noise_ctrl_req_open("GET", "/chat/history", nullptr, true, on_event, &b);
    assert(g >= REQ_STREAM_BASE && dmn > g);
    assert(noise_ctrl_req_send(g, "{}", 2, false, 0));
    pump_all();
    noise_ctrl_req_cancel(g);
    pump_all();
    int gadget_frames = 0, daemon_frames = 0;
    bool reset = false;
    for (const sent_frame &f : s_sent) {
        if (f.stream == g) {
            assert(f.service == ServiceType::Gadget);
            gadget_frames++;
            reset = reset || f.kind == ServiceFrameKind::Reset;
        } else if (f.stream == dmn) {
            assert(f.service == ServiceType::Daemon);
            daemon_frames++;
        }
    }
    assert(gadget_frames == 3 && reset && daemon_frames == 1);

    // noise_ctrl_req_open_gadget_api_hdr: on the Gadget API too, and the response head's
    // headers reach hdr_cb, before cb gets its status (avatar sync's ETag).
    fresh();
    s_heads.clear();
    const char *validators[] = {"Range", "bytes=0-4095", "If-None-Match", "\"3ec90-1\"", nullptr};
    int64_t t = noise_ctrl_req_open_gadget_api_hdr("GET", "/api/gadget/identity/avatar?variant=base", validators, true,
                                                   on_event, on_header, &a);
    pump_all();
    bool opened = false;
    for (const sent_frame &f : s_sent) {
        if (f.stream == t) {
            assert(f.service == ServiceType::Gadget);
            opened = true;
        }
    }
    assert(opened);
    {
        HeaderView head[] = {{StringView("ETag"), StringView("\"3ec90-1\"")}, {StringView("Content-Length"), StringView("0")}};
        DecodedServiceFrame f;
        f.stream_id = t;
        f.kind = ServiceFrameKind::Response;
        f.response.status = 304;
        f.response.headers = Span<const HeaderView>(head, 2);
        f.response.end_body = true;
        assert(req_on_frame(f));
    }
    assert(s_heads.size() == 2 && s_heads[0] == "ETag=\"3ec90-1\"@0" && s_heads[1] == "Content-Length=0@0");
    assert(s_events.size() == 1 && s_events[0].status == 304 && s_events[0].end);

    printf("ok\n");
    return 0;
}
