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

#include "mg_button.h"

#include <zephyr/drivers/gpio.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include "mg_app.h"
#include "mg_core.h"
#include "mg_input_policy.h"
#include "mg_transport.h"

LOG_MODULE_REGISTER(mg_button, CONFIG_MG_LOG_LEVEL);

/* Button events are queued so none is lost between work runs, each with
 * the time it happened, where it came from (mg_input_policy.h) and a sequence
 * number taken when it was queued, and filtered as they come out, in order
 * (never drained and queued again, which could reorder them): a confirm
 * prompt drops injected events queued before it, and takes a real press as
 * one after it only if it was queued after the arm with the button seen up
 * since (mg_input_after_arm()). gpio-keys queues a real event in the same
 * breath as the pin read that found it (CONFIG_INPUT_MODE_SYNCHRONOUS: the
 * input callback runs in gpio-keys' own work item, no input thread between),
 * so a press queued after the arm was seen down after it. */
struct button_evt {
	int64_t at;
	uint32_t seq;
	uint8_t pressed;
	uint8_t real;   /* from the button's GPIO, not injected */
	uint8_t update; /* the board's update key (CONFIG_MG_UPDATE_KEY) */
};
K_MSGQ_DEFINE(button_q, sizeof(struct button_evt), 8, 8);
BUILD_ASSERT(!IS_ENABLED(CONFIG_INPUT) || IS_ENABLED(CONFIG_INPUT_MODE_SYNCHRONOUS),
	     "a button event is numbered as gpio-keys reads the pin: no input thread between");
static atomic_t seq_next = ATOMIC_INIT(1);
/* Events count from mg_button_init(), once the core is up: gpio-keys reports
 * edges from boot, before the app's state exists (an edge then is dropped,
 * never queued for a core that can't take it). */
static atomic_t taking;
/* The last prompt's arm, the talk button's and the update key's. Only the
 * app work queue touches them: button_fn() and mg_button_arm_prompt() (Link
 * setup's arm, the update prompt's arm work). */
static struct mg_input_arm arm;
#if defined(CONFIG_MG_UPDATE_KEY)
static struct mg_input_arm update_arm;
#endif

static void button_fn(struct k_work *w)
{
	struct button_evt e;

	ARG_UNUSED(w);
	while (k_msgq_get(&button_q, &e, K_NO_WAIT) == 0) {
		struct mg_input_arm *a = &arm;

#if defined(CONFIG_MG_UPDATE_KEY)
		if (e.update) {
			a = &update_arm;
		}
#endif
		bool after_arm = mg_input_after_arm(a, e.seq, e.real, e.pressed);

		if (!mg_input_keep_at_prompt(e.real, after_arm)) {
			LOG_INF("button: an injected %s queued before a confirm prompt dropped",
				e.pressed ? "press" : "release");
			continue;
		}
#if defined(CONFIG_MG_UPDATE_KEY)
		if (e.update) {
			LOG_INF("update key %s%s", e.pressed ? "down" : "up",
				e.real ? "" : " (injected)");
			mg_core_update_key_ev(e.pressed, e.real, after_arm);
			continue;
		}
#endif
		LOG_INF("button %s%s", e.pressed ? "down" : "up", e.real ? "" : " (injected)");
		mg_core_button_ev(e.pressed, e.at, e.real, after_arm);
	}
}

/* Defined, not initialized at run time: an edge can come before any init. */
static K_WORK_DEFINE(button_work, button_fn);

static void put(bool pressed, bool real, bool update)
{
	if (!atomic_get(&taking)) {
		LOG_INF("button: %s%s before the core is up: dropped", pressed ? "press" : "release",
			real ? "" : " (injected)");
		return;
	}
	struct button_evt v = {.at = k_uptime_get(),
			       .seq = (uint32_t)atomic_inc(&seq_next),
			       .pressed = pressed,
			       .real = real,
			       .update = update};

	if (k_msgq_put(&button_q, &v, K_NO_WAIT) == 0) {
		k_work_submit_to_queue(mg_app_wq(), &button_work);
	}
}

#if DT_NODE_EXISTS(DT_ALIAS(sw0))
static const struct gpio_dt_spec button_pin = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
#endif

/* The button's pin, read only: a gpio-keys pin is never configured here
 * (mg_button.h). Down, or not readable, is down; a board without sw0 reads
 * up. */
static bool sw0_down(void)
{
#if DT_NODE_EXISTS(DT_ALIAS(sw0))
	return !gpio_is_ready_dt(&button_pin) || gpio_pin_get_dt(&button_pin) != 0;
#else
	return false;
#endif
}

/* A confirm prompt was armed (Link setup's, the update's), on the app work
 * queue: events queued before now count as before it, and the pin says
 * whether the button is down from before it. A press queued after the mark
 * was seen down by gpio-keys after it, so with the pin read before the mark
 * too, that press was either down at the first read (held) or began after
 * it. */
void mg_button_arm_prompt(void)
{
	bool down = sw0_down();
#if defined(CONFIG_MG_UPDATE_KEY)
	bool key_down = mg_board_update_key_down();
#endif
	uint32_t seq = (uint32_t)atomic_get(&seq_next);

	arm = (struct mg_input_arm){.seq = seq, .held = sw0_down() || down};
	if (arm.held) {
		LOG_INF("button: down when the prompt armed: its release first, then a press");
	}
#if defined(CONFIG_MG_UPDATE_KEY)
	update_arm = (struct mg_input_arm){.seq = seq,
					   .held = mg_board_update_key_down() || key_down};
	if (update_arm.held) {
		LOG_INF("update key: down when the prompt armed: its release first, then a press");
	}
#endif
}

void mg_button_inject(bool pressed)
{
	put(pressed, false, false); /* the bench console: never the GPIO */
}

#if defined(CONFIG_MG_UPDATE_KEY)
void mg_button_update_key(bool pressed, bool real)
{
	put(pressed, real, true);
}
#endif

static void input_cb(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);
	if (evt->type == INPUT_EV_KEY && evt->code == INPUT_KEY_ENTER) {
		put(evt->value != 0, true, false); /* gpio-keys: the real button */
	}
}

INPUT_CALLBACK_DEFINE(NULL, input_cb, NULL);

bool mg_button_held_at_boot(void)
{
#if DT_NODE_EXISTS(DT_ALIAS(sw0))
	if (!gpio_is_ready_dt(&button_pin)) {
		return false;
	}
	if (!MG_SW0_GPIO_KEYS) {
		(void)gpio_pin_configure_dt(&button_pin, GPIO_INPUT);
	}
	return gpio_pin_get_dt(&button_pin) == 1;
#else
	return false;
#endif
}

void mg_button_init(void)
{
	atomic_set(&taking, 1);
}
