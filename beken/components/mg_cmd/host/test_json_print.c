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
 * cJSON's number printing as the board builds it: the SDK's cJSON with sprintf bounded (mgc_json.c) and the SDK's
 * printf (middleware/driver/uart/printf.c, linked in with --wrap as on the board). Under ASan an overrun of
 * print_number's buffer aborts the run.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"

static int FAILS;

static void check(int ok, const char *what)
{
	printf("%-62s %s\n", what, ok ? "ok" : "FAILED");
	FAILS += !ok;
}

/* cJSON_PrintUnformatted of one number: NULL, or the text compared with want */
static int prints(double d, const char *want)
{
	cJSON *n = cJSON_CreateNumber(d);
	char *s = cJSON_PrintUnformatted(n);
	int ok = want ? s && !strcmp(s, want) : !s;
	if (!ok) {
		printf("    %.17g printed %s, wanted %s\n", d, s ? s : "(null)", want ? want : "(null)");
	}
	cJSON_free(s);
	cJSON_Delete(n);
	return ok;
}

int main(void)
{
	/* the SDK's printf is the one linked in: glibc would print 1.2345678901234567e+115 */
	check(prints(1.2345678901234567e115, "12345678901234560e+99"), "the board's printf: exponents stop at 99");
	check(prints(1.5, "1.5") && prints(42, "42") && prints(123456789012.0, "123456789012") &&
		      prints(3.141592653589793, "3.1415926535897931") && prints(-0.0001234567890123456, "-0.0001234567890123456"),
	      "ordinary numbers print as before");
	check(prints(-1.2345678901234567e101, "-123.4567890123455953e+99"), "25 characters still fit");
	check(prints(-1.0000000000012345e110, NULL) && prints(-1.065358810976689e110, NULL) &&
		      prints(2.5377858837959968e110, NULL),
	      "32 and 34 characters: the print fails, nothing overruns");
	check(prints(-1.7976931348623157e308, NULL), "past the printf's integer part: the print fails");

	/* a Muse params object with one such number, re-printed as the command glue does */
	cJSON *p = cJSON_Parse("{\"path\":\"/a\",\"n\":-1.0000000000012345e110}");
	char *s = p ? cJSON_PrintUnformatted(p) : NULL;
	check(p && !s, "params with an unprintable number: no copy");
	cJSON_free(s);
	cJSON_Delete(p);
	p = cJSON_Parse("{\"path\":\"/a\",\"n\":1.5}");
	s = p ? cJSON_PrintUnformatted(p) : NULL;
	check(s && !strcmp(s, "{\"path\":\"/a\",\"n\":1.5}"), "params with ordinary numbers: copied whole");
	cJSON_free(s);
	cJSON_Delete(p);

	/* every exponent, both signs: a print fails or fits the buffer */
	uint64_t x = 88172645463325252ull;
	int bad = 0, printed = 0;
	for (int i = 0; i < 200000; i++) {
		x ^= x << 13;
		x ^= x >> 7;
		x ^= x << 17;
		if (((x >> 52) & 0x7ff) == 0x7ff) {
			continue;
		}
		double d;
		memcpy(&d, &x, sizeof(d));
		cJSON *n = cJSON_CreateNumber(d);
		char *t = cJSON_PrintUnformatted(n);
		if (t) {
			printed++;
			bad += strlen(t) > 25;
			cJSON_free(t);
		}
		cJSON_Delete(n);
	}
	printf("    %d of the random numbers printed\n", printed);
	check(!bad && printed > 50000, "random doubles: each print fails or fits 25 characters");

	printf(FAILS ? "FAIL %d\n" : "PASS cJSON numbers with the board's printf\n", FAILS);
	return FAILS != 0;
}
