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
 * The device session's message wire (mgcommands.h, Device session): device -> client messages are
 * ServiceRequestEnvelopes, client -> device messages ServiceResponseEnvelopes, each carrying one
 * ServiceFrame, encoded byte for byte as esp32/components/noise_core's ServiceCodec does (zero values
 * omitted, fields in order; protocols/test-vectors/mg_session_ref.py). Plain C, no SDK.
 */
#ifndef MGC_WIRE_H
#define MGC_WIRE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MGC_CTRL_STREAM 1   /* the control stream: POST /link-control over BLE, /api/gadget/control over Wi-Fi */

/* The service a stream is on (ServiceRequestEnvelope.service), named by every frame of it: MGC_SERVICE_DAEMON (0,
 * written as no field, as ServiceCodec writes it) or MGC_SERVICE_GADGET for the VM's Gadget API, /api/gadget/... */
#define MGC_SERVICE_DAEMON 0
#define MGC_SERVICE_GADGET 6
/* An envelope with a Request frame: verb, path, headers (hdrs: name, value, name, value ...; nh pairs), n bytes of
 * body (may be 0) and end_body. 0 if it doesn't fit. */
size_t mgc_wire_request(uint8_t *out, size_t cap, int service, int64_t stream, const char *verb, const char *path,
			const char *const *hdrs, int nh, const uint8_t *body, size_t n, bool end_body);
/* An envelope with a Reset frame (code: 1 cancelled ...; reason may be NULL). 0 if it doesn't fit. */
#define MGC_RESET_CANCELLED 1
size_t mgc_wire_reset(uint8_t *out, size_t cap, int service, int64_t stream, int code, const char *reason);
/* An envelope with a BodyChunk frame carrying n bytes of data (n 0: the keepalive). 0 if it doesn't fit. */
size_t mgc_wire_chunk(uint8_t *out, size_t cap, int service, int64_t stream, const uint8_t *data, size_t n,
		      bool end_body);
/* The bytes mgc_wire_chunk adds to n bytes of data, at most. */
#define MGC_WIRE_CHUNK_OVERHEAD 24

enum {
	MGC_FRAME_OTHER = 0,    /* a kind this side doesn't run (skipped, logged) */
	MGC_FRAME_RESPONSE,     /* status, body (data/len), end */
	MGC_FRAME_CHUNK,        /* data/len, end */
	MGC_FRAME_RESET,
};

#define MGC_WIRE_HDRS_MAX 16
typedef struct {
	const char *key, *value;   /* into the message, not NUL-terminated */
	size_t key_len, value_len;
} mgc_hdr_t;

typedef struct {
	int64_t stream;
	uint8_t kind;
	bool end;
	uint32_t status;
	const uint8_t *data;    /* into the message */
	size_t len;
	mgc_hdr_t hdrs[MGC_WIRE_HDRS_MAX];   /* a Response's headers (the first MGC_WIRE_HDRS_MAX) */
	int nh;
} mgc_frame_t;

/* A ServiceResponseEnvelope's frame. 0, or < 0 when the bytes aren't one (ServiceCodec's rules: field
 * numbers 1..2^29-1 outside 19000-19999, wire types 0, 1, 2, 5, field 1 delimited, varints of at most
 * 10 bytes, every value inside the message; an empty payload is refused). */
int mgc_wire_parse(const uint8_t *msg, size_t n, mgc_frame_t *f);

/* One control record on the control stream: u32 little-endian length, then that many bytes of JSON. */
static inline void mgc_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

#ifdef __cplusplus
}
#endif

#endif
