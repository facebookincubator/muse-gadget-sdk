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
 * The vibration motor on the haptics core (esp32/components/muse_gadget_ble/haptics; mgcommands.h, Haptics).
 * This file is the BK7258 backend the core leaves to the board, as mg_ble.c is on the ESP32: the motor (PWM0
 * channel 3 on P9, through R51 into Q2 MMBT3904, the coin motor on CN10 fed from LDO_3V3 through R46 15R), the
 * gate states, the timer (the motion task), the client's haptic_play / haptic_stop, the gadget's own cues
 * (mg_vibrate's talk buzz, the setup confirm's tap), the vibration tests (mg_haptic_test.h) and the vib words.
 *
 * Safety: the core refuses an on step over 500 ms and keeps both duty budgets (5 s in 10 s, 20 s a minute);
 * here the PWM duty never passes AH_DUTY_MAX_PCT (70 %: LDO_3V3 also feeds the panels) and a one-shot timer
 * turns the motor off 600 ms after an on step nothing ended (a stalled task can't leave it running).
 * Every core call is under mg_lock, as on the ESP32: the statuses go out through mg_proto. The safety stop runs on
 * the timer task, which never waits for mg_lock (the progress watchdog ticks on that task, and a step that starts
 * or stops the timer under mg_lock waits on that task's queue): the motor and what it was last told (s_motor)
 * change together under s_motor_lock instead, which both sides hold only for the PWM write.
 */
#include <stdio.h>
#include <string.h>

#include <driver/gpio.h>
#include <driver/pwm.h>
#include <os/os.h>

#include "mg_haptic_test_core.h"
#include "mg_haptics.h"

#include "mg_bk.h"
#include "mg_bk_ota.h"
#include "mg_bk_priv.h"

#include "aitoy_motion_priv.h"
#include "aitoy_motion_proto.h"

#define MOTOR_PWM 3             /* PWM0 channel 3: GPIO 9 in the SDK's default map */
#define MOTOR_GPIO GPIO_9
#define MOTOR_PERIOD 1300       /* 20 kHz at the 26 MHz PWM clock, above hearing */
#define SAFETY_MS (MG_HAPTIC_MAX_ON_MS + 100)
#define CLIENT_CHECK_MS 200     /* the disconnect event stops a client's pattern; it also looks at the link this often */
#define SETUP_TAP_MS 50         /* the setup confirm: one tap */

bool mg_bk_safe_mode(void);     /* mg_app.c */

/* setting 15: an ERM with a strength (PWM duty) and timing lists; 30 ms is the shortest pulse a coin motor
 * spins up for; 10 strengths between the duty floor and the cap */
static const uint8_t s_actuator[4] = {mg_haptic_actuator_erm,
				      mg_haptic_actuator_flag_strength | mg_haptic_actuator_flag_timing, 30, 10};
static const mgh_caps_t s_caps = {
	.kind = mg_haptic_actuator_erm,
	.flags = mg_haptic_actuator_flag_strength | mg_haptic_actuator_flag_timing,
	.min_on_ms = 30,
	.strength_steps = 10,
	.max_on_ms = MG_HAPTIC_MAX_ON_MS,
};

static mgh_t s_mgh;
static mght_t s_mght;
static bool s_ready, s_pwm_ok;
static volatile bool s_motor;           /* what the motor was last told: written with the motor, under s_motor_lock */
static uint8_t s_strength;              /* the playing pattern's, 0-100 */
static uint8_t s_pending;               /* the strength of the request about to play */
static uint16_t s_played_seen;
static uint8_t s_step_seen;
static volatile uint32_t s_due = AM_NEVER;
static beken2_timer_t s_safety;
static beken_mutex_t s_motor_lock;
static volatile uint32_t s_safety_trips;

/* ---- the motor ------------------------------------------------------------------ */

/* Under s_motor_lock: the motor and s_motor change together. Were a safety stop to cross a step's start between the
 * two, the motor would run on with s_motor false, and nothing would end that: the step's end would find nothing to
 * change, and the safety stop would take the motor for off. */
static void motor_write(bool on, uint8_t strength)
{
	s_motor = on;
	if (!s_pwm_ok) {
		return;
	}
	pwm_period_duty_config_t c = {0};
	c.period_cycle = MOTOR_PERIOD;
	c.duty_cycle = on ? MOTOR_PERIOD * ah_duty_pct(strength) / 100u : 0;   /* 0: the pin is driven low */
	bk_pwm_set_period_duty(MOTOR_PWM, &c);
	bk_pwm_start(MOTOR_PWM);
}

static void motor_off(void)
{
	rtos_lock_mutex(&s_motor_lock);
	motor_write(false, 0);
	rtos_unlock_mutex(&s_motor_lock);
}

/* On the timer task. */
static void safety_cb(void *l, void *r)
{
	(void)l;
	(void)r;
	rtos_lock_mutex(&s_motor_lock);
	bool stopped = s_motor;
	if (stopped) {
		motor_write(false, 0);   /* whatever the core thinks: its next tick catches up */
		s_safety_trips++;
	}
	rtos_unlock_mutex(&s_motor_lock);
	if (stopped) {
		SAY("@vib safety stop: on %u ms with no step end\r\n", (unsigned)SAFETY_MS);
	}
}

/* ---- the core's board side (mg_ble.c's, on this board) ---------------------------- */

static uint8_t own_strength(void)
{
	return mg_proto_get()->settings.buzz_volume;   /* ptt_buzz_volume_percent: the gadget's own strength */
}

/* The states the core asks for at every request (mgh_env_t). own: one of the gadget's cues or a test. */
static void haptic_env(mgh_env_t *e, bool own)
{
	mg_proto_t *p = mg_proto_get();
	mg_bk_motion_settings_t ms;
	mg_bk_motion_settings(&ms);
	memset(e, 0, sizeof(*e));
	/* a client's pattern follows its connection's haptics_enabled; the gadget's own cues need the gadget's own
	 * switch too (vib on|off), and haptics_enabled while a client is connected */
	e->enabled = own ? (ms.haptics_on && (!p->connected || mg_proto_haptics(p))) : mg_proto_haptics(p);
	mg_bk_ota_status_t st;
	mg_bk_ota_status(&st);
	e->updating = st.phase >= MG_BK_OTA_RECEIVING && st.phase <= MG_BK_OTA_COMMITTED;
	mg_battery_status_t b;
	if (mg_bk_battery_status(&b) && (b.flags & mg_battery_status_flag_present) &&
	    !(b.flags & mg_battery_status_flag_charging)) {
		e->low_battery = b.soc_percent <= 10;
	}
	e->asleep = 0;   /* the motion task times patterns with the screen on or off */
	e->in_turn = p->turn;
}

static void haptic_send(const mgh_status_t *s, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		mg_proto_haptic_status(mg_proto_get(), s[i].id, s[i].status, s[i].reason);
	}
}

/* After every core call (under mg_lock): the motor follows mgh_motor(), the motion task comes back at next_ms. */
static void haptic_drive(uint32_t next_ms)
{
	bool on = mgh_motor(&s_mgh);
	bool started = s_mgh.played != s_played_seen;
	if (started) {
		s_strength = s_pending;
	}
	rtos_lock_mutex(&s_motor_lock);
	/* a new on step (or a new pattern mid-step) renews the safety stop too */
	bool renew = on && s_motor && (started || s_mgh.step != s_step_seen);
	bool change = on != s_motor || renew;
	if (change) {
		motor_write(on, s_strength);
	}
	rtos_unlock_mutex(&s_motor_lock);
	if (change) {   /* outside the lock: the timer task takes these, and may be waiting for the lock itself */
		if (on) {
			rtos_oneshot_reload_timer(&s_safety);
		} else {
			rtos_stop_oneshot_timer(&s_safety);
		}
	}
	s_played_seen = s_mgh.played;
	s_step_seen = s_mgh.step;
	if (s_mgh.active) {
		uint32_t n = next_ms ? next_ms : 1;
		if (s_mgh.src == MGH_SRC_CLIENT && n > CLIENT_CHECK_MS) {
			n = CLIENT_CHECK_MS;
		}
		s_due = mg_now_ms() + n;
	} else {
		s_due = AM_NEVER;
	}
	aitoy_motion_kick();
}

/* The steps that ended by now accounted, before anything reads or rolls the duty buckets at now. */
static void haptic_settle(uint32_t now)
{
	if (s_mgh.active) {
		uint32_t next = 0;
		mgh_status_t s[1];
		haptic_send(s, mgh_tick(&s_mgh, now, s, &next));
	}
}

static void haptic_tick_locked(void)
{
	uint32_t now = mg_now_ms();
	mgh_env_t e;
	mgh_status_t s[1];
	haptic_settle(now);
	haptic_env(&e, s_mgh.src != MGH_SRC_CLIENT);
	if (s_mgh.active && s_mgh.src == MGH_SRC_CLIENT && !mg_proto_get()->connected) {
		mgh_link_drop(&s_mgh, now);
	}
	if (s_mgh.active && (e.updating || e.low_battery)) {
		haptic_send(s, mgh_interrupt(&s_mgh, e.updating ? mg_haptic_reason_updating : mg_haptic_reason_low_battery,
					     now, s));
	}
	uint32_t next = 0;
	haptic_send(s, mgh_tick(&s_mgh, now, s, &next));
	haptic_drive(next);
}

void aitoy_haptics_link_drop(void)
{
	if (!s_ready) {
		return;
	}
	mgh_link_drop(&s_mgh, mg_now_ms());
	haptic_drive(0);
}

uint32_t aitoy_haptics_service(uint32_t now)
{
	if (!s_ready) {
		return AM_NEVER;
	}
	uint32_t due = s_due;
	if (due == AM_NEVER) {
		return AM_NEVER;
	}
	if ((int32_t)(due - now) > 0) {
		return due - now;
	}
	mg_lock();
	haptic_tick_locked();
	mg_unlock();
	due = s_due;
	return due == AM_NEVER ? AM_NEVER : (int32_t)(due - now) > 0 ? due - now : 1;
}

/* haptic_play / haptic_stop from the client (mg_proto, under mg_lock). */
static uint16_t op_haptic(void *ctx, const uint8_t *a, size_t n)
{
	(void)ctx;
	if (!s_ready) {
		return mg_error_code_unsupported;
	}
	uint32_t now = mg_now_ms();
	haptic_settle(now);
	if (a[0] == mg_device_action_haptic_stop) {
		uint16_t err = mgh_parse_stop(a + 1, (unsigned)(n - 1));
		if (err) {
			return err;
		}
		mgh_status_t s[1];
		haptic_send(s, mgh_stop(&s_mgh, now, s));
	} else {
		mgh_req_t r;
		uint16_t err = mgh_parse_play(s_mgh.caps, a + 1, (unsigned)(n - 1), &r);
		if (err) {
			return err;
		}
		mgh_env_t e;
		haptic_env(&e, false);
		mgh_status_t s[2];
		s_pending = r.strength ? r.strength : own_strength();
		haptic_send(s, mgh_play(&s_mgh, &r, MGH_SRC_CLIENT, &e, now, s));
	}
	uint32_t next = 0;
	mgh_status_t s[1];
	haptic_send(s, mgh_tick(&s_mgh, now, s, &next));
	haptic_drive(next);
	return 0;
}

static void op_power_off(void *ctx)
{
	(void)ctx;
	aitoy_power_off(0);   /* the motion task does it; the device goes, no reply */
}

void aitoy_motion_proto(mg_proto_config_t *cfg, mg_proto_ops_t *ops)
{
	if (mg_bk_safe_mode()) {
		return;   /* SAFE: BLE and console only, no motor and no power off from the app */
	}
	cfg->haptics = true;
	cfg->haptic_actuator = s_actuator;
	ops->haptic = op_haptic;
	ops->power_off = op_power_off;
}

/* ---- the gadget's own cues (mg_ble_priv.h, mg_voice.h) ------------------------------ */

bool mg_haptic_cue(uint8_t src, uint16_t ms)
{
	if (!s_ready) {
		return false;
	}
	mgh_req_t r = {.repeat = 1, .count = 1};
	r.steps[0] = ms < 1 ? 1 : ms > MG_HAPTIC_MAX_ON_MS ? MG_HAPTIC_MAX_ON_MS : ms;   /* the buzz plays at most 500 ms */
	mg_lock();
	uint32_t now = mg_now_ms();
	haptic_settle(now);
	mgh_env_t e;
	haptic_env(&e, true);
	e.in_turn = 0;   /* the talk buzz is the turn's own cue */
	mgh_status_t s[2];
	s_pending = own_strength();
	haptic_send(s, mgh_play(&s_mgh, &r, src, &e, now, s));
	uint32_t next = 0;
	mgh_status_t t[1];
	haptic_send(t, mgh_tick(&s_mgh, now, t, &next));
	haptic_drive(next);
	mg_unlock();
	return true;
}

/* mg_voice.c at the talk threshold (button_down: one buzz), under haptics_enabled. An ERM has one speed:
 * the frequency is ignored; the strength is ptt_buzz_volume_percent. */
bool mg_vibrate(uint16_t freq_hz, uint16_t ms, uint8_t volume_pct)
{
	(void)freq_hz;
	(void)volume_pct;
	bool ok = mg_haptic_cue(MGH_SRC_TALK, ms);
	if (ok && s_mgh.last_src == MGH_SRC_TALK && s_mgh.last_status == mg_haptic_status_refused) {
		SAY("@vib talk buzz refused (reason %u)\r\n", s_mgh.last_reason);
	} else if (ok) {
		SAY("@vib talk buzz %u ms\r\n", (unsigned)(ms > MG_HAPTIC_MAX_ON_MS ? MG_HAPTIC_MAX_ON_MS : ms));
	}
	return ok;
}

bool mg_ble_haptic_talk_cue(uint16_t ms)
{
	return mg_bk_ready() && mg_haptic_cue(MGH_SRC_TALK, ms);
}

void mg_haptic_interrupt(uint8_t reason)
{
	if (!s_ready) {
		return;
	}
	mg_lock();
	uint32_t now = mg_now_ms();
	haptic_settle(now);
	if (s_mgh.active && s_mgh.src == MGH_SRC_CLIENT) {
		mgh_status_t s[1];
		haptic_send(s, mgh_interrupt(&s_mgh, reason, now, s));
		haptic_drive(0);
	}
	mg_unlock();
}

void aitoy_haptics_setup_cue(void)
{
	if (!mg_haptic_cue(MGH_SRC_SETUP, SETUP_TAP_MS)) {
		return;
	}
	if (s_mgh.last_src == MGH_SRC_SETUP && s_mgh.last_status == mg_haptic_status_refused) {
		SAY("@vib setup tap refused (reason %u)\r\n", s_mgh.last_reason);
	} else {
		SAY("@vib setup tap\r\n");
	}
}

/* ---- vibration tests (mg_haptic_test.h) ------------------------------------------------ */

bool mg_ble_haptic_test_caps(mght_caps_t *c)
{
	memset(c, 0, sizeof(*c));
	if (!s_ready) {
		return false;
	}
	mg_lock();
	mght_caps(&s_mght, c);
	c->default_strength = own_strength();
	mg_unlock();
	return true;
}

static void haptic_test_after(const mgh_status_t *s, unsigned n, uint32_t now)
{
	haptic_send(s, n);   /* a client's pattern a test cut: (interrupted, in_use) */
	uint32_t next = 0;
	mgh_status_t t[1];
	haptic_send(t, mgh_tick(&s_mgh, now, t, &next));
	haptic_drive(next);
}

mght_result_t mg_ble_haptic_test(const mght_cmd_t *c)
{
	if (!s_ready) {
		return MGHT_INVALID;
	}
	mg_lock();
	uint32_t now = mg_now_ms();
	haptic_settle(now);
	mgh_env_t e;
	haptic_env(&e, true);   /* a test skips haptics_enabled only (mgh_play) */
	mgh_status_t s[2];
	unsigned n;
	s_pending = c->strength ? c->strength : own_strength();
	mght_result_t r = mght_run(&s_mght, c, &e, now, s, &n);
	haptic_test_after(s, n, now);
	mg_unlock();
	return r;
}

void mg_ble_haptic_test_status(mght_status_t *st)
{
	memset(st, 0, sizeof(*st));
	if (!s_ready) {
		return;
	}
	mg_lock();
	uint32_t now = mg_now_ms();
	if (s_mgh.active) {
		mgh_status_t s[1];
		uint32_t next = 0;
		haptic_send(s, mgh_tick(&s_mgh, now, s, &next));
		haptic_drive(next);
	}
	mght_status(&s_mght, now, st);
	mg_unlock();
}

bool mg_ble_haptic_test_key(void)
{
	if (!s_ready) {
		return false;
	}
	mg_lock();
	uint32_t now = mg_now_ms();
	bool stopped = mght_stop(&s_mght, now);
	if (stopped) {
		haptic_test_after(NULL, 0, now);
	}
	mg_unlock();
	if (stopped) {
		SAY("@vib stopped by a key\r\n");
	}
	return stopped;
}

bool aitoy_haptics_key(void)
{
	/* a test plays (two bytes, read without the lock: the key task never waits on mg_lock for nothing) */
	if (!s_ready || !s_mgh.active || s_mgh.src != MGH_SRC_TEST) {
		return false;
	}
	return mg_ble_haptic_test_key();
}

bool mg_ble_haptic_busy(void)
{
	return s_ready && s_mgh.active;   /* one byte, read without the lock: a hint */
}

void mg_ble_haptic_console(const char *line, char *out, size_t n)
{
	if (!s_ready) {
		snprintf(out, n, "vib: no motor driver (PWM3 refused at start)");
		return;
	}
	mght_cmd_t c;
	bool status = false;
	char err[8];
	mg_lock();
	uint32_t now = mg_now_ms();
	haptic_settle(now);
	if (mght_parse(&s_mght, line, &c, &status, err, sizeof(err)) == 0 && !status) {
		s_pending = c.strength ? c.strength : own_strength();
	}
	mgh_env_t e;
	haptic_env(&e, true);
	mgh_status_t s[2];
	unsigned k;
	mght_console(&s_mght, line, &e, now, s, &k, out, n);
	haptic_test_after(s, k, now);
	mg_unlock();
}

/* ---- the vib words ------------------------------------------------------------------- */

void aitoy_haptics_console(const char *line, char *out, size_t n)
{
	mg_bk_motion_settings_t ms;
	if (!strcmp(line, "vib on") || !strcmp(line, "vib off")) {
		mg_bk_setup_owner_lock();   /* the owner's switch: never a former owner's line's, after the change */
		bool ok = mg_bk_console_owner_ok();
		if (ok) {
			mg_bk_motion_settings(&ms);
			ms.haptics_on = line[5] == 'n';
			mg_bk_set_motion_settings(&ms);
		}
		mg_bk_setup_owner_unlock();
		if (!ok) {
			snprintf(out, n, "@vib: the gadget's owner changed since this line came: refused");
			return;
		}
		snprintf(out, n, "@vib %s: the gadget's own cues (talk buzz, setup tap) are %s (saved); the app's "
				 "haptics_enabled gates its patterns and, while it's connected, these cues too",
			 ms.haptics_on ? "on" : "off", ms.haptics_on ? "on" : "off");
		return;
	}
	char w[48], ans[200];
	if (!ah_vib_word(line, w, sizeof(w))) {
		snprintf(out, n, "@vib: vib <tap|double|long|ring|success|error|MS> [PCT] | vib stop | vib on|off | vib?");
		return;
	}
	mg_ble_haptic_console(w, ans, sizeof(ans));
	if (strcmp(w, "vib?") != 0 || !s_ready) {
		snprintf(out, n, "@%s", ans);
		return;
	}
	mgh_env_t e;
	mg_lock();
	haptic_env(&e, true);
	bool app = mg_proto_haptics(mg_proto_get());
	uint8_t own = own_strength();
	mg_unlock();
	mg_bk_motion_settings(&ms);
	snprintf(out, n,
		 "@%s; switch %s, app haptics_enabled %d; strength %u%% = duty %u%% (cap %u%%) at 20 kHz on P9; motor %s; "
		 "safety stops %u; gates: updating %d, low battery %d, turn %d",
		 ans, ms.haptics_on ? "on" : "off", app, own, ah_duty_pct(own), AH_DUTY_MAX_PCT, s_motor ? "on" : "off",
		 (unsigned)s_safety_trips, e.updating, e.low_battery, e.in_turn);
}

void aitoy_haptics_all_off(void)
{
	if (!s_ready) {
		return;
	}
	mg_lock();
	uint32_t now = mg_now_ms();
	haptic_settle(now);
	mght_stop(&s_mght, now);
	mgh_status_t s[1];
	haptic_send(s, mgh_interrupt(&s_mgh, mg_haptic_reason_none, now, s));
	haptic_drive(0);
	mg_unlock();
	motor_off();
	s_ready = false;   /* nothing starts again before the deep sleep */
}

int aitoy_haptics_init(void)
{
	if (rtos_init_mutex(&s_motor_lock) != BK_OK) {
		return -1;
	}
	pwm_init_config_t c = {0};
	c.period_cycle = MOTOR_PERIOD;
	c.duty_cycle = 0;
	bk_pwm_driver_init();
	s_pwm_ok = bk_pwm_init(MOTOR_PWM, &c) == BK_OK;
	if (!s_pwm_ok) {
		SAY("vib: PWM3 (P9) refused: no vibration\r\n");
		return -2;
	}
	bk_gpio_disable_pull(MOTOR_GPIO);   /* R53 10K holds Q2's base low; the driver's pull-up would fight it */
	motor_off();
	if (rtos_init_oneshot_timer(&s_safety, SAFETY_MS, safety_cb, NULL, NULL) != BK_OK) {
		return -3;
	}
	mgh_init(&s_mgh, &s_caps);
	mght_init(&s_mght, &s_mgh, 0);
	s_ready = true;
	SAY("vib: motor on P9 (PWM3, 20 kHz, duty %u-%u%%), ERM min 30 ms, safety stop %u ms\r\n", AH_DUTY_MIN_PCT,
	    AH_DUTY_MAX_PCT, (unsigned)SAFETY_MS);
	return 0;
}
