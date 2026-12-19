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

/* Reset reasons from Beken's components/system.h, for the host check. */
#pragma once

typedef enum {
	RESET_SOURCE_POWERON = 0x0,
	RESET_SOURCE_REBOOT = 0x1,
	RESET_SOURCE_WATCHDOG = 0x2,
	RESET_SOURCE_DEEPPS_GPIO = 0x3,
	RESET_SOURCE_DEEPPS_RTC = 0x4,
	RESET_SOURCE_DEEPPS_USB = 0x5,
	RESET_SOURCE_DEEPPS_TOUCH = 0x6,
	RESET_SOURCE_SUPER_DEEP = 0xf,
	RESET_SOURCE_OTA_REBOOT = 0x18,
} RESET_SOURCE_STATUS;
