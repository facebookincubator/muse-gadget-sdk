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

/* Host shim: no devicetree; sw0 is a gpio-keys key whose level the test
 * sets (host_sw0_level: 1 down, 0 up; host_sw0_rc: a failed read), and led0 an output whose writes the
 * test sees (host_led_level) and can fail (host_led_rc), and during which
 * it can act (host_led_writing: what happens while a write is under way,
 * before the LED shows it); built with
 * HOST_NO_LED0, the board has no led0, with HOST_LED0_DISABLED its led0 is
 * disabled (host_led_writes counts every write), with HOST_LED0_PWM its led0
 * is a PWM channel (pwm.h: the same host_led_* hooks), with HOST_SW0_PARENT_DISABLED
 * sw0's gpio-keys parent is disabled, with HOST_SW0_DISABLED sw0 itself
 * is (its parent enabled), and with HOST_SW0_SIBLING sw0's gpio-keys node
 * has fifteen more keys coded otherwise (key_1 .. key_15, never read) and
 * then a second enabled key coded ENTER, its 17th (sw0_sib: host_sib_level,
 * its own edge callback host_sib_callback); the board's update key is a pin of its
 * own (HOST_PIN_UPDATE: host_update_level, host_update_callback). Each
 * node's spec carries its own pin.
 * Only mg_button.c, mg_led.c and mg_poweroff.c include it. */

#ifndef HOST_SHIM_GPIO_H_
#define HOST_SHIM_GPIO_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DT_ALIAS(alias)                 alias
#define HOST_DT_CAT(a, b)               HOST_DT_CAT2(a, b)
#define HOST_DT_CAT2(a, b)              a##b
#define DT_NODE_EXISTS(id)              HOST_DT_CAT(HOST_DT_EXISTS_, id)
#define HOST_DT_EXISTS_sw0              1
#if defined(HOST_NO_LED0)
#define HOST_DT_EXISTS_led0             0
#else
#define HOST_DT_EXISTS_led0             1
#endif
#if defined(HOST_NO_LED0) || defined(HOST_LED0_DISABLED)
#define HOST_DT_OKAY_led0               0
#else
#define HOST_DT_OKAY_led0               1
#endif
#define DT_PARENT(id)                   HOST_DT_CAT(id, _parent)
#define HOST_DT_CAT3(a, b, c)           HOST_DT_CAT3_(a, b, c)
#define HOST_DT_CAT3_(a, b, c)          a##b##c
#define DT_PROP(id, prop)               HOST_DT_CAT3(HOST_DT_PROP_, id, _##prop)
/* sw0's gpio-keys node's enabled keys, and each one's code. */
#define DT_FOREACH_CHILD_STATUS_OKAY(id, fn) HOST_DT_CAT(HOST_DT_CHILDREN_, id)(fn)
#if defined(HOST_SW0_DISABLED)
#define HOST_DT_CHILDREN_sw0_parent(fn)
#elif defined(HOST_SW0_SIBLING)
#define HOST_DT_CHILDREN_sw0_parent(fn)                                                            \
	fn(sw0) fn(key_1) fn(key_2) fn(key_3) fn(key_4) fn(key_5) fn(key_6) fn(key_7) fn(key_8)    \
		fn(key_9) fn(key_10) fn(key_11) fn(key_12) fn(key_13) fn(key_14) fn(key_15)        \
			fn(sw0_sib)
#else
#define HOST_DT_CHILDREN_sw0_parent(fn) fn(sw0)
#endif
#define HOST_DT_PROP_sw0_zephyr_code     INPUT_KEY_ENTER
#define HOST_DT_PROP_sw0_sib_zephyr_code INPUT_KEY_ENTER
#define HOST_DT_PROP_key_1_zephyr_code   INPUT_KEY_VOLUMEUP
#define HOST_DT_PROP_key_2_zephyr_code   INPUT_KEY_VOLUMEUP
#define HOST_DT_PROP_key_3_zephyr_code   INPUT_KEY_VOLUMEUP
#define HOST_DT_PROP_key_4_zephyr_code   INPUT_KEY_VOLUMEUP
#define HOST_DT_PROP_key_5_zephyr_code   INPUT_KEY_VOLUMEUP
#define HOST_DT_PROP_key_6_zephyr_code   INPUT_KEY_VOLUMEUP
#define HOST_DT_PROP_key_7_zephyr_code   INPUT_KEY_VOLUMEUP
#define HOST_DT_PROP_key_8_zephyr_code   INPUT_KEY_VOLUMEUP
#define HOST_DT_PROP_key_9_zephyr_code   INPUT_KEY_VOLUMEUP
#define HOST_DT_PROP_key_10_zephyr_code  INPUT_KEY_VOLUMEUP
#define HOST_DT_PROP_key_11_zephyr_code  INPUT_KEY_VOLUMEUP
#define HOST_DT_PROP_key_12_zephyr_code  INPUT_KEY_VOLUMEUP
#define HOST_DT_PROP_key_13_zephyr_code  INPUT_KEY_VOLUMEUP
#define HOST_DT_PROP_key_14_zephyr_code  INPUT_KEY_VOLUMEUP
#define HOST_DT_PROP_key_15_zephyr_code  INPUT_KEY_VOLUMEUP
#define DT_NODE_HAS_COMPAT(id, compat)  1
#define DT_NODE_HAS_PROP(id, prop)      HOST_DT_CAT3(HOST_DT_HAS_, id, _##prop)
#if defined(HOST_LED0_PWM)
#define HOST_DT_HAS_led0_gpios          0
#define HOST_DT_HAS_led0_pwms           1
#else
#define HOST_DT_HAS_led0_gpios          1
#define HOST_DT_HAS_led0_pwms           0
#endif
#define DT_NODE_HAS_STATUS(id, status)  HOST_DT_CAT(HOST_DT_OKAY_, id)
#if defined(HOST_SW0_PARENT_DISABLED)
#define HOST_DT_OKAY_sw0_parent         0
#else
#define HOST_DT_OKAY_sw0_parent         1
#endif
#if defined(HOST_SW0_DISABLED)
#define HOST_DT_OKAY_sw0                0
#else
#define HOST_DT_OKAY_sw0                1
#endif
#define GPIO_DT_SPEC_GET(id, prop)      {HOST_DT_CAT(HOST_DT_PIN_, id)}
#define HOST_DT_PIN_sw0                 0
#define HOST_DT_PIN_sw0_sib             1
/* The other keys' pins: never read, nothing adds a callback to them. */
#define HOST_DT_PIN_key_1               10
#define HOST_DT_PIN_key_2               11
#define HOST_DT_PIN_key_3               12
#define HOST_DT_PIN_key_4               13
#define HOST_DT_PIN_key_5               14
#define HOST_DT_PIN_key_6               15
#define HOST_DT_PIN_key_7               16
#define HOST_DT_PIN_key_8               17
#define HOST_DT_PIN_key_9               18
#define HOST_DT_PIN_key_10              19
#define HOST_DT_PIN_key_11              20
#define HOST_DT_PIN_key_12              21
#define HOST_DT_PIN_key_13              22
#define HOST_DT_PIN_key_14              23
#define HOST_DT_PIN_key_15              24
#define HOST_PIN_LED                    2
#define HOST_PIN_UPDATE                 3
#if !defined(HOST_LED0_PWM)
#define HOST_DT_PIN_led0                HOST_PIN_LED /* a PWM led0 has no gpios: naming them fails */
#endif
#define GPIO_INPUT                      1
#define GPIO_OUTPUT_INACTIVE            2
#define GPIO_INT_LEVEL_ACTIVE           3
#define GPIO_INT_EDGE_BOTH              4

struct gpio_dt_spec {
	uint8_t pin;
};

struct device;
struct gpio_callback;
typedef uint32_t gpio_port_pins_t;
typedef void (*gpio_callback_handler_t)(const struct device *port, struct gpio_callback *cb,
					gpio_port_pins_t pins);
struct gpio_callback {
	gpio_callback_handler_t handler;
	gpio_port_pins_t pin_mask;
};

extern int host_sw0_level, host_sw0_rc, host_sib_level, host_update_level;
/* Each configure and read of sw0's pin. */
extern int host_sw0_configures, host_sw0_reads;
/* The callbacks on sw0's, sw0_sib's and the update key's edges (the only
 * pins anything adds one to), which the test runs when it changes the pin. */
extern struct gpio_callback *host_sw0_callback, *host_sib_callback, *host_update_callback;

static inline void gpio_init_callback(struct gpio_callback *cb, gpio_callback_handler_t handler,
				      gpio_port_pins_t pin_mask)
{
	cb->handler = handler;
	cb->pin_mask = pin_mask;
}

static inline int gpio_add_callback_dt(const struct gpio_dt_spec *spec, struct gpio_callback *cb)
{
	if (spec->pin == HOST_DT_PIN_sw0_sib) {
		host_sib_callback = cb;
	} else if (spec->pin == HOST_PIN_UPDATE) {
		host_update_callback = cb;
	} else {
		host_sw0_callback = cb;
	}
	return 0;
}
extern int host_led_level, host_led_rc, host_led_writes;
extern void (*host_led_writing)(int value);

static inline bool gpio_is_ready_dt(const struct gpio_dt_spec *spec)
{
	(void)spec;
	return true;
}

static inline int gpio_pin_get_dt(const struct gpio_dt_spec *spec)
{
	if (spec->pin == HOST_DT_PIN_sw0_sib) {
		return host_sib_level;
	}
	if (spec->pin == HOST_PIN_UPDATE) {
		return host_update_level;
	}
	host_sw0_reads++;
	return host_sw0_rc ? host_sw0_rc : host_sw0_level;
}

static inline int gpio_pin_set_dt(const struct gpio_dt_spec *spec, int value)
{
	(void)spec;
	host_led_writes++;
	if (host_led_writing) {
		host_led_writing(value);
	}
	if (host_led_rc == 0) {
		host_led_level = value;
	}
	return host_led_rc;
}

/* sw0's interrupt as last configured (src/mg_poweroff.c's wake). */
extern int host_sw0_interrupt;

static inline int gpio_pin_interrupt_configure_dt(const struct gpio_dt_spec *spec, int flags)
{
	if (spec->pin == HOST_DT_PIN_sw0) {
		host_sw0_interrupt = flags;
	}
	return 0;
}

static inline int gpio_pin_configure_dt(const struct gpio_dt_spec *spec, int flags)
{
	(void)flags;
	host_sw0_configures += spec->pin == HOST_DT_PIN_sw0;
	host_led_writes += spec->pin == HOST_PIN_LED;
	return 0;
}

#endif
