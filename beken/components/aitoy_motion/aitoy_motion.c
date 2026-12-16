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
 * The motion task and console words (docs/motion.md). One task, woken by the accelerometer's interrupt,
 * by the haptics core when a pattern's step is due, by a power off and by the LEDs' next change; it sleeps
 * otherwise. The accelerometer is read only while the toy moves (every 20 ms until it has been still 2 s).
 *
 * Words (UART: ap_cmd <word>; the Nordic UART line console too):
 *   vib <tap|double|long|ring|success|error|MS> [PCT]   a bench test through the haptics core; vib stop
 *   vib on|off                                         the gadget's own cues (saved); vib?  status
 *   motion?                                            pose, tilt, readings, counters, map
 *   motion log on|off | motion eyes on|off | motion tap N | motion regs | motion json
 *   motion map [+x+y+z] | motion cal up|face           the accelerometer's axes on the board (saved)
 *   led? | led red|green on|off|auto                   the LEDs; forcing them: bench builds only
 *   power.off [secs]                                   power off; secs (bench builds only): wake on the RTC
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <os/os.h>

#include "bk_private/bk_cli.h"

#include "aitoy_ui.h"
#include "mg_bk.h"

#include "aitoy_motion_priv.h"

#define TASK_PRIO 5
#define TASK_STACK 3072
#define POLL_MS 20                  /* 50 Hz while moving */
#define LOG_MS 250                  /* motion log: one line per this while moving */
#define FRESH_MS 1000               /* sensors.read reads the sensor when its last reading is older */

static beken_thread_t s_task;
static beken_semaphore_t s_sem;
static beken_mutex_t s_lock;        /* the accelerometer and s_am */
static volatile bool s_irq;
static bool s_gs_ok, s_started;
static am_t s_am;
static uint16_t s_map;
static uint32_t s_poll_at, s_log_at;
static bool s_log, s_eyes = true;
static float s_gaze[2];
static am_vec_t s_cal_up;
static bool s_cal_up_ok;
static bool s_read_want;            /* a sensors.read for this task to answer (under a critical section) */
static uint32_t s_read_call;

void aitoy_motion_kick(void)
{
	if (s_sem) {
		rtos_set_semaphore(&s_sem);
	}
}

static void gs_isr(void)
{
	s_irq = true;
	aitoy_motion_kick();
}

static uint32_t soonest(uint32_t a, uint32_t b)
{
	return a < b ? a : b;
}

/* ---- accelerometer ----------------------------------------------------------------- */

/* Under s_lock: one reading into the model. */
static unsigned sample_locked(uint32_t now)
{
	am_vec_t raw;
	if (!gs_read(&raw)) {
		return 0;
	}
	return am_sample(&s_am, am_map(s_map, raw), now);
}

static void line_status(char *o, size_t n)
{
	char ax[8], ay[8], az[8], m[8];
	float tilt, right, back;
	uint32_t now = mg_now_ms();
	am_angles(s_am.grav, &tilt, &right, &back);
	am_fmt(ax, sizeof(ax), s_am.a.x, 2);
	am_fmt(ay, sizeof(ay), s_am.a.y, 2);
	am_fmt(az, sizeof(az), s_am.a.z, 2);
	am_map_text(s_map, m, sizeof(m));
	snprintf(o, n,
		 "%s, tilt %d deg (lean right %d, back %d), x %s y %s z %s g (%u ms ago), %s %u s, double taps %u, shakes %u, "
		 "raises %u, motion irqs %u, samples %u, map %s, tap 0x%02x, eyes %s",
		 am_pose_name(s_am.pose), (int)(tilt + 0.5f), (int)(right + (right < 0 ? -0.5f : 0.5f)),
		 (int)(back + (back < 0 ? -0.5f : 0.5f)), ax, ay, az, (unsigned)(now - s_am.a_at),
		 s_am.moving ? "moving" : "still", s_am.moving ? 0u : (unsigned)((now - s_am.still_at) / 1000u),
		 (unsigned)s_am.double_taps, (unsigned)s_am.shakes, (unsigned)s_am.raises, (unsigned)s_am.activity,
		 (unsigned)s_am.samples, m, gs_tap(), s_eyes ? "on" : "off");
}

static void gaze_update(void)
{
	float gx, gy;
	if (!s_eyes) {
		return;
	}
	am_gaze(s_am.grav, &gx, &gy);
	if (gx - s_gaze[0] > 0.5f || s_gaze[0] - gx > 0.5f || gy - s_gaze[1] > 0.5f || s_gaze[1] - gy > 0.5f) {
		s_gaze[0] = gx;
		s_gaze[1] = gy;
		aitoy_ui_set_gaze(gx, gy);
	}
}

/* What the gestures do (outside the lock): a double tap or a raise wakes the eyes; a double tap on lit eyes and a
 * shake get the happy bounce (idle faces only). A gesture never confirms a pairing: only the confirm key does. */
static void act(unsigned ev)
{
	char s[300];
	if (ev & AM_EV_DOUBLE_TAP) {
		bool lit = aitoy_ui_screen_is_on();
		SAY("@motion double tap (%u)%s\r\n", (unsigned)s_am.double_taps, lit ? "" : ": eyes on");
		if (lit) {
			aitoy_ui_bounce();
		} else {
			aitoy_ui_screen(true);
		}
	}
	if (ev & AM_EV_SHAKE) {
		SAY("@motion shake (%u)\r\n", (unsigned)s_am.shakes);
		aitoy_ui_screen(true);
		aitoy_ui_bounce();
	}
	if (ev & AM_EV_RAISE) {
		SAY("@motion raise (%u)\r\n", (unsigned)s_am.raises);
		aitoy_ui_screen(true);
	}
	if (s_log && (ev & (AM_EV_POSE | AM_EV_MOVING | AM_EV_STILL))) {
		line_status(s, sizeof(s));
		SAY("@motion %s: %s\r\n", ev & AM_EV_STILL ? "still" : ev & AM_EV_MOVING ? "moving" : "pose", s);
	}
	if (ev & (AM_EV_POSE | AM_EV_MOVING | AM_EV_STILL)) {
		gaze_update();
	}
}

static uint32_t motion_service(uint32_t now)
{
	unsigned ev = 0, g;
	uint32_t next;
	char s[300];
	rtos_lock_mutex(&s_lock);
	if (s_irq) {
		s_irq = false;
		g = gs_events();
		if (g & GS_TAP2) {
			ev |= am_double_tap(&s_am, now);
		}
		if (g & GS_ACT) {
			ev |= am_activity(&s_am, now);
		}
		if (ev & AM_EV_MOVING) {
			s_poll_at = now;
		}
	}
	if (s_am.moving && (int32_t)(now - s_poll_at) >= 0) {
		ev |= sample_locked(now);
		g = gs_events();   /* a source latched between edges (the pin stays low until it's read) */
		if (g & GS_TAP2) {
			ev |= am_double_tap(&s_am, now);
		}
		if (g & GS_ACT) {
			ev |= am_activity(&s_am, now);
		}
		s_poll_at = now + POLL_MS;
		if (s_log && now - s_log_at >= LOG_MS) {
			s_log_at = now;
			line_status(s, sizeof(s));
			SAY("@motion %s\r\n", s);
		}
		gaze_update();
	}
	ev |= am_tick(&s_am, now, &next);
	if ((ev & AM_EV_STILL) && gs_int_active()) {
		gs_events();   /* nothing may stay latched at rest: the next motion must make an edge */
	}
	bool moving = s_am.moving;
	rtos_unlock_mutex(&s_lock);
	act(ev);
	return moving ? soonest(next, (int32_t)(s_poll_at - now) > 0 ? s_poll_at - now : 1) : next;
}

bool aitoy_motion_sensors_json(char *buf, size_t n)
{
	if (!s_gs_ok) {
		am_t none;
		am_init(&none);
		am_sensors_json(&none, 0, buf, n);
		return false;
	}
	rtos_lock_mutex(&s_lock);
	uint32_t now = mg_now_ms();
	if (!s_am.have || now - s_am.a_at > FRESH_MS) {
		sample_locked(now);
	}
	int k = am_sensors_json(&s_am, mg_now_ms(), buf, n);
	bool have = s_am.have;
	rtos_unlock_mutex(&s_lock);
	return k > 0 && have;
}

int aitoy_motion_read_later(uint32_t call)
{
	if (!s_task) {
		return -2;
	}
	uint32_t irq = rtos_enter_critical();
	bool busy = s_read_want;
	if (!busy) {
		s_read_call = call;
		s_read_want = true;
	}
	rtos_exit_critical(irq);
	if (busy) {
		return -1;
	}
	aitoy_motion_kick();
	return 0;
}

/* ---- the task ----------------------------------------------------------------------- */

static void task(beken_thread_arg_t arg)
{
	(void)arg;
	for (;;) {
		uint32_t irq = rtos_enter_critical();
		bool read = s_read_want;
		uint32_t call = s_read_call;
		s_read_want = false;
		rtos_exit_critical(irq);
		if (read) {
			aitoy_motion_read_answer(call);
		}
		uint32_t now = mg_now_ms();
		uint32_t wait = aitoy_haptics_service(now);
		aitoy_power_service();
		if (s_gs_ok) {
			wait = soonest(wait, motion_service(now));
		}
		wait = soonest(wait, aitoy_leds_service(now));
		rtos_get_semaphore(&s_sem, wait == AM_NEVER ? BEKEN_WAIT_FOREVER : (wait ? wait : 1));
	}
}

/* ---- console ------------------------------------------------------------------------ */

/* The axis map into the settings (the unit's, kept across owner changes): never written by a former owner's Nordic
 * UART line after a change, checked and written in one hold of the owner lock (every owner change takes it). False:
 * refused. */
static bool save_map(uint16_t m)
{
	mg_bk_motion_settings_t ms;
	mg_bk_setup_owner_lock();
	bool ok = mg_bk_console_owner_ok();
	if (ok) {
		s_map = m;
		mg_bk_motion_settings(&ms);
		ms.motion_map = m;
		mg_bk_set_motion_settings(&ms);
	}
	mg_bk_setup_owner_unlock();
	if (!ok) {
		SAY("@motion: the gadget's owner changed since this line came: refused\r\n");
	}
	return ok;
}

static void motion_word(const char *a)
{
	char s[320];
	if (!*a || !strcmp(a, "?")) {
		if (!s_gs_ok) {
			SAY("@motion: no SC7A20 (see the boot log)\r\n");
			return;
		}
		rtos_lock_mutex(&s_lock);
		if (!s_am.moving) {
			sample_locked(mg_now_ms());   /* resting: a fresh reading costs one I2C read */
		}
		line_status(s, sizeof(s));
		rtos_unlock_mutex(&s_lock);
		SAY("@motion %s\r\n", s);
	} else if (!strcmp(a, " log on") || !strcmp(a, " log off")) {
		s_log = a[6] == 'n';
		SAY("@motion log %s\r\n", s_log ? "on" : "off");
	} else if (!strcmp(a, " eyes on") || !strcmp(a, " eyes off")) {
		s_eyes = a[7] == 'n';
		if (!s_eyes) {
			s_gaze[0] = s_gaze[1] = 0;
			aitoy_ui_set_gaze(0, 0);
		} else {
			gaze_update();
		}
		SAY("@motion eyes %s\r\n", s_eyes ? "on" : "off");
	} else if (!strncmp(a, " tap ", 5)) {
		gs_set_tap((uint8_t)strtoul(a + 5, NULL, 0));
		SAY("@motion tap 0x%02x (%u mg; RAM only)\r\n", gs_tap(), (unsigned)gs_tap() * 1000u / 32u);
	} else if (!strcmp(a, " regs")) {
		rtos_lock_mutex(&s_lock);
		gs_regs(s, sizeof(s));
		rtos_unlock_mutex(&s_lock);
		SAY("@motion regs %s\r\n", s);
	} else if (!strcmp(a, " json")) {
		static char j[700];
		bool ok = aitoy_motion_sensors_json(j, sizeof(j));
		SAY("@motion json %s %s\r\n", ok ? "ok" : "no_readings", j);
	} else if (!strcmp(a, " map") || !strncmp(a, " map ", 5)) {
		uint16_t m = s_map;
		if (a[4] && !am_map_parse(a + 5, &m)) {
			SAY("@motion map: give three signed axes, e.g. +x+y+z or -y,+x,+z\r\n");
			return;
		}
		if (a[4] && !save_map(m)) {
			return;
		}
		am_map_text(s_map, s, sizeof(s));
		SAY("@motion map %s%s\r\n", s, a[4] ? " (saved)" : "");
	} else if (!strcmp(a, " cal up") || !strcmp(a, " cal face")) {
		am_vec_t raw;
		rtos_lock_mutex(&s_lock);
		bool ok = gs_read(&raw);
		rtos_unlock_mutex(&s_lock);
		if (!ok) {
			SAY("@motion cal: no reading\r\n");
			return;
		}
		if (a[5] == 'u') {
			s_cal_up = raw;
			s_cal_up_ok = true;
			SAY("@motion cal up: taken; now lay it face up (screens to the sky) and send motion cal face\r\n");
			return;
		}
		uint16_t m;
		if (!s_cal_up_ok || !am_map_from_cal(s_cal_up, raw, &m)) {
			SAY("@motion cal face: needs motion cal up first, with the toy upright and still, then face up and still\r\n");
			return;
		}
		if (!save_map(m)) {
			return;
		}
		am_map_text(m, s, sizeof(s));
		SAY("@motion cal: map %s (saved)\r\n", s);
	} else {
		SAY("@motion: motion? | motion log on|off | motion eyes on|off | motion tap N | motion regs | motion json | "
		    "motion map [+x+y+z] | motion cal up|face\r\n");
	}
}

static void led_word(const char *a)
{
	char s[200];
	if (!*a || !strcmp(a, "?")) {
		aitoy_leds_status(s, sizeof(s));
		SAY("@led %s\r\n", s);
		return;
	}
	bool red = !strncmp(a, " red ", 5), green = !strncmp(a, " green ", 7);
	const char *v = red ? a + 5 : green ? a + 7 : "";
	int f = !strcmp(v, "on") ? 1 : !strcmp(v, "off") ? 0 : !strcmp(v, "auto") ? -1 : -2;
	if ((!red && !green) || f == -2) {
		SAY("@led: led? | led red|green on|off|auto (bench builds)\r\n");
		return;
	}
#if CONFIG_MG_AUTOMATION
	static int fr = -1, fg = -1;
	if (red) {
		fr = f;
	} else {
		fg = f;
	}
	aitoy_leds_force(fr, fg);
	rtos_delay_milliseconds(20);
	aitoy_leds_status(s, sizeof(s));
	SAY("@led %s\r\n", s);
#else
	/* the red LED is the camera's privacy light: nothing forces it in a release build */
	SAY("@led red|green on|off|auto is a bench build word\r\n");
#endif
}

static void power_word(const char *a)
{
	if (*a == ' ') {
#if CONFIG_MG_AUTOMATION
		long secs = strtol(a + 1, NULL, 10);
		if (secs < 10 || secs > 3600) {
			SAY("@power.off: give 10-3600 s\r\n");
			return;
		}
		aitoy_power_off((uint32_t)secs);
#else
		SAY("@power.off <secs> is a bench build word (power.off alone powers off)\r\n");
#endif
		return;
	}
	aitoy_power_off(0);
}

/* One line from either console. true: it was ours. */
static bool console_line(const char *line)
{
	char s[400];
	if (!strncmp(line, "vib", 3) && (line[3] == 0 || line[3] == ' ' || line[3] == '?' || line[3] == '=')) {
		aitoy_haptics_console(line, s, sizeof(s));
		SAY("%s\r\n", s);
		return true;
	}
	if (!strncmp(line, "motion", 6) && (line[6] == 0 || line[6] == ' ' || line[6] == '?')) {
		motion_word(line + 6);
		return true;
	}
	if (!strncmp(line, "led", 3) && (line[3] == 0 || line[3] == ' ' || line[3] == '?')) {
		led_word(line + 3);
		return true;
	}
	if (!strncmp(line, "power.off", 9) && (line[9] == 0 || line[9] == ' ')) {
		power_word(line + 9);
		return true;
	}
	return false;
}

static void cli_word(char *buf, int len, int argc, char **argv)
{
	(void)buf;
	(void)len;
	char line[160];
	size_t n = 0;
	line[0] = 0;
	for (int i = 0; i < argc && n < sizeof(line) - 1; i++) {
		n += (size_t)snprintf(line + n, sizeof(line) - n, "%s%s", i ? " " : "", argv[i]);
	}
	if (!console_line(line)) {
		SAY("@? %s\r\n", line);
	}
}

static const struct cli_command s_words[] = {
	{"vib", "vib <tap|double|long|ring|success|error|MS> [PCT] | vib stop | vib on|off", cli_word},
	{"vib?", "vibration status", cli_word},
	{"motion", "motion log|eyes|tap|regs|json|map|cal ...", cli_word},
	{"motion?", "accelerometer: pose, tilt, readings, counters", cli_word},
	{"led", "led ? | led red|green on|off|auto (bench builds)", cli_word},
	{"led?", "the status LEDs", cli_word},
	{"power.off", "power.off: deep sleep until S2 or a USB plug-in (bench builds: power.off [secs], the RTC too)", cli_word},
};

/* The axis map the settings hold, or, never calibrated, the dev board's mounting (lying face up, the sensor reads
 * -1 g on its z axis). */
static uint16_t stored_map(void)
{
	mg_bk_motion_settings_t ms;
	mg_bk_motion_settings(&ms);
	uint16_t m = ms.motion_map;
	if (!(m & 0x8000u)) {
		am_map_parse("-x+y-z", &m);
	}
	return m;
}

void mg_bk_motion_reloaded(void)
{
	s_map = stored_map();
}

void aitoy_motion_start(void)
{
	char m[8];
	if (s_started) {
		return;
	}
	s_started = true;
	s_map = stored_map();
	if (rtos_init_semaphore(&s_sem, 1) != BK_OK || rtos_init_mutex(&s_lock) != BK_OK) {
		SAY("motion: no memory\r\n");
		return;
	}
	aitoy_leds_init();
	aitoy_haptics_init();
	s_gs_ok = gs_init(gs_isr) == 0;
	am_init(&s_am);
	if (s_gs_ok) {
		rtos_lock_mutex(&s_lock);
		sample_locked(mg_now_ms());
		rtos_unlock_mutex(&s_lock);
		am_map_text(s_map, m, sizeof(m));
		SAY("motion: SC7A20 up (I2C0 P20/P21, INT P48; 100 Hz low power, +-4 g; map %s): %s\r\n", m,
		    am_pose_name(s_am.pose));
		gaze_update();
	}
	cli_register_commands(s_words, sizeof(s_words) / sizeof(s_words[0]));
	mg_bk_console_set_ext(console_line);
	if (rtos_create_thread(&s_task, TASK_PRIO, "aitoy_motion", task, TASK_STACK, NULL) != BK_OK) {
		SAY("motion: no memory for the task\r\n");
	}
}
