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

/* display.draw_url's HTTP/1.1 client (lc_http.h). */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "lc_http.h"

/* Nothing that would break the request line: no control characters, spaces or DEL. 0 or -1. */
static int target_ok(const char *path)
{
	for (const char *c = path; *c; c++) {
		if ((unsigned char)*c <= 0x20 || *c == 0x7f) {
			return -1;
		}
	}
	return 0;
}

int lc_url_parse(const char *url, lc_url_t *u)
{
	memset(u, 0, sizeof(*u));
	const char *p;
	if (!strncasecmp(url, "https://", 8)) {
		u->https = true;
		p = url + 8;
	} else if (!strncasecmp(url, "http://", 7)) {
		p = url + 7;
	} else {
		return -1;
	}
	const char *end = p + strcspn(p, "/?#");
	const char *at = memchr(p, '@', (size_t)(end - p));
	if (at) {
		p = at + 1;   /* user info: not sent */
	}
	const char *colon = NULL;
	if (*p == '[') {
		return -1;    /* IPv6 literals: the station has IPv4 only */
	}
	for (const char *q = p; q < end; q++) {
		if (*q == ':') {
			colon = q;
		}
	}
	const char *hend = colon ? colon : end;
	if (hend == p || (size_t)(hend - p) >= sizeof(u->host)) {
		return hend == p ? -1 : -2;
	}
	memcpy(u->host, p, (size_t)(hend - p));
	for (char *c = u->host; *c; c++) {
		if (!isalnum((unsigned char)*c) && *c != '-' && *c != '.' && *c != '_') {
			return -1;
		}
	}
	u->port = u->https ? 443 : 80;
	if (colon) {
		char *e;
		long port = strtol(colon + 1, &e, 10);
		if (e != end || port < 1 || port > 65535) {
			return -1;
		}
		u->port = (uint16_t)port;
	}
	const char *path = end;
	size_t n = strcspn(path, "#");
	if (n == 0) {
		strcpy(u->path, "/");
		return 0;
	}
	if (*path == '?') {
		if (n + 2 > sizeof(u->path)) {
			return -2;
		}
		u->path[0] = '/';
		memcpy(u->path + 1, path, n);
		u->path[n + 1] = 0;
		return target_ok(u->path);
	}
	if (n + 1 > sizeof(u->path)) {
		return -2;
	}
	memcpy(u->path, path, n);
	u->path[n] = 0;
	return target_ok(u->path);
}

int lc_url_resolve(const lc_url_t *base, const char *location, lc_url_t *out)
{
	if (!strncasecmp(location, "http://", 7) || !strncasecmp(location, "https://", 8)) {
		return lc_url_parse(location, out);
	}
	if (!strncmp(location, "//", 2)) {
		char tmp[LC_URL_HOST_MAX + LC_URL_PATH_MAX + 16];
		snprintf(tmp, sizeof(tmp), "%s:%s", base->https ? "https" : "http", location);
		return lc_url_parse(tmp, out);
	}
	*out = *base;
	if (location[0] == '/') {
		if (strlen(location) >= sizeof(out->path)) {
			return -2;
		}
		strcpy(out->path, location);
		return target_ok(out->path);
	}
	/* relative to the base's directory */
	char *slash = strrchr(out->path, '/');
	size_t keep = slash ? (size_t)(slash - out->path) + 1 : 1;
	if (keep + strlen(location) >= sizeof(out->path)) {
		return -2;
	}
	out->path[keep] = 0;
	strcat(out->path, location);
	return target_ok(out->path);
}

size_t lc_url_shown(const char *url, char *out, size_t cap)
{
	if (!cap) {
		return 0;
	}
	const char *s = strstr(url, "://");
	size_t k = 0;
	if (s) {
		s += 3;
		size_t head = (size_t)(s - url);
		const char *auth_end = s + strcspn(s, "/?#");
		const char *at = memchr(s, '@', (size_t)(auth_end - s));
		k = (size_t)snprintf(out, cap, "%.*s", (int)head, url);
		s = at ? at + 1 : s;
	} else {
		s = url;
	}
	size_t n = strcspn(s, "?#");
	if (k < cap) {
		k += (size_t)snprintf(out + k, cap - k, "%.*s%s", (int)n, s, s[n] ? "?..." : "");
	}
	return k < cap ? k : cap - 1;
}

size_t lc_http_request(char *out, size_t cap, const lc_url_t *u, const char *user_agent)
{
	char port[8] = "";
	if (u->port != (u->https ? 443 : 80)) {
		snprintf(port, sizeof(port), ":%u", (unsigned)u->port);
	}
	int n = snprintf(out, cap,
			 "GET %s HTTP/1.1\r\nHost: %s%s\r\nUser-Agent: %s\r\nAccept: image/jpeg, */*\r\n"
			 "Accept-Encoding: identity\r\nConnection: close\r\n\r\n",
			 u->path, u->host, port, user_agent);
	return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

bool lc_http_redirect(int status)
{
	return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

void lc_http_init(lc_http_t *h, lc_raw_fn raw, void *ctx)
{
	memset(h, 0, sizeof(*h));
	h->raw = raw;
	h->ctx = ctx;
	h->content_length = -1;
}

/* One byte, or -1 (closed or failed). */
static int getb(lc_http_t *h)
{
	if (h->pos == h->len) {
		if (h->closed || h->failed) {
			return -1;
		}
		int n = h->raw(h->ctx, h->buf, sizeof(h->buf));
		if (n <= 0) {
			if (n < 0) {
				h->failed = true;
			} else {
				h->closed = true;
			}
			return -1;
		}
		h->pos = 0;
		h->len = (size_t)n;
	}
	return h->buf[h->pos++];
}

/* A line without its CRLF: its length, -1 the connection ended, -2 too long. */
static int line(lc_http_t *h, char *out, size_t cap)
{
	size_t n = 0;
	bool too_long = false;
	for (;;) {
		int c = getb(h);
		if (c < 0) {
			return -1;
		}
		if (c == '\n') {
			break;
		}
		if (n + 1 < cap) {
			out[n++] = (char)c;
		} else {
			too_long = true;
		}
	}
	if (n && out[n - 1] == '\r') {
		n--;
	}
	out[n] = 0;
	return too_long ? -2 : (int)n;
}

static const char *header_value(const char *l, const char *name)
{
	size_t n = strlen(name);
	if (strncasecmp(l, name, n) || l[n] != ':') {
		return NULL;
	}
	l += n + 1;
	while (*l == ' ' || *l == '\t') {
		l++;
	}
	return l;
}

int lc_http_head(lc_http_t *h)
{
	char l[LC_URL_PATH_MAX + 32];
	int n;
	do {
		n = line(h, l, sizeof(l));
		if (n < 0) {
			return n == -1 ? -1 : -2;
		}
		if (strncmp(l, "HTTP/1.", 7) || n < 12) {
			return -2;
		}
		h->status = atoi(l + 9);
		h->content_length = -1;
		h->chunked = false;
		h->location[0] = h->content_type[0] = 0;
		int lines = 0;
		while ((n = line(h, l, sizeof(l))) != 0) {
			if (n == -1) {
				return -1;
			}
			if (n == -2 || ++lines > 64) {
				return -3;
			}
			const char *v;
			if ((v = header_value(l, "Content-Length"))) {
				h->content_length = strtol(v, NULL, 10);
			} else if ((v = header_value(l, "Transfer-Encoding"))) {
				h->chunked = strstr(v, "chunked") || strstr(v, "Chunked");
			} else if ((v = header_value(l, "Location"))) {
				snprintf(h->location, sizeof(h->location), "%s", v);
			} else if ((v = header_value(l, "Content-Type"))) {
				snprintf(h->content_type, sizeof(h->content_type), "%s", v);
			}
		}
	} while (h->status >= 100 && h->status < 200);   /* interim answers (100 Continue) */
	if (h->chunked) {
		h->content_length = -1;
	}
	h->left = h->content_length > 0 ? h->content_length : 0;
	return 0;
}

int lc_http_body(lc_http_t *h, uint8_t *out, size_t len)
{
	size_t have = 0;
	while (have < len && !h->eof) {
		if (h->chunked) {
			if (h->chunk == 0 || h->chunk == 2) {
				char l[64];
				int n = line(h, l, sizeof(l));
				if (n < 0) {
					h->failed = true;
					h->why = n == -1 && h->closed ? "closed early" : n == -1 ? "read failed" : "bad chunk";
					return -1;
				}
				if (h->chunk == 2) {
					h->chunk = 0;   /* the chunk's CRLF */
					continue;
				}
				char *e;
				long size = strtol(l, &e, 16);
				if (e == l || size < 0) {
					h->failed = true;
					h->why = "bad chunk";
					return -1;
				}
				if (size == 0) {
					h->eof = true;   /* trailers are left unread: the connection closes */
					break;
				}
				h->left = size;
				h->chunk = 1;
			}
		} else if (h->content_length >= 0 && h->left == 0) {
			h->eof = true;
			break;
		}
		if (h->pos == h->len) {
			if (h->closed) {
				if (h->content_length >= 0 || h->chunked) {
					h->failed = true;   /* ended before its length */
					h->why = "closed early";
					return -1;
				}
				h->eof = true;   /* the body runs to the close */
				break;
			}
			int n = h->raw(h->ctx, h->buf, sizeof(h->buf));
			if (n < 0) {
				h->failed = true;
				h->why = "read failed";
				return -1;
			}
			if (n == 0) {
				h->closed = true;
				continue;
			}
			h->pos = 0;
			h->len = (size_t)n;
		}
		size_t k = h->len - h->pos;
		if (k > len - have) {
			k = len - have;
		}
		if ((h->chunked || h->content_length >= 0) && (long)k > h->left) {
			k = (size_t)h->left;
		}
		memcpy(out + have, h->buf + h->pos, k);
		h->pos += k;
		have += k;
		h->body_bytes += k;
		if (h->chunked || h->content_length >= 0) {
			h->left -= (long)k;
			if (h->chunked && h->left == 0) {
				h->chunk = 2;
			}
		}
	}
	return (int)have;
}

static bool tag_is(const char *p, const char *name)
{
	size_t k = strlen(name);
	return !strncasecmp(p, name, k) && (p[k] == '>' || p[k] == ' ' || p[k] == '\t' || p[k] == '/');
}

/* The text of [from, to): tags dropped, entities left, spaces collapsed, printable ASCII only (any web server writes
 * it, and it goes into Muse's result). */
static size_t text_of(const char *from, const char *to, char *out, size_t cap)
{
	size_t k = 0;
	bool space = true, in_tag = false;
	for (const char *p = from; p < to && k + 1 < cap; p++) {
		if (in_tag) {
			in_tag = *p != '>';
			continue;
		}
		if (*p == '<') {
			in_tag = true;
			continue;
		}
		unsigned char c = (unsigned char)*p;
		if (c >= 0x7f) {
			continue;
		}
		if (c <= ' ') {
			if (!space) {
				out[k++] = ' ';
				space = true;
			}
			continue;
		}
		out[k++] = (char)c;
		space = false;
	}
	while (k && out[k - 1] == ' ') {
		k--;
	}
	out[k] = 0;
	return k;
}

/* The first <name>...</name> after skipping <style> and <script>: its text. */
static size_t element(const char *s, const char *end, const char *name, char *out, size_t cap)
{
	for (const char *p = s; p < end; p++) {
		if (*p != '<') {
			continue;
		}
		if (tag_is(p + 1, "style") || tag_is(p + 1, "script")) {
			const char *close = p + 1;
			const char *tag = tag_is(p + 1, "style") ? "</style" : "</script";
			for (; close < end && strncasecmp(close, tag, strlen(tag)); close++) {
			}
			p = close;
			continue;
		}
		if (tag_is(p + 1, name)) {
			const char *open = memchr(p, '>', (size_t)(end - p));
			if (!open) {
				return 0;
			}
			const char *close = open;
			for (; close < end && !(close[0] == '<' && close + 1 < end && close[1] == '/' && tag_is(close + 2, name));
			     close++) {
			}
			size_t k = text_of(open + 1, close, out, cap);
			if (k) {
				return k;
			}
			p = close;
		}
	}
	return 0;
}

size_t lc_http_error_text(const uint8_t *body, size_t n, char *out, size_t cap)
{
	if (!cap) {
		return 0;
	}
	out[0] = 0;
	const char *s = (const char *)body, *end = s + n;
	bool html = false;
	for (const char *p = s; p + 5 <= end && p < s + 512; p++) {
		if (!strncasecmp(p, "<html", 5) || !strncasecmp(p, "<!doc", 5)) {
			html = true;
			break;
		}
	}
	if (html) {
		size_t k = element(s, end, "p", out, cap);
		return k ? k : element(s, end, "title", out, cap);
	}
	const char *eol = s;
	while (eol < end && *eol != '\n' && *eol != '\r') {
		eol++;
	}
	return text_of(s, eol, out, cap);
}
