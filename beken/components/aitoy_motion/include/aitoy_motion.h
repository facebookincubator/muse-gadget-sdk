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
 * The AI Toy's (AIT1) vibration motor, accelerometer, status LEDs and power off (docs/motion.md).
 *
 * Board parts:
 *   motor   P9 (PWM0 channel 3) -> R51 1K -> Q2 MMBT3904; the 10 mm coin motor on CN10 runs from LDO_3V3
 *           through R46 15R, D8 across it
 *   accel   SC7A20H on I2C0: P20 SCL, P21 SDA, INT1 on P48 (P42/P43 are the camera's bus)
 *   LEDs    P40 -> R63 1K -> LED3 red; P41 -> R64 330R -> LED4 green; high = on
 *   power   S2 (KEY2) on P12 and 5V_DET on P51 wake it from a power off; bench builds the AON RTC too
 */
#ifndef AITOY_MOTION_H
#define AITOY_MOTION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Starts the motor, the accelerometer, the LEDs and their task and console words (mg_app.c, after the eyes,
 * keys and audio; not in SAFE mode). */
void aitoy_motion_start(void);
/* Registers sensors.read with the Muse command table (mg_cmd); after mg_app_start's BLE start. */
void aitoy_motion_cmd_start(void);

/* ---- sensors.read ------------------------------------------------------------
 * The accelerometer's readings as the payload object of a sensors.read result (esp32/AGENTS.md "Adding a
 * command"; readings as {value, unit, age_s} like sensecap_sensors.c), e.g.
 *   {"orientation":{"value":"upright","unit":"pose","age_s":0},"tilt":{"value":4,"unit":"deg","age_s":0},
 *    "lean_right":{...deg},"lean_back":{...deg},"accel_x":{"value":-0.02,"unit":"g","age_s":0},"accel_y":...,
 *    "accel_z":...,"motion":{"value":"still","unit":"state","age_s":0},"still_for":{"value":42,"unit":"s",...},
 *    "double_taps":{"value":3,"unit":"count",...},"shakes":{...},"raises":{...}}
 * It reads the sensor first when the last reading is over 1 s old (a few ms on I2C; any task, not an ISR).
 * Returns false (buf holds the nulls) when the sensor never answered: the caller sends error no_readings.
 * The caller wraps it: {"ok":true,"payload":<buf>}. 640 bytes is enough. */
bool aitoy_motion_sensors_json(char *buf, size_t n);

/* ---- LEDs ----------------------------------------------------------------------
 * The red LED is the privacy light: solid while the mic or the camera is live, over everything else; no
 * release-build word forces it. aitoy_leds_privacy is the camera's (or any capture's other than the mic);
 * aitoy_leds_mic is the mic dot's (mg_bk_board.c). Either on lights it. Any task. */
void aitoy_leds_privacy(bool on);
void aitoy_leds_mic(bool on);
/* The mic or the camera is live: what the privacy light shows. Any task. */
bool aitoy_leds_privacy_on(void);

/* ---- haptics -------------------------------------------------------------------
 * The setup confirm's cue: one tap when the physical confirmation registers (under haptics_enabled and the
 * haptics core's rules). The talk-threshold buzz comes from mg_voice.c (mg_vibrate). */
void aitoy_haptics_setup_cue(void);
/* Any hardware key stops a vibration test that plays (true: it did, and the key is spent on it). */
bool aitoy_haptics_key(void);

/* ---- power off -----------------------------------------------------------------
 * Power off (S1 + S3 held 3 s, the power.off word, the app's power_off): the eyes shut at once, the phone is
 * let go, then deep sleep. It wakes (a fresh boot) on S2 (KEY2, P12) or a USB plug-in (5V_DET rising; plugged in
 * already: unplug and plug in again) and, in bench builds only, on the RTC after wake_s (0: the default). Returns
 * at once (the motion task does it). */
void aitoy_power_off(uint32_t wake_s);
/* ap_main.c, first thing: the boot power_off restarts into (the reset reason RESET_SOURCE_FORCE_DEEPSLEEP, as
 * the SDK's power-off does). True: call aitoy_power_sleep_now() after bk_init() and nothing else. */
bool aitoy_power_off_boot(void);
/* Never returns: arms the wake sources and enters deep sleep from a clean boot. */
void aitoy_power_sleep_now(void);

#ifdef __cplusplus
}
#endif

#endif
