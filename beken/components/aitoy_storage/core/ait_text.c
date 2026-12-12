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

#include <stdio.h>
#include <string.h>

#include "ait_text.h"

/* ---- console lines ---- */

void ait_line_init(ait_line_t *l)
{
	memset(l, 0, sizeof(*l));
}

bool ait_line_feed(ait_line_t *l, uint8_t c, uint8_t *echo, size_t *echo_len)
{
	size_t e = 0;
	bool done = false;
	bool after_cr = l->last_cr;
	l->last_cr = c == '\r';
	if (c == '\n' && after_cr) {
		if (echo_len) {
			*echo_len = 0;
		}
		return false;           /* the LF of CR LF */
	}
	if (c == '\r' || c == '\n') {
		if (echo) {
			echo[e++] = '\r';
			echo[e++] = '\n';
		}
		l->buf[l->len] = 0;
		done = l->len > 0 && !l->overflow;
		if (!done) {
			l->len = 0;
		}
		l->overflow = false;
	} else if (c == 0x08 || c == 0x7F) {
		if (l->len > 0) {
			l->len--;
			if (echo) {
				echo[e++] = 0x08;
				echo[e++] = ' ';
				echo[e++] = 0x08;
			}
		}
	} else if (c == 0x03) {
		l->len = 0;
		l->overflow = false;
		if (echo) {
			echo[e++] = '\r';
			echo[e++] = '\n';
		}
	} else if (c >= 0x20 || c == '\t') {
		if (l->len < AIT_LINE_MAX) {
			l->buf[l->len++] = (char)(c == '\t' ? ' ' : c);
			if (echo) {
				echo[e++] = c == '\t' ? ' ' : c;
			}
		} else {
			l->overflow = true;
		}
	}
	if (echo_len) {
		*echo_len = e;
	}
	if (done) {
		l->len = 0;     /* the caller reads buf now; the next byte starts a new line */
	}
	return done;
}

/* ---- UTF-8 ---- */

size_t ait_utf8_char(const uint8_t *p, size_t n, uint32_t *cp)
{
	if (!n) {
		return 0;
	}
	uint8_t c = p[0];
	size_t k;
	uint32_t u, min;
	if (c < 0x80) {
		*cp = c;
		return 1;
	} else if (c >= 0xC2 && c <= 0xDF) {
		k = 2;
		u = c & 0x1F;
		min = 0x80;
	} else if (c >= 0xE0 && c <= 0xEF) {
		k = 3;
		u = c & 0x0F;
		min = 0x800;
	} else if (c >= 0xF0 && c <= 0xF4) {
		k = 4;
		u = c & 0x07;
		min = 0x10000;
	} else {
		return 0;
	}
	if (k > n) {
		return 0;
	}
	for (size_t i = 1; i < k; i++) {
		if ((p[i] & 0xC0) != 0x80) {
			return 0;
		}
		u = u << 6 | (p[i] & 0x3F);
	}
	if (u < min || u > 0x10FFFF || (u >= 0xD800 && u <= 0xDFFF)) {
		return 0;
	}
	*cp = u;
	return k;
}

void ait_text_clean(char *s)
{
	uint8_t *r = (uint8_t *)s, *w = (uint8_t *)s;
	size_t left = strlen(s);
	while (left) {
		uint32_t cp;
		size_t k = ait_utf8_char(r, left, &cp);
		if (!k) {
			*w++ = '?';
			k = 1;
		} else if (cp == '\t') {
			*w++ = ' ';
		} else if (cp >= 0x20 && !(cp >= 0x7F && cp <= 0x9F)) {
			memmove(w, r, k);
			w += k;
		}
		r += k;
		left -= k;
	}
	*w = 0;
}

size_t ait_utf8_cut(const char *s, size_t max)
{
	size_t n = strlen(s);
	if (n <= max) {
		return n;
	}
	while (max && ((uint8_t)s[max] & 0xC0) == 0x80) {
		max--;
	}
	return max;
}

/* ---- JSON out ---- */

static void put(ait_json_t *j, const char *s, size_t n)
{
	if (j->overflow) {
		return;
	}
	if (j->len + n + 1 > j->cap) {
		j->overflow = true;
		return;
	}
	memcpy(j->buf + j->len, s, n);
	j->len += n;
	j->buf[j->len] = 0;
}

static void sep(ait_json_t *j)
{
	if (j->comma) {
		put(j, ",", 1);
	}
	j->comma = true;
}

void ait_json_init(ait_json_t *j, char *buf, size_t cap)
{
	memset(j, 0, sizeof(*j));
	j->buf = buf;
	j->cap = cap;
	if (cap) {
		buf[0] = 0;
	}
}

void ait_json_raw(ait_json_t *j, const char *s)
{
	sep(j);
	put(j, s, strlen(s));
}

void ait_json_obj(ait_json_t *j)
{
	sep(j);
	put(j, "{", 1);
	j->comma = false;
}

void ait_json_arr(ait_json_t *j)
{
	sep(j);
	put(j, "[", 1);
	j->comma = false;
}

void ait_json_end_obj(ait_json_t *j)
{
	put(j, "}", 1);
	j->comma = true;
}

void ait_json_end_arr(ait_json_t *j)
{
	put(j, "]", 1);
	j->comma = true;
}

static void put_str(ait_json_t *j, const char *s, size_t n)
{
	put(j, "\"", 1);
	for (size_t i = 0; i < n; i++) {
		uint8_t c = (uint8_t)s[i];
		char e[8];
		if (c == '"' || c == '\\') {
			e[0] = '\\';
			e[1] = (char)c;
			put(j, e, 2);
		} else if (c == '\n') {
			put(j, "\\n", 2);
		} else if (c == '\r') {
			put(j, "\\r", 2);
		} else if (c == '\t') {
			put(j, "\\t", 2);
		} else if (c < 0x20 || c == 0x7F) {
			snprintf(e, sizeof(e), "\\u%04x", c);
			put(j, e, 6);
		} else if (c < 0x80) {
			put(j, (const char *)&s[i], 1);
		} else {
			uint32_t cp;
			size_t k = ait_utf8_char((const uint8_t *)s + i, n - i, &cp);
			if (k) {
				put(j, s + i, k);
				i += k - 1;
			} else {
				put(j, "\\ufffd", 6);   /* not UTF-8 (a FAT name in the card's code page, say) */
			}
		}
	}
	put(j, "\"", 1);
}

void ait_json_key(ait_json_t *j, const char *k)
{
	sep(j);
	put_str(j, k, strlen(k));
	put(j, ":", 1);
	j->comma = false;
}

void ait_json_str(ait_json_t *j, const char *s)
{
	ait_json_strn(j, s, strlen(s));
}

void ait_json_strn(ait_json_t *j, const char *s, size_t n)
{
	sep(j);
	put_str(j, s, n);
}

void ait_json_int(ait_json_t *j, long long v)
{
	char b[24];
	int n = snprintf(b, sizeof(b), "%lld", v);
	sep(j);
	put(j, b, (size_t)n);
}

void ait_json_bool(ait_json_t *j, bool v)
{
	ait_json_raw(j, v ? "true" : "false");
}

void ait_json_null(ait_json_t *j)
{
	ait_json_raw(j, "null");
}

size_t ait_json_error(char *out, size_t cap, const char *code, const char *msg)
{
	ait_json_t j;
	ait_json_init(&j, out, cap);
	ait_json_obj(&j);
	ait_json_key(&j, "ok");
	ait_json_bool(&j, false);
	ait_json_key(&j, "error");
	ait_json_obj(&j);
	ait_json_key(&j, "code");
	ait_json_str(&j, code);
	ait_json_key(&j, "message");
	ait_json_str(&j, msg);
	ait_json_end_obj(&j);
	ait_json_end_obj(&j);
	return j.overflow ? 0 : j.len;
}

ait_json_mark_t ait_json_mark(const ait_json_t *j)
{
	return (ait_json_mark_t){ j->len, j->comma };
}

void ait_json_rewind(ait_json_t *j, ait_json_mark_t m)
{
	if (m.len > j->len) {
		return;
	}
	j->len = m.len;
	j->comma = m.comma;
	j->overflow = false;
	if (j->cap) {
		j->buf[j->len] = 0;
	}
}

size_t ait_json_done(ait_json_t *j)
{
	if (!j->overflow) {
		return j->len;
	}
	return ait_json_error(j->buf, j->cap, "failed", "result too large");
}

/* ---- JSON in ---- */

static const char *ws(const char *p)
{
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
		p++;
	}
	return p;
}

/* Scans a string at p (on its opening quote). Copies the unescaped text to out when given. Returns the
 * position after the closing quote, or NULL. */
static const char *scan_str(const char *p, char *out, size_t cap, bool *cut)
{
	size_t n = 0;
	if (*p != '"') {
		return NULL;
	}
	p++;
	while (*p && *p != '"') {
		char c = *p++;
		if (c == '\\') {
			char e = *p++;
			switch (e) {
			case 'n':
				c = '\n';
				break;
			case 't':
				c = '\t';
				break;
			case 'r':
				c = '\r';
				break;
			case 'b':
				c = 0x08;
				break;
			case 'f':
				c = 0x0C;
				break;
			case 'u': {
				unsigned v = 0;
				for (int i = 0; i < 4; i++) {
					char h = *p++;
					v <<= 4;
					if (h >= '0' && h <= '9') {
						v |= (unsigned)(h - '0');
					} else if (h >= 'a' && h <= 'f') {
						v |= (unsigned)(h - 'a' + 10);
					} else if (h >= 'A' && h <= 'F') {
						v |= (unsigned)(h - 'A' + 10);
					} else {
						return NULL;
					}
				}
				/* the BMP as UTF-8 (surrogates pass through as-is) */
				char u[3];
				size_t k;
				if (v < 0x80) {
					u[0] = (char)v;
					k = 1;
				} else if (v < 0x800) {
					u[0] = (char)(0xC0 | v >> 6);
					u[1] = (char)(0x80 | (v & 0x3F));
					k = 2;
				} else {
					u[0] = (char)(0xE0 | v >> 12);
					u[1] = (char)(0x80 | ((v >> 6) & 0x3F));
					u[2] = (char)(0x80 | (v & 0x3F));
					k = 3;
				}
				for (size_t i = 0; i < k; i++) {
					if (out && n + 1 < cap) {
						out[n++] = u[i];
					} else if (out && cut) {
						*cut = true;
					}
				}
				continue;
			}
			case '"':
			case '\\':
			case '/':
				c = e;
				break;
			default:
				return NULL;
			}
		}
		if (out && n + 1 < cap) {
			out[n++] = c;
		} else if (out && cut) {
			*cut = true;
		}
	}
	if (*p != '"') {
		return NULL;
	}
	if (out && cap) {
		out[n] = 0;
	}
	return p + 1;
}

/* Skips one value. Returns the position after it, or NULL. */
static const char *skip_value(const char *p, int depth)
{
	p = ws(p);
	if (depth > 16) {
		return NULL;
	}
	if (*p == '"') {
		return scan_str(p, NULL, 0, NULL);
	}
	if (*p == '{' || *p == '[') {
		char close = *p == '{' ? '}' : ']';
		bool obj = *p == '{';
		p = ws(p + 1);
		if (*p == close) {
			return p + 1;
		}
		for (;;) {
			if (obj) {
				p = scan_str(ws(p), NULL, 0, NULL);
				if (!p) {
					return NULL;
				}
				p = ws(p);
				if (*p++ != ':') {
					return NULL;
				}
			}
			p = skip_value(p, depth + 1);
			if (!p) {
				return NULL;
			}
			p = ws(p);
			if (*p == ',') {
				p++;
				continue;
			}
			if (*p == close) {
				return p + 1;
			}
			return NULL;
		}
	}
	if (!strncmp(p, "true", 4) || !strncmp(p, "null", 4)) {
		return p + 4;
	}
	if (!strncmp(p, "false", 5)) {
		return p + 5;
	}
	const char *s = p;
	if (*p == '-') {
		p++;
	}
	while ((*p >= '0' && *p <= '9') || *p == '.' || *p == 'e' || *p == 'E' || *p == '+' || *p == '-') {
		p++;
	}
	return p > s ? p : NULL;
}

bool ait_json_is_object(const char *obj)
{
	if (!obj) {
		return false;
	}
	const char *p = ws(obj);
	if (*p != '{') {
		return false;
	}
	p = skip_value(p, 0);
	return p && *ws(p) == 0;
}

ait_jv_t ait_json_get(const char *obj, const char *key, char *out, size_t cap, long long *num, bool *b)
{
	if (out && cap) {
		out[0] = 0;
	}
	if (!obj || !*ws(obj)) {
		return AIT_JV_NONE;
	}
	if (!ait_json_is_object(obj)) {
		return AIT_JV_OTHER;
	}
	const char *p = ws(obj) + 1;
	p = ws(p);
	if (*p == '}') {
		return AIT_JV_NONE;
	}
	for (;;) {
		char k[48];
		bool cut = false;
		p = scan_str(ws(p), k, sizeof(k), &cut);
		if (!p) {
			return AIT_JV_OTHER;
		}
		p = ws(p);
		p++;    /* ':' (checked by ait_json_is_object) */
		p = ws(p);
		if (!cut && !strcmp(k, key)) {
			if (*p == '"') {
				bool c2 = false;
				scan_str(p, out, cap, &c2);
				return c2 ? AIT_JV_LONG : AIT_JV_STRING;
			}
			if (!strncmp(p, "true", 4) || !strncmp(p, "false", 5)) {
				if (b) {
					*b = p[0] == 't';
				}
				return AIT_JV_BOOL;
			}
			if (!strncmp(p, "null", 4)) {
				return AIT_JV_NULL;
			}
			if (*p == '-' || (*p >= '0' && *p <= '9')) {
				const char *q = p;
				bool neg = *q == '-';
				long long v = 0;
				if (neg) {
					q++;
				}
				if (!(*q >= '0' && *q <= '9')) {
					return AIT_JV_OTHER;
				}
				while (*q >= '0' && *q <= '9') {
					v = v * 10 + (*q - '0');
					q++;
				}
				if (*q == '.' || *q == 'e' || *q == 'E') {
					return AIT_JV_OTHER;    /* not an integer */
				}
				if (num) {
					*num = neg ? -v : v;
				}
				return AIT_JV_NUMBER;
			}
			return AIT_JV_OTHER;
		}
		p = skip_value(p, 1);
		p = ws(p);
		if (*p == ',') {
			p++;
			continue;
		}
		return AIT_JV_NONE;
	}
}
