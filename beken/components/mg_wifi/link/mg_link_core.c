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

/* The portable pieces of the gadget's own session to its Muse VM (mg_link_core.h). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_link_core.h"

int mgl_host_parse(const char *in, char *host, size_t cap, uint16_t *port)
{
	if (!in || !*in) {
		return -1;
	}
	const char *p = strstr(in, "://");
	p = p ? p + 3 : in;
	size_t n = strcspn(p, ":/?#");
	if (n == 0 || n >= cap) {
		return -2;
	}
	memcpy(host, p, n);
	host[n] = 0;
	*port = 443;
	if (p[n] == ':') {
		char *e;
		long v = strtol(p + n + 1, &e, 10);
		if (e == p + n + 1 || v <= 0 || v > 65535) {
			return -3;
		}
		*port = (uint16_t)v;
	}
	return 0;
}

/* What JavaScript's encodeURIComponent() leaves stays; everything else is %XX (noise_upgrade_query_escape), so a
 * vm_id can never add query parameters. */
static int query_escape(const char *in, char *out, size_t cap)
{
	static const char hex[] = "0123456789ABCDEF";
	size_t k = 0;
	for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
		bool keep = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
			    strchr("-_.!~*'()", *p) != NULL;
		if (k + (keep ? 1 : 3) >= cap) {
			return -1;
		}
		if (keep) {
			out[k++] = (char)*p;
		} else {
			out[k++] = '%';
			out[k++] = hex[*p >> 4];
			out[k++] = hex[*p & 15];
		}
	}
	out[k] = 0;
	return (int)k;
}

int mgl_upgrade_request(char *out, size_t cap, const char *host, const char *vm_id, const char *vm_token)
{
	char id[3 * 128 + 1];
	if (!host || !vm_id || !vm_token || !*host || !*vm_id || !*vm_token || strpbrk(host, "\r\n") ||
	    strpbrk(vm_id, "\r\n") || strpbrk(vm_token, "\r\n") || strlen(vm_id) > 128 ||
	    query_escape(vm_id, id, sizeof(id)) < 0) {
		return -1;
	}
	int n = snprintf(out, cap,
			 "GET " MGL_NOISE_PATH "?vm_id=%s HTTP/1.1\r\nHost: %s\r\nAuthorization: Bearer %s\r\n"
			 "Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
			 "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n",
			 id, host, vm_token);
	return n < 0 || (size_t)n >= cap ? -2 : n;
}

int mgl_upgrade_status(const char *buf, size_t len, size_t *head_len)
{
	for (size_t i = 0; i + 3 < len; i++) {
		if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
			*head_len = i + 4;
			if (len < 12 || memcmp(buf, "HTTP/1.", 7) != 0 || buf[8] != ' ') {
				return -1;
			}
			int st = 0;
			for (int k = 9; k < 12; k++) {
				if (buf[k] < '0' || buf[k] > '9') {
					return -1;
				}
				st = st * 10 + (buf[k] - '0');
			}
			return st;
		}
	}
	return 0;
}

size_t mgl_ws_header(uint8_t out[14], uint8_t opcode, size_t len, const uint8_t mask[4])
{
	size_t h;
	out[0] = (uint8_t)(0x80 | (opcode & 0x0F));
	if (len < 126) {
		out[1] = (uint8_t)(0x80 | len);
		h = 2;
	} else if (len <= 0xFFFF) {
		out[1] = 0x80 | 126;
		out[2] = (uint8_t)(len >> 8);
		out[3] = (uint8_t)len;
		h = 4;
	} else {
		out[1] = 0x80 | 127;
		for (int i = 0; i < 8; i++) {
			out[2 + i] = (uint8_t)((uint64_t)len >> (56 - 8 * i));
		}
		h = 10;
	}
	memcpy(out + h, mask, 4);
	return h + 4;
}

void mgl_ws_mask(uint8_t *data, size_t len, const uint8_t mask[4], size_t offset)
{
	for (size_t i = 0; i < len; i++) {
		data[i] ^= mask[(offset + i) & 3];
	}
}

int mgl_ws_parse(const uint8_t *buf, size_t len, mgl_ws_t *f)
{
	if (len < 2) {
		return 0;
	}
	memset(f, 0, sizeof(*f));
	f->fin = (buf[0] & 0x80) != 0;
	if (buf[0] & 0x70) {
		return -1;   /* no extensions were negotiated */
	}
	f->opcode = buf[0] & 0x0F;
	f->masked = (buf[1] & 0x80) != 0;
	uint64_t l = buf[1] & 0x7F;
	size_t h = 2;
	if (l == 126) {
		if (len < 4) {
			return 0;
		}
		l = ((uint64_t)buf[2] << 8) | buf[3];
		h = 4;
	} else if (l == 127) {
		if (len < 10) {
			return 0;
		}
		l = 0;
		for (int i = 0; i < 8; i++) {
			l = (l << 8) | buf[2 + i];
		}
		if (l >> 63) {
			return -1;
		}
		h = 10;
	}
	if (f->masked) {
		if (len < h + 4) {
			return 0;
		}
		memcpy(f->mask, buf + h, 4);
		h += 4;
	}
	if (f->opcode >= 0x8 && (l > 125 || !f->fin)) {
		return -1;   /* control frames are short and whole */
	}
	f->len = l;
	f->head = h;
	return 1;
}

