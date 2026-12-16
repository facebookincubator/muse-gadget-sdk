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
 * test_safe_key: key-entered SAFE mode at boot (mg_bk_safe_key.c): S3 held 2 s
 * on a power-on enters SAFE, releasing at 1 s boots normally, key up boots
 * normally after one sample with no delay, and a deep-sleep wake never enters
 * SAFE even with the key down.
 */
#include <stdio.h>

#include <components/system.h>

#include "mg_bk_safe_key.h"

static int fails, checks;
#define CHECK(c, what)                                                     \
	do {                                                               \
		checks++;                                                  \
		if (!(c)) {                                                \
			fails++;                                           \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, what); \
		}                                                          \
	} while (0)

typedef struct {
	uint32_t now;
	uint32_t down_until;   /* key is down while now < down_until (0 = always up) */
	bool always_down;
	int samples;
	int sleeps;
	uint32_t slept_ms;
} fake_t;

static bool fake_down(void *ctx)
{
	fake_t *f = ctx;
	f->samples++;
	return f->always_down || f->now < f->down_until;
}

static uint32_t fake_now(void *ctx)
{
	return ((fake_t *)ctx)->now;
}

static void fake_sleep(void *ctx, uint32_t ms)
{
	fake_t *f = ctx;
	f->sleeps++;
	f->slept_ms += ms;
	f->now += ms;
}

static const mg_safe_key_ops_t ops = {
	.is_down = fake_down,
	.now_ms = fake_now,
	.sleep_ms = fake_sleep,
};

int main(void)
{
	/* Key held down for 2 s on a power-on -> SAFE */
	fake_t f = {.always_down = true};
	CHECK(mg_bk_safe_key_check(RESET_SOURCE_POWERON, &ops, &f), "held 2 s on power-on enters SAFE");
	CHECK(f.slept_ms == MG_SAFE_KEY_HOLD_MS && f.sleeps == (int)(MG_SAFE_KEY_HOLD_MS / MG_SAFE_KEY_POLL_MS),
	      "sampled every 10 ms through 2 s");

	/* Key released at 1 s on a power-on -> normal boot */
	f = (fake_t){.down_until = 1000};
	CHECK(!mg_bk_safe_key_check(RESET_SOURCE_POWERON, &ops, &f), "released at 1 s boots normally");
	CHECK(f.slept_ms == 1000, "stopped sampling once released at 1 s");

	/* Key up at the first sample -> normal boot with one sample and no delay */
	f = (fake_t){0};
	CHECK(!mg_bk_safe_key_check(RESET_SOURCE_POWERON, &ops, &f), "key up boots normally");
	CHECK(f.samples == 1 && f.sleeps == 0 && f.slept_ms == 0, "key up costs one sample and no delay");

	/* Deep-sleep wake with the key down -> normal boot, no samples or delay */
	static const uint32_t wakes[] = {
		RESET_SOURCE_DEEPPS_GPIO,
		RESET_SOURCE_DEEPPS_RTC,
		RESET_SOURCE_DEEPPS_USB,
		RESET_SOURCE_DEEPPS_TOUCH,
		RESET_SOURCE_SUPER_DEEP,
	};
	for (size_t i = 0; i < sizeof(wakes) / sizeof(wakes[0]); i++) {
		f = (fake_t){.always_down = true};
		CHECK(!mg_bk_safe_key_check(wakes[i], &ops, &f), "deep-sleep wake with key down boots normally");
		CHECK(f.samples == 0 && f.sleeps == 0, "deep-sleep wake skips sampling");
	}

	printf("%s safe key: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
