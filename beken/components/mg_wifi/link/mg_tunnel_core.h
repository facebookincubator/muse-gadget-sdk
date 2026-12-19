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
 * The home-network tunnel's data plane on the gadget's Noise session (docs/wifi.md), a port of the ESP32 Home
 * Link's noise_tunnel.cpp: a second stream (2) on the same session, a streaming POST /api/gadget/tunnel on the VM's
 * Gadget API, opened only after link.register is acknowledged on that session (the server authorizes the tunnel by
 * the registration on the same connection), whose body chunks carry IP packet batches ([u16 LE len][packet]...,
 * tunnel_netif's framing; Noise message boundaries delimit batches). A pool of batch buffers between the netif's
 * writer and the link task; a one-byte keepalive (0x00) after 20 s idle, the tunnel marked down after 65 s with
 * nothing in and reopened every 5 s while the session lasts (a Reset first when the server still holds the old
 * stream). What comes on stream 2 while it isn't open is dropped. Portable; the board gives it a lock and a clock.
 * Also the packet checks the board's lwIP glue runs before NAPT sees a packet (tunnel_napt_guard.h and
 * tunnel_relay.c on the ESP32), and the owner's flows: what NAPT may hand the VM after an owner change.
 */
#ifndef MG_TUNNEL_CORE_H
#define MG_TUNNEL_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MGTUN_STREAM 2               /* TUNNEL_STREAM_ID (control is 1) */
#define MGTUN_PATH "/api/gadget/tunnel"   /* on the Gadget API (ServiceType::Gadget) */
#define MGTUN_MAX_BATCH 8192         /* TUN_MAX_MSG_BYTES = tunnel_netif BATCH_MAX_BYTES */
#define MGTUN_SLOTS 8                /* TX_POOL_SIZE (CONFIG_SPIRAM) */
#define MGTUN_SENTINEL 0x00          /* TUN_KEEPALIVE_SENTINEL */
#define MGTUN_REOPEN_MS 5000         /* TUN_REOPEN_INTERVAL_US */
#define MGTUN_KA_INTERVAL_MS 20000   /* TUN_KEEPALIVE_INTERVAL_US */
#define MGTUN_KA_TIMEOUT_MS 65000    /* TUN_KEEPALIVE_TIMEOUT_US */

typedef struct {
	void *ctx;
	void (*lock)(void *ctx);
	void (*unlock)(void *ctx);
	uint32_t (*now_ms)(void *ctx);
	/* An inbound batch ([u16 LE len][packet]...), on the link task. */
	void (*packet)(void *ctx, const uint8_t *batch, size_t len);
	/* The tunnel came up or went (the netif's link), on the link task. May be NULL. */
	void (*link)(void *ctx, bool up);
	void (*log)(void *ctx, int level, const char *line);
	/* The owner a queued batch must still be for when it's sent (the board's setup generation). May be NULL. */
	uint32_t (*owner_gen)(void *ctx);
	/* Held from an inbound batch's owner check (in packet) through its handoff into the network stack, and taken by
	 * an owner change once the generation moved: a batch handed in for a former owner is through before the change
	 * returns, none after. Apart from lock (the handoff may send through the tunnel). May be NULL. */
	void (*rx_lock)(void *ctx);
	void (*rx_unlock)(void *ctx);
} mgtun_ops_t;

/* What the session owner gives the tunnel to send with (on its own task). */
typedef struct {
	void *ctx;
	bool (*open_stream)(void *ctx);                                  /* POST MGTUN_PATH on stream 2 */
	bool (*send_body)(void *ctx, const uint8_t *data, size_t len);  /* a body chunk on stream 2 */
	bool (*reset_stream)(void *ctx);                                 /* a Reset (canceled) on stream 2 */
	/* A batch in two steps, as send_body: handed to the session (queued for its next flush, bounded, no I/O: under
	 * the tunnel's lock, in the same hold as its owner's check), then flushed out. NULL: send_body. */
	bool (*queue_body)(void *ctx, const uint8_t *data, size_t len);
	bool (*flush)(void *ctx);
} mgtun_emit_t;

enum { MGTUN_FREE = 0, MGTUN_FILLING, MGTUN_QUEUED };

typedef struct mgtun {
	mgtun_ops_t ops;
	uint8_t *slot[MGTUN_SLOTS];
	size_t len[MGTUN_SLOTS];
	uint8_t state[MGTUN_SLOTS];
	uint32_t seq[MGTUN_SLOTS];      /* commit order */
	uint32_t fill_open[MGTUN_SLOTS];   /* the stream (opens) a FILLING slot was taken for */
	uint32_t gen[MGTUN_SLOTS];      /* the owner a QUEUED slot's packets were batched for (ops.owner_gen) */
	uint32_t next_seq;
	bool connected;
	bool needs_reset;               /* marked down without the server knowing: it still holds stream 2 */
	uint32_t last_open, last_rx, last_ping;
	uint32_t reopen_ms, ka_interval_ms, ka_timeout_ms;   /* the constants above (a host test shortens them) */
	uint32_t opens, downs, batches_out, batches_in, pings, pongs, drops, timeouts;
	uint32_t drops_in;              /* bodies that came while the stream wasn't open */
	uint64_t bytes_out, bytes_in;
} mgtun_t;

/* slots: MGTUN_SLOTS * MGTUN_MAX_BATCH bytes (the caller's, PSRAM on the board). */
void mgtun_init(mgtun_t *t, const mgtun_ops_t *ops, uint8_t *slots);

/* ---- producers (the netif's writer; any task) ---- */
/* A free batch buffer of *cap bytes to fill in place, or NULL (down, or the pool is empty). Exactly one commit or
 * abort per buffer. */
uint8_t *mgtun_acquire(mgtun_t *t, size_t *cap);
/* Queued for the link task, for owner gen (false: dropped: the tunnel went down meanwhile, or len is 0 or too big). */
bool mgtun_commit(mgtun_t *t, uint8_t *buf, size_t len, uint32_t gen);
void mgtun_abort(mgtun_t *t, uint8_t *buf);
bool mgtun_connected(mgtun_t *t);

/* ---- the session owner (the link task) ---- */
/* The session's registration is acknowledged: open the stream (once per session). */
bool mgtun_session_up(mgtun_t *t, const mgtun_emit_t *e);
/* While the session lasts after that: open it again if it went down (every MGTUN_REOPEN_MS). False when the Reset
 * that has to come first didn't go: the session must end (a reopen on the old stream id is always refused). */
bool mgtun_maybe_reopen(mgtun_t *t, const mgtun_emit_t *e);
/* The stream is gone (reset, refused, keepalive timeout) or the session ended. */
void mgtun_down(mgtun_t *t, const char *why);
/* A body chunk on stream 2 (dropped while the stream isn't open). */
void mgtun_inbound(mgtun_t *t, const uint8_t *data, size_t len);
/* Sends up to max queued batches, oldest first: how many, or -1 if a send failed (the session is broken). One queued
 * for an owner who no longer holds (ops.owner_gen) is dropped instead, checked in the hold that hands it to the
 * session (queue_body). */
int mgtun_pump(mgtun_t *t, const mgtun_emit_t *e, int max);
/* The owner changed (ops.owner_gen has moved on), from the task that changed it: returns once no batch is being handed
 * to the session, every queued one of a former owner's dropped, and once no inbound batch is being handed in (one
 * whose owner check came before the change is through; none after). A batch handed over before the change still goes
 * out, after it, on the session it was handed to; none of a former owner's is handed over after. Lock order: the
 * owner's lock, then the tunnel's, then the inbound one. */
void mgtun_owner_changed(mgtun_t *t);
/* The keepalive and the half-open check (every loop turn). */
void mgtun_tick(mgtun_t *t, const mgtun_emit_t *e);

/* ---- packet checks (an IPv4 packet; addresses as they sit in it, network order) ---- */
/* Whether a packet falls short of what lwIP reads or quotes of it, within its total length and its first first_len
 * bytes: at least 8 bytes after its IP header for any packet (an ICMP error lwIP sends back quotes the header and 8
 * more; the SDK's lwIP is patched to quote no more than the packet holds), a TCP one's whole 20 (NAPT rewrites ports
 * and checksums). One that isn't IPv4 with a whole header is short. */
bool mgtun_ip_short(const uint8_t *pkt, size_t first_len);
/* Whether a packet from the VM may go into lwIP: IPv4 from vm whose total length fits len, not short, and not a
 * fragment (nothing on the gadget takes fragmented input, NAPT can't translate a fragment past the first, and one
 * waiting in lwIP's reassembly would outlive an owner change). */
bool mgtun_vm_packet_ok(const uint8_t *pkt, size_t len, uint32_t vm);
/* What an inbound batch's walk did (mgtun_batch_walk). */
typedef struct {
	uint32_t delivered, bytes;   /* packets the stack took, and their bytes */
	uint32_t dropped;            /* refused (mgtun_vm_packet_ok), not taken, or left once the owner moved */
	bool malformed;              /* a length past the batch, or bytes after its last packet */
	size_t at;                   /* where the walk stopped */
} mgtun_walk_t;
/* Walks an inbound batch ([u16 LE len][packet]...) from vm: before each packet, owner_ok (the owner the stream opened
 * for still holds); once it doesn't, the rest is dropped, so an owner change waiting for the walk (the inbound hold)
 * waits for at most the packet in flight. A packet mgtun_vm_packet_ok takes goes to deliver (false: the stack didn't
 * take it). A malformed length ends the walk. */
void mgtun_batch_walk(const uint8_t *data, size_t len, uint32_t vm, bool (*owner_ok)(void *ctx),
		      bool (*deliver)(void *ctx, const uint8_t *pkt, size_t n), void *ctx, mgtun_walk_t *out);
/* Whether a packet that came in on the station (any netif NAPT doesn't hide) is short, for every packet lwIP may
 * read or quote: one to the station's own address (station: ip4_input hands it to NAPT before it checks the transport
 * header), and every whole packet or first fragment, whatever its address (a broadcast or a joined multicast is lwIP's
 * own too, and reassembly quotes a first fragment that times out). A later fragment to another address, or one that
 * isn't IPv4, isn't this check's. */
bool mgtun_station_short(const uint8_t *pkt, size_t first_len, uint32_t station);

/* ---- the flows the VM opened through NAPT under the gadget's current owner ---- */
/* lwIP's NAPT keeps one mapping per protocol and VM-side port (per echo id for ICMP), and only a TCP SYN, a UDP
 * datagram from port 1024 up or an ICMP echo request makes one or points it at another peer (ip_napt_forward). The
 * SDK's lwIP can't clear its mappings, so after an owner change a home-network device could keep a former owner's
 * mapping alive into the new owner's VM; instead a reply NAPT hands the VM goes only on a flow the VM opened under the
 * current owner. One bit per port or id; gen is the owner the bits are for (the setup's generation, which only grows).
 * The caller serializes every call (the board: lwIP's core lock). */
#define MGTUN_FLOW_NONE (-1)
typedef struct {
	uint32_t gen;
	uint8_t bits[3][8192];   /* TCP ports, UDP ports, ICMP echo ids */
	uint8_t frag[11];        /* the last first fragment's datagram: source, destination, IP id, protocol */
	bool frag_ok;            /* that fragment went, for gen */
} mgtun_flows_t;
/* The flow a packet from the VM makes or re-points in NAPT (read before NAPT rewrites it), or MGTUN_FLOW_NONE. */
int mgtun_flow_opened(const uint8_t *pkt, size_t len);
/* NAPT forwarded that packet for owner gen: the flow is that owner's. A newer gen clears what an older one opened;
 * an older gen than the flows' changes nothing. */
void mgtun_flows_add(mgtun_flows_t *f, uint32_t gen, int flow);
/* Whether a packet lwIP sends the VM may go, with gen the current owner: one from own (the gadget's tunnel address)
 * always; a TCP or UDP packet or an ICMP echo reply from anyone else (NAPT's rewrite of a home-network device's
 * reply) only on a flow the VM opened for gen; anything else always (NAPT hands back nothing else). A reply over the
 * netif's MTU goes out in fragments, only the first holding the port or the echo id (lwIP's ip4_frag sends them one
 * after another, the first first): a later fragment of those three protocols from anyone else goes only if the last
 * first fragment checked was its datagram's (the same source, destination, IP id and protocol) and went for gen. Its
 * payload is never read as a transport header; one that comes before its first, or after another datagram's, is
 * dropped. */
bool mgtun_flows_reply_ok(mgtun_flows_t *f, uint32_t gen, const uint8_t *pkt, size_t len, uint32_t own);

#ifdef __cplusplus
}
#endif

#endif
