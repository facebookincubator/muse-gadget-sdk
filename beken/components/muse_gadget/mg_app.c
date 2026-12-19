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
 * The Muse Gadget layer's start: mg_lock, the boot guard, the flash records,
 * the console words, the BLE glue (protocol core + Link setup), the progress
 * watchdog, then the eyes, keys and audio (each component defines the hooks
 * mg_bk.h names; there are no weak defaults).
 *
 * Escape hatches in every image: the BootROM UART download window at every
 * reset (image-independent; the CP's BKREG reboots into it on the hex
 * frame), the progress watchdog, SAFE mode entered either by holding S3
 * (KEY3, GPIO 8) for 2 s at power-on or reset (never on a deep-sleep wake)
 * or by the boot guard after three failed boots in a row (a watchdog, crash
 * or fault reset before the boot proved itself; BLE and console only, no eyes
 * or audio), and the console.
 */
#include <components/log.h>
#include <components/system.h>
#include <driver/gpio.h>
#include <os/os.h>
#include "gpio_driver.h"

#include "mg_app.h"
#include "mg_bk.h"
#include "mg_bk_priv.h"
#include "mg_bk_safe_key.h"

#define TAG "mg"

#define PROGRESS_LIMIT_MS 15000   /* the mg worker must come round */
#define PROVEN_MS 30000           /* up this long with the worker alive = a good boot */
#define SAFE_AFTER 3
#define SAFE_KEY_GPIO GPIO_8      /* S3 (KEY3, aitoy_keys.h): active low with internal pull-up */

void mg_bk_console_init(void);
void aitoy_ui_start(void);      /* mg_bk_board.c */
uint32_t bk_misc_get_cp_reset_reason(void);   /* reset_reason.c (no header; the reference project declares it too) */
void aitoy_keys_start(void);    /* mg_bk_board.c */
void aitoy_audio_start(void);   /* the audio component */
void aitoy_camera_start(void);  /* the camera component */
void mg_ota_wifi_start(void);   /* the bench build's update by URL (components/mg_ota_wifi) */
void mg_chat_start(void);       /* chat and voice notes over the VM session (components/mg_chat) */
void aitoy_motion_cmd_start(void);  /* aitoy_motion.h */
void aitoy_usb_start(void);     /* the storage component: the USB console (a recovery path: SAFE too) */
void aitoy_storage_start(void); /* the storage component: SD NAND, NFC */
void mg_linkcmds_start(void);   /* the Home Link commands: ble.*, device.discover, display.*, voice.configure */

static beken_timer_t s_guard;
static uint32_t s_started_ms;
static bool s_proven, s_ble_on;
static volatile bool s_proven_due;   /* the boot proved itself: the mg worker erases the count */
static bool s_safe;

bool mg_bk_safe_mode(void)
{
	return s_safe;
}

static void guard_tick(void *arg)
{
	(void)arg;
	/* The heartbeat is sampled before the clock: the worker writes it concurrently (SMP), and a beat taken
	 * after the clock would read newer than `now`, wrapping the unsigned difference into a huge "stall".
	 * The signed compare guards the same race the other way round. */
	uint32_t beat = mg_bk_worker_beat_ms();
	uint32_t now = mg_now_ms();
	int32_t stalled_ms = (int32_t)(now - beat);
	if (s_ble_on && stalled_ms > (int32_t)PROGRESS_LIMIT_MS) {
		BK_LOGE(TAG, "progress watchdog: the mg worker stalled %d ms: reset\r\n", (int)stalled_ms);
		rtos_delay_milliseconds(50);
		bk_reboot_ex(RESET_SOURCE_WATCHDOG);   /* counts as a failed boot */
	}
	if (!s_proven && now - s_started_ms > PROVEN_MS) {
		s_proven = true;
		if (s_ble_on) {
			s_proven_due = true;   /* a sector erase: on the worker, never blocking the timer task */
			mg_ble_kick();
		} else {
			mg_bk_store_boot_ok();
			BK_LOGI(TAG, "boot proven\r\n");
		}
	}
}

void mg_bk_app_worker(void)
{
	if (s_proven_due) {
		s_proven_due = false;
		mg_bk_store_boot_ok();
		BK_LOGI(TAG, "boot proven\r\n");
	}
}

/* A reset that says something went wrong: a watchdog (ours too, see guard_tick), a crash or a fault. A
 * deliberate reboot (the console, the CP's download frame, the download tool), power-on and wake-ups
 * are not failed boots. */
static bool failure_reset(uint32_t why)
{
	return why == RESET_SOURCE_WATCHDOG || why == RESET_SOURCE_UNKNOWN ||
	       (why >= RESET_SOURCE_CRASH_ILLEGAL_JUMP && why <= RESET_SOURCE_CRASH_ASSERT) ||
	       (why >= RESET_SOURCE_NMI_WDT && why <= RESET_SOURCE_DEFAULT_EXCEPTION);
}

static bool safe_key_down(void *ctx)
{
	(void)ctx;
	return !bk_gpio_get_input(SAFE_KEY_GPIO);
}

static uint32_t safe_key_now(void *ctx)
{
	(void)ctx;
	return mg_now_ms();
}

static void safe_key_sleep(void *ctx, uint32_t ms)
{
	(void)ctx;
	rtos_delay_milliseconds(ms);
}

/* S3 (KEY3, GPIO 8) held 2 s on a cold start or reset enters SAFE mode; never on a deep-sleep wake. A
 * deep-sleep wake puts its reason in the CP's reset-reason field, while the AP's own field reads a plain
 * start (Beken's reference AI Toy reads the CP field for its wake check), so both fields are checked.
 * Leaves GPIO 8 as input with internal pull-up (matching usr_gpio_cfg.h); aitoy_keys_init() unmaps
 * and reconfigures it on normal boots. */
static bool check_safe_key(uint32_t why)
{
	if (mg_bk_deep_sleep_wake(why) || mg_bk_deep_sleep_wake(bk_misc_get_cp_reset_reason())) {
		return false;
	}
	gpio_dev_unmap(SAFE_KEY_GPIO);
	bk_gpio_disable_output(SAFE_KEY_GPIO);
	bk_gpio_enable_input(SAFE_KEY_GPIO);
	bk_gpio_enable_pull(SAFE_KEY_GPIO);
	bk_gpio_pull_up(SAFE_KEY_GPIO);
	static const mg_safe_key_ops_t ops = {
		.is_down = safe_key_down,
		.now_ms = safe_key_now,
		.sleep_ms = safe_key_sleep,
	};
	return mg_bk_safe_key_check(why, &ops, NULL);
}

void mg_app_start(void)
{
	uint32_t why = bk_misc_get_reset_reason();
	bool key_safe = check_safe_key(why);
	s_started_ms = mg_now_ms();
	if (mg_bk_lock_init() != 0) {
		BK_LOGE(TAG, "no memory for mg_lock\r\n");
	}
	mg_bk_store_init();
	/* Both reset-reason fields: a CP-side failure (its watchdog, a crash on the CP) leaves the AP's own
	 * field reading a plain start, exactly as a deep-sleep wake does for check_safe_key above. */
	if (!failure_reset(why) && !failure_reset(bk_misc_get_cp_reset_reason())) {
		mg_bk_store_boot_ok();
	}
	int failed = key_safe ? mg_bk_store_boot_count() : mg_bk_store_boot_mark();
	s_safe = key_safe || failed >= SAFE_AFTER;
	BK_LOGI(TAG, "Muse Gadget %s %s starting%s (reset reason 0x%x, %d failed boots before)\r\n", MG_BK_MODEL,
		MG_BK_FW_VERSION, s_safe ? " in SAFE mode" : "", (unsigned)why, failed);
	if (key_safe) {
		BK_LOGI(TAG, "SAFE: key held at boot (S3)\r\n");
	}
	mg_bk_console_init();
	aitoy_usb_start();
	int rc = mg_bk_ble_start();
	s_ble_on = rc == 0;
	/* No mg_lock or no Link setup store (the glue failed before them): nothing else starts, since nothing would be
	 * serialized and the setup's journal wasn't settled. */
	bool console_only = rc == -1;
	if (rc) {
		BK_LOGE(TAG, "BLE start failed (%d)%s\r\n", rc, console_only ? ": console only" : "");
	}
	if (rtos_init_timer(&s_guard, 1000, guard_tick, NULL) == BK_OK) {
		rtos_start_timer(&s_guard);
	}
	if (!s_safe && !console_only) {
		aitoy_ui_start();
		aitoy_audio_start();
		aitoy_camera_start();
		aitoy_keys_start();
		mg_bk_wifi_start();   /* SAFE stays on BLE and the console */
		mg_ota_wifi_start();
		mg_chat_start();
		aitoy_motion_start();   /* motor, accelerometer, LEDs, power off (mg_bk.h) */
		aitoy_motion_cmd_start();   /* sensors.read for the Muse */
		aitoy_storage_start();  /* SD NAND, NFC (aitoy_storage.h) */
		mg_linkcmds_start();    /* components/mg_linkcmds (docs/linkcmds.md) */
	}
	BK_LOGI(TAG, "%s up%s\r\n", mg_bk_name(), console_only ? " (console only)" : s_safe ? " (SAFE: BLE and console only)" : "");
}
