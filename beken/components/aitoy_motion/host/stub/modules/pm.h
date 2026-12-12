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

/* The SDK's sleep modes and AON RTC wake as aitoy_power.c uses them. */
#pragma once

#include <stdint.h>

#include <os/os.h>

typedef enum { PM_MODE_DEEP_SLEEP = 2, PM_MODE_FORCE_DEEP_SLEEP = 3 } pm_sleep_mode_e;
typedef int pm_wakeup_source_e;
typedef struct {
	uint32_t period_tick, period_cnt;
	bk_err_t (*callback)(pm_sleep_mode_e mode, pm_wakeup_source_e src, void *param);
	void *param_p;
} pm_ap_rtc_info_t;
bk_err_t bk_pm_ap_rtc_regsiter_wakeup(pm_sleep_mode_e mode, pm_ap_rtc_info_t *info);
bk_err_t bk_pm_ap_sleep_mode_set(pm_sleep_mode_e mode);
