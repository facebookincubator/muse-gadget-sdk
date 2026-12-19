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

/* Host checks for the motion logic (core/): the saved axis map, the sensors.read payload, the privacy light's
 * precedence and the motor's duty cap. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aitoy_motion_core.h"

static int fails;

#define CHECK(c, ...)                                                                                                 \
	do {                                                                                                          \
		if (!(c)) {                                                                                           \
			fails++;                                                                                      \
			printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                   \
			printf(__VA_ARGS__);                                                                          \
			printf("\n");                                                                                 \
		}                                                                                                     \
	} while (0)

static am_vec_t V(float x, float y, float z)
{
	return (am_vec_t){x, y, z};
}

static void test_map(void)
{
	uint16_t map;
	char s[16];
	CHECK(am_map_parse("+x+y+z", &map) && map == AM_MAP_IDENTITY, "identity parse %04x", map);
	CHECK(am_map_parse("-y, +x, +z", &map), "parse with commas");
	am_map_text(map, s, sizeof(s));
	CHECK(!strcmp(s, "-y+x+z"), "text %s", s);
	am_vec_t b = am_map(map, V(0.1f, 0.2f, 0.3f));
	CHECK(fabsf(b.x + 0.2f) < 1e-6f && fabsf(b.y - 0.1f) < 1e-6f && fabsf(b.z - 0.3f) < 1e-6f, "map applies");
	CHECK(!am_map_parse("+x+x+z", &map), "a repeated axis is refused");
	CHECK(!am_map_parse("x+y+z", &map), "a missing sign is refused");
	CHECK(!am_map_parse("+x+y", &map), "two axes are refused");
	b = am_map(0, V(1, 2, 3));
	CHECK(b.x == 1 && b.y == 2 && b.z == 3, "0 is identity");
	/* a sensor mounted with its x up and its z toward the person: board y = +sx, board z = +sz, board x = y cross z */
	CHECK(am_map_from_cal(V(1, 0, 0), V(0, 0, 1), &map), "cal");
	am_map_text(map, s, sizeof(s));
	CHECK(!strcmp(s, "-y+x+z"), "cal map %s", s);
	/* every orientation of the sensor maps both cal poses back to the board's */
	const am_vec_t axes[6] = {V(1, 0, 0), V(-1, 0, 0), V(0, 1, 0), V(0, -1, 0), V(0, 0, 1), V(0, 0, -1)};
	for (int u = 0; u < 6; u++) {
		for (int f = 0; f < 6; f++) {
			if (u / 2 == f / 2) {
				continue;
			}
			CHECK(am_map_from_cal(axes[u], axes[f], &map), "cal %d %d", u, f);
			am_vec_t up = am_map(map, axes[u]), face = am_map(map, axes[f]);
			CHECK(up.y > 0.99f && face.z > 0.99f, "cal %d %d maps back", u, f);
			/* right-handed: the board x axis is y cross z of the sensor frame */
			am_vec_t sx = V(1, 0, 0), sy = V(0, 1, 0), sz = V(0, 0, 1);
			am_vec_t bx = am_map(map, sx), by = am_map(map, sy), bz = am_map(map, sz);
			float det = bx.x * (by.y * bz.z - by.z * bz.y) - bx.y * (by.x * bz.z - by.z * bz.x) +
				    bx.z * (by.x * bz.y - by.y * bz.x);
			CHECK(det > 0.99f, "cal %d %d is a rotation (det %f)", u, f, det);
		}
	}
	CHECK(!am_map_from_cal(V(0.7f, 0.7f, 0), V(0, 0, 1), &map), "a tilted cal pose is refused");
}

static void test_json(void)
{
	char s[640];
	am_fmt(s, sizeof(s), -0.049f, 2);
	CHECK(!strcmp(s, "-0.05"), "fmt %s", s);
	am_fmt(s, sizeof(s), -0.004f, 2);
	CHECK(!strcmp(s, "0.00"), "fmt %s", s);
	am_fmt(s, sizeof(s), 12.5f, 0);
	CHECK(!strcmp(s, "13"), "fmt %s", s);
	am_fmt(s, sizeof(s), 1.0f, 2);
	CHECK(!strcmp(s, "1.00"), "fmt %s", s);
	am_t m;
	am_init(&m);
	int n = am_sensors_json(&m, 1000, s, sizeof(s));
	CHECK(n > 0 && strstr(s, "\"orientation\":null") && strstr(s, "\"accel_x\":null"), "no reading: nulls (%s)", s);
	am_sample(&m, V(-0.02f, 0.98f, 0.10f), 1000);
	am_double_tap(&m, 1500);
	n = am_sensors_json(&m, 4200, s, sizeof(s));
	CHECK(n > 0, "json fits");
	CHECK(strstr(s, "\"orientation\":{\"value\":\"upright\",\"unit\":\"pose\",\"age_s\":3}") != NULL, "orientation: %s", s);
	CHECK(strstr(s, "\"accel_x\":{\"value\":-0.02,\"unit\":\"g\",\"age_s\":3}") != NULL, "accel_x: %s", s);
	CHECK(strstr(s, "\"double_taps\":{\"value\":1,\"unit\":\"count\",\"age_s\":0}") != NULL, "taps: %s", s);
	CHECK(s[0] == '{' && s[n - 1] == '}' && !strstr(s, "{,"), "shape: %s", s);
	CHECK(am_sensors_json(&m, 4200, s, 40) == -1, "too small a buffer is refused");
	printf("sensors.read payload: %s\n", (am_sensors_json(&m, 4200, s, sizeof(s)), s));
}

/* The red LED is the privacy light: solid over everything else while the mic or the camera is live. */
static void test_leds(void)
{
	al_t l;
	al_in_t in = {0};
	uint32_t next;
	al_init(&l);
	al_eval(&l, &in, 0, &next);
	CHECK(!l.red && !l.green && next == AM_NEVER, "idle on battery is dark");
	in.privacy = true;
	al_eval(&l, &in, 10, &next);
	CHECK(l.red && !strcmp(l.red_why, "privacy"), "privacy is solid red");
	/* low battery under privacy: still solid */
	in.battery_known = true;
	in.battery = 8;
	al_eval(&l, &in, 20, &next);
	CHECK(l.red, "privacy wins over low battery");
}

/* The motor's duty never passes the cap (LDO_3V3 also feeds the panels), whatever strength comes in. */
static void test_duty(void)
{
	CHECK(ah_duty_pct(100) == AH_DUTY_MAX_PCT && ah_duty_pct(1) == AH_DUTY_MIN_PCT && ah_duty_pct(0) == AH_DUTY_MIN_PCT,
	      "duty range");
	for (int i = 0; i <= 255; i++) {
		CHECK(ah_duty_pct((uint8_t)i) <= AH_DUTY_MAX_PCT, "duty cap at %d", i);
	}
}

int main(void)
{
	test_map();
	test_json();
	test_leds();
	test_duty();
	if (fails) {
		printf("%d check(s) FAILED\n", fails);
		return 1;
	}
	printf("motion core: all checks passed\n");
	return 0;
}
