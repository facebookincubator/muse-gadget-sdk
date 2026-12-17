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

/* Drives the voice session's half of a call's registration (muse_chat_session.cpp, sliced into session.inc by
 * test_muse_call_register_session.py) with a platform that sets the hooks: the stream table, open_stream(),
 * disconnect(), the inbound stream dispatch, on_chat_ack(), the cr_* glue and muse_session_call_register(), against a
 * fake Noise session and a fake Muse. One mode per argument. */

#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <new>
#include <string>
#include <type_traits>
#include <vector>

#include "host_compat.h"
#include "cJSON.h"
#include "muse_call_register.h"
#include "muse_chat.h"
#include "muse_options.h"

#define CONFIG_MUSE_REALTIME_VOICE 1
#define CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER 1
#define CONFIG_MUSE_RESEND_NOTES 0
#define MALLOC_CAP_SPIRAM 0
#define MALLOC_CAP_8BIT 0

/* every check holds in every build of this harness */
#define CHECK(c) ((c) ? (void)0 : (fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #c), abort()))

static bool s_verbose = getenv("MUSE_CR_VERBOSE") != nullptr;
static int64_t s_now = 1000000;
static int64_t now_us() { return s_now; }
[[maybe_unused]] static const char *TAG = "test";
static void log_line(const char *fmt, ...)
{
    if (!s_verbose) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[%8.3f] ", (double)s_now / 1e6);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}
#define ESP_LOGI(tag, ...) log_line(__VA_ARGS__)
#define ESP_LOGW(tag, ...) log_line(__VA_ARGS__)
#define ESP_LOGE(tag, ...) log_line(__VA_ARGS__)

static void *heap_caps_realloc(void *p, size_t n, int) { return realloc(p, n); }
static void heap_caps_free(void *p) { free(p); }
static uint32_t esp_random() { return 0x1234abcd; }
typedef struct esp_tls { int unused; } esp_tls_t;
static void esp_tls_conn_destroy(esp_tls_t *) {}
static constexpr bool kNoNet = true;

/* ---- The Noise session's surface, recorded ---- */

enum class ServiceType { Daemon, Gadget };
struct StringView {
    const char *s = "";
    StringView() = default;
    explicit StringView(const char *v) : s(v) {}
};
struct HeaderView { StringView name, value; };
template <typename T> struct Span {
    T *p = nullptr;
    size_t n = 0;
    Span() = default;
    Span(T *ptr, size_t len) : p(ptr), n(len) {}
};
struct ConstByteSpan {
    const uint8_t *p = nullptr;
    size_t n = 0;
    ConstByteSpan() = default;
    ConstByteSpan(const uint8_t *ptr, size_t len) : p(ptr), n(len) {}
    const uint8_t *data() const { return p; }
    size_t size() const { return n; }
    bool empty() const { return !n; }
};
struct ByteSpan { ByteSpan(uint8_t *, size_t) {} };
struct ApplicationRequestView {
    StringView verb, path;
    Span<const HeaderView> headers;
    ConstByteSpan body;
    bool end_body = false;
};
struct BodyChunkView { ConstByteSpan data; bool end_body; };
enum class ResetCode { Cancelled };
struct ResetView { ResetCode code; StringView reason; };
struct Result {
    bool good;
    bool ok() const { return good; }
    struct { const char *str() const { return "refused"; } } s;
    decltype(s) status() const { return s; }
};

struct Stream { int64_t id; std::string path; std::string bytes; bool reset; };
static int s_conn_serial;          /* connections made so far (the current one's number) */
static int s_refuse_chunk;         /* StartOutboundBodyChunk refuses the Nth call from now (0: never) */
static int s_fail_flush;           /* flush_outbound fails the Nth call from now, part of it written (0: never) */
static int s_fail_flush_unwritten; /* flush_outbound fails the Nth call from now, before writing (0: never) */
static int64_t s_slow_flush_us;    /* the next flush_outbound takes this long */
static int s_flushes;              /* flush_outbound calls that sent */

class ClientSession {
public:
    int serial;
    std::vector<Stream> streams;
    explicit ClientSession(int n) : serial(n) {}
    ~ClientSession() {}
    Stream *find(int64_t id)
    {
        for (auto &s : streams) if (s.id == id) return &s;
        return nullptr;
    }
    Result StartOutboundApplicationRequest(ServiceType, int64_t id, const ApplicationRequestView &req, ByteSpan,
                                           ByteSpan)
    {
        streams.push_back({ id, req.path.s, std::string(), false });
        return { true, {} };
    }
    Result StartOutboundBodyChunk(ServiceType, int64_t id, const BodyChunkView &chunk, ByteSpan, ByteSpan)
    {
        if (s_refuse_chunk && !--s_refuse_chunk) return { false, {} };
        Stream *s = find(id);
        CHECK(s && !s->reset);
        s->bytes.append(reinterpret_cast<const char *>(chunk.data.data()), chunk.data.size());
        return { true, {} };
    }
    Result StartOutboundReset(ServiceType, int64_t id, const ResetView &, ByteSpan, ByteSpan)
    {
        Stream *s = find(id);
        CHECK(s);
        s->reset = true;
        return { true, {} };
    }
};
class PsaCryptoBackend { public: ~PsaCryptoBackend() {} };

struct conn_t {
    esp_tls_t *tls;
    PsaCryptoBackend *crypto;
    ClientSession *session;
    uint8_t *ws, *rx, *tf, *sr, *svc, *env;
    int64_t next_id;
    int64_t sub_id;
    int64_t last_rx_us, last_ping_us, last_use_us;
};
static conn_t s_conn;
static bool s_connected;
static struct { char vm_id[48]; } s_vm = { "vm-test" };
static char s_host[64] = "muse.example.test";   /* the session's server */

static bool flush_outbound(conn_t *, bool *wrote = nullptr)
{
    s_now += s_slow_flush_us;
    s_slow_flush_us = 0;
    if (s_fail_flush_unwritten && !--s_fail_flush_unwritten) return false;
    if (wrote) *wrote = true;
    if (s_fail_flush && !--s_fail_flush) return false;
    s_flushes++;
    return true;
}

/* ---- What the sliced code calls besides ---- */

struct turn_t {
    int tts_msg;
    int64_t chat_id;
    char user_ids[2][80];
    bool acked;
    int note_status;
};
static turn_t s_turn;
enum mark_t { M_ACK };
static void mark(mark_t) {}
static void emit(muse_hatch_ev_t, const char *) {}
static int s_fails;
static void turn_fail(const char *) { s_fails++; }
static bool s_option_sending;
static muse_options_t s_option_a, s_option_b;
static muse_options_t *s_option_send = &s_option_a, *s_option_save = &s_option_b;
static int64_t s_option_state_us;
void muse_options_disconnected(void) {}
void muse_options_result(uint32_t, muse_options_status_t, bool, const char *) {}
cJSON *muse_options_state_body(const muse_options_t *, const char *) { return nullptr; }
bool muse_options_state_response(const muse_options_t *, const cJSON *) { return false; }
enum muse_presence_t { MUSE_PRESENCE_UNKNOWN };
static void muse_state_set_presence(muse_presence_t, const char *) {}
static bool s_busy;   /* a call (or a start not placed yet) */
static bool muse_voice_call_busy() { return s_busy; }
static void muse_voice_call_disconnected() {}
static void muse_voice_call_data(int64_t, const uint8_t *, size_t) {}
static void muse_voice_call_stream_end(int64_t, bool, int) {}
static size_t muse_settings_device_token_len() { return 0; }
static void on_event(cJSON *) {}
static void on_dictation_line(cJSON *) {}
static void on_dictation_end(bool) {}
static void tts_data(const uint8_t *, size_t) {}

static int s_connect_fails;      /* connection attempts that fail from now */
static int64_t s_connect_us;     /* how long a new connection takes */
static bool s_probe_replaces;    /* the next check of a quiet connection finds it gone and makes a new one */
static int s_attempts;           /* connection attempts */
static void disconnect(const char *why);
static void drop_connection(const char *why);   /* (the task's: below) */

/* The connection (what ensure_connected() does here: a new fake session, its buffers, after its probe). */
static bool ensure_connected()
{
    if (s_connected && s_probe_replaces) {
        s_probe_replaces = false;
        disconnect("test: no answer to a ping");
    }
    if (s_connected) return true;
    s_attempts++;
    s_now += s_connect_us;
    if (s_connect_fails) {
        s_connect_fails--;
        return false;
    }
    void *mem = malloc(sizeof(ClientSession));
    s_conn = conn_t{};
    s_conn.session = new (mem) ClientSession(++s_conn_serial);
    uint8_t **bufs[] = { &s_conn.ws, &s_conn.rx, &s_conn.tf, &s_conn.sr, &s_conn.svc, &s_conn.env };
    for (uint8_t **b : bufs) *b = static_cast<uint8_t *>(malloc(16));
    s_conn.next_id = 1;
    s_connected = true;
    return true;
}

#include "session_head.inc"   /* constants, kind_t, stream_t */

static void tts_end(stream_t *, bool) {}
/* The ack's ids (the session's take_ack also judges the replies held before it, which this harness has none of). */
static void take_ack(cJSON *obj)
{
    const char *keys[] = { "message_id", "reply_to_message_id" };
    for (int k = 0; k < 2; k++) {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(obj, keys[k]));
        if (id) strlcpy(s_turn.user_ids[k], id, sizeof(s_turn.user_ids[k]));
    }
    s_turn.acked = true;
}

#include "session.inc"        /* the streams, open_stream(), disconnect(), dispatch, on_chat_ack(), cr_*, register */

static int s_drops;
static void drop_connection(const char *why)
{
    s_drops++;
    log_line("drop: %s", why);
    disconnect(why);
}

/* cr_poll() as the task runs it: false drops the connection. (Builds against a cr_poll() that returns nothing too,
 * so these cases run on the code before.) */
template <typename F> static void task_cr_poll(F poll)
{
    if constexpr (std::is_void_v<decltype(poll())>) {
        poll();
    } else if (!poll()) {
        drop_connection("call control send failed");
    }
}

/* ---- A fake platform: Link's own session, its link.register, and one command (test.echo) ---- */

static struct {
    int registers;           /* message() calls */
    int invokes;             /* commands run */
    bool link_up = true;     /* Link's own session can register */
    bool link_answers;       /* Link's link.register is answered as soon as it's asked */
    int asks;                /* hand_back() calls */
    unsigned issued, answered;
    unsigned link_regs;      /* Link's own answered registrations */
    int forwarded;           /* answers Link's session sent */
    std::deque<std::string> later;
} P;

static char *p_message(const char *host, const char *vm_id, char id[MUSE_CR_ID_MAX])
{
    CHECK(!strcmp(host, "muse.example.test") && !strcmp(vm_id, "vm-test"));   /* the session's server and VM */
    snprintf(id, MUSE_CR_ID_MAX, "reg-%d", ++P.registers);
    std::string json = std::string("{\"type\":\"req\",\"id\":\"") + id +
                       "\",\"method\":\"link.register\",\"params\":{\"node_id\":\"gadget-abc123\","
                       "\"commands\":{\"test.echo\":{}}}}";
    return strdup(json.c_str());
}

static char *p_invoke(const char *json, size_t len)
{
    cJSON *m = cJSON_ParseWithLength(json, len);
    CHECK(m);
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(m, "id"));
    CHECK(id && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(m, "command")), "test.echo"));
    const cJSON *n = cJSON_GetObjectItem(cJSON_GetObjectItem(m, "params"), "size");
    int size = cJSON_IsNumber(n) ? n->valueint : 0;
    P.invokes++;
    std::string text(size > 0 ? (size_t)size : 4, 'e');
    std::string out = std::string("{\"method\":\"link.result\",\"id\":\"") + id +
                      "\",\"ok\":true,\"payload\":{\"text\":\"" + text + "\"}}";
    cJSON_Delete(m);
    return strdup(out.c_str());
}

static char *p_later(void)
{
    if (P.later.empty()) return nullptr;
    char *out = strdup(P.later.front().c_str());
    P.later.pop_front();
    return out;
}

static bool p_hand_back(unsigned *seq)
{
    P.asks++;
    if (!P.link_up) return false;
    *seq = ++P.issued;
    if (P.link_answers) {
        P.answered = P.issued;
        P.link_regs++;
    }
    return true;
}

static bool p_handed_back(unsigned seq) { return seq <= P.answered; }

static bool p_forward(const char *json)
{
    CHECK(strstr(json, "\"method\":\"link.result\""));
    if (!P.link_up) return false;
    P.forwarded++;
    return true;
}

static unsigned p_link_registrations(void) { return P.link_regs; }

static const muse_call_register_platform_t s_platform = {
    p_message, p_invoke, p_later, p_hand_back, p_handed_back, p_forward, p_link_registrations,
};

/* Link answers its outstanding link.register now. */
static void link_answers()
{
    if (P.answered != P.issued) P.link_regs++;
    P.answered = P.issued;
}

/* ---- The call side and Muse ---- */

static uint32_t s_gen;       /* the start waiting to be placed (0 none) */
static int64_t s_started, s_placed_at;
static bool s_placed;
static int s_drops_at_place, s_registers_at_place;
static bool s_reached;       /* placing it reached Muse: the call's own connect (begin_call()) succeeded */
static std::deque<std::string> s_inbound;   /* control-stream bytes from Muse, delivered on the next pass */

static void start_call(uint32_t gen)
{
    s_busy = true;
    s_gen = gen;
    s_placed = false;
    s_started = now_us();
}

static void end_call()
{
    s_busy = false;
    s_gen = 0;
}

/* The connection's latest control stream. */
static Stream *control(ClientSession *c = nullptr)
{
    if (!c) c = s_conn.session;
    if (!c) return nullptr;
    for (auto s = c->streams.rbegin(); s != c->streams.rend(); ++s) if (s->path == "/api/gadget/control") return &*s;
    return nullptr;
}

/* The control messages the device sent on that stream. */
static std::vector<std::string> sent(Stream *s)
{
    std::vector<std::string> out;
    if (!s) return out;
    const std::string &b = s->bytes;
    size_t off = 0;
    while (b.size() - off >= 4) {
        const uint8_t *p = reinterpret_cast<const uint8_t *>(b.data() + off);
        size_t n = (size_t)p[0] | (size_t)p[1] << 8 | (size_t)p[2] << 16 | (size_t)p[3] << 24;
        if (b.size() - off - 4 < n) break;
        out.push_back(b.substr(off + 4, n));
        off += 4 + n;
    }
    return out;
}

static int count(Stream *s, const char *what)
{
    int n = 0;
    for (auto &m : sent(s)) n += m.find(what) != std::string::npos;
    return n;
}

static std::string framed(const std::string &json)
{
    std::string out(4, '\0');
    out[0] = (char)(json.size() & 0xff), out[1] = (char)((json.size() >> 8) & 0xff);
    out[2] = (char)((json.size() >> 16) & 0xff), out[3] = (char)((json.size() >> 24) & 0xff);
    return out + json;
}

static void muse_says(const std::string &bytes) { s_inbound.push_back(bytes); }
static std::string accept_of(int reg, const char *extra = "")
{
    return "{\"type\":\"res\",\"id\":\"reg-" + std::to_string(reg) +
           "\",\"result\":{\"status\":\"registered\",\"node_id\":\"gadget-abc123\"}" + extra + "}";
}

static stream_t *control_slot()
{
    Stream *c = control();
    return c ? find_stream(c->id) : nullptr;
}

/* One pass of the session task: the call side (muse_voice_call_poll() asks muse_session_call_register() for a start
 * not placed yet), Link taking the node back, then, connected, Muse's bytes (poll_socket()) and cr_poll(). */
static void pass(int64_t ms)
{
    s_now += ms * 1000;
    if (s_gen && !s_placed && !muse_session_call_register(s_gen)) {
        s_placed = true;
        s_placed_at = now_us();
        s_drops_at_place = s_drops;
        s_registers_at_place = P.registers;
        s_reached = muse_session_call_connect();   /* as begin_call() does first */
        log_line("call %u placed after %lld ms", s_gen, (long long)((s_placed_at - s_started) / 1000));
    }
    cr_handback_poll();
    if (!s_connected) return;
    while (!s_inbound.empty()) {
        std::string bytes = s_inbound.front();
        s_inbound.pop_front();
        stream_t *s = control_slot();
        if (s) stream_data(s, ConstByteSpan(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()));
    }
    task_cr_poll(cr_poll);
}

static void run(int64_t ms, int64_t step = 10)
{
    for (int64_t t = 0; t < ms; t += step) pass(step);
}

static void setup()
{
    for (auto &s : s_streams) {
        s.line = static_cast<char *>(malloc(NDJSON_LINE_MAX));   /* as muse_hatch_start() does, once */
        s.cap = NDJSON_LINE_MAX;
    }
    muse_call_register_set_platform(&s_platform);
}

static void lines_whole()
{
    for (auto &s : s_streams) CHECK(s.line && s.cap == NDJSON_LINE_MAX);
}

/* A call that registers and is accepted, then ends; Link takes the node back and the stream closes. */
static void whole_call(uint32_t gen)
{
    int before = P.registers;
    start_call(gen);
    pass(10);
    CHECK(P.registers == before + 1 && !s_placed);
    muse_says(framed(accept_of(P.registers)));
    pass(10);
    pass(10);
    CHECK(s_placed);
    end_call();
    P.link_answers = true;
    run(1000);
    P.link_answers = false;
    CHECK(control() && control()->reset && !control_slot());
}

/* ---- Modes ---- */

/* A platform that sets the hooks: the call registers on its own connection before it's placed, a command that
 * comes there is answered there once, and when the call ends Link takes the node back before the stream closes. */
static void hooks()
{
    start_call(1);
    pass(10);
    Stream *c = control();
    CHECK(c && count(c, "\"method\":\"link.register\"") == 1 && !s_placed);
    pass(500);
    CHECK(!s_placed);   /* waiting for the answer */
    muse_says(framed(accept_of(1)));
    pass(10);
    pass(10);
    CHECK(s_placed && s_placed_at - s_started < MUSE_CR_REGISTER_WAIT_US);
    muse_says(framed("{\"type\":\"req\",\"id\":\"i1\",\"method\":\"link.invoke\",\"command\":\"test.echo\"}"));
    pass(10);
    CHECK(P.invokes == 1 && count(c, "\"method\":\"link.result\",\"id\":\"i1\"") == 1 && !P.forwarded);
    end_call();
    pass(10);
    CHECK(P.asks == 1 && !c->reset);   /* Link asked to take it back: the stream stays until it has */
    link_answers();
    pass(10);
    CHECK(!c->reset);   /* a command already on its way is still answered here */
    run(MUSE_CR_LINGER_US / 1000 + 20);
    CHECK(c->reset && !control_slot() && P.asks == 1 && !s_drops);
}

/* A chat turn after a call: the stream it takes is the control stream's slot, and its reply (non-empty, then
 * empty) lands in that slot's own line buffer. */
static void slot_reuse()
{
    whole_call(1);
    lines_whole();
    for (int empty = 0; empty < 2; empty++) {
        int64_t id = open_stream(K_CHAT, "POST", "/chat/stream", "application/json", "application/json", "{}", true);
        stream_t *s = find_stream(id);
        CHECK(id && s == &s_streams[0]);   /* (the control stream had slot 0) */
        memset(s_turn.user_ids, 0, sizeof(s_turn.user_ids));
        if (!empty) {
            const char *reply = "{\"result\":{\"message_id\":\"m1\"}}";
            stream_data(s, ConstByteSpan(reinterpret_cast<const uint8_t *>(reply), strlen(reply)));
        }
        CHECK(stream_end(s, true));
        CHECK(s_turn.acked && !strcmp(s_turn.user_ids[0], empty ? "" : "m1") && !s_fails);
    }
    lines_whole();
}

/* A late acceptance while Link takes the node back, then Link goes down: the stream closes, never from inside the
 * read, and nothing after the acceptance in the same bytes is read. */
static void late_accept(bool more)
{
    start_call(1);
    pass(10);
    Stream *c = control();
    CHECK(c && P.registers == 1);
    end_call();   /* before Muse answered */
    pass(10);
    CHECK(P.asks == 1);   /* Link asked to take it back */
    P.link_up = false;
    std::string bytes = framed(accept_of(1));
    if (more) {
        bytes += framed("{\"type\":\"req\",\"id\":\"i9\",\"method\":\"link.invoke\",\"command\":\"test.echo\"}");
        bytes += framed("{\"event\":\"something\"}");
    }
    muse_says(bytes);
    pass(10);
    CHECK(c->reset && !control_slot());
    CHECK(!P.invokes && !count(c, "link.result") && !P.forwarded);
    run(4000);
    CHECK(P.asks == 2 && !s_drops);   /* (once more for the late registration: Link was down) */
    lines_whole();
}

/* "error": null or false on the answer is an acceptance, as Link reads its own: at the call's end Link takes the
 * node back; a real error is a refusal, and then there is nothing to take back. */
static void error_null()
{
    const char *extras[] = { ",\"error\":null", ",\"error\":false", ",\"error\":{\"code\":\"not_allowed\"}" };
    for (int i = 0; i < 3; i++) {
        int asks = P.asks;
        start_call(i + 1);
        pass(10);
        muse_says(framed(accept_of(P.registers, extras[i])));
        pass(10);
        pass(10);
        CHECK(s_placed);
        end_call();
        P.link_answers = true;
        run(1000);
        P.link_answers = false;
        CHECK(P.asks == asks + (i < 2 ? 1 : 0));
        CHECK(control() && control()->reset);
    }
}

/* The connection drops while the call waits for its answer: the call registers again on the new connection, and
 * waits no longer in all than the bound. */
static void reconnect()
{
    P.link_answers = true;
    start_call(1);
    pass(10);
    CHECK(s_conn_serial == 1 && count(control(), "\"method\":\"link.register\"") == 1);
    pass(300);
    drop_connection("test: the network went");
    pass(10);
    CHECK(s_connected && s_conn_serial == 2 && !s_placed);
    Stream *c = control();
    CHECK(c && count(c, "\"method\":\"link.register\"") == 1);
    run(MUSE_CR_REGISTER_WAIT_US / 1000);
    CHECK(s_placed && s_placed_at - s_started <= MUSE_CR_REGISTER_WAIT_US + 20000);
}

/* A call that starts while Link still takes the last call's commands back (Link slow to answer) registers at once,
 * and waits no more than the bound for its answer. */
static void back_to_back()
{
    start_call(1);
    pass(10);
    muse_says(framed(accept_of(1)));
    pass(10);
    pass(10);
    CHECK(s_placed);
    end_call();
    pass(10);
    CHECK(P.asks == 1);   /* Link asked, not answering */
    start_call(2);
    pass(10);
    CHECK(P.registers == 2);   /* at once, not after Link's answer */
    run(3 * MUSE_CR_REGISTER_WAIT_US / 1000);
    CHECK(s_placed && s_placed_at - s_started <= MUSE_CR_REGISTER_WAIT_US + 20000);
    CHECK(P.asks == 1);   /* Link isn't asked again to take the node from the new call */
    /* Link's registration answered after this call's: the call registers again, once */
    int regs = P.registers;
    muse_says(framed(accept_of(2)));
    pass(10);
    link_answers();
    pass(10);
    pass(10);
    CHECK(P.registers == regs + 1);
    run(2000);
    CHECK(P.registers == regs + 1);
}

/* The same acceptance again, during the call and after it: nothing to this call; Link is asked to take the node
 * back no more than its tries, and the stream closes after them. */
static void duplicates()
{
    start_call(1);
    pass(10);
    std::string again = framed(accept_of(1));
    muse_says(again);
    pass(10);
    pass(10);
    CHECK(s_placed);
    muse_says(again);
    pass(500);
    end_call();
    pass(10);
    CHECK(P.asks == 1);
    for (int i = 0; i < 6; i++) {
        muse_says(again);
        pass(500);
    }
    run(1000);
    CHECK(P.asks <= MUSE_CR_HANDBACK_TRIES && control()->reset && !control_slot());
}

/* Muse refuses the control stream while the call waits: the call is placed at once, not held on Link taking the
 * node back. */
static void refused_stream()
{
    start_call(1);
    pass(10);
    pass(100);
    stream_t *s = control_slot();
    CHECK(s && !s_placed);
    CHECK(stream_end(s, false));
    pass(10);
    pass(10);
    CHECK(s_placed && s_placed_at - s_started < 200000);
}

/* A command's answer that fails part way on the call's stream goes nowhere else (Muse may have part of it): the
 * stream is no use and the connection, whose send failed, is dropped. One that fails before any of it went goes
 * through Link's session. */
static void partial_send()
{
    start_call(1);
    pass(10);
    muse_says(framed(accept_of(1)));
    pass(10);
    pass(10);
    CHECK(s_placed);
    /* none of it went: the first chunk refused */
    Stream *c = control();
    s_refuse_chunk = 1;
    muse_says(framed("{\"type\":\"req\",\"id\":\"i1\",\"method\":\"link.invoke\",\"command\":\"test.echo\"}"));
    pass(10);
    CHECK(P.invokes == 1 && P.forwarded == 1 && !count(c, "link.result") && !s_drops && !c->reset);
    /* part of it went: a result of two chunks whose second send fails */
    s_fail_flush = 2;
    muse_says(framed("{\"type\":\"req\",\"id\":\"i2\",\"method\":\"link.invoke\",\"command\":\"test.echo\","
                     "\"params\":{\"size\":12000}}"));
    pass(10);
    pass(10);
    CHECK(P.invokes == 2 && P.forwarded == 1 && s_drops == 1 && !s_connected);
    lines_whole();
}

/* Link answers the last call's hand-back after this call's acceptance but before it's placed: the call registers
 * again, and is placed only once that's answered too. */
static void handback_before_placing()
{
    start_call(1);
    pass(10);
    muse_says(framed(accept_of(1)));
    pass(10);
    pass(10);
    end_call();
    pass(10);
    CHECK(P.asks == 1);   /* Link asked, not answering yet */
    start_call(2);
    pass(10);
    CHECK(P.registers == 2 && !s_placed);
    muse_says(framed(accept_of(2)));
    pass(10);   /* accepted ... */
    link_answers();   /* ... then Link's own registration answered, before the call is placed */
    pass(10);
    CHECK(P.registers == 3 && !s_placed);
    muse_says(framed(accept_of(3)));
    pass(10);
    pass(10);
    CHECK(s_placed && s_registers_at_place == 3 && s_placed_at - s_started <= MUSE_CR_REGISTER_WAIT_US);
}

/* A connection that takes longer than the wait: the call still waits for the answer from its link.register, and a
 * quiet connection that turns out gone sends one link.register, on the new one. */
static void slow_connect()
{
    s_connect_us = 2 * MUSE_CR_REGISTER_WAIT_US;
    start_call(1);
    pass(10);
    CHECK(P.registers == 1 && !s_placed);   /* waiting, though the connect took longer than the wait */
    pass(MUSE_CR_REGISTER_WAIT_US / 2000);
    CHECK(!s_placed);
    muse_says(framed(accept_of(1)));
    pass(10);
    pass(10);
    CHECK(s_placed && s_reached);
    end_call();
    P.link_answers = true;
    run(1000);
    P.link_answers = false;
    s_connect_us = 0;
    s_probe_replaces = true;
    int conn = s_conn_serial;
    start_call(2);
    pass(10);
    pass(10);
    CHECK(s_conn_serial == conn + 1 && count(control(), "\"method\":\"link.register\"") == 1 && P.registers == 2);
}

/* Muse can't be reached: the call is placed without registering, and placing it doesn't try to connect again. */
static void unreachable()
{
    s_connect_fails = 2;
    start_call(1);
    pass(10);
    CHECK(s_placed && !s_reached && s_attempts == 1 && !P.registers);
}

/* The link.register's send fails part way: the connection is dropped and the call registers on the next one;
 * when the next pass comes after the wait, the connection is still dropped before the call is placed. */
static void register_send_fails(bool late)
{
    s_fail_flush = 2;   /* (the control stream's open, then the link.register) */
    start_call(1);
    pass(10);
    CHECK(P.registers == 1 && !s_placed && s_conn_serial == 1);
    pass(late ? 2 * MUSE_CR_REGISTER_WAIT_US / 1000 : 10);
    CHECK(s_drops == 1);
    if (late) {
        CHECK(s_placed && s_drops_at_place == 1 && P.registers == 1 && s_reached);
        return;
    }
    CHECK(!s_placed && s_conn_serial == 2 && count(control(), "\"method\":\"link.register\"") == 1);
    muse_says(framed(accept_of(2)));
    pass(10);
    pass(10);
    CHECK(s_placed && s_placed_at - s_started <= MUSE_CR_REGISTER_WAIT_US);
}

/* A later result whose send is refused part way (the connection still fine): the stream is no use, so a command
 * that comes on it before it closes is never run, and the result goes nowhere else. */
static void broken_stream()
{
    start_call(1);
    pass(10);
    muse_says(framed(accept_of(1)));
    pass(10);
    pass(10);
    CHECK(s_placed);
    Stream *c = control();
    P.later.push_back("{\"method\":\"link.result\",\"id\":\"l1\",\"ok\":true,\"payload\":{\"text\":\"" +
                      std::string(12000, 'l') + "\"}}");
    s_refuse_chunk = 2;
    pass(10);   /* (cr_poll() sends it: the second chunk refused) */
    CHECK(P.later.empty() && !P.forwarded && !s_drops);
    muse_says(framed("{\"type\":\"req\",\"id\":\"i1\",\"method\":\"link.invoke\",\"command\":\"test.echo\"}"));
    pass(10);
    CHECK(!P.invokes && c->reset && !control_slot() && !s_drops && s_connected);
    lines_whole();
}

/* A call that replaces one still waiting for its answer waits for it from its own start; one that replaces a
 * registered call while Link has registered again registers again and waits for that answer. */
static void replaced()
{
    start_call(1);
    pass(10);
    pass(MUSE_CR_REGISTER_WAIT_US / 1000 - 100);
    CHECK(!s_placed && P.registers == 1);
    start_call(2);   /* (the first, never placed, replaced) */
    pass(10);
    pass(200);
    pass(10);
    pass(10);
    CHECK(!s_placed);   /* past the first's bound, within its own */
    muse_says(framed(accept_of(1)));
    pass(10);
    pass(10);
    CHECK(s_placed && P.registers == 1);
    P.link_regs++;   /* Link registered again (it reconnected) ... */
    start_call(3);   /* ... and a call replaces the registered one */
    pass(10);
    CHECK(!s_placed && P.registers == 2);
    muse_says(framed(accept_of(2)));
    pass(10);
    pass(10);
    CHECK(s_placed && s_registers_at_place == 2);
}

/* The control stream's open is slow to go out: the wait runs from the link.register, so the call still waits for
 * its answer. */
static void slow_open()
{
    s_slow_flush_us = 2 * MUSE_CR_REGISTER_WAIT_US;
    start_call(1);
    pass(10);
    CHECK(P.registers == 1 && !s_placed);
    pass(10);
    CHECK(!s_placed);
    muse_says(framed(accept_of(1)));
    pass(10);
    pass(10);
    CHECK(s_placed);
}

/* A later result whose send fails on the connection: it's dropped in the same pass, before the call's next send. */
static void later_send_fails()
{
    start_call(1);
    pass(10);
    muse_says(framed(accept_of(1)));
    pass(10);
    pass(10);
    CHECK(s_placed);
    P.later.push_back("{\"method\":\"link.result\",\"id\":\"l1\",\"ok\":true}");
    s_fail_flush = 1;
    pass(10);
    CHECK(s_drops == 1 && !s_connected && !P.forwarded);
}

/* Link slow to take the last call's commands back; a new call registers, then its control stream goes: Link is
 * asked afresh (the earlier ask may have been answered before the new call's registration). */
static void stream_lost_during_handback()
{
    start_call(1);
    pass(10);
    muse_says(framed(accept_of(1)));
    pass(10);
    pass(10);
    end_call();
    pass(10);
    CHECK(P.asks == 1);
    start_call(2);
    pass(10);
    muse_says(framed(accept_of(2)));
    pass(10);
    pass(10);
    CHECK(s_placed && P.asks == 1);
    CHECK(stream_end(control_slot(), true));
    CHECK(P.asks == 2);
}

/* The connection drops during the wait and the new one is made only after the wait: the call is placed on it
 * without registering again. */
static void late_reconnect()
{
    start_call(1);
    pass(10);
    pass(MUSE_CR_REGISTER_WAIT_US / 1000 - 400);
    drop_connection("test: the network went");
    s_connect_us = 800000;
    pass(10);
    CHECK(s_placed && s_conn_serial == 2 && P.registers == 1 && !control() && s_connected);
}

/* A command's answer whose send fails before any of it was written: Link's session sends it, and the connection is
 * dropped. */
static void unwritten_send()
{
    start_call(1);
    pass(10);
    muse_says(framed(accept_of(1)));
    pass(10);
    pass(10);
    CHECK(s_placed);
    s_fail_flush_unwritten = 1;
    muse_says(framed("{\"type\":\"req\",\"id\":\"i1\",\"method\":\"link.invoke\",\"command\":\"test.echo\"}"));
    pass(10);
    CHECK(P.invokes == 1 && P.forwarded == 1 && s_drops == 1 && !s_connected);
}

/* A call that ends with its link.register unanswered: Link takes the node back, and when the stream closes after
 * the linger, Link is asked once more (Muse may still take the call's registration after Link's). */
static void unanswered_at_close()
{
    start_call(1);
    pass(10);
    end_call();
    pass(10);
    CHECK(P.asks == 1);
    link_answers();
    pass(10);
    CHECK(!control()->reset);
    run(MUSE_CR_LINGER_US / 1000 + 20);
    CHECK(control()->reset && P.asks == 2);
    link_answers();
    run(3000);
    CHECK(P.asks == 2);
}

/* A call that ends with its link.register unanswered, Link answers the hand-back, and the connection (or the
 * stream) goes during the linger: Link is asked once more. */
static void unanswered_then_gone(bool connection)
{
    start_call(1);
    pass(10);
    end_call();
    pass(10);
    link_answers();
    pass(10);
    CHECK(P.asks == 1 && control_slot());   /* lingering */
    if (connection) {
        drop_connection("test: the network went");
    } else {
        CHECK(stream_end(control_slot(), true));
    }
    CHECK(P.asks == 2);
}

/* A new call starts just as the last call's hand-back is due to ask Link again: it isn't asked again. */
static void takeover_at_retry()
{
    start_call(1);
    pass(10);
    muse_says(framed(accept_of(1)));
    pass(10);
    pass(10);
    end_call();
    pass(10);
    CHECK(P.asks == 1);
    s_now += MUSE_CR_HANDBACK_TRY_US - 10000;
    start_call(2);
    pass(10);   /* (the try is due now) */
    CHECK(P.asks == 1 && P.registers == 2 && control_slot());
}

/* A call ends with its link.register unanswered, Link takes the node back, and a new call registers on the same
 * stream during the linger: Muse takes the first registration late and refuses the second. At the new call's end,
 * Link is asked again (the first may still hold the node). */
static void overlapping_registrations()
{
    start_call(1);
    pass(10);
    end_call();
    pass(10);
    link_answers();
    pass(10);
    CHECK(P.asks == 1 && control_slot());   /* lingering */
    start_call(2);
    pass(10);
    CHECK(P.registers == 2);
    muse_says(framed(accept_of(1)) + framed("{\"type\":\"res\",\"id\":\"reg-2\",\"error\":{\"code\":\"busy\"}}"));
    pass(10);
    pass(10);
    CHECK(s_placed);
    end_call();
    pass(10);
    CHECK(P.asks == 2);
}

/* A call replaces a registered one on a connection gone quiet: the check that finds it gone happens before the
 * call is placed, so the call registers on the new connection. */
static void replaced_on_stale_connection()
{
    start_call(1);
    pass(10);
    muse_says(framed(accept_of(1)));
    pass(10);
    pass(10);
    CHECK(s_placed && s_conn_serial == 1);
    s_probe_replaces = true;
    start_call(2);
    pass(10);
    CHECK(!s_placed && s_conn_serial == 2 && P.registers == 2 && count(control(), "\"method\":\"link.register\"") == 1);
    muse_says(framed(accept_of(2)));
    pass(10);
    pass(10);
    CHECK(s_placed && s_reached && s_conn_serial == 2);
}

/* Link registers again (it reconnected) while the call's link.register is still unanswered: the call registers
 * again before it's placed, within the same wait. */
static void link_registers_while_waiting()
{
    start_call(1);
    pass(10);
    pass(300);
    P.link_regs++;
    pass(10);
    CHECK(P.registers == 2 && !s_placed);
    muse_says(framed(accept_of(2)));
    pass(10);
    pass(10);
    CHECK(s_placed && s_registers_at_place == 2 && s_placed_at - s_started <= MUSE_CR_REGISTER_WAIT_US);
}

/* Two commands in one read; the first's answer fails before a whole frame went: it goes through Link, and nothing
 * more is read or sent on that connection, so the second isn't run on it. */
static void failed_send_stops_reading()
{
    start_call(1);
    pass(10);
    muse_says(framed(accept_of(1)));
    pass(10);
    pass(10);
    CHECK(s_placed);
    Stream *c = control();
    s_fail_flush_unwritten = 1;
    muse_says(framed("{\"type\":\"req\",\"id\":\"i1\",\"method\":\"link.invoke\",\"command\":\"test.echo\"}") +
              framed("{\"type\":\"req\",\"id\":\"i2\",\"method\":\"link.invoke\",\"command\":\"test.echo\"}"));
    CHECK(!count(c, "link.result"));
    pass(10);
    CHECK(P.invokes == 1 && P.forwarded == 1 && s_drops == 1 && !s_connected);
}

/* A call that replaces a registered one on a connection gone quiet, and the new connection can't be made: one
 * attempt, and placing the call doesn't try again. */
static void replaced_unreachable()
{
    start_call(1);
    pass(10);
    muse_says(framed(accept_of(1)));
    pass(10);
    pass(10);
    CHECK(s_placed && s_attempts == 1);
    s_probe_replaces = true;
    s_connect_fails = 3;
    start_call(2);
    pass(10);
    CHECK(s_placed && !s_reached && s_attempts == 2 && P.registers == 1);
}

/* The call registers, registers again (Link reconnected) before either answer, and hangs up; Link takes the node
 * back; Muse then takes the first registration and refuses the second. When the stream closes, Link is asked
 * again (the first may hold the node). */
static void superseded_registration()
{
    start_call(1);
    pass(10);
    P.link_regs++;
    pass(10);
    CHECK(P.registers == 2);
    end_call();
    pass(10);
    CHECK(P.asks == 1);
    link_answers();
    pass(10);
    muse_says(framed(accept_of(1)) + framed("{\"type\":\"res\",\"id\":\"reg-2\",\"error\":{\"code\":\"busy\"}}"));
    pass(10);
    run(MUSE_CR_LINGER_US / 1000 + 20);
    CHECK(control()->reset && P.asks == 2);
}

int main(int argc, char **argv)
{
    void (*const modes[])(void) = {
        hooks, slot_reuse, [] { late_accept(false); }, [] { late_accept(true); }, error_null, reconnect,
        back_to_back, duplicates, refused_stream, partial_send, handback_before_placing, slow_connect, unreachable,
        [] { register_send_fails(false); }, [] { register_send_fails(true); }, broken_stream, replaced, slow_open,
        later_send_fails, stream_lost_during_handback, late_reconnect, unwritten_send, unanswered_at_close,
        [] { unanswered_then_gone(true); }, [] { unanswered_then_gone(false); }, takeover_at_retry,
        overlapping_registrations, replaced_on_stale_connection, link_registers_while_waiting,
        failed_send_stops_reading, replaced_unreachable, superseded_registration,
    };
    int m = argc == 2 ? atoi(argv[1]) : -1;
    if (m < 0 || m >= (int)(sizeof(modes) / sizeof(modes[0]))) return 2;
    setup();
    modes[m]();
    if (s_connected) disconnect("done");
    for (auto &s : s_streams) free(s.line);
    puts("ok");
    return 0;
}
