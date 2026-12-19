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

/* The PWM calls aitoy_haptics.c drives the motor with. */
#pragma once

#include <stdint.h>

#include <os/os.h>

typedef struct {
	uint32_t period_cycle, duty_cycle;
} pwm_init_config_t;
typedef struct {
	uint32_t period_cycle, duty_cycle;
} pwm_period_duty_config_t;
bk_err_t bk_pwm_driver_init(void);
bk_err_t bk_pwm_init(int chan, pwm_init_config_t *c);
bk_err_t bk_pwm_set_period_duty(int chan, pwm_period_duty_config_t *c);
bk_err_t bk_pwm_start(int chan);
