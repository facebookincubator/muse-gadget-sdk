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
 * The two status LEDs: P40 -> R63 1K -> LED3 red, P41 -> R64 330R -> LED4 green, both high = on. P40/P41 have
 * no PWM, so on/off:
 *   red    solid while the mic or the camera is live (the privacy light, over everything; only a bench build's
 *          led word forces it); else a low battery's 80 ms flash every 30 s (on battery at 10 % or less)
 *   green  charging (USB, not full): 1.5 s on / 1.5 s off; charged (USB, full): solid; an app connect on
 *          battery: two 150 ms flashes; otherwise dark (idle on battery is dark)
 * The charger pins are the battery code's (5V_DET P51, FULL_DET P26), read here every second so a plug-in
 * shows at once (the battery poll runs every 30 s).
 */
#include <stdio.h>

#include <driver/gpio.h>
#include <os/os.h>
#include "gpio_driver.h"

#include "mg_bk.h"
#include "mg_bk_priv.h"

#include "aitoy_motion_priv.h"

#define LED_RED GPIO_40
#define LED_GREEN GPIO_41
#define GPIO_5V_DET GPIO_51
#define GPIO_FULL_DET GPIO_26   /* low when the charger reports full */
#define INPUT_MS 1000

static al_t s_al;
static volatile bool s_mic, s_cam, s_off;
static bool s_ok;
static bool s_red_out, s_green_out;
static bool s_drawn;

static void out(gpio_id_t g, bool on)
{
	if (on) {
		bk_gpio_set_output_high(g);
	} else {
		bk_gpio_set_output_low(g);
	}
}

static void pin_init(gpio_id_t g)
{
	gpio_dev_unmap(g);
	bk_gpio_disable_pull(g);
	bk_gpio_enable_output(g);
	bk_gpio_set_output_low(g);
}

void aitoy_leds_init(void)
{
	al_init(&s_al);
	pin_init(LED_RED);
	pin_init(LED_GREEN);
	s_ok = true;
}

static void inputs(al_in_t *in)
{
	mg_battery_status_t b;
	in->usb = bk_gpio_get_input(GPIO_5V_DET) != 0;
	in->full = bk_gpio_get_input(GPIO_FULL_DET) == 0;
	in->battery_known = mg_bk_battery_status(&b) && (b.flags & mg_battery_status_flag_present);
	in->battery = in->battery_known ? b.soc_percent : 100;
	in->privacy = s_mic || s_cam;
	in->ready = mg_bk_ready();
}

uint32_t aitoy_leds_service(uint32_t now)
{
	if (!s_ok || s_off) {
		return AM_NEVER;
	}
	al_in_t in;
	uint32_t next;
	inputs(&in);
	al_eval(&s_al, &in, now, &next);
	if (!s_drawn || s_al.red != s_red_out) {
		out(LED_RED, s_al.red);
	}
	if (!s_drawn || s_al.green != s_green_out) {
		out(LED_GREEN, s_al.green);
	}
	s_red_out = s_al.red;
	s_green_out = s_al.green;
	s_drawn = true;
	return next < INPUT_MS ? next : INPUT_MS;
}

static void privacy_changed(void)
{
	/* the privacy light goes on before anything else runs (the motion task is woken; it draws at once); during a
	 * power off it still shows the mic or a capture until they stop */
	if (s_ok && s_off) {
		out(LED_RED, s_mic || s_cam);
	} else if (s_ok && (s_mic || s_cam) && s_al.force_red < 0) {
		out(LED_RED, true);
		s_red_out = true;
	}
	aitoy_motion_kick();
}

void aitoy_leds_privacy(bool on)
{
	s_cam = on;
	privacy_changed();
}

void aitoy_leds_mic(bool on)
{
	s_mic = on;
	privacy_changed();
}

bool aitoy_leds_privacy_on(void)
{
	return s_mic || s_cam;
}

#if CONFIG_MG_AUTOMATION
void aitoy_leds_force(int red, int green)
{
	s_al.force_red = (int8_t)red;
	s_al.force_green = (int8_t)green;
	aitoy_motion_kick();
}
#endif

void aitoy_leds_status(char *o, size_t n)
{
	al_in_t in;
	inputs(&in);
	snprintf(o, n, "red %s (%s), green %s (%s); mic %d, camera %d, USB %d, %s, battery %s%u%%, app ready %d",
		 s_red_out ? "on" : "off", s_al.red_why, s_green_out ? "on" : "off", s_al.green_why, s_mic, s_cam,
		 in.usb, !in.usb ? "on battery" : in.full ? "full" : "charging", in.battery_known ? "" : "~",
		 in.battery, in.ready);
}

void aitoy_leds_off(void)
{
	s_off = true;
	if (s_ok) {
		out(LED_RED, s_mic || s_cam);   /* a capture can still run until the restart: the privacy light stays */
		out(LED_GREEN, false);
	}
}
