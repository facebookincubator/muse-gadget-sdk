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

/*
 * Host check for the gadget's VM session over Wi-Fi: the real link task (mg_link_session.c, mg_link_core.c,
 * mg_noise.cpp over the public noise_core and mbedTLS built for the host), the bridge (mg_link_carrier.c), the
 * tunnel (mg_tunnel_core.c) and the real command path (components/mg_cmd/core: mgc_core with the bridge as its
 * Wi-Fi carrier, on its own worker thread as on the board), against a fake VM on a socket pair. The fake VM checks
 * the upgrade request, answers the Noise XX handshake as a responder written here from the Noise spec, decodes what
 * comes with noise_core's own service codec and transport framer, and drives: the control stream, link.register
 * with the command table, its reply, the heartbeat, the tunnel, a link.invoke answered by a command, an unknown
 * command, the device's own POST /fs/upload (27 KB) and its answer, pings both ways, the VM's close. Also: a refused
 * upgrade (401), a refused control stream (the command path ends the session through the bridge), a refused
 * link.register (no tunnel) and a VM gone silent (the session ends after its receive timeout).
 */
#include <atomic>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <xplat/noise/core/CryptoBackend.h>
#include <xplat/noise/core/ServiceCodec.h>
#include <xplat/noise/core/Transport.h>
#include <xplat/noise/core/TransportFrameCodec.h>

#include "cJSON.h"
#include "mg_link_carrier.h"
#include "mg_link_core.h"
#include "mg_link_session.h"
#include "mg_noise.h"
#include "mgc_core.h"

using namespace musegadgets::noise::core;

CryptoBackend *mgn_test_backend_new(void);   /* mg_noise.cpp's backend (MGN_HOST_TEST) */

static int g_fail;
#define CHECK(c)                                                                                                   \
	do {                                                                                                       \
		if (!(c)) {                                                                                        \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                                \
			g_fail++;                                                                                  \
		}                                                                                                  \
	} while (0)

static const char *kToken = "vm-token.ABC_def-123";
static const char *kVmId = "vm 42/x";   /* escaped as vm%2042%2Fx */

/* ---- the client's io over a socket ---------------------------------------- */

static uint32_t now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

static int io_write(void *ctx, const uint8_t *b, size_t n)
{
	int fd = *(int *)ctx;
	while (n) {
		ssize_t k = send(fd, b, n, MSG_NOSIGNAL);
		if (k <= 0) {
			return -1;
		}
		b += k;
		n -= (size_t)k;
	}
	return 0;
}

static int io_read(void *ctx, uint8_t *b, size_t cap, uint32_t timeout_ms)
{
	int fd = *(int *)ctx;
	struct pollfd p = {fd, POLLIN, 0};
	int r = poll(&p, 1, (int)timeout_ms);
	if (r <= 0) {
		return r < 0 ? -1 : 0;
	}
	ssize_t k = recv(fd, b, cap, 0);
	return k > 0 ? (int)k : -1;
}

static int io_random(uint8_t *out, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		out[i] = (uint8_t)rand();
	}
	return 0;
}

static std::vector<std::string> g_log;
static pthread_mutex_t g_log_mtx = PTHREAD_MUTEX_INITIALIZER;
static void io_log(int level, const char *line)
{
	pthread_mutex_lock(&g_log_mtx);
	g_log.push_back(line);
	pthread_mutex_unlock(&g_log_mtx);
	if (getenv("MGL_VERBOSE")) {
		fprintf(stderr, "  client[%d] %s\n", level, line);
	}
	CHECK(!strstr(line, kToken));
}

struct client_run {
	int fd;
	mgl_params_t p;
	mgl_state_t st;
	enum mgl_result rc;
	int done;   /* mgl_run returned */
};

static void *client_thread(void *arg)
{
	client_run *c = (client_run *)arg;
	mgl_io_t io = {};
	io.ctx = &c->fd;
	io.write = io_write;
	io.read = io_read;
	io.now_ms = now_ms;
	io.random = io_random;
	io.alloc = malloc;
	io.release = free;
	io.log = io_log;
	io.sleep_ms = [](uint32_t ms) { usleep(ms * 1000); };
	c->rc = mgl_run(&io, &c->p, &c->st);
	__atomic_store_n(&c->done, 1, __ATOMIC_RELEASE);
	shutdown(c->fd, SHUT_RDWR);
	return nullptr;
}

/* ---- the fake VM ------------------------------------------------------------ */

struct vm {
	int fd;
	std::vector<uint8_t> in;
	std::unique_ptr<CryptoBackend> crypto_owned{mgn_test_backend_new()};   /* outlives the framer and the transport */
	CryptoBackend &crypto = *crypto_owned;
	/* Noise symmetric state */
	uint8_t h[32], ck[32], k[32];
	bool has_k = false;
	uint64_t n = 0;
	uint8_t s_priv[32], s_pub[32], e_priv[32], e_pub[32], re[32], rs[32];
	uint8_t send_key[32], recv_key[32];
	Transport *tr = nullptr;
	~vm() { delete tr; }
	OrderedTransportFramer framer{&crypto};
	std::vector<uint8_t> ctrl;   /* the control stream's bytes from the device: u32 LE length + JSON records */
	std::vector<std::string> msgs;
	/* what else came, by stream */
	int ctrl_opens = 0, tun_opens = 0, tun_resets = 0, tun_pings = 0, ws_pings = 0;
	ServiceType last_service = ServiceType::Daemon;
	bool echo_tun_pings = true;
	std::vector<std::vector<uint8_t>> tun_batches;
	struct ev {
		int64_t stream;
		ServiceFrameKind kind;
		std::string verb, path;
		std::vector<uint8_t> data;
		bool end;
	};
	std::vector<ev> others;
	std::vector<uint8_t> last_pong;
};
static void send_frame(vm &v, ServiceFrameView f);
static void tun_send(vm &v, const uint8_t *d, size_t n);

static bool read_more(vm &v, int timeout_ms = 3000)
{
	struct pollfd p = {v.fd, POLLIN, 0};
	if (poll(&p, 1, timeout_ms) <= 0) {
		return false;
	}
	uint8_t buf[8192];
	ssize_t k = recv(v.fd, buf, sizeof(buf), 0);
	if (k <= 0) {
		return false;
	}
	v.in.insert(v.in.end(), buf, buf + k);
	return true;
}

static std::string read_http_head(vm &v)
{
	for (;;) {
		std::string s(v.in.begin(), v.in.end());
		size_t e = s.find("\r\n\r\n");
		if (e != std::string::npos) {
			v.in.erase(v.in.begin(), v.in.begin() + (long)(e + 4));
			return s.substr(0, e + 4);
		}
		if (!read_more(v)) {
			return "";
		}
	}
}

/* One client frame (must be masked); returns opcode, payload in out; -1 if the connection ended. */
static int read_ws(vm &v, std::vector<uint8_t> &out, int timeout_ms = 3000)
{
	for (;;) {
		mgl_ws_t f;
		int r = mgl_ws_parse(v.in.data(), v.in.size(), &f);
		CHECK(r >= 0);
		if (r > 0 && v.in.size() >= f.head + f.len) {
			CHECK(f.masked);
			out.assign(v.in.begin() + (long)f.head, v.in.begin() + (long)(f.head + f.len));
			mgl_ws_mask(out.data(), out.size(), f.mask, 0);
			v.in.erase(v.in.begin(), v.in.begin() + (long)(f.head + f.len));
			return f.opcode;
		}
		if (!read_more(v, timeout_ms)) {
			return -1;
		}
	}
}

static void write_ws(vm &v, uint8_t opcode, const uint8_t *p, size_t n)
{
	uint8_t h[10];
	size_t hl;
	h[0] = (uint8_t)(0x80 | opcode);
	if (n < 126) {
		h[1] = (uint8_t)n;
		hl = 2;
	} else if (n <= 0xFFFF) {
		h[1] = 126;
		h[2] = (uint8_t)(n >> 8);
		h[3] = (uint8_t)n;
		hl = 4;
	} else {
		h[1] = 127;
		for (int i = 0; i < 8; i++) {
			h[2 + i] = (uint8_t)((uint64_t)n >> (56 - 8 * i));
		}
		hl = 10;
	}
	CHECK(io_write(&v.fd, h, hl) == 0);
	if (n) {
		CHECK(io_write(&v.fd, p, n) == 0);
	}
}

/* Noise (spec rev 34) for the responder, on the core's crypto backend. */
static void mix_hash(vm &v, const uint8_t *d, size_t n)
{
	CHECK(v.crypto.Sha256Concat(ConstByteSpan(v.h, 32), ConstByteSpan(d, n), ByteSpan(v.h, 32)).ok());
}

static void mix_key(vm &v, const uint8_t ikm[32])
{
	uint8_t o1[32], o2[32];
	ByteSpan outs[2] = {ByteSpan(o1, 32), ByteSpan(o2, 32)};
	CHECK(v.crypto.HkdfSha256(ConstByteSpan(v.ck, 32), ConstByteSpan(ikm, 32), ConstByteSpan(), Span<ByteSpan>(outs, 2)).ok());
	memcpy(v.ck, o1, 32);
	memcpy(v.k, o2, 32);
	v.has_k = true;
	v.n = 0;
}

static void nonce12(uint64_t n, uint8_t out[12])
{
	memset(out, 0, 12);
	for (int i = 0; i < 8; i++) {
		out[4 + i] = (uint8_t)(n >> (56 - 8 * i));
	}
}

static std::vector<uint8_t> encrypt_and_hash(vm &v, const uint8_t *pt, size_t n)
{
	std::vector<uint8_t> ct(n + 16);
	uint8_t nn[12];
	nonce12(v.n++, nn);
	CHECK(v.crypto.Aes256GcmSeal(ConstByteSpan(v.k, 32), ConstByteSpan(nn, 12), ConstByteSpan(v.h, 32), ConstByteSpan(pt, n),
				     ByteSpan(ct.data(), ct.size())).ok());
	mix_hash(v, ct.data(), ct.size());
	return ct;
}

static bool decrypt_and_hash(vm &v, const uint8_t *ct, size_t n, std::vector<uint8_t> &pt)
{
	if (n < 16) {
		return false;
	}
	pt.resize(n - 16);
	uint8_t nn[12];
	nonce12(v.n++, nn);
	bool ok = v.crypto.Aes256GcmOpen(ConstByteSpan(v.k, 32), ConstByteSpan(nn, 12), ConstByteSpan(v.h, 32), ConstByteSpan(ct, n),
					 ByteSpan(pt.data(), pt.size())).ok();
	mix_hash(v, ct, n);
	return ok;
}

static bool responder_handshake(vm &v)
{
	static const char name[] = "Noise_XX_25519_AESGCM_SHA256";
	memset(v.h, 0, 32);
	memcpy(v.h, name, sizeof(name) - 1);
	memcpy(v.ck, v.h, 32);
	mix_hash(v, nullptr, 0);   /* empty prologue */
	CHECK(v.crypto.X25519GenerateKeypair(ByteSpan(v.s_priv, 32), ByteSpan(v.s_pub, 32)).ok());
	CHECK(v.crypto.X25519GenerateKeypair(ByteSpan(v.e_priv, 32), ByteSpan(v.e_pub, 32)).ok());
	std::vector<uint8_t> m;
	/* -> e */
	if (read_ws(v, m) != MGL_WS_BINARY || m.size() < 32) {
		return false;
	}
	memcpy(v.re, m.data(), 32);
	mix_hash(v, v.re, 32);
	mix_hash(v, m.data() + 32, m.size() - 32);   /* payload, no key yet */
	/* <- e, ee, s, es */
	std::vector<uint8_t> out(v.e_pub, v.e_pub + 32);
	mix_hash(v, v.e_pub, 32);
	uint8_t dh[32];
	CHECK(v.crypto.X25519Dh(ConstByteSpan(v.e_priv, 32), ConstByteSpan(v.re, 32), ByteSpan(dh, 32)).ok());
	mix_key(v, dh);
	std::vector<uint8_t> cs = encrypt_and_hash(v, v.s_pub, 32);
	out.insert(out.end(), cs.begin(), cs.end());
	CHECK(v.crypto.X25519Dh(ConstByteSpan(v.s_priv, 32), ConstByteSpan(v.re, 32), ByteSpan(dh, 32)).ok());
	mix_key(v, dh);
	std::vector<uint8_t> cp = encrypt_and_hash(v, nullptr, 0);
	out.insert(out.end(), cp.begin(), cp.end());
	write_ws(v, MGL_WS_BINARY, out.data(), out.size());
	/* -> s, se */
	if (read_ws(v, m) != MGL_WS_BINARY || m.size() < 48 + 16) {
		return false;
	}
	std::vector<uint8_t> rs, payload;
	if (!decrypt_and_hash(v, m.data(), 48, rs) || rs.size() != 32) {
		return false;
	}
	memcpy(v.rs, rs.data(), 32);
	CHECK(v.crypto.X25519Dh(ConstByteSpan(v.e_priv, 32), ConstByteSpan(v.rs, 32), ByteSpan(dh, 32)).ok());
	mix_key(v, dh);
	if (!decrypt_and_hash(v, m.data() + 48, m.size() - 48, payload)) {
		return false;
	}
	CHECK(payload.empty());   /* the owner's message 3 is empty */
	/* split: the initiator sends with k1 */
	uint8_t k1[32], k2[32];
	ByteSpan outs[2] = {ByteSpan(k1, 32), ByteSpan(k2, 32)};
	CHECK(v.crypto.HkdfSha256(ConstByteSpan(v.ck, 32), ConstByteSpan(), ConstByteSpan(), Span<ByteSpan>(outs, 2)).ok());
	v.tr = new Transport(v.crypto, ConstByteSpan(k2, 32), ConstByteSpan(k1, 32));
	return v.tr->status().ok();
}

/* The next client service frame: decrypt, reassemble, the request envelope, the frame. */
/* 1 a whole service frame, 0 a WebSocket ping or pong (handled), -1 nothing within timeout_ms or closed. */
static int next_client_frame(vm &v, DecodedServiceFrame &out, std::vector<uint8_t> &keep, int timeout_ms = 3000)
{
	static uint8_t tf[70000];
	static HeaderView headers[16];
	keep.resize(70000);
	for (;;) {
		std::vector<uint8_t> m;
		int op = read_ws(v, m, timeout_ms);
		if (op < 0) {
			return -1;
		}
		if (op == MGL_WS_PING) {
			v.ws_pings++;
			write_ws(v, MGL_WS_PONG, m.data(), m.size());
			return 0;
		}
		if (op == MGL_WS_PONG) {
			v.last_pong = m;
			return 0;
		}
		CHECK(op == MGL_WS_BINARY);
		StatusWithSize o = v.tr->Open(ConstByteSpan(m.data(), m.size()), ByteSpan(tf, sizeof(tf)));
		CHECK(o.ok());
		InboundFrameResult r = v.framer.DecodeAndAppendInboundFrame(ConstByteSpan(tf, o.size()), ByteSpan(keep.data(), keep.size()));
		CHECK(r.frame_status != InboundFrameStatus::Violation);
		if (r.frame_status != InboundFrameStatus::Complete) {
			continue;
		}
		DecodedServiceRequestEnvelope env;
		CHECK(DecodeServiceRequestEnvelopeDetailed(ConstByteSpan(keep.data(), r.size), env).ok());
		CHECK(env.service == ServiceType::Daemon || env.service == ServiceType::Gadget);
		v.last_service = env.service;
		ServiceCodecResult d = DecodeServiceFrameDetailed(env.payload, Span<HeaderView>(headers, 16), out);
		if (!d.ok()) {
			fprintf(stderr, "server decode: error %d (%s)\n", (int)d.error, d.status.str());
		}
		CHECK(d.ok());
		return d.ok() ? 1 : -1;
	}
}

static void send_frame(vm &v, ServiceFrameView f)
{
	static uint8_t frame[70000], env[70000], wire[70000];
	StatusWithSize a = EncodeServiceFrame(f, ByteSpan(frame, sizeof(frame)));
	CHECK(a.ok());
	StatusWithSize b = EncodeServiceResponseEnvelope(ConstByteSpan(frame, a.size()), ByteSpan(env, sizeof(env)));
	CHECK(b.ok());
	CHECK(v.framer.StartOutboundMessage(ConstByteSpan(env, b.size())).ok());
	while (v.framer.HasOutboundMessage()) {
		StatusWithSize e = v.framer.EncodeNextOutboundFrame(ByteSpan(wire, sizeof(wire) - 16));
		CHECK(e.ok());
		static uint8_t sealed[70000];
		StatusWithSize s = v.tr->Seal(ConstByteSpan(wire, e.size()), ByteSpan(sealed, sizeof(sealed)));
		CHECK(s.ok());
		write_ws(v, MGL_WS_BINARY, sealed, s.size());
	}
}

static void send_response(vm &v, int status, bool end_body, int64_t stream = 1)
{
	ServiceFrameView f{};
	f.stream_id = stream;
	f.kind = ServiceFrameKind::Response;
	f.response.status = status;
	f.response.end_body = end_body;
	send_frame(v, f);
}

static void send_ctrl_json(vm &v, const std::string &json, bool end_body = false)
{
	std::vector<uint8_t> b(4 + json.size());
	uint32_t n = (uint32_t)json.size();
	b[0] = (uint8_t)n;
	b[1] = (uint8_t)(n >> 8);
	b[2] = (uint8_t)(n >> 16);
	b[3] = (uint8_t)(n >> 24);
	memcpy(b.data() + 4, json.data(), json.size());
	/* split across two chunks to exercise the reassembly */
	size_t half = b.size() / 2;
	ServiceFrameView f{};
	f.stream_id = 1;
	f.kind = ServiceFrameKind::BodyChunk;
	f.body_chunk.data = ConstByteSpan(b.data(), half);
	send_frame(v, f);
	f.body_chunk.data = ConstByteSpan(b.data() + half, b.size() - half);
	f.body_chunk.end_body = end_body;
	send_frame(v, f);
}

static void ctrl_feed(vm &v, const uint8_t *d, size_t n)
{
	v.ctrl.insert(v.ctrl.end(), d, d + n);
	while (v.ctrl.size() >= 4) {
		uint32_t len = v.ctrl[0] | v.ctrl[1] << 8 | v.ctrl[2] << 16 | (uint32_t)v.ctrl[3] << 24;
		if (v.ctrl.size() < 4 + len) {
			break;
		}
		if (len) {
			v.msgs.emplace_back((const char *)v.ctrl.data() + 4, len);
		}
		v.ctrl.erase(v.ctrl.begin(), v.ctrl.begin() + 4 + len);
	}
}

/* One client frame, routed: the control stream to the control records, stream 2 to the tunnel's lists (its keepalive
 * echoed unless told not to), the rest to v.others. False if nothing came in time. */
static bool dispatch_one(vm &v, int timeout_ms = 3000)
{
	DecodedServiceFrame f;
	std::vector<uint8_t> keep;
	int got = next_client_frame(v, f, keep, timeout_ms);
	if (got <= 0) {
		return got == 0;
	}
	if (f.stream_id == 1 && f.kind == ServiceFrameKind::Request) {
		/* the command path's control stream over Wi-Fi: the Gadget API's, as the ESP32's Home Link opens it */
		CHECK(f.request.verb == "POST" && !f.request.end_body && v.last_service == ServiceType::Gadget &&
		      f.request.path == "/api/gadget/control");
		v.ctrl_opens++;
	} else if (f.stream_id == 1) {
		CHECK(f.kind == ServiceFrameKind::BodyChunk && v.last_service == ServiceType::Gadget);
		ctrl_feed(v, f.body_chunk.data.data(), f.body_chunk.data.size());
	} else if (f.stream_id == 2 && f.kind == ServiceFrameKind::Request) {
		CHECK(f.request.verb == "POST" && f.request.path == "/api/gadget/tunnel" && !f.request.end_body);
		CHECK(v.last_service == ServiceType::Gadget);
		v.tun_opens++;
	} else if (f.stream_id == 2 && f.kind == ServiceFrameKind::Reset) {
		CHECK(v.last_service == ServiceType::Gadget);
		v.tun_resets++;
	} else if (f.stream_id == 2 && f.kind == ServiceFrameKind::BodyChunk) {
		const uint8_t *d = f.body_chunk.data.data();
		size_t n = f.body_chunk.data.size();
		if (n == 1 && d[0] == 0) {
			v.tun_pings++;
			if (v.echo_tun_pings) {
				tun_send(v, d, 1);
			}
		} else {
			v.tun_batches.emplace_back(d, d + n);
		}
	} else {
		vm::ev e;
		e.stream = f.stream_id;
		e.kind = f.kind;
		e.end = false;
		if (f.kind == ServiceFrameKind::Request) {
			e.verb.assign(f.request.verb.data(), f.request.verb.size());
			e.path.assign(f.request.path.data(), f.request.path.size());
			e.end = f.request.end_body;
		} else if (f.kind == ServiceFrameKind::BodyChunk) {
			e.data.assign(f.body_chunk.data.data(), f.body_chunk.data.data() + f.body_chunk.data.size());
			e.end = f.body_chunk.end_body;
		}
		v.others.push_back(e);
	}
	return true;
}

/* Dispatches client frames until cond(v) holds (false if it doesn't within ms). */
template <typename F>
static bool pump_until(vm &v, F cond, int ms = 3000)
{
	uint32_t until = now_ms() + (uint32_t)ms;
	while (!cond(v)) {
		int left = (int)(until - now_ms());
		if (left <= 0 || !dispatch_one(v, left)) {
			return cond(v);
		}
	}
	return true;
}

static std::string next_ctrl_msg(vm &v, int timeout_ms = 3000)
{
	if (!pump_until(v, [](vm &x) { return !x.msgs.empty(); }, timeout_ms)) {
		return "";
	}
	std::string m = v.msgs.front();
	v.msgs.erase(v.msgs.begin());
	return m;
}

static void tun_send(vm &v, const uint8_t *d, size_t n)
{
	ServiceFrameView f{};
	f.stream_id = 2;
	f.kind = ServiceFrameKind::BodyChunk;
	f.body_chunk.data = ConstByteSpan(d, n);
	send_frame(v, f);
}

static std::string jstr(cJSON *o, const char *k)
{
	cJSON *x = cJSON_GetObjectItem(o, k);
	return cJSON_IsString(x) ? x->valuestring : "";
}

/* ---- the command path: mgc_core on its worker thread, Wi-Fi through the bridge ---- */

static pthread_mutex_t g_lc_mtx = PTHREAD_MUTEX_INITIALIZER;   /* the bridge's lock */
static pthread_mutex_t g_mg = PTHREAD_MUTEX_INITIALIZER;       /* mg_lock: every mgc call */
static mglc_t g_lc;
static uint8_t g_outq[24 * 1024], g_inq[32 * 1024];
static volatile bool g_worker_stop;

static void lc_lock(void *) { pthread_mutex_lock(&g_lc_mtx); }
static void lc_unlock(void *) { pthread_mutex_unlock(&g_lc_mtx); }
static std::atomic<uint32_t> g_owner{1};   /* the setup's owner generation (changed under g_mg, as mg_lock) */
static uint32_t w_sid(void *) { return mglc_session_id(&g_lc, g_owner); }
static size_t w_room(void *) { return mglc_room(&g_lc); }
static bool w_send(void *, uint32_t s, const uint8_t *m, size_t n) { return mglc_send(&g_lc, s, m, n); }
static uint32_t w_next(void *, uint32_t s) { return mglc_next_len(&g_lc, s); }
static size_t w_take(void *, uint32_t s, uint8_t *o, size_t c) { return mglc_take(&g_lc, s, o, c); }
static void w_end(void *, uint32_t s) { mglc_end(&g_lc, s); }
static void w_registered(void *, uint32_t s, bool acked) { mglc_set_registered(&g_lc, s, acked); }

/* BLE: not linked */
static uint32_t b_now(void *) { return now_ms(); }
static uint32_t b_zero(void *) { return 0; }
static size_t b_room(void *) { return 0; }
static bool b_send(void *, uint32_t, const uint8_t *, size_t) { return false; }
static uint32_t b_next(void *, uint32_t) { return 0; }
static size_t b_take(void *, uint32_t, uint8_t *, size_t) { return 0; }
static void b_request(void *, bool) {}
static void b_log(void *, char l, const char *line)
{
	if (getenv("MGL_VERBOSE")) {
		fprintf(stderr, "  mgc[%c] %s\n", l, line);
	}
	CHECK(!strstr(line, kToken));
}

static void cmd_echo(uint32_t call, const cJSON *params, void *)
{
	char *p = cJSON_PrintUnformatted(params);
	char *out = (char *)malloc(strlen(p) + 16);
	sprintf(out, "{\"echo\":%s}", p);
	free(p);
	mgc_answer(call, true, out, NULL);
}
static const mgc_cmd_t C_ECHO = {"t.echo", "Echo the params.", "{\"required\":{\"x\":{\"type\":\"number\",\"description\":\"n\"}}}", 0,
				 cmd_echo, NULL};
static const mgc_identity_t ID = {"gadget-9f5383", "MuseGadget-AIT1-9F5383", "bk7258", "0.1.0", "gadget",
				  "muse-gadget-bk7258-ai-toy", "AI Toy", true};

static void *worker_thread(void *)
{
	while (!g_worker_stop) {
		pthread_mutex_lock(&g_mg);
		bool more = mgc_poll();
		pthread_mutex_unlock(&g_mg);
		usleep(more ? 200 : 2000);
	}
	return nullptr;
}

static bool wait_for(bool (*cond)(void), int ms)
{
	for (int i = 0; i < ms / 5; i++) {
		pthread_mutex_lock(&g_mg);
		bool ok = cond();
		pthread_mutex_unlock(&g_mg);
		if (ok) {
			return true;
		}
		usleep(5000);
	}
	return false;
}

/* ---- the tunnel (mg_tunnel_core) on the client side ---- */

static pthread_mutex_t g_tun_mtx = PTHREAD_MUTEX_INITIALIZER;
static mgtun_t g_tun;
static uint8_t g_tun_slots[MGTUN_SLOTS * MGTUN_MAX_BATCH];
static std::vector<std::vector<uint8_t>> g_tun_rx;   /* batches the netif got */
static int g_tun_ups, g_tun_downs;
static void t_lock(void *) { pthread_mutex_lock(&g_tun_mtx); }
static void t_unlock(void *) { pthread_mutex_unlock(&g_tun_mtx); }
static uint32_t t_now(void *) { return now_ms(); }
static void t_packet(void *, const uint8_t *b, size_t n) { g_tun_rx.emplace_back(b, b + n); }
static void t_link(void *, bool up) { (up ? g_tun_ups : g_tun_downs)++; }
static void t_log(void *, int level, const char *line)
{
	if (getenv("MGL_VERBOSE")) {
		fprintf(stderr, "  tun[%d] %s\n", level, line);
	}
}

enum scenario { FULL, AUTH_401, UPGRADE_500, BAD_MSG2, CTRL_REFUSED, REG_REJECTED, REG_PENDING, SILENT, STALE_OWNER };

static void run(scenario sc)
{
	int sv[2];
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	client_run c = {};
	c.fd = sv[0];
	c.p.host = "vm.example";
	c.p.vm_id = kVmId;
	c.p.vm_token = kToken;
	c.p.carrier = &g_lc;
	c.p.owner = g_owner;   /* the owner the try started under */
	c.p.tunnel = &g_tun;
	c.p.keepalive_ms = 400;
	c.p.rx_timeout_ms = sc == SILENT ? 1500 : 30000;
	c.p.io_timeout_ms = 3000;
	g_tun.ka_interval_ms = 60000;   /* quiet until the keepalive part */
	g_tun.ka_timeout_ms = 120000;
	g_tun.reopen_ms = 300;
	g_tun_rx.clear();
	g_tun_ups = g_tun_downs = 0;
	pthread_t t;
	pthread_create(&t, nullptr, client_thread, &c);
	vm v;
	v.fd = sv[1];

	std::string head = read_http_head(v);
	CHECK(head.rfind("GET /v1/noise?vm_id=vm%2042%2Fx HTTP/1.1\r\n", 0) == 0);
	CHECK(head.find("\r\nHost: vm.example\r\n") != std::string::npos);
	CHECK(head.find(std::string("\r\nAuthorization: Bearer ") + kToken + "\r\n") != std::string::npos);
	CHECK(head.find("\r\nUpgrade: websocket\r\n") != std::string::npos);
	if (sc == AUTH_401 || sc == UPGRADE_500) {
		const char *r = sc == AUTH_401 ? "HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n\r\n"
					       : "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\n\r\n";
		io_write(&v.fd, (const uint8_t *)r, strlen(r));
		pthread_join(t, nullptr);
		CHECK(sc == AUTH_401 ? c.rc == MGL_AUTH_REFUSED && c.st.upgrade_status == 401
				     : c.rc == MGL_FAILED && c.st.upgrade_status == 500);
		CHECK(c.st.up_at == 0 && !wait_for([] { return mgc_wifi_up(); }, 50));
		printf("upgrade refused: %s (%s), the command path never saw a session: ok\n", mgl_result_name(c.rc), c.st.why);
		close(sv[1]);
		return;
	}
	const char *ok = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n";
	io_write(&v.fd, (const uint8_t *)ok, strlen(ok));
	if (sc == BAD_MSG2) {
		/* message 1, then a message 2 of the right size that doesn't decrypt */
		std::vector<uint8_t> m1;
		CHECK(read_ws(v, m1) == MGL_WS_BINARY && m1.size() >= 32);
		uint8_t junk[96];
		for (size_t i = 0; i < sizeof(junk); i++) {
			junk[i] = (uint8_t)(i * 7 + 1);
		}
		write_ws(v, MGL_WS_BINARY, junk, sizeof(junk));
		pthread_join(t, nullptr);
		CHECK(c.rc == MGL_FAILED && c.st.up_at == 0 && !wait_for([] { return mgc_wifi_up(); }, 50));
		printf("a message 2 that doesn't decrypt: %s (%s), the command path never saw a session: ok\n",
		       mgl_result_name(c.rc), c.st.why);
		close(sv[1]);
		return;
	}
	if (sc == STALE_OWNER) {
		/* a re-setup commits while the try's handshake runs (the try's stop check came first): the session is
		 * published for the former owner, the worker never takes it, and the link ends it unseen */
		pthread_mutex_lock(&g_mg);
		g_owner++;
		pthread_mutex_unlock(&g_mg);
	}
	CHECK(responder_handshake(v));
	if (sc == STALE_OWNER) {
		pump_until(v, [&c](vm &) { return __atomic_load_n(&c.done, __ATOMIC_ACQUIRE) != 0; });
		pthread_join(t, nullptr);
		CHECK(c.rc == MGL_ENDED && strstr(c.st.why, "command path") && v.ctrl_opens == 0 && v.msgs.empty() &&
		      v.tun_opens == 0 && !wait_for([] { return mgc_on_wifi(); }, 50));
		printf("a session opened for an owner that changed during its handshake: no control stream, no link.register, "
		       "ended unseen (%s): ok\n",
		       c.st.why);
		close(sv[1]);
		return;
	}
	if (sc == SILENT) {
		/* the VM goes silent after the handshake (a half-open connection): it takes what comes and answers nothing,
		 * not even a ping. The session pings, then ends; the old one never did (ended here then). */
		int pings = 0;
		uint32_t t0 = now_ms();
		std::vector<uint8_t> m;
		while (!__atomic_load_n(&c.done, __ATOMIC_ACQUIRE) && now_ms() - t0 < 8000) {
			pings += read_ws(v, m, 100) == MGL_WS_PING;
		}
		bool ended = __atomic_load_n(&c.done, __ATOMIC_ACQUIRE);
		if (!ended) {
			shutdown(v.fd, SHUT_RDWR);
		}
		pthread_join(t, nullptr);
		CHECK(ended && c.rc == MGL_FAILED && strstr(c.st.why, "nothing received") && pings >= 2);
		CHECK(wait_for([] { return !mgc_on_wifi(); }, 1000));
		printf("a VM gone silent: pinged (%d), the session ends with nothing received for its timeout (%s): ok\n",
		       pings, c.st.why);
		close(sv[1]);
		return;
	}

	CHECK(pump_until(v, [](vm &x) { return x.ctrl_opens == 1; }));
	CHECK(wait_for([] { return mgc_on_wifi(); }, 1000));
	std::string reg = next_ctrl_msg(v);
	cJSON *r = cJSON_Parse(reg.c_str());
	CHECK(r != nullptr);
	cJSON *p = cJSON_GetObjectItem(r, "params");
	CHECK(jstr(r, "type") == "req" && jstr(r, "method") == "link.register" && !jstr(r, "id").empty());
	CHECK(jstr(p, "node_id") == "gadget-9f5383" && jstr(p, "display_name") == "MuseGadget-AIT1-9F5383");
	CHECK(jstr(p, "device_family") == "gadget" && jstr(p, "model_id") == "muse-gadget-bk7258-ai-toy");
	CHECK(cJSON_IsTrue(cJSON_GetObjectItem(p, "is_wakeup_supported")));
	cJSON *cmds = cJSON_GetObjectItem(p, "commands_v2");
	CHECK(cJSON_IsObject(cJSON_GetObjectItem(cmds, "t.echo")));
	std::string id = jstr(r, "id");
	cJSON_Delete(r);

	if (sc == CTRL_REFUSED) {
		send_response(v, 403, false);
		pthread_join(t, nullptr);
		CHECK(c.rc == MGL_ENDED && strstr(c.st.why, "command path"));
		CHECK(wait_for([] { return !mgc_on_wifi(); }, 1000));
		CHECK(v.tun_opens == 0);
		printf("control stream refused: the command path ended the session through the bridge (%s), no tunnel: ok\n",
		       c.st.why);
		close(sv[1]);
		return;
	}
	send_response(v, 200, false);
	/* nothing on the tunnel's stream before the registration's ack (the server authorizes the tunnel by it), and
	 * nothing the VM sends on it reaches the netif before then */
	const uint8_t early[] = {2, 0, 'e', 'e'};
	tun_send(v, early, sizeof(early));
	pump_until(v, [](vm &) { return false; }, 300);
	CHECK(v.tun_opens == 0 && g_tun_rx.empty());
	if (sc == REG_REJECTED || sc == REG_PENDING) {
		/* a refusal, or an answer without an error whose status isn't "registered" */
		send_ctrl_json(v, "{\"type\":\"res\",\"id\":\"" + id + "\"," +
					  (sc == REG_REJECTED ? "\"error\":{\"code\":\"bad_node\",\"message\":\"no\"}}"
							      : "\"result\":{\"status\":\"pending\"}}"));
		pump_until(v, [](vm &) { return false; }, 500);
		CHECK(v.tun_opens == 0 && !mgtun_connected(&g_tun));
		uint8_t code[2] = {0x03, 0xE8};
		write_ws(v, MGL_WS_CLOSE, code, 2);
		pthread_join(t, nullptr);
		printf("link.register %s: no tunnel opens on that session: ok\n", sc == REG_REJECTED ? "rejected" : "not registered");
		close(sv[1]);
		return;
	}
	send_ctrl_json(v, "{\"type\":\"res\",\"id\":\"" + id + "\",\"result\":{\"status\":\"registered\"}}");
	CHECK(next_ctrl_msg(v) == "{\"method\":\"link.heartbeat\"}");

	/* ---- the home-network tunnel ---- */
	CHECK(pump_until(v, [](vm &x) { return x.tun_opens == 1; }));
	CHECK(wait_for([] { return mgtun_connected(&g_tun); }, 1000) && g_tun_ups == 1);
	send_response(v, 200, false, 2);
	/* the VM's batch: [u16 LE len][packet]... reaches the netif whole */
	const uint8_t batch_in[] = {4, 0, 'a', 'b', 'c', 'd', 3, 0, 'x', 'y', 'z'};
	tun_send(v, batch_in, sizeof(batch_in));
	CHECK(wait_for([] { return g_tun_rx.size() == 1; }, 1000));
	CHECK(g_tun_rx.size() == 1 && g_tun_rx[0] == std::vector<uint8_t>(batch_in, batch_in + sizeof(batch_in)));
	/* the netif's batch goes out as a body chunk on stream 2 */
	size_t cap = 0;
	uint8_t *b = mgtun_acquire(&g_tun, &cap);
	CHECK(b && cap == MGTUN_MAX_BATCH);
	std::vector<uint8_t> out(1500 * 5 + 10);
	for (size_t i = 0; i < out.size(); i++) {
		out[i] = (uint8_t)(i * 31 + 7);
	}
	memcpy(b, out.data(), out.size());
	CHECK(mgtun_commit(&g_tun, b, out.size(), 0));
	CHECK(pump_until(v, [](vm &x) { return x.tun_batches.size() == 1; }));
	CHECK(v.tun_batches.size() == 1 && v.tun_batches[0] == out);
	printf("tunnel: POST /api/gadget/tunnel on stream 2 only after the registration's ack (nothing in before it), a "
	       "VM batch to the netif, a %u B netif batch out: ok\n",
	       (unsigned)out.size());

	/* the VM closes the WebSocket */
	uint8_t code[2] = {0x03, 0xE8};
	write_ws(v, MGL_WS_CLOSE, code, 2);
	pthread_join(t, nullptr);
	CHECK(c.rc == MGL_ENDED && c.st.msgs_in >= 3 && c.st.msgs_out >= 3);
	CHECK(wait_for([] { return !mgc_on_wifi(); }, 1000) && !mgtun_connected(&g_tun));
	printf("full session: upgrade, Noise XX, the control stream and link.register (the command table) from the "
	       "command path over the bridge, registered, heartbeat, the tunnel both ways, the VM's close (%u in, %u out; "
	       "the tunnel down with it): ok\n",
	       (unsigned)c.st.msgs_in, (unsigned)c.st.msgs_out);
	close(sv[1]);
}

static void core_checks(void)
{
	char host[64], out[512];
	uint16_t port;
	CHECK(mgl_host_parse("hatch.metaaivm.com", host, sizeof(host), &port) == 0 && !strcmp(host, "hatch.metaaivm.com") && port == 443);
	CHECK(mgl_host_parse("wss://h.example:8443/v1/noise", host, sizeof(host), &port) == 0 && !strcmp(host, "h.example") && port == 8443);
	CHECK(mgl_host_parse("", host, sizeof(host), &port) < 0);
	CHECK(mgl_upgrade_request(out, sizeof(out), "h", "id", "bad\r\ntoken") < 0);
	CHECK(mgl_upgrade_request(out, sizeof(out), "h", "i\nd", "t") < 0);
	CHECK(mgl_upgrade_request(out, sizeof(out), "h", "", "t") < 0);
	CHECK(mgl_upgrade_request(out, sizeof(out), "h", "id", "t") > 0 &&
	      std::string(out).rfind("GET /v1/noise?vm_id=id HTTP/1.1\r\n", 0) == 0);
	/* encodeURIComponent's set stays; '&', '=' and '?' never reach the query */
	CHECK(mgl_upgrade_request(out, sizeof(out), "h", "a-_.!~*'()b&c=d?", "t") > 0 &&
	      std::string(out).rfind("GET /v1/noise?vm_id=a-_.!~*'()b%26c%3Dd%3F HTTP/1.1\r\n", 0) == 0);
	size_t hl = 0;
	CHECK(mgl_upgrade_status("HTTP/1.1 101 Switching", 22, &hl) == 0);
	CHECK(mgl_upgrade_status("HTTP/1.1 403 Forbidden\r\n\r\nxx", 28, &hl) == 403 && hl == 26);
	uint8_t hdr[14], mask[4] = {1, 2, 3, 4};
	size_t h = mgl_ws_header(hdr, MGL_WS_BINARY, 70000, mask);
	mgl_ws_t f;
	CHECK(h == 14 && mgl_ws_parse(hdr, h, &f) == 1 && f.len == 70000 && f.masked && f.head == 14);
	CHECK(mgl_ws_parse(hdr, 5, &f) == 0);
	uint8_t bad[4] = {0x89, 0x7E, 0x00, 0x80};   /* a ping longer than 125 */
	CHECK(mgl_ws_parse(bad, 4, &f) < 0);
	/* the bridge: queue order, wrap, room, sessions */
	static uint8_t oq[64], iq[64];
	mglc_t b;
	mglc_init(&b, nullptr, oq, sizeof(oq), iq, sizeof(iq));
	uint8_t msg[40], got[40];
	CHECK(mglc_session_id(&b, 1) == 0 && !mglc_send(&b, 1, msg, 1));
	uint32_t s1 = mglc_up(&b, 1);
	CHECK(s1 && mglc_session_id(&b, 1) == s1 && mglc_room(&b) == 60);
	bool order = true;
	for (int i = 0; i < 20; i++) {
		memset(msg, i, sizeof(msg));
		CHECK(mglc_send(&b, s1, msg, 25 + i % 5) && mglc_send(&b, s1, msg, 3));
		CHECK(!mglc_send(&b, s1, msg, 40));
		size_t n1 = mglc_next_out(&b, got, sizeof(got));
		order &= n1 == (size_t)(25 + i % 5) && got[0] == i;
		size_t n2 = mglc_next_out(&b, got, sizeof(got));
		order &= n2 == 3 && got[2] == i;
	}
	CHECK(order && mglc_next_out(&b, got, sizeof(got)) == 0);
	CHECK(mglc_in(&b, msg, 30) == 0 && mglc_in(&b, msg, 30) == 1 && mglc_in(&b, msg, 70) == -1);
	CHECK(mglc_next_len(&b, s1) == 30 && mglc_next_len(&b, s1 + 1) == 0 && mglc_take(&b, s1 + 1, got, sizeof(got)) == 0);
	CHECK(mglc_take(&b, s1, got, sizeof(got)) == 30 && mglc_next_len(&b, s1) == 0);
	/* one longer than the taker's buffer is dropped, never left blocking the queue */
	CHECK(mglc_in(&b, msg, 30) == 0 && mglc_in(&b, msg, 3) == 0 && mglc_take(&b, s1, got, 20) == 0 &&
	      mglc_take(&b, s1, got, 20) == 3 && mglc_next_len(&b, s1) == 0);
	mglc_end(&b, s1);
	CHECK(mglc_end_asked(&b) && mglc_session_id(&b, 1) == 0 && !mglc_send(&b, s1, msg, 1));
	uint32_t s2 = mglc_up(&b, 1);
	CHECK(s2 != s1 && !mglc_end_asked(&b) && !mglc_send(&b, s1, msg, 1) && mglc_send(&b, s2, msg, 1));
	/* a session opened for an owner that has changed since: never handed to the worker, and ended */
	CHECK(mglc_session_id(&b, 2) == 0 && mglc_end_asked(&b) && mglc_session_id(&b, 1) == 0 && !mglc_send(&b, s2, msg, 1));
	uint32_t s3 = mglc_up(&b, 2);
	CHECK(s3 && mglc_session_id(&b, 2) == s3);
	mglc_down(&b);
	CHECK(mglc_session_id(&b, 2) == 0 && mglc_next_out(&b, got, sizeof(got)) == 0);
	printf("link pieces (host parse, upgrade, WebSocket frames, the bridge's queues, sessions and their owner): ok\n");
}

/* The tunnel core on its own clock: its stream's lifecycle (nothing in while it isn't open, the keepalive timeout,
 * a Reset before the reopen only when the server still holds the old stream) and the packet checks. */
static uint32_t d_now;
static std::string d_emits;
static std::vector<std::vector<uint8_t>> d_rx;
static uint32_t d_clock(void *) { return d_now; }
static void d_packet(void *, const uint8_t *b, size_t n) { d_rx.emplace_back(b, b + n); }
static bool d_open(void *) { d_emits += 'O'; return true; }
static bool d_body(void *, const uint8_t *, size_t n) { d_emits += n == 1 ? 'P' : 'B'; return true; }
static bool d_reset(void *) { d_emits += 'R'; return true; }
static std::atomic<uint32_t> d_gen;
static uint32_t d_owner_gen(void *) { return d_gen; }

/* An owner change while a batch is being handed to the session (on another thread, as the board's owner lock runs
 * apart from the link task): the change reaches the tunnel's lock and waits there for the handoff, and nothing of the
 * former owner's is handed over after. The changer's own try of the lock says it found it held; no clock is read. */
static pthread_mutex_t d_mtx = PTHREAD_MUTEX_INITIALIZER, d_sync = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t d_cv = PTHREAD_COND_INITIALIZER;
static thread_local bool d_is_changer;
static bool d_changer_waiting, d_changed;   /* under d_sync */
static void d_lock(void *)
{
	if (d_is_changer) {
		if (pthread_mutex_trylock(&d_mtx) == 0) {
			return;   /* nobody held it */
		}
		pthread_mutex_lock(&d_sync);
		d_changer_waiting = true;
		pthread_cond_broadcast(&d_cv);
		pthread_mutex_unlock(&d_sync);
	}
	pthread_mutex_lock(&d_mtx);
}
static void d_unlock(void *) { pthread_mutex_unlock(&d_mtx); }
static mgtun_t *d_tun;
static pthread_t d_changer;
static bool d_thread_ok, d_saw_wait, d_changed_while_queued;
static int d_queued, d_queued_after_change, d_flushes;
static void *d_change(void *)
{
	d_is_changer = true;
	d_gen++;
	mgtun_owner_changed(d_tun);
	pthread_mutex_lock(&d_sync);
	d_changed = true;
	pthread_cond_broadcast(&d_cv);
	pthread_mutex_unlock(&d_sync);
	return nullptr;
}
static bool d_queue(void *, const uint8_t *, size_t)
{
	d_queued++;
	pthread_mutex_lock(&d_sync);
	d_queued_after_change += d_changed;
	pthread_mutex_unlock(&d_sync);
	if (d_queued == 1) {
		d_thread_ok = pthread_create(&d_changer, nullptr, d_change, nullptr) == 0;
		pthread_mutex_lock(&d_sync);
		while (d_thread_ok && !d_changer_waiting && !d_changed) {
			pthread_cond_wait(&d_cv, &d_sync);
		}
		d_saw_wait = d_changer_waiting;
		d_changed_while_queued = d_changed;
		pthread_mutex_unlock(&d_sync);
	}
	return true;
}
static bool d_flush(void *) { d_flushes++; return true; }

/* The inbound side: the board's handoff (mg_wifi_tunnel.c t_packet) checks the owner the stream opened for, then hands
 * each packet into lwIP. The first batch starts an owner change on another thread between its check and its handoff:
 * the change reaches the inbound hold and waits there, and the batch is handed in before the change is done. */
static pthread_mutex_t r_mtx = PTHREAD_MUTEX_INITIALIZER;
static void r_lock(void *)
{
	if (d_is_changer) {
		if (pthread_mutex_trylock(&r_mtx) == 0) {
			return;   /* nobody held it */
		}
		pthread_mutex_lock(&d_sync);
		d_changer_waiting = true;
		pthread_cond_broadcast(&d_cv);
		pthread_mutex_unlock(&d_sync);
	}
	pthread_mutex_lock(&r_mtx);
}
static void r_unlock(void *) { pthread_mutex_unlock(&r_mtx); }
static pthread_t r_changer;
static uint32_t r_open_gen;
static bool r_thread_ok, r_saw_wait, r_changed_mid;
static int r_handed, r_handed_after_change;
static void r_packet(void *, const uint8_t *, size_t)
{
	if (r_open_gen != d_gen) {
		return;   /* the owner changed since the stream opened: the former owner's VM reaches nothing */
	}
	if (!r_thread_ok) {
		r_thread_ok = pthread_create(&r_changer, nullptr, d_change, nullptr) == 0;
		pthread_mutex_lock(&d_sync);
		while (r_thread_ok && !d_changer_waiting && !d_changed) {
			pthread_cond_wait(&d_cv, &d_sync);
		}
		r_saw_wait = d_changer_waiting;
		r_changed_mid = d_changed;
		pthread_mutex_unlock(&d_sync);
	}
	pthread_mutex_lock(&d_sync);
	r_handed_after_change += d_changed;   /* into lwIP: NAPT's forward, or the gadget's own */
	pthread_mutex_unlock(&d_sync);
	r_handed++;
}
static bool d_send(void *c, const uint8_t *b, size_t n) { return d_queue(c, b, n) && d_flush(c); }

static std::vector<uint8_t> ip4(uint8_t proto, size_t transport, const uint8_t src[4], const uint8_t dst[4])
{
	std::vector<uint8_t> p(20 + transport, 0);
	p[0] = 0x45;
	p[2] = (uint8_t)(p.size() >> 8);
	p[3] = (uint8_t)p.size();
	p[8] = 64;
	p[9] = proto;
	memcpy(&p[12], src, 4);
	memcpy(&p[16], dst, 4);
	return p;
}

/* A packet as lwIP's ip4_frag sends it out of a netif of that MTU: its header on every fragment, the payload in
 * 8-byte units, more-fragments on all but the last. */
static std::vector<std::vector<uint8_t>> frag4(const std::vector<uint8_t> &p, size_t mtu)
{
	std::vector<std::vector<uint8_t>> out;
	size_t step = (mtu - 20) / 8 * 8;
	for (size_t at = 20; at < p.size(); at += step) {
		size_t n = p.size() - at < step ? p.size() - at : step, off = (at - 20) / 8;
		std::vector<uint8_t> f(p.begin(), p.begin() + 20);
		f.insert(f.end(), p.begin() + at, p.begin() + at + n);
		f[2] = (uint8_t)(f.size() >> 8);
		f[3] = (uint8_t)f.size();
		f[6] = (uint8_t)((at + n < p.size() ? 0x20 : 0) | (off >> 8));
		f[7] = (uint8_t)off;
		out.push_back(f);
	}
	return out;
}

/* An inbound batch's walk (what the board's t_packet runs in the inbound hold): the owner is checked before each
 * packet, so an owner change waiting for the hold waits for at most the packet in flight, and none of the former
 * owner's packets goes in after the generation moved, the rest of its batch dropped. */
static uint32_t w_open, w_now;
static int w_delivered, w_change_after;
static bool w_owner_ok(void *) { return w_open == w_now; }
static bool w_deliver(void *, const uint8_t *, size_t)
{
	if (++w_delivered == w_change_after) {
		w_now++;   /* an owner change, waiting at the hold, takes over once this packet is in */
	}
	return true;
}
static void walk_checks(void)
{
	const uint8_t vm[4] = {10, 42, 0, 2}, lan[4] = {192, 168, 1, 20};
	uint32_t vm_a;
	memcpy(&vm_a, vm, 4);
	std::vector<uint8_t> p = ip4(17, 8, vm, lan), batch;
	for (int i = 0; i < 4; i++) {
		batch.push_back((uint8_t)p.size());
		batch.push_back(0);
		batch.insert(batch.end(), p.begin(), p.end());
	}
	mgtun_walk_t w;
	w_open = w_now = 3;
	w_delivered = 0;
	w_change_after = 0;
	mgtun_batch_walk(batch.data(), batch.size(), vm_a, w_owner_ok, w_deliver, nullptr, &w);
	CHECK(w.delivered == 4 && w.dropped == 0 && w.bytes == 4 * p.size() && !w.malformed && w.at == batch.size());
	w_delivered = 0;
	w_change_after = 1;   /* the owner moves once the first packet is in */
	mgtun_batch_walk(batch.data(), batch.size(), vm_a, w_owner_ok, w_deliver, nullptr, &w);
	CHECK(w_delivered == 1 && w.delivered == 1 && w.dropped == 3);
	w_open = w_now;
	std::vector<uint8_t> bad = batch;
	bad.resize(bad.size() - 1);   /* the last packet's length past the batch */
	w_delivered = 0;
	w_change_after = 0;
	mgtun_batch_walk(bad.data(), bad.size(), vm_a, w_owner_ok, w_deliver, nullptr, &w);
	CHECK(w.delivered == 3 && w.malformed);
}

static void tunnel_checks(void)
{
	mgtun_t t;
	mgtun_ops_t ops = {nullptr, nullptr, nullptr, d_clock, d_packet, nullptr, nullptr};
	mgtun_emit_t e = {nullptr, d_open, d_body, d_reset};
	mgtun_init(&t, &ops, g_tun_slots);
	const uint8_t batch[] = {2, 0, 'h', 'i'}, pong = MGTUN_SENTINEL;
	d_now = 1000;
	mgtun_inbound(&t, batch, sizeof(batch));
	CHECK(d_rx.empty() && t.drops_in == 1);   /* unsolicited: nothing was opened */
	CHECK(mgtun_session_up(&t, &e) && d_emits == "O" && mgtun_connected(&t));
	mgtun_inbound(&t, batch, sizeof(batch));
	mgtun_inbound(&t, &pong, 1);
	CHECK(d_rx.size() == 1 && t.pongs == 1);
	/* nothing in for the keepalive timeout: down, and the server still holds the stream: a Reset, then the open */
	d_now += MGTUN_KA_INTERVAL_MS;
	mgtun_tick(&t, &e);
	CHECK(d_emits == "OP" && mgtun_connected(&t));
	d_now += MGTUN_KA_TIMEOUT_MS;
	mgtun_tick(&t, &e);
	CHECK(!mgtun_connected(&t) && t.timeouts == 1);
	mgtun_inbound(&t, batch, sizeof(batch));
	CHECK(d_rx.size() == 1 && t.drops_in == 2);   /* nothing in while it's down */
	CHECK(mgtun_maybe_reopen(&t, &e) && d_emits == "OPRO" && mgtun_connected(&t));
	/* the VM dropped the stream itself (its Reset or a refusal): opened again after the interval, with no Reset */
	mgtun_down(&t, "the VM reset the tunnel stream");
	d_now += MGTUN_REOPEN_MS - 1;
	CHECK(mgtun_maybe_reopen(&t, &e) && d_emits == "OPRO" && !mgtun_connected(&t));
	d_now += 1;
	CHECK(mgtun_maybe_reopen(&t, &e) && d_emits == "OPROO" && mgtun_connected(&t));
	/* a batch being filled when the stream went: not sent on the next one */
	size_t cap = 0;
	uint8_t *fill = mgtun_acquire(&t, &cap);
	uint32_t drops = t.drops;
	mgtun_down(&t, "the session ended");
	d_now += MGTUN_REOPEN_MS;
	CHECK(fill && mgtun_maybe_reopen(&t, &e) && mgtun_connected(&t) && !mgtun_commit(&t, fill, 4, 0) &&
	      t.drops == drops + 1);
	/* a batch queued for an owner who no longer holds when it goes out: dropped, never sent; the next owner's goes */
	t.ops.owner_gen = d_owner_gen;
	d_gen = 7;
	uint8_t *old = mgtun_acquire(&t, &cap);
	memcpy(old, batch, sizeof(batch));
	CHECK(old && mgtun_commit(&t, old, sizeof(batch), 7));
	d_gen = 8;
	size_t emits = d_emits.size();
	drops = t.drops;
	CHECK(mgtun_pump(&t, &e, 4) == 0 && d_emits.size() == emits && t.drops == drops + 1);
	uint8_t *cur = mgtun_acquire(&t, &cap);
	memcpy(cur, batch, sizeof(batch));
	CHECK(cur && mgtun_commit(&t, cur, sizeof(batch), 8) && mgtun_pump(&t, &e, 4) == 1 && d_emits.size() == emits + 1);
	/* the owner changes while the first of two batches is being handed over: the change waits for it, the second is
	 * dropped, nothing of the former owner's is handed over once the change is done */
	t.ops.lock = d_lock;
	t.ops.unlock = d_unlock;
	d_tun = &t;
	mgtun_emit_t e2 = {nullptr, d_open, d_send, d_reset, d_queue, d_flush};
	uint8_t *b1 = mgtun_acquire(&t, &cap);
	memcpy(b1, batch, sizeof(batch));
	CHECK(b1 && mgtun_commit(&t, b1, sizeof(batch), 8));
	uint8_t *b2 = mgtun_acquire(&t, &cap);
	memcpy(b2, batch, sizeof(batch));
	CHECK(b2 && mgtun_commit(&t, b2, sizeof(batch), 8));
	drops = t.drops;
	int pumped = mgtun_pump(&t, &e2, 4);
	CHECK(d_thread_ok);
	if (d_thread_ok) {
		pthread_join(d_changer, nullptr);
	}
	CHECK(pumped == 1 && d_queued == 1 && d_flushes == 1 && t.drops == drops + 1);
	CHECK(d_saw_wait && !d_changed_while_queued && d_queued_after_change == 0 && d_changed);
	t.ops.lock = t.ops.unlock = nullptr;

	/* the owner changes while an inbound batch is between its owner check and its handoff into lwIP */
	t.ops.rx_lock = r_lock;
	t.ops.rx_unlock = r_unlock;
	t.ops.packet = r_packet;
	r_open_gen = d_gen;
	pthread_mutex_lock(&d_sync);
	d_changer_waiting = d_changed = false;
	pthread_mutex_unlock(&d_sync);
	mgtun_inbound(&t, batch, sizeof(batch));
	CHECK(r_thread_ok);
	if (r_thread_ok) {
		pthread_join(r_changer, nullptr);
	}
	CHECK(r_saw_wait && !r_changed_mid && r_handed == 1 && r_handed_after_change == 0 && d_changed &&
	      d_gen == r_open_gen + 1);
	mgtun_inbound(&t, batch, sizeof(batch));
	CHECK(r_handed == 1);   /* the next batch, the former owner's VM's: never handed in */
	t.ops.rx_lock = t.ops.rx_unlock = nullptr;
	t.ops.packet = d_packet;
	t.ops.owner_gen = nullptr;
	walk_checks();

	/* the packet checks (network order: the bytes as they sit in the packet) */
	const uint8_t vm[4] = {10, 42, 0, 2}, other[4] = {10, 42, 0, 9}, lan[4] = {192, 168, 1, 20};
	uint32_t vm_a;
	memcpy(&vm_a, vm, 4);
	std::vector<uint8_t> tcp = ip4(6, 20, vm, lan), udp = ip4(17, 8, vm, lan), gre = ip4(47, 8, vm, lan);
	CHECK(mgtun_vm_packet_ok(tcp.data(), tcp.size(), vm_a) && mgtun_vm_packet_ok(udp.data(), udp.size(), vm_a) &&
	      mgtun_vm_packet_ok(gre.data(), gre.size(), vm_a));
	/* a packet an ICMP error would answer (a protocol the gadget doesn't take, to 10.42.0.1; a TTL run out on the
	 * way to the LAN) quotes its first 28 bytes: one shorter never goes in */
	const uint8_t gadget[4] = {10, 42, 0, 1};
	std::vector<uint8_t> bare = ip4(47, 0, vm, gadget), seven = ip4(47, 7, vm, gadget), eight = ip4(47, 8, vm, gadget);
	std::vector<uint8_t> bare_lan = ip4(47, 0, vm, lan);
	CHECK(!mgtun_vm_packet_ok(bare.data(), bare.size(), vm_a) && !mgtun_vm_packet_ok(seven.data(), seven.size(), vm_a) &&
	      !mgtun_vm_packet_ok(bare_lan.data(), bare_lan.size(), vm_a) &&
	      mgtun_vm_packet_ok(eight.data(), eight.size(), vm_a));
	std::vector<uint8_t> opt = ip4(47, 8, vm, gadget);
	opt.insert(opt.begin() + 20, 4, 0);   /* a header with options (24 bytes): still 8 bytes after it */
	opt[0] = 0x46;
	opt[2] = (uint8_t)(opt.size() >> 8);
	opt[3] = (uint8_t)opt.size();
	CHECK(mgtun_vm_packet_ok(opt.data(), opt.size(), vm_a));
	opt.resize(opt.size() - 1);
	opt[3] = (uint8_t)opt.size();
	CHECK(!mgtun_vm_packet_ok(opt.data(), opt.size(), vm_a));   /* 7 bytes after its options */
	/* a fragment never goes in: to the gadget it would wait in lwIP's reassembly past an owner change (and its expiry
	 * quote the former owner's bytes to the next VM); NAPT can't translate one past the first */
	std::vector<uint8_t> first = ip4(17, 16, vm, gadget), later = ip4(17, 16, vm, gadget), to_lan = ip4(17, 16, vm, lan);
	first[6] = 0x20;   /* more fragments, offset 0 */
	later[7] = 0x02;   /* offset 16 bytes, the last */
	to_lan[6] = 0x20;
	std::vector<uint8_t> df = ip4(17, 16, vm, gadget);
	df[6] = 0x40;   /* don't fragment: whole */
	CHECK(!mgtun_vm_packet_ok(first.data(), first.size(), vm_a) && !mgtun_vm_packet_ok(later.data(), later.size(), vm_a) &&
	      !mgtun_vm_packet_ok(to_lan.data(), to_lan.size(), vm_a));
	CHECK(mgtun_vm_packet_ok(df.data(), df.size(), vm_a));
	std::vector<uint8_t> spoof = ip4(6, 20, other, lan), short_tcp = ip4(6, 10, vm, lan), short_icmp = ip4(1, 4, vm, lan);
	CHECK(!mgtun_vm_packet_ok(spoof.data(), spoof.size(), vm_a) && !mgtun_vm_packet_ok(short_tcp.data(), short_tcp.size(), vm_a) &&
	      !mgtun_vm_packet_ok(short_icmp.data(), short_icmp.size(), vm_a));
	CHECK(!mgtun_vm_packet_ok(tcp.data(), tcp.size() - 1, vm_a));   /* its total length past the batch's packet */
	std::vector<uint8_t> bad = tcp;
	bad[0] = 0x44;   /* a header shorter than 20 */
	CHECK(!mgtun_vm_packet_ok(bad.data(), bad.size(), vm_a));
	bad = tcp;
	bad[0] = 0x65;   /* not IPv4 */
	CHECK(!mgtun_vm_packet_ok(bad.data(), bad.size(), vm_a));

	/* the owner's flows: what NAPT hands the VM after an owner change (its mappings outlive it) */
	static mgtun_flows_t fl;
	const uint8_t own[4] = {10, 42, 0, 1};
	uint32_t own_a;
	memcpy(&own_a, own, 4);
	auto port = [](std::vector<uint8_t> &p, size_t at, uint16_t v) {
		p[at] = (uint8_t)(v >> 8);
		p[at + 1] = (uint8_t)v;
	};
	std::vector<uint8_t> syn = ip4(6, 20, vm, lan), udp_out = ip4(17, 8, vm, lan), echo = ip4(1, 8, vm, lan);
	port(syn, 20, 40000);
	syn[33] = 0x02;
	port(udp_out, 20, 50000);
	echo[20] = 8;
	port(echo, 24, 7);
	std::vector<uint8_t> ack = syn, synack = syn, udp_low = udp_out;
	ack[33] = 0x10;
	synack[33] = 0x12;
	port(udp_low, 20, 123);
	CHECK(mgtun_flow_opened(ack.data(), ack.size()) == MGTUN_FLOW_NONE &&
	      mgtun_flow_opened(synack.data(), synack.size()) == MGTUN_FLOW_NONE &&
	      mgtun_flow_opened(udp_low.data(), udp_low.size()) == MGTUN_FLOW_NONE);   /* NAPT makes no mapping for them */
	mgtun_flows_add(&fl, 5, mgtun_flow_opened(syn.data(), syn.size()));
	mgtun_flows_add(&fl, 5, mgtun_flow_opened(udp_out.data(), udp_out.size()));
	mgtun_flows_add(&fl, 5, mgtun_flow_opened(echo.data(), echo.size()));
	/* the home-network device's replies, as NAPT rewrites them: to the VM's port or echo id */
	std::vector<uint8_t> r_tcp = ip4(6, 20, lan, vm), r_udp = ip4(17, 8, lan, vm), r_echo = ip4(1, 8, lan, vm);
	port(r_tcp, 22, 40000);
	port(r_udp, 22, 50000);
	port(r_echo, 24, 7);
	std::vector<uint8_t> r_other = r_tcp, from_own = ip4(6, 20, own, vm), unreach = ip4(1, 8, lan, vm);
	port(r_other, 22, 40001);
	unreach[20] = 3;
	auto ok = [&](uint32_t gen, const std::vector<uint8_t> &p) {
		return mgtun_flows_reply_ok(&fl, gen, p.data(), p.size(), own_a);
	};
	CHECK(ok(5, r_tcp) && ok(5, r_udp) && ok(5, r_echo) && !ok(5, r_other) && ok(5, from_own) && ok(5, unreach));
	CHECK(!mgtun_flows_reply_ok(&fl, 5, r_udp.data(), 25, own_a));   /* no whole UDP header: never */
	/* a new owner: the former owner's flows reach nothing; the gadget's own packets still go */
	CHECK(!ok(6, r_tcp) && !ok(6, r_udp) && !ok(6, r_echo) && ok(6, from_own));
	mgtun_flows_add(&fl, 5, mgtun_flow_opened(syn.data(), syn.size()));   /* late, for the former owner */
	CHECK(!ok(6, r_tcp) && !ok(5, r_tcp));
	/* the new owner's VM opens a flow from the same UDP port: NAPT points that mapping at it, its replies go */
	mgtun_flows_add(&fl, 6, mgtun_flow_opened(udp_out.data(), udp_out.size()));
	CHECK(ok(6, r_udp) && !ok(6, r_tcp) && !ok(6, r_echo));
	/* a reply over the tunnel's MTU (1280) with Don't Fragment clear: lwIP sends it on in fragments, and only the
	 * first holds the port or the echo id. 1400 bytes are 1276 and 144; the later one goes as the first did, not by
	 * what its payload would be taken for as ports (fill, over and over, so a later fragment starts with it) */
	const uint8_t lan2[4] = {192, 168, 1, 21};
	auto reply = [&](uint8_t proto, const uint8_t *from, uint16_t to, uint16_t id, uint16_t fill) {
		std::vector<uint8_t> p = ip4(proto, 1380, from, vm);
		port(p, 4, id);
		port(p, proto == 1 ? 24 : 22, to);
		for (size_t i = 28; i < p.size(); i += 2) {
			port(p, i, fill);
		}
		return frag4(p, 1280);
	};
	auto opened = reply(17, lan, 50000, 1, 50001), closed = reply(17, lan, 50001, 2, 50000);
	CHECK(opened.size() == 2 && opened[0].size() == 1276 && opened[1].size() == 144);
	CHECK(ok(6, opened[0]) && ok(6, opened[1]));
	CHECK(!ok(6, closed[0]) && !ok(6, closed[1]));   /* a port the VM didn't open: neither, whatever the payload */
	auto echo_closed = reply(1, lan, 7, 3, 0x0800);   /* an echo reply to an id that isn't the new owner's */
	CHECK(!ok(6, echo_closed[0]) && !ok(6, echo_closed[1]));
	/* a later fragment with no first of its own: another datagram's (its IP id), another device's, or one that came
	 * before its first; and the gadget's own always goes */
	auto next = reply(17, lan, 50000, 4, 50000), dev2 = reply(17, lan2, 50000, 1, 50000);
	auto mine = reply(17, own, 9, 5, 9);
	CHECK(ok(6, opened[0]) && !ok(6, next[1]) && !ok(6, dev2[1]) && ok(6, mine[1]));
	CHECK(ok(6, next[0]) && ok(6, next[1]));
	/* the same device, the same IP id, on a flow the VM didn't open: nothing goes on the last datagram's account */
	auto reused = reply(17, lan, 50001, 4, 50000);
	CHECK(!ok(6, reused[0]) && !ok(6, reused[1]));
	/* the owner changes between a datagram's fragments: the rest doesn't go */
	CHECK(ok(6, opened[0]) && !ok(7, opened[1]) && !ok(6, opened[1]));
	printf("tunnel core (deterministic): nothing in before the open or while down, keepalive timeout, a Reset before "
	       "the reopen only after a timeout, a batch filled for a stream that went never sent on the next, a former "
	       "owner's batch never sent, an owner change waiting for the batch being handed over; packet checks "
	       "(the VM's source, whole headers, NAPT's short packets); after an owner change NAPT's replies reach the VM "
	       "only on flows it opened for the new owner, a reply fragmented at the tunnel's MTU whole on one and not at "
	       "all off one: ok\n");
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);   /* each line as it comes, piped too */
	srand(1234);
	int xr = mgn_x25519_selftest();
	if (xr) {
		fprintf(stderr, "x25519 selftest step %d\n", xr);
	}
	CHECK(xr == 0);
	uint8_t gbuf[64];
	CHECK(mgn_gcm_selftest(gbuf) == 0);
	printf("X25519 (HACL*) against RFC 7748 6.1, zero point refused; AES-256-GCM known answer: ok\n");
	core_checks();
	tunnel_checks();

	mglc_ops_t lops = {nullptr, lc_lock, lc_unlock, nullptr};
	mglc_init(&g_lc, &lops, g_outq, sizeof(g_outq), g_inq, sizeof(g_inq));
	mgc_ops_t ops = {};
	ops.now_ms = b_now;
	ops.session_id = b_zero;
	ops.client_max = b_zero;
	ops.room = b_room;
	ops.send = b_send;
	ops.next_len = b_next;
	ops.take = b_take;
	ops.request = b_request;
	ops.log = b_log;
	mgc_init(&ops);
	mgc_set_identity(&ID);
	CHECK(mgc_register(&C_ECHO) == 0);
	mgc_carrier_t wc = {nullptr, w_sid, MGN_RAW_MAX, w_room, w_send, w_next, w_take, w_end, w_registered};
	mgc_set_wifi(&wc);
	pthread_t w;
	pthread_create(&w, nullptr, worker_thread, nullptr);

	mgtun_ops_t tops = {nullptr, t_lock, t_unlock, t_now, t_packet, t_link, t_log};
	mgtun_init(&g_tun, &tops, g_tun_slots);
	run(FULL);
	run(AUTH_401);
	run(UPGRADE_500);
	run(BAD_MSG2);
	run(CTRL_REFUSED);
	run(REG_REJECTED);
	run(REG_PENDING);
	run(SILENT);
	run(STALE_OWNER);
	run(FULL);   /* the new owner's next try runs as before */
	g_worker_stop = true;
	pthread_join(w, nullptr);
	if (g_fail) {
		fprintf(stderr, "%d checks failed\n", g_fail);
		return 1;
	}
	printf("PASS link session\n");
	return 0;
}
