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
 * The small HTTP/1.1 pieces the gadget's Muse API calls need over TLS (docs/wifi.md): an https URL
 * split, a request, the response head and a chunked body. Plain C, host-tested.
 */
#ifndef MG_HTTPS_CORE_H
#define MG_HTTPS_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* "https://host[:port][/base]" -> host, port (443), base path without a trailing slash ("" for none). 0, or < 0
 * (not https, too long, empty host). */
int mgh_url_parse(const char *url, char *host, size_t host_cap, uint16_t *port, char *base, size_t base_cap);

/* Any "https://[user@]host[:port][/path?query]" -> host, port (443), and the request target as it is (path and
 * query, "/" when empty; never the fragment). 0, or < 0 (not https, too long, empty host). tls: NULL takes https
 * only; else "http://" too (port 80, *tls false: a LAN download in automation builds). */
int mgh_url_split(const char *url, bool *tls, char *host, size_t host_cap, uint16_t *port, char *target,
		  size_t target_cap);

/* A URL for a log line (ota_url_for_log): host and path, never its userinfo, query or fragment (signed URLs carry
 * their tokens there), and path segments that look like tokens (32 or more of [A-Za-z0-9_-]) as their length. */
void mgh_url_for_log(const char *url, char *out, size_t cap);

/* The request: method, host, path, an optional bearer token (Authorization: Bearer), optional JSON body;
 * X-API-Version 1.0.0 and Connection: close as the ESP32 boards send. Returns the length, or < 0 if it doesn't
 * fit or a field holds CR or LF. */
int mgh_request(char *out, size_t cap, const char *method, const char *host, const char *path, const char *bearer,
		const char *body);

typedef struct {
	int status;
	size_t head_len;       /* bytes up to and including the blank line */
	long content_length;   /* -1: absent */
	bool chunked;
	int64_t date_s;        /* the Date header, unix seconds (0: none, or not a strict IMF-fixdate) */
	const char *location;  /* the Location header's value (into the buffer), or NULL */
	size_t location_len;
} mgh_head_t;

/* Parses the response head in buf: 0 complete, 1 not all here yet, < 0 malformed. */
int mgh_head(const char *buf, size_t len, mgh_head_t *h);

/* An HTTP Date in RFC 7231's IMF-fixdate form ("Sun, 06 Nov 1994 08:49:37 GMT", the weekday matching the date),
 * n characters, as unix seconds; 0 if it's anything else (vm_api_parse_http_date). */
int64_t mgh_http_date(const char *s, size_t n);

/* Decodes a chunked body in place; returns its length, or < 0 if it's malformed or cut short. */
long mgh_dechunk(char *body, size_t len);

#ifdef __cplusplus
}
#endif

#endif
