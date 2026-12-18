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
 * compiles out; its events come through input_cb). Code that takes sw0 as
 * given (src/mg_poweroff.c, built only on a board with it) gets a spec and
 * the pin calls, which the test that builds it defines (test_poweroff). */

#ifndef HOST_SHIM_GPIO_H_
#define HOST_SHIM_GPIO_H_

#include <stdint.h>

#define DT_ALIAS(alias)                alias
#define DT_NODE_EXISTS(id)             0
#define DT_PARENT(id)                  id
#define DT_NODE_HAS_COMPAT(id, compat) 0

typedef uint32_t gpio_flags_t;

struct gpio_dt_spec {
	uint8_t pin;
};

#define GPIO_DT_SPEC_GET(node, prop) {.pin = 0}

/* Only told apart here. */
#define GPIO_INPUT            (1u << 16)
#define GPIO_INT_EDGE_BOTH    (1u << 24)
#define GPIO_INT_LEVEL_ACTIVE (1u << 25)

int gpio_pin_get_dt(const struct gpio_dt_spec *spec);
int gpio_pin_configure_dt(const struct gpio_dt_spec *spec, gpio_flags_t flags);
int gpio_pin_interrupt_configure_dt(const struct gpio_dt_spec *spec, gpio_flags_t flags);

#endif
