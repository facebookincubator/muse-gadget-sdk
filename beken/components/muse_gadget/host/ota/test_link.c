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

/* test_link.c: the update's connection-interval decisions (mg_bk_link.c) through the sequences the stack can give. */
#include <stdio.h>
#include <string.h>

#include "mg_bk_link.h"

static int fails, checks;
#define CHECK(c, ...)                                               \
	do {                                                        \
		checks++;                                           \
		if (!(c)) {                                         \
			fails++;                                    \
			printf("FAIL %s:%d: ", __FILE__, __LINE__); \
			printf(__VA_ARGS__);                        \
			printf("\n");                               \
		}                                                   \
	} while (0)

static mg_link_params_t P(uint16_t i, uint16_t l, uint16_t t)
{
	mg_link_params_t p = {i, l, t};
	return p;
}

static bool req_is(const mg_link_req_t *r, uint16_t mn, uint16_t mx)
{
	return r->min_int == mn && r->max_int == mx;
}

int main(void)
{
	mg_link_fast_t f;
	mg_link_req_t r;
	mg_link_params_t cur;

	/* no answer at all (the timer answers refused twice): the update runs at the link's own, nothing to give back */
	memset(&f, 0, sizeof(f));
	cur = P(24, 0, 500);
	CHECK(mg_link_fast_begin(&f, &cur, &r), "silent: ask");
	CHECK(mg_link_fast_answer(&f, true, &cur, &r) && req_is(&r, 12, 12), "silent: 15 ms after the timeout");
	CHECK(!mg_link_fast_answer(&f, true, &cur, &r) && f.state == MG_FAST_NONE, "silent: given up");
	CHECK(!mg_link_fast_answer(&f, false, &cur, &r), "silent: later updates ignored");
	CHECK(!mg_link_fast_end(&f, &cur, &r), "silent: nothing to give back");

	/* out-of-range parameters (an unset or corrupt value): treated as unknown */
	memset(&f, 0, sizeof(f));
	cur = P(65521, 65535, 0);
	CHECK(!mg_link_valid(&cur), "garbage: invalid");
	CHECK(mg_link_fast_begin(&f, &cur, &r) && req_is(&r, 6, 12), "garbage: asks anyway");

	/* every give-back is Apple-shaped, for every start an Apple central can pick (an interval up to 1.5 s) */
	unsigned bad = 0, n = 0;
	for (uint16_t i = 13; i <= 1200; i += 7) {
		for (uint16_t l = 0; l <= 30; l += 3) {
			for (uint16_t t = 10; t <= 3200; t += 97) {
				memset(&f, 0, sizeof(f));
				cur = P(i, l, t);
				if (!mg_link_valid(&cur) || !mg_link_fast_begin(&f, &cur, &r)) {
					continue;
				}
				mg_link_req_t r2;
				mg_link_fast_answer(&f, true, &cur, &r2);
				bad += !mg_link_apple_ok(&r2);
				mg_link_params_t fastp = P(12, 0, r2.timeout);
				mg_link_fast_answer(&f, false, &fastp, &r2);
				if (mg_link_fast_end(&f, &fastp, &r2)) {
					n++;
					bad += !mg_link_apple_ok(&r2) || r2.min_int != i;
				}
			}
		}
	}
	CHECK(!bad && n > 1000, "%u of %u requests not Apple-shaped", bad, n);
	printf("link: %u link starts, each 15 ms ask and give-back Apple-shaped\n", n);

	printf("%s: %d checks, %d failed\n", fails ? "FAIL link" : "PASS link", checks, fails);
	return fails ? 1 : 0;
}
