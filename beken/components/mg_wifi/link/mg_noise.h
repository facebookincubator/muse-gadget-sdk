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
 * A C face for noise_core's ClientSession (esp32/components/noise_core): the Noise XX handshake with a Muse VM as
 * the initiator, then service frames both ways. Sans-IO: the caller moves the WebSocket payloads. One session per
 * object, used from one task.
 *
 * The command path (components/mg_cmd) speaks whole envelopes, as it does over the BLE device session: it hands
 * over ServiceRequestEnvelopes and takes ServiceResponseEnvelopes. mgn_raw_out() decodes an envelope and starts it
 * through the ClientSession; mgn_in() decodes what the VM sends and mgn_in_envelope() encodes it again for the
 * command path. Frames of the link task's own streams (the tunnel) go out with mgn_request_out(), mgn_body_out()
 * and mgn_reset_out().
 *
 * Crypto: the SDK's mbedTLS (AES-256-GCM, SHA-256, HMAC, HKDF, CTR-DRBG) and X25519 from HACL* (noise_core's
 * X25519Hacl.c).
 */
#ifndef MG_NOISE_H
#define MG_NOISE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mgn mgn_t;

/* Sizes: the largest outbound envelope (the command path's 8 KB body chunks and their overhead fit), the largest
 * WebSocket payload mgn_out() writes (pass at least this much), and the largest inbound message (a bigger one fails
 * the session). */
#define MGN_RAW_MAX (9 * 1024)
#define MGN_OUT_MAX (MGN_RAW_MAX + 512)
#define MGN_IN_MAX (16 * 1024)

/* Services a frame can go to (ServiceRequestEnvelope.service). */
#define MGN_SERVICE_DAEMON 0
#define MGN_SERVICE_GADGET 6

/* alloc/free: where the object and its buffers live (about 75 KB); random: the entropy that seeds the session's
 * DRBG (0 on success; NULL: mbedTLS's own). NULL on no memory. */
mgn_t *mgn_new(void *(*alloc)(size_t), void (*release)(void *), int (*random)(uint8_t *, size_t));
void mgn_free(mgn_t *n);

/* Handshake: message 1 (returns its length), the VM's message 2 (0 ok), message 3 (its length; empty payload).
 * < 0 failed. */
int mgn_msg1(mgn_t *n, uint8_t *out, size_t cap);
int mgn_msg2(mgn_t *n, const uint8_t *in, size_t len);
int mgn_msg3(mgn_t *n, uint8_t *out, size_t cap);
bool mgn_established(const mgn_t *n);

/* The command path's next envelope (one at a time: drain mgn_out() first). 0, or < 0 (not an envelope a client
 * sends, or the session failed). */
int mgn_raw_out(mgn_t *n, const uint8_t *msg, size_t len);
/* A request, a body chunk or a reset of the link task's own (one at a time, as mgn_raw_out). 0, or < 0. */
int mgn_request_out(mgn_t *n, int service, int64_t stream, const char *verb, const char *path);
int mgn_body_out(mgn_t *n, int service, int64_t stream, const uint8_t *data, size_t len, bool end_body);
int mgn_reset_out(mgn_t *n, int service, int64_t stream, const char *reason);
bool mgn_has_out(const mgn_t *n);
/* The next sealed WebSocket payload of what is queued: its length, or < 0. */
int mgn_out(mgn_t *n, uint8_t *out, size_t cap);

/* What a frame from the VM carries. */
enum { MGN_F_OTHER = 0, MGN_F_RESPONSE, MGN_F_BODY, MGN_F_RESET };
typedef struct {
	int64_t stream;
	int kind;               /* MGN_F_* */
	int status;             /* a response's */
	const uint8_t *data;    /* a body chunk's data, a response's body (valid until the next mgn_in) */
	size_t len;
	bool end_body;
} mgn_info_t;

/* One inbound WebSocket payload: 1 when it completed a frame (*fi), 0 when more must come, < 0 the session failed
 * (a protocol violation, or a message over MGN_IN_MAX). */
int mgn_in(mgn_t *n, const uint8_t *ws, size_t len, mgn_info_t *fi);
/* The frame the last mgn_in() completed, as a ServiceResponseEnvelope for the command path (valid until the next
 * mgn_in). 0, or < 0. */
int mgn_in_envelope(mgn_t *n, const uint8_t **msg, size_t *len);

/* X25519 against RFC 7748 section 6.1, and the all-zero result refused: 0, or which step failed. */
int mgn_x25519_selftest(void);
/* AES-256-GCM through the backend against a known answer, on buf (at least 64 bytes, in the memory the session
 * will use): 0 matches. */
int mgn_gcm_selftest(uint8_t *buf);

/* A short name for the last failure, for logs. */
const char *mgn_last_error(const mgn_t *n);

#ifdef __cplusplus
}
#endif

#endif
