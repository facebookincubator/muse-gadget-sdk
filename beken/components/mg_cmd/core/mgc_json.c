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

#include <stdarg.h>
#include <stdio.h>

#include "cJSON.h"
#include "mgc_json.h"

/* The bound holds for this cJSON's sprintf calls: number_buffer[26], the 15-byte version string, a 6-byte \u escape. */
#if CJSON_VERSION_MAJOR != 1 || CJSON_VERSION_MINOR != 7 || CJSON_VERSION_PATCH != 18
#error "check cJSON.c's sprintf buffers against MGC_CJSON_SPRINTF_MAX"
#endif

int mgc_cjson_sprintf(char *str, const char *format, ...)
{
	va_list ap;
	va_start(ap, format);
	int n = vsnprintf(str, MGC_CJSON_SPRINTF_MAX, format, ap);
	va_end(ap);
	return n;
}
