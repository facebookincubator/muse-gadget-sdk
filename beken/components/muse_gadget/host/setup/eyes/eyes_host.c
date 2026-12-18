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
 * The Armino calls the eyes (aitoy_ui.c, built whole) make, on the host. Their task runs on a thread of its own but
 * only inside eyes_run(): it parks in every wait on its kick and the test resumes it, so the test and the task never
 * run at once and every run goes the same way (the mutex needs no lock). Its clock is its own, moved by eyes_run(); its
 * panels take every frame but those eyes_fail() names; each controller's init takes a DMA channel of its own.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "armino.h"
#include "aitoy_ui.h"
#include "eyes_host.h"

#define CTRLS 2

static uint32_t clock_ms = 1000;
static uint32_t spins;           /* clock reads since the task last parked: it never waits */
static int fail_n[CTRLS], frames;
static int dma_of[CTRLS] = { -1, -1 };
static uint32_t dma_held;        /* the channels the LCD driver holds, a bit each */

typedef struct {
	int count, max;
} host_sem_t;

static pthread_mutex_t hm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hc = PTHREAD_COND_INITIALIZER;
static pthread_t task;
static beken_thread_function_t task_fn;
static bool task_turn, task_up;
static host_sem_t *parked_on;    /* the task's wait: on this semaphore, until parked_until (or ever) */
static bool parked_ever;
static uint32_t parked_until;

static void *task_main(void *arg)
{
	pthread_mutex_lock(&hm);
	while (!task_turn) {
		pthread_cond_wait(&hc, &hm);
	}
	pthread_mutex_unlock(&hm);
	task_fn(arg);
	return NULL;
}

/* The task's side: back to the test until it resumes the task. */
static void task_park(void)
{
	pthread_mutex_lock(&hm);
	task_turn = false;
	pthread_cond_broadcast(&hc);
	while (!task_turn) {
		pthread_cond_wait(&hc, &hm);
	}
	pthread_mutex_unlock(&hm);
	spins = 0;
}

/* The test's side: the task runs until it parks again. */
static void task_resume(void)
{
	pthread_mutex_lock(&hm);
	task_turn = true;
	pthread_cond_broadcast(&hc);
	while (task_turn) {
		pthread_cond_wait(&hc, &hm);
	}
	pthread_mutex_unlock(&hm);
}

static bool on_task(void)
{
	return task_up && pthread_equal(pthread_self(), task);
}

bk_err_t rtos_create_thread(beken_thread_t *thread, uint8_t priority, const char *name, beken_thread_function_t fn,
			    uint32_t stack_size, beken_thread_arg_t arg)
{
	(void)priority;
	(void)name;
	(void)stack_size;
	task_fn = fn;
	if (pthread_create(&task, NULL, task_main, arg) != 0) {
		return BK_FAIL;
	}
	task_up = true;
	*thread = &task;
	return BK_OK;
}

bk_err_t rtos_init_semaphore_ex(beken_semaphore_t *sem, int max_count, int init_count)
{
	host_sem_t *s = calloc(1, sizeof(*s));
	if (!s) {
		return BK_FAIL;
	}
	s->max = max_count;
	s->count = init_count;
	*sem = s;
	return BK_OK;
}

bk_err_t rtos_set_semaphore(beken_semaphore_t *sem)
{
	host_sem_t *s = *sem;
	if (s->count < s->max) {
		s->count++;
	}
	return BK_OK;
}

/* The task parks here while nothing is given; anyone else (aitoy_ui_wait_mic_dot) doesn't wait. */
bk_err_t rtos_get_semaphore(beken_semaphore_t *sem, uint32_t timeout_ms)
{
	host_sem_t *s = *sem;
	if (!s->count && on_task() && timeout_ms) {
		parked_on = s;
		parked_ever = timeout_ms == BEKEN_WAIT_FOREVER;
		parked_until = clock_ms + timeout_ms;
		task_park();
		parked_on = NULL;
	}
	if (s->count) {
		s->count--;
		return BK_OK;
	}
	return BK_FAIL;
}

bk_err_t rtos_init_mutex(beken_mutex_t *mutex)
{
	*mutex = &hm;   /* any value: one side runs at a time */
	return BK_OK;
}

bk_err_t rtos_lock_mutex(beken_mutex_t *mutex)
{
	(void)mutex;
	return BK_OK;
}

bk_err_t rtos_unlock_mutex(beken_mutex_t *mutex)
{
	(void)mutex;
	return BK_OK;
}

bk_err_t rtos_delay_milliseconds(uint32_t ms)
{
	(void)ms;
	return BK_OK;
}

uint32_t rtos_get_time(void)
{
	if (on_task() && ++spins > 1000000) {
		fprintf(stderr, "eyes: the task never waits\n");
		abort();
	}
	return clock_ms;
}

uint64_t bk_aon_rtc_get_us(void)
{
	return (uint64_t)clock_ms * 1000;
}

void *psram_malloc(size_t size)
{
	return malloc(size);
}

/* ---- the panels ---- */
const lcd_device_t lcd_device_gc9d01 = { "gc9d01" };

void bk_lcd_spi_init(uint8_t id, const lcd_device_t *device, uint8_t reset_pin, uint8_t dc_pin)
{
	(void)device;
	(void)reset_pin;
	(void)dc_pin;
	for (int c = DMA_ID_0; c < DMA_ID_MAX && dma_of[id] < 0; c++) {
		if (!(dma_held & (1u << c))) {
			dma_held |= 1u << c;
			dma_of[id] = c;
		}
	}
}

void bk_lcd_spi_deinit(uint8_t id, uint8_t reset_pin, uint8_t dc_pin)
{
	(void)reset_pin;
	(void)dc_pin;
	if (dma_of[id] >= 0) {
		dma_held &= ~(1u << dma_of[id]);
		dma_of[id] = -1;
	}
}

void bk_lcd_spi_send_cmd(uint8_t id, uint8_t cmd)
{
	(void)id;
	(void)cmd;
}

void bk_lcd_spi_send_data(uint8_t id, uint8_t *data, uint32_t len)
{
	(void)id;
	(void)data;
	(void)len;
}

bk_err_t bk_lcd_spi_frame_display(uint8_t id, uint8_t *data, uint32_t len)
{
	(void)data;
	(void)len;
	frames++;
	if (fail_n[id] > 0) {
		fail_n[id]--;
		return BK_FAIL;
	}
	return BK_OK;
}

bk_err_t bk_lcd_spi_wait_display_complete(uint8_t id)
{
	(void)id;
	return BK_OK;
}

bk_err_t bk_dma_driver_init(void)
{
	return BK_OK;
}

uint32_t bk_dma_user(dma_id_t id)
{
	return dma_held & (1u << id) ? (uint32_t)DMA_DEV_DTCM : 0;
}

/* ---- the backlight, power, the console: nothing to see ---- */
bk_err_t bk_gpio_set_output_high(gpio_id_t id)
{
	(void)id;
	return BK_OK;
}

bk_err_t bk_gpio_set_output_low(gpio_id_t id)
{
	(void)id;
	return BK_OK;
}

bk_err_t bk_gpio_enable_output(gpio_id_t id)
{
	(void)id;
	return BK_OK;
}

bk_err_t bk_gpio_disable_pull(gpio_id_t id)
{
	(void)id;
	return BK_OK;
}

bk_err_t gpio_dev_unmap(gpio_id_t id)
{
	(void)id;
	return BK_OK;
}

bk_err_t bk_pwm_driver_init(void)
{
	return BK_OK;
}

bk_err_t bk_pwm_init(uint32_t chan, const pwm_init_config_t *cfg)
{
	(void)chan;
	(void)cfg;
	return BK_OK;
}

bk_err_t bk_pwm_start(uint32_t chan)
{
	(void)chan;
	return BK_OK;
}

bk_err_t bk_pwm_stop(uint32_t chan)
{
	(void)chan;
	return BK_OK;
}

bk_err_t bk_pwm_set_period_duty(uint32_t chan, pwm_period_duty_config_t *cfg)
{
	(void)chan;
	(void)cfg;
	return BK_OK;
}

bk_err_t bk_pm_module_vote_psram_ctrl(int module, int state)
{
	(void)module;
	(void)state;
	return BK_OK;
}

bk_err_t bk_pm_module_vote_cpu_freq(int dev, int freq)
{
	(void)dev;
	(void)freq;
	return BK_OK;
}

int cli_register_commands(const struct cli_command *commands, int n)
{
	(void)commands;
	(void)n;
	return 0;
}

/* ---- the test's side ---- */
void eyes_start(void)
{
	if (aitoy_ui_init() != 0 || !task_up) {
		fprintf(stderr, "eyes: no task\n");
		abort();
	}
	task_resume();
}

int eyes_run(uint32_t ms)
{
	clock_ms += ms;
	frames = 0;
	for (int n = 0; parked_on && (parked_on->count || (!parked_ever && (int32_t)(clock_ms - parked_until) >= 0));
	     n++) {
		if (n == 1000) {
			return -1;
		}
		task_resume();
	}
	return frames;
}

void eyes_fail(int ctrl, int n)
{
	fail_n[ctrl] = n;
}
