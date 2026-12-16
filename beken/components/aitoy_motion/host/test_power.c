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
 * test_power: aitoy_power.c's power off across an owner change. The power off is asked on one task (a key, the app's
 * command, a console line) and done on the motion task: one asked under a former owner isn't done for the next, a
 * Nordic UART line whose owner changed since it came is refused at once, one asked and done under the same owner powers
 * off as before, and a commit that comes while it runs past its owner check lands only after the restart. The file
 * under test is included whole; the board records what it's asked. V=1 shows the log.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../aitoy_power.c"

static int fails, checks;
#define CHECK(c, what)                                                     \
	do {                                                               \
		checks++;                                                  \
		if (!(c)) {                                                \
			fails++;                                           \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, what); \
		}                                                          \
	} while (0)

void host_log(const char *fmt, ...)
{
	if (getenv("V")) {
		va_list ap;
		va_start(ap, fmt);
		vprintf(fmt, ap);
		va_end(ap);
	}
}

/* ---- the board ---- */
static uint32_t owner_gen = 1, line_gen;   /* line_gen: a Nordic UART line's admission (0: a wired console's) */
static int deep_sleeps, eyes_off, kicks, owner_held;
static bool commit_waiting;                 /* a re-setup on another task, waiting for the owner lock */
static uint32_t slept_gen;
static bool slept_locked;

uint32_t mg_bk_setup_owner_gen(void) { return owner_gen; }
void mg_bk_setup_owner_lock(void) { owner_held++; }
void mg_bk_setup_owner_unlock(void) { owner_held--; }

/* The waiting commit gets the lock wherever the motion task doesn't hold it: at each step the power off takes. */
static void other_tasks(void)
{
	if (commit_waiting && !owner_held) {
		commit_waiting = false;
		owner_gen++;
	}
}
bool mg_bk_console_owner_ok(void) { return !line_gen || line_gen == owner_gen; }
void aitoy_motion_kick(void) { kicks++; }
void mg_bk_ota_status(mg_bk_ota_status_t *out)
{
	other_tasks();   /* right after the owner check */
	memset(out, 0, sizeof(*out));
}
int bk_gpio_get_input(gpio_id_t id) { (void)id; return 0; }
bk_err_t bk_gpio_register_wakeup_source(gpio_id_t id, gpio_int_type_t type) { (void)id, (void)type; return BK_OK; }
bk_err_t gpio_dev_unmap(gpio_id_t id) { (void)id; return BK_OK; }
bk_err_t bk_pm_ap_rtc_regsiter_wakeup(pm_sleep_mode_e mode, pm_ap_rtc_info_t *info)
{
	(void)mode, (void)info;
	return BK_OK;
}
bk_err_t bk_pm_ap_sleep_mode_set(pm_sleep_mode_e mode) { (void)mode; return BK_OK; }
uint32_t bk_misc_get_ap_reset_reason(void) { return 0; }
void bk_reboot(void) {}
void bk_reboot_ex(unsigned int reason)
{
	other_tasks();
	deep_sleeps += reason == RESET_SOURCE_FORCE_DEEPSLEEP;
	slept_gen = owner_gen;
	slept_locked = owner_held > 0;
	owner_held = 0;   /* the restart: nothing is held after it */
}
void rtos_delay_milliseconds(uint32_t ms)
{
	(void)ms;
	other_tasks();
}
void aitoy_ui_set_state(aitoy_ui_state_t state)
{
	other_tasks();
	eyes_off += state == AITOY_UI_OFF;
}
void aitoy_haptics_all_off(void) {}
void aitoy_leds_off(void) {}
void gs_power_down(void) {}
void mg_bk_ble_disconnect(void) { other_tasks(); }
void mg_bk_motion_settings(mg_bk_motion_settings_t *out) { memset(out, 0, sizeof(*out)); }
void mg_bk_set_motion_settings(const mg_bk_motion_settings_t *s) { (void)s; }
void mg_bk_store_flush(void) {}

int main(void)
{
	aitoy_power_off(0);   /* a key, the app's command or a wired console */
	owner_gen++;          /* a re-setup or an unpair before the motion task gets to it */
	aitoy_power_service();
	CHECK(kicks == 1 && !deep_sleeps && !eyes_off, "asked under the former owner: not done for the next");
	aitoy_power_service();
	CHECK(!deep_sleeps, "and not done later either");

	line_gen = owner_gen - 1;   /* a Nordic UART line admitted before the change */
	aitoy_power_off(0);
	aitoy_power_service();
	CHECK(kicks == 1 && !deep_sleeps, "a former owner's line: refused at once");

	line_gen = owner_gen;
	aitoy_power_off(0);
	aitoy_power_service();
	CHECK(kicks == 2 && deep_sleeps == 1 && eyes_off == 1, "the owner's own line: powered off");
	line_gen = 0;
	aitoy_power_off(0);
	aitoy_power_service();
	CHECK(deep_sleeps == 2, "a key's, under one owner: powered off");

	/* a re-setup commits on another task while the power off runs past its owner check */
	uint32_t asked_under = owner_gen;
	aitoy_power_off(0);
	commit_waiting = true;
	aitoy_power_service();
	CHECK(deep_sleeps == 3 && slept_gen == asked_under && slept_locked,
	      "no owner change lands between the check and the deep sleep: the owner lock held through the restart");
	other_tasks();
	CHECK(owner_gen == asked_under + 1, "the commit goes through once the lock is free");

	printf("%s power off across an owner change: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
