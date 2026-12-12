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
 * test_line: the wired console's line put back together from the AP shell's argv (mg_bk_line.c), as the shell
 * splits it (bk_cli's handle_input: quotes taken off, an unquoted argument ended at a space or a comma): a quoted
 * network name with spaces stays one word for `wifi join`, a quoted URL with a comma stays one word for `ota.url`, an
 * empty quoted word stays a word, and a line that doesn't fit is refused whole.
 */
#include <stdio.h>
#include <string.h>

#include "mg_bk_priv.h"

static int fails, checks;
#define CHECK(c, what)                                                     \
	do {                                                               \
		checks++;                                                  \
		if (!(c)) {                                                \
			fails++;                                           \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, what); \
		}                                                          \
	} while (0)

static char out[256];

static const char *join(int argc, char *const argv[], size_t cap)
{
	memset(out, 'x', sizeof(out));
	return mg_bk_line_join(out, cap, argc, argv) ? out : NULL;
}

int main(void)
{
	/* wifi join "my net" pass */
	char *const a[] = {"wifi", "join", "my net", "pass"};
	const char *l = join(4, a, 256);
	CHECK(l && !strcmp(l, "wifi join \"my net\" pass"), "a quoted network name with spaces stays one word");
	/* ota.url "https://example.com/a,b.smp.bin" */
	char *const b[] = {"ota.url", "https://example.com/a,b.smp.bin"};
	l = join(2, b, 256);
	CHECK(l && !strcmp(l, "ota.url https://example.com/a,b.smp.bin"), "a URL with a comma: one word, unquoted");
	/* wifi join "" pass */
	char *const c[] = {"wifi", "join", "", "pass"};
	l = join(4, c, 256);
	CHECK(l && !strcmp(l, "wifi join \"\" pass"), "an empty quoted word stays a word");
	char *const d[] = {"vol", "40"};
	CHECK(join(2, d, 7) && !join(2, d, 6) && !out[0] && !join(2, d, 3) && !out[0] && !join(2, d, 0) && out[0] == 'x',
	      "a line that doesn't fit is refused whole, an empty line left");
	printf("%s console line: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
