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
 * the time it happened, where it came from (mg_input_policy.h), a sequence
 * number taken when it was queued and, for the button's own events, the
 * showing of its key's last up evidence: a confirm prompt drops injected
 * presses queued before it (never a release: it must follow its press) and
 * tells a real press from before it from one after, filtered as they come
 * out, in order (never drained and queued again, which could reorder
 * them). */
struct button_evt {
	int64_t at;
	uint32_t seq;
	uint32_t up_show; /* the showing the key was last seen up in */
	uint8_t pressed;
	uint8_t real;     /* from the button's GPIO, not injected */
	uint8_t scripted; /* a Nordic UART "talk down"/"talk up" (mg_core_button_from()) */
};
K_MSGQ_DEFINE(button_q, sizeof(struct button_evt), 8, 8);
static atomic_t seq_next = ATOMIC_INIT(1);
/* The first sequence number queued after the last link ended
 * (mg_button_link_ended()): a scripted press queued before it came from a
 * link that's gone, which can never send its release. */
static atomic_t link_seq;
/* Events count from mg_button_init(), once the core is up: gpio-keys reports
 * edges from boot, before the app's state exists (an edge then is dropped,
 * never queued for a core that can't take it). */
static atomic_t taking;
static atomic_t armed_seq; /* the first sequence number queued after the newest prompt went up */
/* Per prompt, the showing it shows in now (0: not showing). The LED tick
 * sets it once the cue's first lit frame is out; a prompt put up again, or
 * no longer lit, clears it. */
static atomic_t shown[MG_BUTTON_PROMPTS];
static atomic_t again; /* prompts put up again or hidden (bits), for the LED tick */
/* Clearing a prompt's showing (any context) and the LED tick publishing
 * one: each check and store in one step, so a prompt put up again or
 * hidden as the tick publishes never keeps the showing begun before. */
static struct k_spinlock show_lock;
/* The LED tick's (system work queue): showings begun so far, the prompt
 * whose showing is on, and the one whose showing is being begun: its cue's
 * first lit frame goes out now, or went out and its marker waits for room
 * in the input queue (step_lit). */
static uint32_t showings;
static enum mg_button_prompt lit;
static enum mg_button_prompt step;
static bool step_lit;
static uint32_t step_show;
static uint16_t unread; /* keys the reads of the lit showing haven't found up (MARK_*) */

/* A showing's marker in the input stream (mg_input_policy.h): value is the
 * showing. Sent as this private source, so no other device's vendor event
 * (or the input shell's, which reports with no device) is taken for one. */
#define MG_INPUT_EV_SHOWING INPUT_EV_VENDOR_START
/* A marker the input queue had no room for (threaded input mode) is tried
 * again this much later, the cue lit and its showing not begun yet. */
#define SHOWING_RETRY_MS 10
static const struct device marker_src = {.name = "mg_showing"};
/* What the LED tick read of each key's pin right before a marker, in the
 * marker's code (an input event's 16-bit code), a bit per pin: set, that
 * pin read up there (an update key whose board names no pin never reads up:
 * only its release reported later in the stream is its up evidence). Each
 * of the talk key's pins (sw0's gpio-keys node's keys coded ENTER, numbered
 * in node order among those keys only: the node's other keys get none) has
 * its own bit, so one pin's read never stands for another's. */
#define MARK_UPDATE_UP BIT(0)
#define MARK_KEY(i)    ((uint16_t)BIT(1 + (i)))

/* A key's pin, read only, never configured (gpio-keys owns it,
 * check_button_pin): its edges, counted as they happen (edge_isr():
 * gpio-keys arms both edges), and where they stood at a read of the pin:
 * one that found it down and has had an edge since saw it go up after that
 * read, however late the next read runs. The LED tick's context, but for
 * the count. */
struct key_pin {
	struct gpio_callback cb;
	atomic_t edges;
	uint32_t base_edges, read_edges; /* the count at the last read kept, at this read */
	bool base_down, read_down;       /* that read worked and found the pin down */
};

/* The talk key's events come from sw0's gpio-keys device only (the test of
 * MG_SW0_GPIO_KEYS in a form #if takes), and only its keys coded ENTER are
 * the button: another input device's ENTER, or the input shell's (no
 * device), is never the button. A board whose sw0 isn't a gpio-keys key
 * (its parent isn't gpio-keys; or sw0 or that parent is disabled: gpio-keys
 * takes only enabled keys of enabled nodes, so neither that device nor
 * sw0's pin speaks for the key), or whose sw0's node has no enabled key
 * coded ENTER, takes ENTER from any device as the talk button, but such a
 * press never confirms a prompt: nothing reads that key's level, and its
 * device may deliver its events late (a driver's FIFO or thread backlog),
 * so a release and a press both made before the cue can reach the stream
 * after its marker, and nothing in them tells them from fresh ones. */
#if DT_NODE_EXISTS(DT_ALIAS(sw0)) && defined(CONFIG_INPUT_GPIO_KEYS) &&                            \
	DT_NODE_HAS_COMPAT(DT_PARENT(DT_ALIAS(sw0)), gpio_keys) &&                                 \
	DT_NODE_HAS_STATUS(DT_PARENT(DT_ALIAS(sw0)), okay) && DT_NODE_HAS_STATUS(DT_ALIAS(sw0), okay)
#define TALK_NODE        DT_PARENT(DT_ALIAS(sw0))
/* gpio-keys requires each key's zephyr,code (input_gpio_keys.c). */
#define TALK_IS_ENTER(n) +(DT_PROP(n, zephyr_code) == INPUT_KEY_ENTER)
#define TALK_KEYS        (0 DT_FOREACH_CHILD_STATUS_OKAY(TALK_NODE, TALK_IS_ENTER))
#if TALK_KEYS > 0
#define TALK_KEY_DEV DEVICE_DT_GET(TALK_NODE)
/* Each key of sw0's gpio-keys node (only those coded ENTER are the talk
 * key: their events carry the code, never the pin), and its pin's reads. */
static struct talk_key {
	struct gpio_dt_spec pin;
	bool enter;
	bool boot; /* held since before the core took events (talk_lock) */
	struct key_pin k;
} talk_keys[] = {
#define TALK_KEY_INIT(n)                                                                           \
	{.pin = GPIO_DT_SPEC_GET(n, gpios), .enter = DT_PROP(n, zephyr_code) == INPUT_KEY_ENTER},
	DT_FOREACH_CHILD_STATUS_OKAY(TALK_NODE, TALK_KEY_INIT)};
/* Bits 1-15 of a marker's code: one per key coded ENTER (the node's other
 * keys, however many, carry none). */
BUILD_ASSERT(TALK_KEYS <= 15, "a marker's code has a bit for each key coded ENTER");
/* More than one key gives the talk key's events: nothing in them tells
 * which key's they are, so the talk key is seen up only once each key's pin
 * has read up at one of the showing's reads (each its own read, talk_seen),
 * and a release is no up evidence by itself (another of those keys may be
 * down, its press not reported yet); it has every key's pin read again,
 * and the marker that read sends goes in after it (talk_reread). */
#define TALK_SHARED (TALK_KEYS > 1)
static atomic_t talk_reread;
/* Keys of sw0's node reported down (input callbacks only): they all report
 * as one device, so its press is the core's until the last of them is let
 * go (a release while another is still down is no release of the button),
 * and one pressed while another of them is down is no new press
 * (talk_second: the input callbacks set it for the press they hand on). */
static uint8_t talk_held;
static bool talk_second;
/* A reported release couldn't bring talk_held to 0 (a boot-marked key whose
 * press was forwarded, or a lost release, while another ENTER pin read down):
 * talk_release_check() (from edge_fn() and talk_release_work, every
 * TALK_RELEASE_RETRY_MS while owed) clears it and forwards the release once
 * every non-boot ENTER pin reads up (talk_lock). */
#define TALK_RELEASE_RETRY_MS 20
static bool talk_release_owed;
/* Keys of sw0's node coded ENTER held since before the core took events
 * (talk_key.boot, mg_button_init()): their press never reached it (gpio-keys
 * reports no press for a key down at its own start, and one reported before
 * the core is up is dropped), so none holds a turn, and the release that
 * comes when such a key's pin goes up is that key's, never the button's
 * (unless a press reported since opened a turn: talk_held > 0).
 * talk_held counts only presses reported since. talk_lock keeps those and
 * the input callbacks' steps whole (mg_button_init() runs on main's
 * thread). */
static struct k_spinlock talk_lock;
#if TALK_SHARED
/* mg_button_prompts_hidden() paused talk_release_work for power off; kept
 * separate from talk_release_owed so an aborted power off resumes it
 * (talk_lock). */
static bool talk_release_paused;
static void talk_release_fn(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(talk_release_work, talk_release_fn);
#endif
static inline void talk_release_cancel(void)
{
#if TALK_SHARED
	(void)k_work_cancel_delayable(&talk_release_work);
#endif
}
#endif
#endif
/* The talk key's pins' bits (MARK_KEY()): none for a talk key that isn't
 * sw0's gpio-keys key (it has no pin to read). */
static uint16_t talk_bits(void)
{
	uint16_t bits = 0;

#if defined(TALK_KEY_DEV)
	for (size_t i = 0, b = 0; i < ARRAY_SIZE(talk_keys); i++) {
		if (talk_keys[i].enter) {
			bits |= MARK_KEY(b++);
		}
	}
#endif
	return bits;
}

static uint16_t update_bits(void);

/* The pins a showing reads (MARK_*). */
static uint16_t read_bits(void)
{
	return talk_bits() | update_bits();
}

/* Up evidence in input stream order: touched only by the input callbacks. */
#if defined(TALK_KEY_DEV)
static struct mg_input_order talk_order;
/* The talk key's pins read up in the showing talk_seen_show (MARK_KEY()
 * bits), each by its own read, from the markers of that showing so far:
 * once each pin has been, the talk key has been seen up while the cue
 * showed (mg_input_on_marker() still wants it debounced up there; with
 * several keys (TALK_SHARED) a reported press tells no key's state, so
 * none is kept: one key held never masks the other's reads). */
static uint16_t talk_seen;
static uint32_t talk_seen_show;
#endif
#if defined(CONFIG_MG_UPDATE_KEY)
static struct mg_input_order update_order;
#endif

static void release_owed_now(void);

static void button_fn(struct k_work *w)
{
	struct button_evt e;

	ARG_UNUSED(w);
	while (k_msgq_get(&button_q, &e, K_NO_WAIT) == 0) {
		bool after_arm = (int32_t)(e.seq - (uint32_t)atomic_get(&armed_seq)) >= 0;

		if (!mg_input_keep_at_prompt(e.pressed, e.real, after_arm)) {
			LOG_INF("button: an injected press queued before a confirm prompt dropped");
			continue;
		}
		if (e.scripted && e.pressed &&
		    (int32_t)(e.seq - (uint32_t)atomic_get(&link_seq)) < 0) {
			LOG_INF("button: a scripted press from a link that ended dropped");
			continue;
		}
		LOG_INF("button %s%s", e.pressed ? "down" : "up", e.real ? "" : " (injected)");
		/* Which prompt the press answers is the core's to say: it checks
		 * the press's showing there (mg_button_press_counts()). */
		mg_core_button_ev(e.pressed, e.at, e.real, after_arm, e.up_show);
	}
	release_owed_now(); /* the queue has room again */
}

/* Defined, not initialized at run time: an edge can come before any init. */
static K_WORK_DEFINE(button_work, button_fn);

/* Whether the event went into the queue: 0, or -EAGAIN before the core is
 * up, -ENOMSG with the queue full. Logs nothing (callers hold merge_lock). */
static int put(bool pressed, bool real, uint32_t up_show, bool scripted)
{
	if (!atomic_get(&taking)) {
		return -EAGAIN;
	}
	struct button_evt v = {.at = k_uptime_get(),
			       .seq = (uint32_t)atomic_inc(&seq_next),
			       .up_show = up_show,
			       .pressed = pressed,
			       .real = real,
			       .scripted = scripted};

	if (k_msgq_put(&button_q, &v, K_NO_WAIT) != 0) {
		return -ENOMSG;
	}
	k_work_submit_to_queue(mg_app_wq(), &button_work);
	return 0;
}

static void put_failed(int rc, bool pressed, bool real)
{
	if (rc == -EAGAIN) {
		LOG_INF("button: %s%s before the core is up: dropped", pressed ? "press" : "release",
			real ? "" : " (injected)");
	} else if (rc) {
		LOG_WRN("button: queue full: a %s dropped", pressed ? "press" : "release");
	}
}

/* The core keeps one button: a press while it holds one down is no change
 * there and is dropped (mg_core.c). So every source of the button's events
 * (each input device's ENTER that is the button, and the bench console's
 * injected presses, mg_button_inject()) reaches it as one key's: a press
 * while the core holds one down (another device's ENTER still held, the
 * bench's injected press, or a release the full queue or input queue
 * dropped) first lets that one go, so a fresh press is never dropped there
 * for another's (a repeat from the same app source, a second d while one is
 * held, or a second key of sw0's node pressed while another of them is
 * down, is no change: repeats()); a release counts only from the source whose
 * press the core holds (the keys of sw0's node are one device: its release
 * comes once the last of them is let go, talk_held). What went into the
 * queue decides (core_down): a
 * release the full queue refused is still owed (release_owed), and goes
 * as soon as the queue has room again (button_fn() drained it), so a talk
 * turn never stays open until the next press. The input callbacks, the
 * bench console and the app work queue call it from their own threads:
 * merge_lock keeps each step whole. */
static struct k_spinlock merge_lock;
static bool core_down;
static bool release_owed;
static const struct device *core_dev;
/* The bench console's injected presses (mg_button_inject()), a board's or
 * a test's feed of the button (mg_core_button(), mg_core_button_from() with
 * real set) and scripted presses through mg_core_button_from() (a bench
 * image's Nordic UART "talk down"/"talk up"): each one source. */
static const struct device inject_src = {.name = "mg_inject"};
static const struct device feed_src = {.name = "mg_feed"};
static const struct device scripted_src = {.name = "mg_scripted"};

/* The app's own sources (the bench console, a feed, a scripted word) hand
 * every event straight to the merge, so a press while the core holds that
 * same source's press is a repeat (a second d while one is held), never a
 * release lost on the way: no change, as at the core, so it neither ends
 * the turn and starts another nor, queued after a prompt went up, answers
 * it. An input device's press while its own is held means the input queue
 * dropped its release (threaded input mode): that one is let go first. */
static bool repeats(const struct device *dev)
{
#if defined(TALK_KEY_DEV) && TALK_SHARED
	if (dev == TALK_KEY_DEV && talk_second) {
		return true; /* a second key of sw0's node, another still down */
	}
#endif
	return dev == &inject_src || dev == &feed_src || dev == &scripted_src;
}

/* Each step's state is set before its put() and put back if the queue
 * refused it, so a run of button_fn() the put starts sees it whole. */
static void one_button(const struct device *dev, bool pressed, bool real, uint32_t up_show)
{
	int rc = 0;
	bool rc_pressed = pressed;
	bool repeat = false;
	k_spinlock_key_t key = k_spin_lock(&merge_lock);

	if (pressed && core_down && dev == core_dev && !release_owed && repeats(dev)) {
		repeat = true;
	} else if (pressed) {
		if (core_down) {
			bool owed = release_owed;

			/* Kept at a prompt whoever it releases: a release must
			 * follow its press (mg_input_keep_at_prompt()). */
			core_down = false;
			release_owed = false;
			rc = put(false, true, 0, false);
			if (rc) {
				core_down = true;
				release_owed = owed;
				rc_pressed = false;
				goto out; /* the queue is full: the press can't go either */
			}
		}
		const struct device *was = core_dev;

		core_down = true;
		core_dev = dev;
		rc = put(true, real, up_show, dev == &scripted_src);
		if (rc) {
			core_down = false;
			core_dev = was;
		}
	} else if (core_down && dev == core_dev) {
		core_down = false;
		release_owed = false;
		rc = put(false, real, up_show, dev == &scripted_src);
		if (rc) {
			core_down = true;
			release_owed = true; /* button_fn() sends it once the queue drains */
		}
	}
out:
	k_spin_unlock(&merge_lock, key);
	if (repeat) {
		LOG_INF("button: a press while the same source's press is held: no change");
	}
	put_failed(rc, rc_pressed, real);
}

/* A release the full queue refused goes now (the app work queue, after
 * button_fn() drained the queue): kept at a prompt (a release must follow
 * its press). Still full (another source filled it meanwhile): those
 * events' run of button_fn() tries again. */
static void release_owed_now(void)
{
	bool sent = false;
	k_spinlock_key_t key = k_spin_lock(&merge_lock);

	if (release_owed && core_down) {
		core_down = false;
		release_owed = false;
		sent = put(false, true, 0, false) == 0;
		if (!sent) {
			core_down = true;
			release_owed = true;
		}
	}
	k_spin_unlock(&merge_lock, key);
	if (sent) {
		LOG_INF("button: the release the full queue refused goes now");
	}
}

#if defined(CONFIG_MG_UPDATE_KEY)
/* The board's update key's pin (mg_board_update_key_pin(), a hook every
 * board with the key defines, taken at mg_button_init(); NULL: none named,
 * so no read finds it up) and its reads, as a talk key's. */
static const struct gpio_dt_spec *update_pin;
static struct key_pin update_key;
#endif

/* The update key's bit (MARK_UPDATE_UP) when it has a pin to read. */
static uint16_t update_bits(void)
{
#if defined(CONFIG_MG_UPDATE_KEY)
	return update_pin != NULL ? MARK_UPDATE_UP : 0;
#else
	return 0;
#endif
}

#if defined(TALK_KEY_DEV) || defined(CONFIG_MG_UPDATE_KEY)
/* A key's pin read for a showing: up if the read worked and found it up,
 * or, not the first read of the showing (fresh), if the last read kept
 * (reads_keep()) found it down and it has had an edge since: it went up
 * after that read. */
static bool pin_read_up(const struct gpio_dt_spec *pin, struct key_pin *k, bool fresh)
{
	k->read_edges = (uint32_t)atomic_get(&k->edges);
	int level = gpio_is_ready_dt(pin) ? gpio_pin_get_dt(pin) : -ENODEV;
	bool went_up = !fresh && k->base_down && k->read_edges != k->base_edges;

	k->read_down = level > 0;
	return level == 0 || went_up;
}

static void pin_keep(struct key_pin *k)
{
	k->base_edges = k->read_edges;
	k->base_down = k->read_down;
}
#endif

/* Each key's pin now (MARK_*, pin_read_up()). Each of the talk key's pins
 * (sw0's node's keys coded ENTER) gets its own bit. A talk key that isn't
 * sw0's gpio-keys key (ENTER from any device) has no pin to read and no
 * bit: its presses never confirm a prompt. The update key's pin is read the
 * same way; one whose board names none never reads up here (its debounced
 * state alone is no up evidence: a press begun before the cue may still be
 * in gpio-keys' debounce, unreported, when it lights). */
static uint16_t keys_read_up(bool fresh)
{
	uint16_t up = 0;

	ARG_UNUSED(fresh); /* with neither pin */
#if defined(TALK_KEY_DEV)
	for (size_t i = 0, b = 0; i < ARRAY_SIZE(talk_keys); i++) {
		struct talk_key *t = &talk_keys[i];

		if (!t->enter) {
			continue;
		}
		if (pin_read_up(&t->pin, &t->k, fresh)) {
			up |= MARK_KEY(b);
		}
		b++;
	}
#endif
#if defined(CONFIG_MG_UPDATE_KEY)
	if (update_pin != NULL && pin_read_up(update_pin, &update_key, fresh)) {
		up |= MARK_UPDATE_UP;
	}
#endif
	return up;
}

/* The last read stands for the pin from here: its edges count from it. Not
 * kept while a marker with what it read up waits for room, so that read
 * still gives the key up evidence once the marker is in. */
static void reads_keep(void)
{
#if defined(TALK_KEY_DEV)
	for (size_t i = 0; i < ARRAY_SIZE(talk_keys); i++) {
		pin_keep(&talk_keys[i].k);
	}
#endif
#if defined(CONFIG_MG_UPDATE_KEY)
	pin_keep(&update_key);
#endif
}

/* On the system work queue, where gpio-keys samples its keys and reports
 * every change in the same work item: each key's pin is read here, and the
 * marker's place in the input stream follows every change reported before
 * it, so each key's state there is its debounced state now
 * (mg_input_policy.h). In the app's synchronous input mode the callbacks
 * take it right here and it never fails; in the threaded mode a full queue
 * refuses it. */
static bool mark(uint32_t show, uint16_t up)
{
	static bool full; /* logged once until a marker goes in */

	if (input_report(&marker_src, MG_INPUT_EV_SHOWING, up, (int32_t)show, true, K_NO_WAIT) < 0) {
		if (!full) {
			LOG_WRN("button: input queue full; the prompt's marker waits for room");
		}
		full = true;
		return false;
	}
	full = false;
	return true;
}

/* A showing's reads go on: each key they haven't found up yet is read
 * again, and once one reads up the showing's marker goes in again with it
 * (a full queue: the next read tries again). The LED tick's context, the
 * system work queue. */
static void reread(void)
{
	if (unread) {
		uint16_t up = keys_read_up(false);

		if (!(up & unread)) {
			reads_keep();
		} else if (mark(step_show, up)) {
			unread &= ~up;
			reads_keep();
		}
	}
}

/* The next showing: the counter skips 0 (no evidence); it would wrap only
 * after 2^32 showings (mg_input_up_in()). */
static uint32_t next_showing(void)
{
	if (++showings == 0) {
		showings = 1;
	}
	return showings;
}

/* No prompt shows, and none is being begun. */
static void hide_all(void)
{
	k_spinlock_key_t key = k_spin_lock(&show_lock);

	for (int i = 0; i < MG_BUTTON_PROMPTS; i++) {
		atomic_set(&shown[i], 0);
	}
	k_spin_unlock(&show_lock, key);
	lit = MG_BUTTON_PROMPT_NONE;
	step = MG_BUTTON_PROMPT_NONE;
	step_lit = false;
}

void mg_button_flush_injected(enum mg_button_prompt p)
{
	atomic_set(&armed_seq, atomic_get(&seq_next));
	if (p > MG_BUTTON_PROMPT_NONE && p < MG_BUTTON_PROMPTS) {
		/* Nothing from an earlier showing counts for it: the LED tick
		 * begins its showing again. */
		k_spinlock_key_t key = k_spin_lock(&show_lock);

		atomic_or(&again, BIT(p));
		atomic_set(&shown[p], 0);
		k_spin_unlock(&show_lock, key);
	}
}

void mg_button_prompts_hidden(void)
{
	k_spinlock_key_t key = k_spin_lock(&show_lock);

	atomic_or(&again, BIT(MG_BUTTON_PROMPT_SETUP) | BIT(MG_BUTTON_PROMPT_UPDATE));
	for (int i = 0; i < MG_BUTTON_PROMPTS; i++) {
		atomic_set(&shown[i], 0);
	}
	k_spin_unlock(&show_lock, key);
#if defined(TALK_KEY_DEV) && TALK_SHARED
	key = k_spin_lock(&talk_lock);
	talk_release_paused = true;
	k_spin_unlock(&talk_lock, key);
	talk_release_cancel();
#endif
}

void mg_button_prompts_resumed(void)
{
#if defined(TALK_KEY_DEV) && TALK_SHARED
	k_spinlock_key_t key = k_spin_lock(&talk_lock);
	bool owed = talk_release_paused && talk_release_owed && atomic_get(&taking);

	talk_release_paused = false;
	k_spin_unlock(&talk_lock, key);
	if (owed) {
		k_work_reschedule(&talk_release_work, K_NO_WAIT);
		key = k_spin_lock(&talk_lock);
		bool keep = talk_release_owed && !talk_release_paused && atomic_get(&taking);

		k_spin_unlock(&talk_lock, key);
		if (!keep) {
			talk_release_cancel();
		}
	}
#endif
}

int mg_button_prompt_ready(enum mg_button_prompt p)
{
	if (p <= MG_BUTTON_PROMPT_NONE || p >= MG_BUTTON_PROMPTS) {
		/* Covered, ended or dark: no press counts for what isn't lit. */
		if (lit != MG_BUTTON_PROMPT_NONE || step != MG_BUTTON_PROMPT_NONE) {
			hide_all();
		}
		return 0;
	}
	bool put_again = (atomic_and(&again, ~BIT(p)) & BIT(p)) != 0;

	if (!put_again && p == lit) {
		/* Its showing goes on: a key its reads haven't found up yet is
		 * read again at each frame (and at each edge of the talk key's
		 * pin, edge_fn()). */
		reread();
		return 0;
	}
	if (!put_again && p == step && step_lit) {
		return 0; /* lit, its marker waiting for room: tried again after this frame */
	}
	/* A new showing: its cue's first lit frame goes out in this work item,
	 * then each key's pin is read and the marker goes in
	 * (mg_button_prompt_shown()). */
	hide_all();
	step_show = next_showing();
	step = p;
	return MG_BUTTON_PROMPT_BEGINS;
}

int mg_button_prompt_shown(enum mg_button_prompt p, bool ok)
{
	if (p <= MG_BUTTON_PROMPT_NONE || p >= MG_BUTTON_PROMPTS) {
		return 0;
	}
	if (p == step) {
		if (!ok) {
			/* Not lit (its cue's dark lead-in, the LED lit before
			 * it), or a write failed before its marker went in: the
			 * next tick begins it again, under the same number (no
			 * marker of it went in). */
			showings = step_show - 1;
			step = MG_BUTTON_PROMPT_NONE;
			step_lit = false;
			return 0;
		}
		/* The cue shows: each key's pin is read now, after it lit, and
		 * the marker goes in with that read, so a key up there was up
		 * while the cue showed. With no room for the marker the showing
		 * isn't begun yet (no press counts for it) and the marker is
		 * tried again, with a new read, until it's in. */
		step_lit = true;
		uint16_t up = keys_read_up(true);

		reads_keep(); /* the first read the showing's reads count from */
		if (!mark(step_show, up)) {
			return SHOWING_RETRY_MS;
		}
		step = MG_BUTTON_PROMPT_NONE;
		step_lit = false;
		unread = read_bits() & ~up;
		/* Put up again or hidden since its marker: the next tick begins
		 * it again. */
		k_spinlock_key_t key = k_spin_lock(&show_lock);

		if ((atomic_get(&again) & BIT(p)) == 0) {
			atomic_set(&shown[p], (atomic_val_t)step_show);
			lit = p;
		}
		k_spin_unlock(&show_lock, key);
		return 0;
	}
	if (p == lit && !ok) {
		/* The cue may not show: its showing ends, and the next tick
		 * begins it again. */
		atomic_set(&shown[p], 0);
		lit = MG_BUTTON_PROMPT_NONE;
	}
	return 0;
}

bool mg_button_press_counts(enum mg_button_prompt p, uint32_t up_show)
{
	if (p <= MG_BUTTON_PROMPT_NONE || p >= MG_BUTTON_PROMPTS) {
		return false;
	}
	return mg_input_up_in(up_show, (uint32_t)atomic_get(&shown[p]));
}

#if defined(TALK_KEY_DEV) && TALK_SHARED
/* Every key of sw0's node coded ENTER reads up at its pin now, but those held
 * from boot (a failed read is not up). */
static bool talk_pins_up(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(talk_keys); i++) {
		if (talk_keys[i].enter && !talk_keys[i].boot &&
		    (!gpio_is_ready_dt(&talk_keys[i].pin) ||
		     gpio_pin_get_dt(&talk_keys[i].pin) != 0)) {
			return false;
		}
	}
	return true;
}

/* Forward an owed release once every non-boot ENTER pin reads up; while one
 * still reads down (e.g. a bounce, or polled gpio-keys with no pin interrupt),
 * retry every TALK_RELEASE_RETRY_MS. Runs only on the system work queue. */
static void talk_release_check(void)
{
	bool release = false, retry = false;
	k_spinlock_key_t key = k_spin_lock(&talk_lock);

	if (talk_release_owed) {
		if (!atomic_get(&taking)) {
			talk_release_owed = false;
		} else if (talk_release_paused) {
			/* Power off in progress: keep talk_release_owed without polling. */
		} else if (talk_pins_up()) {
			talk_held = 0;
			talk_release_owed = false;
			release = true;
		} else {
			retry = true;
		}
	}
	k_spin_unlock(&talk_lock, key);
	if (retry) {
		k_work_reschedule(&talk_release_work, K_MSEC(TALK_RELEASE_RETRY_MS));
		key = k_spin_lock(&talk_lock);
		bool keep = talk_release_owed && !talk_release_paused && atomic_get(&taking);

		k_spin_unlock(&talk_lock, key);
		if (!keep) {
			talk_release_cancel();
		}
	} else {
		talk_release_cancel();
	}
	if (release) {
		one_button(TALK_KEY_DEV, false, true, 0);
	}
}

static void talk_release_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	talk_release_check();
}
#endif

#if defined(TALK_KEY_DEV) || defined(CONFIG_MG_UPDATE_KEY)
/* An edge of a key's pin (the talk key's, the update key's) while a
 * showing's reads haven't found it up: the edge is counted where it
 * happens, and the pin is read on the system work queue, so a pulse
 * gpio-keys debounces away (it reports neither its press nor its release)
 * gives the showing at its own release, not at the cue's next frame, and a
 * press begun right after it counts, even one begun before that read runs
 * (the count says the pin went up). A key gpio-keys polls (no interrupt)
 * gets the frames' reads alone. Also run for a release of a talk key shared
 * by several keys (TALK_SHARED): forwards an owed release once every non-boot
 * ENTER pin reads up (retrying from talk_release_work while owed), and reads
 * every key again so once each reads up the marker goes in, after that
 * release. */
static void edge_fn(struct k_work *w)
{
	ARG_UNUSED(w);
#if defined(TALK_KEY_DEV) && TALK_SHARED
	talk_release_check();
#endif
	if (lit != MG_BUTTON_PROMPT_NONE && (atomic_get(&again) & BIT(lit)) == 0) {
#if defined(TALK_KEY_DEV)
		if (TALK_SHARED && atomic_cas(&talk_reread, 1, 0)) {
			unread |= talk_bits();
		}
#endif
		reread();
	}
}

static K_WORK_DEFINE(edge_work, edge_fn);

static void edge_isr(const struct device *port, struct gpio_callback *cb, gpio_port_pins_t pins)
{
	ARG_UNUSED(port);
	ARG_UNUSED(pins);
	atomic_inc(&CONTAINER_OF(cb, struct key_pin, cb)->edges);
	k_work_submit(&edge_work);
}

/* A second callback on the edges gpio-keys armed on a key's pin: the pin is
 * never configured here (check_button_pin). */
static void pin_watch(const struct gpio_dt_spec *pin, struct key_pin *k)
{
	gpio_init_callback(&k->cb, edge_isr, BIT(pin->pin));
	if (!gpio_is_ready_dt(pin) || gpio_add_callback_dt(pin, &k->cb) < 0) {
		LOG_WRN("button: no edge callback; the cue's frames read the key");
	}
}
#endif

#if defined(TALK_KEY_DEV)
/* A key held from boot (talk_key.boot) reads up now: this release is its
 * own (that key is no longer held from boot), never the button's.
 * talk_lock held. */
static bool talk_boot_up(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(talk_keys); i++) {
		if (talk_keys[i].boot && gpio_is_ready_dt(&talk_keys[i].pin) &&
		    gpio_pin_get_dt(&talk_keys[i].pin) == 0) {
			talk_keys[i].boot = false;
			return true;
		}
	}
	return false;
}

/* How many keys of sw0's node coded ENTER read down at their pins now, but
 * those held from boot (a failed read is not down). */
static size_t talk_pins_down(void)
{
	size_t n = 0;

	for (size_t i = 0; i < ARRAY_SIZE(talk_keys); i++) {
		n += talk_keys[i].enter && !talk_keys[i].boot && gpio_is_ready_dt(&talk_keys[i].pin) &&
		     gpio_pin_get_dt(&talk_keys[i].pin) == 1;
	}
	return n;
}
#endif

void mg_button_inject(bool pressed)
{
	/* The bench console: never the GPIO; goes by order. */
	one_button(&inject_src, pressed, false, 0);
}

/* mg_core.h: no input-stream evidence (up_show 0), so a real press from
 * here never confirms a prompt; through the merge and the queue like the
 * button's own events, so a press held here never makes the core drop
 * another source's fresh press, and an injected one queued before a prompt
 * went up is dropped at the queue's exit as the bench console's is. */
void mg_core_button(bool pressed)
{
	one_button(&feed_src, pressed, true, 0);
}

void mg_core_button_from(bool pressed, int64_t at_ms, bool real)
{
	ARG_UNUSED(at_ms); /* never a time: the queue stamps it (button_evt.at) */
	one_button(real ? &feed_src : &scripted_src, pressed, real, 0);
}

bool mg_button_link_ended(void)
{
	k_spinlock_key_t key = k_spin_lock(&merge_lock);
	bool scripted = core_down && core_dev == &scripted_src;

	atomic_set(&link_seq, atomic_get(&seq_next));
	if (scripted) {
		core_down = false;
		release_owed = false;
	}
	k_spin_unlock(&merge_lock, key);
	return scripted;
}

static void input_cb(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);
	if (evt->type == MG_INPUT_EV_SHOWING) {
		if (evt->dev != &marker_src) {
			return; /* not ours */
		}
		uint32_t show = (uint32_t)evt->value;

		ARG_UNUSED(show); /* with no key to read (ENTER from any device, no update key) */
#if defined(TALK_KEY_DEV)
		if (show != talk_seen_show) {
			talk_seen_show = show;
			talk_seen = 0;
		}
		talk_seen |= (uint16_t)evt->code & talk_bits();
		mg_input_on_marker(&talk_order, show, talk_seen == talk_bits());
#endif
#if defined(CONFIG_MG_UPDATE_KEY)
		mg_input_on_marker(&update_order, show, (evt->code & MARK_UPDATE_UP) != 0);
#endif
		return;
	}
	if (evt->type == INPUT_EV_KEY && evt->code == INPUT_KEY_ENTER) {
		bool pressed = evt->value != 0;

#if defined(TALK_KEY_DEV)
		if (evt->dev != TALK_KEY_DEV) {
			return; /* not the button */
		}
		struct mg_input_order *o = &talk_order;

		if (TALK_SHARED) {
			/* One of several keys: its event says nothing of the
			 * others', so it sets no debounced state for the talk key
			 * (talk_order.down stays up: each pin's own reads are its
			 * evidence, and one key held never voids the other's);
			 * a press carries the evidence so far, and a release is no
			 * up evidence by itself: every key's pin is read again. */
			k_spinlock_key_t key = k_spin_lock(&talk_lock);

			if (!atomic_get(&taking)) {
				/* Before the core is up: dropped (mg_button_init()
				 * takes a key still held then as held from boot). */
				k_spin_unlock(&talk_lock, key);
				return;
			}
			if (pressed) {
				/* Another of them still down (by its pin too: one
				 * whose release the input queue dropped is up there)
				 * holds the turn: this press is no change, so it
				 * neither ends the turn and starts another nor
				 * answers a prompt. */
				talk_second = talk_held > 0 && talk_pins_down() > 1;
				talk_held = MIN(talk_held + 1, TALK_KEYS);
				talk_release_owed = false;
				k_spin_unlock(&talk_lock, key);
				talk_release_cancel();
				one_button(evt->dev, true, true, o->up);
				talk_second = false;
				return;
			}
			uint8_t held_before = talk_held;
			bool boot_key = talk_boot_up();

			if (!boot_key && talk_held > 0) {
				talk_held--;
			}
			bool release = talk_held == 0 && (!boot_key || held_before > 0);

			if (release) {
				talk_release_owed = false;
			} else if (talk_held > 0) {
				talk_release_owed = true;
			}

			k_spin_unlock(&talk_lock, key);
			if (release) {
				talk_release_cancel();
				one_button(evt->dev, false, true, o->up);
			}
			atomic_set(&talk_reread, 1);
			k_work_submit(&edge_work);
			return;
		}
		/* gpio-keys: the real button */
		one_button(evt->dev, pressed, true, mg_input_on_key(o, pressed));
#else
		/* ENTER from any device: the talk button, with no up evidence
		 * (no level to read, events that may come late), so its press
		 * never confirms a prompt. */
		one_button(evt->dev, pressed, true, 0);
#endif
	}
}

INPUT_CALLBACK_DEFINE(NULL, input_cb, NULL);

#if defined(CONFIG_MG_UPDATE_KEY)
/* The update key's presses, each with the showing its key was last seen up
 * in: the input callback only records the key's order and queues the press
 * (it runs on the system work queue and never waits there); the app work
 * queue takes it to the update prompt, under the update lock
 * (mg_core_update_press()). A press the full queue drops answers nothing;
 * its release is still up evidence, so the next press does. */
struct update_evt {
	uint32_t up_show;
	uint8_t real;
};
K_MSGQ_DEFINE(update_q, sizeof(struct update_evt), 4, 4);

static void update_fn(struct k_work *w)
{
	struct update_evt e;

	ARG_UNUSED(w);
	while (k_msgq_get(&update_q, &e, K_NO_WAIT) == 0) {
		mg_core_update_press(e.real, e.up_show);
	}
}

static K_WORK_DEFINE(update_work, update_fn);

void mg_button_update_key(bool pressed, bool real)
{
	uint32_t up_show = real ? mg_input_on_key(&update_order, pressed) : 0;
	struct update_evt v = {.up_show = up_show, .real = real};

	if (!pressed || !atomic_get(&taking)) {
		return; /* a release only orders; before the core is up nothing is taken */
	}
	if (k_msgq_put(&update_q, &v, K_NO_WAIT) == 0) {
		k_work_submit_to_queue(mg_app_wq(), &update_work);
	}
}
#endif

/* A disabled sw0 is no button: its pin is never configured or read. */
bool mg_button_held_at_boot(void)
{
#if DT_NODE_HAS_STATUS(DT_ALIAS(sw0), okay)
	static const struct gpio_dt_spec sw = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);

	if (!gpio_is_ready_dt(&sw)) {
		return false;
	}
	if (!MG_SW0_GPIO_KEYS) {
		(void)gpio_pin_configure_dt(&sw, GPIO_INPUT);
	}
	return gpio_pin_get_dt(&sw) == 1;
#else
	return false;
#endif
}

void mg_button_init(void)
{
#if defined(TALK_KEY_DEV) && TALK_SHARED
	/* Keys held now are held from boot: their press never reaches the core
	 * (talk_key.boot), and the input callbacks count presses from here. */
	k_spinlock_key_t key = k_spin_lock(&talk_lock);

	talk_held = 0;
	talk_release_owed = false;
	talk_release_paused = false;
	for (size_t i = 0; i < ARRAY_SIZE(talk_keys); i++) {
		talk_keys[i].boot = talk_keys[i].enter && gpio_is_ready_dt(&talk_keys[i].pin) &&
				    gpio_pin_get_dt(&talk_keys[i].pin) == 1;
	}
	atomic_set(&taking, 1);
	k_spin_unlock(&talk_lock, key);
	talk_release_cancel();
#else
	atomic_set(&taking, 1);
#endif
#if defined(TALK_KEY_DEV)
	for (size_t i = 0; i < ARRAY_SIZE(talk_keys); i++) {
		if (talk_keys[i].enter) {
			pin_watch(&talk_keys[i].pin, &talk_keys[i].k);
		}
	}
#endif
#if defined(CONFIG_MG_UPDATE_KEY)
	update_pin = mg_board_update_key_pin();
	if (update_pin != NULL) {
		pin_watch(update_pin, &update_key);
	} else {
		LOG_WRN("button: the update key names no pin; only its release while the cue "
			"shows lets its next press answer the update");
	}
#endif
}
