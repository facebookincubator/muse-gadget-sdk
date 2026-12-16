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

#pragma once

#include <stdbool.h>

/*
 * Low battery: warn at 15 % (the battery icon) and
 * 10 % (a toast), and shut down cleanly at a voltage measured before the
 * board browns out, or where the board trusts its fuel gauge, below a
 * percentage. Only on battery: never with USB power. Pure logic, no
 * IDF, so the host tests run it (tests/test_muse_battery.py).
 */

typedef enum {
    MUSE_BATTERY_LEVEL_OK = 0,
    MUSE_BATTERY_LEVEL_WARN15,     /* <= 15 %: the battery icon turns low */
    MUSE_BATTERY_LEVEL_WARN10,     /* <= 10 %: a "Battery low" toast once */
    MUSE_BATTERY_LEVEL_CRITICAL,   /* at the shutdown cutoff: power off now */
} muse_battery_level_t;

#define MUSE_BATTERY_WARN_PCT 15
#define MUSE_BATTERY_TOAST_PCT 10
/* Back above a warning once the percentage is this much over it (a gauge's
 * reading wobbles by a percent under load). */
#define MUSE_BATTERY_HYSTERESIS_PCT 2
/* Readings in a row at the shutdown cutoff before it shuts down:
 * a speaker or radio burst dips the cell for a moment. At the input task's
 * 2 s readings (10 s while resting) that's 10 to 50 s. */
#define MUSE_BATTERY_SHUTDOWN_READINGS 5
/* A confirmed shutdown by the gauge is called off by a percentage at least
 * this much past its cutoff, not by one back at it (the same wobble). */
#define MUSE_BATTERY_SHUTDOWN_HYSTERESIS_PCT 1

typedef struct {
    int shutdown_mv;          /* 0: no shutdown by voltage (the board's voltage isn't trusted) */
    int shutdown_below_pct;   /* 0: no shutdown by the gauge; else a percentage strictly below this */
} muse_battery_thresholds_t;

typedef struct {
    muse_battery_level_t level;
    int low_readings;   /* consecutive readings at the cutoff */
    bool toasted;       /* the 10 % toast was shown since the last charge */
} muse_battery_policy_t;

/* Whether one reading is at the cutoff: on battery, at or under shutdown_mv,
 * or a percentage from 0 to 100 strictly below shutdown_below_pct. */
bool muse_battery_policy_low(const muse_battery_thresholds_t *t, int pct, int mv, bool usb);
/* Whether one reading keeps a confirmed shutdown (CRITICAL): the same, with
 * shutdown_below_pct raised by MUSE_BATTERY_SHUTDOWN_HYSTERESIS_PCT. */
bool muse_battery_policy_holds(const muse_battery_thresholds_t *t, int pct, int mv, bool usb);

/* One reading: pct -1 = no battery, mv 0 = not measured, usb = external
 * power (charging or not). Returns the level now; a change from the last
 * call is what the caller acts on (icon, toast, shutdown). CRITICAL stays
 * until power comes back, except with shutdown_below_pct: there a reading
 * that no longer holds it (muse_battery_policy_holds) ends it (the power-off
 * that reading cancels needs a whole new run of low readings). */
muse_battery_level_t muse_battery_policy_step(muse_battery_policy_t *p, const muse_battery_thresholds_t *t,
                                              int pct, int mv, bool usb);
