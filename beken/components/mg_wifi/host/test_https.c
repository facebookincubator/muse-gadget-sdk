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

/* Host checks for core/mg_https_core.c: the URL split, the request, the response head, chunked bodies. */
#include <stdio.h>
#include <string.h>

#include "mg_https_core.h"

static int failures;
#define CHECK(c)                                                                                                   \
	do {                                                                                                       \
		if (!(c)) {                                                                                        \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                                \
			failures++;                                                                                \
		}                                                                                                  \
	} while (0)

int main(void)
{
	char host[64], base[64], buf[512];
	uint16_t port;

	CHECK(mgh_url_parse("https://api.muse.ai", host, sizeof(host), &port, base, sizeof(base)) == 0);
	CHECK(!strcmp(host, "api.muse.ai") && port == 443 && !strcmp(base, ""));
	CHECK(mgh_url_parse("https://api.muse.ai/", host, sizeof(host), &port, base, sizeof(base)) == 0 && !strcmp(base, ""));
	CHECK(mgh_url_parse("https://h.example:8443/v2/x/?q=1", host, sizeof(host), &port, base, sizeof(base)) == 0);
	CHECK(!strcmp(host, "h.example") && port == 8443 && !strcmp(base, "/v2/x"));
	CHECK(mgh_url_parse("http://api.muse.ai", host, sizeof(host), &port, base, sizeof(base)) < 0);
	CHECK(mgh_url_parse("https://", host, sizeof(host), &port, base, sizeof(base)) < 0);
	CHECK(mgh_url_parse("https://h:0/", host, sizeof(host), &port, base, sizeof(base)) < 0);

	int n = mgh_request(buf, sizeof(buf), "GET", "api.muse.ai", "/fetch_vms", "tok123", NULL);
	CHECK(n > 0 && (size_t)n == strlen(buf));
	CHECK(!strncmp(buf, "GET /fetch_vms HTTP/1.1\r\nHost: api.muse.ai\r\nAuthorization: Bearer tok123\r\n", 74));
	CHECK(strstr(buf, "X-API-Version: 1.0.0\r\n") && strstr(buf, "Connection: close\r\n") &&
	      !strcmp(buf + n - 4, "\r\n\r\n"));
	n = mgh_request(buf, sizeof(buf), "POST", "h", "/p", NULL, "{\"a\":1}");
	CHECK(n > 0 && strstr(buf, "Content-Length: 7\r\n\r\n{\"a\":1}") && !strstr(buf, "Authorization"));
	CHECK(mgh_request(buf, sizeof(buf), "GET", "h", "/p", "bad\r\ntoken", NULL) < 0);
	CHECK(mgh_request(buf, 40, "GET", "api.muse.ai", "/fetch_vms", "tok", NULL) < 0);

	mgh_head_t h;
	const char *r1 = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\ncontent-length: 7\r\n\r\n{\"a\":1}";
	CHECK(mgh_head(r1, strlen(r1), &h) == 0 && h.status == 200 && h.content_length == 7 && !h.chunked);
	CHECK(!strcmp(r1 + h.head_len, "{\"a\":1}"));
	CHECK(mgh_head(r1, 20, &h) == 1);
	const char *r2 = "HTTP/1.1 401 Unauthorized\r\nTransfer-Encoding: chunked\r\n\r\n";
	CHECK(mgh_head(r2, strlen(r2), &h) == 0 && h.status == 401 && h.chunked && h.content_length == -1);
	CHECK(mgh_head("XTTP/1.1 200 OK\r\n\r\n", 19, &h) < 0);

	char body[] = "4\r\n{\"vm\r\n6;ext=1\r\n_list\"\r\n3\r\n:[]\r\n1\r\n}\r\n0\r\n\r\n";
	long bl = mgh_dechunk(body, strlen(body));
	CHECK(bl == 14 && !memcmp(body, "{\"vm_list\":[]}", 14));
	char cut[] = "a\r\n0123";
	CHECK(mgh_dechunk(cut, strlen(cut)) < 0);
	char junk[] = "zz\r\n";
	CHECK(mgh_dechunk(junk, strlen(junk)) < 0);
	/* any https URL: host, port, the target as it is */
	char t[128];
	bool tls = false;
	CHECK(mgh_url_split("https://u:p@cdn.example:8443/a/b.bin?x=1&y=2#frag", NULL, host, sizeof(host), &port, t, sizeof(t)) == 0 &&
	      !strcmp(host, "cdn.example") && port == 8443 && !strcmp(t, "/a/b.bin?x=1&y=2"));
	CHECK(mgh_url_split("https://h.example", NULL, host, sizeof(host), &port, t, sizeof(t)) == 0 && !strcmp(t, "/") && port == 443);
	CHECK(mgh_url_split("https://h.example?q", NULL, host, sizeof(host), &port, t, sizeof(t)) == 0 && !strcmp(t, "/?q"));
	CHECK(mgh_url_split("http://h.example/x", NULL, host, sizeof(host), &port, t, sizeof(t)) < 0);   /* https only */
	CHECK(mgh_url_split("https://h.example:99999/x", NULL, host, sizeof(host), &port, t, sizeof(t)) < 0);
	/* http:// where the caller takes it (LAN downloads in automation builds) */
	CHECK(mgh_url_split("http://192.168.68.50:8000/aitoy.smp.bin", &tls, host, sizeof(host), &port, t, sizeof(t)) == 0 &&
	      !tls && !strcmp(host, "192.168.68.50") && port == 8000 && !strcmp(t, "/aitoy.smp.bin"));
	CHECK(mgh_url_split("http://h.example", &tls, host, sizeof(host), &port, t, sizeof(t)) == 0 && !tls && port == 80);
	CHECK(mgh_url_split("https://h.example/x", &tls, host, sizeof(host), &port, t, sizeof(t)) == 0 && tls && port == 443);
	CHECK(mgh_url_split("ftp://h.example/x", &tls, host, sizeof(host), &port, t, sizeof(t)) < 0);
	/* a URL for a log line: no userinfo, query or token-like segment */
	mgh_url_for_log("https://user:secret@h.example/dl/0123456789abcdefABCDEF0123456789_-/fw.bin?sig=SECRET#f", t, sizeof(t));
	CHECK(!strcmp(t, "h.example/dl/<34 chars>/fw.bin (query dropped)"));
	mgh_url_for_log(NULL, t, sizeof(t));
	CHECK(!strcmp(t, "(no URL)"));
	/* Location */
	const char *moved = "HTTP/1.1 302 Found\r\nLocation: https://b.example/x\r\nContent-Length: 0\r\n\r\n";
	CHECK(mgh_head(moved, strlen(moved), &h) == 0 && h.status == 302 && h.location_len == 19 &&
	      !strncmp(h.location, "https://b.example/x", 19));
	/* the Date header (vm_api_parse_http_date's cases) */
	CHECK(mgh_http_date("Sun, 06 Nov 1994 08:49:37 GMT", 29) == 784111777);
	CHECK(mgh_http_date("Mon, 06 Nov 1994 08:49:37 GMT", 29) == 0);   /* the wrong weekday */
	CHECK(mgh_http_date("Thu, 29 Feb 2024 23:59:60 GMT", 29) == 1709251199);
	CHECK(mgh_http_date("Fri, 29 Feb 2023 00:00:00 GMT", 29) == 0);
	CHECK(mgh_http_date("Sun, 06 Nov 1994 08:49:37 UTC", 29) == 0);
	const char *dated = "HTTP/1.1 200 OK\r\nDate: Wed, 09 Dec 2026 05:00:00 GMT\r\nContent-Length: 0\r\n\r\n";
	CHECK(mgh_head(dated, strlen(dated), &h) == 0 && h.date_s == 1796792400);

	if (failures) {
		fprintf(stderr, "%d checks failed\n", failures);
		return 1;
	}
	printf("https pieces (URL, any URL split, log-safe URL, request, head, chunked, Date, Location): ok\n");
	return 0;
}
