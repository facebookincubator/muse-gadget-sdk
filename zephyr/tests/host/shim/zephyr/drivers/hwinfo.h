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

/* Host shim of Zephyr's hwinfo: the reset-cause flags (Zephyr's values, as
 * src/mg_reset_hold.h gives them to host builds) and the call a power off
 * makes, which the test that builds src/mg_poweroff.c defines
 * (test_poweroff). */

#ifndef HOST_SHIM_HWINFO_H_
#define HOST_SHIM_HWINFO_H_

#ifndef RESET_PIN
#define RESET_PIN            (1u << 0)
#define RESET_SOFTWARE       (1u << 1)
#define RESET_BROWNOUT       (1u << 2)
#define RESET_POR            (1u << 3)
#define RESET_WATCHDOG       (1u << 4)
#define RESET_DEBUG          (1u << 5)
#define RESET_LOW_POWER_WAKE (1u << 7)
#define RESET_CPU_LOCKUP     (1u << 8)
#endif

int hwinfo_clear_reset_cause(void);

#endif
