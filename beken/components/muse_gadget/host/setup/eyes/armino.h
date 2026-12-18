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

/* The Armino calls the eyes (aitoy_ui.c) make, for their host build in the setup test; eyes_host.c has them. run.sh
 * points every SDK header aitoy_ui.c includes (os/os.h, driver/lcd_spi.h, ...) at this one. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef int bk_err_t;
#define BK_OK   0
#define BK_FAIL (-1)

typedef void *beken_thread_arg_t;
typedef void *beken_semaphore_t;
typedef void *beken_mutex_t;
typedef void *beken_thread_t;
typedef void (*beken_thread_function_t)(beken_thread_arg_t arg);
#define BEKEN_WAIT_FOREVER         0xFFFFFFFFu
#define BEKEN_APPLICATION_PRIORITY 4
bk_err_t rtos_init_mutex(beken_mutex_t *mutex);
bk_err_t rtos_lock_mutex(beken_mutex_t *mutex);
bk_err_t rtos_unlock_mutex(beken_mutex_t *mutex);
bk_err_t rtos_init_semaphore_ex(beken_semaphore_t *sem, int max_count, int init_count);
bk_err_t rtos_set_semaphore(beken_semaphore_t *sem);
bk_err_t rtos_get_semaphore(beken_semaphore_t *sem, uint32_t timeout_ms);
bk_err_t rtos_create_thread(beken_thread_t *thread, uint8_t priority, const char *name, beken_thread_function_t fn,
			    uint32_t stack_size, beken_thread_arg_t arg);
bk_err_t rtos_delay_milliseconds(uint32_t ms);
uint32_t rtos_get_time(void);
void *psram_malloc(size_t size);
uint64_t bk_aon_rtc_get_us(void);

typedef int gpio_id_t;
enum { GPIO_5 = 5, GPIO_6 = 6, GPIO_7 = 7, GPIO_25 = 25, GPIO_45 = 45 };
bk_err_t bk_gpio_set_output_high(gpio_id_t id);
bk_err_t bk_gpio_set_output_low(gpio_id_t id);
bk_err_t bk_gpio_enable_output(gpio_id_t id);
bk_err_t bk_gpio_disable_pull(gpio_id_t id);
bk_err_t gpio_dev_unmap(gpio_id_t id);

typedef struct {
	uint32_t period_cycle, duty_cycle;
} pwm_init_config_t;
typedef pwm_init_config_t pwm_period_duty_config_t;
bk_err_t bk_pwm_driver_init(void);
bk_err_t bk_pwm_init(uint32_t chan, const pwm_init_config_t *cfg);
bk_err_t bk_pwm_start(uint32_t chan);
bk_err_t bk_pwm_stop(uint32_t chan);
bk_err_t bk_pwm_set_period_duty(uint32_t chan, pwm_period_duty_config_t *cfg);

typedef struct {
	const char *name;
} lcd_device_t;
extern const lcd_device_t lcd_device_gc9d01;
void bk_lcd_spi_init(uint8_t id, const lcd_device_t *device, uint8_t reset_pin, uint8_t dc_pin);
void bk_lcd_spi_deinit(uint8_t id, uint8_t reset_pin, uint8_t dc_pin);
void bk_lcd_spi_send_cmd(uint8_t id, uint8_t cmd);
void bk_lcd_spi_send_data(uint8_t id, uint8_t *data, uint32_t len);
bk_err_t bk_lcd_spi_frame_display(uint8_t id, uint8_t *data, uint32_t len);
bk_err_t bk_lcd_spi_wait_display_complete(uint8_t id);

typedef int dma_id_t;
enum { DMA_ID_0 = 0, DMA_ID_MAX = 12 };
enum { DMA_DEV_DTCM = 1 };
bk_err_t bk_dma_driver_init(void);
uint32_t bk_dma_user(dma_id_t id);

enum { PM_POWER_PSRAM_MODULE_NAME_VIDP_LCD, PM_DEV_ID_DISP };
enum { PM_POWER_MODULE_STATE_OFF, PM_POWER_MODULE_STATE_ON };
enum { PM_CPU_FRQ_DEFAULT, PM_CPU_FRQ_480M };
bk_err_t bk_pm_module_vote_psram_ctrl(int module, int state);
bk_err_t bk_pm_module_vote_cpu_freq(int dev, int freq);

struct cli_command {
	const char *name, *help;
	void (*function)(char *buf, int len, int argc, char **argv);
};
int cli_register_commands(const struct cli_command *commands, int n);
