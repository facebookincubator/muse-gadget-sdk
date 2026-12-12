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
 * One session of the gadget with its Muse VM over any byte stream (TLS on the board, a socket pair in the host
 * test): the WebSocket upgrade to /v1/noise with the VM's token, the Noise XX handshake, then whole messages both
 * ways through the bridge (mg_link_carrier.h) until it ends: what the command path queues goes out (its control
 * stream, link.register, results, its own requests: components/mg_cmd), what the VM sends is queued for it;
 * WebSocket pings both ways. Once the command path's link.register is acknowledged, the home-network tunnel's stream
 * (mg_tunnel_core.h) rides the same session: its batches go out between the command path's messages, and what comes
 * on stream 2 goes to it. Nothing received for rx_timeout_ms ends it, as the ESP32's RX_IDLE_TIMEOUT_MS: a half-open
 * connection keeps taking writes long after the VM is gone. Runs on the caller's task; returns when the session ends,
 * io->stop() says so, or the command path ends it.
 */
#ifndef MG_LINK_SESSION_H
#define MG_LINK_SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mg_link_carrier.h"
#include "mg_link_core.h"
#include "mg_tunnel_core.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
	void *ctx;
	/* Writes all len bytes: 0, or < 0 (the connection is gone). */
	int (*write)(void *ctx, const uint8_t *buf, size_t len);
	/* Up to cap bytes within timeout_ms: > 0 bytes, 0 nothing yet, < 0 closed or failed. */
	int (*read)(void *ctx, uint8_t *buf, size_t cap, uint32_t timeout_ms);
	uint32_t (*now_ms)(void);
	int (*random)(uint8_t *out, size_t n);   /* 0 on success */
	void *(*alloc)(size_t);
	void (*release)(void *);
	/* One log line (no newline); level 0 info, 1 warning, 2 error. Never given a token. */
	void (*log)(int level, const char *line);
	/* True: end the session now (Wi-Fi off, unpaired, the console). May be NULL. */
	bool (*stop)(void *ctx);
	/* Waits ms (an inbound message waits for room in the bridge). */
	void (*sleep_ms)(uint32_t ms);
} mgl_io_t;

typedef struct {
	const char *host;           /* the Noise host (the Host header) */
	const char *vm_id;
	const char *vm_token;       /* the VM's bearer token (fetch_vms vm_auth_token) */
	mglc_t *carrier;            /* the bridge to the command path */
	uint32_t owner;             /* the owner generation the try started under: the session is that owner's alone */
	mgtun_t *tunnel;            /* the home-network tunnel on stream 2, or NULL (none: SAFE mode) */
	uint32_t keepalive_ms;      /* WebSocket ping after this long with nothing out, or nothing in since the last (60 s) */
	uint32_t rx_timeout_ms;     /* nothing in this long ends the session (150 s: two pings unanswered) */
	uint32_t io_timeout_ms;     /* the upgrade and each handshake step (15 s) */
} mgl_params_t;

enum mgl_phase { MGL_PH_IDLE = 0, MGL_PH_UPGRADE, MGL_PH_HANDSHAKE, MGL_PH_UP };

enum mgl_result {
	MGL_ENDED = 0,      /* the VM closed the WebSocket, or the command path ended the session */
	MGL_FAILED,         /* the connection or the protocol failed */
	MGL_AUTH_REFUSED,   /* 401/403 at the upgrade: the VM token was refused */
	MGL_STOPPED,        /* io->stop() */
};

typedef struct {
	enum mgl_phase phase;
	int upgrade_status;
	uint32_t up_at;         /* when the Noise session came up (io->now_ms) */
	uint32_t sid;           /* the bridge's session id while up */
	uint32_t pings, pongs, msgs_in, msgs_out, tun_out;
	char why[80];           /* how it ended */
} mgl_state_t;

/* Runs one session over io. st is updated as it goes (read it from another task only as a hint). */
enum mgl_result mgl_run(const mgl_io_t *io, const mgl_params_t *p, mgl_state_t *st);
const char *mgl_result_name(enum mgl_result r);
const char *mgl_phase_name(enum mgl_phase ph);

#ifdef __cplusplus
}
#endif

#endif
