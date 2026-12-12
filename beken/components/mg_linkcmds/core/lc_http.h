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
 * display.draw_url's HTTP/1.1 client, portable (the transport is the board's: a socket or TLS): the URL, the
 * request, the status and headers, redirects (3 at most, the scheme kept, as the ESP32 Home Link does), and the body by
 * Content-Length, chunked, or to the close.
 */
#ifndef LC_HTTP_H
#define LC_HTTP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LC_URL_HOST_MAX 128
#define LC_URL_PATH_MAX 768
#define LC_HTTP_MAX_REDIRECTS 3

typedef struct {
	bool https;
	char host[LC_URL_HOST_MAX];
	uint16_t port;
	char path[LC_URL_PATH_MAX];   /* from the first '/', query included; "/" when none */
} lc_url_t;

/* http:// or https:// only. 0, or -1 not such a URL, -2 a part too long. */
int lc_url_parse(const char *url, lc_url_t *u);
/* A Location against the URL it answered: absolute (any scheme: the caller checks it), or a path. 0 or < 0.
 * Every path, a query alone or a redirect's included, is refused (-1) with a control character, space or DEL. */
int lc_url_resolve(const lc_url_t *base, const char *location, lc_url_t *out);
/* url (or a path) for logs and status: without user info, query or fragment ("?..." when there was one), which
 * may carry an access token. Its length. */
size_t lc_url_shown(const char *url, char *out, size_t cap);
/* The GET request's bytes, or 0 when they don't fit. user_agent: who is asking, with a version and a contact (sites
such as Wikimedia refuse a bare name). */
size_t lc_http_request(char *out, size_t cap, const lc_url_t *u, const char *user_agent);

/* The connection's bytes: > 0 read, 0 closed, < 0 failed or timed out. */
typedef int (*lc_raw_fn)(void *ctx, uint8_t *buf, size_t cap);

typedef struct {
	lc_raw_fn raw;
	void *ctx;
	uint8_t buf[1024];
	size_t pos, len;
	int status;
	long content_length;     /* -1 unknown */
	bool chunked;
	char location[LC_URL_PATH_MAX];
	char content_type[48];
	long left;               /* in this chunk, or of the Content-Length */
	int chunk;               /* 0 a size line next, 1 in a chunk, 2 its CRLF next, 3 the end */
	bool eof, failed, closed;
	size_t body_bytes;
	const char *why;         /* when failed: "closed early", "bad chunk" or "read failed" (the transport says more) */
} lc_http_t;

void lc_http_init(lc_http_t *h, lc_raw_fn raw, void *ctx);
/* The status line and headers: 0, -1 the connection failed or closed first, -2 not HTTP, -3 headers too long. */
int lc_http_head(lc_http_t *h);
/* Up to len bytes of the body, waiting for all of them unless it ends: the count (short at its end), < 0 failed. */
int lc_http_body(lc_http_t *h, uint8_t *out, size_t len);
bool lc_http_redirect(int status);
/* What an error page says, for the result: the first paragraph of an HTML page (else its title), or the first
 * line of text; tags dropped, spaces collapsed, printable ASCII only, at most cap - 1 characters. 0 when there's
 * nothing to say.
 * body[n] must be 0. */
size_t lc_http_error_text(const uint8_t *body, size_t n, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
