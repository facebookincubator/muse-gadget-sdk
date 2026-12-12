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

/* The toy's own JPEG decoder, streaming, at full size, 1/2, 1/4 or 1/8 (lc_jpeg.h). */
#include <string.h>

#include "lc_jpeg.h"

#define LUTBITS 9
#define INBUF 1024
#define PROBE_BLOCKS 4096   /* the most blocks decoded before the stream's reader is asked again whether to go on */

/* zigzag index -> natural (row * 8 + column) */
static const uint8_t NAT[64] = {
	0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
	41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
	30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* The scaled IDCT's basis: A[u][i] = c(u)/2 cos((2i+1)u pi / 2N), c(0) = 1/sqrt2: the 8-point IDCT truncated to the
 * N lowest frequencies, at the centers of N equal parts of the block (N = 8: the whole IDCT). */
static const float A2[2][2] = {{0.35355339f, 0.35355339f}, {0.35355339f, -0.35355339f}};
static const float A4[4][4] = {
	{0.35355339f, 0.35355339f, 0.35355339f, 0.35355339f},
	{0.46193977f, 0.19134172f, -0.19134172f, -0.46193977f},
	{0.35355339f, -0.35355339f, -0.35355339f, 0.35355339f},
	{0.19134172f, -0.46193977f, 0.46193977f, -0.19134172f},
};
static const float A8[8][8] = {
	{0.35355339f, 0.35355339f, 0.35355339f, 0.35355339f, 0.35355339f, 0.35355339f, 0.35355339f, 0.35355339f},
	{0.49039264f, 0.41573481f, 0.27778512f, 0.09754516f, -0.09754516f, -0.27778512f, -0.41573481f, -0.49039264f},
	{0.46193977f, 0.19134172f, -0.19134172f, -0.46193977f, -0.46193977f, -0.19134172f, 0.19134172f, 0.46193977f},
	{0.41573481f, -0.09754516f, -0.49039264f, -0.27778512f, 0.27778512f, 0.49039264f, 0.09754516f, -0.41573481f},
	{0.35355339f, -0.35355339f, -0.35355339f, 0.35355339f, 0.35355339f, -0.35355339f, -0.35355339f, 0.35355339f},
	{0.27778512f, -0.49039264f, 0.09754516f, 0.41573481f, -0.41573481f, -0.09754516f, 0.49039264f, -0.27778512f},
	{0.19134172f, -0.46193977f, 0.46193977f, -0.19134172f, -0.19134172f, 0.46193977f, -0.46193977f, 0.19134172f},
	{0.09754516f, -0.27778512f, 0.41573481f, -0.49039264f, 0.49039264f, -0.41573481f, 0.27778512f, -0.09754516f},
};

typedef struct {
	uint8_t bits[17];
	uint8_t vals[256];
	uint16_t lut[1 << LUTBITS];   /* (length << 8) | value; 0: longer than LUTBITS */
	int32_t maxcode[18], mincode[17], valptr[17];
	bool set;
} huff_t;

typedef struct {
	uint8_t id, h, v, tq;
	int bw, bh;        /* blocks with data */
	int stride, rows;  /* blocks stored: padded to whole MCUs */
	int16_t *coef;     /* n*n per block, natural order within its n x n corner */
	uint64_t *nz;      /* progressive, n > 1: the coefficients nonzero so far (refinement needs all 63) */
	uint8_t *band;     /* n > 1: one MCU row's samples, stride*n x v*n (the output is made a row at a time) */
	int pred;
	uint8_t td, ta;
	bool dc_done;      /* its DC ran through the whole image */
} comp_t;

typedef struct {
	uint32_t acc;
	int nbits;
	int left;          /* the stream's bits in acc not yet used: 0 or less once only the zeros after a stop are left */
	bool stop;         /* a marker or the stream's end: zeros from here */
} br_t;

typedef struct {
	lc_img_read_fn rd;
	void *ctx;
	uint8_t in[INBUF];
	size_t ipos, ilen;
	bool in_end, in_failed, cut;   /* cut: the stream ended inside a scan */
	int marker;                    /* one the entropy decoder ran into, for the walk */
	const lc_img_mem_t *mem;
	int w, h, nc, hmax, vmax, mcux, mcuy, ri, shift, n;
	bool progressive, have_frame, adobe_rgb, scanned;
	int scans;                     /* SOS segments so far */
	uint64_t visits, max_visits;   /* blocks decoded so far in all scans, and the most taken (LC_JPEG_MAX_PASSES) */
	int8_t keep[64];               /* zigzag k -> its place in the kept n x n corner, or -1 */
	uint8_t zzof[64];              /* the kept corner's places -> zigzag k (for the quantizer) */
	uint16_t q[4][64];             /* zigzag order */
	huff_t dch[4], ach[4];
	comp_t c[3];
	uint8_t *rgb;
	uint32_t eobrun;
	const char *why;
	bool oom;
} dec_t;

/* ---- the stream ---- */

static int rb(dec_t *x)
{
	if (x->ipos == x->ilen) {
		if (x->in_end) {
			return -1;
		}
		int n = x->rd(x->ctx, x->in, INBUF);
		if (n <= 0) {
			x->in_end = true;
			x->in_failed = n < 0;
			return -1;
		}
		x->ipos = 0;
		x->ilen = (size_t)n;
	}
	return x->in[x->ipos++];
}

static bool skip(dec_t *x, int n)
{
	while (n-- > 0) {
		if (rb(x) < 0) {
			return false;
		}
	}
	return true;
}

static int rb16(dec_t *x)
{
	int a = rb(x), b = rb(x);
	return a < 0 || b < 0 ? -1 : (a << 8) | b;
}

/* The next marker: the one a scan ran into, else the stream read up to one (entropy data, stray bytes skipped). */
static int next_marker(dec_t *x)
{
	if (x->marker) {
		int m = x->marker;
		x->marker = 0;
		return m;
	}
	for (;;) {
		int c = rb(x);
		if (c < 0) {
			return -1;
		}
		if (c != 0xFF) {
			continue;
		}
		int m;
		do {
			m = rb(x);
		} while (m == 0xFF);
		if (m < 0) {
			return -1;
		}
		if (m != 0) {
			return m;
		}
	}
}

/* ---- Huffman ---- */

static bool huff_build(huff_t *t)
{
	int code = 0, k = 0;
	memset(t->lut, 0, sizeof(t->lut));
	t->set = false;
	for (int l = 1; l <= 16; l++) {
		t->valptr[l] = k;
		t->mincode[l] = code;
		for (int i = 0; i < t->bits[l]; i++, k++, code++) {
			if (code >= (1 << l)) {
				return false;   /* more codes than the length holds */
			}
			if (l <= LUTBITS) {
				int shift = LUTBITS - l;
				for (int j = 0; j < (1 << shift); j++) {
					t->lut[(code << shift) | j] = (uint16_t)((l << 8) | t->vals[k]);
				}
			}
		}
		t->maxcode[l] = t->bits[l] ? code - 1 : -1;
		code <<= 1;
	}
	t->maxcode[17] = 0x7fffffff;
	t->set = true;
	return true;
}

static void fill(dec_t *x, br_t *b)
{
	while (b->nbits <= 24) {
		uint32_t c = 0;
		if (!b->stop) {
			int v = rb(x);
			if (v < 0) {
				b->stop = true;
				x->cut = true;
			} else if (v == 0xFF) {
				int m;
				do {
					m = rb(x);
				} while (m == 0xFF);
				if (m == 0) {
					c = 0xFF;
				} else if (m < 0) {
					b->stop = true;
					x->cut = true;
				} else {
					x->marker = m;
					b->stop = true;
				}
			} else {
				c = (uint32_t)v;
			}
			if (!b->stop) {
				b->left += 8;
			}
		}
		b->acc |= c << (24 - b->nbits);
		b->nbits += 8;
	}
}

static int peek(dec_t *x, br_t *b, int k)
{
	fill(x, b);
	return (int)(b->acc >> (32 - k));
}

static void drop(br_t *b, int k)
{
	b->acc <<= k;
	b->nbits -= k;
	b->left -= k;
}

static int bits(dec_t *x, br_t *b, int k)
{
	if (!k) {
		return 0;
	}
	int v = peek(x, b, k);
	drop(b, k);
	return v;
}

static int extend(int v, int s)
{
	return s && v < (1 << (s - 1)) ? v - (1 << s) + 1 : v;
}

static int huff(dec_t *x, br_t *b, const huff_t *t)
{
	uint16_t e = t->lut[peek(x, b, LUTBITS)];
	if (e) {
		drop(b, e >> 8);
		return e & 0xFF;
	}
	int code = peek(x, b, 16);
	for (int l = LUTBITS + 1; l <= 16; l++) {
		int c = code >> (16 - l);
		if (c <= t->maxcode[l]) {
			drop(b, l);
			return t->vals[t->valptr[l] + c - t->mincode[l]];
		}
	}
	return -1;
}

/* ---- segments ---- */

static void free_frame(dec_t *x)
{
	for (int i = 0; i < 3; i++) {
		x->mem->release(x->mem->ctx, x->c[i].coef);
		x->mem->release(x->mem->ctx, x->c[i].nz);
		x->mem->release(x->mem->ctx, x->c[i].band);
		x->c[i].coef = NULL;
		x->c[i].nz = NULL;
		x->c[i].band = NULL;
	}
	x->mem->release(x->mem->ctx, x->rgb);
	x->rgb = NULL;
}

static int out_w(const dec_t *x)
{
	return (x->w * x->n + 7) / 8;
}

static int out_h(const dec_t *x)
{
	return (x->h * x->n + 7) / 8;
}

/* Everything the decode needs, at x->shift or smaller. */
static bool alloc_frame(dec_t *x)
{
	for (;; x->shift++) {
		x->n = 8 >> x->shift;
		int nn = x->n * x->n;
		bool ok = true;
		for (int i = 0; i < x->nc && ok; i++) {
			comp_t *c = &x->c[i];
			size_t blocks = (size_t)c->stride * c->rows;
			c->coef = x->mem->alloc(x->mem->ctx, blocks * nn * sizeof(int16_t));
			ok = c->coef != NULL;
			if (ok) {
				memset(c->coef, 0, blocks * nn * sizeof(int16_t));
			}
			if (ok && x->progressive && x->n > 1) {
				c->nz = x->mem->alloc(x->mem->ctx, blocks * sizeof(uint64_t));
				ok = c->nz != NULL;
				if (ok) {
					memset(c->nz, 0, blocks * sizeof(uint64_t));
				}
			}
			if (ok && x->n > 1) {
				c->band = x->mem->alloc(x->mem->ctx, (size_t)c->stride * nn * c->v);
				ok = c->band != NULL;
			}
		}
		if (ok) {
			x->rgb = x->mem->alloc(x->mem->ctx, (size_t)out_w(x) * out_h(x) * 3);
			ok = x->rgb != NULL;
		}
		if (ok) {
			break;
		}
		free_frame(x);
		if (x->shift == 3) {
			x->why = "not enough memory for this JPEG, even at 1/8";
			x->oom = true;
			return false;
		}
	}
	for (int k = 0; k < 64; k++) {
		int r = NAT[k] >> 3, col = NAT[k] & 7;
		x->keep[k] = (int8_t)(r < x->n && col < x->n ? r * x->n + col : -1);
		if (x->keep[k] >= 0) {
			x->zzof[x->keep[k]] = (uint8_t)k;
		}
	}
	return true;
}

static bool frame(dec_t *x, int m)
{
	uint8_t s[6 + 3 * 4];
	int len = rb16(x) - 2;
	if (len < 6 || len > (int)sizeof(s)) {
		x->why = "not a valid JPEG";
		return false;
	}
	for (int i = 0; i < len; i++) {
		int v = rb(x);
		if (v < 0) {
			x->why = "the JPEG ends early";
			return false;
		}
		s[i] = (uint8_t)v;
	}
	if (s[0] != 8) {
		x->why = "a 12-bit JPEG isn't supported";
		return false;
	}
	x->h = (s[1] << 8) | s[2];
	x->w = (s[3] << 8) | s[4];
	x->nc = s[5];
	if (x->nc == 4) {
		x->why = "a CMYK JPEG isn't supported";
		return false;
	}
	if ((x->nc != 1 && x->nc != 3) || len < 6 + 3 * x->nc || !x->w || !x->h) {
		x->why = "not a valid JPEG";
		return false;
	}
	x->hmax = x->vmax = 1;
	bool rgb_ids = x->nc == 3;
	for (int i = 0; i < x->nc; i++) {
		comp_t *c = &x->c[i];
		c->id = s[6 + 3 * i];
		c->h = s[7 + 3 * i] >> 4;
		c->v = s[7 + 3 * i] & 15;
		c->tq = s[8 + 3 * i] & 3;
		if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4) {
			x->why = "not a valid JPEG";
			return false;
		}
		x->hmax = c->h > x->hmax ? c->h : x->hmax;
		x->vmax = c->v > x->vmax ? c->v : x->vmax;
		rgb_ids &= c->id == "RGB"[i];
	}
	if (rgb_ids) {
		x->adobe_rgb = true;
	}
	x->mcux = (x->w + 8 * x->hmax - 1) / (8 * x->hmax);
	x->mcuy = (x->h + 8 * x->vmax - 1) / (8 * x->vmax);
	uint64_t blocks = 0;
	for (int i = 0; i < x->nc; i++) {
		comp_t *c = &x->c[i];
		int cw = (x->w * c->h + x->hmax - 1) / x->hmax, ch = (x->h * c->v + x->vmax - 1) / x->vmax;
		c->bw = (cw + 7) / 8;
		c->bh = (ch + 7) / 8;
		c->stride = x->mcux * c->h;
		c->rows = x->mcuy * c->v;
		blocks += (uint64_t)c->stride * c->rows;
	}
	x->max_visits = blocks * LC_JPEG_MAX_PASSES;
	x->progressive = m == 0xC2;
	x->have_frame = true;
	return alloc_frame(x);
}

static bool tables(dec_t *x)
{
	int len = rb16(x) - 2;
	while (len > 0) {
		int tcth = rb(x);
		if (tcth < 0 || len < 17 || (tcth >> 4) > 1) {
			return false;
		}
		huff_t *t = (tcth >> 4) ? &x->ach[tcth & 3] : &x->dch[tcth & 3];
		int total = 0;
		t->bits[0] = 0;
		for (int l = 1; l <= 16; l++) {
			int v = rb(x);
			if (v < 0) {
				return false;
			}
			t->bits[l] = (uint8_t)v;
			total += v;
		}
		if (total > 256 || 17 + total > len) {
			return false;
		}
		for (int i = 0; i < total; i++) {
			int v = rb(x);
			if (v < 0) {
				return false;
			}
			t->vals[i] = (uint8_t)v;
		}
		if (!huff_build(t)) {
			return false;
		}
		len -= 17 + total;
	}
	return len == 0;
}

static bool quant(dec_t *x)
{
	int len = rb16(x) - 2;
	while (len > 0) {
		int pqtq = rb(x);
		if (pqtq < 0) {
			return false;
		}
		int pq = pqtq >> 4, tq = pqtq & 3, size = pq ? 129 : 65;
		if (len < size) {
			return false;
		}
		for (int k = 0; k < 64; k++) {
			int v = pq ? rb16(x) : rb(x);
			if (v < 0) {
				return false;
			}
			x->q[tq][k] = (uint16_t)v;
		}
		len -= size;
	}
	return len == 0;
}

/* ---- blocks ---- */

static int16_t *blk_of(const dec_t *x, const comp_t *c, int bx, int by)
{
	return c->coef + ((size_t)by * c->stride + bx) * x->n * x->n;
}

/* A baseline block: its DC, its AC (the kept ones stored, the others decoded past). */
static bool block_seq(dec_t *x, br_t *b, comp_t *c, int16_t *blk)
{
	int t = huff(x, b, &x->dch[c->td]);
	if (t < 0 || t > 11) {
		return false;
	}
	c->pred += extend(bits(x, b, t), t);
	blk[0] = (int16_t)c->pred;
	for (int k = 1; k < 64;) {
		int rs = huff(x, b, &x->ach[c->ta]);
		if (rs < 0) {
			return false;
		}
		int r = rs >> 4, s = rs & 15;
		if (!s) {
			if (r != 15) {
				break;
			}
			k += 16;
			continue;
		}
		k += r;
		if (k > 63) {
			return false;
		}
		int v = extend(bits(x, b, s), s);
		if (x->keep[k] >= 0) {
			blk[x->keep[k]] = (int16_t)v;
		}
		k++;
	}
	return true;
}

static bool dc_first(dec_t *x, br_t *b, comp_t *c, int16_t *blk, int al)
{
	int t = huff(x, b, &x->dch[c->td]);
	if (t < 0 || t > 11) {
		return false;
	}
	c->pred += extend(bits(x, b, t), t);
	blk[0] = (int16_t)(c->pred * (1 << al));
	return true;
}

static void dc_refine(dec_t *x, br_t *b, int16_t *blk, int al)
{
	if (bits(x, b, 1)) {
		blk[0] = (int16_t)(blk[0] | (1 << al));
	}
}

static bool ac_first(dec_t *x, br_t *b, comp_t *c, int16_t *blk, uint64_t *nz, int ss, int se, int al)
{
	if (x->eobrun) {
		x->eobrun--;
		return true;
	}
	for (int k = ss; k <= se;) {
		int rs = huff(x, b, &x->ach[c->ta]);
		if (rs < 0) {
			return false;
		}
		int r = rs >> 4, s = rs & 15;
		if (!s) {
			if (r < 15) {
				x->eobrun = (1u << r) - 1;
				if (r) {
					x->eobrun += (uint32_t)bits(x, b, r);
				}
				break;
			}
			k += 16;
			continue;
		}
		k += r;
		if (k > 63) {
			return false;
		}
		int v = extend(bits(x, b, s), s) * (1 << al);
		if (x->keep[k] >= 0) {
			blk[x->keep[k]] = (int16_t)v;
		}
		*nz |= (uint64_t)1 << k;
		k++;
	}
	return true;
}

static void refine(dec_t *x, br_t *b, int16_t *blk, int k, int bit)
{
	if (bits(x, b, 1) && x->keep[k] >= 0) {
		int16_t *p = &blk[x->keep[k]];
		if ((*p & bit) == 0) {
			*p = (int16_t)(*p >= 0 ? *p + bit : *p - bit);
		}
	}
}

/* A successive-approximation AC scan's block (ITU-T T.81 G.1.2.3). */
static bool ac_refine(dec_t *x, br_t *b, comp_t *c, int16_t *blk, uint64_t *nz, int ss, int se, int al)
{
	int bit = 1 << al, k = ss;
	if (x->eobrun) {
		x->eobrun--;
		for (; k <= se; k++) {
			if (*nz >> k & 1) {
				refine(x, b, blk, k, bit);
			}
		}
		return true;
	}
	do {
		int rs = huff(x, b, &x->ach[c->ta]);
		if (rs < 0) {
			return false;
		}
		int s = rs & 15, r = rs >> 4, val = 0;
		if (s == 0) {
			if (r < 15) {
				x->eobrun = (1u << r) - 1;
				if (r) {
					x->eobrun += (uint32_t)bits(x, b, r);
				}
				r = 64;   /* the rest of this block is refinement only */
			}
		} else {
			if (s != 1) {
				return false;
			}
			val = bits(x, b, 1) ? bit : -bit;
		}
		while (k <= se) {
			int kk = k++;
			if (*nz >> kk & 1) {
				refine(x, b, blk, kk, bit);
			} else {
				if (r == 0) {
					if (val) {
						if (x->keep[kk] >= 0) {
							blk[x->keep[kk]] = (int16_t)val;
						}
						*nz |= (uint64_t)1 << kk;
					}
					break;
				}
				r--;
			}
		}
	} while (k <= se);
	return true;
}

/* ---- scans ---- */

static bool is_rst(int m)
{
	return m >= 0xD0 && m <= 0xD7;
}

static void restart(dec_t *x, br_t *b, comp_t **sc, int ns)
{
	b->acc = 0;
	b->nbits = 0;
	b->left = 0;
	b->stop = false;
	int m = next_marker(x);
	if (m < 0) {
		b->stop = true;
		x->cut = true;
	} else if (!is_rst(m)) {
		x->marker = m;   /* not a restart: the scan's data ended early; the walk takes it */
		b->stop = true;
	}
	for (int i = 0; i < ns; i++) {
		sc[i]->pred = 0;
	}
	x->eobrun = 0;
}

/* Every bit of the scan's data is used and it stopped at a marker other than a restart (at any marker, with no
 * restart interval): the blocks left would only decode from the zeros after it (a scan with no data would cost a
 * pass over the picture for a few bytes). */
static bool data_over(const dec_t *x, const br_t *b)
{
	return b->stop && b->left <= 0 && x->marker && (!x->ri || !is_rst(x->marker));
}

/* The same at a restart: the interval's data ended before its blocks did. Its blocks left stay as they are and the
 * restart comes next (else every 2-byte restart marker would buy a whole interval decoded from zeros). Real data
 * holds bits for every block it codes, so a picture that isn't broken never comes here. */
static bool interval_over(const dec_t *x, const br_t *b)
{
	return b->stop && b->left <= 0 && x->ri && is_rst(x->marker);
}

/* One more block to decode. False past LC_JPEG_MAX_PASSES (x->why), or when the stream's reader, asked every
 * PROBE_BLOCKS blocks whether to go on (a zero-length read), says stop: then as a failed stream, so a decode of what
 * is already read still ends by the caller's deadline or dismissal. */
static bool visit(dec_t *x)
{
	if (++x->visits > x->max_visits) {
		x->why = "the JPEG's scans take too many passes over its blocks";
		return false;
	}
	if (x->visits % PROBE_BLOCKS == 0 && x->rd(x->ctx, x->in, 0) < 0) {
		x->in_end = x->in_failed = x->cut = true;
		return false;
	}
	return true;
}

static bool one(dec_t *x, br_t *b, comp_t *c, int bx, int by, int ss, int se, int ah, int al)
{
	int16_t *blk = blk_of(x, c, bx, by);
	if (!x->progressive) {
		return block_seq(x, b, c, blk);
	}
	if (ss == 0) {
		if (ah) {
			dc_refine(x, b, blk, al);
			return true;
		}
		return dc_first(x, b, c, blk, al);
	}
	uint64_t *nz = &c->nz[(size_t)by * c->stride + bx];
	return ah ? ac_refine(x, b, c, blk, nz, ss, se, al) : ac_first(x, b, c, blk, nz, ss, se, al);
}

static bool scan(dec_t *x)
{
	int len = rb16(x) - 2, ns = rb(x);
	if (!x->have_frame || len < 6 || ns < 1 || ns > x->nc || len != 4 + 2 * ns) {
		x->why = "not a valid JPEG";
		return false;
	}
	comp_t *sc[3];
	for (int i = 0; i < ns; i++) {
		int id = rb(x), t = rb(x);
		sc[i] = NULL;
		for (int j = 0; j < x->nc; j++) {
			if (x->c[j].id == id) {
				sc[i] = &x->c[j];
			}
		}
		if (!sc[i] || t < 0) {
			x->why = "not a valid JPEG";
			return false;
		}
		sc[i]->td = (uint8_t)(t >> 4 & 3);
		sc[i]->ta = (uint8_t)(t & 3);
		sc[i]->pred = 0;
	}
	int ss = rb(x), se = rb(x), a = rb(x);
	if (a < 0) {
		x->why = "the JPEG ends early";
		return false;
	}
	int ah = a >> 4, al = a & 15;
	x->scanned = true;
	if (x->progressive && ss > 0 && (ns != 1 || se > 63 || ss > se)) {
		x->why = "not a valid JPEG";
		return false;
	}
	if (x->progressive && ss > 0 && x->n == 1) {
		return true;   /* an AC scan: nothing of it is kept at 1/8; the walk skips its data */
	}
	for (int i = 0; i < ns; i++) {
		bool dc_needed = !x->progressive || (ss == 0 && ah == 0);
		bool ac_needed = !x->progressive || ss > 0;
		if ((dc_needed && !x->dch[sc[i]->td].set) || (ac_needed && !x->ach[sc[i]->ta].set)) {
			x->why = "a JPEG without its Huffman tables (Motion-JPEG frame)";
			return false;
		}
	}
	br_t b = {0};
	x->eobrun = 0;
	x->cut = false;
	int count = 0;
	/* each block (or MCU) looks at the stream first: where its data is over, nothing more of the scan, or of the
	 * interval, decodes */
	if (ns == 1) {
		comp_t *c = sc[0];
		int total = c->bw * c->bh;
		for (int i = 0; i < total && !x->cut; i++) {
			fill(x, &b);
			if (data_over(x, &b)) {
				break;
			}
			if (interval_over(x, &b)) {
				int skip = x->ri - count - 1;   /* the interval's blocks after this one */
				skip = skip < total - 1 - i ? skip : total - 1 - i;
				i += skip;
				count += skip;
			} else if (!visit(x)) {
				return false;
			} else if (!one(x, &b, c, i % c->bw, i / c->bw, ss, se, ah, al)) {
				x->why = "the JPEG's data is broken";
				return false;
			}
			if (x->ri && ++count == x->ri && i + 1 < total) {
				count = 0;
				restart(x, &b, sc, ns);
			}
		}
	} else {
		int total = x->mcux * x->mcuy;
		for (int m = 0; m < total && !x->cut; m++) {
			fill(x, &b);
			if (data_over(x, &b)) {
				break;
			}
			if (interval_over(x, &b)) {
				int skip = x->ri - count - 1;   /* the interval's MCUs after this one */
				skip = skip < total - 1 - m ? skip : total - 1 - m;
				m += skip;
				count += skip;
			} else {
				int mx = m % x->mcux, my = m / x->mcux;
				for (int i = 0; i < ns; i++) {
					comp_t *c = sc[i];
					for (int v = 0; v < c->v; v++) {
						for (int h = 0; h < c->h; h++) {
							if (!visit(x)) {
								return false;
							}
							if (!one(x, &b, c, mx * c->h + h, my * c->v + v, ss, se, ah, al)) {
								x->why = "the JPEG's data is broken";
								return false;
							}
						}
					}
				}
			}
			if (x->ri && ++count == x->ri && m + 1 < total) {
				count = 0;
				restart(x, &b, sc, ns);
			}
		}
	}
	if (!x->cut && (!x->progressive || (ss == 0 && ah == 0))) {
		for (int i = 0; i < ns; i++) {
			sc[i]->dc_done = true;
		}
	}
	return true;
}

static bool walk(dec_t *x)
{
	if (rb(x) != 0xFF || rb(x) != 0xD8) {
		x->why = "not a JPEG";
		return false;
	}
	for (;;) {
		int m = next_marker(x);
		if (m < 0 || m == 0xD9) {
			return true;   /* the stream's end, or EOI */
		}
		if ((m >= 0xD0 && m <= 0xD7) || m == 0x01 || m == 0xD8) {
			continue;   /* no length */
		}
		bool ok = true;
		switch (m) {
		case 0xC0:
		case 0xC1:
		case 0xC2:
			if (x->have_frame) {
				ok = skip(x, rb16(x) - 2);
			} else if (!frame(x, m)) {
				return false;
			}
			break;
		case 0xC4:
			ok = tables(x);
			break;
		case 0xDB:
			ok = quant(x);
			break;
		case 0xDD: {
			int len = rb16(x);
			x->ri = len == 4 ? rb16(x) : (skip(x, len - 2), 0);
			ok = len >= 4 && x->ri >= 0;
			break;
		}
		case 0xEE: {   /* APP14 Adobe: transform 0 is RGB */
			int len = rb16(x) - 2;
			uint8_t s[12];
			int k = len < 12 ? len : 12;
			for (int i = 0; i < k; i++) {
				int v = rb(x);
				s[i] = (uint8_t)(v < 0 ? 0 : v);
			}
			if (k == 12 && !memcmp(s, "Adobe", 5)) {
				x->adobe_rgb = s[11] == 0;
			}
			ok = skip(x, len - k);
			break;
		}
		case 0xDA:
			if (++x->scans > LC_JPEG_MAX_SCANS) {
				x->why = "the JPEG has too many scans";
				return false;
			}
			if (!scan(x)) {
				return false;
			}
			break;
		case 0xC3:
		case 0xC5:
		case 0xC6:
		case 0xC7:
			x->why = "a lossless or hierarchical JPEG isn't supported";
			return false;
		case 0xC9:
		case 0xCA:
		case 0xCB:
		case 0xCC:
		case 0xCD:
		case 0xCE:
		case 0xCF:
			x->why = "an arithmetic-coded JPEG isn't supported";
			return false;
		default: {
			int len = rb16(x);
			ok = len >= 2 && skip(x, len - 2);
			break;
		}
		}
		if (!ok) {
			if (x->in_end) {
				return true;   /* judged by what arrived (below) */
			}
			x->why = "not a valid JPEG";
			return false;
		}
	}
}

/* ---- samples ---- */

static uint8_t clamp8(float v)
{
	return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : (int)(v + 0.5f));
}

/* n x n samples of a block from its kept coefficients (dequantized here). */
static void idct(const dec_t *x, const comp_t *c, const int16_t *blk, uint8_t *out, int ostride)
{
	int n = x->n;
	const float *a = n == 2 ? &A2[0][0] : n == 4 ? &A4[0][0] : &A8[0][0];
	float f[64], t[64];
	for (int i = 0; i < n * n; i++) {
		f[i] = (float)blk[i] * x->q[c->tq][x->zzof[i]];
	}
	/* rows: t[u][j] = sum_v f[u][v] a[v][j] */
	for (int u = 0; u < n; u++) {
		for (int j = 0; j < n; j++) {
			float s = 0;
			for (int v = 0; v < n; v++) {
				s += f[u * n + v] * a[v * n + j];
			}
			t[u * n + j] = s;
		}
	}
	for (int i = 0; i < n; i++) {
		for (int j = 0; j < n; j++) {
			float s = 0;
			for (int u = 0; u < n; u++) {
				s += a[u * n + i] * t[u * n + j];
			}
			out[i * ostride + j] = clamp8(s + 128.0f);
		}
	}
}

/* The component's sample under output pixel (px, py), in MCU row my. */
static int sample(const dec_t *x, const comp_t *c, int px, int py, int my)
{
	int cx = px * c->h / x->hmax, cy = py * c->v / x->vmax;
	if (x->n == 1) {
		int v = c->coef[(size_t)cy * c->stride + cx] * x->q[c->tq][0];
		v = 128 + (v >= 0 ? (v + 4) >> 3 : -((-v + 4) >> 3));
		return v < 0 ? 0 : v > 255 ? 255 : v;
	}
	return c->band[(size_t)(cy - my * c->v * x->n) * c->stride * x->n + cx];
}

static uint8_t c8(int v)
{
	return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

/* The output, an MCU row at a time: each component's samples of that row (n > 1), then its RGB rows. */
static void colors(dec_t *x)
{
	int w = out_w(x), h = out_h(x), rows = x->vmax * x->n;
	for (int my = 0; my * rows < h; my++) {
		for (int i = 0; i < x->nc && x->n > 1; i++) {
			comp_t *c = &x->c[i];
			int pst = c->stride * x->n;
			for (int v = 0; v < c->v; v++) {
				for (int bx = 0; bx < c->stride; bx++) {
					idct(x, c, blk_of(x, c, bx, my * c->v + v), c->band + (size_t)v * x->n * pst + bx * x->n, pst);
				}
			}
		}
		for (int y = my * rows; y < (my + 1) * rows && y < h; y++) {
			for (int px = 0; px < w; px++) {
				uint8_t *o = x->rgb + ((size_t)y * w + px) * 3;
				int v0 = sample(x, &x->c[0], px, y, my);
				if (x->nc == 1) {
					o[0] = o[1] = o[2] = (uint8_t)v0;
					continue;
				}
				int v1 = sample(x, &x->c[1], px, y, my), v2 = sample(x, &x->c[2], px, y, my);
				if (x->adobe_rgb) {
					o[0] = (uint8_t)v0;
					o[1] = (uint8_t)v1;
					o[2] = (uint8_t)v2;
				} else {
					int cb = v1 - 128, cr = v2 - 128;   /* JFIF, 16.16 */
					o[0] = c8(v0 + ((91881 * cr + 32768) >> 16));
					o[1] = c8(v0 - ((22554 * cb + 46802 * cr + 32768) >> 16));
					o[2] = c8(v0 + ((116130 * cb + 32768) >> 16));
				}
			}
		}
	}
}

/* ---- entry points ---- */

size_t lc_jpeg_need(const lc_jpeg_info_t *info, bool progressive, int shift)
{
	int n = 8 >> shift;
	size_t per = (size_t)n * n * 2 + (progressive && n > 1 ? 8 : 0);
	size_t w = ((size_t)info->width * n + 7) / 8, h = ((size_t)info->height * n + 7) / 8;
	size_t bands = n > 1 ? (w + 32) * 4 * 8 * n * 3 / 2 : 0;   /* one MCU row of each component, at most */
	return sizeof(dec_t) + info->blocks * per + w * h * 3 + bands + 1024;
}

int lc_jpeg_decode(lc_img_read_fn rd, void *ctx, const lc_img_mem_t *mem, int shift, lc_jpeg_out_t *out)
{
	memset(out, 0, sizeof(*out));
	dec_t *x = mem->alloc(mem->ctx, sizeof(dec_t));   /* 12 KB of tables: never on the stack */
	if (!x) {
		out->why = "not enough memory for this JPEG";
		out->oom = true;
		return -1;
	}
	memset(x, 0, sizeof(*x));
	x->rd = rd;
	x->ctx = ctx;
	x->mem = mem;
	x->shift = shift < 0 ? 0 : shift > 3 ? 3 : shift;
	x->n = 8 >> x->shift;
	bool ok = walk(x);
	if (x->in_failed) {
		out->transport = true;
		out->why = "the download failed";
		ok = false;
	} else if (ok && !x->have_frame) {
		x->why = x->in_end ? "the JPEG ends early" : "not a valid JPEG";
		ok = false;
	} else if (ok) {
		bool dc = x->scanned;
		for (int i = 0; i < x->nc; i++) {
			dc &= x->c[i].dc_done;
		}
		if (!dc) {   /* a progressive one may end after its first scans (it shows coarser); not before */
			x->why = "the JPEG ends early";
			ok = false;
		}
	}
	if (ok) {
		colors(x);
		out->rgb = x->rgb;
		x->rgb = NULL;
		out->w = out_w(x);
		out->h = out_h(x);
		out->shift = x->shift;
	} else if (!out->why) {
		out->why = x->why ? x->why : "not a valid JPEG";
		out->oom = x->oom;
	}
	free_frame(x);
	mem->release(mem->ctx, x);
	return ok ? 0 : -1;
}
