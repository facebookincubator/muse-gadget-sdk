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
 * AI Toy (AIT1) application core (AP): bring the board up, then hand over to
 * the Muse Gadget layer (components/muse_gadget).
 */
#include "bk_private/bk_init.h"
#include <components/system.h>
#include <os/os.h>
#include <driver/gpio.h>
#include "gpio_driver.h"
#include <media_service.h>

#include "aitoy_motion.h"
#include "mg_app.h"

#define TAG "ap_main"

#ifndef CONFIG_LDO3V3_CTRL_GPIO
#define CONFIG_LDO3V3_CTRL_GPIO GPIO_52
#endif

/* LDO_3V3 (P52) powers both eye panels, the SD NAND, NFC and the motor. */
static void ldo3v3_on(void)
{
	gpio_dev_unmap(CONFIG_LDO3V3_CTRL_GPIO);
	bk_gpio_disable_pull(CONFIG_LDO3V3_CTRL_GPIO);
	bk_gpio_enable_output(CONFIG_LDO3V3_CTRL_GPIO);
	bk_gpio_set_output_high(CONFIG_LDO3V3_CTRL_GPIO);
}

int main(void)
{
	if (aitoy_power_off_boot()) {
		/* the restart a power off makes (aitoy_power.c): nothing else starts; deep sleep until S2, USB or the
		 * bench RTC */
		bk_init();
		aitoy_power_sleep_now();
	}
	bk_init();
	media_service_init();
	ldo3v3_on();
	mg_app_start();
	return 0;
}
