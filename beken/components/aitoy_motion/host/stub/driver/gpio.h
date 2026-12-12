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

/* The GPIO names and calls aitoy_power.c uses. */
#pragma once

#include <stdint.h>

#include <os/os.h>

typedef int gpio_id_t;
typedef enum { GPIO_INT_TYPE_RISING_EDGE = 2, GPIO_INT_TYPE_FALLING_EDGE = 3 } gpio_int_type_t;
#define GPIO_0 0
#define GPIO_1 1
#define GPIO_9 9
#define GPIO_12 12
#define GPIO_50 50
#define GPIO_51 51
#define GPIO_52 52
int bk_gpio_get_input(gpio_id_t id);
bk_err_t bk_gpio_register_wakeup_source(gpio_id_t id, gpio_int_type_t type);
