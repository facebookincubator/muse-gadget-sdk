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

/* Shared between the aitoy_motion files (not an API). */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <components/log.h>

#include "aitoy_motion.h"
#include "aitoy_motion_core.h"

#define AM_TAG "motion"
/* Console replies and events: through the logger (the AP shell prints nothing from bk_printf). */
#define SAY(...) BK_LOGI(AM_TAG, __VA_ARGS__)

uint32_t mg_now_ms(void);           /* mg_bk_ble.c: the AON RTC in ms */
void aitoy_motion_kick(void);       /* wake the motion task now (any task or ISR) */

/* ---- haptics (aitoy_haptics.c) ---- */
int aitoy_haptics_init(void);
/* On the motion task: a pattern's step that's due, the link and gate checks. Returns ms until the next. */
uint32_t aitoy_haptics_service(uint32_t now);
/* The vib words: one answer line. */
void aitoy_haptics_console(const char *line, char *out, size_t n);
/* Everything stops and the motor goes off (power off). */
void aitoy_haptics_all_off(void);

/* ---- accelerometer (aitoy_gsensor.c) ---- */
enum { GS_TAP2 = 1, GS_ACT = 2 };
int gs_init(void (*isr)(void));
bool gs_read(am_vec_t *g);          /* the sensor's own axes, g */
unsigned gs_events(void);           /* reads (and so clears) the latched click and motion sources: GS_* bits */
bool gs_int_active(void);           /* G_INT1 is asserted (low) */
void gs_set_tap(uint8_t ths);       /* the double-tap threshold, 1/32 g at +-4 g */
uint8_t gs_tap(void);
void gs_power_down(void);
int gs_regs(char *out, size_t n);   /* the configuration registers, for motion regs */

/* ---- LEDs (aitoy_leds.c) ---- */
void aitoy_leds_init(void);
uint32_t aitoy_leds_service(uint32_t now);  /* ms until the next change or input check */
void aitoy_leds_status(char *out, size_t n);
#if CONFIG_MG_AUTOMATION
void aitoy_leds_force(int red, int green);  /* -1 automatic, 0 off, 1 on (bench builds only) */
#endif
void aitoy_leds_off(void);                  /* power off: dark from now on, but for the privacy light */

/* ---- sensors.read (aitoy_motion_cmd.c): the motion task reads and answers, the mg worker never waits ---- */
int aitoy_motion_read_later(uint32_t call);     /* 0 queued, -1 one already waits, -2 no motion task */
void aitoy_motion_read_answer(uint32_t call);   /* on the motion task */

/* ---- power (aitoy_power.c) ---- */
void aitoy_power_service(void);             /* on the motion task: a power off that was asked for */
