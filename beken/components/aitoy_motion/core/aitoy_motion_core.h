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
 * The AI Toy's (AIT1) motion logic, portable: plain C, no SDK, driven by the
 * board code (aitoy_gsensor.c, aitoy_leds.c, aitoy_haptics.c) and by the host
 * checks (host/run.sh).
 *
 *   am_*   accelerometer readings -> pose, tilt, moving/still, shake, raise,
 *          double-tap counters, the eyes' gaze, the sensors.read payload
 *   al_*   the two status LEDs: privacy, charging, low battery
 *   ah_*   the motor's drive (strength -> PWM duty under the cap) and the
 *          vib words' translation to the haptics core's console words
 */
#ifndef AITOY_MOTION_CORE_H
#define AITOY_MOTION_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AM_NEVER 0xFFFFFFFFu

/* ---- accelerometer ---------------------------------------------------------
 * Board axes, as a person facing the eyes sees the toy standing upright: +x to
 * their right, +y up, +z out of the screens toward them. Readings in g as an
 * accelerometer reports them: +1 g on the axis that points up. */
typedef struct {
	float x, y, z;
} am_vec_t;

typedef enum {
	AM_POSE_TILTED = 0,     /* between the six */
	AM_POSE_UPRIGHT,
	AM_POSE_UPSIDE_DOWN,
	AM_POSE_FACE_UP,        /* screens to the sky */
	AM_POSE_FACE_DOWN,
	AM_POSE_ON_LEFT_SIDE,   /* the side on the person's left is down */
	AM_POSE_ON_RIGHT_SIDE,
	AM_POSE_COUNT,
} am_pose_t;

/* Events am_sample / am_activity / am_double_tap return (bits). */
enum {
	AM_EV_SHAKE = 0x01,
	AM_EV_RAISE = 0x02,     /* picked up after resting */
	AM_EV_DOUBLE_TAP = 0x04,
	AM_EV_POSE = 0x08,      /* the settled pose changed */
	AM_EV_MOVING = 0x10,
	AM_EV_STILL = 0x20,
};

#define AM_MOVE_HOLD_MS 2000        /* moving until this long without motion */
#define AM_MOVE_G 0.10f             /* dynamic acceleration that counts as motion */
#define AM_STEP_G 0.06f             /* change between two samples that counts as motion */
#define AM_SHAKE_G 0.80f            /* a shake's peaks, dynamic, on one axis */
#define AM_SHAKE_PEAKS 4            /* alternating peaks... */
#define AM_SHAKE_WINDOW_MS 1500     /* ...within this */
#define AM_SHAKE_GAP_MS 600         /* a slower swing starts over */
#define AM_SHAKE_QUIET_MS 1500      /* after a shake, the next one counts from here */
#define AM_RAISE_REST_MS 10000      /* resting this long arms a raise */
#define AM_RAISE_WINDOW_MS 1500     /* the turn must come within this of the first motion */
#define AM_RAISE_DEG 25.f           /* and turn the toy this far */
#define AM_TAP_DEBOUNCE_MS 400      /* one double tap per this */
#define AM_POSE_HOLD_MS 300         /* a pose counts once held this long */
#define AM_GRAV_TAU_MS 400.f        /* gravity: the readings low-passed */
#define AM_GAP_RESET_MS 1000        /* a gap this long between samples: gravity starts from the new one */

typedef struct {
	am_vec_t a, prev, grav;      /* the last reading, the one before, gravity */
	uint32_t a_at;               /* when the last reading was taken (ms) */
	bool have;
	bool moving;
	uint32_t moved_at, still_at;
	am_pose_t pose, cand;
	uint32_t cand_at;
	/* shake */
	uint8_t peaks, peak_axis;
	int8_t peak_sign;
	uint32_t peak_at, first_peak_at, shake_quiet_until;
	/* raise */
	bool raise_armed;
	am_vec_t raise_from;
	uint32_t raise_until;
	uint32_t tap_at;
	bool tapped;
	/* counters since boot */
	uint32_t double_taps, shakes, raises, activity, samples;
} am_t;

void am_init(am_t *m);
/* A reading (board axes, g) at now. Returns AM_EV_* bits. */
unsigned am_sample(am_t *m, am_vec_t a, uint32_t now);
/* The sensor's own motion interrupt fired. */
unsigned am_activity(am_t *m, uint32_t now);
/* The sensor's double-tap (click) engine fired. */
unsigned am_double_tap(am_t *m, uint32_t now);
/* Time passes with no samples (moving -> still after AM_MOVE_HOLD_MS). *next_ms: when to call again. */
unsigned am_tick(am_t *m, uint32_t now, uint32_t *next_ms);

am_pose_t am_pose_of(am_vec_t a);
const char *am_pose_name(am_pose_t p);
/* Degrees: tilt from upright (0-180), lean to the person's right (+) / left (-), lean back (+, screens up) / forward. */
void am_angles(am_vec_t a, float *tilt, float *lean_right, float *lean_back);
/* The eyes' offset toward the tilt from upright, px (panel coordinates: +x right, +y down); 0, 0 once the toy
 * leans past ~70 degrees (lying on the desk, on a side, upside down): only a standing toy looks around. */
void am_gaze(am_vec_t grav, float *gx, float *gy);

/* Sensor axes -> board axes. map: bit 15 set (a valid map); for board axis i (x, y, z) bits 3i..3i+1 the sensor
 * axis (0 x, 1 y, 2 z), bit 3i+2 negate. 0 means identity. */
#define AM_MAP_IDENTITY 0x8088u
am_vec_t am_map(uint16_t map, am_vec_t sensor);
bool am_map_parse(const char *s, uint16_t *map);      /* "+x+y+z", "-y,+x,+z", "-y +x +z" */
void am_map_text(uint16_t map, char *out, size_t n);  /* "+x+y+z" */
/* The map from two sensor readings: the toy standing upright, then lying face up. */
bool am_map_from_cal(am_vec_t upright, am_vec_t face_up, uint16_t *map);

/* "1.25", "-0.05", "3" (decimals 0-3); the board's printf has no %f. Returns the length. */
int am_fmt(char *out, size_t n, float v, int decimals);

/* The sensors.read payload object (readings as {value, unit, age_s}, AGENTS.md "Adding a command"):
 * accel_x/y/z (g), tilt and lean_right/lean_back (deg), orientation and motion (text), still_for (s), and the
 * double_taps/shakes/raises counters. now - m->a_at gives age_s; with no reading, every reading is null.
 * Returns the length written, or -1 if it didn't fit. */
int am_sensors_json(const am_t *m, uint32_t now, char *buf, size_t n);

/* ---- LEDs (a red and a green single-color LED) ------------------------------ */
#define AL_LOW_PCT 10               /* the low battery warning */
#define AL_LOW_FLASH_MS 80
#define AL_LOW_PERIOD_MS 30000
#define AL_CHARGE_ON_MS 1500        /* charging: 1.5 s on, 1.5 s off (no PWM on P41 for a breath) */
#define AL_CHARGE_PERIOD_MS 3000
#define AL_CONNECT_STEP_MS 150      /* app connect on battery: green x2 */

typedef struct {
	bool usb;                   /* 5V_DET */
	bool full;                  /* the charger says full (FULL_DET low) */
	bool battery_known;
	uint8_t battery;            /* % */
	bool privacy;               /* the mic or the camera is live */
	bool ready;                 /* the Muse app is ready */
} al_in_t;

typedef struct {
	bool ready_seen, was_ready, was_low;
	uint32_t connect_at, low_at;
	bool connect;
	int8_t force_red, force_green;  /* -1 automatic, 0 off, 1 on (bench builds' led word) */
	bool red, green;
	const char *red_why, *green_why;
} al_t;

void al_init(al_t *l);
/* Works out both LEDs at now into l->red / l->green (and why). *next_ms: when they change by themselves. */
void al_eval(al_t *l, const al_in_t *in, uint32_t now, uint32_t *next_ms);

/* ---- motor ------------------------------------------------------------------ */
#define AH_DUTY_MIN_PCT 30          /* the weakest duty that spins the motor */
#define AH_DUTY_MAX_PCT 70          /* the cap: never full drive from LDO_3V3, which also feeds the panels */
/* PWM duty % for a strength 1-100 (0: the weakest). */
uint8_t ah_duty_pct(uint8_t strength);
/* The vib words: "vib tap", "vib 120", "vib stop" -> the haptics core's "vib=preset,tap", "vib=pulse,120",
 * "vib=stop" (an optional ,PCT kept); "vib?" and "vib=..." pass through. false: not a vib word for the core
 * (on/off and empty are the board's). */
bool ah_vib_word(const char *line, char *out, size_t n);

#ifdef __cplusplus
}
#endif

#endif
