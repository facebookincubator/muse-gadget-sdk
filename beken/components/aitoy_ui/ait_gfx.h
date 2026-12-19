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
 * A small RGB565 renderer for one 160x160 round panel: anti-aliased discs,
 * rings, rounded rectangles with lids (the eyes), text and icon masks.
 * Plain C with no SDK headers, so the same code draws on the board and in the
 * host renderer.
 *
 * AIT_FB_SWAP stores pixels byte-swapped (the panels take RGB565 high byte
 * first and the DMA sends memory order); colors are always passed native.
 */
#ifndef AIT_GFX_H
#define AIT_GFX_H

#include <stdint.h>

#define AIT_W 160
#define AIT_H 160

#define AIT_RGB(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
#define AIT_HEX(c) AIT_RGB(((c) >> 16) & 0xFF, ((c) >> 8) & 0xFF, (c) & 0xFF)

typedef struct {
	uint16_t cp;
	uint16_t off;
	uint8_t w, h;
	int8_t x, y;      /* ink offset from the pen; y from the baseline (negative = up) */
	uint8_t adv;
} ait_glyph;

typedef struct {
	const ait_glyph *glyphs;
	uint16_t count;
	const uint8_t *bits;
	uint8_t caps;     /* capital height in px */
	uint8_t ascent, descent;
} ait_font;

typedef struct {
	uint8_t w, h;
	const uint8_t *bits;  /* 4-bit coverage, row-major */
} ait_icon;

extern const ait_font ait_font_m10, ait_font_m11, ait_font_m12, ait_font_m14, ait_font_m16;
extern const ait_font ait_font_s11, ait_font_s12;
extern const ait_icon ait_icon_bt10, ait_icon_mute10, ait_icon_charging12, ait_icon_power16;
extern const ait_icon ait_icon_link30, ait_icon_check30;
extern const ait_icon ait_icon_camera24;   /* ait_cam_icon.c */

/* The panel being drawn (AIT_W * AIT_H pixels). */
void ait_gfx_target(uint16_t *fb);
uint16_t *ait_gfx_fb(void);

static inline uint16_t ait_px_store(uint16_t c)
{
#ifdef AIT_FB_SWAP
	return (uint16_t)((c >> 8) | (c << 8));
#else
	return c;
#endif
}
#define ait_px_load ait_px_store

uint16_t ait_blend(uint16_t bg, uint16_t fg, int a255);

void ait_clear(uint16_t c);
void ait_fill(int x, int y, int w, int h, uint16_t c);
/* Anti-aliased disc and ring (float center and radii). */
void ait_disc(float cx, float cy, float r, uint16_t c);
void ait_ring(float cx, float cy, float r_out, float thick, uint16_t c);
/* A ring arc from 12 o'clock clockwise over frac (0..1) of the turn. */
void ait_arc(float cx, float cy, float r_out, float thick, float frac, uint16_t c);

/* The eye shape: a rounded rectangle centered on (cx, cy), w x h, corner
 * radius r, cut by an upper and a lower lid. A lid is a line through
 * (cx, y) with slope k (dy/dx); the upper lid hides what is above it, the
 * lower lid what is below. Lids at +-1e4 do nothing. */
typedef struct {
	float cx, cy, w, h, r;
	float top_y, top_k;
	float bot_y, bot_k;
} ait_eye_shape;
void ait_eye(const ait_eye_shape *e, uint16_t c);
/* The happy eye: a crescent bowed upward with pointed tips, a disc of radius
 * r at (cx, cy) less the same disc moved down by thick px. */
void ait_happy_eye(float cx, float cy, float r, float thick, uint16_t c);

/* Masks and icons, tinted c; scaled draws an icon at its size times k. */
void ait_mask(int x, int y, int w, int h, const uint8_t *bits4, uint16_t c);
void ait_icon_draw(const ait_icon *ic, int x, int y, uint16_t c);
void ait_icon_scaled(const ait_icon *ic, float cx, float cy, float k, uint16_t c);

/* Text: y is the top of the capitals. UTF-8; missing glyphs fold to ASCII
 * look-alikes or are skipped (never '?'). */
int ait_text_width(const ait_font *f, const char *s);
int ait_text(const ait_font *f, int x, int y, const char *s, uint16_t c);
void ait_text_center(const ait_font *f, int cx, int y, const char *s, uint16_t c);

/* The widest centered line that fits rows [top, top + h) inside the
 * panel's circle, inset px from the glass. */
int ait_room(int top, int h, int inset);

#endif
