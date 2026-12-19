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

/* Pictures on the eyes (lc_img.h). */
#include <string.h>

#include "lc_img.h"
#include "lc_jpeg.h"

#define RAW_SINGLE (LC_EYE_PIXELS * 2)       /* 51200: 160x160 on both eyes */
#define RAW_ROW (2 * LC_EYE_W * 2)           /* 640: a row across both eyes */
#define RAW_MAX (2 * LC_EYE_PIXELS * 2)      /* 102400 */

static void fail(lc_img_result_t *r, const char *code, const char *message)
{
	r->ok = false;
	r->code = code;
	r->message = message;
}

static inline uint16_t panel565(uint8_t r, uint8_t g, uint8_t b)
{
	uint16_t px = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
	return (uint16_t)((px >> 8) | (px << 8));   /* the panels take the high byte first */
}

/* Puts a canvas (cw x 160, cw 160 or 320) onto the eyes. */
static void split(const uint16_t *canvas, int cw, uint16_t *left, uint16_t *right)
{
	if (cw == LC_EYE_W) {
		memcpy(left, canvas, LC_EYE_PIXELS * 2);
		memcpy(right, canvas, LC_EYE_PIXELS * 2);
		return;
	}
	for (int y = 0; y < LC_EYE_H; y++) {
		memcpy(left + y * LC_EYE_W, canvas + y * cw, LC_EYE_W * 2);
		memcpy(right + y * LC_EYE_W, canvas + y * cw + LC_EYE_W, LC_EYE_W * 2);
	}
}

/* Where a w x h picture goes: across both eyes or on each, its size there and its corner. */
typedef struct {
	bool across;
	int cw, tw, th, x0, y0;
} fit_t;

static fit_t fit(int w, int h, int row)
{
	fit_t f;
	int top = row < 0 ? 0 : row;
	f.across = (int64_t)w * 2 >= (int64_t)h * 3;
	f.cw = f.across ? 2 * LC_EYE_W : LC_EYE_W;
	int avail = LC_EYE_H - top;
	f.tw = f.cw;
	f.th = (int)((int64_t)h * f.cw / w);
	if (f.th > avail) {
		f.th = avail;
		f.tw = (int)((int64_t)w * avail / h);
	}
	f.tw = f.tw < 1 ? 1 : f.tw;
	f.th = f.th < 1 ? 1 : f.th;
	f.x0 = (f.cw - f.tw) / 2;
	f.y0 = row < 0 ? (LC_EYE_H - f.th) / 2 : top;
	return f;
}

/* The most a w x h picture may shrink, 1/2^k (k 0-3), and still leave the eyes' pixels. */
static int shrink_for(int w, int h, const fit_t *f)
{
	int k = 0;
	while (k < 3 && ((w + (2 << k) - 1) >> (k + 1)) >= f->tw && ((h + (2 << k) - 1) >> (k + 1)) >= f->th) {
		k++;
	}
	return k;
}

/* ---- the budget: every allocation of the decode counted against it ---- */

typedef struct {
	const lc_img_mem_t *mem;
	size_t left;
} budget_t;

static void *b_alloc(void *ctx, size_t n)
{
	budget_t *b = ctx;
	if (n > b->left) {
		return NULL;
	}
	size_t *p = b->mem->alloc(b->mem->ctx, n + 2 * sizeof(size_t));
	if (!p) {
		return NULL;
	}
	p[0] = n;
	b->left -= n;
	return p + 2;   /* the allocator's alignment kept for 8-byte loads */
}

static void b_release(void *ctx, void *q)
{
	if (q) {
		budget_t *b = ctx;
		size_t *p = (size_t *)q - 2;
		b->left += p[0];
		b->mem->release(b->mem->ctx, p);
	}
}

/* ---- the stream, with a JPEG's header kept to be read again ---- */

typedef struct {
	lc_img_read_fn rd;
	void *ctx;
	uint8_t *head;          /* SOI and the kept segments through the first SOS */
	size_t head_len, head_cap, head_pos;
	bool live;              /* bytes past the head were handed out (no rewinding) */
	bool failed, ended;
	size_t total;           /* read from the stream */
	const lc_img_mem_t *mem;
} src_t;

static int live_read(src_t *s, uint8_t *buf, size_t len)
{
	if (s->ended || !len) {
		return 0;
	}
	int n = s->rd(s->ctx, buf, len);
	if (n < 0) {
		s->failed = s->ended = true;
		return -1;
	}
	s->total += (size_t)n;
	if ((size_t)n < len) {
		s->ended = true;
	}
	return n;
}

/* lc_img_read_fn over the kept head, then the live stream; whether to go on (len 0) is the stream's to say. */
static int src_read(void *arg, uint8_t *buf, size_t len)
{
	src_t *s = arg;
	if (!len) {
		if (s->failed || s->rd(s->ctx, buf, 0) < 0) {
			s->failed = s->ended = true;
			return -1;
		}
		return 0;
	}
	size_t have = 0;
	if (s->head_pos < s->head_len) {
		have = s->head_len - s->head_pos < len ? s->head_len - s->head_pos : len;
		memcpy(buf, s->head + s->head_pos, have);
		s->head_pos += have;
	}
	if (have == len) {
		return (int)have;
	}
	s->live = true;
	int n = live_read(s, buf + have, len - have);
	return n < 0 ? -1 : (int)have + n;
}

static bool src_rewind(src_t *s)
{
	if (s->live) {
		return false;
	}
	s->head_pos = 0;
	return true;
}

static bool keep_bytes(src_t *s, const uint8_t *b, size_t n)
{
	if (s->head_len + n > s->head_cap) {
		size_t cap = s->head_cap ? s->head_cap * 2 : 1024;
		while (cap < s->head_len + n) {
			cap *= 2;
		}
		if (cap > LC_IMG_HEAD_MAX) {
			return false;
		}
		uint8_t *h = s->mem->alloc(s->mem->ctx, cap);
		if (!h) {
			return false;
		}
		if (s->head_len) {
			memcpy(h, s->head, s->head_len);
		}
		s->mem->release(s->mem->ctx, s->head);
		s->head = h;
		s->head_cap = cap;
	}
	memcpy(s->head + s->head_len, b, n);
	s->head_len += n;
	return true;
}

static int live_byte(src_t *s)
{
	uint8_t b;
	return live_read(s, &b, 1) == 1 ? b : -1;
}

typedef struct {
	lc_jpeg_info_t i;
	bool progressive;
} head_t;

/* The header from after SOI through the first SOS, APPn and comments dropped (but a short JFIF or Adobe one), into
 * s->head. NULL, or why not. */
static const char *read_head(src_t *s, head_t *hd)
{
	static const uint8_t soi[2] = {0xFF, 0xD8};
	memset(hd, 0, sizeof(*hd));
	if (!keep_bytes(s, soi, 2)) {
		return "not enough memory for the JPEG's header";
	}
	bool sof = false;
	for (;;) {
		int c = live_byte(s);
		if (c < 0) {
			return s->failed ? "download failed" : "the JPEG ends early";
		}
		if (c != 0xFF) {
			continue;   /* stray bytes between segments */
		}
		int m;
		do {
			m = live_byte(s);
		} while (m == 0xFF);
		if (m < 0) {
			return s->failed ? "download failed" : "the JPEG ends early";
		}
		if (m == 0 || m == 0x01 || m == 0xD8 || (m >= 0xD0 && m <= 0xD7)) {
			continue;
		}
		if (m == 0xD9) {
			return "the JPEG has no image";
		}
		int hi = live_byte(s), lo = live_byte(s);
		if (lo < 0) {
			return s->failed ? "download failed" : "the JPEG ends early";
		}
		int len = (hi << 8 | lo) - 2;
		if (len < 0) {
			return "not a valid JPEG";
		}
		bool app = (m >= 0xE0 && m <= 0xEF) || m == 0xFE;
		bool keep = !app || ((m == 0xE0 || m == 0xEE) && len <= 64);
		if (!keep) {
			uint8_t tmp[64];
			for (int left = len; left > 0;) {
				int k = left < (int)sizeof(tmp) ? left : (int)sizeof(tmp);
				if (live_read(s, tmp, (size_t)k) != k) {
					return s->failed ? "download failed" : "the JPEG ends early";
				}
				left -= k;
			}
			continue;
		}
		uint8_t mk[4] = {0xFF, (uint8_t)m, (uint8_t)hi, (uint8_t)lo};
		size_t at = s->head_len + 4;
		if (!keep_bytes(s, mk, 4)) {
			return "the JPEG's header is too large";
		}
		for (int left = len; left > 0;) {
			uint8_t tmp[256];
			int k = left < (int)sizeof(tmp) ? left : (int)sizeof(tmp);
			if (live_read(s, tmp, (size_t)k) != k) {
				return s->failed ? "download failed" : "the JPEG ends early";
			}
			if (!keep_bytes(s, tmp, (size_t)k)) {
				return "the JPEG's header is too large";
			}
			left -= k;
		}
		const uint8_t *seg = s->head + at;
		if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC && !sof) {
			if (m >= 0xC9) {
				return "an arithmetic-coded JPEG isn't supported";
			}
			if (m == 0xC3 || (m >= 0xC5 && m <= 0xC7)) {
				return "a lossless or hierarchical JPEG isn't supported";
			}
			if (len < 6) {
				return "not a valid JPEG";
			}
			lc_jpeg_info_t *i = &hd->i;
			i->sof = (uint8_t)m;
			i->precision = seg[0];
			i->height = seg[1] << 8 | seg[2];
			i->width = seg[3] << 8 | seg[4];
			i->comps = seg[5];
			if (i->precision != 8) {
				return "a 12-bit JPEG isn't supported";
			}
			if (i->comps == 4) {
				return "a CMYK JPEG isn't supported";
			}
			if ((i->comps != 1 && i->comps != 3) || len < 6 + 3 * i->comps || !i->width || !i->height) {
				return "not a valid JPEG";
			}
			int hmax = 1, vmax = 1;
			for (int k = 0; k < i->comps; k++) {
				i->id[k] = seg[6 + 3 * k];
				i->samp[k] = seg[7 + 3 * k];
				i->tq[k] = seg[8 + 3 * k];
				int hh = i->samp[k] >> 4, vv = i->samp[k] & 15;
				if (hh < 1 || hh > 4 || vv < 1 || vv > 4) {
					return "not a valid JPEG";
				}
				hmax = hh > hmax ? hh : hmax;
				vmax = vv > vmax ? vv : vmax;
			}
			uint32_t mx = (uint32_t)(i->width + 8 * hmax - 1) / (8 * hmax),
				 my = (uint32_t)(i->height + 8 * vmax - 1) / (8 * vmax);
			for (int k = 0; k < i->comps; k++) {
				i->blocks += mx * (i->samp[k] >> 4) * my * (i->samp[k] & 15);
			}
			hd->progressive = m == 0xC2;
			sof = true;
		} else if (m == 0xDA) {
			return sof ? NULL : "not a valid JPEG";
		}
	}
}

/* ---- raw RGB565 ---- */

static void draw_raw(src_t *s, const uint8_t sig[2], int row, const lc_img_mem_t *mem, uint16_t *left, uint16_t *right,
		     lc_img_result_t *r)
{
	r->format = "rgb565";
	r->scale = 1;
	uint8_t *d = mem->alloc(mem->ctx, RAW_MAX + 1);
	if (!d) {
		fail(r, "out_of_memory", "out of memory");
		return;
	}
	memcpy(d, sig, 2);
	int k = live_read(s, d + 2, RAW_MAX + 1 - 2);
	size_t n = k < 0 ? 0 : 2 + (size_t)k;
	if (k < 0) {
		r->transport = true;
		fail(r, "download_failed", "download failed");
		goto out;
	}
	int top = row < 0 ? 0 : row;
	if (n == RAW_SINGLE && top == 0) {
		r->across = false;
		r->width = r->src_w = LC_EYE_W;
		r->height = r->src_h = LC_EYE_H;
		memcpy(left, d, RAW_SINGLE);
		memcpy(right, d, RAW_SINGLE);
		r->ok = true;
		goto out;
	}
	if (n > RAW_MAX || n % RAW_ROW != 0) {
		fail(r, "invalid_image", "raw data must be whole rows of RGB565, high byte first (160x160, or rows 320 wide)");
		goto out;
	}
	int rows = (int)(n / RAW_ROW);
	if (top + rows > LC_EYE_H) {
		fail(r, "invalid_image", "image runs past the last row");
		goto out;
	}
	uint16_t *canvas = mem->alloc(mem->ctx, RAW_MAX);
	if (!canvas) {
		fail(r, "out_of_memory", "out of memory");
		goto out;
	}
	memset(canvas, 0, RAW_MAX);
	memcpy((uint8_t *)canvas + (size_t)top * RAW_ROW, d, n);
	split(canvas, 2 * LC_EYE_W, left, right);
	mem->release(mem->ctx, canvas);
	r->across = true;
	r->width = r->src_w = 2 * LC_EYE_W;
	r->height = r->src_h = rows;
	r->ok = true;
out:
	mem->release(mem->ctx, d);
}

/* ---- the resample onto the eyes, for every JPEG path ---- */

/* dw x dh RGB888 into tw x th at (x0, y0) of the cw-wide canvas: the box average down, nearest up. */
static void resample(const uint8_t *src, int dw, int dh, uint16_t *canvas, int cw, int x0, int y0, int tw, int th)
{
	for (int ty = 0; ty < th; ty++) {
		int sy0 = (int)((int64_t)ty * dh / th), sy1 = (int)((int64_t)(ty + 1) * dh / th);
		if (sy1 <= sy0) {
			sy1 = sy0 + 1;
		}
		for (int tx = 0; tx < tw; tx++) {
			int sx0 = (int)((int64_t)tx * dw / tw), sx1 = (int)((int64_t)(tx + 1) * dw / tw);
			if (sx1 <= sx0) {
				sx1 = sx0 + 1;
			}
			uint32_t r = 0, g = 0, b = 0, n = 0;
			for (int y = sy0; y < sy1 && y < dh; y++) {
				const uint8_t *p = src + ((size_t)y * dw + sx0) * 3;
				for (int x = sx0; x < sx1 && x < dw; x++, p += 3) {
					r += p[0];
					g += p[1];
					b += p[2];
					n++;
				}
			}
			if (!n) {
				n = 1;
			}
			canvas[(y0 + ty) * cw + x0 + tx] = panel565((uint8_t)(r / n), (uint8_t)(g / n), (uint8_t)(b / n));
		}
	}
}

static bool show(const uint8_t *rgb, int dw, int dh, const fit_t *f, const lc_img_mem_t *mem, uint16_t *left,
		 uint16_t *right, lc_img_result_t *r)
{
	uint16_t *canvas = mem->alloc(mem->ctx, (size_t)f->cw * LC_EYE_H * 2);
	if (!canvas) {
		fail(r, "out_of_memory", "not enough memory for the picture");
		return false;
	}
	memset(canvas, 0, (size_t)f->cw * LC_EYE_H * 2);
	resample(rgb, dw, dh, canvas, f->cw, f->x0, f->y0, f->tw, f->th);
	split(canvas, f->cw, left, right);
	mem->release(mem->ctx, canvas);
	r->ok = true;
	r->across = f->across;
	r->width = f->tw;
	r->height = f->th;
	return true;
}

/* ---- JPEG ---- */

/* At the shrink the eyes need, or smaller when the budget says so (the decoder steps down itself too when its memory
 * isn't there). */
static void draw_jpeg(src_t *s, const head_t *hd, int row, const lc_img_mem_t *mem, size_t budget, uint16_t *left,
		      uint16_t *right, lc_img_result_t *r)
{
	const lc_jpeg_info_t *i = &hd->i;
	fit_t f = fit(i->width, i->height, row);
	int shift = shrink_for(i->width, i->height, &f);
	while (shift < 3 && lc_jpeg_need(i, hd->progressive, shift) > budget) {
		shift++;
	}
	lc_jpeg_out_t o;
	if (lc_jpeg_decode(src_read, s, mem, shift, &o)) {
		if (o.transport || s->failed) {
			r->transport = true;
			fail(r, "download_failed", "download failed");
		} else {
			fail(r, o.oom ? "out_of_memory" : "invalid_image", o.why);
		}
		return;
	}
	r->scale = 1 << o.shift;
	show(o.rgb, o.w, o.h, &f, mem, left, right, r);
	mem->release(mem->ctx, o.rgb);
}

void lc_img_decode(lc_img_read_fn rd, void *ctx, int row, const lc_img_mem_t *mem, size_t budget, uint16_t *left,
		   uint16_t *right, lc_img_result_t *res)
{
	memset(res, 0, sizeof(*res));
	if (row != LC_IMG_CENTER && (row < 0 || row >= LC_EYE_H)) {
		fail(res, "invalid_params", "row is off the screen");
		return;
	}
	budget_t bud = {.mem = mem, .left = budget};
	const lc_img_mem_t bmem = {b_alloc, b_release, &bud};
	mem = &bmem;
	src_t s = {.rd = rd, .ctx = ctx, .mem = mem};
	uint8_t sig[2] = {0, 0};
	int n = live_read(&s, sig, 2);
	if (n < 0) {
		res->transport = true;
		fail(res, "download_failed", "download failed");
		return;
	}
	if (n < 2 || sig[0] != 0xFF || sig[1] != 0xD8) {
		if (n < 2) {
			fail(res, "invalid_image", "the picture is empty");
		} else {
			draw_raw(&s, sig, row, mem, left, right, res);
		}
		res->bytes = s.total;
		return;
	}
	res->format = "jpeg";
	head_t hd;
	const char *why = read_head(&s, &hd);
	if (why) {
		if (s.failed) {
			res->transport = true;
		}
		fail(res, s.failed ? "download_failed" : !strncmp(why, "not enough", 10) ? "out_of_memory" : "invalid_image",
		     why);
	} else {
		res->src_w = hd.i.width;
		res->src_h = hd.i.height;
		res->progressive = hd.progressive;
		/* the decoder reads from SOI: the kept header again, then the stream */
		if (!src_rewind(&s)) {
			fail(res, "invalid_image", "not a valid JPEG");
		} else {
			draw_jpeg(&s, &hd, row, mem, budget, left, right, res);
		}
	}
	mem->release(mem->ctx, s.head);
	res->bytes = s.total;
}
