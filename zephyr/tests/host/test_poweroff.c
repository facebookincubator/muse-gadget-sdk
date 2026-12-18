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

/* System OFF (src/mg_poweroff.c) with the LED tick (src/mg_led.c): every
 * way into it, the boot's power gate included, waits for the LED's dark
 * frame, so the gadget never sits in System OFF lit. The rest of the app
 * is stand-ins. */

#include <stdio.h>
#include <string.h>

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/poweroff.h>

#include "check.h"
#include "host_fakes.h"
#include "mg_app.h"
#include "mg_audio.h"
#include "mg_button.h"
#include "mg_clock.h"
#include "mg_health.h"
#include "mg_led.h"
#include "mg_power.h"
#include "mg_settings.h"
#include "mg_usb.h"

/* The pins (shim/zephyr/drivers/gpio.h): sw0 up, led0 written. */
int host_sw0_level, host_sw0_rc, host_sib_level, host_update_level;
int host_sw0_configures, host_sw0_reads;
struct gpio_callback *host_sw0_callback, *host_sib_callback, *host_update_callback;
int host_led_level, host_led_rc, host_led_writes;
void (*host_led_writing)(int value);

void k_sleep(k_timeout_t t)
{
	host_advance(t.ms); /* the LED tick and other delayed work run meanwhile */
}

static int poweroffs;
static int led_at_poweroff = -1;
static bool dark_at_poweroff;

int hwinfo_clear_reset_cause(void)
{
	return 0;
}

void sys_poweroff(void)
{
	poweroffs++;
	led_at_poweroff = host_led_level;
	dark_at_poweroff = mg_led_dark_shown();
}

/* Stand-ins. */
static uint32_t reset_cause;
static int usb_present;

uint32_t mg_health_reset_cause(void)
{
	return reset_cause;
}

void mg_health_stop_watchdog(void)
{
}

void mg_health_reach_exempt(bool on)
{
	(void)on;
}

int mg_usb_present(void)
{
	return usb_present;
}

void mg_usb_arm_wake(bool on_plug)
{
	(void)on_plug;
}

void mg_settings_flush(void)
{
}

void mg_clock_flush(void)
{
}

void mg_audio_stop(void)
{
}

/* No prompt here: the LED tick asks the button about none. */
int mg_button_prompt_ready(enum mg_button_prompt p)
{
	(void)p;
	return 0;
}

int mg_button_prompt_shown(enum mg_button_prompt p, bool ok)
{
	(void)p;
	(void)ok;
	return 0;
}

void mg_button_prompts_hidden(void)
{
}

void mg_button_prompts_resumed(void)
{
}

/* A dark write that fails until fail_until (the clock), then takes. */
static int64_t fail_until;

static void writing(int value)
{
	(void)value;
	host_led_rc = host_now_ms < fail_until ? -EIO : 0;
}

/* The boot's power gate after a power off on USB, unplugged since (it stays
 * off), with the LED lit at that moment (a device command's light; a bench
 * board's heartbeat frame, a board's cue output). All dark at once: off at
 * once (the tick's next frame, 10 ms). A dark write that fails for a while: off once it took (within the
 * bound). One that never takes: off anyway at the bound (300 ms from the
 * first try), with a log line naming the output left lit. */
static void test_power_gate_dark(void)
{
	static const int fail_ms[] = {0, 150, 1000000};
	const uint8_t on_usb = MG_OFF_ON_USB;

	printf("  power gate: System OFF once the LED's dark frame went out, at most 300 ms on\n");
	for (size_t i = 0; i < ARRAY_SIZE(fail_ms); i++) {
		host_settings_clear();
		CHECK(settings_save_one("mg/off", &on_usb, 1) == 0);
		reset_cause = RESET_LOW_POWER_WAKE; /* woken from that power off */
		usb_present = 0;                    /* by the unplug */
		poweroffs = 0;
		mg_led_init();
		mg_led_resume();
		mg_led_command(MG_LED_COMMAND_ON, 60000);
		host_advance(0);
		CHECK(host_led_level == 1);
		int64_t t0 = host_now_ms;

		fail_until = t0 + fail_ms[i];
		host_led_writing = writing;
		host_log_clear();
		mg_power_boot_gate();
		host_led_writing = NULL;
		CHECK(poweroffs == 1);
		if (i == 0) {
			CHECK(led_at_poweroff == 0 && dark_at_poweroff && host_now_ms - t0 <= 10);
		} else if (i == 1) {
			CHECK(led_at_poweroff == 0 && dark_at_poweroff);
			CHECK(host_now_ms >= fail_until && host_now_ms - t0 < 300);
		} else {
			CHECK(led_at_poweroff == 1 && !dark_at_poweroff && host_now_ms - t0 == 300);
			CHECK(strstr(host_log_buf, "power off: led0 didn't go dark within 300 ms: "
						   "off anyway") != NULL);
		}
		CHECK(i == 2 || strstr(host_log_buf, "didn't go dark") == NULL);
		host_led_rc = 0;
		mg_led_resume();
		mg_led_command(MG_LED_COMMAND_NONE, 0);
		host_advance(0);
	}
}

HOST_MAIN(test_power_gate_dark)
