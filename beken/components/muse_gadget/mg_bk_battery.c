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
 * Battery and charger (schematic: VBAT divider on ADC0, the ETA4322's 5V_DET on
 * P51 and FULL_DET on P26, as the SDK's bk_batt_monitor reads them): the
 * Battery Service level, report_battery_status and the eyes' status line.
 */
#include <string.h>

#include <components/log.h>
#include <driver/gpio.h>
#include <os/os.h>

#include "bat_monitor.h"
#include "aitoy_ui.h"

#include "mg_bk.h"
#include "mg_bk_priv.h"

#define TAG "mg.bat"

#define GPIO_5V_DET GPIO_51
#define GPIO_FULL_DET GPIO_26   /* low when the charger reports full */

static volatile uint8_t s_level = 100;
static volatile uint16_t s_mv;
static volatile bool s_usb, s_charging, s_read;

void mg_bk_battery_init(void)
{
	battery_monitor_init();
}

/* Every 30 s from the worker: true when the level or the charger state changed. */
bool mg_bk_battery_poll(void)
{
	uint8_t lvl = 0;
	uint16_t mv = 0;
	bool ok = battery_get_charge_level(&lvl) == IOT_BATTERY_SUCCESS;
	battery_get_voltage(&mv);
	bool usb = bk_gpio_get_input(GPIO_5V_DET) != 0;
	bool charging = usb && bk_gpio_get_input(GPIO_FULL_DET) != 0;
	if (!ok) {
		return false;
	}
	if (lvl > 100) {
		lvl = 100;
	}
	bool changed = !s_read || lvl != s_level || usb != s_usb || charging != s_charging;
	s_level = lvl;
	s_mv = mv;
	s_usb = usb;
	s_charging = charging;
	if (changed) {
		BK_LOGI(TAG, "battery %u%% (%u mV), %s\r\n", lvl, mv,
			!usb ? "on battery" : charging ? "charging" : "charged");
		aitoy_ui_set_battery(lvl, usb);
	}
	s_read = true;
	return changed;
}

uint8_t mg_bk_battery_level(void)
{
	return s_level;
}

bool mg_bk_battery_status(mg_battery_status_t *out)
{
	if (!s_read) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->voltage_mv = s_mv;
	out->soc_percent = s_level;
	out->timestamp_ms = mg_now_ms();
	out->flags = mg_battery_status_flag_present | (s_charging ? mg_battery_status_flag_charging : 0);
	return true;
}
