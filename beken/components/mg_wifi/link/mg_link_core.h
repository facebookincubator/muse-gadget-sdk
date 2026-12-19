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
 * The portable pieces of the gadget's own session to its Muse VM (docs/wifi.md): the Noise host, the WebSocket
 * upgrade to /v1/noise and WebSocket frames. The session's control plane (link.register, link.invoke) is the command
 * path's (components/mg_cmd). Plain C, host-tested.
 */
#ifndef MG_LINK_CORE_H
#define MG_LINK_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MGL_NOISE_PATH "/v1/noise"
#define MGL_DEFAULT_NOISE_HOST "hatch.metaaivm.com"

/* "host", "host:port", "https://host[:port][/...]" or "wss://..." -> host and port (443). 0 or < 0. */
int mgl_host_parse(const char *in, char *host, size_t cap, uint16_t *port);

/* GET /v1/noise?vm_id=<escaped> with the VM's bearer token in the Authorization header, as the ESP32 Home Link sends
 * it (esp32/main/noise_upgrade.h). Length, or < 0 (missing, CR/LF, doesn't fit). */
int mgl_upgrade_request(char *out, size_t cap, const char *host, const char *vm_id, const char *vm_token);
/* The upgrade's answer in buf: its status (101 ok; 401/403 the edge refused the token) and *head_len, or 0 when
 * the head isn't all here, < 0 when it isn't HTTP. */
int mgl_upgrade_status(const char *buf, size_t len, size_t *head_len);

/* ---- WebSocket frames (RFC 6455) ---- */
enum { MGL_WS_CONT = 0x0, MGL_WS_TEXT = 0x1, MGL_WS_BINARY = 0x2, MGL_WS_CLOSE = 0x8, MGL_WS_PING = 0x9, MGL_WS_PONG = 0xA };
typedef struct {
	bool fin;
	uint8_t opcode;
	bool masked;
	uint8_t mask[4];
	uint64_t len;       /* payload length */
	size_t head;        /* header bytes */
} mgl_ws_t;
/* A frame header for a client frame (always masked): its length (2-14). */
size_t mgl_ws_header(uint8_t out[14], uint8_t opcode, size_t len, const uint8_t mask[4]);
void mgl_ws_mask(uint8_t *data, size_t len, const uint8_t mask[4], size_t offset);
/* Parses a frame header at buf: 1 complete (*f), 0 need more bytes, < 0 malformed. */
int mgl_ws_parse(const uint8_t *buf, size_t len, mgl_ws_t *f);

#ifdef __cplusplus
}
#endif

#endif
