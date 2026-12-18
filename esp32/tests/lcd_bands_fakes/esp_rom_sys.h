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

/* Host fake for tests/test_lcd_bands_recovery.py: a busy wait on the harness's clock. */
#pragma once
#include <stdint.h>

extern int64_t fake_now_us;
void fake_after_wait(void);   /* (the harness's: TE's edges up to the new time) */
static inline void esp_rom_delay_us(uint32_t us)
{
    fake_now_us += us;
    fake_after_wait();
}
