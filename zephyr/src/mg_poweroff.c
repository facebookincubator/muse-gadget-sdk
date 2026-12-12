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

/* device_action power_off: System OFF, woken by the
 * talk button (GPIO SENSE wake on the nRF54L15; the chip resets on wake),
 * and on boards that can tell USB power (mg_usb.h), by plugging in.
 * Also the boot's power gate: a power off while plugged in stays
 * off until a key press or an unplug and replug, and a low cell charges
 * dark on USB (no radio) or stays off without it. */

#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/sys/poweroff.h>
#if defined(CONFIG_HWINFO)
#include <zephyr/drivers/hwinfo.h>
#endif

#include "mg_app.h"
#include "mg_audio.h"
#include "mg_button.h"
#include "mg_clock.h"
#include "mg_health.h"
#include "mg_led.h"
#include "mg_power.h"
#include "mg_settings.h"
#include "mg_transport.h"
#include "mg_usb.h"
#if defined(CONFIG_MG_BATTERY_ADC)
#include "mg_battery.h"
#include "mg_button.h"
#endif

LOG_MODULE_REGISTER(mg_poweroff, CONFIG_MG_LOG_LEVEL);

/* The talk button wakes System OFF. A disabled sw0 is no button: its pin is
 * never configured or read, nothing holds the boot, and with no key to wake
 * it the gadget stays on (as when the wake can't be armed). */
#if DT_NODE_HAS_STATUS(DT_ALIAS(sw0), okay)
#define HAVE_KEY 1
static const struct gpio_dt_spec sw = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
#else
#define HAVE_KEY 0
#endif
static const char *reason;

/* The key is down now (never, without one). */
static bool key_down(void)
{
#if HAVE_KEY
	return gpio_pin_get_dt(&sw) == 1;
#else
	return false;
#endif
}
static struct k_work_delayable off_work;

#define OFF_KEY "mg/off"

static int off_load(const char *key, size_t len, settings_read_cb read_cb, void *cb_arg,
		    void *param)
{
	uint8_t *v = param;

	if (key == NULL && len == 1 && read_cb(cb_arg, v, 1) == 1) {
		return 0;
	}
	*v = MG_OFF_NONE;
	return 0;
}

static enum mg_off_kind off_kind_load(void)
{
	uint8_t v = MG_OFF_NONE;

	(void)settings_load_subtree_direct(OFF_KEY, off_load, &v);
	return v <= MG_OFF_ON_USB ? (enum mg_off_kind)v : MG_OFF_NONE;
}

static void off_kind_store(enum mg_off_kind k)
{
	uint8_t v = k;

	if (k == MG_OFF_NONE) {
		(void)settings_delete(OFF_KEY);
	} else if (settings_save_one(OFF_KEY, &v, 1)) {
		LOG_WRN("power off: can't store its kind");
	}
}

/* How long System OFF waits for the LED's dark frame to reach every output
 * that may be lit: 30 of the tick's 10 ms rewrites, enough for a write that
 * fails now and then or a cue driver a few frames late, short enough that a
 * power off still feels at once and a dead output never keeps the gadget on. */
#define DARK_WAIT_MS 300
static bool dark_waiting;
static int64_t dark_since;
#define OFF_DARK_RETRY_MS 10 /* the LED tick's own dark retry */
#define OFF_RETRY_MS(err) ((err) == -EAGAIN ? OFF_DARK_RETRY_MS : 100)

/* System OFF now: the key wakes it, and plugging in (unplugging, while
 * plugged in now) where the board can tell. -EBUSY with the key held
 * (asked again 100 ms later), -EAGAIN while the LED's dark frame hasn't
 * reached every output (asked again OFF_DARK_RETRY_MS later), for at most
 * DARK_WAIT_MS from the first try (every caller's System OFF, the boot's
 * power gate included); then off anyway, logging which output didn't go
 * dark. Any other error stays on, the LED back. */
static int off_now(const char *why)
{
	int usb = mg_usb_present();

	/* Held, the level wake would fire at once. */
	if (key_down()) {
		return -EBUSY;
	}
	mg_led_shutdown(); /* the tick writes the dark frame (asked once) */
	if (!mg_led_dark_shown()) {
		int64_t now = k_uptime_get();

		if (!dark_waiting) {
			dark_waiting = true;
			dark_since = now;
		}
		if (now - dark_since < DARK_WAIT_MS) {
			return -EAGAIN;
		}
		unsigned int left = mg_led_dark_left();

		LOG_WRN("power off: %s%s%s didn't go dark within %d ms: off anyway",
			left & MG_LED_OUT_LED0 ? "led0" : "",
			(left & MG_LED_OUT_LED0) && (left & MG_LED_OUT_CUE) ? " and " : "",
			left & MG_LED_OUT_CUE ? "the board's cue output" : "", DARK_WAIT_MS);
	}
	dark_waiting = false;
#if HAVE_KEY
	int err = gpio_pin_configure_dt(&sw, GPIO_INPUT);

	err = err ?: gpio_pin_interrupt_configure_dt(&sw, GPIO_INT_LEVEL_ACTIVE);
#else
	int err = -ENODEV; /* no button to wake it */
#endif
	if (err) {
		LOG_ERR("power off: can't arm the button wake (%d); staying on", err);
		mg_led_resume();
		return err;
	}
	off_kind_store(usb > 0 ? MG_OFF_ON_USB : MG_OFF_PLAIN);
	mg_settings_flush(); /* a planned power off: a waiting change goes now */
	/* An unset gadget's clock offset/flags too (mgcommands.h, Clock: once at
	 * a planned power off); a set-up gadget's unproven change never waits to
	 * be flushed (mg_clock.c). */
	mg_clock_flush();
	if (usb >= 0) {
		/* Plugged in: wake at the unplug, only to arm the plug. */
		mg_usb_arm_wake(usb == 0);
	}
	mg_health_stop_watchdog();
	LOG_INF("power off (%s): %s", why,
		usb > 0 ? "press the button, or unplug and plug in again, to wake"
		: usb == 0 ? "press the button or plug in to wake" : "press the button to wake");
	LOG_PANIC();
#if defined(CONFIG_HWINFO)
	(void)hwinfo_clear_reset_cause();
#endif
	sys_poweroff();
	return 0;
}

static bool off_pending; /* mg_app_power_off() until System OFF, or until it fails */

static void off_fn(struct k_work *w)
{
	ARG_UNUSED(w);
	int err = off_now(reason);

	if (err == -EBUSY || err == -EAGAIN) {
		k_work_reschedule_for_queue(mg_app_wq(), &off_work, K_MSEC(OFF_RETRY_MS(err)));
	} else if (err) {
		/* Staying on: the button's events (gpio-keys interrupts on both
		 * edges) and the LED as before (off_now()), the reach check counts
		 * again, and a later power off can try again. */
#if HAVE_KEY
		(void)gpio_pin_interrupt_configure_dt(&sw, GPIO_INT_EDGE_BOTH);
#endif
		mg_health_reach_exempt(false);
		off_pending = false;
	}
}

#if defined(CONFIG_MG_BATTERY_ADC)
#define BATTERY_MV() mg_battery_read_mv()
#else
#define BATTERY_MV() (-1)
#endif

void mg_power_boot_gate(void)
{
	bool woke = (mg_health_reset_cause() & RESET_LOW_POWER_WAKE) != 0;

#if HAVE_KEY
	if (!MG_SW0_GPIO_KEYS) {
		(void)gpio_pin_configure_dt(&sw, GPIO_INPUT); /* gpio-keys owns its pin */
	}
#endif
	enum mg_off_kind off = off_kind_load();
	int usb = mg_usb_present();
	int mv = BATTERY_MV();
	enum mg_boot_power d =
		mg_power_boot_decision(woke, off, usb, mv, CONFIG_MG_BATTERY_RESUME_MV);

	if (d == MG_BOOT_OFF) {
		/* The unplug after a power off on USB, or a low cell off USB. */
		LOG_INF("power gate: %s; staying off", off == MG_OFF_ON_USB && usb == 0
							       ? "unplugged while off"
							       : "battery too low without USB");
		int err;

		while ((err = off_now(woke ? "unplugged" : "battery low")) == -EBUSY ||
		       err == -EAGAIN) {
			k_sleep(K_MSEC(OFF_RETRY_MS(err)));
		}
		return;
	}
	if (d == MG_BOOT_CHARGE_DARK) {
		LOG_INF("power gate: battery %d mV (< %d mV) on USB: charging dark", mv,
			CONFIG_MG_BATTERY_RESUME_MV);
		for (;;) {
			for (int i = 0; i < 100; i++) {
				k_sleep(K_MSEC(100));
				/* A key press starts it anyway. */
				if (key_down()) {
					LOG_INF("power gate: key pressed: starting");
					goto run;
				}
			}
			usb = mg_usb_present();
			mv = BATTERY_MV();
			d = mg_power_boot_decision(false, MG_OFF_NONE, usb, mv,
						   CONFIG_MG_BATTERY_RESUME_MV);
			if (d == MG_BOOT_OFF) {
				LOG_INF("power gate: unplugged at %d mV: off", mv);
				int err;

				while ((err = off_now("unplugged while charging")) == -EBUSY ||
				       err == -EAGAIN) {
					k_sleep(K_MSEC(OFF_RETRY_MS(err)));
				}
			}
			if (d == MG_BOOT_RUN) {
				LOG_INF("power gate: battery %d mV: starting", mv);
				break;
			}
		}
	}
run:
	if (off != MG_OFF_NONE) {
		off_kind_store(MG_OFF_NONE);
	}
}

void mg_app_power_off(const char *why)
{
	if (off_pending) {
		return;
	}
	off_pending = true;
	reason = why;
	LOG_INF("powering off (%s)", why);
	mg_health_reach_exempt(true); /* on its way to System OFF: not a loss */
	mg_audio_stop();
	mg_led_shutdown();
	mg_transport_disconnect();
	k_work_init_delayable(&off_work, off_fn);
	/* Time for the disconnect to reach the phone. */
	k_work_reschedule_for_queue(mg_app_wq(), &off_work, K_MSEC(300));
}
