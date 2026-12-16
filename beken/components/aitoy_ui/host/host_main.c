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
 * Host renderer: the firmware's own scene and drawing code on Linux.
 * Writes every state as the two eyes a person facing the board sees, a few
 * frames of each animation, contact sheets, and runs the behavior checks.
 *
 *   aitoy_ui_host OUTDIR          renders and checks (exit 1 on a failed check)
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <zlib.h>

#include "ait_gfx.h"
#include "ait_scene.h"
#include "aitoy_keys.h"

/* ---- PNG ------------------------------------------------------------------ */

static void put32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)(v >> 24);
	p[1] = (unsigned char)(v >> 16);
	p[2] = (unsigned char)(v >> 8);
	p[3] = (unsigned char)v;
}

static void chunk(FILE *f, const char *type, const unsigned char *data, uint32_t len)
{
	unsigned char hdr[8];
	uLong crc = crc32(0L, (const Bytef *)type, 4);

	put32(hdr, len);
	memcpy(hdr + 4, type, 4);
	fwrite(hdr, 1, 8, f);
	if (len) {
		fwrite(data, 1, len, f);
		crc = crc32(crc, data, len);
	}
	put32(hdr, (uint32_t)crc);
	fwrite(hdr, 1, 4, f);
}

/* rgb: w*h*3 bytes */
static int png_write(const char *path, int w, int h, const unsigned char *rgb)
{
	static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
	size_t raw_len = (size_t)(w * 3 + 1) * h;
	unsigned char *raw = malloc(raw_len), ihdr[13];
	uLongf zlen = compressBound(raw_len);
	unsigned char *z = malloc(zlen);
	FILE *f = fopen(path, "wb");

	if (!raw || !z || !f) {
		fprintf(stderr, "png: can't write %s\n", path);
		exit(2);
	}
	for (int y = 0; y < h; y++) {
		raw[(size_t)y * (w * 3 + 1)] = 0;
		memcpy(&raw[(size_t)y * (w * 3 + 1) + 1], &rgb[(size_t)y * w * 3], (size_t)w * 3);
	}
	compress2(z, &zlen, raw, raw_len, 9);
	put32(ihdr, (uint32_t)w);
	put32(ihdr + 4, (uint32_t)h);
	ihdr[8] = 8;
	ihdr[9] = 2;
	ihdr[10] = ihdr[11] = ihdr[12] = 0;
	fwrite(sig, 1, 8, f);
	chunk(f, "IHDR", ihdr, 13);
	chunk(f, "IDAT", z, (uint32_t)zlen);
	chunk(f, "IEND", NULL, 0);
	fclose(f);
	free(raw);
	free(z);
	return 0;
}

/* ---- the face as a person sees it --------------------------------------- */

/* Panel centers sit ~1.7 panel diameters apart, as on the board. */
#define GAP      112
#define MARGIN   20
#define FACE_W   (MARGIN * 2 + AIT_W * 2 + GAP)
#define FACE_H   (MARGIN * 2 + AIT_H)
#define BOARD    0x1A1C20

typedef struct {
	int w, h;
	unsigned char *px;
} image_t;

static image_t img_new(int w, int h, uint32_t bg)
{
	image_t im = { w, h, malloc((size_t)w * h * 3) };

	for (int i = 0; i < w * h; i++) {
		im.px[i * 3] = (unsigned char)(bg >> 16);
		im.px[i * 3 + 1] = (unsigned char)(bg >> 8);
		im.px[i * 3 + 2] = (unsigned char)bg;
	}
	return im;
}

static void img_put(image_t *im, int x, int y, int r, int g, int b)
{
	if (x < 0 || y < 0 || x >= im->w || y >= im->h) {
		return;
	}
	unsigned char *p = &im->px[((size_t)y * im->w + x) * 3];
	p[0] = (unsigned char)r;
	p[1] = (unsigned char)g;
	p[2] = (unsigned char)b;
}

/* A panel's pixels inside its circle, the bezel around it. */
static void blit_panel(image_t *im, int ox, int oy, const uint16_t *fb)
{
	for (int y = -3; y < AIT_H + 3; y++) {
		for (int x = -3; x < AIT_W + 3; x++) {
			float dx = x + 0.5f - 80.f, dy = y + 0.5f - 80.f, d = sqrtf(dx * dx + dy * dy);
			if (d > 82.5f) {
				continue;
			}
			if (d > 80.f || x < 0 || y < 0 || x >= AIT_W || y >= AIT_H) {
				img_put(im, ox + x, oy + y, 8, 8, 10);
				continue;
			}
			uint16_t c = ait_px_load(fb[y * AIT_W + x]);
			int r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
			img_put(im, ox + x, oy + y, (r * 527 + 23) >> 6, (g * 259 + 33) >> 6, (b * 527 + 23) >> 6);
		}
	}
}

static uint16_t fbs[AIT_PANELS][AIT_W * AIT_H];

static void render_face(image_t *im, int ox, int oy)
{
	for (int p = 0; p < AIT_PANELS; p++) {
		ait_scene_draw(p, fbs[p]);
		blit_panel(im, ox + MARGIN + p * (AIT_W + GAP), oy + MARGIN, fbs[p]);
	}
}

/* Labels on the sheets, with the firmware's own font. */
static const ait_glyph *glyph(const ait_font *f, uint32_t cp)
{
	for (int i = 0; i < f->count; i++) {
		if (f->glyphs[i].cp == cp) {
			return &f->glyphs[i];
		}
	}
	return NULL;
}

static void label(image_t *im, int x, int y, const char *s, uint32_t color)
{
	const ait_font *f = &ait_font_m12;
	int base = y + f->caps;

	for (; *s; s++) {
		const ait_glyph *g = glyph(f, (unsigned char)*s);
		if (!g) {
			continue;
		}
		for (int j = 0; j < g->h; j++) {
			for (int i = 0; i < g->w; i++) {
				int k = j * g->w + i;
				int a = (k & 1) ? (f->bits[g->off + (k >> 1)] & 15) : (f->bits[g->off + (k >> 1)] >> 4);
				if (!a) {
					continue;
				}
				int px = x + g->x + i, py = base + g->y + j;
				if (px < 0 || py < 0 || px >= im->w || py >= im->h) {
					continue;
				}
				unsigned char *p = &im->px[((size_t)py * im->w + px) * 3];
				for (int c = 0; c < 3; c++) {
					int fg = (color >> (16 - 8 * c)) & 255;
					p[c] = (unsigned char)((fg * a + p[c] * (15 - a)) / 15);
				}
			}
		}
		x += g->adv;
	}
}

/* ---- driving the scene ---------------------------------------------------- */

static uint32_t now_ms;
static int fails;

#define CHECK(cond, ...) do { if (!(cond)) { fails++; printf("FAIL "); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* Steps the scene to t, drawing what changed (as the UI task does). Returns
 * the panels redrawn. */
static int run_to(uint32_t t)
{
	int redrawn = 0;

	while (now_ms <= t) {
		uint32_t next;
		int mask = ait_scene_step(now_ms, &next);
		for (int p = 0; p < AIT_PANELS; p++) {
			if (mask & (1 << p)) {
				ait_scene_draw(p, fbs[p]);
				ait_scene_drawn(p);
				redrawn |= 1 << p;
			}
		}
		if (now_ms == t) {
			break;
		}
		/* as the board's task: sleep to the next frame or event */
		uint32_t n = next == AIT_NEVER || (int32_t)(next - t) > 0 ? t : next;
		now_ms = n > now_ms ? n : now_ms + 1;
	}
	return redrawn;
}

static void fresh(void)
{
	now_ms = 1000;
	ait_scene_init(now_ms);
	ait_scene_set_name("AIT1-3F2A9C");
	ait_scene_set_link(true, true, now_ms);
	ait_scene_set_battery(76, false);
	run_to(now_ms + 2000);  /* boot ends and the face settles */
}

static void go(aitoy_ui_state_t st)
{
	ait_scene_set_state(st, now_ms);
}

/* ---- keys check ------------------------------------------------------------ */

static aitoy_key_info_t kev[64];
static int nkev;

static void key_cb(const aitoy_key_info_t *info, void *arg)
{
	(void)arg;
	if (nkev < 64) {
		kev[nkev++] = *info;
	}
}

static void key_run(uint32_t *t, uint32_t until, uint8_t raw)
{
	for (; *t < until; *t += 5) {
		ait_keys_core_sample(*t, raw);
	}
}

static void check_keys(void)
{
	uint32_t t = 100;

	ait_keys_core_init(key_cb, NULL);
	/* a bouncy tap of S2: one down, one up, no hold */
	nkev = 0;
	for (int i = 0; i < 4; i++) {
		ait_keys_core_sample(t, i & 1 ? 0 : 2);
		t += 5;
	}
	key_run(&t, t + 120, 2);
	for (int i = 0; i < 3; i++) {
		ait_keys_core_sample(t, i & 1 ? 2 : 0);
		t += 5;
	}
	key_run(&t, t + 100, 0);
	CHECK(nkev == 2 && kev[0].event == AITOY_KEY_DOWN && kev[1].event == AITOY_KEY_UP && kev[0].key == AITOY_KEY_S2,
	      "keys: bouncy tap gave %d events", nkev);
	CHECK(nkev == 2 && kev[1].held_ms >= 110 && kev[1].held_ms <= 150, "keys: tap held %u ms",
	      nkev == 2 ? kev[1].held_ms : 0);
	CHECK(ait_keys_core_idle(), "keys: not idle after release");

	/* a talk hold: the 250 ms mark, then up */
	nkev = 0;
	uint32_t t0 = t;
	key_run(&t, t + 400, 2);
	key_run(&t, t + 60, 0);
	CHECK(nkev == 3 && kev[1].event == AITOY_KEY_HOLD && kev[1].held_ms == 250, "keys: talk hold events %d", nkev);
	CHECK(nkev >= 1 && kev[0].t_ms == t0, "keys: down time %u, pressed at %u (pre-roll from key-down)",
	      kev[0].t_ms, t0);

	/* a release ends the hold at its first sample: a talk tap of 240 ms gives no 250 ms mark (nothing to
	 * push-to-talk), and S1 let go at 9995 ms, bouncing, gives no 10 s mark (no pairing reset) and no new press */
	nkev = 0;
	t0 = t;
	key_run(&t, t + 240, 2);
	key_run(&t, t + 60, 0);
	CHECK(nkev == 2 && kev[1].event == AITOY_KEY_UP && kev[1].t_ms == t0 + 240 && kev[1].held_ms == 240,
	      "keys: talk tap of 240 ms gave %d events", nkev);
	nkev = 0;
	t0 = t;
	key_run(&t, t + 9995, 1);
	ait_keys_core_sample(t, 0);
	ait_keys_core_sample(t + 5, 1);
	ait_keys_core_sample(t + 10, 0);
	t += 15;
	key_run(&t, t + 60, 0);
	CHECK(nkev == 5 && kev[3].event == AITOY_KEY_HOLD && kev[3].held_ms == 3000 && kev[4].event == AITOY_KEY_UP &&
		      kev[4].t_ms == t0 + 9995 && kev[4].held_ms == 9995,
	      "keys: S1 let go at 9995 ms gave %d events (last %d, held %u)", nkev, nkev ? (int)kev[nkev - 1].event : -1,
	      nkev ? kev[nkev - 1].held_ms : 0);
	CHECK(ait_keys_core_idle(), "keys: not idle after a bouncing release");

	/* a contact drop under the debounce while held ends nothing: one sample open in a talk hold, three in an S1 hold
	 * (no UP, no new DOWN, the marks go on), and a mark due during the drop comes once the key is down again */
	nkev = 0;
	t0 = t;
	key_run(&t, t + 400, 2);
	key_run(&t, t + 5, 0);
	key_run(&t, t + 400, 2);
	key_run(&t, t + 60, 0);
	CHECK(nkev == 4 && kev[0].event == AITOY_KEY_DOWN && kev[1].held_ms == 250 && kev[2].held_ms == 600 &&
		      kev[3].event == AITOY_KEY_UP && kev[3].held_ms == 805,
	      "keys: a 5 ms drop in a talk hold gave %d events", nkev);
	nkev = 0;
	t0 = t;
	key_run(&t, t + 2990, 1);
	key_run(&t, t + 15, 0);
	key_run(&t, t + 500, 1);
	key_run(&t, t + 60, 0);
	CHECK(nkev == 5 && kev[3].event == AITOY_KEY_HOLD && kev[3].held_ms == 3000 && kev[3].t_ms == t0 + 3000 &&
		      kev[4].event == AITOY_KEY_UP && kev[4].held_ms == 3505,
	      "keys: a 15 ms drop across S1's 3 s mark gave %d events", nkev);

	/* a key held from before a prompt: drops under the debounce after the prompt showed give no DOWN dated after it
	 * (the prompt counts only a press that began after it); a real release and press does */
	nkev = 0;
	t0 = t;
	key_run(&t, t + 1000, 4);
	uint32_t prompt = t;
	for (int i = 0; i < 4; i++) {
		key_run(&t, t + 10, 0);
		key_run(&t, t + 200, 4);
	}
	int late = 0;
	for (int i = 0; i < nkev; i++) {
		late += kev[i].event == AITOY_KEY_DOWN && kev[i].t_ms >= prompt;
	}
	CHECK(late == 0 && kev[0].event == AITOY_KEY_DOWN && kev[0].t_ms == t0,
	      "keys: drops in a held S3 gave %d presses after the prompt", late);
	key_run(&t, t + 30, 0);
	key_run(&t, t + 60, 4);
	key_run(&t, t + 60, 0);
	CHECK(nkev >= 2 && kev[nkev - 2].event == AITOY_KEY_DOWN && kev[nkev - 2].t_ms >= prompt,
	      "keys: a real release and press after the prompt gave no DOWN");

	/* S1 + S3 together for 3.2 s: marks on both, the mask shows the chord */
	nkev = 0;
	key_run(&t, t + 3200, 1 | 4);
	int chord = 0, marks3000 = 0;
	for (int i = 0; i < nkev; i++) {
		if (kev[i].down_mask == 5) {
			chord = 1;
		}
		if (kev[i].event == AITOY_KEY_HOLD && kev[i].held_ms == 3000) {
			marks3000++;
		}
	}
	key_run(&t, t + 60, 0);
	CHECK(chord && marks3000 == 2, "keys: chord %d, 3 s marks %d", chord, marks3000);

	/* stuck: one STUCK event at 60 s */
	nkev = 0;
	key_run(&t, t + 61000, 1);
	int stuck = 0;
	for (int i = 0; i < nkev; i++) {
		stuck += kev[i].event == AITOY_KEY_STUCK;
	}
	key_run(&t, t + 60, 0);
	CHECK(stuck == 1, "keys: stuck events %d", stuck);
	printf("keys: debounce, hold marks, chord and stuck checked\n");
}

/* A press's up_ms (the pairing prompt's evidence, mg_bk_setup_press): the last sample before the press that saw the
 * key settled up (up at every sample for the debounce, none a gap apart), whatever the samples' delays, with the
 * prompt reaching the lit eyes at 5000. */
static int last_down_of(aitoy_key_t k)
{
	for (int i = nkev - 1; i >= 0; i--) {
		if (kev[i].event == AITOY_KEY_DOWN && kev[i].key == k) {
			return i;
		}
	}
	return -1;
}

static int last_down(void)
{
	return last_down_of(AITOY_KEY_S3);
}

#define UP_MS(d) (unsigned long long)((d) >= 0 ? kev[d].up_ms : 0)
#define UP_FROM(d) (unsigned long long)((d) >= 0 ? kev[d].up_from_ms : 0)

static void check_keys_prompt(void)
{
	const uint32_t shown = 5000;
	uint32_t t;
	int d;

	/* idle wake: the key task settled S3 up at 1000 and waited; with no sample since, a press from idle first sampled
	 * at 5300 carries 1000 (not taken); after the prompt's own samples (aitoy_keys_observe: the poller goes on until
	 * every key up has settled, 5001 to 5021), it carries 5021 (taken) */
	ait_keys_core_init(key_cb, NULL);
	t = 980;
	key_run(&t, 1005, 0);
	CHECK(ait_keys_core_idle(), "keys: not idle once settled up");
	t = 5300;
	nkev = 0;
	key_run(&t, 5330, 4);
	d = last_down();
	CHECK(d >= 0 && kev[d].up_ms == 1000 && kev[d].t_ms == 5300, "keys: a press from idle: up_ms %llu", UP_MS(d));
	key_run(&t, t + 60, 0);
	ait_keys_core_init(key_cb, NULL);
	t = 980;
	key_run(&t, 1005, 0);
	ait_keys_core_observe(shown);   /* the prompt's request: the poller runs until it is applied and the keys settle */
	CHECK(!ait_keys_core_idle(), "keys: idle with the prompt's request waiting");
	ait_keys_core_sample(shown + 1, 0);   /* the prompt's first sample, after a gap: nothing settled yet */
	CHECK(!ait_keys_core_idle(), "keys: idle after one sample past a gap");
	t = shown + 6;
	while (!ait_keys_core_idle() && t < shown + 100) {
		ait_keys_core_sample(t, 0);
		t += 5;
	}
	CHECK(t == shown + 26, "keys: the prompt's samples ended at %u", t - 5);
	t = 5300;
	nkev = 0;
	key_run(&t, 5330, 4);
	d = last_down();
	CHECK(d >= 0 && kev[d].up_ms == shown + 21 && kev[d].up_from_ms == shown + 1,
	      "keys: a press after the prompt's samples: up_from_ms %llu, up_ms %llu", UP_FROM(d), UP_MS(d));
	key_run(&t, t + 60, 0);

	/* a bounce at the prompt: S3's contact closed just before it, unsampled; the prompt's first sample (5001) reads it
	 * open in a bounce, the next (5006) closed: one up sample past a gap settles nothing, so the press carries 1000
	 * (not taken). The same samples come from a press 3 ms after the prompt: swallowed too (press again). */
	ait_keys_core_init(key_cb, NULL);
	t = 980;
	key_run(&t, 1005, 0);
	ait_keys_core_observe(shown);
	ait_keys_core_sample(shown + 1, 0);
	t = shown + 6;
	nkev = 0;
	key_run(&t, shown + 40, 4);
	d = last_down();
	CHECK(nkev == 1 && d == 0 && kev[0].t_ms == shown + 6 && kev[0].up_ms == 1000,
	      "keys: a bounce at the prompt: %d events, down %u, up_ms %llu", nkev, d >= 0 ? kev[d].t_ms : 0, UP_MS(d));
	key_run(&t, t + 60, 0);

	/* the same with the poller already running (S2 held since 4800, S3 settled up, samples every 5 ms): the prompt's
	 * request reaches the debouncer before its first sample after the prompt (5001). S3's contact closed at 4998,
	 * unsampled, reads open at 5001 in a bounce and closed from 5006: its up run restarts at 5001, so the press
	 * carries 4995 (not taken). Pressed 19 ms after the prompt (up at 5001 to 5016, down from 5021): still within a
	 * debounce of samples after it, 4995 (swallowed); 21 ms after (up to 5021, down from 5026): 5021 (taken). */
	const uint8_t s2 = 2, s3 = 4;
	const uint32_t s3_down[] = { 5006, 5021, 5026 };
	const uint32_t s3_up_ms[] = { 4995, 4995, 5021 };
	const uint32_t s3_up_from[] = { 4800, 4800, 5001 };
	for (int i = 0; i < 3; i++) {
		ait_keys_core_init(key_cb, NULL);
		t = 4800;
		key_run(&t, 5000, s2);
		ait_keys_core_observe(shown);
		t = shown + 1;
		nkev = 0;
		key_run(&t, s3_down[i], s2);
		key_run(&t, s3_down[i] + 40, s2 | s3);
		d = last_down_of(AITOY_KEY_S3);
		CHECK(d >= 0 && kev[d].t_ms == s3_down[i] && kev[d].up_ms == s3_up_ms[i] && kev[d].up_from_ms == s3_up_from[i],
		      "keys: S2 held, S3 down at %u: down %u, up_ms %llu (want %u), up_from_ms %llu (want %u)", s3_down[i],
		      d >= 0 ? kev[d].t_ms : 0, UP_MS(d), s3_up_ms[i], UP_FROM(d), s3_up_from[i]);
		key_run(&t, t + 60, 0);
	}
	/* the prompt's request reaching the keys after the check before a sample and before that sample: with S2 held,
	 * S3 is read open at 5001 in the bounce of a press begun at 4998, its run from 4800 going on, the request comes in
	 * at the next sample, and S3 is closed from 5006. The press's run began at 4800, before the prompt (not taken),
	 * though its last sample (5001) is after it. */
	ait_keys_core_init(key_cb, NULL);
	t = 4800;
	key_run(&t, 5000, s2);
	ait_keys_core_sample(shown + 1, s2);
	ait_keys_core_observe(shown);
	t = shown + 6;
	nkev = 0;
	key_run(&t, shown + 40, s2 | s3);
	d = last_down_of(AITOY_KEY_S3);
	CHECK(d >= 0 && kev[d].up_from_ms == 4800 && kev[d].up_ms == shown + 1,
	      "keys: a request after the sample's check: up_from_ms %llu, up_ms %llu", UP_FROM(d), UP_MS(d));
	key_run(&t, t + 60, 0);
	/* a sample in the prompt's own millisecond isn't after it: the restart waits for the next (5005), so S3 up at 5000
	 * to 5020 and down from 5025 carries 5000 (not taken) */
	ait_keys_core_init(key_cb, NULL);
	t = 4800;
	key_run(&t, 5000, s2);
	ait_keys_core_observe(shown);
	nkev = 0;
	key_run(&t, 5025, s2);
	key_run(&t, 5065, s2 | s3);
	d = last_down_of(AITOY_KEY_S3);
	CHECK(d >= 0 && kev[d].up_ms == shown, "keys: S2 held, a sample at the prompt's millisecond: up_ms %llu", UP_MS(d));
	key_run(&t, t + 60, 0);

	/* a bounce across the prompt: first touched at 4995, open at 5001 (a bounce, not a settled up), closed again from
	 * 5006: one press, dated 4995, last settled up at 4990 */
	ait_keys_core_init(key_cb, NULL);
	t = 4970;
	key_run(&t, 4995, 0);
	ait_keys_core_sample(4995, 4);
	ait_keys_core_sample(5001, 0);
	t = 5006;
	nkev = 0;
	key_run(&t, 5040, 4);
	d = last_down();
	CHECK(nkev == 1 && d == 0 && kev[0].t_ms == 4995 && kev[0].up_ms == 4990,
	      "keys: a bounce across the prompt: %d events, down %u, up_ms %llu", nkev, d >= 0 ? kev[d].t_ms : 0, UP_MS(d));
	key_run(&t, t + 60, 0);
	/* the same contact open the debounce: nothing, settled up then, and a press after it is a press of its own */
	ait_keys_core_init(key_cb, NULL);
	t = 4970;
	key_run(&t, 4995, 0);
	ait_keys_core_sample(4995, 4);
	t = 5000;
	nkev = 0;
	key_run(&t, 5025, 0);
	key_run(&t, 5060, 4);
	d = last_down();
	CHECK(nkev == 1 && d == 0 && kev[0].t_ms == 5025 && kev[0].up_ms == 5020,
	      "keys: a glitch, then a press: %d events, down %u, up_ms %llu", nkev, d >= 0 ? kev[d].t_ms : 0, UP_MS(d));
	key_run(&t, t + 60, 0);

	/* a key held before the prompt: no new press, and once released and pressed again, up_ms is its release's settled
	 * up */
	ait_keys_core_init(key_cb, NULL);
	t = 4005;
	nkev = 0;
	key_run(&t, 5100, 4);
	key_run(&t, 5150, 0);   /* released at 5100, settled up at 5120 */
	key_run(&t, 5200, 4);
	d = last_down();
	CHECK(d >= 1 && kev[d].t_ms == 5150 && kev[d].up_ms == 5145, "keys: held, released, pressed again: up_ms %llu",
	      UP_MS(d));
	key_run(&t, t + 60, 0);

	/* the 64-bit clock: a key never seen up carries 0 (never after a prompt); one settled up 2^32 + 1000 ms after
	 * boot carries that, not its low 32 bits, and a press dated on the 32-bit clock past its wrap keeps it */
	ait_keys_core_init(key_cb, NULL);
	t = 100;
	nkev = 0;
	key_run(&t, 130, 4);
	d = last_down();
	CHECK(d >= 0 && kev[d].up_ms == 0, "keys: never seen up: up_ms %llu", UP_MS(d));
	key_run(&t, t + 60, 0);
	const uint64_t wrap = 1ull << 32;
	ait_keys_core_init(key_cb, NULL);
	for (uint64_t at = wrap + 980; at <= wrap + 1000; at += 5) {
		ait_keys_core_sample(at, 0);
	}
	nkev = 0;
	for (uint64_t at = wrap + 1005; at < wrap + 1035; at += 5) {
		ait_keys_core_sample(at, 4);
	}
	d = last_down();
	CHECK(d >= 0 && kev[d].up_ms == wrap + 1000 && kev[d].t_ms == 1005, "keys: past the 32-bit wrap: up_ms %llu, down %u",
	      UP_MS(d), d >= 0 ? kev[d].t_ms : 0);
	/* a prompt while S2 is stuck (the poller looks every 200 ms): its request stops the slow looks until it is applied
	 * at a sample after the prompt and the keys up have settled. S3 pressed later carries a settled up after the
	 * prompt. */
	ait_keys_core_init(key_cb, NULL);
	t = 100;
	key_run(&t, 100 + AITOY_KEY_STUCK_MS + 20, s2);
	CHECK(ait_keys_core_stuck(), "keys: S2 not stuck after 60 s");
	uint32_t sp = t + 400;   /* the prompt, two slow looks on */
	ait_keys_core_sample(sp - 200, s2);
	t = sp - 195;
	while (!ait_keys_core_stuck() && t < sp) {
		ait_keys_core_sample(t, s2);
		t += 5;
	}
	CHECK(ait_keys_core_stuck(), "keys: stuck mode didn't settle S1 and S3");
	ait_keys_core_observe(sp);
	CHECK(!ait_keys_core_stuck() && !ait_keys_core_idle(), "keys: stuck or idle with the prompt's request waiting");
	t = sp + 5;
	while (!ait_keys_core_stuck() && t < sp + 100) {
		ait_keys_core_sample(t, s2);
		t += 5;
	}
	CHECK(t == sp + 30, "keys: the prompt's samples in stuck mode ended at %u (want %u)", t - 5, sp + 25);
	nkev = 0;
	t = sp + 300;
	key_run(&t, sp + 340, s2 | s3);
	d = last_down_of(AITOY_KEY_S3);
	CHECK(d >= 0 && kev[d].up_ms == sp + 25 && kev[d].up_from_ms == sp + 5,
	      "keys: S3 pressed with S2 stuck: up_from_ms %llu, up_ms %llu (want %u to %u)", UP_FROM(d), UP_MS(d), sp + 5,
	      sp + 25);
	key_run(&t, t + 60, 0);
	/* a request whose time is far behind the keys' clock (2^31 ms and more) is applied at the next sample, on the
	 * 64-bit clock: no wait for a 32-bit time to come round */
	ait_keys_core_init(key_cb, NULL);
	for (uint64_t at = wrap / 2 + 4980; at <= wrap / 2 + 5005; at += 5) {
		ait_keys_core_sample(at, 0);
	}
	ait_keys_core_observe(5000);
	uint64_t at = wrap / 2 + 5010;
	while (!ait_keys_core_idle() && at < wrap / 2 + 5100) {
		ait_keys_core_sample(at, 0);
		at += 5;
	}
	CHECK(ait_keys_core_idle() && at == wrap / 2 + 5035, "keys: a request 2^31 ms behind: settled by %llu",
	      (unsigned long long)(at - 5));
	/* a full-cycle idle gap: S3 settled up at 1000, then no sample for 2^32 ms; the first one after reads it open (a
	 * bounce of a press begun in the gap), the next closed: the gap restarts its up run, so the press carries 1000 */
	ait_keys_core_init(key_cb, NULL);
	t = 980;
	key_run(&t, 1005, 0);
	ait_keys_core_sample(wrap + 1001, 0);
	CHECK(!ait_keys_core_idle(), "keys: idle after one sample 2^32 ms on");
	nkev = 0;
	for (uint64_t at = wrap + 1006; at < wrap + 1040; at += 5) {
		ait_keys_core_sample(at, 4);
	}
	d = last_down();
	CHECK(d >= 0 && kev[d].up_ms == 1000, "keys: a press after a full-cycle gap: up_ms %llu", UP_MS(d));
	printf("keys: a press's last settled-up run (idle wake, the prompt's samples, a bounce at and across the prompt with "
	       "and without another key down, a late prompt request, a held key, a stuck key, the 64-bit clock, a full-cycle "
	       "gap) checked\n");
}

/* ---- the checks ------------------------------------------------------------ */

/* The camera indicator's green pixels around its spot on fb. */
static int cam_green(const uint16_t *fb)
{
	int cx = (int)(159.f - ait_dot_cx), cy = (int)ait_dot_cy, green = 0;

	for (int y = cy - 12; y <= cy + 12; y++) {
		for (int x = cx - 12; x <= cx + 12; x++) {
			green += ait_px_load(fb[y * AIT_W + x]) == AIT_CAM_COLOR;
		}
	}
	return green;
}

static uint16_t dot_center(const uint16_t *fb)
{
	return ait_px_load(fb[(int)ait_dot_cy * AIT_W + (int)ait_dot_cx]);
}

/* The mic dot and the camera indicator show on every face while they are due: every state (a closed face
 * included), captions, hold rings, prompts; a closed face goes dark only once neither is due. */
static void check_indicators(void)
{
	int faces = 0;

	for (int st = 0; st < AITOY_UI_STATE_COUNT; st++) {
		for (int extra = 0; extra < 4; extra++) {
			fresh();
			go((aitoy_ui_state_t)st);
			if (extra == 1) {
				ait_scene_caption("Updating 42%", 0, now_ms);
			} else if (extra == 2) {
				ait_scene_set_hold(AITOY_UI_HOLD_POWER_OFF, 1000, 3000, now_ms);
			} else if (extra == 3) {
				ait_scene_set_warning("Installing, don't remove", 3000, now_ms);
			}
			ait_scene_set_mic(true, now_ms);
			ait_scene_set_camera(true, now_ms);
			run_to(now_ms + 1500);
			uint16_t c = dot_center(fbs[AIT_DOT_PANEL]);
			int g = cam_green(fbs[AIT_CAM_PANEL]);
			CHECK(c == AIT_DOT_COLOR, "indicators: %s (%d): mic dot center 0x%04X", ait_state_name(st), extra, c);
			CHECK(g > 150, "indicators: %s (%d): %d camera indicator pixels", ait_state_name(st), extra, g);
			CHECK(!ait_scene_wants_dark(), "indicators: %s (%d): dark while they are due", ait_state_name(st),
			      extra);
			faces++;
		}
	}
	/* a closed face goes dark once neither is due */
	ait_scene_set_mic(false, now_ms);
	ait_scene_set_camera(false, now_ms);
	go(AITOY_UI_OFF);
	run_to(now_ms + 1500);
	CHECK(ait_scene_wants_dark(), "indicators: off not dark after they ended");
	ait_scene_set_camera(true, now_ms);
	CHECK(!ait_scene_wants_dark(), "indicators: dark with the camera on");
	run_to(now_ms + 50);
	CHECK(cam_green(fbs[AIT_CAM_PANEL]) > 150, "indicators: camera indicator missing on the dark face");
	ait_scene_set_camera(false, now_ms);
	/* over any picture (the orientation pattern) */
	ait_scene_set_mic(true, now_ms);
	ait_scene_set_camera(true, now_ms);
	ait_scene_step(now_ms, NULL);
	for (int p = 0; p < AIT_PANELS; p++) {
		for (int i = 0; i < AIT_W * AIT_H; i++) {
			fbs[p][i] = ait_px_store(0x07E0);
		}
		ait_scene_draw_indicators(p, fbs[p]);
	}
	CHECK(dot_center(fbs[AIT_DOT_PANEL]) == AIT_DOT_COLOR && cam_green(fbs[AIT_CAM_PANEL]) > 150,
	      "indicators: missing over an outside picture");
	ait_scene_set_mic(false, now_ms);
	ait_scene_set_camera(false, now_ms);
	printf("indicators: mic dot and camera indicator on %d faces, dark faces included\n", faces);
}

/* The scene half of the gate on a pairing press and a destructive hold (the board's track() reads these): the prompt
 * counts as shown only once both panels drew it; a ring a prompt or a warning covers, from before its first frame on,
 * is spent until its gesture ends; a warning owns the screen and the prompt waits under it. */
static void check_gate(void)
{
	int cases = 0;

	for (int st = 0; st < AITOY_UI_STATE_COUNT; st++) {
		for (int extra = 0; extra < 3; extra++) {
			fresh();
			go((aitoy_ui_state_t)st);
			if (extra == 1) {
				ait_scene_caption("Try again", 0, now_ms);
			} else if (extra == 2) {
				ait_scene_set_hold(AITOY_UI_HOLD_RESET_PAIRING, 3000, 10000, now_ms);
			}
			run_to(now_ms + 300);
			ait_scene_set_prompt(true, now_ms);
			CHECK(!ait_scene_shown_prompt(), "gate: %s (%d): prompt shown before a frame of it", ait_state_name(st),
			      extra);
			ait_scene_step(now_ms, NULL);
			ait_scene_drawn(0);
			CHECK(!ait_scene_shown_prompt(), "gate: %s (%d): prompt shown on one panel", ait_state_name(st), extra);
			ait_scene_drawn(1);
			CHECK(ait_scene_shown_prompt(), "gate: %s (%d): prompt not shown on both panels", ait_state_name(st),
			      extra);
			CHECK(ait_scene_shown_hold() == AITOY_UI_HOLD_NONE, "gate: %s (%d): a ring over the prompt",
			      ait_state_name(st), extra);
			CHECK(ait_scene_hold_spent() == (extra == 2), "gate: %s (%d): the covered ring not spent",
			      ait_state_name(st), extra);
			ait_scene_lost(1);
			CHECK(!ait_scene_shown_prompt(), "gate: %s (%d): prompt shown after a failed frame", ait_state_name(st),
			      extra);
			run_to(now_ms + 50);
			ait_scene_invalidate();
			CHECK(!ait_scene_shown_prompt(), "gate: %s (%d): prompt shown after an invalidate", ait_state_name(st),
			      extra);
			cases++;
		}
	}
	/* covered before its first frame, uncovered: the gesture's ring never comes back, a new gesture's does */
	fresh();
	ait_scene_set_hold(AITOY_UI_HOLD_RESET_PAIRING, 3000, 10000, now_ms);
	ait_scene_set_prompt(true, now_ms);
	run_to(now_ms + 100);
	ait_scene_set_prompt(false, now_ms);
	ait_scene_set_hold(AITOY_UI_HOLD_RESET_PAIRING, 9000, 10000, now_ms);
	run_to(now_ms + 300);
	CHECK(ait_scene_hold_spent() && ait_scene_shown_hold() == AITOY_UI_HOLD_NONE,
	      "gate: a ring covered before its first frame came back");
	ait_scene_set_hold(AITOY_UI_HOLD_NONE, 0, 0, now_ms);
	ait_scene_set_hold(AITOY_UI_HOLD_RESET_PAIRING, 3000, 10000, now_ms);
	run_to(now_ms + 100);
	CHECK(!ait_scene_hold_spent() && ait_scene_shown_hold() == AITOY_UI_HOLD_RESET_PAIRING,
	      "gate: a new gesture's ring didn't show");
	/* the power chord's ring starting under a prompt that leaves before its time */
	ait_scene_set_hold(AITOY_UI_HOLD_NONE, 0, 0, now_ms);
	ait_scene_set_prompt(true, now_ms);
	ait_scene_set_hold(AITOY_UI_HOLD_POWER_OFF, 600, 3000, now_ms);
	ait_scene_set_prompt(false, now_ms);
	ait_scene_set_hold(AITOY_UI_HOLD_POWER_OFF, 1500, 3000, now_ms);
	run_to(now_ms + 300);
	CHECK(ait_scene_hold_spent() && ait_scene_shown_hold() == AITOY_UI_HOLD_NONE,
	      "gate: a ring started under a prompt showed");
	/* a warning owns the screen: the prompt under it isn't shown, a ring is spent; the prompt shows once it ends */
	fresh();
	ait_scene_set_prompt(true, now_ms);
	run_to(now_ms + 100);
	CHECK(ait_scene_shown_prompt(), "gate: prompt not shown");
	ait_scene_set_warning("Installing, don't remove", 3000, now_ms);
	ait_scene_set_hold(AITOY_UI_HOLD_POWER_OFF, 600, 3000, now_ms);
	run_to(now_ms + 1000);
	CHECK(!ait_scene_shown_prompt() && ait_scene_shown_hold() == AITOY_UI_HOLD_NONE && ait_scene_hold_spent(),
	      "gate: the prompt or a ring over the warning");
	CHECK(ait_scene_warning_up(), "gate: the warning ended early");
	run_to(now_ms + 2500);
	CHECK(!ait_scene_warning_up() && ait_scene_shown_prompt(), "gate: the prompt didn't come back after the warning");
	/* an indicator's change draws its panel again and leaves what the panels show: the prompt and the ring stay */
	ait_scene_set_prompt(false, now_ms);
	ait_scene_set_hold(AITOY_UI_HOLD_NONE, 0, 0, now_ms);
	ait_scene_set_hold(AITOY_UI_HOLD_RESET_PAIRING, 3000, 10000, now_ms);
	run_to(now_ms + 100);
	for (int on = 0; on < 2; on++) {
		if (on) {
			ait_scene_set_prompt(true, now_ms);
			run_to(now_ms + 100);
		}
		ait_scene_redraw(AIT_DOT_PANEL);
		ait_scene_redraw(AIT_CAM_PANEL);
		CHECK(on ? ait_scene_shown_prompt() : ait_scene_shown_hold() == AITOY_UI_HOLD_RESET_PAIRING,
		      "gate: a redraw hid the %s", on ? "prompt" : "ring");
		CHECK(run_to(now_ms) == 3 && run_to(now_ms + 1) == 0, "gate: a redraw didn't draw its panels once");
	}
	printf("gate: the prompt and ring checks on %d faces, a covered ring, the warning, a redraw\n", cases);
}

/* ---- animation frames and sheets ----------------------------------------- */

typedef struct {
	const char *title;
	aitoy_ui_state_t st;
	int setup;          /* 0 set up + linked, 1 not set up, 2 set up, no link */
	int level;          /* -1: none */
	uint32_t at[6];     /* ms after the change */
	const char *extra;  /* "mic", "caption", "bounce", "hold" */
} anim_t;

static const anim_t anims[] = {
	{ "boot (eyes open, blink)", AITOY_UI_BOOT, 0, -1, { 0, 150, 300, 450, 960, 1300 }, NULL },
	{ "idle blink", AITOY_UI_IDLE, 0, -1, { 1050, 1130, 1170, 1200, 1240, 1300 }, NULL },
	{ "idle glance", AITOY_UI_IDLE, 0, -1, { 2150, 2260, 2400, 3400, 3560, 3700 }, NULL },
	{ "listening (level 0, 30, 60, 100, mic dot)", AITOY_UI_LISTENING, 0, 0, { 0, 120, 240, 400, 600, 900 }, "mic" },
	{ "thinking", AITOY_UI_THINKING, 0, -1, { 0, 250, 800, 1600, 2400, 3200 }, NULL },
	{ "speaking (level pulses)", AITOY_UI_SPEAKING, 0, 0, { 0, 100, 200, 300, 400, 500 }, NULL },
	{ "finished (happy squint)", AITOY_UI_FINISHED, 0, -1, { 0, 110, 250, 450, 800, 1700 }, NULL },
	{ "error (worried shake)", AITOY_UI_ERROR, 0, -1, { 0, 60, 140, 260, 600, 2100 }, "caption" },
	{ "not set up", AITOY_UI_NOT_SET_UP, 1, -1, { 0, 300, 2300, 2700, 3200, 4500 }, NULL },
	{ "connecting (looking around)", AITOY_UI_CONNECTING, 2, -1, { 0, 1550, 1800, 3900, 7000, 9000 }, NULL },
	{ "tap bounce", AITOY_UI_IDLE, 0, -1, { 0, 100, 250, 500, 900, 1450 }, "bounce" },
	{ "hold to power off (the ring fills over 3 s by itself)", AITOY_UI_IDLE, 0, -1, { 0, 1, 2, 3, 4, 5 }, "hold" },
	{ "pair prompt, paired", AITOY_UI_PAIR_CONFIRM, 1, -1, { 0, 1, 2, 3, 4, 5 }, "pair" },
};

static void render_anims(const char *dir)
{
	const int scale_div = 2;     /* sheet tiles at half size */
	int tw = FACE_W / scale_div, th = FACE_H / scale_div;
	int n = sizeof(anims) / sizeof(anims[0]);
	int rowh = th + 22;
	image_t sheet = img_new(MARGIN + 6 * (tw + 8), 30 + n * rowh, 0x0C0C0E);
	char path[512];

	label(&sheet, MARGIN, 8, "AIT1 eyes: animation frames (left to right in time), host render of the firmware code", 0xF2EFFF);
	for (int a = 0; a < n; a++) {
		const anim_t *A = &anims[a];
		fresh();
		if (A->setup == 1) {
			ait_scene_set_link(false, false, now_ms);
		} else if (A->setup == 2) {
			ait_scene_set_link(false, true, now_ms);
		}
		if (A->st == AITOY_UI_BOOT) {
			now_ms = 1000;
			ait_scene_init(now_ms);
			ait_scene_set_name("AIT1-3F2A9C");
			ait_scene_set_link(true, true, now_ms);
			ait_scene_set_battery(76, false);
		} else if (strcmp(A->extra ? A->extra : "", "pair") == 0) {
			/* the prompt comes up in the frame loop */
		} else {
			go(A->st);
		}
		if (A->level >= 0) {
			ait_scene_set_level(A->level, now_ms);
		}
		if (A->extra && !strcmp(A->extra, "mic")) {
			ait_scene_set_mic(true, now_ms);
		}
		if (A->extra && !strcmp(A->extra, "caption")) {
			ait_scene_caption("Try again", 0, now_ms);
		}
		if (A->extra && !strcmp(A->extra, "bounce")) {
			run_to(now_ms + 300);
			ait_scene_bounce(now_ms);
		}
		uint32_t t0 = now_ms;
		label(&sheet, MARGIN, 30 + a * rowh + 2, A->title, 0xB8B2D6);
		for (int f = 0; f < 6; f++) {
			if (A->extra && !strcmp(A->extra, "hold")) {
				if (f == 0) {
					ait_scene_set_hold(AITOY_UI_HOLD_POWER_OFF, 0, 3000, now_ms);
				}
				run_to(t0 + 600u * f);
			} else if (A->extra && !strcmp(A->extra, "pair")) {
				if (f == 0) {
					go(AITOY_UI_PAIR_CONFIRM);
				}
				if (f == 3) {
					go(AITOY_UI_PAIRED);
				}
				run_to(now_ms + 120);
			} else {
				if (A->level >= 0) {
					static const int lv[6] = { 0, 30, 60, 100, 40, 80 };
					ait_scene_set_level(A->st == AITOY_UI_SPEAKING ? lv[(f * 5) % 6] : lv[f], now_ms);
				}
				run_to(t0 + A->at[f]);
			}
			image_t im = img_new(FACE_W, FACE_H, BOARD);
			render_face(&im, 0, 0);
			snprintf(path, sizeof(path), "%s/anim_%02d_%d.png", dir, a, f);
			png_write(path, im.w, im.h, im.px);
			/* half size into the sheet (box filter) */
			int ox = MARGIN + f * (tw + 8), oy = 30 + a * rowh + 18;
			for (int y = 0; y < th; y++) {
				for (int x = 0; x < tw; x++) {
					int acc[3] = { 0, 0, 0 };
					for (int j = 0; j < 2; j++) {
						for (int i = 0; i < 2; i++) {
							unsigned char *p = &im.px[((size_t)(y * 2 + j) * im.w + x * 2 + i) * 3];
							acc[0] += p[0];
							acc[1] += p[1];
							acc[2] += p[2];
						}
					}
					img_put(&sheet, ox + x, oy + y, acc[0] / 4, acc[1] / 4, acc[2] / 4);
				}
			}
			free(im.px);
		}
	}
	snprintf(path, sizeof(path), "%s/animations.png", dir);
	png_write(path, sheet.w, sheet.h, sheet.px);
	free(sheet.px);
}

/* Every state, full size, labeled: the contact sheet. */
static void render_contact(const char *dir)
{
	struct {
		const char *title;
		aitoy_ui_state_t st;
		int setup;
		const char *extra;
	} rows[] = {
		{ "boot", AITOY_UI_BOOT, 0, NULL },
		{ "not set up", AITOY_UI_NOT_SET_UP, 1, NULL },
		{ "pair prompt", AITOY_UI_PAIR_CONFIRM, 1, NULL },
		{ "paired", AITOY_UI_PAIRED, 1, NULL },
		{ "connecting", AITOY_UI_CONNECTING, 2, NULL },
		{ "idle", AITOY_UI_IDLE, 0, NULL },
		{ "listening + mic dot", AITOY_UI_LISTENING, 0, "mic" },
		{ "thinking", AITOY_UI_THINKING, 0, NULL },
		{ "speaking", AITOY_UI_SPEAKING, 0, "level" },
		{ "finished", AITOY_UI_FINISHED, 0, NULL },
		{ "error + caption", AITOY_UI_ERROR, 0, "caption" },
		{ "battery low", AITOY_UI_IDLE, 0, "lowbatt" },
		{ "off (closing)", AITOY_UI_OFF, 0, "mid" },
		{ "hold to power off", AITOY_UI_IDLE, 0, "hold" },
		{ "hold to reset pairing", AITOY_UI_IDLE, 0, "reset" },
		{ "caption: Open Muse app", AITOY_UI_IDLE, 0, "open" },
		{ "muted, charging", AITOY_UI_IDLE, 0, "muted" },
		{ "firmware update", AITOY_UI_IDLE, 0, "update" },
		{ "update: installing", AITOY_UI_IDLE, 0, "install" },
		{ "update: restarting", AITOY_UI_IDLE, 0, "restart" },
		{ "Wi-Fi joined, no phone", AITOY_UI_CONNECTING, 2, "wifi" },
		{ "Wi-Fi joined, weak (-80 dBm)", AITOY_UI_CONNECTING, 2, "wifiweak" },
		{ "Wi-Fi, phone linked: Bluetooth", AITOY_UI_IDLE, 0, "wifi" },
		{ "camera indicator", AITOY_UI_IDLE, 0, "camera" },
		{ "mic dot + camera over a caption", AITOY_UI_IDLE, 0, "both" },
		{ "off, mic on: the dot stays", AITOY_UI_OFF, 0, "offmic" },
	};
	int n = sizeof(rows) / sizeof(rows[0]), cols = 3;
	int cw = FACE_W + 10, ch = FACE_H + 24;
	image_t sheet = img_new(10 + cols * cw, 34 + ((n + cols - 1) / cols) * ch, 0x0C0C0E);
	char path[512];

	label(&sheet, 12, 10, "AIT1 eyes UI: every state as a person facing the board sees it (host render of the firmware code)",
	      0xF2EFFF);
	for (int i = 0; i < n; i++) {
		fresh();
		if (rows[i].setup == 1) {
			ait_scene_set_link(false, false, now_ms);
		} else if (rows[i].setup == 2) {
			ait_scene_set_link(false, true, now_ms);
		}
		const char *x = rows[i].extra ? rows[i].extra : "";
		if (rows[i].st == AITOY_UI_BOOT) {
			now_ms = 1000;
			ait_scene_init(now_ms);
			ait_scene_set_battery(76, false);
			run_to(now_ms + 300);
		} else {
			go(rows[i].st);
		}
		if (!strcmp(x, "mic")) {
			ait_scene_set_mic(true, now_ms);
			ait_scene_set_level(60, now_ms);
		}
		if (!strcmp(x, "level")) {
			ait_scene_set_level(80, now_ms);
		}
		if (!strcmp(x, "caption")) {
			ait_scene_caption("Try again", 0, now_ms);
		}
		if (!strcmp(x, "open")) {
			ait_scene_caption("Open Muse app", 0, now_ms);
		}
		if (!strcmp(x, "update")) {
			ait_scene_caption("Updating 42%", 0, now_ms);
		}
		if (!strcmp(x, "install")) {
			ait_scene_set_warning("Installing, don't remove", 3000, now_ms);
		}
		if (!strcmp(x, "restart")) {
			ait_scene_set_warning("Restarting", 60000, now_ms);
		}
		if (!strcmp(x, "lowbatt")) {
			ait_scene_set_battery(9, false);
		}
		if (!strcmp(x, "hold")) {
			ait_scene_set_hold(AITOY_UI_HOLD_POWER_OFF, 1450, 3000, now_ms);
		}
		if (!strcmp(x, "reset")) {
			ait_scene_set_hold(AITOY_UI_HOLD_RESET_PAIRING, 2800, 7000, now_ms);
		}
		if (!strcmp(x, "muted")) {
			ait_scene_set_volume(0);
			ait_scene_set_battery(54, true);
		}
		if (!strcmp(x, "wifi") || !strcmp(x, "wifiweak")) {
			ait_scene_set_wifi(2, x[4] ? -80 : -52);
			ait_scene_set_battery(76, false);
		}
		if (!strcmp(x, "camera") || !strcmp(x, "both")) {
			ait_scene_set_camera(true, now_ms);
		}
		if (!strcmp(x, "both")) {
			ait_scene_set_mic(true, now_ms);
			ait_scene_caption("Open Muse app", 0, now_ms);
		}
		if (!strcmp(x, "offmic")) {
			ait_scene_set_mic(true, now_ms);
			run_to(now_ms + 1000);
		}
		if (rows[i].st != AITOY_UI_BOOT) {
			run_to(now_ms + (!strcmp(x, "mid") ? 190 : rows[i].st == AITOY_UI_FINISHED ? 450 : 500));
		}
		int ox = 10 + (i % cols) * cw, oy = 34 + (i / cols) * ch;
		label(&sheet, ox + 4, oy + 2, rows[i].title, 0xB8B2D6);
		image_t im = img_new(FACE_W, FACE_H, BOARD);
		render_face(&im, 0, 0);
		for (int y = 0; y < FACE_H; y++) {
			memcpy(&sheet.px[((size_t)(oy + 20 + y) * sheet.w + ox) * 3], &im.px[(size_t)y * FACE_W * 3],
			       (size_t)FACE_W * 3);
		}
		free(im.px);
	}
	snprintf(path, sizeof(path), "%s/contact_sheet.png", dir);
	png_write(path, sheet.w, sheet.h, sheet.px);
	free(sheet.px);
	printf("contact sheet: %s\n", path);
}

int main(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: %s OUTDIR\n", argv[0]);
		return 2;
	}
	const char *dir = argv[1];
	mkdir(dir, 0755);

	check_keys();
	check_keys_prompt();
	check_indicators();
	check_gate();
	render_anims(dir);
	render_contact(dir);
	printf(fails ? "%d check(s) FAILED\n" : "all checks passed\n", fails);
	return fails ? 1 : 0;
}
