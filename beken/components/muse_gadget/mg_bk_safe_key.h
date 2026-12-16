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
 * Key-entered SAFE mode at boot: holding S3 (KEY3, GPIO 8) for 2 s on a cold
 * start or reset enters SAFE mode (BLE and the console only). A wake from deep
 * sleep never checks the key, and a key that is up at the first sample returns
 * at once with no delay. Kept apart from the GPIO and RTOS calls so host tests
 * can drive it (host/safe_key/test_safe_key.c).
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MG_SAFE_KEY_HOLD_MS 2000u
#define MG_SAFE_KEY_POLL_MS 10u

typedef struct {
	bool (*is_down)(void *ctx);      /* true while the SAFE key is pressed */
	uint32_t (*now_ms)(void *ctx);   /* monotonic clock, ms */
	void (*sleep_ms)(void *ctx, uint32_t ms);
} mg_safe_key_ops_t;

/* True when the reset reason is a wake from deep sleep (never enters key SAFE). */
bool mg_bk_deep_sleep_wake(uint32_t reset_reason);

/* Samples the SAFE key at boot: true once held through MG_SAFE_KEY_HOLD_MS. */
bool mg_bk_safe_key_check(uint32_t reset_reason, const mg_safe_key_ops_t *ops, void *ctx);

#ifdef __cplusplus
}
#endif
