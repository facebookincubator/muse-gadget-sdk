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
 * The keys on the board: a falling edge on any key wakes the poller, which
 * samples every 5 ms through the debouncer until every key is up and
 * settled, then goes back to waiting on the edges. Nothing runs while no key
 * is touched; a key held down past its stuck mark is sampled only every
 * 200 ms (or at another key's edge) until it comes up. Times are the AON
 * clock in ms, the one push-to-talk reads (mg_now_ms).
 */

#include <os/os.h>
#include <components/log.h>
#include <driver/aon_rtc.h>
#include <driver/gpio.h>
#include "gpio_driver.h"
#include "aitoy_keys.h"

#define TAG "aitoy_keys"
#define POLL_MS 5
#define STUCK_POLL_MS 200

static const gpio_id_t key_gpio[AITOY_KEY_COUNT] = { GPIO_13, GPIO_12, GPIO_8 };

static struct {
	beken_semaphore_t edge;
	beken_thread_t task;
	aitoy_key_cb cb;
	void *arg;
	bool log;
} KB;

static void on_event(const aitoy_key_info_t *info, void *arg)
{
	static const char *const ev[] = { "down", "hold", "up", "stuck" };

	(void)arg;
	if (KB.log) {
		BK_LOGI(TAG, "%s %s t=%u held=%u mask=%x\n", aitoy_key_name(info->key), ev[info->event], info->t_ms,
			info->held_ms, info->down_mask);
	}
	if (KB.cb) {
		KB.cb(info, KB.arg);
	}
}

static uint8_t read_keys(void)
{
	uint8_t m = 0;

	for (int k = 0; k < AITOY_KEY_COUNT; k++) {
		if (!bk_gpio_get_input(key_gpio[k])) {
			m |= (uint8_t)(1u << k);
		}
	}
	return m;
}

static void edges(bool on)
{
	for (int k = 0; k < AITOY_KEY_COUNT; k++) {
		if (on) {
			bk_gpio_clear_interrupt(key_gpio[k]);
			bk_gpio_enable_interrupt(key_gpio[k]);
		} else {
			bk_gpio_disable_interrupt(key_gpio[k]);
		}
	}
}

static void key_isr(gpio_id_t id)
{
	(void)id;
	edges(false);
	rtos_set_semaphore(&KB.edge);
}

/* The board's shown (aitoy_keys_show), handed to the debouncer before the next sample wherever the loop is, so that
 * sample is its baseline. A 0 between two values is handed over too (nothing kept across it), however soon the next
 * value comes. */
static volatile bool s_show;
static bool s_show_zero;     /* under rtos_enter_critical: the UI's task writes them */
static uint32_t s_show_val;

static uint64_t now_ms(void)
{
	return bk_aon_rtc_get_us() / 1000;
}

void aitoy_keys_show(uint32_t shown)
{
	uint32_t f = rtos_enter_critical();
	s_show_val = shown;
	s_show_zero = s_show_zero || shown == 0;
	s_show = true;
	rtos_exit_critical(f);
	if (KB.edge) {
		rtos_set_semaphore(&KB.edge);
	}
}

static void take_show(void)
{
	if (!s_show) {
		return;
	}
	uint32_t f = rtos_enter_critical();
	uint32_t shown = s_show_val;
	bool zero = s_show_zero;
	s_show = s_show_zero = false;
	rtos_exit_critical(f);
	if (zero) {
		ait_keys_core_show(0);
	}
	ait_keys_core_show(shown);
}

static void key_task(beken_thread_arg_t arg)
{
	(void)arg;
	for (;;) {
		edges(true);
		/* a key already down (or pressed while arming) starts at once, and so does a new shown whose wake a
		 * stuck key's wait took */
		if (!read_keys() && !s_show) {
			rtos_get_semaphore(&KB.edge, BEKEN_WAIT_FOREVER);
		}
		edges(false);
		do {
			take_show();   /* a new value: this sample is its baseline */
			uint64_t t = now_ms();   /* before the GPIOs: a sample held up between the two is dated early, never late */
			ait_keys_core_sample(t, read_keys());
			if (ait_keys_core_stuck()) {
				/* only stuck keys down: wait for another key's edge, or look again in a while */
				edges(true);
				rtos_get_semaphore(&KB.edge, STUCK_POLL_MS);
				edges(false);
			} else {
				rtos_delay_milliseconds(POLL_MS);
			}
		} while (!ait_keys_core_idle());
	}
}

int aitoy_keys_init(aitoy_key_cb cb, void *arg)
{
	if (KB.task) {
		KB.cb = cb;
		KB.arg = arg;
		return 0;
	}
	KB.cb = cb;
	KB.arg = arg;
	ait_keys_core_init(on_event, NULL);
	if (rtos_init_semaphore_ex(&KB.edge, 1, 0) != BK_OK) {
		return -1;
	}
	for (int k = 0; k < AITOY_KEY_COUNT; k++) {
		gpio_id_t g = key_gpio[k];
		gpio_dev_unmap(g);
		bk_gpio_disable_output(g);
		bk_gpio_enable_input(g);
		bk_gpio_enable_pull(g);
		bk_gpio_pull_up(g);
		bk_gpio_set_interrupt_type(g, GPIO_INT_TYPE_FALLING_EDGE);
		bk_gpio_register_isr(g, key_isr);
	}
	if (rtos_create_thread(&KB.task, BEKEN_DEFAULT_WORKER_PRIORITY, "aitoy_keys", key_task, 2048, NULL) != BK_OK) {
		return -1;
	}
	return 0;
}

void aitoy_keys_set_log(bool on)
{
	KB.log = on;
}
