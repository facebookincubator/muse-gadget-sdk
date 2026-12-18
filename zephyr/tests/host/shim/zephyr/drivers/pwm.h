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

/* Host shim: led0 as a PWM channel (HOST_LED0_PWM, gpio.h): a write at the
 * full period is on, 0 off, through the same hooks as a GPIO led0's
 * (host_led_level, host_led_rc, host_led_writing, host_led_writes). */

#ifndef HOST_SHIM_PWM_H_
#define HOST_SHIM_PWM_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/drivers/gpio.h>

#define HOST_PWM_PERIOD 1000000U

struct pwm_dt_spec {
	uint32_t period;
};

#define PWM_DT_SPEC_GET(id) {HOST_PWM_PERIOD}

static inline bool pwm_is_ready_dt(const struct pwm_dt_spec *spec)
{
	(void)spec;
	return true;
}

static inline int pwm_set_pulse_dt(const struct pwm_dt_spec *spec, uint32_t pulse)
{
	int value = pulse != 0;

	host_led_writes++;
	if (host_led_writing) {
		host_led_writing(value);
	}
	if (host_led_rc == 0) {
		host_led_level = pulse == spec->period ? 1 : 0;
	}
	return host_led_rc;
}

#endif
