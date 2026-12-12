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

/*
 * Host checks of pictures on the eyes (core/lc_img.c, lc_jpeg.c), all streamed in small reads as the board's
 * download hands them over: the JPEGs in host/fixtures (fixtures/make.sh: ffmpeg's test patterns, flat colors and
 * gradients with rings and stripes), raw RGB565, the layout rules, the scale each picture decodes at and in how
 * much memory, the decoder's 1/2, 1/4 and 1/8 against its own full decode box-averaged, its full decode against an
 * independent one (ffmpeg's, when run.sh finds ffmpeg; successive approximation included), truncation, a failing
 * stream and the cap on scans.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lc_img.h"
#include "lc_jpeg.h"

static int s_fails;
#define CHECK(c)                                                            \
	do {                                                                \
		if (!(c)) {                                                 \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
			s_fails++;                                          \
		}                                                           \
	} while (0)

static int s_live;
static size_t s_peak, s_now;
static void *t_alloc(void *ctx, size_t n)
{
	(void)ctx;
	size_t *p = malloc(n + sizeof(size_t) * 2);
	if (!p) {
		return NULL;
	}
	*p = n;
	s_live++;
	s_now += n;
	s_peak = s_now > s_peak ? s_now : s_peak;
	return p + 2;
}
static void t_free(void *ctx, void *q)
{
	(void)ctx;
	if (q) {
		size_t *p = (size_t *)q - 2;
		s_now -= *p;
		s_live--;
		free(p);
	}
}
static const lc_img_mem_t s_mem = {t_alloc, t_free, NULL};

/* ---- a stream from memory, in reads of `step` bytes at most (as the download's) ---- */

typedef struct {
	const uint8_t *d;
	size_t n, pos, step, fail_at;   /* fail_at: the read past this many bytes fails (0 never) */
	bool stop;                      /* asked whether to go on (a zero-length read): no */
} mem_rd_t;

static int mem_read(void *ctx, uint8_t *buf, size_t len)
{
	mem_rd_t *m = ctx;
	if (!len) {
		return m->stop ? -1 : 0;
	}
	size_t have = 0;
	while (have < len && m->pos < m->n) {
		if (m->fail_at && m->pos >= m->fail_at) {
			return -1;
		}
		size_t k = m->n - m->pos < len - have ? m->n - m->pos : len - have;
		if (m->step && k > m->step) {
			k = m->step;
		}
		memcpy(buf + have, m->d + m->pos, k);
		m->pos += k;
		have += k;
	}
	return (int)have;
}

static uint8_t *load(const char *dir, const char *name, size_t *len)
{
	char p[512];
	snprintf(p, sizeof(p), "%s/%s", dir, name);
	FILE *f = fopen(p, "rb");
	if (!f) {
		printf("FAIL: no %s\n", p);
		exit(1);
	}
	fseek(f, 0, SEEK_END);
	*len = (size_t)ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *b = malloc(*len);
	if (fread(b, 1, *len, f) != *len) {
		exit(1);
	}
	fclose(f);
	return b;
}

static uint16_t L[LC_EYE_PIXELS], R[LC_EYE_PIXELS];

static lc_img_result_t draw_x(const uint8_t *d, size_t len, int row, size_t budget, size_t step, size_t fail_at)
{
	lc_img_result_t r;
	memset(L, 0x55, sizeof(L));
	memset(R, 0x55, sizeof(R));
	s_peak = s_now = 0;
	mem_rd_t m = {d, len, 0, step, fail_at};
	lc_img_decode(mem_read, &m, row, &s_mem, budget, L, R, &r);
	CHECK(s_live == 0);   /* everything it took is given back */
	return r;
}

static lc_img_result_t draw_b(const uint8_t *d, size_t len, int row, size_t budget)
{
	return draw_x(d, len, row, budget, 1460, 0);
}

static lc_img_result_t draw(const uint8_t *d, size_t len, int row)
{
	return draw_b(d, len, row, 64u * 1024 * 1024);
}

/* A panel pixel (high byte first) as 8-bit RGB. */
static void rgb(uint16_t px, int *r, int *g, int *b)
{
	uint16_t v = (uint16_t)((px >> 8) | (px << 8));
	*r = (v >> 11) << 3;
	*g = ((v >> 5) & 63) << 2;
	*b = (v & 31) << 3;
}

static bool near(uint16_t px, int r, int g, int b)
{
	int pr, pg, pb;
	rgb(px, &pr, &pg, &pb);
	return abs(pr - r) < 40 && abs(pg - g) < 40 && abs(pb - b) < 40;
}

#define AT(eye, x, y) (eye)[(y) * LC_EYE_W + (x)]

static void test_baseline(const char *dir)
{
	size_t n;
	uint8_t *red = load(dir, "red.jpg", &n);
	size_t red_n = n;
	/* 160x160: the same on both eyes, full size; in 1-byte reads too */
	lc_img_result_t r = draw(red, red_n, LC_IMG_CENTER);
	CHECK(r.ok && !r.across && r.width == 160 && r.height == 160 && r.scale == 1 && !strcmp(r.format, "jpeg") &&
	      r.bytes == red_n);
	CHECK(near(AT(L, 80, 80), 255, 0, 0) && near(AT(R, 0, 0), 255, 0, 0) && AT(L, 10, 150) == AT(R, 10, 150));
	r = draw_x(red, red_n, LC_IMG_CENTER, 1u << 26, 1, 0);
	CHECK(r.ok && near(AT(L, 80, 80), 255, 0, 0));
	/* row: from row 100 down, shrunk to the 60 rows left; black above */
	r = draw(red, red_n, 100);
	CHECK(r.ok && r.width == 60 && r.height == 60 && AT(L, 80, 99) == 0 && near(AT(L, 80, 100), 255, 0, 0) &&
	      AT(L, 40, 120) == 0);
	r = draw(red, red_n, 160);
	CHECK(!r.ok && !strcmp(r.code, "invalid_params"));
	/* cut short: refused, never a part picture; a failing stream says so (the caller has the reason) */
	r = draw(red, red_n / 2, LC_IMG_CENTER);
	CHECK(!r.ok && !strcmp(r.code, "invalid_image") && !r.transport);
	r = draw_x(red, red_n, LC_IMG_CENTER, 1u << 26, 512, red_n / 2);
	CHECK(!r.ok && r.transport && !strcmp(r.code, "download_failed"));
	r = draw_x(red, red_n, LC_IMG_CENTER, 1u << 26, 512, 1);
	CHECK(!r.ok && r.transport);

	/* 2:1 spans both eyes: the halves differ */
	uint8_t *wide = load(dir, "wide.jpg", &n);
	r = draw(wide, n, LC_IMG_CENTER);
	CHECK(r.ok && r.across && r.width == 320 && r.height == 160 && r.scale == 1);
	CHECK(memcmp(L, R, sizeof(L)) != 0);
	free(wide);

	/* a 4:3 photo: 1/8 while decoding, 160x120 centered, black bands */
	uint8_t *photo = load(dir, "photo.jpg", &n);
	r = draw(photo, n, LC_IMG_CENTER);
	CHECK(r.ok && !r.across && r.scale == 8 && r.width == 160 && r.height == 120 && r.src_w == 1280 && r.src_h == 960);
	CHECK(AT(L, 80, 10) == 0 && AT(L, 80, 150) == 0 && AT(L, 80, 80) != 0);
	CHECK(s_peak < 200 * 1024);   /* the file is never held whole */
	free(photo);

	/* a banner: across, 1/4 */
	uint8_t *ban = load(dir, "banner.jpg", &n);
	r = draw(ban, n, LC_IMG_CENTER);
	CHECK(r.ok && r.across && r.scale == 4 && r.width == 320 && r.height == 66);
	free(ban);

	/* smaller than the eye: up to fit */
	uint8_t *tiny = load(dir, "tiny.jpg", &n);
	r = draw(tiny, n, LC_IMG_CENTER);
	CHECK(r.ok && r.width == 160 && r.height == 160 && r.scale == 1 && near(AT(L, 5, 5), 255, 255, 255));
	free(tiny);
	free(red);
}

/* Scans with no data (an SOS header, then the next): up to LC_JPEG_MAX_SCANS the picture decodes as before, one more
 * is refused. After the picture's own scan, scans of restart markers alone (a restart interval of one MCU) and, with
 * no restart interval, scans whose data is one restart marker: nothing of them decodes, so the picture stays as its
 * scan drew it. The picture's scan over and over: LC_JPEG_MAX_PASSES passes over its blocks decode, one more is
 * refused. A reader that says stop ends a long decode, everything read or not, as a failed stream. */
static void test_scans(const char *dir)
{
	size_t n, sos = 0;
	uint8_t *red = load(dir, "red.jpg", &n);
	for (size_t i = 2; i + 3 < n && !sos; i++) {
		if (red[i] == 0xFF && red[i + 1] == 0xDA) {
			sos = i;
		}
	}
	CHECK(sos);
	size_t hl = 2 + ((size_t)red[sos + 2] << 8 | red[sos + 3]);
	for (int empty = LC_JPEG_MAX_SCANS - 1; sos && empty <= LC_JPEG_MAX_SCANS; empty++) {
		uint8_t *d = malloc(n + (size_t)empty * hl), *o = d;
		memcpy(o, red, sos);
		o += sos;
		for (int k = 0; k < empty; k++, o += hl) {
			memcpy(o, red + sos, hl);
		}
		memcpy(o, red + sos, n - sos);
		o += n - sos;
		lc_img_result_t r = draw(d, (size_t)(o - d), LC_IMG_CENTER);
		if (empty < LC_JPEG_MAX_SCANS) {
			CHECK(r.ok && near(AT(L, 80, 80), 255, 0, 0));
		} else {
			CHECK(!r.ok && !strcmp(r.code, "invalid_image") && strstr(r.message, "too many scans"));
		}
		free(d);
	}
	if (sos) {
		size_t body = n - 2 - sos;   /* the scan: its header and data, up to EOI */
		static const uint8_t dri1[] = {0xFF, 0xDD, 0x00, 0x04, 0x00, 0x01};
		for (int ri = 0; ri <= 1; ri++) {
			int rst = ri ? 99 : 1;   /* the picture has 100 MCUs */
			uint8_t *d = malloc(n + sizeof(dri1) + (size_t)(LC_JPEG_MAX_SCANS - 1) * (hl + 2 * rst)), *o = d;
			memcpy(o, red, n - 2);
			o += n - 2;
			if (ri) {
				memcpy(o, dri1, sizeof(dri1));
				o += sizeof(dri1);
			}
			for (int k = 0; k < LC_JPEG_MAX_SCANS - 1; k++) {
				memcpy(o, red + sos, hl);
				o += hl;
				for (int j = 0; j < rst; j++) {
					*o++ = 0xFF;
					*o++ = (uint8_t)(0xD0 + j % 8);
				}
			}
			*o++ = 0xFF;
			*o++ = 0xD9;
			lc_img_result_t r = draw(d, (size_t)(o - d), LC_IMG_CENTER);
			CHECK(r.ok && near(AT(L, 80, 80), 255, 0, 0) && near(AT(R, 10, 80), 255, 0, 0));
			free(d);
		}
		for (int k = LC_JPEG_MAX_PASSES; k <= LC_JPEG_MAX_PASSES + 1; k++) {
			uint8_t *d = malloc(n + (size_t)k * body), *o = d;
			memcpy(o, red, sos);
			o += sos;
			for (int j = 0; j < k; j++, o += body) {
				memcpy(o, red + sos, body);
			}
			*o++ = 0xFF;
			*o++ = 0xD9;
			lc_img_result_t r = draw(d, (size_t)(o - d), LC_IMG_CENTER);
			if (k == LC_JPEG_MAX_PASSES) {
				CHECK(r.ok && near(AT(L, 80, 80), 255, 0, 0));
			} else {
				CHECK(!r.ok && !strcmp(r.code, "invalid_image") && strstr(r.message, "too many passes"));
			}
			free(d);
		}
	}
	free(red);
	uint8_t *photo = load(dir, "photo.jpg", &n);   /* 28800 blocks */
	memset(L, 0x55, sizeof(L));
	mem_rd_t m = {photo, n, 0, 0, 0, true};
	lc_img_result_t r;
	lc_img_decode(mem_read, &m, LC_IMG_CENTER, &s_mem, 64u * 1024 * 1024, L, R, &r);
	CHECK(!r.ok && r.transport && !strcmp(r.code, "download_failed") && AT(L, 80, 80) == 0x5555 && s_live == 0);
	free(photo);
}

static void test_routes(const char *dir, const char *fix)
{
	size_t n;
	lc_img_result_t r;
	/* ffmpeg's 4:2:2 (chroma 1x2): 160x160 needs every pixel: full size; with no memory to spare, refused with
	 * nothing taken and the eyes left as they were */
	uint8_t *odd = load(dir, "odd422.jpg", &n);
	r = draw(odd, n, LC_IMG_CENTER);
	CHECK(r.ok && r.scale == 1 && r.width == 160 && r.height == 160);
	r = draw_b(odd, n, LC_IMG_CENTER, 0);
	CHECK(!r.ok && !strcmp(r.code, "out_of_memory") && s_peak == 0 && AT(L, 80, 80) == 0x5555 && AT(R, 0, 0) == 0x5555);
	free(odd);
	/* the same sampling, 1600x1200: 1/8 (baseline AC decoded past) */
	uint8_t *odd_big = load(dir, "odd_big.jpg", &n);
	r = draw(odd_big, n, LC_IMG_CENTER);
	CHECK(r.ok && r.scale == 8 && r.src_w == 1600 && r.src_h == 1200 && r.width == 160 && r.height == 120);
	CHECK(AT(L, 80, 10) == 0 && AT(L, 80, 80) != 0);
	free(odd_big);

	/* progressive 320x160: full size when the budget takes it, the halves red and blue across the eyes */
	uint8_t *pw = load(fix, "prog_wide.jpg", &n);
	r = draw(pw, n, LC_IMG_CENTER);
	CHECK(r.ok && r.progressive && r.scale == 1 && r.across && r.width == 320 && r.height == 160);
	CHECK(near(AT(L, 20, 20), 220, 30, 30) && near(AT(R, 140, 140), 30, 30, 220) && near(AT(L, 150, 80), 255, 255, 255));
	printf("  prog_wide 320x160 progressive: full size, peak %zu bytes\n", s_peak);
	r = draw_b(pw, n, LC_IMG_CENTER, 200 * 1024);   /* not enough for full size: 1/2, 160x80 up, within it */
	CHECK(r.ok && r.scale == 2 && near(AT(L, 20, 20), 220, 30, 30) && near(AT(R, 140, 140), 30, 30, 220));
	CHECK(s_peak <= 200 * 1024);
	printf("  prog_wide 320x160 progressive: 1/2, peak %zu bytes\n", s_peak);
	free(pw);
	/* progressive 1600x800: 1/4 (400x200) is what 320x160 needs, in little memory */
	uint8_t *pb = load(fix, "prog_big.jpg", &n);
	r = draw(pb, n, LC_IMG_CENTER);
	CHECK(r.ok && r.scale == 4 && r.across && r.width == 320 && r.height == 160);
	CHECK(near(AT(L, 20, 20), 220, 30, 30) && near(AT(R, 140, 140), 30, 30, 220) && near(AT(R, 2, 80), 255, 255, 255));
	printf("  prog_big 1600x800 progressive: 1/4, peak %zu bytes\n", s_peak);
	CHECK(s_peak < 800 * 1024);
	r = draw_b(pb, n, LC_IMG_CENTER, 300 * 1024);   /* a small budget: 1/8, within it */
	CHECK(r.ok && r.scale == 8 && s_peak <= 300 * 1024);
	/* cut after its first scans: shown (coarser); cut inside the first: refused */
	r = draw(pb, n / 2, LC_IMG_CENTER);
	CHECK(r.ok);
	size_t sos = 2;
	while (sos + 1 < n && !(pb[sos] == 0xFF && pb[sos + 1] == 0xDA)) {
		sos++;
	}
	r = draw(pb, sos + 40, LC_IMG_CENTER);
	CHECK(!r.ok && !strcmp(r.code, "invalid_image") && strstr(r.message, "ends early"));
	r = draw_x(pb, n, LC_IMG_CENTER, 1u << 26, 700, n / 3);   /* the stream fails: transport */
	CHECK(!r.ok && r.transport);
	free(pb);
	/* progressive 4:4:4 with restart markers every 3 MCU rows: 1/8 */
	uint8_t *prst = load(fix, "prog_rst.jpg", &n);
	r = draw(prst, n, LC_IMG_CENTER);
	CHECK(r.ok && r.scale == 8 && !r.across && r.width == 160 && r.height == 160);
	CHECK(near(AT(L, 20, 140), 220, 30, 30) && near(AT(L, 140, 20), 30, 30, 220) && near(AT(L, 80, 80), 255, 255, 255));
	free(prst);
	/* progressive grayscale 1024x1024: 1/4 */
	uint8_t *pg = load(fix, "prog_gray.jpg", &n);
	r = draw(pg, n, LC_IMG_CENTER);
	CHECK(r.ok && r.scale == 4 && near(AT(L, 20, 80), 60, 60, 60) &&
	      near(AT(L, 140, 20), 200, 200, 200));
	free(pg);
	/* baseline 4:2:2 with restarts every 7 MCUs */
	uint8_t *br = load(fix, "base_rst.jpg", &n);
	r = draw(br, n, LC_IMG_CENTER);
	CHECK(r.ok && r.across && r.scale == 4);
	free(br);
	/* kinds no decoder here takes, by name */
	static const uint8_t arith[] = {0xFF, 0xD8, 0xFF, 0xC9, 0x00, 0x0B, 8, 0, 16, 0, 16, 1, 1, 0x11, 0, 0xFF, 0xD9};
	r = draw(arith, sizeof(arith), LC_IMG_CENTER);
	CHECK(!r.ok && strstr(r.message, "arithmetic"));
	static const uint8_t twelve[] = {0xFF, 0xD8, 0xFF, 0xC1, 0x00, 0x0B, 12, 0, 16, 0, 16, 1, 1, 0x11, 0, 0xFF, 0xD9};
	r = draw(twelve, sizeof(twelve), LC_IMG_CENTER);
	CHECK(!r.ok && strstr(r.message, "12-bit"));
	static const uint8_t noimg[] = {0xFF, 0xD8, 0xFF, 0xD9};
	r = draw(noimg, sizeof(noimg), LC_IMG_CENTER);
	CHECK(!r.ok && !strcmp(r.code, "invalid_image"));
}

/* The mean absolute difference per channel value between a decode at 1/2^shift (w x h) and a full-size picture
 * (fw x fh RGB888) averaged over the same 2^shift squares. */
static double diff(const uint8_t *rgb, int w, int h, int shift, const uint8_t *full, int fw, int fh)
{
	int f = 1 << shift;
	double sum = 0;
	long cnt = 0;
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			for (int ch = 0; ch < 3; ch++) {
				int s = 0, k = 0;
				for (int yy = y * f; yy < (y + 1) * f && yy < fh; yy++) {
					for (int xx = x * f; xx < (x + 1) * f && xx < fw; xx++) {
						s += full[((size_t)yy * fw + xx) * 3 + ch];
						k++;
					}
				}
				if (k) {
					sum += abs(rgb[((size_t)y * w + x) * 3 + ch] - s / k);
					cnt++;
				}
			}
		}
	}
	return cnt ? sum / cnt : 1e9;
}

static bool decode(const uint8_t *d, size_t n, int shift, lc_jpeg_out_t *o)
{
	mem_rd_t m = {d, n, 0, 997, 0};
	if (lc_jpeg_decode(mem_read, &m, &s_mem, shift, o) || o->shift != shift) {
		printf("FAIL decode at 1/%d: %s\n", 1 << shift, o->why ? o->why : "another scale");
		s_fails++;
		t_free(NULL, o->rgb);
		return false;
	}
	return true;
}

/* ref: a directory with each file's full decode by another decoder (<name>.rgb, RGB888), or NULL. */
static void test_quality(const char *dir, const char *fix, const char *ref)
{
	/* odd422.jpg, ffmpeg's testsrc2 at 160x160, has detail at the output's own scale: only its 1/2 compares, and a
	 * box average of that detail differs more from the scaled IDCT's low-pass */
	static const struct {
		const char *dir_is_fix, *name;
		int shifts;
		double max;
	} files[] = {{"fix", "prog_detail.jpg", 3, 6.0}, {"fix", "prog_detail444.jpg", 3, 6.0}, {"dir", "odd_big.jpg", 3, 6.0},
		     {"dir", "odd422.jpg", 1, 8.0},      {"dir", "photo.jpg", 3, 6.0},           {"fix", "base_rst.jpg", 3, 6.0}};
	for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
		size_t n;
		uint8_t *d = load(files[i].dir_is_fix[0] == 'f' ? fix : dir, files[i].name, &n);
		lc_jpeg_out_t full;
		if (!decode(d, n, 0, &full)) {
			free(d);
			continue;
		}
		if (ref) {
			char p[512];
			snprintf(p, sizeof(p), "%s/%s.rgb", ref, files[i].name);
			FILE *f = fopen(p, "rb");
			size_t want = (size_t)full.w * full.h * 3;
			uint8_t *other = malloc(want);
			if (!f || fread(other, 1, want, f) != want) {
				printf("FAIL: no full decode of %s in %s\n", files[i].name, ref);
				s_fails++;
			} else {
				double e = diff(full.rgb, full.w, full.h, 0, other, full.w, full.h);
				printf("  %-18s 1/1 %4dx%-4d mean difference from ffmpeg's decode: %.2f\n", files[i].name, full.w,
				       full.h, e);
				CHECK(e < 6.0);
			}
			if (f) {
				fclose(f);
			}
			free(other);
		}
		for (int shift = 1; shift <= files[i].shifts; shift++) {
			lc_jpeg_out_t o;
			if (decode(d, n, shift, &o)) {
				double e = diff(o.rgb, o.w, o.h, shift, full.rgb, full.w, full.h);
				printf("  %-18s 1/%d %4dx%-4d mean difference from its full decode averaged: %.2f\n", files[i].name,
				       1 << shift, o.w, o.h, e);
				CHECK(e < files[i].max);
				t_free(NULL, o.rgb);
			}
		}
		t_free(NULL, full.rgb);
		free(d);
	}
	if (!ref) {
		printf("  (no ffmpeg: the comparison with an independent decoder is skipped)\n");
	}
	/* the decoder steps down itself when the memory isn't there */
	lc_jpeg_info_t info = {.width = 640, .height = 480, .comps = 3, .blocks = 80 * 60 + 2 * 40 * 30};
	CHECK(lc_jpeg_need(&info, true, 0) > lc_jpeg_need(&info, true, 1) &&
	      lc_jpeg_need(&info, true, 1) > lc_jpeg_need(&info, true, 2) &&
	      lc_jpeg_need(&info, true, 2) > lc_jpeg_need(&info, true, 3));
	printf("  prog_detail 640x480 progressive needs %zu / %zu / %zu / %zu bytes at 1/1 / 1/2 / 1/4 / 1/8\n",
	       lc_jpeg_need(&info, true, 0), lc_jpeg_need(&info, true, 1), lc_jpeg_need(&info, true, 2),
	       lc_jpeg_need(&info, true, 3));
}

static void test_raw(void)
{
	/* raw RGB565: 160x160 on both eyes */
	static uint8_t raw[2 * LC_EYE_PIXELS * 2 + 10];
	for (int i = 0; i < LC_EYE_PIXELS; i++) {
		raw[2 * i] = 0x07;   /* green, high byte first */
		raw[2 * i + 1] = 0xE0;
	}
	lc_img_result_t r = draw(raw, LC_EYE_PIXELS * 2, LC_IMG_CENTER);
	CHECK(r.ok && !r.across && !strcmp(r.format, "rgb565") && near(AT(L, 3, 3), 0, 255, 0) &&
	      near(AT(R, 159, 159), 0, 255, 0));
	/* rows 320 wide from row 5: the left half on the left eye */
	memset(raw, 0, sizeof(raw));
	for (int y = 0; y < 10; y++) {
		for (int x = 0; x < 320; x++) {
			raw[(y * 320 + x) * 2] = x < 160 ? 0xF8 : 0x00;   /* red | blue */
			raw[(y * 320 + x) * 2 + 1] = x < 160 ? 0x00 : 0x1F;
		}
	}
	r = draw(raw, 640 * 10, 5);
	CHECK(r.ok && r.across && r.width == 320 && r.height == 10 && AT(L, 50, 4) == 0 && near(AT(L, 50, 5), 255, 0, 0) &&
	      near(AT(R, 50, 14), 0, 0, 255) && AT(R, 50, 15) == 0);
	r = draw(raw, 640 * 10, 155);
	CHECK(!r.ok && !strcmp(r.message, "image runs past the last row"));
	r = draw(raw, 1000, LC_IMG_CENTER);
	CHECK(!r.ok && !strcmp(r.code, "invalid_image"));
	r = draw(raw, sizeof(raw), LC_IMG_CENTER);   /* more than two eyes' worth */
	CHECK(!r.ok);
	r = draw(raw, 0, LC_IMG_CENTER);
	CHECK(!r.ok);
	r = draw_x(raw, 640 * 10, LC_IMG_CENTER, 1u << 26, 100, 200);   /* the read fails */
	CHECK(!r.ok && r.transport && !strcmp(r.code, "download_failed"));
	r = draw_b(raw, 640 * 10, 5, 50 * 1024);   /* raw takes its buffers from the budget too */
	CHECK(!r.ok && !strcmp(r.code, "out_of_memory") && s_peak == 0);
}

int main(int argc, char **argv)
{
	const char *fix = argc > 1 ? argv[1] : "fixtures", *ref = argc > 2 ? argv[2] : NULL;
	test_baseline(fix);
	test_scans(fix);
	test_routes(fix, fix);
	test_quality(fix, fix, ref);
	test_raw();
	printf("test_img: %s\n", s_fails ? "FAILED" : "ok");
	return s_fails ? 1 : 0;
}
