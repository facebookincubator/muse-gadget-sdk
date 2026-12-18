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

/* A planned power off (src/mg_poweroff.c: device_action power_off and the
 * battery's shutdown) against the advertiser as src/mg_ble.c runs it: once
 * the stack frees a dropped link's connection object, recycled() asks
 * mg_ble_start_advertising() for connectable advertising again (fast, in the
 * window the link's loss opened), and only a hold refuses it (the holds of
 * mg_adv_policy.h, which this model and mg_ble.c share). A power off stops
 * advertising before it drops the link, so a central that reconnects when
 * its link drops (an app's retry, Android's autoConnect) finds nothing to
 * connect to between the drop and System OFF, a held key's wait included; a
 * gadget that stays on (its wake couldn't be armed) advertises again, unless
 * an SMP reset (or the bench reach test) holds advertising until its reboot.
 * Each scenario is one boot in a process of its own: System OFF never
 * returns. */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/poweroff.h>

#include "check.h"
#include "host_fakes.h"
#include "mg_adv_policy.h"
#include "mg_app.h"
#include "mg_audio.h"
#include "mg_clock.h"
#include "mg_health.h"
#include "mg_led.h"
#include "mg_power.h"
#include "mg_settings.h"
#include "mg_transport.h"
#include "mg_usb.h"

/* ---- the advertiser, as mg_ble.c runs it ---- */

static bool link_up;         /* a central is connected */
static bool adv_on;          /* connectable advertising is running */
static uint8_t adv_holds;    /* what holds it off (mg_adv_policy.h), as mg_ble.c keeps it */
static int seen_disconnects; /* the host_disconnects the stack has taken */

/* Every start of connectable advertising (mg_ble_start_advertising(), from
 * recycled(), the interval's switch or a refresh): none with a link up, none
 * while any hold is in place. */
static void adv_start(void)
{
	if (!link_up && mg_adv_may_start(adv_holds)) {
		adv_on = true;
	}
}

/* The stack takes a disconnect asked for (mg_transport_disconnect(), counted
 * in host_disconnects): the link goes, and recycled() asks for advertising. */
static void stack_runs(void)
{
	if (host_disconnects != seen_disconnects) {
		seen_disconnects = host_disconnects;
		link_up = false;
		adv_start();
	}
}

/* A central connects: legacy advertising ends with the connection. */
static void central_connects(void)
{
	link_up = true;
	adv_on = false;
}

static void adv_hold(enum mg_adv_hold h)
{
	adv_holds = mg_adv_holds_add(adv_holds, h);
	adv_on = false; /* bt_le_adv_stop() */
	mg_transport_disconnect();
}

void mg_ble_hold_for_reset(void)
{
	adv_hold(MG_ADV_HOLD_RESET);
}

void mg_ble_hold_for_power_off(void)
{
	adv_hold(MG_ADV_HOLD_POWER_OFF);
}

void mg_ble_release_power_off_hold(void)
{
	adv_holds = mg_adv_holds_remove(adv_holds, MG_ADV_HOLD_POWER_OFF);
	adv_start(); /* mg_ble_refresh_advertising() */
}

/* ---- the rest of the gadget ---- */

static int key;         /* the talk key's level: 1 held */
static int wake_err;    /* arming the key's level wake fails with this */
static int offs;        /* sys_poweroff() */
static bool adv_at_off; /* advertising when System OFF came */
static bool led_dark;
static bool reach_exempt;

int gpio_pin_get_dt(const struct gpio_dt_spec *spec)
{
	return key;
}

int gpio_pin_configure_dt(const struct gpio_dt_spec *spec, gpio_flags_t flags)
{
	return 0;
}

int gpio_pin_interrupt_configure_dt(const struct gpio_dt_spec *spec, gpio_flags_t flags)
{
	return flags == GPIO_INT_LEVEL_ACTIVE ? wake_err : 0;
}

void sys_poweroff(void)
{
	offs++;
	adv_at_off = adv_on;
}

int hwinfo_clear_reset_cause(void)
{
	return 0;
}

int mg_usb_present(void)
{
	return 0; /* on the cell */
}

void mg_usb_arm_wake(bool on_plug)
{
}

uint32_t mg_health_reset_cause(void)
{
	return 0;
}

void mg_health_stop_watchdog(void)
{
}

void mg_health_reach_exempt(bool on)
{
	reach_exempt = on;
}

void mg_led_shutdown(void)
{
	led_dark = true;
}

void mg_led_resume(void)
{
	led_dark = false;
}

void mg_audio_stop(void)
{
}

void mg_clock_flush(void)
{
}

void mg_settings_flush(void)
{
}

/* The boot's power gate isn't what runs here. */
enum mg_boot_power mg_power_boot_decision(bool woke_from_off, enum mg_off_kind off, int usb,
					  int mv, int resume_mv)
{
	return MG_BOOT_RUN;
}

/* ---- scenarios ---- */

static void test_connected(void)
{
	printf("  power off: nothing advertises between the link's drop and System OFF\n");
	central_connects();
	mg_app_power_off("the app asked");
	CHECK(host_disconnects == 1);
	stack_runs();
	CHECK(!link_up);
	CHECK(!adv_on);
	host_advance(300);
	CHECK(offs == 1);
	CHECK(!adv_at_off);
}

static void test_no_link(void)
{
	printf("  power off: advertising stops at once with no link up\n");
	adv_start(); /* the battery's shutdown, nobody connected */
	CHECK(adv_on);
	mg_app_power_off("battery empty");
	stack_runs();
	CHECK(!adv_on);
	host_advance(300);
	CHECK(offs == 1);
	CHECK(!adv_at_off);
}

static void test_key_held(void)
{
	printf("  power off: nothing advertises while System OFF waits for the key\n");
	central_connects();
	key = 1;
	mg_app_power_off("battery empty");
	stack_runs();
	host_advance(300);
	for (int i = 0; i < 10; i++) {
		CHECK(offs == 0);
		CHECK(!adv_on);
		host_advance(100);
	}
	key = 0;
	host_advance(100);
	CHECK(offs == 1);
	CHECK(!adv_at_off);
}

static void test_stays_on(void)
{
	printf("  power off: a gadget whose wake can't be armed stays on and advertises\n");
	central_connects();
	wake_err = -EIO;
	mg_app_power_off("the app asked");
	stack_runs();
	host_advance(300);
	CHECK(offs == 0);
	CHECK(adv_on);
	CHECK(!led_dark);
	CHECK(!reach_exempt);
	/* The phone reconnects and asks again; the wake arms this time. */
	wake_err = 0;
	central_connects();
	mg_app_power_off("the app asked");
	stack_runs();
	CHECK(!adv_on);
	host_advance(300);
	CHECK(offs == 1);
	CHECK(!adv_at_off);
}

static void test_stays_on_during_reset(void)
{
	printf("  power off: one that stays on during an SMP reset leaves the reset's hold\n");
	central_connects();
	mg_ble_hold_for_reset(); /* an SMP reset or the bench reach test: dark until its reboot */
	stack_runs();
	CHECK(!adv_on);
	wake_err = -EIO;
	mg_app_power_off("battery empty");
	stack_runs();
	host_advance(300);
	CHECK(offs == 0);
	CHECK(!led_dark);
	CHECK(!adv_on); /* the reset's hold stays: nothing to connect to before its reboot */
}

/* ---- one boot per scenario ---- */

int host_checks, host_failures;
static int *boots; /* the scenarios' checks and failures, shared with their processes */

static void boot(void (*scenario)(void))
{
	int st = 0;
	pid_t pid;

	fflush(NULL);
	pid = fork();
	if (pid == 0) {
		host_checks = 0;
		host_failures = 0;
		scenario();
		boots[0] += host_checks;
		boots[1] += host_failures;
		exit(0);
	}
	CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

int main(void)
{
	static void (*const scenarios[])(void) = {test_connected, test_no_link, test_key_held,
						    test_stays_on, test_stays_on_during_reset};

	boots = mmap(NULL, 2 * sizeof(*boots), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS,
		     -1, 0);
	if (boots == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	for (size_t i = 0; i < ARRAY_SIZE(scenarios); i++) {
		boot(scenarios[i]);
	}
	host_checks += boots[0];
	host_failures += boots[1];
	printf("%d checks, %d failures\n", host_checks, host_failures);
	return host_failures ? 1 : 0;
}
