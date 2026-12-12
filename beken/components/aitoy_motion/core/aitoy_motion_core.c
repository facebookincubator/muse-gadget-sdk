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

/* The AI Toy's portable motion logic: see aitoy_motion_core.h. */
#include "aitoy_motion_core.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RAD2DEG 57.2957795f

static float clampf(float v, float lo, float hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static float vlen(am_vec_t v)
{
	return sqrtf(v.x * v.x + v.y * v.y + v.z * v.z);
}

static am_vec_t vsub(am_vec_t a, am_vec_t b)
{
	return (am_vec_t){a.x - b.x, a.y - b.y, a.z - b.z};
}

static float comp(am_vec_t v, int i)
{
	return i == 0 ? v.x : i == 1 ? v.y : v.z;
}

/* The axis with the largest magnitude. */
static int dominant(am_vec_t v)
{
	float ax = fabsf(v.x), ay = fabsf(v.y), az = fabsf(v.z);
	return ax >= ay && ax >= az ? 0 : ay >= az ? 1 : 2;
}

static bool after(uint32_t now, uint32_t t)
{
	return (int32_t)(now - t) >= 0;
}

/* ---- accelerometer ---------------------------------------------------------- */

void am_init(am_t *m)
{
	memset(m, 0, sizeof(*m));
	m->pose = m->cand = AM_POSE_TILTED;
}

am_pose_t am_pose_of(am_vec_t a)
{
	static const am_pose_t by_axis[3][2] = {
		{AM_POSE_ON_RIGHT_SIDE, AM_POSE_ON_LEFT_SIDE},   /* -x up: the right side is down */
		{AM_POSE_UPSIDE_DOWN, AM_POSE_UPRIGHT},
		{AM_POSE_FACE_DOWN, AM_POSE_FACE_UP},
	};
	float mag = vlen(a);
	if (mag < 0.5f || mag > 1.6f) {
		return AM_POSE_TILTED;   /* falling or shaking: no gravity to read */
	}
	int i = dominant(a);
	float c = comp(a, i);
	if (fabsf(c) < 0.8f * mag) {
		return AM_POSE_TILTED;
	}
	return by_axis[i][c > 0];
}

const char *am_pose_name(am_pose_t p)
{
	static const char *const names[AM_POSE_COUNT] = {"tilted", "upright", "upside_down", "face_up", "face_down",
							 "on_left_side", "on_right_side"};
	return (unsigned)p < AM_POSE_COUNT ? names[p] : "?";
}

void am_angles(am_vec_t a, float *tilt, float *lean_right, float *lean_back)
{
	float mag = vlen(a);
	if (mag < 1e-3f) {
		*tilt = *lean_right = *lean_back = 0.f;
		return;
	}
	*tilt = acosf(clampf(a.y / mag, -1.f, 1.f)) * RAD2DEG;
	*lean_right = atan2f(-a.x, a.y) * RAD2DEG;
	*lean_back = atan2f(a.z, a.y) * RAD2DEG;
}

void am_gaze(am_vec_t g, float *gx, float *gy)
{
	float tilt, right, back;
	float mag = vlen(g);
	if (mag < 0.5f || g.y < 0.3f * mag) {
		*gx = *gy = 0.f;   /* lying down, upside down or falling: look straight out */
		return;
	}
	am_angles(g, &tilt, &right, &back);
	*gx = clampf(right / 35.f, -1.f, 1.f) * 9.f;
	*gy = clampf(-back / 35.f, -1.f, 1.f) * 7.f;
}

static unsigned motion(am_t *m, uint32_t now)
{
	unsigned ev = 0;
	if (!m->moving) {
		m->moving = true;
		ev |= AM_EV_MOVING;
		if (now - m->still_at >= AM_RAISE_REST_MS && m->have) {
			m->raise_armed = true;
			m->raise_from = m->grav;
			m->raise_until = now + AM_RAISE_WINDOW_MS;
		}
	}
	m->moved_at = now;
	return ev;
}

static unsigned shake(am_t *m, am_vec_t d, uint32_t now, int depth)
{
	if (!after(now, m->shake_quiet_until)) {
		return 0;
	}
	if (m->peaks && now - m->peak_at > AM_SHAKE_GAP_MS) {
		m->peaks = 0;   /* too slow a swing: start over from this sample */
	}
	if (!m->peaks) {
		int i = dominant(d);
		float c = comp(d, i);
		if (fabsf(c) >= AM_SHAKE_G) {
			m->peaks = 1;
			m->peak_axis = (uint8_t)i;
			m->peak_sign = c > 0 ? 1 : -1;
			m->peak_at = m->first_peak_at = now;
		}
		return 0;
	}
	float v = comp(d, m->peak_axis);
	int8_t s = v > 0 ? 1 : -1;
	if (fabsf(v) < AM_SHAKE_G || s == m->peak_sign) {
		return 0;
	}
	m->peaks++;
	m->peak_sign = s;
	m->peak_at = now;
	if (m->peaks < AM_SHAKE_PEAKS) {
		return 0;
	}
	if (now - m->first_peak_at <= AM_SHAKE_WINDOW_MS) {
		m->peaks = 0;
		m->shakes++;
		m->shake_quiet_until = now + AM_SHAKE_QUIET_MS;
		return AM_EV_SHAKE;
	}
	m->peaks = 0;   /* four peaks, too spread out: this one starts a new count */
	return depth ? 0 : shake(m, d, now, 1);
}

static unsigned raise_check(am_t *m, uint32_t now)
{
	if (!m->raise_armed) {
		return 0;
	}
	if (after(now, m->raise_until)) {
		m->raise_armed = false;
		return 0;
	}
	float a = vlen(m->grav), b = vlen(m->raise_from);
	if (a < 0.5f || b < 0.5f) {
		return 0;
	}
	float c = (m->grav.x * m->raise_from.x + m->grav.y * m->raise_from.y + m->grav.z * m->raise_from.z) / (a * b);
	if (c > cosf(AM_RAISE_DEG / RAD2DEG)) {
		return 0;
	}
	m->raise_armed = false;
	m->raises++;
	return AM_EV_RAISE;
}

static unsigned pose_check(am_t *m, uint32_t now)
{
	am_pose_t p = am_pose_of(m->grav);
	if (p != m->cand) {
		m->cand = p;
		m->cand_at = now;
	}
	if (p != m->pose && (!m->moving || now - m->cand_at >= AM_POSE_HOLD_MS)) {
		m->pose = p;
		return AM_EV_POSE;
	}
	return 0;
}

unsigned am_tick(am_t *m, uint32_t now, uint32_t *next_ms)
{
	unsigned ev = 0;
	if (m->moving && now - m->moved_at >= AM_MOVE_HOLD_MS) {
		m->moving = false;
		m->still_at = now;
		m->peaks = 0;
		ev |= AM_EV_STILL;
	}
	if (next_ms) {
		*next_ms = m->moving ? AM_MOVE_HOLD_MS - (now - m->moved_at) : AM_NEVER;
	}
	return ev;
}

unsigned am_sample(am_t *m, am_vec_t a, uint32_t now)
{
	unsigned ev = 0;
	bool gap = !m->have || now - m->a_at >= AM_GAP_RESET_MS;
	m->prev = gap ? a : m->a;
	if (gap) {
		m->grav = a;
	} else {
		float dt = (float)(now - m->a_at);
		float k = dt / (dt + AM_GRAV_TAU_MS);
		m->grav.x += (a.x - m->grav.x) * k;
		m->grav.y += (a.y - m->grav.y) * k;
		m->grav.z += (a.z - m->grav.z) * k;
	}
	m->a = a;
	m->a_at = now;
	m->have = true;
	m->samples++;
	am_vec_t d = vsub(a, m->grav);
	if (!gap && (vlen(d) > AM_MOVE_G || vlen(vsub(a, m->prev)) > AM_STEP_G)) {
		ev |= motion(m, now);
	}
	ev |= shake(m, d, now, 0);
	ev |= raise_check(m, now);
	ev |= pose_check(m, now);
	ev |= am_tick(m, now, NULL);
	return ev;
}

unsigned am_activity(am_t *m, uint32_t now)
{
	m->activity++;
	return motion(m, now);
}

unsigned am_double_tap(am_t *m, uint32_t now)
{
	if (m->tapped && now - m->tap_at < AM_TAP_DEBOUNCE_MS) {
		return 0;
	}
	m->tapped = true;
	m->tap_at = now;
	m->double_taps++;
	return AM_EV_DOUBLE_TAP | motion(m, now);
}

/* ---- axis map --------------------------------------------------------------- */

am_vec_t am_map(uint16_t map, am_vec_t s)
{
	float in[3] = {s.x, s.y, s.z}, out[3];
	if (!(map & 0x8000u)) {
		map = AM_MAP_IDENTITY;
	}
	for (int i = 0; i < 3; i++) {
		unsigned f = (map >> (3 * i)) & 7u;
		float v = in[(f & 3u) > 2 ? 2 : (f & 3u)];
		out[i] = (f & 4u) ? -v : v;
	}
	return (am_vec_t){out[0], out[1], out[2]};
}

bool am_map_parse(const char *s, uint16_t *map)
{
	uint16_t m = 0x8000u;
	unsigned seen = 0;
	for (int i = 0; i < 3; i++) {
		while (*s == ' ' || *s == ',') {
			s++;
		}
		bool neg = *s == '-';
		if (*s != '+' && *s != '-') {
			return false;
		}
		s++;
		int ax = *s == 'x' ? 0 : *s == 'y' ? 1 : *s == 'z' ? 2 : -1;
		if (ax < 0 || (seen & (1u << ax))) {
			return false;
		}
		seen |= 1u << ax;
		s++;
		m |= (uint16_t)(((unsigned)ax | (neg ? 4u : 0u)) << (3 * i));
	}
	while (*s == ' ') {
		s++;
	}
	if (*s) {
		return false;
	}
	*map = m;
	return true;
}

void am_map_text(uint16_t map, char *out, size_t n)
{
	char t[8];
	if (!(map & 0x8000u)) {
		map = AM_MAP_IDENTITY;
	}
	for (int i = 0; i < 3; i++) {
		unsigned f = (map >> (3 * i)) & 7u;
		t[2 * i] = (f & 4u) ? '-' : '+';
		t[2 * i + 1] = "xyzz"[f & 3u];
	}
	t[6] = 0;
	snprintf(out, n, "%s", t);
}

/* The axis a resting reading points up along: index, sign; false if it isn't near one. */
static bool rest_axis(am_vec_t v, int *axis, int *sign)
{
	float mag = vlen(v);
	if (mag < 0.7f || mag > 1.3f) {
		return false;
	}
	int i = dominant(v);
	float c = comp(v, i);
	if (fabsf(c) < 0.8f * mag) {
		return false;
	}
	*axis = i;
	*sign = c > 0 ? 1 : -1;
	return true;
}

bool am_map_from_cal(am_vec_t upright, am_vec_t face_up, uint16_t *map)
{
	int ay, sy, az, sz;
	if (!rest_axis(upright, &ay, &sy) || !rest_axis(face_up, &az, &sz) || ay == az) {
		return false;
	}
	/* board x = y cross z (right-handed); e_i x e_j = +e_k when (i, j, k) is cyclic */
	int ax = 3 - ay - az;
	int sx = sy * sz * (((ay + 1) % 3 == az) ? 1 : -1);
	*map = (uint16_t)(0x8000u | ((unsigned)ax | (sx < 0 ? 4u : 0u)) | (((unsigned)ay | (sy < 0 ? 4u : 0u)) << 3) |
			  (((unsigned)az | (sz < 0 ? 4u : 0u)) << 6));
	return true;
}

/* ---- the sensors.read payload ----------------------------------------------- */

int am_fmt(char *out, size_t n, float v, int decimals)
{
	static const long scale[] = {1, 10, 100, 1000};
	decimals = decimals < 0 ? 0 : decimals > 3 ? 3 : decimals;
	if (!(v == v)) {
		v = 0.f;   /* NaN */
	}
	long r = (long)(v * (float)scale[decimals] + (v >= 0 ? 0.5f : -0.5f));
	bool neg = r < 0;
	if (neg) {
		r = -r;
	}
	if (!decimals) {
		return snprintf(out, n, "%s%ld", neg ? "-" : "", r);
	}
	return snprintf(out, n, "%s%ld.%0*ld", neg ? "-" : "", r / scale[decimals], decimals, r % scale[decimals]);
}

typedef struct {
	char *buf;
	size_t n, o;
	bool ok;
} jw_t;

static void jput(jw_t *w, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void jput(jw_t *w, const char *fmt, ...)
{
	if (!w->ok) {
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	int k = vsnprintf(w->buf + w->o, w->n - w->o, fmt, ap);
	va_end(ap);
	if (k < 0 || (size_t)k >= w->n - w->o) {
		w->ok = false;
		return;
	}
	w->o += (size_t)k;
}

static void jnum(jw_t *w, const char *name, bool have, float v, int decimals, const char *unit, uint32_t age_s)
{
	char num[24];
	jput(w, "%s\"%s\":", w->o > 1 ? "," : "", name);
	if (!have) {
		jput(w, "null");
		return;
	}
	am_fmt(num, sizeof(num), v, decimals);
	jput(w, "{\"value\":%s,\"unit\":\"%s\",\"age_s\":%u}", num, unit, (unsigned)age_s);
}

static void jtext(jw_t *w, const char *name, bool have, const char *v, const char *unit, uint32_t age_s)
{
	jput(w, "%s\"%s\":", w->o > 1 ? "," : "", name);
	if (!have) {
		jput(w, "null");
		return;
	}
	jput(w, "{\"value\":\"%s\",\"unit\":\"%s\",\"age_s\":%u}", v, unit, (unsigned)age_s);
}

int am_sensors_json(const am_t *m, uint32_t now, char *buf, size_t n)
{
	jw_t w = {buf, n, 0, n > 0};
	bool h = m->have;
	uint32_t age = h ? (now - m->a_at) / 1000u : 0;
	float tilt = 0, right = 0, back = 0;
	if (h) {
		am_angles(m->grav, &tilt, &right, &back);
	}
	jput(&w, "{");
	jtext(&w, "orientation", h, am_pose_name(m->pose), "pose", age);
	jnum(&w, "tilt", h, tilt, 0, "deg", age);
	jnum(&w, "lean_right", h, right, 0, "deg", age);
	jnum(&w, "lean_back", h, back, 0, "deg", age);
	jnum(&w, "accel_x", h, m->a.x, 2, "g", age);
	jnum(&w, "accel_y", h, m->a.y, 2, "g", age);
	jnum(&w, "accel_z", h, m->a.z, 2, "g", age);
	jtext(&w, "motion", h, m->moving ? "moving" : "still", "state", 0);
	jnum(&w, "still_for", h, m->moving ? 0.f : (float)((now - m->still_at) / 1000u), 0, "s", 0);
	jnum(&w, "double_taps", h, (float)m->double_taps, 0, "count", 0);
	jnum(&w, "shakes", h, (float)m->shakes, 0, "count", 0);
	jnum(&w, "raises", h, (float)m->raises, 0, "count", 0);
	jput(&w, "}");
	return w.ok ? (int)w.o : -1;
}

/* ---- LEDs ------------------------------------------------------------------- */

void al_init(al_t *l)
{
	memset(l, 0, sizeof(*l));
	l->force_red = l->force_green = -1;
	l->red_why = l->green_why = "off";
}

static void soonest(uint32_t *next, uint32_t ms)
{
	if (ms < *next) {
		*next = ms;
	}
}

void al_eval(al_t *l, const al_in_t *in, uint32_t now, uint32_t *next_ms)
{
	uint32_t next = AM_NEVER;
	if (in->ready && !l->was_ready && !in->usb) {
		l->connect = true;   /* idle on battery is dark; an app connect shows green x2 once */
		l->connect_at = now;
	}
	l->was_ready = in->ready;
	bool low = !in->usb && in->battery_known && in->battery <= AL_LOW_PCT;
	if (low && !l->was_low) {
		l->low_at = now;
	}
	l->was_low = low;

	if (in->privacy) {
		l->red = true;   /* the privacy light: solid while the mic or camera is live, over everything */
		l->red_why = "privacy";
	} else if (low) {
		uint32_t ph = (now - l->low_at) % AL_LOW_PERIOD_MS;
		l->red = ph < AL_LOW_FLASH_MS;
		l->red_why = "low battery";
		soonest(&next, l->red ? AL_LOW_FLASH_MS - ph : AL_LOW_PERIOD_MS - ph);
	} else {
		l->red = false;
		l->red_why = "off";
	}

	if (l->connect) {
		uint32_t t = now - l->connect_at;
		if (t >= 4 * AL_CONNECT_STEP_MS || in->usb) {
			l->connect = false;
		} else {
			l->green = (t / AL_CONNECT_STEP_MS) % 2 == 0;
			l->green_why = "app connected";
			soonest(&next, AL_CONNECT_STEP_MS - t % AL_CONNECT_STEP_MS);
		}
	}
	if (!l->connect) {
		if (in->usb && !in->full) {
			uint32_t ph = now % AL_CHARGE_PERIOD_MS;
			l->green = ph < AL_CHARGE_ON_MS;
			l->green_why = "charging";
			soonest(&next, l->green ? AL_CHARGE_ON_MS - ph : AL_CHARGE_PERIOD_MS - ph);
		} else if (in->usb) {
			l->green = true;
			l->green_why = "charged";
		} else {
			l->green = false;
			l->green_why = "off";
		}
	}
	if (l->force_red >= 0) {
		l->red = l->force_red;
		l->red_why = "bench";
	}
	if (l->force_green >= 0) {
		l->green = l->force_green;
		l->green_why = "bench";
	}
	*next_ms = next;
}

/* ---- motor ------------------------------------------------------------------ */

uint8_t ah_duty_pct(uint8_t strength)
{
	unsigned s = strength == 0 ? 1u : strength > 100 ? 100u : strength;
	return (uint8_t)(AH_DUTY_MIN_PCT + ((AH_DUTY_MAX_PCT - AH_DUTY_MIN_PCT) * s + 50u) / 100u);
}

bool ah_vib_word(const char *line, char *out, size_t n)
{
	if (strncmp(line, "vib", 3) != 0) {
		return false;
	}
	const char *a = line + 3;
	if (!*a || !strcmp(a, "?")) {
		snprintf(out, n, "vib?");
		return true;
	}
	if (*a == '=') {
		snprintf(out, n, "%s", line);
		return true;
	}
	if (*a != ' ') {
		return false;
	}
	while (*a == ' ') {
		a++;
	}
	if (!strcmp(a, "on") || !strcmp(a, "off") || !*a) {
		return false;
	}
	char arg[24], pct[8] = "";
	size_t k = strcspn(a, " ,");
	if (k >= sizeof(arg)) {
		k = sizeof(arg) - 1;
	}
	memcpy(arg, a, k);
	arg[k] = 0;
	const char *p = a + k;
	while (*p == ' ' || *p == ',') {
		p++;
	}
	if (*p) {
		snprintf(pct, sizeof(pct), ",%.5s", p);
	}
	if (!strcmp(arg, "stop")) {
		snprintf(out, n, "vib=stop");
	} else if (arg[0] >= '0' && arg[0] <= '9') {
		snprintf(out, n, "vib=pulse,%s%s", arg, pct);
	} else {
		snprintf(out, n, "vib=preset,%s%s", arg, pct);
	}
	return true;
}
