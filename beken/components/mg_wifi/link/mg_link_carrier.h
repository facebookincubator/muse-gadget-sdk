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
 * The bridge between the two tasks of the gadget's VM session over Wi-Fi (docs/wifi.md): the link
 * task runs the Noise session over TLS (mg_link_session.c) and the command path's worker runs the session's
 * control plane over it (components/mg_cmd, mgc_core as its Wi-Fi carrier). Whole messages each way through two
 * queues, and the session id the worker sees (0: none). Portable; the board gives it a lock and a way to wake the
 * worker. Every call is short and never blocks on the network.
 */
#ifndef MG_LINK_CARRIER_H
#define MG_LINK_CARRIER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A queue of whole messages (each a u32 length, then its bytes) in a byte ring. */
typedef struct {
	uint8_t *buf;
	size_t cap, head, used;
	uint32_t count;
} mglq_t;

typedef struct {
	void *ctx;
	void (*lock)(void *ctx);
	void (*unlock)(void *ctx);
	void (*kick)(void *ctx);   /* a message (or the session's start or end) for the worker: wake it. May be NULL. */
} mglc_ops_t;

typedef struct {
	mglc_ops_t ops;
	mglq_t out, in;            /* worker -> VM, VM -> worker */
	uint32_t sid, next_sid;
	uint32_t owner;            /* the owner generation the running session was opened for */
	bool end_asked;
	bool registered;           /* the command path's link.register was acked on this session */
	uint32_t msgs_out, msgs_in, full_in;
	uint64_t bytes_out, bytes_in;
} mglc_t;

/* out_buf/in_buf: the queues' storage (caller's, outlives the bridge). */
void mglc_init(mglc_t *c, const mglc_ops_t *ops, uint8_t *out_buf, size_t out_cap, uint8_t *in_buf, size_t in_cap);

/* ---- the link task ---- */
/* The Noise session is up, for the owner generation owner (the one its try started under): a new session id, the
 * queues empty. Returns the id. */
uint32_t mglc_up(mglc_t *c, uint32_t owner);
/* The session is gone: id 0, the queues emptied. */
void mglc_down(mglc_t *c);
/* Pops the next message to send into out: its length, 0 none (or one over cap: dropped, -1 cast). */
size_t mglc_next_out(mglc_t *c, uint8_t *out, size_t cap);
/* A whole message from the VM: 0 queued, 1 no room now (try again), -1 it can never fit. */
int mglc_in(mglc_t *c, const uint8_t *msg, size_t len);
/* The worker ended the session (mglc_end). */
bool mglc_end_asked(mglc_t *c);
/* The command path's link.register was acked on the running session. */
bool mglc_registered(mglc_t *c);

/* ---- the worker (mgc_carrier_t) ---- */
/* The running session's id while it is the owner generation owner's (the gadget's now, read in the same hold as an
 * owner change); 0 none. A session opened for another owner is never handed to the worker: it is ended. */
uint32_t mglc_session_id(mglc_t *c, uint32_t owner);
size_t mglc_room(mglc_t *c);
bool mglc_send(mglc_t *c, uint32_t sid, const uint8_t *msg, size_t len);
uint32_t mglc_next_len(mglc_t *c, uint32_t sid);
/* The next message into out: its length; 0 none, or one longer than cap, which is dropped. */
size_t mglc_take(mglc_t *c, uint32_t sid, uint8_t *out, size_t cap);
void mglc_end(mglc_t *c, uint32_t sid);
void mglc_set_registered(mglc_t *c, uint32_t sid, bool acked);

#ifdef __cplusplus
}
#endif

#endif
