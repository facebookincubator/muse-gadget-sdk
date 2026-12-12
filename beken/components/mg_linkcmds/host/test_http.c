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

/* Host checks of display.draw_url's HTTP client (core/lc_http.c): URLs, the request, headers, bodies. */
#include <stdio.h>
#include <string.h>

#include "lc_http.h"

static int s_fails;
#define CHECK(c)                                                            \
	do {                                                                \
		if (!(c)) {                                                 \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
			s_fails++;                                          \
		}                                                           \
	} while (0)

typedef struct {
	const char *data;
	size_t len, pos;
	size_t step;   /* bytes per read: 1 splits every header and chunk line */
	bool fail_at_end;
} stream_t;

static int sread(void *ctx, uint8_t *buf, size_t cap)
{
	stream_t *s = ctx;
	if (s->pos == s->len) {
		return s->fail_at_end ? -1 : 0;
	}
	size_t n = s->len - s->pos;
	if (n > cap) {
		n = cap;
	}
	if (s->step && n > s->step) {
		n = s->step;
	}
	memcpy(buf, s->data + s->pos, n);
	s->pos += n;
	return (int)n;
}

static int fetch(const char *resp, size_t step, char *body, size_t cap, lc_http_t *h, bool fail_at_end)
{
	static stream_t s;
	s = (stream_t){resp, strlen(resp), 0, step, fail_at_end};
	lc_http_init(h, sread, &s);
	int rc = lc_http_head(h);
	if (rc) {
		return rc;
	}
	size_t have = 0;
	for (;;) {
		int n = lc_http_body(h, (uint8_t *)body + have, 7);   /* small reads */
		if (n < 0) {
			return -10;
		}
		have += (size_t)n;
		if (n < 7) {
			break;
		}
	}
	body[have] = 0;
	(void)cap;
	return (int)have;
}

static void test_url(void)
{
	lc_url_t u;
	CHECK(lc_url_parse("http://example.com", &u) == 0 && !u.https && u.port == 80 && !strcmp(u.host, "example.com") &&
	      !strcmp(u.path, "/"));
	CHECK(lc_url_parse("HTTPS://Img.Example.com:8443/a/b.jpg?x=1#frag", &u) == 0 && u.https && u.port == 8443 &&
	      !strcmp(u.path, "/a/b.jpg?x=1"));
	CHECK(lc_url_parse("https://user:pw@h.io/p", &u) == 0 && !strcmp(u.host, "h.io"));
	CHECK(lc_url_parse("http://h.io?q", &u) == 0 && !strcmp(u.path, "/?q"));
	CHECK(lc_url_parse("ftp://h.io/x", &u) == -1);
	CHECK(lc_url_parse("http:///x", &u) == -1);
	CHECK(lc_url_parse("http://h.io:99999/", &u) == -1);
	CHECK(lc_url_parse("http://h.io/a b", &u) == -1);
	CHECK(lc_url_parse("http://[::1]/", &u) == -1);
	lc_url_t b, o;
	lc_url_parse("http://h.io/dir/pic.jpg", &b);
	CHECK(lc_url_resolve(&b, "/other.jpg", &o) == 0 && !strcmp(o.host, "h.io") && !strcmp(o.path, "/other.jpg"));
	CHECK(lc_url_resolve(&b, "next.jpg", &o) == 0 && !strcmp(o.path, "/dir/next.jpg"));
	CHECK(lc_url_resolve(&b, "https://cdn.io/x.jpg", &o) == 0 && o.https && !strcmp(o.host, "cdn.io"));
	CHECK(lc_url_resolve(&b, "//cdn.io/y.jpg", &o) == 0 && !o.https && !strcmp(o.path, "/y.jpg"));
	/* nothing that breaks the request line, a query alone and a redirect's path included */
	CHECK(lc_url_parse("https://h.io?a\r\nX-Injected: 1", &u) == -1);
	CHECK(lc_url_parse("https://h.io?a b", &u) == -1);
	CHECK(lc_url_resolve(&b, "/x\ry.jpg", &o) == -1);
	CHECK(lc_url_resolve(&b, "next .jpg", &o) == -1);
	CHECK(lc_url_resolve(&b, "next\x7f.jpg", &o) == -1);
	/* what logs and status show: no user info, query or fragment */
	char shown[64];
	CHECK(lc_url_shown("https://u:pw@cdn.io/a/b.jpg?X-Amz-Signature=abc#f", shown, sizeof(shown)) &&
	      !strcmp(shown, "https://cdn.io/a/b.jpg?..."));
	CHECK(lc_url_shown("http://h.io?token=1", shown, sizeof(shown)) && !strcmp(shown, "http://h.io?..."));
	CHECK(lc_url_shown("workspace/pic.jpg", shown, sizeof(shown)) && !strcmp(shown, "workspace/pic.jpg"));
	CHECK(lc_url_shown("https://h.io/a-very-long-path.jpg", shown, 12) == 11 && !strcmp(shown, "https://h.i"));
	char req[256];
	lc_url_parse("http://h.io:8080/p.jpg", &u);
	CHECK(lc_http_request(req, sizeof(req), &u, "MuseGadget-AIT1/0.1.0 (+https://x)") &&
	      strstr(req, "GET /p.jpg HTTP/1.1\r\nHost: h.io:8080\r\nUser-Agent: MuseGadget-AIT1/0.1.0 (+https://x)\r\n") &&
	      strstr(req, "Connection: close\r\n\r\n"));
	lc_url_parse("https://h.io/p.jpg", &u);
	CHECK(lc_http_request(req, sizeof(req), &u, "UA") && strstr(req, "Host: h.io\r\n"));
	CHECK(lc_http_request(req, 20, &u, "UA") == 0);
	CHECK(lc_http_redirect(301) && lc_http_redirect(308) && !lc_http_redirect(200) && !lc_http_redirect(304));
}

static void test_bodies(void)
{
	char body[256];
	lc_http_t h;
	for (size_t step = 0; step <= 1; step++) {
		int n = fetch("HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: 11\r\n\r\nhello worldEXTRA", step,
			      body, sizeof(body), &h, false);
		CHECK(n == 11 && !strcmp(body, "hello world") && h.status == 200 && !strcmp(h.content_type, "image/jpeg"));
		n = fetch("HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n5\r\nhello\r\n6;ext=1\r\n world\r\n0\r\n\r\n",
			  step, body, sizeof(body), &h, false);
		CHECK(n == 11 && !strcmp(body, "hello world") && h.chunked);
		n = fetch("HTTP/1.0 200 OK\r\nServer: x\r\n\r\nto the close", step, body, sizeof(body), &h, false);
		CHECK(n == 12 && !strcmp(body, "to the close"));
		n = fetch("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 302 Found\r\nLocation: /next.jpg\r\nContent-Length: 0\r\n\r\n",
			  step, body, sizeof(body), &h, false);
		CHECK(n == 0 && h.status == 302 && !strcmp(h.location, "/next.jpg"));
	}
	/* a body that ends before its length, or a connection that fails: an error, not a short picture, with why */
	CHECK(fetch("HTTP/1.1 200 OK\r\nContent-Length: 20\r\n\r\nshort", 0, body, sizeof(body), &h, false) == -10);
	CHECK(h.why && !strcmp(h.why, "closed early") && h.body_bytes == 5 && h.content_length == 20);
	CHECK(fetch("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhel", 0, body, sizeof(body), &h, false) == -10);
	CHECK(h.why && !strcmp(h.why, "closed early"));
	CHECK(fetch("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\nhello\r\n", 0, body, sizeof(body), &h, false) == -10);
	CHECK(h.why && !strcmp(h.why, "bad chunk"));
	CHECK(fetch("HTTP/1.1 200 OK\r\n\r\nabc", 0, body, sizeof(body), &h, true) == -10);
	CHECK(h.why && !strcmp(h.why, "read failed"));
	CHECK(fetch("SSH-2.0-x\r\n\r\n", 0, body, sizeof(body), &h, false) == -2);
	CHECK(fetch("HTTP/1.1 200 OK\r\nContent-Length: 3\r\n", 0, body, sizeof(body), &h, false) == -1);
}

static void test_error_text(void)
{
	char out[100];
	/* Wikimedia's 400 page: CSS first, the first paragraph says what to fix */
	const char *wm = "<!DOCTYPE html>\n<html lang=\"en\">\n<meta charset=\"utf-8\">\n<title>Wikimedia Error</title>\n"
			 "<style>\n* { margin: 0; padding: 0; }\nbody { display: flex; }\n</style>\n<div class=\"content\">"
			 "<p>Use thumbnail sizes listed on https://w.wiki/GHai</p><p>If you report this error ...</p></div>";
	CHECK(lc_http_error_text((const uint8_t *)wm, strlen(wm), out, sizeof(out)) &&
	      !strcmp(out, "Use thumbnail sizes listed on https://w.wiki/GHai"));
	const char *t = "<html><head><title>404 Not Found</title></head><body><h1>Not Found</h1></body></html>";
	CHECK(lc_http_error_text((const uint8_t *)t, strlen(t), out, sizeof(out)) && !strcmp(out, "404 Not Found"));
	const char *plain = "Too many requests, slow down\r\nmore";
	CHECK(lc_http_error_text((const uint8_t *)plain, strlen(plain), out, sizeof(out)) &&
	      !strcmp(out, "Too many requests, slow down"));
	const char *nested = "<html><p>  Bad <b>thumb</b>\n size </p></html>";
	CHECK(lc_http_error_text((const uint8_t *)nested, strlen(nested), out, sizeof(out)) && !strcmp(out, "Bad thumb size"));
	/* only printable ASCII: no bytes a cut could leave half a UTF-8 character of, no control characters */
	const char *intl = "<html><p>Caf\xc3\xa9 \x01" "ferm\xc3\xa9\x1b[2J</p></html>";
	CHECK(lc_http_error_text((const uint8_t *)intl, strlen(intl), out, sizeof(out)) && !strcmp(out, "Caf ferm [2J"));
	char small[8];
	CHECK(lc_http_error_text((const uint8_t *)plain, strlen(plain), small, sizeof(small)) == 7 && !strcmp(small, "Too man"));
	CHECK(lc_http_error_text((const uint8_t *)"", 0, out, sizeof(out)) == 0);
}

int main(void)
{
	test_url();
	test_bodies();
	test_error_text();
	printf("test_http: %s\n", s_fails ? "FAILED" : "ok");
	return s_fails ? 1 : 0;
}
