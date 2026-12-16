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
 * Power off (docs/motion.md), the way Beken's SDK does it. A power off shows at once (the eyes shut), lets the
 * phone go, stops the motor, the LEDs and the accelerometer, then restarts with the reset reason
 * RESET_SOURCE_FORCE_DEEPSLEEP; that boot does nothing but arm the wake sources
 * and enter deep sleep, so the audio and video power domains, the Bluetooth controller and the buses are all
 * idle (the CP refuses deep sleep while the audio or video domain is powered).
 *
 * Wake sources (each wake is a fresh boot, reset reason "deep sleep gpio" / "deep sleep rtc"):
 *   S2 (KEY2, P12) falling edge: the power key
 *   5V_DET (P51) rising edge: a USB plug-in; a power-off on USB stays off until unplugged and plugged in
 *   bench builds only: the AON RTC after the wake time (a hands-free way back for a unit on the bench)
 */
#include <stdio.h>

#include <components/system.h>
#include <driver/gpio.h>
#include <driver/pm_ap_core.h>
#include <driver/pwr_clk.h>
#include <modules/pm.h>
#include <os/os.h>
#include "gpio_driver.h"

#include "aitoy_ui.h"
#include "mg_bk.h"
#include "mg_bk_ota.h"
#include "mg_bk_priv.h"

#include "aitoy_motion_priv.h"

/* Bench builds (CONFIG_MG_AUTOMATION) also wake on the RTC after a power off, by default after this many seconds
 * (power.off <secs> sets it for one power off). A release build wakes only on S2 or a USB plug-in. */
#if CONFIG_MG_AUTOMATION
#define AITOY_POWER_BENCH_WAKE_S 120
#else
#define AITOY_POWER_BENCH_WAKE_S 0
#endif
#define KEY2_GPIO GPIO_12
#define GPIO_5V_DET GPIO_51
#define OFF_SHOW_MS 400                 /* the eyes' 220 ms close and the disconnect going out */
#define SLEEP_GIVE_UP_MS 5000
#define WAKE_TRIES 3                    /* a wake source goes to the CP over IPC, which can fail */

uint32_t bk_misc_get_ap_reset_reason(void);

/* A power off asked: written and read as one under the setup-owner lock (s_asked also peeked without it). */
static bool s_asked;
static uint32_t s_wake_s;
static uint32_t s_gen;   /* the setup's owner generation the power off was asked under */

/* The deep-sleep boot's: what the power off stored (power.off [secs] is for that one power off only). */
static uint32_t stored_wake_s(void)
{
	mg_bk_motion_settings_t m;
	if (!AITOY_POWER_BENCH_WAKE_S) {
		return 0;
	}
	mg_bk_motion_settings(&m);
	return m.power_wake_s ? m.power_wake_s : AITOY_POWER_BENCH_WAKE_S;
}

/* Asked for the owner of the moment (a Nordic UART line's only while its owner holds): done on the motion task only
 * while that owner still holds the gadget, so one asked under a former owner never powers off the next one's. */
void aitoy_power_off(uint32_t wake_s)
{
	mg_bk_setup_owner_lock();
	bool ok = mg_bk_console_owner_ok();
	if (ok) {
		s_wake_s = wake_s;
		s_gen = mg_bk_setup_owner_gen();
		__atomic_store_n(&s_asked, true, __ATOMIC_RELAXED);
	}
	mg_bk_setup_owner_unlock();
	if (!ok) {
		SAY("@power.off: the gadget's owner changed since this line came: refused\r\n");
		return;
	}
	aitoy_motion_kick();
}

/* The request is taken as one, and from its owner check to the restart the setup-owner lock stays held: an owner change
 * (a commit, a Forget, an unpair, which take it too) can't land between the check and the power off, nor can another
 * request change what's done. */
void aitoy_power_service(void)
{
	if (!__atomic_load_n(&s_asked, __ATOMIC_RELAXED)) {
		return;
	}
	mg_bk_setup_owner_lock();
	bool asked = s_asked;
	uint32_t gen = s_gen, wake_s = s_wake_s;
	s_asked = false;
	const char *no = !asked ? "" : gen != mg_bk_setup_owner_gen() ? "asked before an owner change: not done" : NULL;
	if (!no) {
		mg_bk_ota_status_t st;
		mg_bk_ota_status(&st);
		if (st.phase >= MG_BK_OTA_VERIFYING && st.phase <= MG_BK_OTA_COMMITTED) {
			no = "an update is installing: not now";
		}
	}
	if (no) {
		mg_bk_setup_owner_unlock();
		if (no[0]) {
			SAY("@power.off: %s\r\n", no);
		}
		return;
	}
	uint32_t wake = AITOY_POWER_BENCH_WAKE_S ? (wake_s ? wake_s : AITOY_POWER_BENCH_WAKE_S) : 0;
	bool usb = bk_gpio_get_input(GPIO_5V_DET) != 0;
	if (wake) {
		SAY("@power.off: powering off; wakes on S2, a USB plug-in%s, or in %u s (bench)\r\n",
		    usb ? " (USB is in: unplug and plug in again)" : "", (unsigned)wake);
	} else {
		SAY("@power.off: powering off; wakes on S2 or a USB plug-in%s\r\n",
		    usb ? " (USB is in: unplug and plug in again)" : "");
	}
	aitoy_ui_set_state(AITOY_UI_OFF);   /* the eyes shut at once */
	aitoy_haptics_all_off();
	aitoy_leds_off();
	gs_power_down();
	mg_bk_ble_disconnect();
	if (AITOY_POWER_BENCH_WAKE_S) {
		mg_bk_motion_settings_t m;
		mg_bk_motion_settings(&m);
		m.power_wake_s = (uint16_t)wake;   /* the deep-sleep boot reads it (a flash write only when it changed) */
		mg_bk_set_motion_settings(&m);
	}
	mg_bk_store_flush();   /* a level changed in the last seconds, stored before it sleeps */
	rtos_delay_milliseconds(OFF_SHOW_MS);
	bk_reboot_ex(RESET_SOURCE_FORCE_DEEPSLEEP);   /* the owner lock still held: it doesn't return */
}

bool aitoy_power_off_boot(void)
{
	return bk_misc_get_ap_reset_reason() == RESET_SOURCE_FORCE_DEEPSLEEP;
}

/* A wake source, a few tries. */
static bool wake_on(gpio_id_t g, gpio_int_type_t edge)
{
	for (int i = 0; i < WAKE_TRIES; i++) {
		if (bk_gpio_register_wakeup_source(g, edge) == BK_OK) {
			return true;
		}
		rtos_delay_milliseconds(20);
	}
	return false;
}

static bk_err_t rtc_wake(pm_sleep_mode_e mode, pm_wakeup_source_e src, void *param)
{
	(void)mode;
	(void)src;
	(void)param;
	return BK_OK;
}

void aitoy_power_sleep_now(void)
{
	uint32_t wake = stored_wake_s();
	BK_LOGI(AM_TAG, "power: off (deep sleep); wakes on S2 (P12), a USB plug-in (P51)%s%u%s\r\n",
		wake ? ", or the RTC in " : "", (unsigned)wake, wake ? " s" : "");
	/* never a sleep its wake sources weren't armed for: nothing would bring the toy back */
	if (!wake_on(KEY2_GPIO, GPIO_INT_TYPE_FALLING_EDGE) || !wake_on(GPIO_5V_DET, GPIO_INT_TYPE_RISING_EDGE)) {
		BK_LOGE(AM_TAG, "power: a wake source didn't register: restarting instead of sleeping\r\n");
		rtos_delay_milliseconds(50);
		bk_reboot();
		for (;;) {
			rtos_delay_milliseconds(1000);
		}
	}
	if (wake) {
		pm_ap_rtc_info_t rtc = {0};
		rtc.period_tick = wake * 1000u;   /* ms */
		rtc.period_cnt = 1;
		rtc.callback = rtc_wake;
		rtc.param_p = NULL;
		bk_pm_ap_rtc_regsiter_wakeup(PM_MODE_DEEP_SLEEP, &rtc);
	}
	/* as the SDK's power-off: let go of the LDOs (LDO_3V3 P52: panels, motor; P50: the amp's mute), UART1,
	 * and the motor pin */
	gpio_dev_unmap(GPIO_50);
	gpio_dev_unmap(GPIO_52);
	gpio_dev_unmap(GPIO_0);
	gpio_dev_unmap(GPIO_1);
	gpio_dev_unmap(GPIO_9);
	rtos_delay_milliseconds(100);
	bk_pm_ap_sleep_mode_set(PM_MODE_FORCE_DEEP_SLEEP);
	rtos_delay_milliseconds(SLEEP_GIVE_UP_MS);
	/* still here: the CP didn't sleep. A normal boot is the way back (the screen comes on: never a dark awake toy) */
	BK_LOGE(AM_TAG, "power: deep sleep didn't happen in %u ms: restarting\r\n", (unsigned)SLEEP_GIVE_UP_MS);
	rtos_delay_milliseconds(50);
	bk_reboot();
	for (;;) {
		rtos_delay_milliseconds(1000);
	}
}
