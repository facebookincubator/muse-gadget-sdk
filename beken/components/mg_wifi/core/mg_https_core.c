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

/* HTTP/1.1 pieces for the Muse API calls (mg_https_core.h). */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "mg_https_core.h"

int mgh_url_parse(const char *url, char *host, size_t host_cap, uint16_t *port, char *base, size_t base_cap)
{
	static const char scheme[] = "https://";
	if (!url || strncmp(url, scheme, sizeof(scheme) - 1) != 0) {
		return -1;
	}
	const char *h = url + sizeof(scheme) - 1;
	const char *end = h + strcspn(h, ":/?#");
	size_t hl = (size_t)(end - h);
	if (hl == 0 || hl >= host_cap) {
		return -2;
	}
	memcpy(host, h, hl);
	host[hl] = 0;
	*port = 443;
	const char *p = end;
	if (*p == ':') {
		char *e;
		long v = strtol(p + 1, &e, 10);
		if (e == p + 1 || v <= 0 || v > 65535) {
			return -3;
		}
		*port = (uint16_t)v;
		p = e;
	}
	size_t bl = strcspn(p, "?#");
	while (bl > 0 && p[bl - 1] == '/') {
		bl--;
	}
	if (bl >= base_cap) {
		return -4;
	}
	memcpy(base, p, bl);
	base[bl] = 0;
	return 0;
}

static bool clean(const char *s)
{
	return !s || !strpbrk(s, "\r\n");
}

int mgh_request(char *out, size_t cap, const char *method, const char *host, const char *path, const char *bearer,
		const char *body)
{
	if (!clean(method) || !clean(host) || !clean(path) || !clean(bearer) || !method || !host || !path) {
		return -1;
	}
	int n = snprintf(out, cap,
			 "%s %s HTTP/1.1\r\nHost: %s\r\n%s%s%sX-API-Version: 1.0.0\r\nAccept: application/json\r\n"
			 "Connection: close\r\n",
			 method, path, host, bearer ? "Authorization: Bearer " : "", bearer ? bearer : "",
			 bearer ? "\r\n" : "");
	if (n < 0 || (size_t)n >= cap) {
		return -2;
	}
	int m;
	if (body) {
		m = snprintf(out + n, cap - (size_t)n, "Content-Type: application/json\r\nContent-Length: %u\r\n\r\n%s",
			     (unsigned)strlen(body), body);
	} else {
		m = snprintf(out + n, cap - (size_t)n, "\r\n");
	}
	if (m < 0 || (size_t)(n + m) >= cap) {
		return -2;
	}
	return n + m;
}

/* Case-insensitive prefix match of a header line. */
static bool header_is(const char *line, size_t len, const char *name)
{
	size_t n = strlen(name);
	if (len <= n || line[n] != ':') {
		return false;
	}
	for (size_t i = 0; i < n; i++) {
		if (tolower((unsigned char)line[i]) != tolower((unsigned char)name[i])) {
			return false;
		}
	}
	return true;
}

static int two_digits(const char *s)
{
	return isdigit((unsigned char)s[0]) && isdigit((unsigned char)s[1]) ? (s[0] - '0') * 10 + (s[1] - '0') : -1;
}

/* Days from 1970-01-01 to y-m-d (proleptic Gregorian; Howard Hinnant's days_from_civil, as vm_api.c). */
static int64_t days_from_civil(int64_t y, int m, int d)
{
	y -= m <= 2;
	int64_t era = (y >= 0 ? y : y - 399) / 400;
	int64_t yoe = y - era * 400;
	int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

int64_t mgh_http_date(const char *s, size_t n)
{
	static const char days[7][4] = {"Thu", "Fri", "Sat", "Sun", "Mon", "Tue", "Wed"};   /* 1970-01-01 a Thursday */
	static const char months[12][4] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
	/* "Sun, 06 Nov 1994 08:49:37 GMT": exactly 29 characters (vm_api_parse_http_date) */
	if (!s || n != 29 || s[3] != ',' || s[4] != ' ' || s[7] != ' ' || s[11] != ' ' || s[16] != ' ' || s[19] != ':' ||
	    s[22] != ':' || s[25] != ' ' || strncmp(s + 26, "GMT", 3) != 0) {
		return 0;
	}
	int day = two_digits(s + 5), hh = two_digits(s + 17), mm = two_digits(s + 20), ss = two_digits(s + 23);
	int y_hi = two_digits(s + 12), y_lo = two_digits(s + 14);
	int month = -1;
	for (int i = 0; i < 12; i++) {
		if (memcmp(s + 8, months[i], 3) == 0) {
			month = i + 1;
		}
	}
	if (day < 1 || hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60 || y_hi < 0 || y_lo < 0 || month < 1) {
		return 0;
	}
	int year = y_hi * 100 + y_lo;
	static const int mdays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
	if (day > mdays[month - 1] + (month == 2 && leap)) {
		return 0;
	}
	int64_t d = days_from_civil(year, month, day);
	int64_t wd = ((d % 7) + 7) % 7;
	if (memcmp(s, days[wd], 3) != 0) {
		return 0;   /* the weekday must be the date's */
	}
	return d * 86400 + hh * 3600 + mm * 60 + (ss == 60 ? 59 : ss);
}

int mgh_head(const char *buf, size_t len, mgh_head_t *h)
{
	const char *end = NULL;
	for (size_t i = 0; i + 3 < len; i++) {
		if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
			end = buf + i;
			break;
		}
	}
	if (!end) {
		return 1;
	}
	memset(h, 0, sizeof(*h));
	h->content_length = -1;
	h->head_len = (size_t)(end - buf) + 4;
	if (strncmp(buf, "HTTP/1.", 7) != 0 || end - buf < 12 || buf[8] != ' ') {
		return -1;
	}
	if (!isdigit((unsigned char)buf[9]) || !isdigit((unsigned char)buf[10]) || !isdigit((unsigned char)buf[11])) {
		return -1;
	}
	h->status = (buf[9] - '0') * 100 + (buf[10] - '0') * 10 + (buf[11] - '0');
	const char *line = strstr(buf, "\r\n");
	while (line && line < end) {
		line += 2;
		const char *eol = strstr(line, "\r\n");
		if (!eol || eol > end) {
			eol = end;
		}
		size_t ll = (size_t)(eol - line);
		if (header_is(line, ll, "Content-Length")) {
			h->content_length = strtol(line + 15, NULL, 10);
		} else if (header_is(line, ll, "Location")) {
			const char *v = line + 9;
			while (v < eol && *v == ' ') {
				v++;
			}
			h->location = v;
			h->location_len = (size_t)(eol - v);
		} else if (header_is(line, ll, "Date")) {
			const char *v = line + 5;
			while (v < eol && *v == ' ') {
				v++;
			}
			h->date_s = mgh_http_date(v, (size_t)(eol - v));
		} else if (header_is(line, ll, "Transfer-Encoding")) {
			for (const char *p = line + 18; p + 7 <= eol; p++) {
				if (!strncasecmp(p, "chunked", 7)) {
					h->chunked = true;
				}
			}
		}
		line = eol;
		if (eol == end) {
			break;
		}
	}
	return 0;
}

long mgh_dechunk(char *body, size_t len)
{
	size_t r = 0, w = 0;
	for (;;) {
		char *e;
		if (r >= len) {
			return -1;
		}
		unsigned long n = strtoul(body + r, &e, 16);
		if (e == body + r) {
			return -1;
		}
		char *crlf = memchr(e, '\n', len - (size_t)(e - body));   /* skips chunk extensions */
		if (!crlf) {
			return -1;
		}
		r = (size_t)(crlf - body) + 1;
		if (n == 0) {
			return (long)w;
		}
		if (n > len - r || len - r - n < 2) {
			return -1;
		}
		memmove(body + w, body + r, n);
		w += n;
		r += n + 2;
	}
}

int mgh_url_split(const char *url, bool *tls, char *host, size_t host_cap, uint16_t *port, char *target,
		  size_t target_cap)
{
	bool secure = url && !strncmp(url, "https://", 8);
	if (!url || (!secure && (!tls || strncmp(url, "http://", 7) != 0))) {
		return -1;
	}
	if (tls) {
		*tls = secure;
	}
	const char *p = url + (secure ? 8 : 7);
	size_t auth = strcspn(p, "/?#");
	const char *h = p;
	for (size_t i = 0; i < auth; i++) {
		if (p[i] == '@') {
			h = p + i + 1;   /* userinfo dropped */
		}
	}
	size_t hl = (size_t)(p + auth - h);
	const char *colon = memchr(h, ':', hl);
	*port = secure ? 443 : 80;
	if (colon) {
		char *end;
		long v = strtol(colon + 1, &end, 10);
		if (end != p + auth || v <= 0 || v > 65535) {
			return -2;
		}
		*port = (uint16_t)v;
		hl = (size_t)(colon - h);
	}
	if (!hl || hl >= host_cap) {
		return -2;
	}
	memcpy(host, h, hl);
	host[hl] = 0;
	const char *t = p + auth;
	size_t tl = strcspn(t, "#");
	if (!tl) {
		if (target_cap < 2) {
			return -3;
		}
		strcpy(target, "/");
		return 0;
	}
	if (*t == '?') {
		if (tl + 2 > target_cap) {
			return -3;
		}
		target[0] = '/';
		memcpy(target + 1, t, tl);
		target[tl + 1] = 0;
		return 0;
	}
	if (tl + 1 > target_cap) {
		return -3;
	}
	memcpy(target, t, tl);
	target[tl] = 0;
	return 0;
}

static bool token_char(char c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

/* Appends [p, p + n) to out (at *len), printable only; false once full. */
static bool put(char *out, size_t cap, size_t *len, const char *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (*len + 1 >= cap) {
			return false;
		}
		char c = p[i];
		out[(*len)++] = c >= 0x20 && c < 0x7F ? c : '?';
	}
	out[*len] = 0;
	return true;
}

void mgh_url_for_log(const char *url, char *out, size_t cap)
{
	if (!out || !cap) {
		return;
	}
	out[0] = 0;
	if (!url || !*url) {
		snprintf(out, cap, "(no URL)");
		return;
	}
	const char *p = strstr(url, "://");
	p = p ? p + 3 : url;
	size_t auth = strcspn(p, "/?#");
	const char *host = p;
	for (size_t i = 0; i < auth; i++) {
		if (p[i] == '@') {
			host = p + i + 1;
		}
	}
	size_t len = 0;
	bool fits = put(out, cap, &len, host, (size_t)(p + auth - host));
	const char *path = p + auth;
	size_t pl = strcspn(path, "?#");
	for (size_t i = 0; fits && i < pl;) {
		if (path[i] == '/') {
			fits = put(out, cap, &len, "/", 1);
			i++;
			continue;
		}
		size_t seg = strcspn(path + i, "/?#");
		bool tokenish = seg >= 32;
		for (size_t k = 0; tokenish && k < seg; k++) {
			tokenish = token_char(path[i + k]);
		}
		if (tokenish) {
			char masked[24];
			int m = snprintf(masked, sizeof(masked), "<%u chars>", (unsigned)seg);
			fits = put(out, cap, &len, masked, (size_t)m);
		} else {
			fits = put(out, cap, &len, path + i, seg);
		}
		i += seg;
	}
	if (fits && path[pl] != 0) {
		fits = put(out, cap, &len, " (query dropped)", 16);
	}
	if (!fits && cap > 4) {
		memcpy(out + cap - 4, "...", 4);
	}
}
