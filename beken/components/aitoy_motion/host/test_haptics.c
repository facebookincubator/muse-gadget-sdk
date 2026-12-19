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
 * test_haptics: aitoy_haptics.c's motor against its safety stop. A step starts on one task, under mg_lock, and the
 * safety stop runs on the timer task, which never takes mg_lock: wherever one lands in the other, the motor is off
 * once its pattern has ended and the safety stop has had its time. A cue's safety stop comes due (the motion task is
 * late) just as a second cue starts; each run puts the crossing at one more of the points where the motor's lock is
 * free, either way round, until a run ends without reaching one. The file under test is included whole, over the
 * haptics core; the board records the PWM and the timer. V=1 shows the log.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../aitoy_haptics.c"

static int fails, checks;
#define CHECK(c, what)                                                     \
	do {                                                               \
		checks++;                                                  \
		if (!(c)) {                                                \
			fails++;                                           \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, what); \
		}                                                          \
	} while (0)

void host_log(const char *fmt, ...)
{
	if (getenv("V")) {
		va_list ap;
		va_start(ap, fmt);
		vprintf(fmt, ap);
		va_end(ap);
	}
}

/* ---- the board ---- */
static uint32_t now_ms;
static uint32_t duty;           /* the PWM's, as last set */
static bool motor;              /* the PWM runs with a duty: the motor turns */
static bool timer_armed;        /* the one-shot safety timer */
static uint32_t timer_ms, timer_due;
static int lock_held;           /* the motor's lock */
static void (*crossing)(void);  /* the other task, run at the cross_at-th point where the motor's lock is free */
static int cross_at, points;
static mg_proto_t proto;

/* The other task gets in wherever the lock is free: just before one task takes it, just after it lets go. */
static void lock_free(void)
{
	if (crossing && !lock_held && points++ == cross_at) {
		void (*other)(void) = crossing;
		crossing = NULL;
		other();
	}
}

uint32_t mg_now_ms(void) { return now_ms; }
void mg_lock(void) {}
void mg_unlock(void) {}
bk_err_t rtos_init_mutex(beken_mutex_t *m) { *m = (beken_mutex_t)1; return BK_OK; }
bk_err_t rtos_lock_mutex(beken_mutex_t *m)
{
	(void)m;
	lock_free();
	lock_held++;
	return BK_OK;
}
bk_err_t rtos_unlock_mutex(beken_mutex_t *m)
{
	(void)m;
	lock_held--;
	lock_free();
	return BK_OK;
}
bk_err_t rtos_init_oneshot_timer(beken2_timer_t *t, uint32_t ms, timer_2handler_t fn, void *left, void *right)
{
	t->function = fn;
	t->left_arg = left;
	t->right_arg = right;
	timer_ms = ms;
	timer_armed = false;
	return BK_OK;
}
bk_err_t rtos_oneshot_reload_timer(beken2_timer_t *t)
{
	(void)t;
	timer_armed = true;
	timer_due = now_ms + timer_ms;
	return BK_OK;
}
bk_err_t rtos_stop_oneshot_timer(beken2_timer_t *t)
{
	(void)t;
	timer_armed = false;
	return BK_OK;
}
/* The timer task: the safety timer's callback, once it is due. */
static void timer_task(void)
{
	if (timer_armed && (int32_t)(now_ms - timer_due) >= 0) {
		timer_armed = false;
		s_safety.function(s_safety.left_arg, s_safety.right_arg);
	}
}
bk_err_t bk_pwm_driver_init(void) { return BK_OK; }
bk_err_t bk_pwm_init(int chan, pwm_init_config_t *c) { (void)chan; duty = c->duty_cycle; return BK_OK; }
bk_err_t bk_pwm_set_period_duty(int chan, pwm_period_duty_config_t *c)
{
	(void)chan;
	duty = c->duty_cycle;
	return BK_OK;
}
bk_err_t bk_pwm_start(int chan) { (void)chan; motor = duty != 0; return BK_OK; }
bk_err_t bk_gpio_disable_pull(gpio_id_t id) { (void)id; return BK_OK; }
mg_proto_t *mg_proto_get(void) { return &proto; }
bool mg_proto_haptics(const mg_proto_t *p) { (void)p; return true; }
void mg_proto_haptic_status(mg_proto_t *p, uint8_t id, uint8_t status, uint8_t reason)
{
	(void)p, (void)id, (void)status, (void)reason;
}
void mg_bk_motion_settings(mg_bk_motion_settings_t *out)
{
	memset(out, 0, sizeof(*out));
	out->haptics_on = true;
}
void mg_bk_set_motion_settings(const mg_bk_motion_settings_t *s) { (void)s; }
void mg_bk_ota_status(mg_bk_ota_status_t *out) { memset(out, 0, sizeof(*out)); }
bool mg_bk_battery_status(mg_battery_status_t *out) { (void)out; return false; }
bool mg_bk_safe_mode(void) { return false; }
bool mg_bk_ready(void) { return true; }
bool mg_bk_console_owner_ok(void) { return true; }
void mg_bk_setup_owner_lock(void) {}
void mg_bk_setup_owner_unlock(void) {}
void aitoy_motion_kick(void) {}
void aitoy_power_off(uint32_t wake_s) { (void)wake_s; }

/* ---- the two tasks ---- */
static void second_cue(void)
{
	mg_haptic_cue(MGH_SRC_TALK, 100);
}

/* A 500 ms cue plays and the motion task is 100 ms late for its end: its safety stop is due. first runs then, with
 * other crossing it at the at-th point where the motor's lock is free (after it, when it has no such point). Then
 * the motion task and the timer task run for a second. Whether the crossing came inside first. */
static bool crossed_at(void (*first)(void), void (*other)(void), int at, const char *what)
{
	now_ms += 60000;   /* the duty budgets start over */
	CHECK(aitoy_haptics_init() == 0 && !motor, "(the motor starts at rest)");
	CHECK(mg_haptic_cue(MGH_SRC_TALK, 500) && motor && timer_armed,
	      "(a cue turns the motor on and sets its safety stop)");
	now_ms += timer_ms;
	crossing = other;
	cross_at = at;
	points = 0;
	first();
	bool inside = !crossing;
	crossing = NULL;
	if (!inside) {
		other();
	}
	for (int i = 0; i < 20; i++) {
		now_ms += 50;
		aitoy_haptics_service(now_ms);
		timer_task();
	}
	CHECK(!motor, what);
	return inside;
}

int main(void)
{
	proto.settings.buzz_volume = 60;
	int at = 0, n = 0;
	while (crossed_at(second_cue, timer_task, at, "the safety stop lands in a step's start: the motor is off after")) {
		at++;
	}
	n += at;
	at = 0;
	while (crossed_at(timer_task, second_cue, at, "a step starts inside the safety stop: the motor is off after")) {
		at++;
	}
	n += at;
	CHECK(n >= 4, "(the crossings ran: before and after the lock, each way round)");
	printf("%s the vibration motor against its safety stop: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks,
	       fails);
	return fails ? 1 : 0;
}
