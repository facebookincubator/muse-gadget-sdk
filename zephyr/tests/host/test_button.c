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

/* The button's event path (src/mg_button.c) against the host kernel shim:
 * gpio-keys reports edges from boot, so an edge before mg_button_init() (the
 * core up) is dropped, never queued on a work item that isn't set up; from
 * mg_button_init() on, each edge reaches the core in order. A confirm prompt
 * (mg_button_arm_prompt()) takes a real press as after it only if the button
 * was seen up after it armed, however late the press is reported; injected
 * events go by their order. Built for a board without sw0 (test_button) and
 * for one whose pin the test sets, with an update key (CONFIG_MG_UPDATE_KEY)
 * held to the same rule (test_button_sw0, HOST_SW0). */

#include <errno.h>
#include <stdio.h>

#include <zephyr/drivers/gpio.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>

#include "check.h"
#include "mg_app.h"
#include "mg_button.h"
#include "mg_core.h"

extern void (*const host_input_cb)(struct input_event *, void *);

static int core_events, core_pressed, core_real, core_after_arm;
static int presses_after, presses_before; /* real presses, by after_arm */

void mg_core_button_ev(bool pressed, int64_t at_ms, bool real, bool after_arm)
{
	(void)at_ms;
	core_events++;
	core_pressed = pressed;
	core_real = real;
	core_after_arm = after_arm;
	if (pressed && real) {
		if (after_arm) {
			presses_after++;
		} else {
			presses_before++;
		}
	}
}

#if defined(CONFIG_MG_UPDATE_KEY)
static int key_level;                          /* the update key's pin */
static int key_presses_after, key_presses_before; /* its real presses, by after_arm */

bool mg_board_update_key_down(void)
{
	return key_level != 0;
}

void mg_core_update_key_ev(bool pressed, bool real, bool after_arm)
{
	if (pressed && real) {
		if (after_arm) {
			key_presses_after++;
		} else {
			key_presses_before++;
		}
	}
}

/* The update key pressed or released, and its driver reporting it. */
static void update_key(int down)
{
	key_level = down;
	mg_button_update_key(down, true);
}
#endif

/* gpio-keys reporting an edge: its pin read and the report are one step. */
static void edge(int value)
{
	struct input_event e = {.type = INPUT_EV_KEY, .code = INPUT_KEY_ENTER, .value = value};

	host_input_cb(&e, NULL);
}

/* The button pressed or released, and gpio-keys reporting it. */
static void button(int down)
{
#if defined(HOST_SW0)
	host_sw0_level = down;
#endif
	edge(down);
}

static void test_edges_before_init(void)
{
	printf("  button: an edge before the core is up is dropped\n");
	edge(1);
	edge(0);
	mg_button_inject(true);
	CHECK(host_null_work_submits == 0);
	CHECK(core_events == 0);
	mg_button_init();
	edge(1);
	CHECK(host_null_work_submits == 0);
	CHECK(core_events == 1 && core_pressed && core_real);
	edge(0);
	CHECK(core_events == 2 && !core_pressed && core_real);
	mg_button_inject(true);
	CHECK(core_events == 3 && core_pressed && !core_real);
	mg_button_inject(false);
}

/* The button up when a prompt arms, then pressed: the press counts, however
 * soon gpio-keys reports it (no time decides it), and so does each press
 * after. A board without sw0 reads up. */
static void test_press_after_prompt_counts(void)
{
	int before = presses_before, after = presses_after;

	printf("  button: a press after the prompt armed counts\n");
	mg_button_arm_prompt();
	button(1);
	CHECK(core_pressed && core_real && core_after_arm);
	button(0);
	CHECK(!core_pressed && core_after_arm);
	host_advance(300);
	button(1);
	button(0);
	CHECK(presses_after == after + 2 && presses_before == before);
}

/* Injected events, as before: queued before a prompt, dropped as they come
 * out; queued after it, taken in order whatever the button's pin says. */
static void test_injected_by_order(void)
{
	int n;

	printf("  button: injected events go by their order\n");
	host_work_stalled = true; /* the app work queue busy */
	mg_button_inject(true);
	mg_button_inject(false);
	mg_button_arm_prompt();
	n = core_events;
	host_work_resume();
	CHECK(core_events == n);
#if defined(HOST_SW0)
	host_sw0_level = 1; /* the button down from before the next prompt */
#endif
	mg_button_arm_prompt();
	mg_button_inject(true);
	CHECK(core_events == n + 1 && core_pressed && !core_real && core_after_arm);
	mg_button_inject(false);
	CHECK(core_events == n + 2 && !core_pressed && !core_real && core_after_arm);
#if defined(HOST_SW0)
	button(0);
#endif
}

#if defined(HOST_SW0)
/* The button already down when a prompt arms, gpio-keys yet to report it:
 * its press, reported after the arm (seconds later, with gpio-keys or the
 * queue stalled), doesn't count, nor does anything but its release; after
 * that release the next press counts. One press then, as ever. */
static void test_press_down_at_arm_never_counts(void)
{
	int before = presses_before, after = presses_after;

	printf("  button: a press down when the prompt armed never counts, however late it's "
	       "reported\n");
	host_sw0_level = 1;
	mg_button_arm_prompt();
	host_advance(3000);
	edge(1);
	CHECK(core_pressed && core_real && !core_after_arm);
	CHECK(presses_before == before + 1 && presses_after == after);
	host_advance(500);
	button(0);
	CHECK(!core_pressed && core_real);
	host_advance(200);
	button(1);
	CHECK(core_pressed && core_real && core_after_arm);
	button(0);
	CHECK(presses_before == before + 1 && presses_after == after + 1);
}

/* Down at the arm, with its press already queued (or taken) before it: the
 * release of an earlier press queued before the arm shows nothing about
 * after it, so a press reported after the arm still waits for a release
 * queued after it. */
static void test_release_before_arm_shows_nothing(void)
{
	int before = presses_before, after = presses_after;

	printf("  button: a release queued before the prompt doesn't free the next press\n");
	host_work_stalled = true;
	button(1);
	button(0);
	host_sw0_level = 1; /* pressed again, gpio-keys yet to report it */
	mg_button_arm_prompt();
	host_work_resume();
	CHECK(presses_before == before + 1 && presses_after == after); /* queued before */
	host_advance(400);
	edge(1);
	CHECK(core_pressed && !core_after_arm);
	host_advance(400);
	button(0);
	host_advance(400);
	button(1);
	CHECK(core_pressed && core_after_arm);
	button(0);
	CHECK(presses_before == before + 2 && presses_after == after + 1);
}

/* A pin that can't be read counts as down: the next press waits for a
 * release. The arm only reads the pin, never configures it (gpio-keys owns
 * it, and a reconfigured pin loses its trigger). */
static void test_unreadable_pin_fails_closed(void)
{
	int after = presses_after;

	printf("  button: an unreadable pin at the arm counts as down; the arm never configures "
	       "it\n");
	host_sw0_level = -EIO;
	mg_button_arm_prompt();
	host_sw0_level = 0;
	host_advance(400);
	edge(1);
	CHECK(!core_after_arm && presses_after == after);
	host_advance(400);
	button(0);
	host_advance(400);
	button(1);
	CHECK(core_after_arm && presses_after == after + 1);
	button(0);
	CHECK(host_sw0_configures == 0);
}

/* The board's update key, by the same rule: down when the prompt arms, its
 * press (reported late) doesn't count; after its release the next does; up
 * at the arm, a press counts. The talk button's state is its own. */
static void test_update_key_same_rule(void)
{
	int talk_after = presses_after;

	printf("  update key: a press counts only with the key seen up after the prompt armed\n");
	key_level = 1;
	mg_button_arm_prompt();
	host_advance(3000);
	mg_button_update_key(true, true);
	CHECK(key_presses_before == 1 && key_presses_after == 0);
	host_advance(300);
	update_key(0);
	host_advance(300);
	update_key(1);
	update_key(0);
	CHECK(key_presses_before == 1 && key_presses_after == 1);
	/* Up at the arm: one press. The talk button, up too, still counts. */
	mg_button_arm_prompt();
	update_key(1);
	update_key(0);
	button(1);
	button(0);
	CHECK(key_presses_after == 2 && presses_after == talk_after + 1);
}

HOST_MAIN(test_edges_before_init, test_press_after_prompt_counts, test_injected_by_order,
	  test_press_down_at_arm_never_counts, test_release_before_arm_shows_nothing,
	  test_unreadable_pin_fails_closed, test_update_key_same_rule)
#else
HOST_MAIN(test_edges_before_init, test_press_after_prompt_counts, test_injected_by_order)
#endif
