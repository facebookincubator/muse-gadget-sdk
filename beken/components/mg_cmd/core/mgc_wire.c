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

/* The device session's message wire (mgc_wire.h). */
#include <string.h>

#include "mgc_wire.h"

static size_t vlen(uint64_t v)
{
	size_t n = 1;
	while (v >= 0x80) {
		v >>= 7;
		n++;
	}
	return n;
}

static uint8_t *vput(uint8_t *p, uint64_t v)
{
	while (v >= 0x80) {
		*p++ = (uint8_t)(v | 0x80);
		v >>= 7;
	}
	*p++ = (uint8_t)v;
	return p;
}

/* A length-delimited field's size: key, length, bytes. */
static size_t dlen(unsigned num, size_t n)
{
	return vlen((uint64_t)num << 3 | 2) + vlen(n) + n;
}

static uint8_t *dhead(uint8_t *p, unsigned num, size_t n)
{
	p = vput(p, (uint64_t)num << 3 | 2);
	return vput(p, n);
}

/* A varint field (omitted when zero). */
static size_t ilen(unsigned num, uint64_t v)
{
	return v ? vlen((uint64_t)num << 3) + vlen(v) : 0;
}

static uint8_t *iput(uint8_t *p, unsigned num, uint64_t v)
{
	if (!v) {
		return p;
	}
	p = vput(p, (uint64_t)num << 3);
	return vput(p, v);
}

size_t mgc_wire_request(uint8_t *out, size_t cap, int service, int64_t stream, const char *verb, const char *path,
			const char *const *hdrs, int nh, const uint8_t *body, size_t n, bool end_body)
{
	size_t lv = strlen(verb), lp = strlen(path);
	size_t req = (lv ? dlen(1, lv) : 0) + (lp ? dlen(2, lp) : 0);
	for (int i = 0; i < nh; i++) {
		size_t k = strlen(hdrs[2 * i]), v = strlen(hdrs[2 * i + 1]);
		req += dlen(3, (k ? dlen(1, k) : 0) + (v ? dlen(2, v) : 0));   /* kept even when empty */
	}
	req += (n ? dlen(4, n) : 0) + ilen(5, end_body ? 1 : 0);
	size_t frame = ilen(1, (uint64_t)stream) + dlen(2, req);
	size_t env = ilen(1, (uint64_t)service) + dlen(2, frame);
	if (env > cap) {
		return 0;
	}
	uint8_t *p = iput(out, 1, (uint64_t)service);   /* the daemon (0): no field, as ServiceCodec writes it */
	p = dhead(p, 2, frame);
	p = iput(p, 1, (uint64_t)stream);
	p = dhead(p, 2, req);
	if (lv) {
		p = dhead(p, 1, lv);
		memcpy(p, verb, lv);
		p += lv;
	}
	if (lp) {
		p = dhead(p, 2, lp);
		memcpy(p, path, lp);
		p += lp;
	}
	for (int i = 0; i < nh; i++) {
		const char *k = hdrs[2 * i], *v = hdrs[2 * i + 1];
		size_t kn = strlen(k), vn = strlen(v);
		p = dhead(p, 3, (kn ? dlen(1, kn) : 0) + (vn ? dlen(2, vn) : 0));
		if (kn) {
			p = dhead(p, 1, kn);
			memcpy(p, k, kn);
			p += kn;
		}
		if (vn) {
			p = dhead(p, 2, vn);
			memcpy(p, v, vn);
			p += vn;
		}
	}
	if (n) {
		p = dhead(p, 4, n);
		memmove(p, body, n);
		p += n;
	}
	p = iput(p, 5, end_body ? 1 : 0);
	return (size_t)(p - out);
}

size_t mgc_wire_chunk(uint8_t *out, size_t cap, int service, int64_t stream, const uint8_t *data, size_t n,
		      bool end_body)
{
	size_t inner = (n ? dlen(1, n) : 0) + ilen(2, end_body ? 1 : 0);
	size_t frame = ilen(1, (uint64_t)stream) + dlen(4, inner);
	size_t env = ilen(1, (uint64_t)service) + dlen(2, frame);
	if (env > cap) {
		return 0;
	}
	uint8_t *p = iput(out, 1, (uint64_t)service);
	p = dhead(p, 2, frame);
	p = iput(p, 1, (uint64_t)stream);
	p = dhead(p, 4, inner);
	if (n) {
		p = dhead(p, 1, n);
		memmove(p, data, n);   /* data may already sit at its place in out */
		p += n;
	}
	p = iput(p, 2, end_body ? 1 : 0);
	return (size_t)(p - out);
}

size_t mgc_wire_reset(uint8_t *out, size_t cap, int service, int64_t stream, int code, const char *reason)
{
	size_t rn = reason ? strlen(reason) : 0;
	size_t inner = ilen(1, (uint64_t)code) + (rn ? dlen(2, rn) : 0);
	size_t frame = ilen(1, (uint64_t)stream) + dlen(5, inner);
	size_t env = ilen(1, (uint64_t)service) + dlen(2, frame);
	if (env > cap) {
		return 0;
	}
	uint8_t *p = iput(out, 1, (uint64_t)service);
	p = dhead(p, 2, frame);
	p = iput(p, 1, (uint64_t)stream);
	p = dhead(p, 5, inner);
	p = iput(p, 1, (uint64_t)code);
	if (rn) {
		p = dhead(p, 2, rn);
		memcpy(p, reason, rn);
		p += rn;
	}
	return (size_t)(p - out);
}

/* ---- decoding ---- */

typedef struct {
	const uint8_t *p, *end;
} rd_t;

static int rvar(rd_t *r, uint64_t *v)
{
	*v = 0;
	for (int i = 0; i < 10; i++) {
		if (r->p >= r->end || (i == 9 && (*r->p & 0xFE))) {
			return -1;
		}
		uint8_t b = *r->p++;
		*v |= (uint64_t)(b & 0x7F) << (7 * i);
		if (!(b & 0x80)) {
			return 0;
		}
	}
	return -1;
}

/* The next field: its number and wire type; a varint's value in *v, a delimited one's bytes in *d / *dn.
 * 1 a field, 0 the end, < 0 malformed. */
static int rfield(rd_t *r, unsigned *num, unsigned *wire, uint64_t *v, const uint8_t **d, size_t *dn)
{
	if (r->p >= r->end) {
		return 0;
	}
	uint64_t key;
	if (rvar(r, &key) || (key >> 3) == 0 || (key >> 3) >= (1u << 29)) {
		return -1;
	}
	*num = (unsigned)(key >> 3);
	*wire = (unsigned)(key & 7);
	if (*num >= 19000 && *num <= 19999) {
		return -1;
	}
	*v = 0;
	*d = NULL;
	*dn = 0;
	switch (*wire) {
	case 0:
		return rvar(r, v) ? -1 : 1;
	case 1:
	case 5: {
		size_t k = *wire == 1 ? 8 : 4;
		if ((size_t)(r->end - r->p) < k) {
			return -1;
		}
		r->p += k;
		return 1;
	}
	case 2: {
		uint64_t n;
		if (rvar(r, &n) || n > (uint64_t)(r->end - r->p)) {
			return -1;
		}
		*d = r->p;
		*dn = (size_t)n;
		r->p += n;
		return 1;
	}
	default:
		return -1;
	}
}

int mgc_wire_parse(const uint8_t *msg, size_t n, mgc_frame_t *f)
{
	memset(f, 0, sizeof(*f));
	rd_t r = {msg, msg + n};
	const uint8_t *frame = NULL;
	size_t frame_n = 0;
	unsigned num, wire;
	uint64_t v;
	const uint8_t *d;
	size_t dn;
	int rc;
	while ((rc = rfield(&r, &num, &wire, &v, &d, &dn)) > 0) {
		if (num == 1) {
			if (wire != 2) {
				return -1;
			}
			frame = d;
			frame_n = dn;
		}
	}
	if (rc < 0 || !frame || !frame_n) {
		return -1;
	}
	r = (rd_t){frame, frame + frame_n};
	while ((rc = rfield(&r, &num, &wire, &v, &d, &dn)) > 0) {
		if (num == 1 && wire == 0) {
			f->stream = (int64_t)v;
		} else if ((num == 3 || num == 4) && wire == 2) {
			f->kind = num == 3 ? MGC_FRAME_RESPONSE : MGC_FRAME_CHUNK;
			rd_t s = {d, d + dn};
			unsigned sn, sw;
			uint64_t sv;
			const uint8_t *sd;
			size_t sdn;
			int src;
			while ((src = rfield(&s, &sn, &sw, &sv, &sd, &sdn)) > 0) {
				if (num == 3) {
					/* Response: status 1, headers 2 (key 1, value 2), body 3, end_body 4 */
					if (sn == 1 && sw == 0) {
						f->status = (uint32_t)sv;
					} else if (sn == 2 && sw == 2) {
						rd_t h = {sd, sd + sdn};
						unsigned hn, hw;
						uint64_t hv;
						const uint8_t *hd;
						size_t hdn;
						int hrc;
						mgc_hdr_t one = {"", "", 0, 0};
						while ((hrc = rfield(&h, &hn, &hw, &hv, &hd, &hdn)) > 0) {
							if (hn == 1 && hw == 2) {
								one.key = (const char *)hd;
								one.key_len = hdn;
							} else if (hn == 2 && hw == 2) {
								one.value = (const char *)hd;
								one.value_len = hdn;
							}
						}
						if (hrc < 0) {
							return -1;
						}
						if (f->nh < MGC_WIRE_HDRS_MAX) {
							f->hdrs[f->nh++] = one;
						}
					} else if (sn == 3 && sw == 2) {
						f->data = sd;
						f->len = sdn;
					} else if (sn == 4 && sw == 0) {
						f->end = sv != 0;
					}
				} else {
					/* BodyChunk: data 1, end_body 2 */
					if (sn == 1 && sw == 2) {
						f->data = sd;
						f->len = sdn;
					} else if (sn == 2 && sw == 0) {
						f->end = sv != 0;
					}
				}
			}
			if (src < 0) {
				return -1;
			}
		} else if (num == 5 && wire == 2) {
			f->kind = MGC_FRAME_RESET;
		} else if (num == 2 && wire == 2) {
			f->kind = MGC_FRAME_OTHER;   /* a Request from the VM: not something it sends */
		}
	}
	return rc < 0 ? -1 : 0;
}
