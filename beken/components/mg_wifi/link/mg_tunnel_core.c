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

/* The home-network tunnel's data plane (mg_tunnel_core.h), after the ESP32 Home Link's noise_tunnel.cpp. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "mg_tunnel_core.h"

static void lock(mgtun_t *t)
{
	if (t->ops.lock) {
		t->ops.lock(t->ops.ctx);
	}
}

static void unlock(mgtun_t *t)
{
	if (t->ops.unlock) {
		t->ops.unlock(t->ops.ctx);
	}
}

static void rx_lock(mgtun_t *t)
{
	if (t->ops.rx_lock) {
		t->ops.rx_lock(t->ops.ctx);
	}
}

static void rx_unlock(mgtun_t *t)
{
	if (t->ops.rx_unlock) {
		t->ops.rx_unlock(t->ops.ctx);
	}
}

static uint32_t now(mgtun_t *t)
{
	return t->ops.now_ms(t->ops.ctx);
}

static void say(mgtun_t *t, int level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void say(mgtun_t *t, int level, const char *fmt, ...)
{
	if (!t->ops.log) {
		return;
	}
	char line[120];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	t->ops.log(t->ops.ctx, level, line);
}

static void set_link(mgtun_t *t, bool up)
{
	if (t->ops.link) {
		t->ops.link(t->ops.ctx, up);
	}
}

void mgtun_init(mgtun_t *t, const mgtun_ops_t *ops, uint8_t *slots)
{
	memset(t, 0, sizeof(*t));
	t->ops = *ops;
	for (int i = 0; i < MGTUN_SLOTS; i++) {
		t->slot[i] = slots ? slots + (size_t)i * MGTUN_MAX_BATCH : NULL;
	}
	t->reopen_ms = MGTUN_REOPEN_MS;
	t->ka_interval_ms = MGTUN_KA_INTERVAL_MS;
	t->ka_timeout_ms = MGTUN_KA_TIMEOUT_MS;
}

static int slot_of(mgtun_t *t, const uint8_t *buf)
{
	for (int i = 0; i < MGTUN_SLOTS; i++) {
		if (buf && t->slot[i] == buf) {
			return i;
		}
	}
	return -1;
}

uint8_t *mgtun_acquire(mgtun_t *t, size_t *cap)
{
	uint8_t *b = NULL;
	lock(t);
	if (t->connected) {
		for (int i = 0; i < MGTUN_SLOTS && !b; i++) {
			if (t->slot[i] && t->state[i] == MGTUN_FREE) {
				t->state[i] = MGTUN_FILLING;
				t->len[i] = 0;
				t->fill_open[i] = t->opens;
				b = t->slot[i];
			}
		}
	}
	unlock(t);
	if (cap) {
		*cap = b ? MGTUN_MAX_BATCH : 0;
	}
	return b;
}

bool mgtun_commit(mgtun_t *t, uint8_t *buf, size_t len, uint32_t gen)
{
	bool ok = false;
	lock(t);
	int i = slot_of(t, buf);
	if (i >= 0 && t->state[i] == MGTUN_FILLING) {
		/* a batch committed after the stream it was taken for dropped is stale, even once another is open (a re-setup's
		 * session for another owner): back to the pool */
		if (len == 0 || len > MGTUN_MAX_BATCH || !t->connected || t->fill_open[i] != t->opens) {
			t->state[i] = MGTUN_FREE;
			t->drops++;
		} else {
			t->len[i] = len;
			t->gen[i] = gen;
			t->seq[i] = t->next_seq++;
			t->state[i] = MGTUN_QUEUED;
			ok = true;
		}
	}
	unlock(t);
	return ok;
}

void mgtun_abort(mgtun_t *t, uint8_t *buf)
{
	lock(t);
	int i = slot_of(t, buf);
	if (i >= 0 && t->state[i] == MGTUN_FILLING) {
		t->state[i] = MGTUN_FREE;
	}
	unlock(t);
}

bool mgtun_connected(mgtun_t *t)
{
	lock(t);
	bool c = t->connected;
	unlock(t);
	return c;
}

static bool try_open(mgtun_t *t, const mgtun_emit_t *e)
{
	t->last_open = now(t);
	if (!e->open_stream(e->ctx)) {
		say(t, 1, "failed to open %s stream", MGTUN_PATH);
		return false;
	}
	lock(t);
	for (int i = 0; i < MGTUN_SLOTS; i++) {
		if (t->state[i] == MGTUN_QUEUED) {
			t->state[i] = MGTUN_FREE;   /* stale batches from an earlier stream */
		}
	}
	t->connected = true;
	t->last_rx = t->last_ping = now(t);   /* the open counts as the first sign of life */
	t->opens++;
	unlock(t);
	say(t, 0, "tunnel stream open (stream %d)", MGTUN_STREAM);
	set_link(t, true);
	return true;
}

bool mgtun_session_up(mgtun_t *t, const mgtun_emit_t *e)
{
	t->needs_reset = false;
	return e && e->open_stream && try_open(t, e);
}

bool mgtun_maybe_reopen(mgtun_t *t, const mgtun_emit_t *e)
{
	if (mgtun_connected(t) || !e || !e->open_stream || !e->reset_stream || now(t) - t->last_open < t->reopen_ms) {
		return true;
	}
	say(t, 0, "retrying tunnel stream open");
	t->last_open = now(t);
	if (t->needs_reset) {
		if (!e->reset_stream(e->ctx)) {
			say(t, 1, "tunnel stream reset failed: the session ends");
			return false;
		}
		t->needs_reset = false;
	}
	try_open(t, e);
	return true;
}

void mgtun_down(mgtun_t *t, const char *why)
{
	lock(t);
	bool was = t->connected;
	t->connected = false;
	if (was) {
		t->downs++;
	}
	unlock(t);
	if (was) {
		say(t, 1, "tunnel down: %s", why);
		set_link(t, false);
	}
}

void mgtun_inbound(mgtun_t *t, const uint8_t *data, size_t len)
{
	if (!mgtun_connected(t)) {
		t->drops_in++;   /* unsolicited: nothing was opened, or the stream was reset or refused */
		return;
	}
	/* any inbound tunnel frame, a batch or a pong, proves the VM side is alive */
	t->last_rx = now(t);
	if (len == 1 && data && data[0] == MGTUN_SENTINEL) {
		t->pongs++;
		return;   /* the keepalive's echo, not a batch (a batch is at least [u16 len]) */
	}
	if (data && len) {
		t->batches_in++;
		t->bytes_in += len;
		rx_lock(t);   /* its owner check and its handoff in one hold: an owner change waits for it */
		t->ops.packet(t->ops.ctx, data, len);
		rx_unlock(t);
	}
}

int mgtun_pump(mgtun_t *t, const mgtun_emit_t *e, int max)
{
	int sent = 0;
	while (sent < max) {
		int pick = -1;
		bool stale = false, handed = false, ok = false;
		lock(t);
		if (t->connected) {
			for (int i = 0; i < MGTUN_SLOTS; i++) {
				if (t->state[i] == MGTUN_QUEUED && (pick < 0 || (int32_t)(t->seq[i] - t->seq[pick]) < 0)) {
					pick = i;
				}
			}
		}
		if (pick >= 0 && t->ops.owner_gen && t->gen[pick] != t->ops.owner_gen(t->ops.ctx)) {
			t->state[pick] = MGTUN_FREE;   /* batched for a former owner: it never goes out */
			t->drops++;
			stale = true;
		} else if (pick >= 0 && e->queue_body) {
			/* handed over in the hold its owner was checked in: an owner change waits for it (mgtun_owner_changed) */
			ok = e->queue_body(e->ctx, t->slot[pick], t->len[pick]);
			handed = true;
			if (ok) {
				t->batches_out++;
				t->bytes_out += t->len[pick];
			}
			t->state[pick] = MGTUN_FREE;
		}
		unlock(t);
		if (pick < 0) {
			break;
		}
		if (stale) {
			continue;
		}
		if (handed) {
			if (!ok || !e->flush(e->ctx)) {
				say(t, 1, "tunnel send failed");
				return -1;
			}
			sent++;
			continue;
		}
		/* the slot stays QUEUED while it's sent: producers never touch it */
		ok = e->send_body(e->ctx, t->slot[pick], t->len[pick]);
		lock(t);
		if (ok) {
			t->batches_out++;
			t->bytes_out += t->len[pick];
		}
		t->state[pick] = MGTUN_FREE;
		unlock(t);
		if (!ok) {
			say(t, 1, "tunnel send failed");
			return -1;
		}
		sent++;
	}
	return sent;
}

void mgtun_owner_changed(mgtun_t *t)
{
	lock(t);   /* a batch being handed to the session gets there first */
	uint32_t g = t->ops.owner_gen ? t->ops.owner_gen(t->ops.ctx) : 0;
	for (int i = 0; t->ops.owner_gen && i < MGTUN_SLOTS; i++) {
		if (t->state[i] == MGTUN_QUEUED && t->gen[i] != g) {
			t->state[i] = MGTUN_FREE;
			t->drops++;
		}
	}
	unlock(t);
	rx_lock(t);   /* an inbound batch being handed in, checked for the former owner, gets through first */
	rx_unlock(t);
}

void mgtun_tick(mgtun_t *t, const mgtun_emit_t *e)
{
	if (!mgtun_connected(t) || !e || !e->send_body) {
		return;
	}
	uint32_t n = now(t);
	if (n - t->last_rx >= t->ka_timeout_ms) {
		t->timeouts++;
		char why[48];
		snprintf(why, sizeof(why), "keepalive timeout (%u s with nothing in)", (unsigned)((n - t->last_rx) / 1000));
		t->needs_reset = true;
		mgtun_down(t, why);
		return;
	}
	if (n - t->last_ping >= t->ka_interval_ms && n - t->last_rx >= t->ka_interval_ms) {
		t->last_ping = n;
		const uint8_t ping = MGTUN_SENTINEL;
		t->pings++;
		if (!e->send_body(e->ctx, &ping, 1)) {
			t->needs_reset = true;
			mgtun_down(t, "the keepalive ping failed");
		}
	}
}

/* The transport header NAPT reads for a protocol: TCP 20, UDP 8, ICMP (echo) 8; 0 for one it leaves alone. */
static size_t header_need(uint8_t proto)
{
	return proto == 6 ? 20 : proto == 17 || proto == 1 ? 8 : 0;
}

/* lwIP's ICMP errors (an unhandled protocol to the gadget, a reassembly or a TTL run out, a fragment needed) quote a
 * packet's first 20 bytes and 8 more (icmp_send_response); the SDK's lwIP is patched to quote no more than the packet
 * holds (tools/sdk_lwip_icmp_quote.patch), and the board doesn't rest on that alone: a packet it may quote must carry
 * at least 8 bytes after its header. NAPT's rewrite reads TCP's 20. */
bool mgtun_ip_short(const uint8_t *pkt, size_t first_len)
{
	if (first_len < 20 || (pkt[0] >> 4) != 4) {
		return true;
	}
	size_t ihl = (size_t)(pkt[0] & 0x0f) * 4;
	size_t total = (size_t)pkt[2] << 8 | pkt[3];
	size_t need = ihl + (header_need(pkt[9]) > 8 ? header_need(pkt[9]) : 8);
	return ihl < 20 || need > total || need > first_len;
}

bool mgtun_vm_packet_ok(const uint8_t *pkt, size_t len, uint32_t vm)
{
	if (mgtun_ip_short(pkt, len)) {
		return false;
	}
	size_t total = (size_t)pkt[2] << 8 | pkt[3];
	uint32_t src;
	memcpy(&src, pkt + 12, sizeof(src));
	/* no fragment (more fragments, or an offset): one to the gadget would wait in lwIP's reassembly past an owner
	 * change, and NAPT can't translate one past the first (it carries no ports) */
	bool fragment = (pkt[6] & 0x3f) || pkt[7];
	return total <= len && src == vm && !fragment;
}

void mgtun_batch_walk(const uint8_t *data, size_t len, uint32_t vm, bool (*owner_ok)(void *ctx),
		      bool (*deliver)(void *ctx, const uint8_t *pkt, size_t n), void *ctx, mgtun_walk_t *out)
{
	memset(out, 0, sizeof(*out));
	size_t off = 0;
	while (off + 2 <= len) {
		size_t plen = (size_t)data[off] | (size_t)data[off + 1] << 8;
		if (plen == 0 || off + 2 + plen > len) {
			out->malformed = true;
			break;
		}
		if (!owner_ok(ctx)) {
			out->dropped++;   /* the owner moved: none of the former owner's VM's packets after it */
		} else if (mgtun_vm_packet_ok(&data[off + 2], plen, vm) && deliver(ctx, &data[off + 2], plen)) {
			out->delivered++;
			out->bytes += (uint32_t)plen;
		} else {
			out->dropped++;
		}
		off += 2 + plen;
	}
	out->malformed = out->malformed || off != len;
	out->at = off;
}

bool mgtun_station_short(const uint8_t *pkt, size_t first_len, uint32_t station)
{
	if (first_len < 20 || (pkt[0] >> 4) != 4) {
		return false;   /* not this check's: the input hook (a header that isn't whole) or ip4_input drops it */
	}
	uint32_t dest;
	memcpy(&dest, pkt + 16, sizeof(dest));
	/* fragment offset 0: whole, or a first fragment. lwIP takes a broadcast or a joined multicast as its own too, and
	 * quotes a first fragment when its reassembly times out or is evicted, with no broadcast check; a later
	 * fragment is never quoted. */
	bool first = !(pkt[6] & 0x1f) && !pkt[7];
	return (dest == station || first) && mgtun_ip_short(pkt, first_len);
}

/* Brings the flows to gen: a newer owner starts with none. False when gen is older than theirs. */
static bool flows_at(mgtun_flows_t *f, uint32_t gen)
{
	if (gen == f->gen) {
		return true;
	}
	if ((int32_t)(gen - f->gen) < 0) {
		return false;
	}
	memset(f->bits, 0, sizeof(f->bits));
	f->frag_ok = false;
	f->gen = gen;
	return true;
}

static uint16_t be16(const uint8_t *p)
{
	return (uint16_t)(p[0] << 8 | p[1]);
}

/* The transport header at ihl, when it holds need bytes within the packet's total length and len. */
static const uint8_t *transport(const uint8_t *pkt, size_t len, size_t need)
{
	if (len < 20 || (pkt[0] >> 4) != 4) {
		return NULL;
	}
	size_t ihl = (size_t)(pkt[0] & 0x0f) * 4;
	size_t total = (size_t)pkt[2] << 8 | pkt[3];
	return ihl >= 20 && ihl + need <= total && ihl + need <= len ? pkt + ihl : NULL;
}

int mgtun_flow_opened(const uint8_t *pkt, size_t len)
{
	const uint8_t *t;
	if (len >= 20 && pkt[9] == 6 && (t = transport(pkt, len, 20)) != NULL) {
		bool syn = (t[13] & 0x12) == 0x02;   /* SYN without ACK */
		return syn && be16(t) >= 1024 ? be16(t) : MGTUN_FLOW_NONE;
	}
	if (len >= 20 && pkt[9] == 17 && (t = transport(pkt, len, 8)) != NULL) {
		return be16(t) >= 1024 ? 1 << 16 | be16(t) : MGTUN_FLOW_NONE;
	}
	if (len >= 20 && pkt[9] == 1 && (t = transport(pkt, len, 8)) != NULL) {
		return t[0] == 8 ? 2 << 16 | be16(t + 4) : MGTUN_FLOW_NONE;   /* an echo request, by its id */
	}
	return MGTUN_FLOW_NONE;
}

void mgtun_flows_add(mgtun_flows_t *f, uint32_t gen, int flow)
{
	if (flow < 0 || flow >= 3 << 16 || !flows_at(f, gen)) {
		return;
	}
	f->bits[flow >> 16][(flow & 0xffff) >> 3] |= (uint8_t)(1u << (flow & 7));
}

/* Whether a TCP, UDP or ICMP packet that starts its datagram (a whole one, or a first fragment) is on a flow the VM
 * opened for gen. */
static bool reply_flow_ok(mgtun_flows_t *f, uint32_t gen, const uint8_t *pkt, size_t len, uint8_t proto)
{
	const uint8_t *t = transport(pkt, len, proto == 6 ? 20 : 8);
	if (proto == 1 && (!t || t[0] != 0)) {
		return true;   /* NAPT rewrites echo replies only */
	}
	if (!t || !flows_at(f, gen)) {
		return false;
	}
	int kind = proto == 6 ? 0 : proto == 17 ? 1 : 2;
	uint16_t key = proto == 1 ? be16(t + 4) : be16(t + 2);   /* the echo id, or the VM-side (destination) port */
	return (f->bits[kind][key >> 3] >> (key & 7)) & 1;
}

bool mgtun_flows_reply_ok(mgtun_flows_t *f, uint32_t gen, const uint8_t *pkt, size_t len, uint32_t own)
{
	uint32_t src;
	if (len < 20 || (pkt[0] >> 4) != 4) {
		return true;
	}
	memcpy(&src, pkt + 12, sizeof(src));
	uint8_t proto = pkt[9];
	if (src == own || !(proto == 6 || proto == 17 || proto == 1)) {
		return true;
	}
	/* the datagram a fragment is of, as its reassembly tells them apart: source, destination, IP id, protocol */
	uint8_t dgram[sizeof(f->frag)];
	memcpy(dgram, pkt + 12, 8);
	dgram[8] = pkt[4];
	dgram[9] = pkt[5];
	dgram[10] = proto;
	if ((pkt[6] & 0x1f) || pkt[7]) {
		/* a later fragment: payload where a transport header would be, from 8 bytes or more into its datagram (past
		 * the port or the echo id its first was checked by). It goes as that first did */
		return flows_at(f, gen) && f->frag_ok && memcmp(f->frag, dgram, sizeof(dgram)) == 0;
	}
	bool ok = reply_flow_ok(f, gen, pkt, len, proto);
	if (pkt[6] & 0x20) {
		f->frag_ok = ok && flows_at(f, gen);   /* a first fragment: the rest of its datagram follows it */
		memcpy(f->frag, dgram, sizeof(dgram));
	}
	return ok;
}
