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

/* One session of the gadget with its Muse VM over a byte stream (mg_link_session.h). */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "mg_link_session.h"
#include "mg_noise.h"

#define HEADROOM 14                               /* a client WebSocket header at most */
#define TX_CAP (HEADROOM + MGN_OUT_MAX)
#define RX_CAP (MGN_IN_MAX + 64 + 16 + 14 + 4096) /* a sealed transport frame and its header, and room behind it */
#define POLL_MS 50
#define STEP_OK (-1)                              /* the upgrade or the handshake went through: no enum mgl_result */

typedef struct {
	const mgl_io_t *io;
	const mgl_params_t *p;
	mgl_state_t *st;
	mgn_t *n;
	uint8_t *rx;
	size_t rx_len;
	uint8_t *tx;
	uint8_t *msg;              /* the next outbound message, out of the bridge */
	uint32_t last_tx;
	uint32_t last_rx;          /* when bytes last came from the VM */
	uint32_t last_ping;        /* when the last keepalive ping went */
	int ended;                 /* a result decided while reading, or -1 */
	const uint8_t *held;       /* an inbound envelope waiting for room in the bridge (in mgn's buffer) */
	size_t held_len;
	bool tun_opened;           /* the tunnel's first open on this session (after the registration's ack) */
} sess_t;

const char *mgl_result_name(enum mgl_result r)
{
	static const char *const n[] = {"ended", "failed", "VM token refused", "stopped"};
	return (unsigned)r < sizeof(n) / sizeof(n[0]) ? n[r] : "?";
}

const char *mgl_phase_name(enum mgl_phase ph)
{
	static const char *const n[] = {"idle", "upgrading", "handshaking", "up"};
	return (unsigned)ph < sizeof(n) / sizeof(n[0]) ? n[ph] : "?";
}

static void logf_(sess_t *s, int level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void logf_(sess_t *s, int level, const char *fmt, ...)
{
	char line[200];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (s->io->log) {
		s->io->log(level, line);
	}
}

static void set_why(sess_t *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_why(sess_t *s, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(s->st->why, sizeof(s->st->why), fmt, ap);
	va_end(ap);
}

static bool due(uint32_t at, uint32_t now)
{
	return (int32_t)(now - at) >= 0;
}

/* Sends a WebSocket frame whose payload already sits at s->tx + HEADROOM. */
static int send_inplace(sess_t *s, uint8_t opcode, size_t len)
{
	uint8_t hdr[14], mask[4];
	if (s->io->random(mask, 4) != 0) {
		return -1;
	}
	size_t h = mgl_ws_header(hdr, opcode, len, mask);
	uint8_t *payload = s->tx + HEADROOM;
	mgl_ws_mask(payload, len, mask, 0);
	memcpy(payload - h, hdr, h);
	int rc = s->io->write(s->io->ctx, payload - h, h + len);
	s->last_tx = s->io->now_ms();
	return rc;
}

static int send_frame(sess_t *s, uint8_t opcode, const uint8_t *data, size_t len)
{
	if (len > MGN_OUT_MAX) {
		return -1;
	}
	if (len) {
		memcpy(s->tx + HEADROOM, data, len);
	}
	return send_inplace(s, opcode, len);
}

/* Sends everything the Noise session has queued. */
static int flush(sess_t *s)
{
	while (mgn_has_out(s->n)) {
		int k = mgn_out(s->n, s->tx + HEADROOM, MGN_OUT_MAX);
		if (k < 0 || send_inplace(s, MGL_WS_BINARY, (size_t)k) < 0) {
			logf_(s, 2, "send failed (%s)", k < 0 ? mgn_last_error(s->n) : "connection");
			return -1;
		}
	}
	return 0;
}

/* Reads more stream bytes into s->rx: > 0 got some, 0 nothing within timeout_ms, < 0 closed. */
static int fill(sess_t *s, uint32_t timeout_ms)
{
	if (s->rx_len >= RX_CAP) {
		return -2;
	}
	int r = s->io->read(s->io->ctx, s->rx + s->rx_len, RX_CAP - s->rx_len, timeout_ms);
	if (r > 0) {
		s->rx_len += (size_t)r;
		s->last_rx = s->io->now_ms();
	}
	return r;
}

static void consume(sess_t *s, size_t n)
{
	memmove(s->rx, s->rx + n, s->rx_len - n);
	s->rx_len -= n;
}

/* The next data frame's payload (unmasked in place at *payload, *len), answering pings on the way. 1 got one,
 * 0 none within timeout_ms, < 0 the connection ended (s->ended says how). Consume with consume(s, *frame_len). */
static int next_frame(sess_t *s, uint32_t timeout_ms, uint8_t **payload, size_t *len, size_t *frame_len)
{
	uint32_t until = s->io->now_ms() + timeout_ms;
	for (;;) {
		mgl_ws_t f;
		int pr = mgl_ws_parse(s->rx, s->rx_len, &f);
		if (pr < 0) {
			set_why(s, "a malformed WebSocket frame");
			s->ended = MGL_FAILED;
			return -1;
		}
		if (pr > 0 && f.head + f.len > RX_CAP) {
			set_why(s, "a %llu B WebSocket frame (over %u B)", (unsigned long long)f.len, (unsigned)RX_CAP);
			s->ended = MGL_FAILED;
			return -1;
		}
		if (pr > 0 && s->rx_len >= f.head + f.len) {
			uint8_t *p = s->rx + f.head;
			size_t l = (size_t)f.len;
			if (f.masked) {
				mgl_ws_mask(p, l, f.mask, 0);
			}
			if (f.opcode == MGL_WS_PING) {
				s->st->pings++;
				uint8_t copy[125];
				memcpy(copy, p, l);
				consume(s, f.head + l);
				if (send_frame(s, MGL_WS_PONG, copy, l) < 0) {
					set_why(s, "the connection closed");
					s->ended = MGL_FAILED;
					return -1;
				}
				continue;
			}
			if (f.opcode == MGL_WS_PONG) {
				s->st->pongs++;
				consume(s, f.head + l);
				continue;
			}
			if (f.opcode == MGL_WS_CLOSE) {
				int code = l >= 2 ? (p[0] << 8) | p[1] : 0;
				set_why(s, "the VM closed the WebSocket (%d)", code);
				s->ended = MGL_ENDED;
				return -1;
			}
			if (!f.fin || f.opcode != MGL_WS_BINARY) {
				set_why(s, "an unexpected WebSocket frame (opcode %u%s)", f.opcode, f.fin ? "" : ", fragmented");
				s->ended = MGL_FAILED;
				return -1;
			}
			*payload = p;
			*len = l;
			*frame_len = f.head + l;
			return 1;
		}
		uint32_t now = s->io->now_ms();
		if (due(until, now)) {
			return 0;
		}
		int r = fill(s, until - now);
		if (r < 0) {
			set_why(s, "the connection closed");
			s->ended = MGL_FAILED;
			return -1;
		}
	}
}

/* The upgrade: STEP_OK, else the result. */
static int upgrade(sess_t *s)
{
	const mgl_params_t *p = s->p;
	size_t cap = 512 + 3 * strlen(p->vm_id) + strlen(p->vm_token) + strlen(p->host);
	char *req = s->io->alloc(cap);
	if (!req) {
		set_why(s, "no memory");
		return MGL_FAILED;
	}
	int n = mgl_upgrade_request(req, cap, p->host, p->vm_id, p->vm_token);
	int wr = n > 0 ? s->io->write(s->io->ctx, (const uint8_t *)req, (size_t)n) : -1;
	memset(req, 0, cap);
	s->io->release(req);
	if (n <= 0) {
		set_why(s, "no upgrade request (missing VM id or token)");
		return MGL_FAILED;
	}
	if (wr < 0) {
		set_why(s, "the connection closed");
		return MGL_FAILED;
	}
	uint32_t until = s->io->now_ms() + p->io_timeout_ms;
	for (;;) {
		size_t head = 0;
		int st = mgl_upgrade_status((const char *)s->rx, s->rx_len, &head);
		if (st != 0) {
			s->st->upgrade_status = st;
			if (st == 101) {
				consume(s, head);
				return STEP_OK;
			}
			set_why(s, st < 0 ? "the upgrade's answer isn't HTTP" : "upgrade refused (HTTP %d)", st);
			return st == 401 || st == 403 ? MGL_AUTH_REFUSED : MGL_FAILED;
		}
		uint32_t now = s->io->now_ms();
		if (due(until, now) || s->rx_len >= 4096) {
			set_why(s, s->rx_len >= 4096 ? "the upgrade's answer is too long" : "no upgrade answer");
			return MGL_FAILED;
		}
		if (fill(s, until - now) < 0) {
			set_why(s, "the connection closed during the upgrade");
			return MGL_FAILED;
		}
	}
}

/* The Noise XX handshake: STEP_OK, else the result. */
static int handshake(sess_t *s)
{
	int k = mgn_msg1(s->n, s->tx + HEADROOM, MGN_OUT_MAX);
	if (k <= 0 || send_inplace(s, MGL_WS_BINARY, (size_t)k) < 0) {
		set_why(s, "handshake message 1: %s", k <= 0 ? mgn_last_error(s->n) : "connection");
		return MGL_FAILED;
	}
	uint8_t *pl;
	size_t len, fl;
	int r = next_frame(s, s->p->io_timeout_ms, &pl, &len, &fl);
	if (r <= 0) {
		if (r == 0) {
			set_why(s, "no handshake message 2");
		}
		return r == 0 ? MGL_FAILED : s->ended;
	}
	int rc = mgn_msg2(s->n, pl, len);
	consume(s, fl);
	if (rc != 0) {
		set_why(s, "handshake message 2: %s", mgn_last_error(s->n));
		return MGL_FAILED;
	}
	k = mgn_msg3(s->n, s->tx + HEADROOM, MGN_OUT_MAX);
	if (k <= 0 || send_inplace(s, MGL_WS_BINARY, (size_t)k) < 0) {
		set_why(s, "handshake message 3: %s", k <= 0 ? mgn_last_error(s->n) : "connection");
		return MGL_FAILED;
	}
	return STEP_OK;
}

/* Everything the command path has queued, one message at a time through the Noise session. 0, or < 0. */
static int pump_out(sess_t *s)
{
	mglc_t *c = s->p->carrier;
	while (!mgn_has_out(s->n)) {
		size_t k = mglc_next_out(c, s->msg, MGN_RAW_MAX);
		if (!k) {
			return 0;
		}
		if (mgn_raw_out(s->n, s->msg, k) != 0 || flush(s) != 0) {
			set_why(s, "a %u B message didn't go out (%s)", (unsigned)k, mgn_last_error(s->n));
			return -1;
		}
		s->st->msgs_out++;
	}
	return flush(s);
}

/* An inbound message into the bridge: true when it went (or there was none). */
static bool hand_in(sess_t *s)
{
	if (!s->held) {
		return true;
	}
	int r = mglc_in(s->p->carrier, s->held, s->held_len);
	if (r == 1) {
		return false;
	}
	if (r < 0) {
		logf_(s, 1, "a %u B message from the VM is too big for the command path: dropped", (unsigned)s->held_len);
	} else {
		s->st->msgs_in++;
	}
	s->held = NULL;
	s->held_len = 0;
	return true;
}

/* ---- the tunnel's emit (on this task, between whole messages) ---- */

static bool tun_open_stream(void *ctx)
{
	sess_t *s = ctx;
	if (mgn_request_out(s->n, MGN_SERVICE_GADGET, MGTUN_STREAM, "POST", MGTUN_PATH) != 0 || flush(s) != 0) {
		logf_(s, 1, "POST " MGTUN_PATH " didn't go (%s)", mgn_last_error(s->n));
		return false;
	}
	return true;
}

static bool tun_send_body(void *ctx, const uint8_t *data, size_t len)
{
	sess_t *s = ctx;
	if (mgn_body_out(s->n, MGN_SERVICE_GADGET, MGTUN_STREAM, data, len, false) != 0 || flush(s) != 0) {
		return false;
	}
	s->st->tun_out++;
	return true;
}

/* A batch: queued in the Noise session (no I/O), then flushed (mgtun_pump). */
static bool tun_queue_body(void *ctx, const uint8_t *data, size_t len)
{
	sess_t *s = ctx;
	if (mgn_body_out(s->n, MGN_SERVICE_GADGET, MGTUN_STREAM, data, len, false) != 0) {
		return false;
	}
	s->st->tun_out++;
	return true;
}

static bool tun_flush(void *ctx)
{
	return flush(ctx) == 0;
}

static bool tun_reset_stream(void *ctx)
{
	sess_t *s = ctx;
	return mgn_reset_out(s->n, MGN_SERVICE_GADGET, MGTUN_STREAM, "tunnel reopen") == 0 && flush(s) == 0;
}

/* A frame on stream 2: the tunnel's. Bodies only once this session's registration is acknowledged and its open went
 * out (mgtun_inbound also drops them while the stream is down, reset or refused). */
static void tun_frame(sess_t *s, const mgn_info_t *fi)
{
	mgtun_t *t = s->p->tunnel;
	if (fi->kind == MGN_F_BODY) {
		if (s->tun_opened && mglc_registered(s->p->carrier)) {
			mgtun_inbound(t, fi->data, fi->len);
		} else {
			t->drops_in++;
		}
	} else if (fi->kind == MGN_F_RESET) {
		mgtun_down(t, "the VM reset the tunnel stream");
	} else if (fi->kind == MGN_F_RESPONSE) {
		logf_(s, 0, "tunnel stream: HTTP %d", fi->status);
		if (fi->status != 200) {
			char why[48];
			snprintf(why, sizeof(why), "the VM refused the tunnel (%d)", fi->status);
			mgtun_down(t, why);
		}
	}
}

static int tun_step(sess_t *s, const mgtun_emit_t *e)
{
	mgtun_t *t = s->p->tunnel;
	if (!t) {
		return 0;
	}
	if (!s->tun_opened && mglc_registered(s->p->carrier)) {
		s->tun_opened = true;
		if (!mgtun_session_up(t, e) && !mgn_established(s->n)) {
			set_why(s, "the tunnel's open broke the Noise session");
			return -1;
		}
	}
	if (!s->tun_opened) {
		return 0;
	}
	if (!mglc_registered(s->p->carrier)) {
		/* the registration was withdrawn: the tunnel goes with it (a Reset first when it opens again) */
		if (mgtun_connected(t)) {
			t->needs_reset = true;
			mgtun_down(t, "the registration was withdrawn");
		}
		return 0;
	}
	if (!mgtun_maybe_reopen(t, e)) {
		set_why(s, "the tunnel's reset didn't go out");
		return -1;
	}
	if (mgtun_pump(t, e, 4) < 0) {
		set_why(s, "a tunnel batch didn't go out (%s)", mgn_last_error(s->n));
		return -1;
	}
	mgtun_tick(t, e);
	if (!mgn_established(s->n)) {
		set_why(s, "the Noise session failed");
		return -1;
	}
	return 0;
}

static int run_up(sess_t *s)
{
	const mgl_params_t *p = s->p;
	mgtun_emit_t emit = {s, tun_open_stream, tun_send_body, tun_reset_stream, tun_queue_body, tun_flush};
	for (;;) {
		if (s->io->stop && s->io->stop(s->io->ctx)) {
			set_why(s, "stopped");
			return MGL_STOPPED;
		}
		if (mglc_end_asked(p->carrier)) {
			set_why(s, "the command path ended the session");
			return MGL_ENDED;
		}
		if (pump_out(s) != 0) {
			return MGL_FAILED;
		}
		if (tun_step(s, &emit) != 0) {
			return MGL_FAILED;
		}
		if (!hand_in(s)) {
			if (s->io->sleep_ms) {
				s->io->sleep_ms(POLL_MS);   /* the worker takes it soon */
			}
			continue;
		}
		uint8_t *pl;
		size_t len, fl;
		int r = next_frame(s, POLL_MS, &pl, &len, &fl);
		if (r < 0) {
			return s->ended;
		}
		if (r > 0) {
			mgn_info_t fi;
			int k = mgn_in(s->n, pl, len, &fi);
			consume(s, fl);
			if (k < 0) {
				set_why(s, "an inbound message failed (%s)", mgn_last_error(s->n));
				return MGL_FAILED;
			}
			if (k > 0 && p->tunnel && fi.stream == MGTUN_STREAM) {
				tun_frame(s, &fi);
			} else if (k > 0) {
				if (mgn_in_envelope(s->n, &s->held, &s->held_len) != 0) {
					set_why(s, "an inbound frame didn't re-encode (%s)", mgn_last_error(s->n));
					return MGL_FAILED;
				}
				hand_in(s);
			}
		}
		/* only what comes in proves the VM still reaches the gadget: a ping when nothing went out for the interval,
		 * or nothing came in for it (once per interval), and the end after rx_timeout_ms with nothing in */
		uint32_t now = s->io->now_ms();
		if (r == 0 && p->rx_timeout_ms && due(s->last_rx + p->rx_timeout_ms, now)) {
			set_why(s, "nothing received for %u s", (unsigned)((now - s->last_rx) / 1000));
			return MGL_FAILED;
		}
		bool rx_quiet = due(s->last_rx + p->keepalive_ms, now) && due(s->last_ping + p->keepalive_ms, now);
		if (due(s->last_tx + p->keepalive_ms, now) || rx_quiet) {
			if (send_frame(s, MGL_WS_PING, NULL, 0) < 0) {
				set_why(s, "the keepalive ping didn't go out");
				return MGL_FAILED;
			}
			s->last_ping = now;
		}
	}
}

enum mgl_result mgl_run(const mgl_io_t *io, const mgl_params_t *p, mgl_state_t *st)
{
	sess_t s;
	memset(&s, 0, sizeof(s));
	memset(st, 0, sizeof(*st));
	s.io = io;
	s.p = p;
	s.st = st;
	s.ended = -1;
	s.rx = io->alloc(RX_CAP);
	s.tx = io->alloc(TX_CAP);
	s.msg = io->alloc(MGN_RAW_MAX);
	s.n = mgn_new(io->alloc, io->release, io->random);
	s.last_tx = s.last_rx = s.last_ping = io->now_ms();
	bool up = false;
	int rc;
	if (!s.rx || !s.tx || !s.msg || !s.n || !p->carrier) {
		set_why(&s, "no memory for the session");
		rc = MGL_FAILED;
		goto out;
	}
	st->phase = MGL_PH_UPGRADE;
	rc = upgrade(&s);
	if (rc != STEP_OK) {
		goto out;
	}
	logf_(&s, 0, "WebSocket upgraded on %s" MGL_NOISE_PATH, p->host);
	st->phase = MGL_PH_HANDSHAKE;
	rc = handshake(&s);
	if (rc != STEP_OK) {
		goto out;
	}
	if (!mgn_established(s.n)) {
		set_why(&s, "the Noise handshake didn't finish");
		rc = MGL_FAILED;
		goto out;
	}
	/* the command path sees the session only while it may still run (the setup it started for, Wi-Fi up) */
	if (io->stop && io->stop(io->ctx)) {
		set_why(&s, "stopped");
		rc = MGL_STOPPED;
		goto out;
	}
	st->sid = mglc_up(p->carrier, p->owner);
	up = true;
	st->up_at = io->now_ms();
	st->phase = MGL_PH_UP;
	logf_(&s, 0, "Noise session established: the VM session runs over Wi-Fi (session %u)", (unsigned)st->sid);
	rc = run_up(&s);
out:
	if (up) {
		mglc_down(p->carrier);
	}
	if (p->tunnel) {
		mgtun_down(p->tunnel, "the session ended");
	}
	logf_(&s, rc == MGL_STOPPED || rc == MGL_ENDED ? 0 : 1, "session over: %s (%s; %u messages in, %u out)",
	      mgl_result_name((enum mgl_result)rc), st->why, (unsigned)st->msgs_in, (unsigned)st->msgs_out);
	st->phase = MGL_PH_IDLE;
	st->sid = 0;
	if (s.n) {
		mgn_free(s.n);
	}
	if (s.rx) {
		memset(s.rx, 0, RX_CAP);
		io->release(s.rx);
	}
	if (s.tx) {
		memset(s.tx, 0, TX_CAP);
		io->release(s.tx);
	}
	if (s.msg) {
		memset(s.msg, 0, MGN_RAW_MAX);
		io->release(s.msg);
	}
	return (enum mgl_result)rc;
}
