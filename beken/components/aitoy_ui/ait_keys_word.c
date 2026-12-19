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
 * The `key` console word (aitoy_keys.h): on a bench build, a key the poller
 * reads down as if its contact were closed, so a bench rig presses keys over
 * the cable through the same sampling and debouncer as a finger. A release
 * build has only its answer that it is a bench build word.
 */

#include <stdio.h>
#include <string.h>
#include "aitoy_keys.h"

#if CONFIG_MG_AUTOMATION
#define MAX_MS 60000

/* "s1".."s3" in either case: the key, else -1. */
static int key_of(const char *s)
{
	if ((s[0] == 's' || s[0] == 'S') && s[1] >= '1' && s[1] < '1' + AITOY_KEY_COUNT && !s[2]) {
		return s[1] - '1';
	}
	return -1;
}

/* Digits only, 1..MAX_MS: the ms, else 0. */
static uint32_t ms_of(const char *s)
{
	uint32_t v = 0;
	if (!*s) {
		return 0;
	}
	for (; *s; s++) {
		if (*s < '0' || *s > '9' || (v = v * 10 + (uint32_t)(*s - '0')) > MAX_MS) {
			return 0;
		}
	}
	return v;
}

int ait_keys_word(int argc, char **argv, uint64_t now, int *key, uint64_t *until, char *reply, size_t cap)
{
	int k = argc == 2 || argc == 3 ? key_of(argv[1]) : -1;
	const char *a = argc == 3 ? argv[2] : NULL;
	uint32_t ms = a ? ms_of(a) : AIT_KEYS_PRESS_MS;

	if (k >= 0 && a && !strcmp(a, "down")) {
		*key = k;
		*until = AIT_KEYS_HELD;
		snprintf(reply, cap, "key %s down: held until key s%d up", aitoy_key_name((aitoy_key_t)k), k + 1);
		return 1;
	}
	if (k >= 0 && a && !strcmp(a, "up")) {
		*key = k;
		*until = 0;
		snprintf(reply, cap, "key %s up", aitoy_key_name((aitoy_key_t)k));
		return 1;
	}
	if (k < 0 || !ms) {
		snprintf(reply, cap, "key <s1|s2|s3> [ms|down|up]: the key read down for ms (%d, at most %d), or from down "
			 "until up", AIT_KEYS_PRESS_MS, MAX_MS);
		return 0;
	}
	*key = k;
	*until = now + ms;
	snprintf(reply, cap, "key %s down for %u ms, then up", aitoy_key_name((aitoy_key_t)k), (unsigned)ms);
	return 1;
}
#else
int ait_keys_word(int argc, char **argv, uint64_t now, int *key, uint64_t *until, char *reply, size_t cap)
{
	(void)argc;
	(void)argv;
	(void)now;
	(void)key;
	(void)until;
	snprintf(reply, cap, "key: a bench build word (tools/build.sh --bench)");
	return -1;
}
#endif

uint8_t ait_keys_held(const uint64_t until[AITOY_KEY_COUNT], uint64_t now)
{
	uint8_t m = 0;
	for (int k = 0; k < AITOY_KEY_COUNT; k++) {
		if (now < until[k]) {
			m |= (uint8_t)(1u << k);
		}
	}
	return m;
}
