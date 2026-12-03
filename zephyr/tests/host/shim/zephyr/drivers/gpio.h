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

/* Host shim: no devicetree, so a board without sw0 (the button's GPIO code
 * compiles out; its events come through input_cb), or with HOST_SW0 a board
 * whose sw0 pin a test sets (host_sw0_level) and that counts every
 * reconfiguration (host_sw0_configures). */

#ifndef HOST_SHIM_GPIO_H_
#define HOST_SHIM_GPIO_H_

#include <stdbool.h>

#define DT_ALIAS(alias) alias

#if defined(HOST_SW0)
#define DT_NODE_EXISTS(id)             1
#define DT_PARENT(id)                  id
#define DT_NODE_HAS_COMPAT(id, compat) 1
#define GPIO_INPUT                     1

struct gpio_dt_spec {
	int pin;
};
#define GPIO_DT_SPEC_GET(id, prop) {0}

extern int host_sw0_level; /* gpio_pin_get_dt(): 1 down, 0 up, < 0 an error */
extern int host_sw0_configures;

static inline bool gpio_is_ready_dt(const struct gpio_dt_spec *spec)
{
	(void)spec;
	return true;
}

static inline int gpio_pin_get_dt(const struct gpio_dt_spec *spec)
{
	(void)spec;
	return host_sw0_level;
}

static inline int gpio_pin_configure_dt(const struct gpio_dt_spec *spec, int flags)
{
	(void)spec;
	(void)flags;
	host_sw0_configures++;
	return 0;
}
#else
#define DT_NODE_EXISTS(id) 0
#endif

#endif
