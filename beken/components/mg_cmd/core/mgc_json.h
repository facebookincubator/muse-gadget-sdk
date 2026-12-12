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
 * The nesting check for JSON from outside (the VM's control records, chat events, console params), before cJSON
 * parses it: cJSON recurses once per nested array or object, and the board's workers have small stacks. The board
 * builds the SDK's cJSON with CJSON_NESTING_LIMIT 16, as the ESP32 SDK does (mg_cmd's CMakeLists), which bounds every
 * parse; this refuses the same first, with a log line that says why, and holds in the host tests too.
 */
#ifndef MGC_JSON_H
#define MGC_JSON_H

#include <stdbool.h>
#include <stddef.h>

#define MGC_JSON_DEPTH_MAX 16

/*
 * The board builds the SDK's cJSON with sprintf renamed to this (mg_cmd's CMakeLists): its print_number formats into
 * a 26-byte stack buffer, and the SDK's printf caps exponents at 99, printing the rest as integer digits, so a number
 * such as -1.0000000000012345e110 runs to 34 characters. Bounded to that buffer, a number that doesn't fit comes back
 * longer than it and cJSON fails the print (the caller gets NULL) instead of writing past it.
 */
#define MGC_CJSON_SPRINTF_MAX 26
int mgc_cjson_sprintf(char *str, const char *format, ...);

/* False when n bytes of s nest arrays and objects deeper than MGC_JSON_DEPTH_MAX (brackets in strings don't count). */
static inline bool mgc_json_depth_ok(const char *s, size_t n)
{
	unsigned depth = 0;
	bool quoted = false, escaped = false;
	for (size_t i = 0; i < n; i++) {
		char c = s[i];
		if (quoted) {
			if (escaped) {
				escaped = false;
			} else if (c == '\\') {
				escaped = true;
			} else if (c == '"') {
				quoted = false;
			}
		} else if (c == '"') {
			quoted = true;
		} else if (c == '{' || c == '[') {
			if (++depth > MGC_JSON_DEPTH_MAX) {
				return false;
			}
		} else if ((c == '}' || c == ']') && depth) {
			depth--;
		}
	}
	return true;
}

#endif
