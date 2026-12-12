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

#include <string.h>

#include "ait_ndef.h"
#include "ait_text.h"

static const char *const uri_prefix[] = {
	"", "http://www.", "https://www.", "http://", "https://", "tel:", "mailto:",
	"ftp://anonymous:anonymous@", "ftp://ftp.", "ftps://", "sftp://", "smb://", "nfs://", "ftp://",
	"dav://", "news:", "telnet://", "imap:", "rtsp://", "urn:", "pop:", "sip:", "sips:", "tftp:",
	"btspp://", "btl2cap://", "btgoep://", "tcpobex://", "irdaobex://", "file://", "urn:epc:id:",
	"urn:epc:tag:", "urn:epc:pat:", "urn:epc:raw:", "urn:epc:", "urn:nfc:",
};

const char *ait_ndef_uri_prefix(uint8_t code)
{
	return code < sizeof(uri_prefix) / sizeof(uri_prefix[0]) ? uri_prefix[code] : "";
}

const char *ait_ndef_kind_name(uint8_t kind)
{
	switch (kind) {
	case AIT_NDEF_TEXT:
		return "text";
	case AIT_NDEF_URI:
		return "uri";
	case AIT_NDEF_MIME:
		return "mime";
	case AIT_NDEF_EXTERNAL:
		return "external";
	default:
		return "other";
	}
}

int ait_ndef_find(const uint8_t *area, size_t len, const uint8_t **msg, size_t *msg_len, size_t *need)
{
	size_t i = 0;
	while (i < len) {
		uint8_t t = area[i];
		if (t == 0x00) {            /* NULL TLV */
			i++;
			continue;
		}
		if (t == 0xFE) {            /* terminator */
			return AIT_NDEF_NONE;
		}
		if (i + 1 >= len) {
			if (need) {
				*need = i + 2;
			}
			return AIT_NDEF_SHORT;
		}
		size_t l = area[i + 1], hdr = 2;
		if (l == 0xFF) {
			if (i + 3 >= len) {
				if (need) {
					*need = i + 4;
				}
				return AIT_NDEF_SHORT;
			}
			l = (size_t)area[i + 2] << 8 | area[i + 3];
			hdr = 4;
		}
		if (t == 0x03) {
			if (l == 0) {
				return AIT_NDEF_NONE;
			}
			if (i + hdr + l > len) {
				if (need) {
					*need = i + hdr + l;
				}
				return AIT_NDEF_SHORT;
			}
			*msg = area + i + hdr;
			*msg_len = l;
			return 0;
		}
		/* lock control, memory control, proprietary: skip */
		i += hdr + l;
	}
	if (need) {
		*need = len + 16;
	}
	return AIT_NDEF_SHORT;
}

/* Valid UTF-8 without control characters other than tab and newlines. */
static bool texty(const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n;) {
		uint8_t c = p[i];
		if (c < 0x80) {
			if ((c < 0x20 && c != '\t' && c != '\n' && c != '\r') || c == 0x7F) {
				return false;
			}
			i++;
			continue;
		}
		size_t k = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 0;
		if (!k || c == 0xC0 || c == 0xC1 || c > 0xF4 || i + k >= n) {
			return false;
		}
		for (size_t j = 1; j <= k; j++) {
			if ((p[i + j] & 0xC0) != 0x80) {
				return false;
			}
		}
		i += k + 1;
	}
	return true;
}

/* Appends UTF-8 bytes to dst (cap includes the NUL), cutting at a character
 * boundary. Returns false when it had to cut. */
static bool put_utf8(char *dst, size_t cap, size_t *at, const uint8_t *p, size_t n)
{
	size_t room = cap - 1 - *at;
	size_t take = n < room ? n : room;
	if (take < n) {
		while (take > 0 && (p[take] & 0xC0) == 0x80) {
			take--;
		}
	}
	memcpy(dst + *at, p, take);
	*at += take;
	dst[*at] = 0;
	return take == n;
}

static bool put_str(char *dst, size_t cap, size_t *at, const char *s)
{
	return put_utf8(dst, cap, at, (const uint8_t *)s, strlen(s));
}

/* UTF-16 (big endian unless a BOM says little) to UTF-8, BMP and surrogate pairs. */
static bool put_utf16(char *dst, size_t cap, size_t *at, const uint8_t *p, size_t n)
{
	bool le = false;
	size_t i = 0;
	if (n >= 2 && ((p[0] == 0xFF && p[1] == 0xFE) || (p[0] == 0xFE && p[1] == 0xFF))) {
		le = p[0] == 0xFF;
		i = 2;
	}
	for (; i + 1 < n; i += 2) {
		uint32_t u = le ? (uint32_t)p[i] | (uint32_t)p[i + 1] << 8 : (uint32_t)p[i] << 8 | p[i + 1];
		if (u >= 0xD800 && u < 0xDC00 && i + 3 < n) {
			uint32_t lo = le ? (uint32_t)p[i + 2] | (uint32_t)p[i + 3] << 8 : (uint32_t)p[i + 2] << 8 | p[i + 3];
			if (lo >= 0xDC00 && lo < 0xE000) {
				u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
				i += 2;
			}
		}
		uint8_t b[4];
		size_t k;
		if (u < 0x80) {
			b[0] = (uint8_t)u;
			k = 1;
		} else if (u < 0x800) {
			b[0] = (uint8_t)(0xC0 | u >> 6);
			b[1] = (uint8_t)(0x80 | (u & 0x3F));
			k = 2;
		} else if (u < 0x10000) {
			b[0] = (uint8_t)(0xE0 | u >> 12);
			b[1] = (uint8_t)(0x80 | ((u >> 6) & 0x3F));
			b[2] = (uint8_t)(0x80 | (u & 0x3F));
			k = 3;
		} else {
			b[0] = (uint8_t)(0xF0 | u >> 18);
			b[1] = (uint8_t)(0x80 | ((u >> 12) & 0x3F));
			b[2] = (uint8_t)(0x80 | ((u >> 6) & 0x3F));
			b[3] = (uint8_t)(0x80 | (u & 0x3F));
			k = 4;
		}
		if (*at + k > cap - 1) {
			return false;
		}
		memcpy(dst + *at, b, k);
		*at += k;
		dst[*at] = 0;
	}
	return true;
}

static void put_payload(ait_ndef_record_t *r, const uint8_t *p, size_t n)
{
	size_t at = 0;
	if (texty(p, n)) {
		r->truncated = !put_utf8(r->value, sizeof(r->value), &at, p, n);
		return;
	}
	static const char hx[] = "0123456789abcdef";
	size_t max = (sizeof(r->value) - 1) / 2;
	size_t k = n < max ? n : max;
	for (size_t i = 0; i < k; i++) {
		r->value[2 * i] = hx[p[i] >> 4];
		r->value[2 * i + 1] = hx[p[i] & 15];
	}
	r->value[2 * k] = 0;
	r->hex = true;
	r->truncated = k < n;
}

static void decode_value(ait_ndef_record_t *r, const uint8_t *type, size_t tl, const uint8_t *p, size_t n);

/* A record's text comes from whatever card a stranger taps: cleaned before it reaches a log, the eyes'
 * caption or nfc.last (ait_text_clean); the language code is printable ASCII. */
static void decode(ait_ndef_record_t *r, const uint8_t *type, size_t tl, const uint8_t *p, size_t n)
{
	decode_value(r, type, tl, p, n);
	if (!r->hex) {
		ait_text_clean(r->value);
	}
	for (char *c = r->lang; *c; c++) {
		if (*c <= 0x20 || (uint8_t)*c >= 0x7F) {
			*c = '?';
		}
	}
}

static void decode_value(ait_ndef_record_t *r, const uint8_t *type, size_t tl, const uint8_t *p, size_t n)
{
	size_t at = 0;
	size_t tcopy = tl < sizeof(r->type) - 1 ? tl : sizeof(r->type) - 1;
	memcpy(r->type, type, tcopy);
	r->type[tcopy] = 0;
	for (size_t i = 0; i < tcopy; i++) {
		if (r->type[i] < 0x20 || (uint8_t)r->type[i] >= 0x7F) {
			r->type[i] = '?';
		}
	}
	if (r->tnf == 1 && tl == 1 && type[0] == 'T' && n >= 1) {
		uint8_t st = p[0];
		size_t ll = st & 0x3F;
		if (1 + ll > n) {
			r->kind = AIT_NDEF_OTHER;
			put_payload(r, p, n);
			return;
		}
		size_t lc = ll < sizeof(r->lang) - 1 ? ll : sizeof(r->lang) - 1;
		memcpy(r->lang, p + 1, lc);
		r->lang[lc] = 0;
		r->kind = AIT_NDEF_TEXT;
		if (st & 0x80) {
			r->truncated = !put_utf16(r->value, sizeof(r->value), &at, p + 1 + ll, n - 1 - ll);
		} else {
			r->truncated = !put_utf8(r->value, sizeof(r->value), &at, p + 1 + ll, n - 1 - ll);
		}
		return;
	}
	if (r->tnf == 1 && tl == 1 && type[0] == 'U' && n >= 1) {
		r->kind = AIT_NDEF_URI;
		bool ok = put_str(r->value, sizeof(r->value), &at, ait_ndef_uri_prefix(p[0]));
		ok = ok && put_utf8(r->value, sizeof(r->value), &at, p + 1, n - 1);
		r->truncated = !ok;
		return;
	}
	r->kind = r->tnf == 2 ? AIT_NDEF_MIME : r->tnf == 4 ? AIT_NDEF_EXTERNAL : AIT_NDEF_OTHER;
	put_payload(r, p, n);
}

int ait_ndef_parse(const uint8_t *msg, size_t len, ait_ndef_record_t *out, int max)
{
	size_t i = 0;
	int count = 0;
	bool in_chunk = false;
	while (i < len) {
		uint8_t h = msg[i++];
		uint8_t tnf = h & 0x07;
		bool sr = h & 0x10, il = h & 0x08, cf = h & 0x20, me = h & 0x40;
		if (i >= len) {
			return AIT_NDEF_BAD;
		}
		size_t tl = msg[i++];
		uint32_t pl;
		if (sr) {
			if (i >= len) {
				return AIT_NDEF_BAD;
			}
			pl = msg[i++];
		} else {
			if (i + 4 > len) {
				return AIT_NDEF_BAD;
			}
			pl = (uint32_t)msg[i] << 24 | (uint32_t)msg[i + 1] << 16 | (uint32_t)msg[i + 2] << 8 | msg[i + 3];
			i += 4;
		}
		size_t idl = 0;
		if (il) {
			if (i >= len) {
				return AIT_NDEF_BAD;
			}
			idl = msg[i++];
		}
		if (pl > len || i + tl + idl + pl > len) {
			return AIT_NDEF_BAD;
		}
		const uint8_t *type = msg + i;
		const uint8_t *payload = msg + i + tl + idl;
		i += tl + idl + pl;
		/* A chunked record (CF on its first chunk, TNF 6 on the rest) counts once, undecoded. */
		if (in_chunk || tnf == 6) {
			in_chunk = cf;
		} else {
			if (count < max) {
				ait_ndef_record_t *r = &out[count];
				memset(r, 0, sizeof(*r));
				r->tnf = tnf;
				r->payload_len = pl;
				if (cf) {
					r->kind = AIT_NDEF_OTHER;
					decode(r, type, tl, payload, 0);
					r->kind = AIT_NDEF_OTHER;
					r->truncated = true;
				} else if (tnf == 0) {
					r->kind = AIT_NDEF_OTHER;   /* empty record */
				} else {
					decode(r, type, tl, payload, pl);
				}
			}
			count++;
			in_chunk = cf;
		}
		if (me) {
			break;
		}
	}
	return count;
}
