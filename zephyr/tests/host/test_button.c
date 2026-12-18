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

/* The button's event path (src/mg_button.c) and the LED tick that lights a
 * prompt's cue (src/mg_led.c) against the host kernel shim: gpio-keys
 * reports edges from boot, so an edge before mg_button_init() (the core up)
 * is dropped, never queued on a work item that isn't set up; from
 * mg_button_init() on, each edge reaches the core in order. At a confirm
 * prompt a real press counts only if its key was seen up while the LED
 * showed that prompt, however late the input stream delivers it. In the
 * app's synchronous input mode (prj.conf, CONFIG_INPUT_MODE_SYNCHRONOUS)
 * each report runs the callbacks as it is made; built as test_button_threaded
 * (Zephyr's default mode, for a board that picks it) the stream is a queue
 * the test drains when it likes (the input thread). gpio-keys' reports go
 * in as they're made, and a showing's marker as the LED tick lights the
 * prompt's cue. */

#include <stdio.h>

#include <zephyr/drivers/gpio.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>

#include "check.h"
#include "mg_button.h"
#include "mg_core.h"
#include "mg_input_policy.h"
#include "mg_led.h"

extern void (*const host_input_cb)(struct input_event *, void *);

#define SETUP  MG_BUTTON_PROMPT_SETUP
#define UPDATE MG_BUTTON_PROMPT_UPDATE

static int core_events, core_pressed, core_real, core_after;
/* Events the core would take as no change (mg_core.c: a press while it holds
 * one down, a release while it holds none) and drop: a press there never
 * reaches a prompt. */
static int core_dups;
static bool core_down;
static uint32_t press_up; /* up_show of the last press the core got */
static bool press_after;  /* and whether it was queued after the newest prompt went up */
static bool press_real;

void mg_core_button_ev(bool pressed, int64_t at_ms, bool real, bool after_arm, uint32_t up_show)
{
	(void)at_ms;
	core_events++;
	core_dups += pressed == core_down;
	core_down = pressed;
	core_pressed = pressed;
	core_real = real;
	core_after = after_arm;
	if (pressed) {
		press_up = up_show;
		press_after = after_arm;
		press_real = real;
	}
}

/* Whether the last press the core got confirms prompt p (mg_core.c's rule). */
static bool counts(enum mg_button_prompt p)
{
	return mg_input_press_counts(press_real, press_after, mg_button_press_counts(p, press_up));
}

/* The input stream, in order. */
#define UPDATE_KEY 0x100 /* the board's update key: its callback's code */
static struct input_event stream[16];
static int stream_head, stream_used;
static bool stream_full; /* the input queue has no room */
static int32_t last_marker; /* the value of the newest vendor event reported */
int host_sw0_level; /* the raw pin, read by the boot and by a showing's marker */
int host_sw0_rc;    /* nonzero: a read of it fails */
int host_sib_level; /* HOST_SW0_SIBLING: the other ENTER key's pin */
int host_sw0_configures, host_sw0_reads;
struct gpio_callback *host_sw0_callback, *host_sib_callback;
int host_update_level; /* the update key's pin */
struct gpio_callback *host_update_callback;
int host_led_level, host_led_rc, host_led_writes;
void (*host_led_writing)(int value);
#if defined(HOST_SW0_PARENT_DISABLED)
/* sw0's gpio-keys parent is disabled: no device of it exists (none is
 * defined here, so naming one fails the link, as on Zephyr), and the
 * board's own driver reports the key. */
static const struct device talk_dev = {.name = "board_key"};
#elif defined(HOST_SW0_DISABLED)
/* sw0 itself is disabled: its gpio-keys node's device exists and reports
 * that node's other keys, never sw0's; the board's own driver reports it. */
const struct device host_device_sw0_parent = {.name = "gpio_keys"};
static const struct device talk_dev = {.name = "board_key"};
#else
const struct device host_device_sw0_parent = {.name = "gpio_keys"};
#define talk_dev host_device_sw0_parent
#endif
static const struct device board_keys = {.name = "board_keys"};
static int update_presses, update_counted;
static bool upd_lock_held; /* another thread holds the update lock */

/* The update key's press on the app work queue, as mg_core.c takes it to
 * the update prompt: under the update lock, which the input callback must
 * never wait for (the shim runs work it doesn't hold at once). */
void mg_core_update_press(bool real, uint32_t up_show)
{
	CHECK(!upd_lock_held);
	update_presses++;
	update_counted += real && mg_led_update_cue_showing() &&
			  mg_button_press_counts(UPDATE, up_show);
}

/* The board names its update key's pin (mg_app.h); with
 * HOST_UPDATE_UNNAMED its hook names none. */
const struct gpio_dt_spec *mg_board_update_key_pin(void)
{
#if defined(HOST_UPDATE_UNNAMED)
	return NULL;
#else
	static const struct gpio_dt_spec pin = {HOST_PIN_UPDATE};

	return &pin;
#endif
}

/* Every callback sees the event (the board's own callback passes its
 * update key's to mg_core_update_key(), which hands them to
 * mg_button_update_key()). */
static void process(struct input_event *e)
{
	host_input_cb(e, NULL);
	if (e->type == INPUT_EV_KEY && e->code == UPDATE_KEY) {
		mg_button_update_key(e->value != 0, true);
	}
}

/* As Zephyr's subsys/input/input.c: synchronous, the callbacks run in the
 * report; threaded, the event waits in the queue, and a full queue drops
 * it (gpio-keys has already changed its state and never reports it
 * again). */
int input_report(const struct device *dev, uint8_t type, uint16_t code, int32_t value, bool sync,
		 k_timeout_t timeout)
{
	struct input_event e = {.dev = dev, .sync = sync, .type = type, .code = code, .value = value};

	(void)timeout;
#if !defined(CONFIG_INPUT_MODE_SYNCHRONOUS)
	if (stream_full || stream_used == (int)ARRAY_SIZE(stream)) {
		return -ENOMSG;
	}
#endif
	if (type == INPUT_EV_VENDOR_START) {
		last_marker = value;
	}
#if defined(CONFIG_INPUT_MODE_SYNCHRONOUS)
	process(&e);
#else
	stream[(stream_head + stream_used++) % ARRAY_SIZE(stream)] = e;
#endif
	return 0;
}

/* The input thread runs: each queued event, in order (nothing waits in
 * the synchronous mode). */
static void deliver(void)
{
	while (stream_used) {
		struct input_event e = stream[stream_head];

		stream_head = (stream_head + 1) % ARRAY_SIZE(stream);
		stream_used--;
		process(&e);
	}
}

/* The talk key's pin changes: its edge runs the callbacks on it (gpio-keys'
 * own only schedules its debounced sample). */
static void pin(int level)
{
	if (level != host_sw0_level) {
		host_sw0_level = level;
		if (host_sw0_callback) {
			host_sw0_callback->handler(NULL, host_sw0_callback, host_sw0_callback->pin_mask);
		}
	}
}

/* gpio-keys samples the talk key at level (its debounce over) and reports
 * the change. */
static void sample(int level)
{
	pin(level);
	(void)input_report(&talk_dev, INPUT_EV_KEY, INPUT_KEY_ENTER, level, true, K_FOREVER);
}

static void edge(int value)
{
	sample(value);
	deliver();
}

#if defined(HOST_SW0_SIBLING)
/* The other key coded ENTER on sw0's gpio-keys node: its pin, and
 * gpio-keys' report of it (the same device and code as sw0's). */
static void sib_pin(int level)
{
	if (level != host_sib_level) {
		host_sib_level = level;
		if (host_sib_callback) {
			host_sib_callback->handler(NULL, host_sib_callback, host_sib_callback->pin_mask);
		}
	}
}

static void sib_edge(int level)
{
	sib_pin(level);
	(void)input_report(&talk_dev, INPUT_EV_KEY, INPUT_KEY_ENTER, level, true, K_FOREVER);
	deliver();
}
#endif

/* The update key's pin changes: its edge runs the callbacks on it. */
static void update_pin(int level)
{
	if (level != host_update_level) {
		host_update_level = level;
		if (host_update_callback) {
			host_update_callback->handler(NULL, host_update_callback,
						      host_update_callback->pin_mask);
		}
	}
}

static void update_sample(int level)
{
	update_pin(level);
	(void)input_report(&board_keys, INPUT_EV_KEY, UPDATE_KEY, level, true, K_FOREVER);
}

static uint32_t flag_of(enum mg_button_prompt p)
{
	return p == SETUP ? MG_LED_PAIR_PENDING : MG_LED_UPDATE_PROMPT;
}

/* A prompt is put up (mg_setup.c, mg_ota.c) and its LED flag set; the
 * tick hasn't run yet. */
static void put_up(enum mg_button_prompt p)
{
	mg_button_flush_injected(p);
	mg_led_set(flag_of(p), true);
}

static void take_down(enum mg_button_prompt p)
{
	mg_led_set(flag_of(p), false);
	host_advance(0);
}

static bool cue_lit(void)
{
	return host_led_level == 1;
}

#if defined(HOST_BOARD_CUE)
static int cue_level; /* the board's own cue output (below) */
#endif

/* Whatever shows the cue is lit now. */
static bool led_shows(void)
{
#if defined(HOST_BOARD_CUE)
	return cue_level == 1;
#else
	return cue_lit();
#endif
}

/* The LED tick runs, and the cue lights (both prompts' patterns begin
 * lit; put up while the LED is lit already, the cue first shows its dark
 * part, then lights). */
#define LIGHT_MS 30
static void light(void)
{
	bool lit_before = led_shows();

	host_advance(0);
	for (int i = 0; lit_before && !led_shows() && i < 130; i++) {
		host_advance(1);
	}
	host_advance(LIGHT_MS);
}

/* The key goes down while the LED's next lit frame is being written, before
 * it shows. */
static void press_while_lighting(int value)
{
	if (value) {
		host_led_writing = NULL;
		pin(1);
	}
}

static void test_edges_before_init(void)
{
	printf("  button: an edge before the core is up is dropped\n");
	mg_led_init();
	host_advance(0);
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

/* A press made before the prompt never confirms it, however late it's
 * reported; one made after its cue lit always does, the first one included;
 * nothing locks the key out. */
static void test_press_after_prompt(void)
{
	printf("  button: a press counts at a prompt only if its key was seen up while it showed\n");
	/* Up when the cue lit, pressed right after, before any other work ran
	 * and with no sample in between: the first press counts. */
	put_up(SETUP);
	light();
	CHECK(cue_lit());
	sample(1);
	deliver();
	CHECK(core_pressed && core_real && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* Pressed as the cue's first frame was being written, before it lit:
	 * the pin is read only once that frame is out, so the press confirms
	 * nothing; the press after its release does. */
	put_up(SETUP);
	host_led_writing = press_while_lighting;
	light();
	CHECK(cue_lit() && host_sw0_level == 1);
	sample(1);
	deliver();
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* Put up, its cue not lit yet: nothing counts for it; once lit, the
	 * next press does. */
	put_up(SETUP);
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	light();
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* A whole press taken before the prompt, its report stalled seconds
	 * past it. */
	sample(1);
	sample(0);
	put_up(SETUP);
	light();
	host_advance(5000);
	deliver();
	CHECK(!core_pressed && !counts(SETUP));
	edge(1); /* the next press */
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* In gpio-keys' debounce when the cue lit (the pin down, not reported
	 * yet), reported after its marker: the pin read right before the
	 * marker found it down, so it confirms nothing; the press after its
	 * release does. */
	host_sw0_level = 1;
	put_up(SETUP);
	light();
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* Pressed and reported before the cue, its release in gpio-keys'
	 * debounce when the cue lit (the pin up, the key down in the stream):
	 * no evidence from the marker; the release gpio-keys reports after it
	 * is, so the first press after that counts. */
	sample(1);
	host_sw0_level = 0;
	put_up(SETUP);
	light();
	sample(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* The pin's read fails as the cue lights: no evidence. A press then
	 * confirms nothing and the next one does; a read that works at a
	 * later frame of the cue gives it, and the first press counts. */
	host_sw0_rc = -EIO;
	put_up(SETUP);
	light();
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);
	put_up(SETUP);
	light();
	host_sw0_rc = 0;
	host_advance(100);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* Held through the prompt, its report stalled: the press doesn't count,
	 * the next one does. */
	sample(1);
	put_up(SETUP);
	light();
	host_advance(3000);
	sample(0);
	deliver();
	CHECK(!core_pressed && !counts(SETUP));
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* Made after the cue lit, reported seconds late: it counts. */
	put_up(SETUP);
	light();
	sample(1);
	host_advance(3000);
	deliver();
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* The prompt put up again on the cue that stays lit (a takeover): a key
	 * down since the earlier showing confirms nothing; the next press does. */
	put_up(SETUP);
	light();
	sample(1);
	put_up(SETUP);
	light();
	deliver();
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);

	/* An injected press goes by order. */
	put_up(SETUP);
	mg_button_inject(true);
	CHECK(core_pressed && !core_real && core_after && counts(SETUP));
	mg_button_inject(false);
	take_down(SETUP);
}

/* The key's state at the marker is gpio-keys' debounced state and its pin
 * read then: a pin that reads down at the arm with no change reported (a
 * short pulse gpio-keys debounces away) gives nothing there, the cue's
 * next frame reads it up and gives the showing, and the first press counts;
 * a press reported before the cue, its pin bouncing up at the arm, doesn't
 * count. */
static void test_debounced_state(void)
{
	printf("  button: the key's state as the cue lit is its debounced state\n");
	host_sw0_level = 1;
	put_up(SETUP);
	light();
	CHECK(cue_lit());
	host_sw0_level = 0;
	host_advance(3000); /* gpio-keys samples it up, unchanged: no report; the cue's frames read it */
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	sample(1);
	host_sw0_level = 0;
	put_up(SETUP);
	light();
	host_sw0_level = 1;
	deliver();
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	edge(1); /* the next press counts */
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* A pulse on the pin as the cue lights, debounced away (no report):
	 * its release's edge reads the pin up at once, so a press begun right
	 * after it, before the cue's next frame, counts. */
	host_sw0_level = 1;
	put_up(SETUP);
	light();
	pin(0);
	sample(1);
	deliver();
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* The same pulse, its edge's read held up behind other work until the
	 * user's press has begun: the pin reads down by then, but it had an
	 * edge since the read that found it down, so it went up after the cue
	 * lit, and the press counts. */
	host_sw0_level = 1;
	put_up(SETUP);
	light();
	host_hold_work = true; /* the system work queue is busy */
	pin(0);
	pin(1);
	host_release_work();
	sample(1);
	deliver();
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);
}

/* A full input queue. A release gpio-keys reports while it's full: the
 * app's synchronous mode has no queue, so the release reaches the button
 * and the first press after the next cue counts; in the threaded mode
 * it's dropped and the key stays down in the stream, so that press is taken
 * with no confirm, and its release lets the next one count. A marker the
 * queue had no room for (threaded): the cue lights, but its showing waits
 * for the marker, so a press before it's in confirms nothing; the marker
 * is tried again until it's in, and the next press confirms. */
static void test_queue_full(void)
{
	printf("  button: a full input queue loses no release and arms the cue once its marker is in\n");
	edge(1);
	stream_full = true;
	sample(0);
	stream_full = false;
	put_up(SETUP);
	light();
	CHECK(cue_lit());
	edge(1);
#if defined(MG_TEST_INPUT_THREAD)
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	edge(1);
#endif
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

#if !defined(CONFIG_INPUT_MODE_SYNCHRONOUS)
	stream_full = true;
	put_up(SETUP);
	light();
	CHECK(cue_lit());
	stream_full = false;
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	host_advance(10); /* the marker tried again: in */
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);
#endif
}

/* Each prompt goes by its own showing: an update prompt put up under the
 * setup cue never voids a setup press already queued. */
static void test_prompts_apart(void)
{
	printf("  button: putting up one prompt leaves a press queued for another\n");
	put_up(SETUP);
	light();
	host_hold_work = true; /* the app work queue is busy */
	edge(1);
	put_up(UPDATE);
	host_release_work();
	CHECK(core_pressed && !core_after && counts(SETUP) && !counts(UPDATE));
	edge(0);
	take_down(SETUP);
	take_down(UPDATE);
}

/* Every way the LED stops showing a prompt's cue ends its showing, and its
 * return begins a new one: the buzz's solid light, the LED going dark, a
 * write that failed. A cue that returns on a lit LED (the buzz's solid
 * light) first shows its dark part, so its start can be seen: a press then
 * counts for nothing, and its showing begins at the lit frame after it. */
static void test_cue_covered(void)
{
	printf("  button: a buzz, a dark LED or a failed write ends the prompt's showing\n");
	put_up(SETUP);
	light();
	mg_led_buzz(0, 100, 1);
	host_advance(0);
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	host_advance(100); /* the buzz over: the cue back, its dark part first */
	CHECK(!cue_lit());
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	host_advance(50); /* its lit frame: a new showing */
	CHECK(cue_lit());
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);

	mg_led_shutdown();
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	mg_led_resume();
	light();
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	host_led_rc = -EIO;
	put_up(SETUP);
	light();
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	host_led_rc = 0;
	host_advance(100);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* The update cue (120 ms on, 120 off, 120 on, 440 off) covered by a
	 * buzz that ends in its long dark part: its new showing starts the
	 * pattern over at its first dark part (the buzz left the LED lit), so it
	 * begins on the lit frame after it, and a press counts only once that
	 * frame is out. */
	put_up(UPDATE);
	host_advance(0);
	host_advance(400);
	mg_led_buzz(0, 100, 1);
	host_advance(0);
	host_advance(99);
	edge(1);
	CHECK(core_pressed && !counts(UPDATE));
	edge(0);
	host_advance(21); /* the buzz over, the cue back: its dark part */
	CHECK(!cue_lit());
	edge(1);
	CHECK(core_pressed && !counts(UPDATE));
	edge(0);
	host_advance(120); /* its lit frame */
	CHECK(cue_lit());
	edge(1);
	CHECK(core_pressed && counts(UPDATE));
	edge(0);
	take_down(UPDATE);

	/* The mic's solid light on (a talk turn), then the setup prompt, which
	 * covers it: the LED goes dark for the cue's dark part, then lights,
	 * and only a press after that counts. */
	mg_led_set(MG_LED_STREAMING, true);
	host_advance(0);
	CHECK(cue_lit());
	put_up(SETUP);
	host_advance(0);
	CHECK(!cue_lit());
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	host_advance(50);
	CHECK(cue_lit());
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);
	mg_led_set(MG_LED_STREAMING, false);
	host_advance(0);
}

/* A prompt put up on a lit LED shows its cue's dark part for all of its
 * time, however soon something else asks the tick for a frame (a link
 * change, a face): the cue lights only once it's over, so its start shows,
 * and only a press after that counts. */
static void test_cue_lead_in(void)
{
	printf("  button: a prompt put up on a lit LED stays dark for its cue's whole dark part\n");
	mg_led_set(MG_LED_STREAMING, true); /* the mic's solid light */
	host_advance(0);
	CHECK(cue_lit());
	put_up(SETUP);
	host_advance(0);
	CHECK(!cue_lit());
	host_advance(10);
	mg_led_set_link(MG_LED_LINK_CONNECTING); /* a frame asked for 10 ms in */
	host_advance(0);
	CHECK(!cue_lit());
	mg_led_set_face(MG_LED_FACE_THINKING, NULL);
	host_advance(0);
	CHECK(!cue_lit());
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	host_advance(40); /* the setup cue's 50 ms dark part over */
	CHECK(cue_lit());
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);
	mg_led_set(MG_LED_STREAMING, false);
	mg_led_set_face(MG_LED_FACE_IDLE, NULL);
	host_advance(0);

	/* The update cue's 120 ms dark part, on a device.led light. */
	mg_led_command(MG_LED_COMMAND_ON, 10000);
	host_advance(0);
	CHECK(cue_lit());
	put_up(UPDATE);
	host_advance(0);
	CHECK(!cue_lit());
	host_advance(60);
	mg_led_set_link(MG_LED_LINK_SESSION); /* a frame asked for 60 ms in */
	host_advance(0);
	CHECK(!cue_lit());
	edge(1);
	CHECK(core_pressed && !counts(UPDATE));
	edge(0);
	host_advance(60); /* its dark part over */
	CHECK(cue_lit());
	edge(1);
	CHECK(core_pressed && counts(UPDATE));
	edge(0);
	take_down(UPDATE);
	mg_led_command(MG_LED_COMMAND_NONE, 0);
	host_advance(0);
}

/* A power off while the LED tick writes a lit frame (the mic's solid
 * light): the dark frame goes out after it, from the tick, so the LED is
 * never left lit for System OFF, and the power off sees it went out. */
static void power_off_mid_frame(int value)
{
	if (value == 1) {
		host_led_writing = NULL;
		mg_led_shutdown();
	}
}

static void test_power_off_dark(void)
{
	printf("  led: a power off while a lit frame goes out leaves the LED dark\n");
	host_led_writing = power_off_mid_frame;
	mg_led_set(MG_LED_STREAMING, true);
	host_advance(0);
	host_advance(10);
	CHECK(!cue_lit());
	CHECK(mg_led_dark_shown());
	mg_led_set(MG_LED_STREAMING, false);
	mg_led_resume(); /* the power off couldn't go ahead */
	host_advance(0);
	CHECK(!mg_led_dark_shown());

	/* Its dark frame's write fails: the LED may still be lit, so it
	 * hasn't gone out; written again, it has. */
	mg_led_set(MG_LED_STREAMING, true);
	host_advance(0);
	CHECK(cue_lit());
	host_led_rc = -EIO;
	mg_led_shutdown();
	host_advance(0);
	CHECK(cue_lit() && !mg_led_dark_shown());
	host_advance(50);
	CHECK(!mg_led_dark_shown());
	host_led_rc = 0;
	host_advance(10);
	CHECK(!cue_lit() && mg_led_dark_shown());
	mg_led_set(MG_LED_STREAMING, false);
	mg_led_resume();
	host_advance(0);
}

/* One foreign source's vendor event, naming the takeover's showing with
 * every key read up (each key's up bit set: only its source keeps it from
 * being a marker). */
static void foreign_marker_from(const struct device *dev)
{
	put_up(SETUP);
	light();
	int32_t next = last_marker + 1; /* the takeover's showing */

	(void)input_report(dev, INPUT_EV_VENDOR_START, 0xffff, next, true, K_NO_WAIT);
	edge(1);
	put_up(SETUP); /* a takeover: the next showing, the key down */
	light();
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);
}

/* Only the button's own markers move a key's evidence: another device's
 * vendor event, or one with no device (the input shell's report), naming
 * the next showing gives a press made before it nothing. */
static void test_foreign_marker(void)
{
	static const struct device other = {.name = "other"};

	printf("  button: a vendor event from another source is no marker\n");
	foreign_marker_from(&other);
	foreign_marker_from(NULL);
}

/* Only sw0's gpio-keys device is the button: another device's ENTER, or
 * the input shell's, is neither a press nor a release of it. */
static void test_foreign_enter(void)
{
	static const struct device other = {.name = "other"};

	printf("  button: ENTER from another source is not the button\n");
	sample(1); /* held before the prompt */
	put_up(SETUP);
	light();
	deliver();
	int before = core_events;

	(void)input_report(&other, INPUT_EV_KEY, INPUT_KEY_ENTER, 0, true, K_NO_WAIT);
	(void)input_report(NULL, INPUT_EV_KEY, INPUT_KEY_ENTER, 0, true, K_NO_WAIT);
	(void)input_report(NULL, INPUT_EV_KEY, INPUT_KEY_ENTER, 1, true, K_NO_WAIT);
	deliver();
	CHECK(core_events == before && !counts(SETUP));
	edge(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);
}

/* The update prompt: it counts presses only while its cue shows; a cover
 * (the setup cue, the mic's light) disarms it and its uncovering starts a
 * fresh showing; a prompt put up after a press was taken never counts it. */
static void test_update_prompt_shown(void)
{
	printf("  button: the update prompt counts presses only while its cue shows\n");
	put_up(UPDATE);
	light();
	edge(1);
	CHECK(counts(UPDATE) && !counts(SETUP));
	edge(0);

	/* Covered by the mic's light: a press then counts for nothing, nor
	 * once the cue is back while the key is still down; after its
	 * release the next press does. */
	mg_led_set(MG_LED_STREAMING, true);
	host_advance(0);
	sample(1);
	mg_led_set(MG_LED_STREAMING, false);
	light();
	deliver();
	CHECK(core_pressed && !counts(UPDATE));
	edge(0);
	edge(1);
	CHECK(counts(UPDATE));
	edge(0);

	/* Taken while it showed, consumed after a cover: it doesn't count. */
	edge(1);
	mg_led_set(MG_LED_STREAMING, true);
	host_advance(0);
	CHECK(!counts(UPDATE));
	edge(0);
	mg_led_set(MG_LED_STREAMING, false);
	light();

	/* A new update prompt put up after a press was taken: that press never
	 * answers it (checked again when the prompt takes it). */
	edge(1);
	put_up(UPDATE);
	CHECK(!counts(UPDATE));
	edge(0);
	light();

	/* The setup cue covers it: a press counts for setup, not the update;
	 * an update put up under the setup cue leaves setup's first press
	 * counting. */
	put_up(SETUP);
	light();
	put_up(UPDATE);
	light();
	edge(1);
	CHECK(counts(SETUP) && !counts(UPDATE));
	edge(0);
	take_down(SETUP); /* setup over: the update's cue shows, the key up */
	light();
	edge(1);
	CHECK(counts(UPDATE) && !counts(SETUP));
	edge(0);
	take_down(UPDATE);
}

/* The board's update key, by the same rule. */
static void test_update_key(void)
{
	printf("  button: the update key counts only if seen up while the update cue showed\n");
	put_up(UPDATE);
	light();
	update_sample(1); /* up when the cue lit: the first press counts */
	deliver();
	CHECK(update_presses == 1 && update_counted == 1);
	update_sample(0);
	deliver();
	take_down(UPDATE);

	update_sample(1); /* before the prompt, reported late */
	put_up(UPDATE);
	light();
	host_advance(3000);
	deliver();
	CHECK(update_presses == 2 && update_counted == 1);
	update_sample(0);
	update_sample(1); /* the next press */
	deliver();
	CHECK(update_presses == 3 && update_counted == 2);
	update_sample(0);
	deliver();

	mg_led_set(MG_LED_STREAMING, true); /* covered: no press of it counts */
	host_advance(0);
	update_sample(1);
	deliver();
	CHECK(update_presses == 4 && update_counted == 2);
	update_sample(0);
	deliver();
	mg_led_set(MG_LED_STREAMING, false);
	take_down(UPDATE);

	/* Its pin down as the cue lights, its press not reported yet: the
	 * press confirms nothing; the press after its release does. */
	host_update_level = 1;
	put_up(UPDATE);
	light();
	update_sample(1);
	deliver();
	CHECK(update_presses == 5 && update_counted == 2);
	update_sample(0);
	update_sample(1);
	deliver();
	CHECK(update_presses == 6 && update_counted == 3);
	update_sample(0);
	deliver();
	take_down(UPDATE);

	/* A pulse on its pin as the cue lights, debounced away (no report), its
	 * edges' read held up behind other work until the user's press has
	 * begun: the pin reads down by then, but it had an edge since the read
	 * that found it down, so it went up after the cue lit, and the press
	 * counts. */
	host_update_level = 1;
	put_up(UPDATE);
	light();
	host_hold_work = true; /* the system work queue is busy */
	update_pin(0);
	update_pin(1);
	host_release_work();
	update_sample(1);
	deliver();
	CHECK(update_presses == 7 && update_counted == 4);
	update_sample(0);
	deliver();
	take_down(UPDATE);

	/* The update lock is held elsewhere as the key reports: the callback
	 * only queues the press and returns; the app work queue takes it once
	 * the lock is free, and it counts. */
	put_up(UPDATE);
	light();
	upd_lock_held = true;
	host_hold_work = true;
	update_sample(1);
	deliver();
	CHECK(update_presses == 7);
	update_sample(0);
	deliver();
	upd_lock_held = false;
	host_release_work();
	CHECK(update_presses == 8 && update_counted == 5);
	take_down(UPDATE);
}

#if defined(HOST_UPDATE_UNNAMED)
/* A board whose update key's hook names no pin: no read finds the key up,
 * so its debounced state alone never gives it up evidence. A press begun
 * just before the cue lit, still in gpio-keys' debounce (not reported) as
 * it lights, confirms nothing; the press after its release, reported while
 * the cue shows, does. */
static void test_update_key_unnamed(void)
{
	printf("  button: an update key with no pin named counts only after a release while the cue showed\n");
	host_update_level = 1; /* pressed, not reported yet */
	put_up(UPDATE);
	light();
	update_sample(1);
	deliver();
	CHECK(update_presses == 1 && update_counted == 0);
	update_sample(0);
	update_sample(1);
	deliver();
	CHECK(update_presses == 2 && update_counted == 1);
	update_sample(0);
	deliver();
	take_down(UPDATE);
}
#endif

#if !defined(HOST_BOARD_CUE) && !defined(HOST_NO_LED0) && !defined(HOST_LED0_DISABLED) && \
	!defined(HOST_SW0_SIBLING)
/* The core keeps one button, so another device's ENTER held down, the
 * bench's or a scripted press held, or a release the full queue dropped,
 * must never leave it holding a press: the board key's fresh press would be
 * dropped there (no change) and answer nothing. A press while it holds one
 * lets that one go first; a release the queue refused goes as soon as the
 * queue has room. Where the board key has up evidence (sw0 a gpio-keys
 * key) its press after a release with the cue lit confirms; ENTER from any
 * device never does (test_no_keys). */
#if defined(HOST_SW0_PARENT_DISABLED) || defined(HOST_SW0_DISABLED)
#define CONFIRMS false
#else
#define CONFIRMS true
#endif
static void test_one_button(void)
{
	int dups;

	printf("  button: another device's held ENTER or a dropped release never swallows a fresh press\n");
#if defined(HOST_SW0_PARENT_DISABLED) || defined(HOST_SW0_DISABLED)
	/* A keypad's ENTER held (a talk press), then the board key's (ENTER
	 * from any device is the talk button here): the board key's press
	 * reaches the core as a press; the keypad's late release is no release
	 * of it. */
	static const struct device keypad = {.name = "keypad"};

	dups = core_dups;
	(void)input_report(&keypad, INPUT_EV_KEY, INPUT_KEY_ENTER, 1, true, K_NO_WAIT);
	deliver();
	edge(1);
	CHECK(core_dups == dups && core_pressed && core_real);
	(void)input_report(&keypad, INPUT_EV_KEY, INPUT_KEY_ENTER, 0, true, K_NO_WAIT);
	deliver();
	CHECK(core_dups == dups && core_pressed);
	edge(0);
	CHECK(core_dups == dups && !core_pressed);
#endif

	/* The bench console's press held (injected, its release not sent yet):
	 * the board key's press still reaches the core as a press, and after
	 * its release the next one confirms; the bench's late release is no
	 * release of the board key's press. */
	mg_button_inject(true);
	put_up(UPDATE);
	light();
	dups = core_dups;
	edge(1);
	CHECK(core_dups == dups && core_pressed && core_real);
	edge(0);
	edge(1);
	CHECK(core_dups == dups && core_pressed && core_real && counts(UPDATE) == CONFIRMS);
	mg_button_inject(false);
	CHECK(core_dups == dups && core_pressed);
	edge(0);
	CHECK(core_dups == dups && !core_pressed);
	take_down(UPDATE);

	/* A second d while the console's d is held (and a second "talk down"
	 * while one is): a repeat, so nothing reaches the core (no release, no
	 * new press), even once a prompt went up: it ends no turn and answers
	 * nothing, and the one u (or "talk up") ends the press. A u whose d was
	 * refused (the console holds nothing) lets go of nothing. */
	mg_button_inject(true);
	CHECK(core_pressed && !core_real);
	int events = core_events;

	put_up(SETUP);
	light();
	mg_button_inject(true);
	CHECK(core_events == events && core_pressed); /* nothing for the prompt to take */
	mg_button_inject(false);
	CHECK(core_events == events + 1 && !core_pressed);
	take_down(SETUP);
	mg_core_button_from(true, 0, false);
	events = core_events;
	mg_core_button_from(true, 0, false);
	CHECK(core_events == events && core_pressed);
	mg_core_button_from(false, 0, false);
	CHECK(core_events == events + 1 && !core_pressed);
	edge(1);
	mg_button_inject(false);
	CHECK(core_pressed && core_real);
	edge(0);
	CHECK(!core_pressed);

	/* A bench-mode image's Nordic UART "talk down" held (scripted, through
	 * mg_core_button_from(); its "talk up" not sent yet): the board key's
	 * press still reaches the core as a press, and after its release the
	 * next one confirms; the late "talk up" is no release of it. */
	mg_core_button_from(true, 0, false);
	put_up(UPDATE);
	light();
	dups = core_dups;
	edge(1);
	CHECK(core_dups == dups && core_pressed && core_real);
	edge(0);
	edge(1);
	CHECK(core_dups == dups && core_pressed && core_real && counts(UPDATE) == CONFIRMS);
	mg_core_button_from(false, 0, false);
	CHECK(core_dups == dups && core_pressed);
	edge(0);
	CHECK(core_dups == dups && !core_pressed);
	take_down(UPDATE);

	/* A scripted "talk up" (and the bench console's u) queued just before
	 * a prompt went up, the app work queue busy: the release still reaches
	 * the core (only a press queued before a prompt is dropped there), so
	 * no turn stays open, and the board key's next press is a press. */
	mg_core_button_from(true, 0, false);
	CHECK(core_pressed && !core_real);
	host_hold_work = true;
	mg_core_button_from(false, 0, false);
	put_up(UPDATE);
	host_release_work();
	CHECK(!core_pressed);
	mg_button_inject(true);
	host_hold_work = true;
	mg_button_inject(false);
	put_up(UPDATE);
	host_release_work();
	CHECK(!core_pressed);
	dups = core_dups;
	edge(1);
	CHECK(core_dups == dups && core_pressed && core_real);
	edge(0);
	take_down(UPDATE);

	/* The link ends: a held Nordic UART "talk down" is the link's own, let
	 * go there (and by the core, mg_core_disconnected()), so the board key's
	 * next press reaches the core with no stray release ahead of it; the
	 * bench console's d held is not (its console can still send u): it
	 * stays the core's until its u. A "talk down" still queued when the
	 * link ended is dropped, never held with nothing left to release it. */
	mg_core_button_from(true, 0, false);
	CHECK(core_pressed && !core_real);
	CHECK(mg_button_link_ended());
	core_down = false; /* the core lets go of it */
	core_pressed = false;
	dups = core_dups;
	edge(1);
	CHECK(core_dups == dups && core_pressed && core_real);
	edge(0);
	mg_button_inject(true);
	CHECK(!mg_button_link_ended() && core_pressed && !core_real);
	mg_button_inject(false);
	CHECK(core_dups == dups && !core_pressed);
	host_hold_work = true;
	mg_core_button_from(true, 0, false);
	CHECK(mg_button_link_ended());
	host_release_work();
	CHECK(core_dups == dups && !core_pressed);
	edge(1);
	CHECK(core_dups == dups && core_pressed && core_real);
	edge(0);

	/* The app work queue busy: the board key's releases and presses fill
	 * the queue, and its last release finds it full. As soon as the queue
	 * drains the core gets that release, with no press after it (a talk
	 * turn never stays open until the next press), and the next press is
	 * a press there. */
	edge(1);
	host_hold_work = true;
	for (int i = 0; i < 4; i++) {
		edge(0);
		edge(1);
	}
	edge(0); /* the queue is full */
	host_release_work();
	CHECK(!core_pressed);
	dups = core_dups;
	edge(1);
	CHECK(core_dups == dups && core_pressed && core_real);
	edge(0);
}
#endif

#if defined(HOST_BOARD_CUE)
/* No led0, but the board's own cue output (an RGB LED, say): the cue shows
 * there, so the prompt arms and one press after it confirms; a failed write
 * there is no frame shown. The mic's light shows there too. */
static int cue_level, cue_rc;
static bool cue_ready = true;

bool mg_board_cue_ready(void)
{
	return cue_ready;
}

int mg_board_cue_set(bool on)
{
	if (cue_rc == 0) {
		cue_level = on;
	}
	return cue_rc;
}

static void test_board_cue(void)
{
	printf("  button: a board's own cue output (no led0) shows the cue, and one press confirms\n");
	put_up(SETUP);
	light();
	CHECK(cue_level == 1);
	edge(1);
	CHECK(core_pressed && core_real && counts(SETUP));
	edge(0);
	take_down(SETUP);

	sample(1); /* held before the prompt: its press doesn't count */
	put_up(SETUP);
	light();
	deliver();
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	edge(1);
	CHECK(counts(SETUP));
	edge(0);
	take_down(SETUP);

	cue_rc = -EIO; /* its writes fail: no frame shown, no prompt */
	put_up(SETUP);
	light();
	edge(1);
	CHECK(!counts(SETUP));
	edge(0);
	cue_rc = 0;
	take_down(SETUP);

	/* The mic's light shows there, so a capture starts. */
	mg_led_set(MG_LED_STREAMING, true);
	host_advance(0);
	CHECK(cue_level == 1 && mg_led_capture_wait(0));
	/* A power off while it can't take a frame (not ready, then a write
	 * that fails): its dark frame hasn't gone out until it took it. */
	cue_ready = false;
	mg_led_shutdown();
	host_advance(0);
	CHECK(cue_level == 1 && !mg_led_dark_shown());
	cue_ready = true;
	cue_rc = -EIO;
	host_advance(10);
	CHECK(cue_level == 1 && !mg_led_dark_shown());
	cue_rc = 0;
	host_advance(10);
	CHECK(cue_level == 0 && mg_led_dark_shown());
	mg_led_resume();
	host_advance(0);
	mg_led_set(MG_LED_STREAMING, false);
	host_advance(0);

	put_up(UPDATE);
	light();
	CHECK(cue_level == 1);
	update_sample(1);
	deliver();
	CHECK(update_counted == 1);
	update_sample(0);
	deliver();
	take_down(UPDATE);
}

/* The board's cue output goes by whether it's ready at each frame, not at
 * boot: one that becomes ready later (a driver chip brought up after the
 * app) shows the next frame's cue, and the prompt arms then; one that
 * isn't ready any more takes no frame, even if its set reports one (its
 * driver only buffered it), so no press counts until it shows again. */
static void test_late_cue(void)
{
	printf("  button: a cue output counts at each frame it's ready, not by boot\n");
	/* Ready at boot, then not (its set still reports the frame went out:
	 * its driver only buffered it): its showing ends, no press counts;
	 * ready again, a new showing, and the next press counts. */
	put_up(SETUP);
	light();
	cue_ready = false;
	host_advance(1000);
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	cue_ready = true;
	host_advance(1000);
	edge(1);
	CHECK(counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* Not ready as the app comes up (a driver chip brought up later): no
	 * prompt shows; once it's ready, the cue's next frame shows there and
	 * the next press counts. */
	cue_ready = false;
	mg_led_init();
	host_advance(0);
	put_up(SETUP);
	light();
	edge(1);
	CHECK(!counts(SETUP));
	edge(0);
	cue_ready = true;
	host_advance(1000);
	edge(1);
	CHECK(core_pressed && core_real && counts(SETUP));
	edge(0);
	take_down(SETUP);
}

HOST_MAIN(test_edges_before_init, test_board_cue, test_late_cue)
#elif defined(HOST_NO_LED0) || defined(HOST_LED0_DISABLED)
/* A board without a status LED (no led0, or a disabled one, whose pin is
 * never configured or set) shows no prompt's cue, so no
 * prompt ever shows: no press confirms one, however long it waits (fail
 * closed); an injected press (the bench's) still goes by order. Nor can it
 * show the mic's light, so no capture starts. */
static void test_no_led(void)
{
	printf("  button: with no LED no prompt shows, and no press confirms one\n");
	put_up(SETUP);
	light();
	host_advance(1000);
	edge(1);
	CHECK(core_pressed && core_real && !counts(SETUP));
	edge(0);
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	mg_button_inject(true);
	CHECK(core_pressed && !core_real && counts(SETUP));
	mg_button_inject(false);
	take_down(SETUP);

	put_up(UPDATE);
	light();
	edge(1);
	CHECK(core_pressed && !counts(UPDATE));
	edge(0);
	update_sample(1);
	deliver();
	CHECK(update_presses == 1 && update_counted == 0);
	update_sample(0);
	deliver();
	take_down(UPDATE);

	/* Nothing can show the mic's light, so no capture starts (the audio
	 * thread waits for the light before it starts the mic). */
	mg_led_set(MG_LED_STREAMING, true);
	host_advance(1000);
	CHECK(!mg_led_capture_wait(0));
	mg_led_set(MG_LED_STREAMING, false);
	host_advance(0);
	CHECK(host_led_writes == 0); /* nothing touched a disabled led0's pin */
}

HOST_MAIN(test_edges_before_init, test_no_led)
#elif defined(HOST_SW0_PARENT_DISABLED) || defined(HOST_SW0_DISABLED)
/* sw0's gpio-keys parent disabled, or sw0 itself (gpio-keys takes only
 * enabled keys): the app links and runs, and sw0 is no gpio-keys button;
 * the key the board's own driver reports as ENTER is the talk button, as on
 * a board whose sw0 isn't a gpio-keys key, and so is any other device's
 * ENTER. None of them confirms a prompt: nothing reads such a key's level,
 * and its device may deliver its events late (a driver's FIFO or thread
 * backlog), so a release and a press made before the cue can reach the
 * stream after its marker, and nothing tells them from fresh ones. */
static void test_no_keys(void)
{
	static const struct device keypad = {.name = "keypad"};

	printf("  button: with sw0 or its gpio-keys parent disabled ENTER talks but confirms nothing\n");
	put_up(SETUP);
	light();
	CHECK(cue_lit());
	host_advance(1000); /* the cue's frames: no read of the key gives it anything */
	sample(1);
	deliver();
	CHECK(core_pressed && core_real && !counts(SETUP));
	edge(0);
	edge(1); /* after its release with the cue lit: still a talk press only */
	CHECK(core_pressed && core_real && !counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* A keypad's backlog: its release and press, both made before the cue,
	 * delivered only after the marker (its driver's FIFO): the press
	 * reaches the core as the button's and confirms nothing; nor does any
	 * other device's press, or the board key's. */
	put_up(SETUP);
	light();
	(void)input_report(&keypad, INPUT_EV_KEY, INPUT_KEY_ENTER, 0, true, K_NO_WAIT);
	(void)input_report(&keypad, INPUT_EV_KEY, INPUT_KEY_ENTER, 1, true, K_NO_WAIT);
	deliver();
	CHECK(core_pressed && core_real && !counts(SETUP));
	(void)input_report(&keypad, INPUT_EV_KEY, INPUT_KEY_ENTER, 0, true, K_NO_WAIT);
	(void)input_report(NULL, INPUT_EV_KEY, INPUT_KEY_ENTER, 1, true, K_NO_WAIT);
	deliver();
	CHECK(core_pressed && !counts(SETUP));
	(void)input_report(NULL, INPUT_EV_KEY, INPUT_KEY_ENTER, 0, true, K_NO_WAIT);
	edge(1);
	CHECK(core_pressed && !counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* Nor the update prompt. */
	put_up(UPDATE);
	light();
	edge(1);
	edge(0);
	edge(1);
	CHECK(core_pressed && core_real && !counts(UPDATE));
	edge(0);
	take_down(UPDATE);
}

#if defined(HOST_SW0_DISABLED)
/* A disabled sw0 is no button: the boot's read never configures or reads
 * its pin (it may not even be wired), and nothing holds the boot. */
static void test_sw0_pin_untouched(void)
{
	printf("  button: a disabled sw0's pin is never configured or read\n");
	int configures = host_sw0_configures, reads = host_sw0_reads;

	host_sw0_level = 1;
	CHECK(!mg_button_held_at_boot());
	CHECK(host_sw0_configures == configures && host_sw0_reads == reads);
	host_sw0_level = 0;
}

HOST_MAIN(test_sw0_pin_untouched, test_edges_before_init, test_no_keys, test_one_button)
#else
HOST_MAIN(test_edges_before_init, test_no_keys, test_one_button)
#endif
#elif defined(HOST_SW0_SIBLING)
/* Two keys of sw0's gpio-keys node coded ENTER: gpio-keys reports both with
 * the same device and code, so each key's evidence is its own pin's read:
 * the talk key is seen up once each of them has read up since the cue (each
 * at its own read), and a release of one is no up evidence by itself (the
 * other may be down, its press not reported yet): it has both pins read
 * again, and that read's marker goes in after it. */
static void test_siblings(void)
{
	printf("  button: each ENTER key of sw0's node is judged by its own pin\n");
	/* Both up as the cue lights: the first press of either counts. */
	put_up(SETUP);
	light();
	sib_edge(1);
	CHECK(core_pressed && core_real && counts(SETUP));
	sib_edge(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* The other key in gpio-keys' debounce as the cue lights (its pin
	 * down, not reported yet), sw0 up: its press confirms nothing; once
	 * it's let go the next press of either counts. */
	host_sib_level = 1;
	put_up(SETUP);
	light();
	host_advance(1000); /* the cue's frames: the other key still reads down */
	sib_edge(1);
	CHECK(core_pressed && !counts(SETUP));
	sib_edge(0);
	sib_edge(1);
	CHECK(core_pressed && counts(SETUP));
	sib_edge(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* sw0 held across the cue, the other key pressed just before it (in
	 * debounce), sw0 let go after the cue: that release is not the other
	 * key's, so its press, reported only now, confirms nothing; its own
	 * release gives the evidence, and the next press counts. */
	sample(1);
	deliver();
	host_sib_level = 1;
	put_up(SETUP);
	light();
	edge(0);
	sib_edge(1);
	CHECK(core_pressed && !counts(SETUP));
	sib_edge(0);
	edge(1);
	CHECK(core_pressed && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* Each key's own read is its own evidence: sw0 up as the cue lights,
	 * the other key down (pressed just before it, reported now: it
	 * confirms nothing). sw0 pressed after the cue, still in debounce when
	 * the other key is let go: the other key's pin reads up then, so each
	 * key has been seen up since the cue, and sw0's press, reported now,
	 * confirms (sw0 being down at that later read takes nothing away). */
	host_sib_level = 1;
	put_up(SETUP);
	light();
	sib_edge(1);
	CHECK(core_pressed && !counts(SETUP));
	pin(1);
	sib_edge(0);
	sample(1);
	deliver();
	CHECK(core_pressed && core_real && counts(SETUP));
	edge(0);
	take_down(SETUP);

	/* One key held never masks the other's reads: the other key down at
	 * its pin as the cue lights (a pulse gpio-keys debounces away), sw0
	 * pressed after the cue (its press confirms nothing: the other key
	 * hadn't read up yet, and the press could be its), then the other
	 * key's pin goes up: each key has now read up since the cue. The other
	 * key's press, sw0 still held, is no new press (sw0's holds the
	 * button); once both are let go, the next press of either confirms. */
	host_sib_level = 1;
	put_up(SETUP);
	light();
	sample(1);
	deliver();
	CHECK(core_pressed && !counts(SETUP));
	sib_pin(0);
	int events = core_events;

	sib_edge(1);
	CHECK(core_pressed && core_events == events);
	sib_edge(0);
	edge(0);
	CHECK(!core_pressed && core_events == events + 1);
	sib_edge(1);
	CHECK(core_pressed && core_real && counts(SETUP));
	sib_edge(0);
	take_down(SETUP);

	/* Both keys report as one device, so the button is one key: sw0 held
	 * (a talk turn), the other key pressed too: no new press there, so the
	 * turn neither ends nor starts again; sw0 let go: the other key still
	 * holds the turn; its own release ends it. One turn. A release the
	 * input queue never delivered (the other key's) never keeps the
	 * button down: once every key's pin reads up, the last release ends
	 * it. */
	int dups = core_dups;

	edge(1);
	events = core_events;
	sib_edge(1);
	CHECK(core_pressed && core_dups == dups && core_events == events);
	edge(0);
	CHECK(core_pressed && core_dups == dups);
	sib_edge(0);
	CHECK(!core_pressed && core_dups == dups);
	sib_edge(1);
	sib_pin(0); /* its release lost */
	edge(1);
	edge(0);
	CHECK(!core_pressed && core_dups == dups);
}

/* A key of sw0's node held from before the core came up (the boot's
 * hold: gpio-keys reports no press for a key down at its own start, and a
 * press it reported before the core was up was dropped there): its press
 * never reached the core, so it holds no turn. The other key's turn ends at
 * that key's own release, and the boot-held key's release, when it comes,
 * ends nothing. */
static void test_boot_held_sibling(void)
{
	printf("  button: a key held from boot holds no turn of the other's\n");
	mg_led_init();
	host_advance(0);
	sib_edge(1); /* reported before the core is up: dropped */
	CHECK(core_events == 0);
	mg_button_init(); /* still held */
	edge(1);         /* sw0: a turn */
	CHECK(core_events == 1 && core_pressed && core_real);
	edge(0);         /* sw0 let go: its turn ends */
	CHECK(core_events == 2 && !core_pressed);
	edge(1);         /* sw0 again: a turn */
	CHECK(core_events == 3 && core_pressed);
	sib_edge(0);     /* the boot-held key let go: sw0's turn goes on */
	CHECK(core_events == 3 && core_pressed);
	edge(0);
	CHECK(core_events == 4 && !core_pressed);
	sib_edge(1);     /* from here it's a key like the other */
	CHECK(core_events == 5 && core_pressed);
	sib_edge(0);
	CHECK(core_events == 6 && !core_pressed);
}

/* A key of sw0's node pressed just before the core came up, still in
 * gpio-keys' debounce then: its pin reads down at mg_button_init(), but its
 * press is reported after it, so that press is the core's, and the key's
 * release ends the turn. */
static void test_sibling_pressed_at_init(void)
{
	printf("  button: a key pressed as the core comes up keeps its release\n");
	CHECK(!core_pressed);
	host_sib_level = 1; /* pressed, in gpio-keys' debounce */
	mg_button_init();
	int events = core_events;

	sib_edge(1); /* its debounced press: a turn */
	CHECK(core_events == events + 1 && core_pressed && core_real);
	sib_edge(0); /* let go: the turn ends */
	CHECK(core_events == events + 2 && !core_pressed);
}

/* A key of sw0's node pressed just before the core came up (still in
 * gpio-keys' debounce at mg_button_init(), so marked held from boot), then
 * released before its debounced press arrives (threaded input or bounce): the
 * press arrives with the pin already up and opens the turn, and its release
 * ends the turn (never swallowed as a boot-held key's release). */
static void test_sibling_released_before_press(void)
{
	printf("  button: a boot-marked key released before its press arrives still ends its turn\n");
	CHECK(!core_pressed);
	host_sib_level = 1; /* pressed, in gpio-keys' debounce */
	mg_button_init();
	int events = core_events;

	sib_pin(0); /* pin goes up before the debounced press arrives */
	(void)input_report(&talk_dev, INPUT_EV_KEY, INPUT_KEY_ENTER, 1, true, K_FOREVER);
	deliver();
	CHECK(core_events == events + 1 && core_pressed && core_real);
	(void)input_report(&talk_dev, INPUT_EV_KEY, INPUT_KEY_ENTER, 0, true, K_FOREVER);
	deliver();
	CHECK(core_events == events + 2 && !core_pressed);
}

/* A boot-marked key whose debounced press was forwarded, then released while
 * sw0's pin reads down briefly (a bounce gpio-keys debounces away with no
 * event): the release can't zero talk_held while sw0 reads down, and once sw0
 * goes back up edge_fn() forwards the owed release so the turn ends. */
static void test_sibling_boot_release_during_bounce(void)
{
	printf("  button: a boot-marked key's release during a sibling pin bounce still ends its turn\n");
	CHECK(!core_pressed);
	host_sib_level = 1; /* pressed, in gpio-keys' debounce */
	mg_button_init();
	int events = core_events;

	sib_edge(1); /* its debounced press: a turn */
	CHECK(core_events == events + 1 && core_pressed && core_real);
	pin(1);      /* sw0 bounces down (no gpio-keys event) */
	sib_edge(0); /* sibling let go while sw0 reads down */
	pin(0);      /* sw0 bounce ends (no gpio-keys event) */
	CHECK(core_events == events + 2 && !core_pressed);
}

/* A sibling held from power-on while sw0 was pressed in debounce before init:
 * both pins read down at mg_button_init(), so both are boot-marked. sw0's
 * debounced press opens a turn, and sw0's release must end the turn right away
 * even while the boot-held sibling stays down. */
static void test_sibling_boot_held_sw0_in_debounce(void)
{
	printf("  button: a boot-held sibling never keeps sw0's turn open when sw0 was in debounce at init\n");
	CHECK(!core_pressed);
	host_sib_level = 1; /* held from power-on */
	host_sw0_level = 1; /* pressed in debounce before init */
	mg_button_init();
	int events = core_events;

	edge(1); /* sw0's debounced press: a turn */
	CHECK(core_events == events + 1 && core_pressed && core_real);
	edge(0); /* sw0 let go while the boot-held sibling stays down */
	CHECK(core_events == events + 2 && !core_pressed);
	sib_edge(0); /* the boot-held sibling finally lifts: ends nothing */
	CHECK(core_events == events + 2 && !core_pressed);
}

/* Polled gpio-keys (no GPIO edge interrupt callback): a boot-marked forwarded
 * press released while sw0 reads down (a bounce with no event), then sw0 goes
 * back up with no event or edge callback: the delayable retry forwards the owed
 * release within its retry period, then stops polling; power-off cancels it. */
static void test_sibling_polled_owed_release(void)
{
	printf("  button: polled keys retry an owed release and stop once forwarded or at power off\n");
	CHECK(!core_pressed);
	host_sib_level = 1; /* pressed, in gpio-keys' debounce */
	mg_button_init();
	host_sw0_callback = NULL; /* polled gpio-keys: no pin edge interrupts */
	host_sib_callback = NULL;
	int events = core_events;

	sib_edge(1); /* its debounced press: a turn */
	CHECK(core_events == events + 1 && core_pressed && core_real);
	pin(1);      /* sw0 reads down briefly (no edge callback, no event) */
	sib_edge(0); /* sibling let go while sw0 reads down: release owed */
	CHECK(core_events == events + 1 && core_pressed);
	pin(0); /* sw0 back up (no edge callback, no event) */
	CHECK(core_events == events + 1 && core_pressed);
	host_advance(20); /* within the retry period */
	CHECK(core_events == events + 2 && !core_pressed);
	int reads = host_sw0_reads;

	host_advance(100); /* no further polling once forwarded */
	CHECK(host_sw0_reads == reads && core_events == events + 2);

	/* A new press cancels the pending retry so it cannot end the new turn. */
	host_sib_level = 1;
	mg_button_init();
	host_sw0_callback = NULL;
	host_sib_callback = NULL;
	sib_edge(1);
	pin(1);
	sib_edge(0);
	pin(0);
	sib_edge(1); /* new press before retry fires */
	events = core_events;
	reads = host_sw0_reads;
	host_advance(100);
	CHECK(core_pressed && core_events == events && host_sw0_reads == reads);
	sib_edge(0);
	CHECK(!core_pressed);

	/* Power off cancels a pending retry so it never runs after shutdown,
	 * while keeping talk_release_owed so an aborted power off (resume)
	 * still ends the turn once sw0 reads up (at resume or via retry). */
	host_sib_level = 1;
	mg_button_init();
	host_sw0_callback = NULL;
	host_sib_callback = NULL;
	sib_edge(1);
	pin(1);
	sib_edge(0);
	mg_led_shutdown();
	pin(0);
	reads = host_sw0_reads;
	events = core_events;
	host_advance(100);
	CHECK(host_sw0_reads == reads && core_events == events && core_pressed);
	mg_led_resume();
	host_advance(0);
	CHECK(core_events == events + 1 && !core_pressed);
	reads = host_sw0_reads;
	host_advance(100);
	CHECK(host_sw0_reads == reads && core_events == events + 1);

	/* Aborted power off with sw0 still down at resume: the re-armed retry
	 * forwards the owed release once sw0 goes up, then stops polling. */
	host_sib_level = 1;
	mg_button_init();
	host_sw0_callback = NULL;
	host_sib_callback = NULL;
	sib_edge(1);
	pin(1);
	sib_edge(0);
	mg_led_shutdown();
	reads = host_sw0_reads;
	events = core_events;
	host_advance(100);
	CHECK(host_sw0_reads == reads && core_events == events && core_pressed);
	mg_led_resume();
	host_advance(0);
	CHECK(core_events == events && core_pressed);
	pin(0);
	host_advance(20);
	CHECK(core_events == events + 1 && !core_pressed);
	reads = host_sw0_reads;
	host_advance(100);
	CHECK(host_sw0_reads == reads && core_events == events + 1);
	mg_button_init();
}

HOST_MAIN(test_boot_held_sibling, test_siblings, test_sibling_pressed_at_init,
	  test_sibling_released_before_press, test_sibling_boot_release_during_bounce,
	  test_sibling_boot_held_sw0_in_debounce, test_sibling_polled_owed_release)
#elif defined(HOST_UPDATE_UNNAMED)
HOST_MAIN(test_edges_before_init, test_update_key_unnamed)
#else
HOST_MAIN(test_edges_before_init, test_press_after_prompt, test_debounced_state,
	  test_queue_full, test_prompts_apart, test_cue_covered, test_cue_lead_in,
	  test_foreign_marker, test_foreign_enter, test_update_prompt_shown, test_update_key,
	  test_one_button, test_power_off_dark)
#endif
