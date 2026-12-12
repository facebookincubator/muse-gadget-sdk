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

#include <math.h>
#include <string.h>
#include "ait_gfx.h"

static uint16_t *fb;

void ait_gfx_target(uint16_t *p)
{
	fb = p;
}

uint16_t *ait_gfx_fb(void)
{
	return fb;
}

uint16_t ait_blend(uint16_t bg, uint16_t fg, int a)
{
	if (a <= 0) {
		return bg;
	}
	if (a >= 255) {
		return fg;
	}
	uint32_t rb_bg = ((bg & 0xF81F) | ((uint32_t)(bg & 0x07E0) << 16));
	uint32_t rb_fg = ((fg & 0xF81F) | ((uint32_t)(fg & 0x07E0) << 16));
	uint32_t k = (uint32_t)(a + 4) >> 3;    /* 0..32 */
	uint32_t m = ((rb_fg * k + rb_bg * (32 - k)) >> 5) & 0x07E0F81F;
	return (uint16_t)(m | (m >> 16));
}

static inline void plot(int x, int y, uint16_t c, int a)
{
	if ((unsigned)x >= AIT_W || (unsigned)y >= AIT_H || a <= 0) {
		return;
	}
	uint16_t *p = &fb[y * AIT_W + x];
	*p = a >= 255 ? ait_px_store(c) : ait_px_store(ait_blend(ait_px_load(*p), c, a));
}

void ait_clear(uint16_t c)
{
	uint16_t v = ait_px_store(c);

	if (v == 0) {
		memset(fb, 0, AIT_W * AIT_H * 2);
		return;
	}
	for (int i = 0; i < AIT_W * AIT_H; i++) {
		fb[i] = v;
	}
}

void ait_fill(int x, int y, int w, int h, uint16_t c)
{
	int x1 = x + w, y1 = y + h;
	uint16_t v = ait_px_store(c);

	x = x < 0 ? 0 : x;
	y = y < 0 ? 0 : y;
	x1 = x1 > AIT_W ? AIT_W : x1;
	y1 = y1 > AIT_H ? AIT_H : y1;
	for (int r = y; r < y1; r++) {
		for (int i = x; i < x1; i++) {
			fb[r * AIT_W + i] = v;
		}
	}
}

static inline int cov255(float c)
{
	if (c <= 0.f) {
		return 0;
	}
	if (c >= 1.f) {
		return 255;
	}
	return (int)(c * 255.f + 0.5f);
}

static inline float clampf01(float v)
{
	return v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
}

static void bbox(float cx, float cy, float rx, float ry, int *x0, int *y0, int *x1, int *y1)
{
	*x0 = (int)floorf(cx - rx - 1.f);
	*y0 = (int)floorf(cy - ry - 1.f);
	*x1 = (int)ceilf(cx + rx + 1.f);
	*y1 = (int)ceilf(cy + ry + 1.f);
	*x0 = *x0 < 0 ? 0 : *x0;
	*y0 = *y0 < 0 ? 0 : *y0;
	*x1 = *x1 > AIT_W - 1 ? AIT_W - 1 : *x1;
	*y1 = *y1 > AIT_H - 1 ? AIT_H - 1 : *y1;
}

void ait_disc(float cx, float cy, float r, uint16_t c)
{
	int x0, y0, x1, y1;

	bbox(cx, cy, r, r, &x0, &y0, &x1, &y1);
	for (int y = y0; y <= y1; y++) {
		float dy = y + 0.5f - cy;
		for (int x = x0; x <= x1; x++) {
			float dx = x + 0.5f - cx;
			plot(x, y, c, cov255(r - sqrtf(dx * dx + dy * dy) + 0.5f));
		}
	}
}

static void ring_part(float cx, float cy, float ro, float thick, float frac, uint16_t c)
{
	int x0, y0, x1, y1;
	float ri = ro - thick, lim = frac * 6.2831853f;

	bbox(cx, cy, ro, ro, &x0, &y0, &x1, &y1);
	for (int y = y0; y <= y1; y++) {
		float dy = y + 0.5f - cy;
		for (int x = x0; x <= x1; x++) {
			float dx = x + 0.5f - cx, d = sqrtf(dx * dx + dy * dy);
			float a = ro - d + 0.5f, b = d - ri + 0.5f;
			int k = cov255(a < b ? a : b);
			if (!k) {
				continue;
			}
			if (frac < 1.f) {
				float ang = atan2f(dx, -dy);
				if (ang < 0.f) {
					ang += 6.2831853f;
				}
				if (ang > lim) {
					continue;
				}
			}
			plot(x, y, c, k);
		}
	}
}

void ait_ring(float cx, float cy, float r_out, float thick, uint16_t c)
{
	ring_part(cx, cy, r_out, thick, 1.f, c);
}

void ait_arc(float cx, float cy, float r_out, float thick, float frac, uint16_t c)
{
	if (frac > 0.f) {
		ring_part(cx, cy, r_out, thick, frac > 1.f ? 1.f : frac, c);
	}
}

/* Signed distance from (px, py) to the eye's rounded rectangle (negative inside). */
static float rrect_sd(const ait_eye_shape *e, float r, float px, float py)
{
	float qx = fabsf(px - e->cx) - (e->w * 0.5f - r);
	float qy = fabsf(py - e->cy) - (e->h * 0.5f - r);
	float ox = qx > 0.f ? qx : 0.f, oy = qy > 0.f ? qy : 0.f;
	float out = (ox > 0.f && oy > 0.f) ? sqrtf(ox * ox + oy * oy) : (ox > oy ? ox : oy);
	float in = qx > qy ? qx : qy;

	return out + (in < 0.f ? in : 0.f) - r;
}

void ait_eye(const ait_eye_shape *e, uint16_t c)
{
	float r = e->r, hw = e->w * 0.5f, hh = e->h * 0.5f;
	float nt = 1.f / sqrtf(1.f + e->top_k * e->top_k), nb = 1.f / sqrtf(1.f + e->bot_k * e->bot_k);
	int x0, y0, x1, y1;

	if (r > hw) {
		r = hw;
	}
	if (r > hh) {
		r = hh;
	}
	bbox(e->cx, e->cy, hw, hh, &x0, &y0, &x1, &y1);
	for (int y = y0; y <= y1; y++) {
		float py = y + 0.5f;
		float dy = fabsf(py - e->cy);
		/* the row's half width at its center, for the solid run between the edges */
		float half = hw;
		if (dy > hh - r) {
			float t = dy - (hh - r);
			half = t < r ? (hw - r) + sqrtf(r * r - t * t) : -1.f;
		}
		int solid = dy < hh - 1.f;
		for (int x = x0; x <= x1; x++) {
			float px = x + 0.5f, cv;
			float dx = fabsf(px - e->cx);
			if (solid && dx < half - 1.f) {
				cv = 1.f;
			} else {
				cv = 0.5f - rrect_sd(e, r, px, py);
				if (cv <= 0.f) {
					continue;
				}
			}
			float lt = 0.5f - (e->top_y + e->top_k * (px - e->cx) - py) * nt;
			float lb = 0.5f - (py - (e->bot_y + e->bot_k * (px - e->cx))) * nb;
			cv = lt < cv ? lt : cv;
			cv = lb < cv ? lb : cv;
			plot(x, y, c, cov255(cv));
		}
	}
}

void ait_happy_eye(float cx, float cy, float r, float thick, uint16_t c)
{
	float r2 = r + 1.f, cy2 = cy + thick;
	int x0, y0, x1, y1;

	bbox(cx, cy, r, r, &x0, &y0, &x1, &y1);
	for (int y = y0; y <= y1; y++) {
		float dy = y + 0.5f - cy, dy2 = y + 0.5f - cy2;
		for (int x = x0; x <= x1; x++) {
			float dx = x + 0.5f - cx;
			float a = clampf01(r - sqrtf(dx * dx + dy * dy) + 0.5f);
			if (a <= 0.f) {
				continue;
			}
			float b = clampf01(r2 - sqrtf(dx * dx + dy2 * dy2) + 0.5f);
			plot(x, y, c, cov255(a * (1.f - b)));
		}
	}
}

void ait_mask(int x, int y, int w, int h, const uint8_t *bits, uint16_t c)
{
	for (int py = 0; py < h; py++) {
		int i = py * w;
		for (int px = 0; px < w; px++, i++) {
			int a = (i & 1) ? (bits[i >> 1] & 15) : (bits[i >> 1] >> 4);
			if (a) {
				plot(x + px, y + py, c, a * 17);
			}
		}
	}
}

void ait_icon_draw(const ait_icon *ic, int x, int y, uint16_t c)
{
	ait_mask(x, y, ic->w, ic->h, ic->bits, c);
}

static inline int mask_at(const ait_icon *ic, int x, int y)
{
	if (x < 0 || y < 0 || x >= ic->w || y >= ic->h) {
		return 0;
	}
	int i = y * ic->w + x;
	return (i & 1) ? (ic->bits[i >> 1] & 15) : (ic->bits[i >> 1] >> 4);
}

void ait_icon_scaled(const ait_icon *ic, float cx, float cy, float k, uint16_t c)
{
	float ow = ic->w * k, oh = ic->h * k;
	float ox0 = cx - ow * 0.5f, oy0 = cy - oh * 0.5f;
	int x0 = (int)floorf(ox0), y0 = (int)floorf(oy0);
	int x1 = (int)ceilf(ox0 + ow), y1 = (int)ceilf(oy0 + oh);
	float inv = 1.f / k;

	for (int y = y0; y < y1; y++) {
		/* the source rows this pixel covers, as a box filter */
		float sy0 = (y - oy0) * inv, sy1 = (y + 1 - oy0) * inv;
		for (int x = x0; x < x1; x++) {
			float sx0 = (x - ox0) * inv, sx1 = (x + 1 - ox0) * inv;
			float sum = 0.f, area = 0.f;
			for (int sy = (int)floorf(sy0); sy < (int)ceilf(sy1); sy++) {
				float hy = (sy + 1 < sy1 ? sy + 1 : sy1) - (sy > sy0 ? sy : sy0);
				for (int sx = (int)floorf(sx0); sx < (int)ceilf(sx1); sx++) {
					float wx = (sx + 1 < sx1 ? sx + 1 : sx1) - (sx > sx0 ? sx : sx0);
					sum += mask_at(ic, sx, sy) * wx * hy;
					area += wx * hy;
				}
			}
			if (area > 0.f && sum > 0.f) {
				plot(x, y, c, (int)(sum / area * 17.f + 0.5f));
			}
		}
	}
}

/* ---- text ---------------------------------------------------------------- */

static uint32_t utf8_next(const char **ps)
{
	const unsigned char *s = (const unsigned char *)*ps;
	uint32_t c = *s++;

	if (c >= 0xF0 && (s[0] & 0xC0) == 0x80 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
		c = ((c & 7) << 18) | ((s[0] & 63) << 12) | ((s[1] & 63) << 6) | (s[2] & 63);
		s += 3;
	} else if (c >= 0xE0 && (s[0] & 0xC0) == 0x80 && (s[1] & 0xC0) == 0x80) {
		c = ((c & 15) << 12) | ((s[0] & 63) << 6) | (s[1] & 63);
		s += 2;
	} else if (c >= 0xC0 && (s[0] & 0xC0) == 0x80) {
		c = ((c & 31) << 6) | (s[0] & 63);
		s += 1;
	}
	*ps = (const char *)s;
	return c;
}

static const ait_glyph *find_glyph(const ait_font *f, uint32_t cp)
{
	int lo = 0, hi = f->count - 1;

	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (f->glyphs[mid].cp == cp) {
			return &f->glyphs[mid];
		}
		if (f->glyphs[mid].cp < cp) {
			lo = mid + 1;
		} else {
			hi = mid - 1;
		}
	}
	return 0;
}

/* Missing glyphs fold to ASCII look-alikes; anything else is dropped. */
static const ait_glyph *glyph_for(const ait_font *f, uint32_t cp)
{
	static const char l1[] = "AAAAAAACEEEEIIIIDNOOOOO*OUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty";
	const ait_glyph *g = find_glyph(f, cp);

	if (g) {
		return g;
	}
	if (cp >= 0xC0 && cp <= 0xFF && l1[cp - 0xC0] != '*' && l1[cp - 0xC0] != '/') {
		return find_glyph(f, (unsigned char)l1[cp - 0xC0]);
	}
	switch (cp) {
	case 0x2018: case 0x2019: case 0x201A: case 0x2032: return find_glyph(f, '\'');
	case 0x201C: case 0x201D: case 0x201E: case 0x2033: return find_glyph(f, '"');
	case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2015: case 0x2212: return find_glyph(f, '-');
	case 0x2026: return find_glyph(f, '.');
	case 0x00A0: case 0x2002: case 0x2003: case 0x2009: case 0x202F: return find_glyph(f, ' ');
	default: return 0;
	}
}

int ait_text_width(const ait_font *f, const char *s)
{
	int w = 0;

	while (*s) {
		const ait_glyph *g = glyph_for(f, utf8_next(&s));
		if (g) {
			w += g->adv;
		}
	}
	return w;
}

int ait_text(const ait_font *f, int x, int y, const char *s, uint16_t c)
{
	int base = y + f->caps;

	while (*s) {
		const ait_glyph *g = glyph_for(f, utf8_next(&s));
		if (!g) {
			continue;
		}
		if (g->w) {
			ait_mask(x + g->x, base + g->y, g->w, g->h, f->bits + g->off, c);
		}
		x += g->adv;
	}
	return x;
}

void ait_text_center(const ait_font *f, int cx, int y, const char *s, uint16_t c)
{
	ait_text(f, cx - ait_text_width(f, s) / 2, y, s, c);
}

int ait_room(int top, int h, int inset)
{
	float R = AIT_W * 0.5f - inset, c = AIT_H * 0.5f;
	float d0 = fabsf(top - c), d1 = fabsf(top + h - c);
	float d = d0 > d1 ? d0 : d1;

	if (d >= R) {
		return 0;
	}
	return (int)(2.f * sqrtf(R * R - d * d));
}
