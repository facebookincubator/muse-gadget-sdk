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
#include <stdio.h>
#include <string.h>
#include "ait_gfx.h"
#include "ait_scene.h"

/* ---- look --------------------------------------------------------------- */

/* Chrome: text, icons, prompts. */
#define C_BLACK   0x0000
#define C_TEXT    AIT_HEX(0xF2EFFF)
#define C_DIM     AIT_HEX(0x8B84A8)
#define C_ICON    AIT_HEX(0xC8C8C8)
#define C_FOCUS   AIT_HEX(0x2E2552)
#define C_ACCENT  AIT_HEX(0xA77DFF)
#define C_DONE    AIT_HEX(0x2FBF71)
#define C_LOWBAT  AIT_HEX(0xE53935)

/* The eyes' colors: Muse's mode colors. */
#define E_IDLE    AIT_HEX(0xC7A4FF)
#define E_LISTEN  AIT_HEX(0x8FDCFF)
#define E_THINK   AIT_HEX(0xFF9CF0)
#define E_SPEAK   AIT_HEX(0x9FF5CF)
#define E_ERROR   AIT_HEX(0xFF6B6B)
#define E_OFF     AIT_HEX(0x5A4FB0)
#define E_BOOT    AIT_HEX(0xCFE0FF)

/* One eye per panel: a tall rounded rectangle a little below center, so the
 * status line fits over it. */
#define EYE_CX    80.f
#define EYE_CY    90.f
#define EYE_W     86.f
#define EYE_H     104.f
#define EYE_R     36.f
#define SHINE_R   10.f
#define HAPPY_R   44.f          /* the happy crescent's disc */
#define HAPPY_T   17.f          /* ... and how far its cut moves down */
#define LID_NONE  (-40.f)
#define TEXT_CY   84            /* text blocks center on the face's middle */

#define TRANS_MS  220           /* state changes ease, never a jump */
#define SACCADE_MS 160
#define BT_FLASH_MS 500         /* 1 Hz while advertising */
#define CAPTION_MS 2500

/* The mic dot: 2.2 mm at ~8.9 px/mm (a 0.71 in 160 px panel), 0.5 mm in from
 * the glass, on the left eye toward the capsule mic at the board's bottom
 * middle. */
#define DOT_D     19.5f
#define DOT_EDGE  4.5f
#define DOT_ANGLE 0.87f         /* rad below the horizontal, toward the panel's lower right */
const float ait_dot_r = DOT_D * 0.5f;
const float ait_dot_cx = 79.5f + (80.f - DOT_EDGE - DOT_D * 0.5f) * 0.6448f;   /* cos 0.87 */
const float ait_dot_cy = 79.5f + (80.f - DOT_EDGE - DOT_D * 0.5f) * 0.7643f;   /* sin 0.87 */
#define CAM_R     12.f          /* the camera indicator's disc, at the dot's place mirrored on the right eye */

static const ait_font *const fonts[] = {
	&ait_font_m10, &ait_font_m11, &ait_font_m12, &ait_font_m14, &ait_font_m16, &ait_font_s11, &ait_font_s12,
};
enum { F_M10, F_M11, F_M12, F_M14, F_M16, F_S11, F_S12 };
#define CAPTION_FONT F_M14      /* a caption's, drawn and fitted alike (ait_scene_caption_fits) */

/* ---- what a panel shows: plain data, compared byte for byte -------------- */

enum { SHAPE_NONE, SHAPE_RECT, SHAPE_HAPPY };
enum { P_BLANK, P_FACE, P_TEXT, P_DISC };
enum { DISC_NONE, DISC_LINK, DISC_DONE, DISC_POWER, DISC_RESET };
enum { LINK_NONE, LINK_BT, LINK_MUTE, LINK_WIFI1, LINK_WIFI2, LINK_WIFI3 };

#define LINE_MAX 4
#define LINE_LEN 34

typedef struct {
	int16_t cx, cy, w, h, r;        /* 1/8 px */
	int16_t top_y, bot_y;           /* lids, 1/8 px, absolute */
	int16_t top_k, bot_k;           /* lid slopes x 1000 */
	int16_t shine_r;                /* 1/8 px, 0 = none */
	uint16_t color;
	uint8_t shape, pad;
} eye_q;

typedef struct {
	int16_t y;                      /* top of the capitals */
	uint16_t color;
	uint8_t font, pad;
	char s[LINE_LEN];
} line_q;

typedef struct {
	eye_q eye;
	line_q line[LINE_MAX];
	int16_t disc_cy;
	int8_t batt;                    /* -1 none */
	uint8_t kind, nlines, disc, arc, link, charger, low, dot, cam;
	uint8_t prompt;                 /* the pairing prompt (ait_scene_set_prompt) */
} desc_t;

typedef struct {
	int shape;
	float cx, cy, w, h, r;
	float top, topk, bot, botk;     /* lids: px in from the eye's top / bottom edge; slope, outer side down > 0 */
	float shine;
	uint16_t color;
} pose_t;

static struct {
	aitoy_ui_state_t state, prev_state;
	uint32_t state_at, epoch, last_step;
	/* live level */
	float level_target, level;
	uint32_t level_at;
	bool mic, camera;
	bool prompt;                    /* a pairing prompt is up: drawn over every face */
	/* link and identity */
	bool linked, set_up;
	char name[24], confirm_key[8];
	/* status */
	int batt;
	bool charger;
	int volume;
	int wifi, wifi_bars;            /* 0 off, 1 joining, 2 joined; bars 1-3 */
	/* overlays */
	char caption[64];
	uint32_t caption_at, caption_until;
	uint32_t look_at;
	float look_from, look_to;
	uint32_t tilt_at;               /* the toy's tilt (aitoy_ui_set_gaze): the eyes ease toward it */
	float tilt_from[2], tilt_to[2];
	uint32_t bounce_at;
	bool bounce;
	aitoy_ui_hold_t hold;
	uint32_t hold_at, hold_total;
	bool hold_spent;                /* the gesture's ring was covered or lost: off until its keys let go */
	char warning[32];               /* a warning that owns the screen (ait_scene_set_warning) */
	uint32_t warning_until;
	/* transitions */
	pose_t from[AIT_PANELS], last[AIT_PANELS];
	uint32_t trans_at;
	bool dark;
	/* pictures */
	desc_t cur[AIT_PANELS], shown[AIT_PANELS];
	bool shown_valid[AIT_PANELS];
	uint8_t redraw;                 /* panels to draw again, what they show unchanged (ait_scene_redraw) */
	uint32_t wake;
	uint32_t now;
} S;

/* ---- small helpers ------------------------------------------------------- */

static float clampf(float x, float a, float b)
{
	return x < a ? a : (x > b ? b : x);
}

static float smooth(float x)
{
	x = clampf(x, 0.f, 1.f);
	return x * x * (3.f - 2.f * x);
}

static float lerp(float a, float b, float t)
{
	return a + (b - a) * t;
}

static void wake_at(uint32_t t)
{
	if ((int32_t)(t - S.wake) < 0) {
		S.wake = t;
	}
}

static void want_frame(void)
{
	wake_at(S.now + AIT_FRAME_MS);
}

static void copy_str(char *dst, const char *src, size_t cap)
{
	if (!src) {
		src = "";
	}
	strncpy(dst, src, cap - 1);
	dst[cap - 1] = 0;
}

static uint16_t blend565(uint16_t a, uint16_t b, float t)
{
	return ait_blend(a, b, (int)(clampf(t, 0.f, 1.f) * 255.f + 0.5f));
}

/* ---- states -------------------------------------------------------------- */

static const char *const state_names[AITOY_UI_STATE_COUNT] = {
	"boot", "not_set_up", "pair_confirm", "paired", "connecting", "idle", "listening",
	"thinking", "speaking", "finished", "error", "off",
};

const char *ait_state_name(aitoy_ui_state_t st)
{
	return st < AITOY_UI_STATE_COUNT ? state_names[st] : "?";
}

int ait_state_from_name(const char *name)
{
	for (int i = 0; i < AITOY_UI_STATE_COUNT; i++) {
		if (!strcmp(name, state_names[i])) {
			return i;
		}
	}
	return -1;
}

/* Where the face rests when nothing is going on. */
static aitoy_ui_state_t home_state(void)
{
	if (!S.set_up) {
		return AITOY_UI_NOT_SET_UP;
	}
	return S.linked ? AITOY_UI_IDLE : AITOY_UI_CONNECTING;
}

static void enter(aitoy_ui_state_t st, uint32_t now)
{
	if (st == S.state && st != AITOY_UI_ERROR && st != AITOY_UI_FINISHED && st != AITOY_UI_BOOT) {
		return;
	}
	S.prev_state = S.state;
	S.state = st;
	S.state_at = now;
	S.trans_at = now;
	memcpy(S.from, S.last, sizeof(S.from));
	S.bounce = false;
	S.dark = false;
}

void ait_scene_init(uint32_t now)
{
	memset(&S, 0, sizeof(S));
	S.epoch = now;
	S.last_step = now;
	S.batt = -1;
	S.volume = 50;
	copy_str(S.name, "AIT1-000000", sizeof(S.name));
	copy_str(S.confirm_key, "S3", sizeof(S.confirm_key));
	for (int p = 0; p < AIT_PANELS; p++) {
		S.last[p].shape = SHAPE_RECT;
		S.last[p].cx = EYE_CX;
		S.last[p].cy = EYE_CY;
		S.last[p].w = EYE_W;
		S.last[p].h = 6.f;
		S.last[p].r = EYE_R;
		S.last[p].top = S.last[p].bot = LID_NONE;
		S.last[p].color = E_BOOT;
	}
	S.state = AITOY_UI_BOOT;
	S.prev_state = AITOY_UI_BOOT;
	S.state_at = now;
	S.trans_at = now - TRANS_MS;
	memcpy(S.from, S.last, sizeof(S.from));
}

void ait_scene_set_state(aitoy_ui_state_t st, uint32_t now)
{
	if (st < AITOY_UI_STATE_COUNT) {
		enter(st, now);
	}
}

aitoy_ui_state_t ait_scene_state(void)
{
	return S.state;
}

void ait_scene_set_level(int level, uint32_t now)
{
	S.level_target = clampf(level / 100.f, 0.f, 1.f);
	S.level_at = now;
}

void ait_scene_set_mic(bool on, uint32_t now)
{
	(void)now;
	S.mic = on;
}

bool ait_scene_mic(void)
{
	return S.mic;
}

void ait_scene_set_camera(bool on, uint32_t now)
{
	(void)now;
	S.camera = on;
}

bool ait_scene_camera(void)
{
	return S.camera;
}

bool ait_scene_has_cam(int p)
{
	return S.cur[p].cam != 0;
}

static void spend_hold(void)
{
	S.hold = AITOY_UI_HOLD_NONE;
	S.hold_spent = true;
}

static bool warning_up(uint32_t now)
{
	return S.warning[0] && (int32_t)(now - S.warning_until) < 0;
}

void ait_scene_set_prompt(bool on, uint32_t now)
{
	if (S.prompt && !on) {
		S.trans_at = now;   /* the face under it comes back easing, as from any other screen */
		memcpy(S.from, S.last, sizeof(S.from));
	}
	if (on && S.hold != AITOY_UI_HOLD_NONE) {
		spend_hold();   /* the prompt covers the ring: its gesture is spent */
	}
	S.prompt = on;
}

bool ait_scene_prompt(void)
{
	return S.prompt;
}

aitoy_ui_hold_t ait_scene_hold(void)
{
	return S.hold;
}

bool ait_scene_hold_spent(void)
{
	return S.hold_spent;
}

void ait_scene_spend_hold(void)
{
	spend_hold();
}

bool ait_scene_shown_prompt(void)
{
	return S.shown_valid[0] && S.shown_valid[1] && S.shown[0].prompt && S.shown[1].prompt;
}

aitoy_ui_hold_t ait_scene_shown_hold(void)
{
	const desc_t *d = &S.shown[1];
	if (!S.shown_valid[1]) {
		return AITOY_UI_HOLD_NONE;
	}
	return d->disc == DISC_POWER ? AITOY_UI_HOLD_POWER_OFF : d->disc == DISC_RESET ? AITOY_UI_HOLD_RESET_PAIRING
										     : AITOY_UI_HOLD_NONE;
}

void ait_scene_set_link(bool linked, bool set_up, uint32_t now)
{
	aitoy_ui_state_t before = home_state();

	S.linked = linked;
	S.set_up = set_up;
	/* a resting face follows the link; turns, prompts and screens the
	 * protocol set stay until it sets another */
	if ((S.state == AITOY_UI_NOT_SET_UP || S.state == AITOY_UI_CONNECTING || S.state == AITOY_UI_IDLE) &&
	    S.state == before) {
		enter(home_state(), now);
	}
}

void ait_scene_set_name(const char *name)
{
	copy_str(S.name, name, sizeof(S.name));
}

void ait_scene_set_battery(int percent, bool charger)
{
	S.batt = percent < 0 ? -1 : (percent > 100 ? 100 : percent);
	S.charger = charger;
}

void ait_scene_set_wifi(int wifi, int rssi)
{
	S.wifi = wifi < 0 ? 0 : wifi > 2 ? 2 : wifi;
	S.wifi_bars = rssi >= -60 ? 3 : rssi >= -72 ? 2 : 1;
}

void ait_scene_set_volume(int volume)
{
	S.volume = volume < 0 ? 0 : (volume > 100 ? 100 : volume);
}

static float look_now(uint32_t now)
{
	float u = (now - S.look_at) / (float)SACCADE_MS;

	if (u < 1.f) {
		want_frame();
	}
	return lerp(S.look_from, S.look_to, smooth(u));
}

static void look_toward(float x, uint32_t now)
{
	if (x == S.look_to) {
		return;
	}
	S.look_from = look_now(now);
	S.look_to = x;
	S.look_at = now;
}

#define TILT_MS 250

static void tilt_now(uint32_t now, float out[2])
{
	float k = smooth((now - S.tilt_at) / (float)TILT_MS);
	out[0] = lerp(S.tilt_from[0], S.tilt_to[0], k);
	out[1] = lerp(S.tilt_from[1], S.tilt_to[1], k);
}

void ait_scene_set_gaze(float x, float y, uint32_t now)
{
	float cur[2];
	x = clampf(x, -12.f, 12.f);
	y = clampf(y, -10.f, 10.f);
	if (x == S.tilt_to[0] && y == S.tilt_to[1]) {
		return;
	}
	tilt_now(now, cur);
	S.tilt_from[0] = cur[0];
	S.tilt_from[1] = cur[1];
	S.tilt_to[0] = x;
	S.tilt_to[1] = y;
	S.tilt_at = now;
}

void ait_scene_caption(const char *text, uint32_t ms, uint32_t now)
{
	if (!text || !*text) {
		S.caption[0] = 0;
		look_toward(0.f, now);
		return;
	}
	copy_str(S.caption, text, sizeof(S.caption));
	S.caption_at = now;
	S.caption_until = now + (ms ? ms : CAPTION_MS);
	look_toward(10.f, now);
}

void ait_scene_set_warning(const char *text, uint32_t ms, uint32_t now)
{
	if (!text || !*text) {
		S.warning[0] = 0;
		look_toward(S.caption[0] ? 10.f : 0.f, now);
		return;
	}
	copy_str(S.warning, text, sizeof(S.warning));
	S.warning_until = now + (ms ? ms : CAPTION_MS);
	look_toward(10.f, now);
	if (S.hold != AITOY_UI_HOLD_NONE) {
		spend_hold();   /* the warning covers the ring: its gesture is spent */
	}
}

bool ait_scene_warning_up(void)
{
	return warning_up(S.now);
}

void ait_scene_bounce(uint32_t now)
{
	aitoy_ui_state_t st = S.state;

	if (st != AITOY_UI_IDLE && st != AITOY_UI_CONNECTING && st != AITOY_UI_NOT_SET_UP) {
		return;
	}
	if (S.bounce && now - S.bounce_at < 1200) {
		return;                 /* taps during a bounce don't restart it */
	}
	S.bounce = true;
	S.bounce_at = now;
	S.trans_at = now;
	memcpy(S.from, S.last, sizeof(S.from));
}

void ait_scene_set_hold(aitoy_ui_hold_t kind, uint32_t held_ms, uint32_t total_ms, uint32_t now)
{
	if (kind == AITOY_UI_HOLD_NONE || !total_ms) {
		S.hold = AITOY_UI_HOLD_NONE;   /* the gesture ended: the next one starts afresh */
		S.hold_spent = false;
		return;
	}
	if (S.hold_spent) {
		return;
	}
	if (S.prompt || warning_up(now)) {
		spend_hold();   /* a ring under a prompt or a warning never shows: its gesture is spent */
		return;
	}
	S.hold = kind;
	S.hold_at = now - held_ms;
	S.hold_total = total_ms;
}

void ait_scene_set_confirm_key(const char *key)
{
	copy_str(S.confirm_key, key, sizeof(S.confirm_key));
}

void ait_scene_wake(uint32_t now)
{
	if (S.state == AITOY_UI_OFF) {
		enter(home_state(), now);
	}
	S.dark = false;
	ait_scene_invalidate();
}

void ait_scene_invalidate(void)
{
	S.shown_valid[0] = S.shown_valid[1] = false;
}

void ait_scene_lost(int p)
{
	S.shown_valid[p] = false;
}

void ait_scene_redraw(int p)
{
	S.redraw |= (uint8_t)(1 << p);
}

/* ---- motion -------------------------------------------------------------- */

/* Blinks every few seconds: 1 open, 0 shut. */
static float blink(uint32_t now)
{
	static const uint16_t gaps[] = { 3100, 4400, 2600, 5200, 3700 };
	uint32_t total = 0, t, at = 0;

	for (unsigned i = 0; i < 5; i++) {
		total += gaps[i];
	}
	t = (now - S.epoch) % total;
	for (unsigned i = 0; i < 5; i++) {
		at += gaps[i];
		/* a blink: 70 ms shut, 30 ms closed, 90 ms open, starting at 'at' */
		if (t < at) {
			wake_at(now + (at - t));
			return 1.f;
		}
		if (t < at + 190) {
			uint32_t d = t - at;
			want_frame();
			if (d < 70) {
				return 1.f - smooth(d / 70.f);
			}
			if (d < 100) {
				return 0.f;
			}
			return smooth((d - 100) / 90.f);
		}
	}
	wake_at(now + (total - t));
	return 1.f;
}

typedef struct {
	uint16_t at, hold;
	int8_t gx, gy;
} glance_t;

/* Occasional glances: hold still, look, hold, come back. */
static void glance(const glance_t *g, int n, uint32_t period, uint32_t now, float *gx, float *gy)
{
	uint32_t t = (now - S.epoch) % period;

	*gx = *gy = 0.f;
	for (int i = 0; i < n; i++) {
		uint32_t a = g[i].at * 10u, b = a + SACCADE_MS, c = b + g[i].hold * 10u, d = c + SACCADE_MS;
		if (t < a) {
			wake_at(now + (a - t));
			return;
		}
		if (t < d) {
			float k;
			if (t < b) {
				k = smooth((t - a) / (float)SACCADE_MS);
				want_frame();
			} else if (t < c) {
				k = 1.f;
				wake_at(now + (c - t));
			} else {
				k = 1.f - smooth((t - c) / (float)SACCADE_MS);
				want_frame();
			}
			*gx = g[i].gx * k;
			*gy = g[i].gy * k;
			return;
		}
	}
	wake_at(now + (period - t));
}

/* Times in 10 ms. */
static const glance_t idle_glances[] = {
	{ 420, 130, -11, 0 }, { 980, 110, 12, -5 }, { 1620, 90, 0, 7 }, { 2150, 140, -9, -6 },
};
static const glance_t name_glances[] = {
	{ 250, 180, 13, 3 }, { 900, 120, 0, -6 }, { 1450, 200, 13, 3 },
};
static const glance_t search_glances[] = {
	{ 150, 90, -14, 0 }, { 380, 90, 14, 0 }, { 700, 80, -8, -7 }, { 1000, 80, 10, -5 },
};

static void base_pose(pose_t *p, uint16_t color)
{
	memset(p, 0, sizeof(*p));
	p->shape = SHAPE_RECT;
	p->cx = EYE_CX;
	p->cy = EYE_CY;
	p->w = EYE_W;
	p->h = EYE_H;
	p->r = EYE_R;
	p->top = p->bot = LID_NONE;
	p->shine = SHINE_R;
	p->color = color;
}

static void apply_blink(pose_t *p, float open)
{
	if (open < 1.f) {
		p->h = 6.f + (p->h - 6.f) * open;
		if (open < 0.75f) {
			p->shine = 0.f;
		}
	}
}

static void happy_pose(pose_t *p, uint32_t t, uint32_t hop_ms)
{
	base_pose(p, E_IDLE);
	p->shape = SHAPE_HAPPY;
	p->w = HAPPY_R * 2.f;
	p->h = HAPPY_T;
	p->cy = EYE_CY + 12.f;
	if (t < hop_ms) {
		float decay = 1.f - t / (float)hop_ms;
		p->cy -= fabsf(sinf(t * 0.009f)) * 5.f * decay;
		want_frame();
	}
}

/* The pose eye p takes in the current state at now, before the transition. */
static void state_pose(int eye, uint32_t now, pose_t *p)
{
	uint32_t t = now - S.state_at;
	float gx = 0.f, gy = 0.f, lv;

	switch (S.state) {
	case AITOY_UI_BOOT:
		base_pose(p, E_BOOT);
		if (t < 450) {
			p->h = 6.f + (EYE_H - 6.f) * smooth(t / 450.f);
			p->shine = t > 300 ? SHINE_R : 0.f;
			want_frame();
		} else if (t >= 900 && t < 1090) {
			uint32_t d = t - 900;
			apply_blink(p, d < 70 ? 1.f - smooth(d / 70.f) : (d < 100 ? 0.f : smooth((d - 100) / 90.f)));
			want_frame();
		} else {
			wake_at(now + (t < 900 ? 900 - t : 1400 - t));
		}
		break;
	case AITOY_UI_LISTENING:
		/* attentive: a little bigger, looking straight out; the level
		 * opens them wider */
		base_pose(p, E_LISTEN);
		lv = S.level;
		p->h = EYE_H + 4.f + 10.f * lv;
		p->w = EYE_W + 2.f + 6.f * lv;
		p->cy = EYE_CY - 1.f;
		p->shine = SHINE_R + 3.f * lv;
		break;
	case AITOY_UI_THINKING:
		/* up and to the side, drifting slowly, a little narrowed */
		base_pose(p, E_THINK);
		gx = 9.f + 6.f * sinf(t * (6.2831853f / 3200.f));
		gy = -9.f + 2.f * sinf(t * (6.2831853f / 1900.f));
		p->h = EYE_H - 22.f;
		p->w = EYE_W - 2.f;
		want_frame();
		break;
	case AITOY_UI_SPEAKING:
		base_pose(p, E_SPEAK);
		if (now - S.level_at < 400) {
			lv = S.level;
		} else {
			lv = 0.35f + 0.3f * sinf(t * (6.2831853f * 2.2f / 1000.f));
			want_frame();
		}
		p->h = EYE_H * (0.84f + 0.24f * lv);
		p->w = EYE_W * (1.f + 0.05f * lv);
		break;
	case AITOY_UI_FINISHED:
		happy_pose(p, t, 900);
		break;
	case AITOY_UI_ERROR:
		/* a short worried shake */
		base_pose(p, E_ERROR);
		p->top = EYE_H * 0.16f;
		p->topk = 0.32f;
		p->h = EYE_H - 8.f;
		p->shine = 0.f;
		if (t < 600) {
			gx = 7.f * sinf(t * 0.045f) * (1.f - t / 600.f);
			want_frame();
		}
		break;
	case AITOY_UI_OFF: {
		const uint32_t dur = 220;
		float k = smooth(t / (float)dur);
		base_pose(p, S.last[eye].color);
		p->top = lerp(LID_NONE, EYE_H + 2.f, k);
		p->cy += 4.f * k;
		p->shine = 0.f;
		if (t < dur) {
			want_frame();
		} else {
			S.dark = true;
		}
		break;
	}
	case AITOY_UI_NOT_SET_UP:
		base_pose(p, E_IDLE);
		apply_blink(p, blink(now));
		glance(name_glances, 3, 22000, now, &gx, &gy);
		break;
	case AITOY_UI_CONNECTING:
		base_pose(p, E_IDLE);
		apply_blink(p, blink(now));
		glance(search_glances, 4, 13000, now, &gx, &gy);
		break;
	case AITOY_UI_IDLE:
	default:
		base_pose(p, E_IDLE);
		apply_blink(p, blink(now));
		glance(idle_glances, 4, 27000, now, &gx, &gy);
		break;
	}
	if (S.bounce) {
		uint32_t b = now - S.bounce_at;
		if (b < 1200) {
			happy_pose(p, b, 1000);
			wake_at(S.bounce_at + 1200);
		} else {
			S.bounce = false;
			S.trans_at = now;
			memcpy(S.from, S.last, sizeof(S.from));
		}
	}
	p->cx += gx + look_now(now);
	p->cy += gy;
	if (S.state == AITOY_UI_IDLE || S.state == AITOY_UI_CONNECTING || S.state == AITOY_UI_LISTENING ||
	    S.state == AITOY_UI_THINKING || S.state == AITOY_UI_SPEAKING) {
		float tl[2];
		if (now - S.tilt_at < TILT_MS) {
			want_frame();
		}
		tilt_now(now, tl);
		p->cx += tl[0];
		p->cy += tl[1];
	}
}

/* Eases from the pose at the last state change to the target. */
static void transition(int eye, uint32_t now, pose_t *p)
{
	float u = (now - S.trans_at) / (float)TRANS_MS;
	pose_t *f = &S.from[eye];

	if (u >= 1.f) {
		return;
	}
	want_frame();
	if (f->shape != p->shape) {
		/* a different shape: the old one closes, the new one opens */
		if (u < 0.5f) {
			float k = smooth(u * 2.f);
			*p = *f;
			p->h = lerp(f->h, f->shape == SHAPE_HAPPY ? 3.f : 6.f, k);
			p->shine = 0.f;
		} else {
			float k = smooth(u * 2.f - 1.f);
			p->h = lerp(p->shape == SHAPE_HAPPY ? 3.f : 6.f, p->h, k);
			if (k < 0.8f) {
				p->shine = 0.f;
			}
		}
		return;
	}
	float k = smooth(u);
	p->cx = lerp(f->cx, p->cx, k);
	p->cy = lerp(f->cy, p->cy, k);
	p->w = lerp(f->w, p->w, k);
	p->h = lerp(f->h, p->h, k);
	p->r = lerp(f->r, p->r, k);
	p->top = lerp(f->top, p->top, k);
	p->topk = lerp(f->topk, p->topk, k);
	p->bot = lerp(f->bot, p->bot, k);
	p->botk = lerp(f->botk, p->botk, k);
	p->shine = lerp(f->shine, p->shine, k);
	p->color = blend565(f->color, p->color, k);
}

static int16_t q8(float v)
{
	return (int16_t)lroundf(v * 8.f);
}

static void quantize(int eye, const pose_t *p, eye_q *q)
{
	float sgn = eye == 0 ? -1.f : 1.f;      /* the outer side: left on the left eye */

	memset(q, 0, sizeof(*q));
	q->shape = (uint8_t)p->shape;
	q->color = p->color;
	q->cx = q8(p->cx);
	q->cy = q8(p->cy);
	q->w = q8(p->w);
	q->h = q8(p->h);
	q->r = q8(p->r);
	q->top_y = q8(p->cy - p->h * 0.5f + p->top);
	q->bot_y = q8(p->cy + p->h * 0.5f - p->bot);
	q->top_k = (int16_t)lroundf(sgn * p->topk * 1000.f);
	q->bot_k = (int16_t)lroundf(sgn * p->botk * 1000.f);
	/* the shine shows only where the eye is open around it */
	if (p->shine > 0.5f && p->h > 50.f && p->top < 8.f && p->shape == SHAPE_RECT) {
		q->shine_r = q8(p->shine);
	}
}

/* ---- text layout ---------------------------------------------------------- */

/* Laying out the right eye's lower text (the prompt's and the rings' captions): a row beside the camera indicator
 * keeps clear of it (2 px), centered as every line is. */
static bool clear_cam;

static bool line_fits(int font, const char *s, int y)
{
	const ait_font *f = fonts[font];
	int room = ait_room(y, f->caps, AIT_SAFE_INSET);

	if (clear_cam) {
		float r = CAM_R + 1.5f + 2.f;
		if (y + f->caps > ait_dot_cy - r && y < ait_dot_cy + r) {
			int beside = (int)(2.f * (80.f - (159.f - ait_dot_cx + r)));
			room = room < beside ? room : beside;
		}
	}
	return ait_text_width(f, s) <= room;
}

static void add_line(desc_t *d, int font, int y, uint16_t color, const char *s)
{
	if (d->nlines >= LINE_MAX) {
		return;
	}
	line_q *l = &d->line[d->nlines++];
	l->font = (uint8_t)font;
	l->y = (int16_t)y;
	l->color = color;
	copy_str(l->s, s, sizeof(l->s));
}

/* Cuts s with a trailing ellipsis to fit row y. */
static void fit_ellipsis(int font, const char *s, int y, char *out, size_t cap)
{
	size_t n = strlen(s);

	copy_str(out, s, cap);
	if (line_fits(font, out, y)) {
		return;
	}
	while (n > 1) {
		n--;
		while (n > 1 && ((unsigned char)s[n] & 0xC0) == 0x80) {
			n--;
		}
		if (n + 4 > cap) {
			continue;
		}
		memcpy(out, s, n);
		while (n > 0 && out[n - 1] == ' ') {
			n--;
		}
		memcpy(out + n, "\xE2\x80\xA6", 4);
		if (line_fits(font, out, y)) {
			return;
		}
	}
}

/* Lays text out centered on cy: one line, else a balanced two-line split,
 * else three; a smaller font only when a word can't fit. Returns lines added,
 * 0 when no layout holds it whole (nothing added). */
static int layout(desc_t *d, const char *text, int font, int cy, uint16_t color)
{
	static const int fallback[] = { F_M14, F_M12, F_M11, F_M10 };
	char a[LINE_LEN], b[LINE_LEN], c[LINE_LEN];
	size_t n = strlen(text);

	for (int fi = 0; fi < 4; fi++) {
		int f = fi == 0 ? font : fallback[fi];
		const ait_font *ft = fonts[f];
		int pitch = (ft->caps * 16 + 5) / 10;  /* line pitch 1.6 x capitals */
		int y1 = cy - ft->caps / 2;

		if (fi > 0 && ft->caps >= fonts[font]->caps) {
			continue;
		}
		if (n < LINE_LEN && line_fits(f, text, y1)) {
			add_line(d, f, y1, color, text);
			return 1;
		}
		/* two lines: the split that keeps the wider line narrowest */
		int best = -1, best_w = 1 << 30;
		int y2 = cy - (pitch + ft->caps) / 2;
		for (size_t i = 1; i < n; i++) {
			if (text[i] != ' ' || i >= LINE_LEN || n - i - 1 >= LINE_LEN) {
				continue;
			}
			memcpy(a, text, i);
			a[i] = 0;
			copy_str(b, text + i + 1, sizeof(b));
			if (!line_fits(f, a, y2) || !line_fits(f, b, y2 + pitch)) {
				continue;
			}
			int w = ait_text_width(ft, a), wb = ait_text_width(ft, b);
			w = w > wb ? w : wb;
			if (w < best_w) {
				best_w = w;
				best = (int)i;
			}
		}
		if (best > 0) {
			memcpy(a, text, (size_t)best);
			a[best] = 0;
			add_line(d, f, y2, color, a);
			add_line(d, f, y2 + pitch, color, text + best + 1);
			return 2;
		}
		/* three lines, greedy */
		int y3 = cy - (2 * pitch + ft->caps) / 2;
		const char *s = text;
		char *rows[3] = { a, b, c };
		int k = 0;
		while (*s && k < 3) {
			size_t take = 0, last_ok = 0;
			while (s[take]) {
				size_t e = take;
				while (s[e] && s[e] != ' ') {
					e++;
				}
				if (e >= LINE_LEN) {
					break;
				}
				memcpy(rows[k], s, e);
				rows[k][e] = 0;
				if (!line_fits(f, rows[k], y3 + k * pitch)) {
					break;
				}
				last_ok = e;
				take = s[e] ? e + 1 : e;
				if (!s[e]) {
					break;
				}
			}
			if (!last_ok) {
				break;
			}
			memcpy(rows[k], s, last_ok);
			rows[k][last_ok] = 0;
			s += last_ok;
			while (*s == ' ') {
				s++;
			}
			k++;
		}
		if (!*s && k > 0) {
			for (int i = 0; i < k; i++) {
				add_line(d, f, y3 + i * pitch, color, rows[i]);
			}
			return k;
		}
	}
	return 0;
}

/* layout's, else (nothing fits whole) the first part, cut. Returns lines added. */
static int text_block(desc_t *d, const char *text, int font, int cy, uint16_t color)
{
	char a[LINE_LEN];
	int k = layout(d, text, font, cy, color);

	if (k) {
		return k;
	}
	fit_ellipsis(F_M10, text, cy - 5, a, sizeof(a));
	add_line(d, F_M10, cy - 5, color, a);
	return 1;
}

typedef struct {
	const char *text;
	int font;
	uint16_t color;
	int gap;                        /* px above this item */
} item_t;

/* Blocks of text stacked and centered as one on cy, each wrapped to fit its
 * own rows of the circle. */
static void stack(desc_t *d, const item_t *it, int n, int cy)
{
	int center[4], height[4], lines[4] = { 0 };

	for (int i = 0; i < n; i++) {
		center[i] = cy;
	}
	for (int pass = 0; pass < 3; pass++) {
		desc_t tmp;
		int total = 0, changed = 0;
		for (int i = 0; i < n; i++) {
			memset(&tmp, 0, sizeof(tmp));
			int k = text_block(&tmp, it[i].text, it[i].font, center[i], it[i].color);
			const line_q *last = &tmp.line[k - 1];
			height[i] = last->y + fonts[last->font]->caps - tmp.line[0].y;
			changed |= k != lines[i];
			lines[i] = k;
			total += height[i] + (i ? it[i].gap : 0);
		}
		int y = cy - total / 2;
		for (int i = 0; i < n; i++) {
			y += i ? it[i].gap : 0;
			center[i] = y + height[i] / 2;
			y += height[i];
		}
		if (!changed && pass > 0) {
			break;
		}
	}
	for (int i = 0; i < n; i++) {
		text_block(d, it[i].text, it[i].font, center[i], it[i].color);
	}
}

/* ---- the panels ---------------------------------------------------------- */

/* The right eye's: the link slot and the battery (the left eye has none). */
static void status_line(int p, desc_t *d, uint32_t now)
{
	if (p == 0) {
		return;
	}
	if (S.volume == 0) {
		d->link = LINK_MUTE;
	} else if (S.linked) {
		d->link = LINK_BT;
	} else if (S.wifi == 2) {
		d->link = (uint8_t)(LINK_WIFI1 + S.wifi_bars - 1);
	} else {
		/* advertising, or joining Wi-Fi: flashing, phased on the scene clock */
		uint32_t ph = (now - S.epoch) % (2 * BT_FLASH_MS);
		d->link = ph < BT_FLASH_MS ? (S.wifi == 1 ? LINK_WIFI3 : LINK_BT) : LINK_NONE;
		wake_at(now + (ph < BT_FLASH_MS ? BT_FLASH_MS - ph : 2 * BT_FLASH_MS - ph));
	}
	d->batt = (int8_t)S.batt;
	d->charger = S.charger;
	d->low = S.batt >= 0 && S.batt <= 15 && !S.charger;
}

static bool caption_on(uint32_t now)
{
	if (!S.caption[0]) {
		return false;
	}
	if ((int32_t)(now - S.caption_until) >= 0) {
		S.caption[0] = 0;
		look_toward(0.f, now);
		return false;
	}
	wake_at(S.caption_until);
	return true;
}

bool ait_scene_caption_fits(const char *text)
{
	desc_t d;

	memset(&d, 0, sizeof(d));
	return strlen(text) < sizeof(S.caption) && layout(&d, text, CAPTION_FONT, TEXT_CY, C_TEXT) > 0;
}

static void confirm_panels(desc_t *d0, desc_t *d1)
{
	bool done = !S.prompt && S.state == AITOY_UI_PAIRED;
	char buf[LINE_LEN + 8];

	d0->prompt = d1->prompt = S.prompt;
	d0->kind = P_TEXT;
	text_block(d0, "Pair with Muse?", F_S12, TEXT_CY, C_TEXT);
	d1->kind = P_DISC;
	d1->disc = done ? DISC_DONE : DISC_LINK;
	d1->disc_cy = 54;
	clear_cam = true;
	if (done) {
		text_block(d1, "Paired", F_M12, 120, C_DONE);
	} else {
		/* the key that confirms: one named (a re-setup), else any (a first setup) */
		snprintf(buf, sizeof(buf), "Press %s to pair", S.confirm_key[0] ? S.confirm_key : "any key");
		text_block(d1, buf, F_M12, 116, C_TEXT);
	}
	clear_cam = false;
}

static void hold_panel(desc_t *d)
{
	d->kind = P_DISC;
	d->disc = S.hold == AITOY_UI_HOLD_POWER_OFF ? DISC_POWER : DISC_RESET;
	d->disc_cy = 58;
	/* the ring fills by itself, one step a percent */
	uint32_t held = S.now - S.hold_at;
	d->arc = (uint8_t)(held >= S.hold_total ? 100 : held * 100u / S.hold_total);
	if (d->arc < 100) {
		wake_at(S.hold_at + (S.hold_total * (d->arc + 1u) + 99u) / 100u);
	}
	clear_cam = true;
	text_block(d, S.hold == AITOY_UI_HOLD_POWER_OFF ? "Hold to power off" : "Hold to reset pairing", F_M12, 124,
		   C_TEXT);
	clear_cam = false;
}

int ait_scene_step(uint32_t now, uint32_t *next)
{
	desc_t d[AIT_PANELS];
	int mask = 0;

	S.now = now;
	S.wake = now + 0x7FFFFFFFu;

	/* the live level: quick to rise, slower to fall */
	{
		float dt = (float)(now - S.last_step);
		float tau = S.level_target > S.level ? 50.f : 220.f;
		S.level += (S.level_target - S.level) * (1.f - expf(-dt / tau));
		if (fabsf(S.level_target - S.level) < 0.004f) {
			S.level = S.level_target;
		} else if (S.state == AITOY_UI_LISTENING || S.state == AITOY_UI_SPEAKING) {
			want_frame();
		}
		S.last_step = now;
	}

	/* states that end by themselves */
	{
		uint32_t t = now - S.state_at, end = 0;
		switch (S.state) {
		case AITOY_UI_BOOT: end = 1400; break;
		case AITOY_UI_FINISHED: end = 1600; break;
		case AITOY_UI_ERROR: end = 2000; break;
		case AITOY_UI_PAIRED: end = 2000; break;
		default: break;
		}
		if (end) {
			if (t >= end) {
				enter(home_state(), now);
			} else {
				wake_at(S.state_at + end);
			}
		}
	}

	memset(d, 0, sizeof(d));
	for (int p = 0; p < AIT_PANELS; p++) {
		d[p].batt = -1;
	}

	/* A warning owns the screen while it's up: over every face, the pairing prompt (which waits under it) and the
	 * long gesture's ring. */
	bool warn = warning_up(now);
	if (warn) {
		wake_at(S.warning_until);
	} else if (S.warning[0]) {
		S.warning[0] = 0;
		look_toward(S.caption[0] ? 10.f : 0.f, now);
	}
	if (S.prompt && !warn) {
		/* over every face, a closed one included: nothing else but a warning takes the screen from it */
		confirm_panels(&d[0], &d[1]);
	} else if (S.dark && !warn) {
		for (int p = 0; p < AIT_PANELS; p++) {
			d[p].kind = P_BLANK;
		}
	} else if ((S.state == AITOY_UI_PAIR_CONFIRM || S.state == AITOY_UI_PAIRED) && !warn) {
		confirm_panels(&d[0], &d[1]);
	} else {
		bool cap = caption_on(now);
		for (int p = 0; p < AIT_PANELS; p++) {
			pose_t pose;
			state_pose(p, now, &pose);
			transition(p, now, &pose);
			S.last[p] = pose;
			d[p].kind = P_FACE;
			if (S.state != AITOY_UI_BOOT) {
				status_line(p, &d[p], now);
			}
			if (p == 1 && warn) {
				text_block(&d[p], S.warning, F_M14, TEXT_CY, C_TEXT);
				continue;
			}
			if (p == 1 && (S.hold != AITOY_UI_HOLD_NONE)) {
				hold_panel(&d[p]);
				continue;
			}
			if (p == 1 && cap) {
				text_block(&d[p], S.caption, CAPTION_FONT, TEXT_CY, C_TEXT);
				continue;
			}
			if (p == 1 && S.state == AITOY_UI_NOT_SET_UP) {
				/* the prompt small, the name prominent */
				item_t it[2] = { { "Add in Muse app", F_M11, C_DIM, 0 }, { S.name, F_M14, C_TEXT, 9 } };
				stack(&d[p], it, 2, TEXT_CY);
				continue;
			}
			quantize(p, &pose, &d[p].eye);
		}
	}
	/* the mic dot and the camera indicator over everything, whatever the panel
	 * shows, a closed face included */
	if (S.mic) {
		d[AIT_DOT_PANEL].dot = 1;
	}
	if (S.camera) {
		d[AIT_CAM_PANEL].cam = 1;
	}

	for (int p = 0; p < AIT_PANELS; p++) {
		memcpy(&S.cur[p], &d[p], sizeof(desc_t));
		if (!S.shown_valid[p] || (S.redraw & (1 << p)) || memcmp(&S.cur[p], &S.shown[p], sizeof(desc_t))) {
			mask |= 1 << p;
		}
	}
	if (next) {
		*next = (int32_t)(S.wake - now) >= 0x7FFFFFF0 ? AIT_NEVER : S.wake;
	}
	return mask;
}

void ait_scene_drawn(int p)
{
	memcpy(&S.shown[p], &S.cur[p], sizeof(desc_t));
	S.shown_valid[p] = true;
	S.redraw &= (uint8_t)~(1 << p);
}

bool ait_scene_has_dot(int p)
{
	return S.cur[p].dot != 0;
}

bool ait_scene_resting(void)
{
	if ((S.state != AITOY_UI_IDLE && S.state != AITOY_UI_CONNECTING) || S.bounce || S.dark) {
		return false;
	}
	for (int p = 0; p < AIT_PANELS; p++) {
		const desc_t *d = &S.cur[p];
		if (d->kind != P_FACE || d->nlines || d->disc != DISC_NONE) {
			return false;
		}
	}
	return true;
}

bool ait_scene_wants_dark(void)
{
	return S.dark && !S.mic && !S.camera && !S.prompt && !warning_up(S.now);
}

/* ---- drawing ------------------------------------------------------------- */

static void text_line(const line_q *l)
{
	const ait_font *f = fonts[l->font];
	int w = ait_text_width(f, l->s), x = 80 - w / 2;

	ait_text(f, x, l->y, l->s, l->color);
}

static void draw_eye(const eye_q *q)
{
	if (q->shape == SHAPE_RECT) {
		ait_eye_shape e = {
			q->cx / 8.f, q->cy / 8.f, q->w / 8.f, q->h / 8.f, q->r / 8.f,
			q->top_y / 8.f, q->top_k / 1000.f, q->bot_y / 8.f, q->bot_k / 1000.f,
		};
		ait_eye(&e, q->color);
		if (q->shine_r) {
			float sx = e.cx - e.w * 0.5f + 20.f, sy = e.cy - e.h * 0.5f + 20.f;
			ait_disc(sx, sy, q->shine_r / 8.f, AIT_HEX(0xFFFFFF));
		}
	} else if (q->shape == SHAPE_HAPPY) {
		ait_happy_eye(q->cx / 8.f, q->cy / 8.f, q->w / 16.f, q->h / 8.f, q->color);
	}
}

static void draw_battery(int x, int y, const desc_t *d)
{
	uint16_t c = d->low ? C_LOWBAT : C_ICON;
	int bw = 19, bh = 10;

	/* outline 1.5 px, nub on the right */
	ait_eye_shape o = { x + bw * 0.5f, y + bh * 0.5f, (float)bw, (float)bh, 2.5f, -1e4f, 0, 1e4f, 0 };
	ait_eye_shape i = { x + bw * 0.5f, y + bh * 0.5f, bw - 3.f, bh - 3.f, 1.2f, -1e4f, 0, 1e4f, 0 };
	ait_eye(&o, c);
	ait_eye(&i, C_BLACK);
	ait_fill(x + bw, y + 3, 2, bh - 6, c);
	if (d->charger) {
		ait_icon_scaled(&ait_icon_charging12, x + bw * 0.5f, y + bh * 0.5f, 0.72f, C_ICON);
	} else {
		int fw = (bw - 5) * d->batt / 100;
		if (d->batt > 0 && fw < 1) {
			fw = 1;
		}
		ait_fill(x + 2, y + 3, fw, bh - 5, c);
	}
}

/* The Wi-Fi fan in the 12 x 11 link slot at (x, y): a dot and three arcs over an 80-degree wedge,
 * anti-aliased; arcs past bars are dim. */
static void draw_wifi(int x, int y, int bars)
{
	uint16_t *fb = ait_gfx_fb();
	const float cx = x + 6.0f, cy = y + 10.4f;
	static const float rad[3] = { 3.9f, 6.7f, 9.5f };
	const uint16_t dim = AIT_HEX(0x505050);
	for (int py = y; py < y + 11; py++) {
		for (int px = x; px < x + 12; px++) {
			if (px < 0 || py < 0 || px >= AIT_W || py >= AIT_H) {
				continue;
			}
			float dx = px + 0.5f - cx, dy = cy - (py + 0.5f);
			float dist = sqrtf(dx * dx + dy * dy);
			float ddot = sqrtf(dx * dx + (dy - 1.4f) * (dy - 1.4f));   /* the dot: radius 1.6, 1.4 px up */
			float a = 0.f;
			uint16_t c = C_ICON;
			if (ddot < 2.1f) {
				a = ddot < 1.1f ? 1.f : 2.1f - ddot;
			} else {
				/* inside the wedge (40 deg either side of up), softened over a pixel at its edges */
				float side = 0.643f * dy - 0.766f * fabsf(dx) + 0.5f;
				float w = side > 1.f ? 1.f : side < 0.f ? 0.f : side;
				for (int i = 0; i < 3 && w > 0.f; i++) {
					float t = 1.45f - fabsf(dist - rad[i]);   /* about 2 px thick, a pixel of edge */
					if (t > 0.f) {
						a = (t > 1.f ? 1.f : t) * w;
						c = i < bars ? C_ICON : dim;
						break;
					}
				}
			}
			if (a > 0.02f) {
				uint16_t *q = &fb[py * AIT_W + px];
				*q = ait_px_store(ait_blend(ait_px_load(*q), c, (int)(a * 255.f + 0.5f)));
			}
		}
	}
}

static void draw_status(int p, const desc_t *d)
{
	const int top = 6;

	if (p == 0) {
		return;
	}
	/* one centered group: link slot, gap, battery */
	int lw = 12, gap = 5, bw = 21;
	int has_b = d->batt >= 0;
	int total = lw + (has_b ? gap + bw : 0);
	int x = 80 - total / 2;
	if (d->link == LINK_BT) {
		ait_icon_draw(&ait_icon_bt10, x + (lw - ait_icon_bt10.w) / 2, top, C_ICON);
	} else if (d->link == LINK_MUTE) {
		ait_icon_draw(&ait_icon_mute10, x, top, C_ICON);
	} else if (d->link >= LINK_WIFI1) {
		draw_wifi(x, top, d->link - LINK_WIFI1 + 1);
	}
	if (has_b) {
		draw_battery(x + lw + gap, top + 1, d);
	}
}

static void draw_disc(const desc_t *d)
{
	bool held = d->disc == DISC_POWER || d->disc == DISC_RESET;
	float cx = 79.5f, cy = d->disc_cy, r = held ? 26.f : 32.f;  /* 40 % of the panel across */
	bool done = d->disc == DISC_DONE;
	uint16_t ring = done ? C_DONE : C_ACCENT;

	ait_disc(cx, cy, r, done ? C_DONE : C_FOCUS);
	switch (d->disc) {
	case DISC_LINK:
		ait_icon_scaled(&ait_icon_link30, cx, cy, 0.72f, C_TEXT);
		break;
	case DISC_DONE:
		ait_icon_scaled(&ait_icon_check30, cx, cy, 0.85f, C_TEXT);
		break;
	case DISC_POWER:
		ait_icon_scaled(&ait_icon_power16, cx, cy, 1.6f, C_TEXT);
		break;
	case DISC_RESET:
		ait_icon_scaled(&ait_icon_link30, cx, cy, 0.6f, C_TEXT);
		break;
	default:
		break;
	}
	if (held) {
		/* the ring fills around the held control */
		ait_ring(cx, cy, r + 7.f, 4.f, C_FOCUS);
		ait_arc(cx, cy, r + 7.f, 4.f, d->arc / 100.f, C_TEXT);
	} else {
		ait_ring(cx, cy, r + 7.f, 4.f, ring);
	}
}

static void draw_dot(void)
{
	/* a thin dark edge so it reads over a bright eye */
	ait_disc(ait_dot_cx, ait_dot_cy, ait_dot_r + 1.5f, C_BLACK);
	ait_disc(ait_dot_cx, ait_dot_cy, ait_dot_r, AIT_DOT_COLOR);
}

/* Mirrors the mic dot's place across the vertical axis, on the other eye: bottom inner corner. */
static void draw_cam(void)
{
	float cx = 159.f - ait_dot_cx, cy = ait_dot_cy, r = CAM_R;
	ait_disc(cx, cy, r + 1.5f, C_BLACK);
	ait_disc(cx, cy, r, AIT_CAM_COLOR);
	ait_icon_scaled(&ait_icon_camera24, cx, cy, 0.72f, 0xFFFF);
}

static void draw_indicators(const desc_t *d)
{
	if (d->dot) {
		draw_dot();
	}
	if (d->cam) {
		draw_cam();
	}
}

void ait_scene_draw_indicators(int p, uint16_t *fb)
{
	ait_gfx_target(fb);
	draw_indicators(&S.cur[p]);
}

void ait_scene_draw_over(int p, uint16_t *fb)
{
	const desc_t *d = &S.cur[p];

	ait_gfx_target(fb);
	draw_status(p, d);
	draw_indicators(d);
}

void ait_scene_draw(int p, uint16_t *fb)
{
	const desc_t *d = &S.cur[p];

	ait_gfx_target(fb);
	ait_clear(C_BLACK);
	if (d->kind != P_BLANK) {
		if (d->kind == P_FACE && d->nlines == 0 && d->disc == DISC_NONE) {
			draw_eye(&d->eye);
		}
		if (d->kind == P_DISC || d->disc != DISC_NONE) {
			draw_disc(d);
		}
		for (int i = 0; i < d->nlines; i++) {
			text_line(&d->line[i]);
		}
		draw_status(p, d);
	}
	draw_indicators(d);
}
