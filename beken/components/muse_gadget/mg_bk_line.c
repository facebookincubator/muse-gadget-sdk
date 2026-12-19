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
 * The wired console's line, put back together from the AP shell's argv for the consoles' own words (mg_bk_console.c):
 * the shell takes the double quotes off an argument and ends an unquoted one at a space or a comma, and the words read
 * a line split at spaces with "quoted" words. A word holding a space, or an empty one, goes back in double quotes; one
 * holding a comma came from inside quotes and needs none, as no word splits at a comma.
 */
#include <string.h>

#include "mg_bk_priv.h"

size_t mg_bk_line_join(char *out, size_t cap, int argc, char *const argv[])
{
	size_t n = 0;
	if (!cap) {
		return 0;
	}
	for (int i = 0; i < argc; i++) {
		size_t k = strlen(argv[i]);
		bool q = !k || strchr(argv[i], ' ');
		size_t need = (i ? 1 : 0) + k + (q ? 2 : 0);
		if (need >= cap - n) {
			out[0] = 0;   /* refused whole: an empty line */
			return 0;
		}
		if (i) {
			out[n++] = ' ';
		}
		if (q) {
			out[n++] = '"';
		}
		memcpy(out + n, argv[i], k);
		n += k;
		if (q) {
			out[n++] = '"';
		}
	}
	out[n] = 0;
	return n;
}
