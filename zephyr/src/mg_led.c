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

#include "mg_led.h"

#include <errno.h>

#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "mg_app.h"
#include "mg_button.h"

LOG_MODULE_REGISTER(mg_led, CONFIG_MG_LOG_LEVEL);

/* led0 on a GPIO (gpio-leds) or a PWM channel (pwm-leds: full duty is on,
 * none off; MG_LED0_PWM builds the PWM driver). A disabled led0 is no LED:
 * its pin is never configured or set. */
#if DT_NODE_HAS_STATUS(DT_ALIAS(led0), okay) && DT_NODE_HAS_PROP(DT_ALIAS(led0), gpios)
static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
#define HAVE_LED 1
#elif DT_NODE_HAS_STATUS(DT_ALIAS(led0), okay) && DT_NODE_HAS_PROP(DT_ALIAS(led0), pwms)
#include <zephyr/drivers/pwm.h>
static const struct pwm_dt_spec led = PWM_DT_SPEC_GET(DT_ALIAS(led0));
#define HAVE_LED 1
#define LED_PWM  1
#else
#define HAVE_LED 0
#endif
/* The cue's outputs, each taken at each frame it can show one, never by
 * its state at boot: led0 once its device is ready and set up as an output
 * (tried again at each frame until it is: a GPIO expander or PWM brought up
 * after the app), and the board's own cue output at each frame it reports
 * ready (mg_board_cue_ready(): an RGB LED, a PWM channel, a driver chip).
 * With neither nothing shows a prompt's cue, so no prompt shows and no
 * press confirms one (fail closed). led0_ok: set up (written by the tick
 * and init only; mg_led_shutdown() reads it from its caller's thread). */
static atomic_t led0_ok;

/* An assistant turn without another assistant_state falls back to idle
 * (mgcommands.h: 120 s, for tool gaps). */
#define TURN_MS 120000

/* Callers on any thread (the app work queue, the audio thread, setup) only
 * set atomics and kick the tick; the tick (one work item, never concurrent
 * with itself) is the only reader and writer of the plain state below them:
 * the until-times and the playing pattern (a race
 * between the audio thread and the work queue on pat and event_until,
 * found by ThreadSanitizer). tests/host/run.py checks the rule. */
static atomic_t flags;
static atomic_t link = MG_LED_LINK_NEVER;
static atomic_t face = MG_LED_FACE_IDLE;
static atomic_t face_new;    /* a face was set: the tick times it, restarts the pattern */
static atomic_t event = MG_LED_EVENT_NONE;
static atomic_t event_new;   /* an event cue was asked for */
static atomic_t command = MG_LED_COMMAND_NONE;
static atomic_t command_ms;
static atomic_t command_new;
static atomic_t buzz_ms;
static atomic_t buzz_new;
static atomic_t dark;
/* The tick wrote the dark frame since dark was set (mg_led_dark_shown()). */
static atomic_t dark_out;
/* The outputs its last dark frame didn't reach (MG_LED_OUT_*; the tick
 * writes it, a power off reads it). */
static atomic_t dark_left;
/* Tick-owned (tick_fn only). */
static int64_t face_until;
static int64_t event_until;
static int64_t command_until;
static int64_t buzz_until;
static const struct mg_led_pattern *pat;
static int64_t pat_start;
/* A prompt's cue put up on a lit LED shows its first dark part first, for
 * all of it: until lead_until, for that pattern (lead), whatever else asks
 * for a frame meanwhile. */
static const struct mg_led_pattern *lead;
static int64_t lead_until;
/* The LED may be lit now: the last frame written was, or a write failed
 * after one that was. */
static bool led_lit;
/* Each output may be lit now (led0, the board's cue output): its last
 * write was lit, or failed after a lit one or with a lit frame. The dark
 * frame of a power off counts as out only once neither may be. */
static bool led0_lit, cue_out_lit;
/* A dark frame that didn't reach every output is written again this much
 * later (a failed write, the board's output not ready). */
#define DARK_RETRY_MS 10
static const struct mg_led_pattern *logged;
static struct k_work_delayable tick;

static const char *const FACE_NAMES[] = {"idle", "thinking", "responding", "done", "error"};
static const char *const LINK_NAMES[] = {"never connected", "disconnected", "connecting",
					 "app connected", "ready"};

const char *mg_led_link_name(enum mg_led_link l)
{
	return l < ARRAY_SIZE(LINK_NAMES) ? LINK_NAMES[l] : "?";
}

__weak bool mg_board_cue_ready(void)
{
	return false;
}

__weak int mg_board_cue_set(bool on)
{
	ARG_UNUSED(on);
	return -ENOTSUP;
}

/* led0 is set up: once its device is ready, it's set up as an output, off
 * (the tick and init only). */
static bool led0_up(void)
{
#if defined(LED_PWM)
	if (!atomic_get(&led0_ok) && pwm_is_ready_dt(&led) && pwm_set_pulse_dt(&led, 0) == 0) {
		atomic_set(&led0_ok, 1);
	}
#elif HAVE_LED
	if (!atomic_get(&led0_ok) && gpio_is_ready_dt(&led) &&
	    gpio_pin_configure_dt(&led, GPIO_OUTPUT_INACTIVE) == 0) {
		atomic_set(&led0_ok, 1);
	}
#endif
	return atomic_get(&led0_ok) != 0;
}

/* The frame goes to every output the cue has that can show it now: written
 * when at least one of them took it (the cue shows there). With no such
 * output nothing took it, so no frame counts as shown: no prompt shows and
 * the capture light is never lit, so no capture starts. A board output not
 * ready now is never written, so a frame its driver would only buffer
 * never counts. */
static int out(bool on)
{
	int rc = -ENODEV;
#if defined(LED_PWM)
	if (atomic_get(&led0_ok)) {
		bool took = pwm_set_pulse_dt(&led, on ? led.period : 0) == 0;

		led0_lit = took ? on : (led0_lit || on);
		rc = took ? 0 : rc;
	}
#elif HAVE_LED
	if (atomic_get(&led0_ok)) {
		bool took = gpio_pin_set_dt(&led, on) == 0;

		led0_lit = took ? on : (led0_lit || on);
		rc = took ? 0 : rc;
	}
#endif
	if (mg_board_cue_ready()) {
		bool took = mg_board_cue_set(on) == 0;

		cue_out_lit = took ? on : (cue_out_lit || on);
		rc = took ? 0 : rc;
	}
	return rc;
}

/* A frame from the tick (its own state: led_lit). */
static int frame(bool on)
{
	int rc = out(on);

	led_lit = rc == 0 ? on : (led_lit || on);
	return rc;
}

/* The capture light is actually on (the light
 * shows before the first outbound real-mic frame): set by the tick once it
 * drove the capture pattern on, cleared when the capture flags go. */
static atomic_t capture_lit;
static K_SEM_DEFINE(capture_lit_sem, 0, 1);

/* Loops until the light is confirmed or the time is up: a give left over
 * from an earlier capture (confirmed before its wait began) must not end
 * this wait early. */
bool mg_led_update_cue_showing(void)
{
	return mg_led_update_cue_shows((uint32_t)atomic_get(&flags));
}

bool mg_led_capture_wait(int timeout_ms)
{
	int64_t end = k_uptime_get() + timeout_ms;

	while (!atomic_get(&capture_lit)) {
		int64_t left = end - k_uptime_get();

		if (left <= 0) {
			return false;
		}
		(void)k_sem_take(&capture_lit_sem, K_MSEC(left));
	}
	return true;
}

static int64_t soonest(int64_t a, int64_t b)
{
	if (a < 0) {
		return b;
	}
	if (b < 0) {
		return a;
	}
	return MIN(a, b);
}

static void tick_fn(struct k_work *w)
{
	int64_t now = k_uptime_get();

	ARG_UNUSED(w);
	/* What can show the cue at this frame (led0 set up first, if it can
	 * be now). */
	bool led0_now = led0_up();
	bool cue_ready = led0_now || mg_board_cue_ready();

	if (atomic_get(&dark)) {
		/* Here, after any frame in progress: never one lit after it. It
		 * went out once every output that may be lit took it (a write
		 * that failed, or the board's output not ready, is written
		 * again). */
		frame(false);
		(void)mg_button_prompt_ready(MG_BUTTON_PROMPT_NONE);
		atomic_set(&dark_left, (led0_lit ? MG_LED_OUT_LED0 : 0) |
					       (cue_out_lit ? MG_LED_OUT_CUE : 0));
		if (led0_lit || cue_out_lit) {
			k_work_reschedule(&tick, K_MSEC(DARK_RETRY_MS));
			return;
		}
		atomic_set(&dark_out, 1);
		return;
	}
	/* What the callers asked for since the last tick. */
	if (atomic_cas(&face_new, 1, 0)) {
		enum mg_led_face f = atomic_get(&face);

		if (f == MG_LED_FACE_THINKING || f == MG_LED_FACE_RESPONDING) {
			face_until = now + TURN_MS;
		} else if (f == MG_LED_FACE_DONE || f == MG_LED_FACE_ERROR) {
			face_until = now + mg_led_pattern_ms(mg_led_face_pattern(f));
		} else {
			face_until = 0;
		}
		pat = NULL; /* a new turn state starts its pattern over */
	}
	if (atomic_cas(&event_new, 1, 0)) {
		const struct mg_led_pattern *ep = mg_led_event_pattern(atomic_get(&event));

		event_until = ep ? now + mg_led_pattern_ms(ep) : 0;
		pat = NULL;
	}
	if (atomic_cas(&command_new, 1, 0)) {
		command_until = atomic_get(&command) == MG_LED_COMMAND_NONE
					? 0
					: now + MAX((uint32_t)atomic_get(&command_ms), 1U);
	}
	if (atomic_cas(&buzz_new, 1, 0)) {
		buzz_until = now + (uint32_t)atomic_get(&buzz_ms);
	}
	if (face_until && now >= face_until && !atomic_get(&face_new)) {
		enum mg_led_face was = atomic_get(&face);

		face_until = 0;
		/* Unless a caller set another face meanwhile. */
		if (atomic_cas(&face, was, MG_LED_FACE_IDLE)) {
			if (was == MG_LED_FACE_THINKING || was == MG_LED_FACE_RESPONDING) {
				LOG_INF("mg.face: idle (no assistant_state for %d s)",
					TURN_MS / 1000);
			} else {
				LOG_INF("mg.face: idle");
			}
		}
	}
	if (event_until && now >= event_until) {
		event_until = 0;
		atomic_set(&event, MG_LED_EVENT_NONE);
	}
	if (command_until && now >= command_until) {
		command_until = 0;
		atomic_set(&command, MG_LED_COMMAND_NONE);
		LOG_INF("mg.led: command over");
	}
	if (buzz_until > now) {
		/* The buzz's solid light covers a prompt's cue: no press counts
		 * for it, and its return begins a new showing. */
		(void)mg_button_prompt_ready(MG_BUTTON_PROMPT_NONE);
		frame(true);
		/* Gone dark meanwhile (a power off): its frame next. */
		k_work_reschedule(&tick, K_MSEC(atomic_get(&dark) ? 0 : buzz_until - now));
		return;
	}
	const struct mg_led_inputs in = {
		.flags = (uint32_t)atomic_get(&flags),
		.face = atomic_get(&face),
		.event = atomic_get(&event),
		.command = atomic_get(&command),
		.heartbeat = IS_ENABLED(CONFIG_MG_LED_IDLE_HEARTBEAT),
	};
	const struct mg_led_pattern *p = mg_led_pick(&in);
	enum mg_button_prompt prompt = p == mg_led_setup_prompt_pattern()    ? MG_BUTTON_PROMPT_SETUP
				       : p == mg_led_update_prompt_pattern() ? MG_BUTTON_PROMPT_UPDATE
									     : MG_BUTTON_PROMPT_NONE;

	if (!cue_ready) {
		prompt = MG_BUTTON_PROMPT_NONE; /* no cue output now: nothing shows its cue */
	}
	int wait = mg_button_prompt_ready(prompt);

	/* A new showing starts its cue's pattern over, so its first frame is
	 * lit (both prompts' patterns begin lit), even on the pattern already
	 * playing (a takeover, the cue back after a cover). With the LED lit
	 * already (a solid light, a lit frame of another pattern or of this
	 * cue) that frame would show nothing begin: the cue starts at its first
	 * dark part instead, and its showing begins at the lit frame after it,
	 * once that dark part's whole time is over, however soon the tick runs
	 * again (a kick: a face, a link change, an event). */
	if (wait == MG_BUTTON_PROMPT_BEGINS && !led_lit && p == lead && now < lead_until) {
		pat = p; /* still in its dark part, from where it began */
	} else if (p != pat || wait == MG_BUTTON_PROMPT_BEGINS) {
		pat = p;
		pat_start = now;
		lead = NULL;
		if (wait == MG_BUTTON_PROMPT_BEGINS && led_lit) {
			pat_start = now - p->ms[0];
			lead = p;
			lead_until = now + p->ms[1];
		}
		if (p != logged) {
			logged = p;
			LOG_INF("mg.led: %s", p->name);
		}
	}
	uint32_t t = (uint32_t)(now - pat_start);
	bool on = mg_led_pattern_on(pat, t);
	int rc = frame(on);

	/* Its showing begins only with that frame lit and written, and then
	 * the button's read of each key and its marker in the input stream, in
	 * this work item (mg_button.c); a failed write later ends it. */
	int retry = mg_button_prompt_shown(prompt,
					   rc == 0 && (on || wait != MG_BUTTON_PROMPT_BEGINS));
	bool capturing = (in.flags & (MG_LED_STREAMING | MG_LED_RECORDING)) != 0;

	if (!capturing) {
		atomic_set(&capture_lit, 0);
	} else if (on && rc == 0 && (p == mg_led_capture_pattern()) && !atomic_get(&capture_lit)) {
		atomic_set(&capture_lit, 1);
		k_sem_give(&capture_lit_sem);
	}
	int64_t next = mg_led_pattern_next(pat, t);

	next = soonest(next, face_until ? face_until - now : -1);
	next = soonest(next, event_until ? event_until - now : -1);
	next = soonest(next, command_until ? command_until - now : -1);
	next = soonest(next, retry > 0 ? retry : -1);
	if (atomic_get(&dark)) {
		next = 0; /* gone dark while this frame went out (a power off): its frame next */
	}
	if (next >= 0) {
		k_work_reschedule(&tick, K_MSEC(MAX(next, 1)));
	}
}

static void kick(void)
{
	k_work_reschedule(&tick, K_NO_WAIT);
}

void mg_led_set(uint32_t flag, bool on)
{
	if (flag == MG_LED_STREAMING && on && !(atomic_get(&flags) & MG_LED_STREAMING)) {
		LOG_INF("mg.face: listening");
	}
	if (on) {
		atomic_or(&flags, flag);
	} else {
		atomic_and(&flags, ~flag);
	}
	kick();
}

void mg_led_set_link(enum mg_led_link l)
{
	atomic_set(&link, l);
	kick();
}

void mg_led_set_face(enum mg_led_face f, const char *why)
{
	atomic_set(&face, f);
	atomic_set(&face_new, 1); /* the tick times it */
	if (why) {
		LOG_INF("mg.face: %s (%s)", FACE_NAMES[f], why);
	} else {
		LOG_INF("mg.face: %s", FACE_NAMES[f]);
	}
	kick();
}

enum mg_led_face mg_led_face(void)
{
	return atomic_get(&face);
}

void mg_led_command(enum mg_led_command c, uint32_t duration_ms)
{
	atomic_set(&command_ms, (atomic_val_t)duration_ms);
	atomic_set(&command, c);
	atomic_set(&command_new, 1);
	kick();
}

void mg_led_event(enum mg_led_event e)
{
	const struct mg_led_pattern *p = mg_led_event_pattern(e);

	if (!p) {
		return;
	}
	atomic_set(&event, e);
	atomic_set(&event_new, 1);
	kick();
}

void mg_led_buzz(uint16_t freq_hz, uint16_t duration_ms, uint8_t volume)
{
	/* No buzzer on this board: the LED lights for the buzz duration.
	 * Frequency and volume are accepted and stored but have no effect. */
	ARG_UNUSED(freq_hz);
	if (volume == 0) {
		return;
	}
	atomic_set(&buzz_ms, duration_ms);
	atomic_set(&buzz_new, 1);
	k_work_reschedule(&tick, K_NO_WAIT);
}

/* The dark frame goes out from the tick, as every frame and every call of
 * the board's cue hooks does (the system work queue), right after a frame
 * in progress there, so none is lit after it. */
void mg_led_shutdown(void)
{
	if (!atomic_get(&dark)) {
		/* Asked again while dark (a power off waiting for it), what
		 * already went out stands. */
		atomic_set(&dark_out, 0);
		atomic_set(&dark, 1);
	}
	mg_button_prompts_hidden(); /* dark: no prompt shows; its return begins a new showing */
	k_work_reschedule(&tick, K_NO_WAIT);
}

bool mg_led_dark_shown(void)
{
	return atomic_get(&dark) && atomic_get(&dark_out);
}

unsigned int mg_led_dark_left(void)
{
	return (unsigned int)atomic_get(&dark_left);
}

void mg_led_resume(void)
{
	atomic_set(&dark, 0);
	mg_button_prompts_resumed();
	k_work_reschedule(&tick, K_NO_WAIT);
}

void mg_led_init(void)
{
	k_work_init_delayable(&tick, tick_fn);
	(void)led0_up(); /* off from the start; not ready yet: the tick tries again */
	k_work_reschedule(&tick, K_NO_WAIT);
}
