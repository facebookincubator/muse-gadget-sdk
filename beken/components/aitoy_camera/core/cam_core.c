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

/* The camera's portable pieces (cam_core.h). */
#include <stdio.h>
#include <string.h>

#include "cam_core.h"

const cam_size_t cam_sizes[] = {
	{480, 320}, {480, 480}, {640, 480}, {800, 480}, {864, 480}, {1280, 720}, {1600, 1200},
};
const int cam_nsizes = (int)(sizeof(cam_sizes) / sizeof(cam_sizes[0]));

cam_size_t cam_size_pick(int w, int h)
{
	if (w <= 0 && h <= 0) {
		return (cam_size_t){CAM_DEFAULT_W, CAM_DEFAULT_H};
	}
	for (int i = 0; i < cam_nsizes; i++) {
		if (cam_sizes[i].w == w && cam_sizes[i].h == h) {
			return cam_sizes[i];
		}
	}
	for (int i = 0; i < cam_nsizes; i++) {
		if ((w <= 0 || cam_sizes[i].w >= w) && (h <= 0 || cam_sizes[i].h >= h)) {
			return cam_sizes[i];
		}
	}
	return cam_sizes[cam_nsizes - 1];
}

void cam_target(uint16_t w, uint16_t h, int quality, uint32_t max, uint32_t *up, uint32_t *low)
{
	if (quality < 1) {
		quality = 1;
	} else if (quality > 100) {
		quality = 100;
	}
	uint64_t px = (uint64_t)w * h;
	uint64_t u = px * (uint64_t)(20 + 180 * quality / 100) / 1000;   /* 0.02-0.2 bytes a pixel */
	if (u > max) {
		u = max;
	}
	if (u < 4096) {
		u = 4096;
	}
	*up = (uint32_t)u;
	*low = (uint32_t)(u / 2);
}

uint32_t cam_frame_bytes(uint16_t w, uint16_t h)
{
	uint32_t up, low;
	cam_target(w, h, 100, 240 * 1024, &up, &low);
	uint32_t b = up + up / 4 + 16 * 1024;   /* the encoder overshoots its window on busy scenes */
	return (b + 4095) & ~4095u;
}

size_t cam_b64_len(size_t n)
{
	return (n + 2) / 3 * 4;
}

size_t cam_b64(const uint8_t *in, size_t n, char *out)
{
	static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t o = 0, i = 0;
	for (; i + 3 <= n; i += 3) {
		uint32_t v = (uint32_t)in[i] << 16 | (uint32_t)in[i + 1] << 8 | in[i + 2];
		out[o++] = T[v >> 18];
		out[o++] = T[(v >> 12) & 63];
		out[o++] = T[(v >> 6) & 63];
		out[o++] = T[v & 63];
	}
	if (n - i == 1) {
		uint32_t v = (uint32_t)in[i] << 16;
		out[o++] = T[v >> 18];
		out[o++] = T[(v >> 12) & 63];
		out[o++] = '=';
		out[o++] = '=';
	} else if (n - i == 2) {
		uint32_t v = (uint32_t)in[i] << 16 | (uint32_t)in[i + 1] << 8;
		out[o++] = T[v >> 18];
		out[o++] = T[(v >> 12) & 63];
		out[o++] = T[(v >> 6) & 63];
		out[o++] = '=';
	}
	out[o] = 0;
	return o;
}

size_t cam_payload(char *out, size_t cap, const uint8_t *jpeg, size_t n, uint16_t w, uint16_t h)
{
	char head[120];
	int k = snprintf(head, sizeof(head), "{\"format\":\"jpeg-base64\",\"width\":%u,\"height\":%u,\"bytes\":%u,\"data_base64\":\"",
			 w, h, (unsigned)n);
	size_t need = (size_t)k + cam_b64_len(n) + 2;
	if (!out) {
		return need + 1;
	}
	if (cap < need + 1) {
		return 0;
	}
	memcpy(out, head, (size_t)k);
	size_t b = cam_b64(jpeg, n, out + k);
	memcpy(out + k + b, "\"}", 3);
	return (size_t)k + b + 2;
}

bool cam_jpeg_size(const uint8_t *j, size_t n, uint16_t *w, uint16_t *h)
{
	if (n < 4 || j[0] != 0xFF || j[1] != 0xD8) {
		return false;
	}
	size_t i = 2;
	while (i + 9 < n) {
		if (j[i] != 0xFF) {
			return false;
		}
		uint8_t m = j[i + 1];
		size_t len = (size_t)j[i + 2] << 8 | j[i + 3];
		if (m == 0xC0 || m == 0xC1 || m == 0xC2) {
			*h = (uint16_t)(j[i + 5] << 8 | j[i + 6]);
			*w = (uint16_t)(j[i + 7] << 8 | j[i + 8]);
			return true;
		}
		if (m == 0xDA || len < 2) {
			return false;
		}
		i += 2 + len;
	}
	return false;
}

/* ---- the upload ---- */

static void utc(int64_t unix_s, int *y, int *mo, int *d, int *hh, int *mm, int *ss)
{
	int64_t days = unix_s / 86400, rem = unix_s % 86400;
	*hh = (int)(rem / 3600);
	*mm = (int)(rem % 3600 / 60);
	*ss = (int)(rem % 60);
	/* the Gregorian date of a day count: days from 0000-03-01 in 400-year eras, so leap days fall at the
	 * end of each year */
	days += 719468;
	int64_t era = days / 146097;
	unsigned doe = (unsigned)(days - era * 146097);
	unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int64_t yy = (int64_t)yoe + era * 400;
	unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	unsigned mp = (5 * doy + 2) / 153;
	*d = (int)(doy - (153 * mp + 2) / 5 + 1);
	*mo = (int)(mp < 10 ? mp + 3 : mp - 9);
	*y = (int)(yy + (*mo <= 2));
}

size_t cam_upload_path(char *out, size_t cap, const char *name, int64_t unix_ms, uint32_t boot_ms)
{
	char safe[32];
	size_t k = 0;
	for (const char *p = name; *p && k < sizeof(safe) - 1; p++) {
		char c = *p;
		safe[k++] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ? c : '-';
	}
	safe[k] = 0;
	int n;
	if (unix_ms > 0) {
		int y, mo, d, hh, mm, ss;
		utc(unix_ms / 1000, &y, &mo, &d, &hh, &mm, &ss);
		n = snprintf(out, cap, CAM_UPLOAD_DIR "%s-%04d%02d%02d-%02d%02d%02dZ.jpg", safe, y, mo, d, hh, mm, ss);
	} else {
		n = snprintf(out, cap, CAM_UPLOAD_DIR "%s-boot%u.jpg", safe, (unsigned)boot_ms);
	}
	return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

size_t cam_upload_body(char *ctype, size_t ctype_cap, uint8_t *out, size_t cap, const char *path, const uint8_t *jpeg,
		       size_t n)
{
	const char *file = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
	char head[512];
	int k = snprintf(head, sizeof(head),
			 "--" CAM_BOUNDARY "\r\nContent-Disposition: form-data; name=\"path\"\r\n\r\n%s\r\n"
			 "--" CAM_BOUNDARY "\r\nContent-Disposition: form-data; name=\"overwrite\"\r\n\r\ntrue\r\n"
			 "--" CAM_BOUNDARY "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"%s\"\r\n"
			 "Content-Type: image/jpeg\r\n\r\n",
			 path, file);
	static const char tail[] = "\r\n--" CAM_BOUNDARY "--\r\n";
	if (k <= 0 || (size_t)k >= sizeof(head)) {
		return 0;
	}
	if (ctype && (size_t)snprintf(ctype, ctype_cap, "multipart/form-data; boundary=" CAM_BOUNDARY) >= ctype_cap) {
		return 0;
	}
	size_t total = (size_t)k + n + sizeof(tail) - 1;
	if (!out) {
		return total;
	}
	if (cap < total) {
		return 0;
	}
	memcpy(out, head, (size_t)k);
	memcpy(out + k, jpeg, n);
	memcpy(out + k + n, tail, sizeof(tail) - 1);
	return total;
}

size_t cam_path_payload(char *out, size_t cap, const char *path, uint16_t w, uint16_t h, size_t n, int luma)
{
	static const char head[] = "{\"format\":\"jpeg\",\"path\":\"";
	if (cap < sizeof(head)) {
		return 0;
	}
	memcpy(out, head, sizeof(head) - 1);
	size_t k = sizeof(head) - 1;
	/* the VM's answer names the path: every character JSON doesn't take as it is gets escaped */
	for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
		char e[8];
		int m;
		if (*p == '"' || *p == '\\') {
			m = snprintf(e, sizeof(e), "\\%c", *p);
		} else if (*p < 0x20) {
			m = snprintf(e, sizeof(e), "\\u%04x", *p);
		} else {
			e[0] = (char)*p;
			m = 1;
		}
		if (k + (size_t)m >= cap) {
			return 0;
		}
		memcpy(out + k, e, (size_t)m);
		k += (size_t)m;
	}
	int m = snprintf(out + k, cap - k, "\",\"width\":%u,\"height\":%u,\"bytes\":%u", w, h, (unsigned)n);
	if (m <= 0 || k + (size_t)m >= cap) {
		return 0;
	}
	k += (size_t)m;
	m = luma >= 0 ? snprintf(out + k, cap - k, ",\"luma\":%d}", luma) : snprintf(out + k, cap - k, "}");
	return m > 0 && k + (size_t)m < cap ? k + (size_t)m : 0;
}

bool cam_inline_step(int i, uint16_t *w, uint16_t *h, uint8_t *quality)
{
	static const uint8_t q[] = {35, 20, 10};
	if (i < 0 || i >= (int)sizeof(q)) {
		return false;
	}
	*w = 480;
	*h = 320;
	*quality = q[i];
	return true;
}

/* ---- the luma of a JPEG (DC coefficients only) ---- */

typedef struct {
	uint8_t bits[17];        /* codes of each length 1..16 */
	uint8_t val[256];
	int32_t mincode[17], maxcode[18], valptr[17];
	bool ok;
} huff_t;

typedef struct {
	const uint8_t *p, *end;
	uint32_t acc;
	int n;                   /* bits in acc */
	bool marker;             /* a marker reached: zeros from here */
} bits_t;

static void huff_build(huff_t *h)
{
	int32_t code = 0, k = 0;
	for (int l = 1; l <= 16; l++) {
		h->valptr[l] = k;
		h->mincode[l] = code;
		code += h->bits[l];
		k += h->bits[l];
		h->maxcode[l] = h->bits[l] ? code - 1 : -1;
		code <<= 1;
	}
	h->maxcode[17] = 0x7FFFFFFF;
	h->ok = true;
}

static int bit(bits_t *b)
{
	if (!b->n) {
		uint8_t c = 0;
		if (!b->marker && b->p < b->end) {
			c = *b->p;
			if (c == 0xFF) {
				uint8_t d = b->p + 1 < b->end ? b->p[1] : 0;
				if (d == 0x00) {
					b->p += 2;
				} else {
					b->marker = true;   /* RSTn or the end: this reader stops before it */
					c = 0;
				}
			} else {
				b->p++;
			}
		}
		b->acc = c;
		b->n = 8;
	}
	b->n--;
	return (int)(b->acc >> b->n) & 1;
}

static int getbits(bits_t *b, int s)
{
	int v = 0;
	while (s--) {
		v = v << 1 | bit(b);
	}
	return v;
}

static int decode(bits_t *b, const huff_t *h)
{
	int32_t code = bit(b);
	for (int l = 1; l <= 16; l++) {
		if (code <= h->maxcode[l]) {
			int k = h->valptr[l] + code - h->mincode[l];
			return k >= 0 && k < 256 ? h->val[k] : -1;
		}
		code = code << 1 | bit(b);
	}
	return -1;
}

static int extend(int v, int s)
{
	return s && v < 1 << (s - 1) ? v - (1 << s) + 1 : v;
}

/* Past an RSTn marker at the bits' position: byte-aligned, the marker skipped. False if none is there. */
static bool restart(bits_t *b)
{
	b->n = 0;
	b->marker = false;
	while (b->p + 1 < b->end && !(b->p[0] == 0xFF && b->p[1] >= 0xD0 && b->p[1] <= 0xD7)) {
		if (b->p[0] == 0xFF && b->p[1] != 0x00 && b->p[1] != 0xFF) {
			return false;   /* another marker: no restart here */
		}
		b->p++;
	}
	if (b->p + 1 >= b->end) {
		return false;
	}
	b->p += 2;
	return true;
}

int cam_jpeg_luma(const uint8_t *j, size_t n)
{
	if (n < 4 || j[0] != 0xFF || j[1] != 0xD8) {
		return -1;
	}
	static huff_t hd[4], ha[4];   /* one caller at a time (the capture task, a host test) */
	uint16_t q0[4] = {0};
	int ncomp = 0, w = 0, h = 0, restart_n = 0;
	uint8_t cid[4], hs[4], vs[4], tq[4];
	memset(hd, 0, sizeof(hd));
	memset(ha, 0, sizeof(ha));
	size_t i = 2;
	while (i + 4 <= n) {
		if (j[i] != 0xFF) {
			return -1;
		}
		uint8_t m = j[i + 1];
		if (m == 0xFF) {
			i++;
			continue;
		}
		size_t len = (size_t)j[i + 2] << 8 | j[i + 3];
		const uint8_t *s = j + i + 4;
		if (len < 2 || i + 2 + len > n) {
			return -1;
		}
		size_t sl = len - 2;
		if (m == 0xDB) {                       /* DQT */
			for (size_t k = 0; k < sl;) {
				int pq = s[k] >> 4, id = s[k] & 3;
				size_t tl = pq ? 128 : 64;
				if (k + 1 + tl > sl) {
					return -1;
				}
				q0[id] = pq ? (uint16_t)(s[k + 1] << 8 | s[k + 2]) : s[k + 1];
				k += 1 + tl;
			}
		} else if (m == 0xC4) {                /* DHT */
			for (size_t k = 0; k < sl;) {
				if (k + 17 > sl) {
					return -1;
				}
				int tc = s[k] >> 4, id = s[k] & 3;
				huff_t *t = tc ? &ha[id] : &hd[id];
				int total = 0;
				t->bits[0] = 0;
				for (int l = 1; l <= 16; l++) {
					t->bits[l] = s[k + l];
					total += s[k + l];
				}
				if (total > 256 || k + 17 + (size_t)total > sl) {
					return -1;
				}
				memcpy(t->val, s + k + 17, (size_t)total);
				huff_build(t);
				k += 17 + (size_t)total;
			}
		} else if (m == 0xC0 || m == 0xC1) {   /* SOF0/1: baseline, extended Huffman */
			if (sl < 6 || s[0] != 8) {
				return -1;
			}
			h = s[1] << 8 | s[2];
			w = s[3] << 8 | s[4];
			ncomp = s[5];
			if (ncomp < 1 || ncomp > 4 || sl < 6 + 3 * (size_t)ncomp || !w || !h) {
				return -1;
			}
			for (int c = 0; c < ncomp; c++) {
				cid[c] = s[6 + 3 * c];
				hs[c] = s[7 + 3 * c] >> 4;
				vs[c] = s[7 + 3 * c] & 15;
				tq[c] = s[8 + 3 * c] & 3;
				if (!hs[c] || !vs[c] || hs[c] > 4 || vs[c] > 4) {
					return -1;
				}
			}
		} else if (m >= 0xC2 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
			return -1;                         /* progressive, lossless, arithmetic */
		} else if (m == 0xDD) {                /* DRI */
			if (sl < 2) {
				return -1;
			}
			restart_n = s[0] << 8 | s[1];
		} else if (m == 0xDA) {                /* SOS: the entropy data follows */
			if (!ncomp || sl < 1) {
				return -1;
			}
			int ns = s[0];
			if (ns < 1 || ns > ncomp || sl < 1 + 2 * (size_t)ns + 3) {
				return -1;
			}
			int sc[4], td[4], ta[4];
			for (int k = 0; k < ns; k++) {
				int c = -1;
				for (int x = 0; x < ncomp; x++) {
					if (cid[x] == s[1 + 2 * k]) {
						c = x;
					}
				}
				if (c < 0) {
					return -1;
				}
				sc[k] = c;
				td[k] = s[2 + 2 * k] >> 4 & 3;
				ta[k] = s[2 + 2 * k] & 3;
				if (!hd[td[k]].ok || !ha[ta[k]].ok) {
					return -1;
				}
			}
			bool has_y = false;
			for (int k = 0; k < ns; k++) {
				has_y |= sc[k] == 0;
			}
			if (!has_y) {
				return -1;   /* a scan without the luma (not from this encoder) */
			}
			int hmax = 1, vmax = 1;
			for (int c = 0; c < ncomp; c++) {
				hmax = hs[c] > hmax ? hs[c] : hmax;
				vmax = vs[c] > vmax ? vs[c] : vmax;
			}
			long mcus;
			if (ns == 1) {
				/* non-interleaved: the component's own blocks */
				int bw = (w * hs[sc[0]] + 8 * hmax - 1) / (8 * hmax), bh = (h * vs[sc[0]] + 8 * vmax - 1) / (8 * vmax);
				mcus = (long)bw * bh;
			} else {
				mcus = (long)((w + 8 * hmax - 1) / (8 * hmax)) * ((h + 8 * vmax - 1) / (8 * vmax));
			}
			bits_t b = {.p = j + i + 2 + len, .end = j + n};
			int pred[4] = {0};
			int64_t sum = 0;
			long count = 0;
			for (long mcu = 0; mcu < mcus; mcu++) {
				if (restart_n && mcu && mcu % restart_n == 0) {
					if (!restart(&b)) {
						return -1;
					}
					memset(pred, 0, sizeof(pred));
				}
				for (int k = 0; k < ns; k++) {
					int c = sc[k], blocks = ns == 1 ? 1 : hs[c] * vs[c];
					for (int blk = 0; blk < blocks; blk++) {
						int t = decode(&b, &hd[td[k]]);
						if (t < 0 || t > 11) {
							return -1;
						}
						pred[k] += extend(getbits(&b, t), t);
						if (c == 0) {
							sum += (int64_t)pred[k] * q0[tq[0]];
							count++;
						}
						for (int z = 1; z < 64;) {
							int rs = decode(&b, &ha[ta[k]]);
							if (rs < 0) {
								return -1;
							}
							int r = rs >> 4, sz = rs & 15;
							if (!sz) {
								if (r != 15) {
									break;   /* EOB */
								}
								z += 16;
								continue;
							}
							z += r;
							getbits(&b, sz);
							z++;
						}
					}
				}
				if ((b.marker || b.p >= b.end) && mcu + 1 < mcus && !(restart_n && (mcu + 1) % restart_n == 0)) {
					return -1;   /* the data ended early: a cut frame */
				}
			}
			if (!count) {
				return -1;
			}
			/* F(0,0) = 8 x the block's mean, level-shifted by 128 */
			int64_t mean = 128 + (sum / count) / 8;
			return mean < 0 ? 0 : mean > 255 ? 255 : (int)mean;
		} else if (m == 0xD9) {
			return -1;
		}
		i += 2 + len;
	}
	return -1;
}

bool cam_settled(int prev, int luma)
{
	if (prev < 0 || luma < 0) {
		return false;
	}
	int d = luma - prev;
	return d >= -CAM_SETTLE_DELTA && d <= CAM_SETTLE_DELTA;
}
