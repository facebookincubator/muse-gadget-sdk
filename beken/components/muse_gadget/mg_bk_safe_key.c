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

/* mg_bk_safe_key.c: see mg_bk_safe_key.h. */
#include <components/system.h>

#include "mg_bk_safe_key.h"

bool mg_bk_deep_sleep_wake(uint32_t reset_reason)
{
	return reset_reason == RESET_SOURCE_DEEPPS_GPIO || reset_reason == RESET_SOURCE_DEEPPS_RTC ||
	       reset_reason == RESET_SOURCE_DEEPPS_USB || reset_reason == RESET_SOURCE_DEEPPS_TOUCH ||
	       reset_reason == RESET_SOURCE_SUPER_DEEP;
}

bool mg_bk_safe_key_check(uint32_t reset_reason, const mg_safe_key_ops_t *ops, void *ctx)
{
	if (mg_bk_deep_sleep_wake(reset_reason) || !ops || !ops->is_down || !ops->now_ms || !ops->sleep_ms) {
		return false;
	}
	if (!ops->is_down(ctx)) {
		return false;
	}
	uint32_t start = ops->now_ms(ctx);
	for (;;) {
		ops->sleep_ms(ctx, MG_SAFE_KEY_POLL_MS);
		if (!ops->is_down(ctx)) {
			return false;
		}
		if (ops->now_ms(ctx) - start >= MG_SAFE_KEY_HOLD_MS) {
			return true;
		}
	}
}
