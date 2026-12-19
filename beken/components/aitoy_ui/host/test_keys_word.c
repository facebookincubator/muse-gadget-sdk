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
 * The `key` word (ait_keys_word.c) with the real debouncer (ait_keys_core.c),
 * wired as aitoy_keys.c wires them: the word's keys added to what the GPIOs
 * read at each 5 ms sample. Built twice by run.sh: as a bench build
 * (CONFIG_MG_AUTOMATION) its press is one press through the debouncer, with
 * the key's up evidence, and a key it holds through a new showing gives no
 * press until it is let go; as a release build the word only answers that it
 * is a bench build word and gives nothing to apply.
 */

#include <stdio.h>
#include <string.h>
#include "aitoy_keys.h"

static int fails;
#define CHECK(c, ...)                                                    \
	do {                                                             \
		if (!(c)) {                                              \
			fails++;                                         \
			printf("FAIL %s:%d: ", __FILE__, __LINE__);      \
			printf(__VA_ARGS__);                             \
			printf("\n");                                    \
		}                                                        \
	} while (0)

static int run(const char *line, uint64_t now, int *key, uint64_t *until, char *reply)
{
	char buf[64], *argv[8];
	int argc = 0;
	snprintf(buf, sizeof(buf), "%s", line);
	for (char *w = strtok(buf, " "); w && argc < 8; w = strtok(NULL, " ")) {
		argv[argc++] = w;
	}
	return ait_keys_word(argc, argv, now, key, until, reply, 128);
}

#if CONFIG_MG_AUTOMATION
static aitoy_key_info_t ev[64];
static int nev;

static void on_key(const aitoy_key_info_t *info, void *arg)
{
	(void)arg;
	if (nev < 64) {
		ev[nev++] = *info;
	}
}

static uint64_t until[AITOY_KEY_COUNT];

/* A line, applied as the board applies it. */
static void word(const char *line, uint64_t now)
{
	char reply[128];
	int k = -1;
	uint64_t u = 0;
	int r = run(line, now, &k, &u, reply);
	CHECK(r == 1 && k >= 0 && k < AITOY_KEY_COUNT, "%s: %d (%s)", line, r, reply);
	if (r == 1) {
		until[k] = u;
	}
}

/* Samples every 5 ms for ms, each reading the word's keys at its time. */
static void samples(uint64_t *t, uint32_t ms)
{
	for (uint64_t end = *t + ms; *t < end; *t += 5) {
		ait_keys_core_sample(*t, ait_keys_held(until, *t));
	}
}

static int count(aitoy_key_event_t e, int from)
{
	int n = 0;
	for (int i = from; i < nev; i++) {
		n += ev[i].event == e;
	}
	return n;
}

static void parse(void)
{
	static const char *const usage[] = { "key", "key s4", "key s0", "key x3", "key s33", "key s3 0", "key s3 60001",
					     "key s3 12x", "key s3 -5", "key s3 1 2", "key s3 held" };
	char reply[128];
	int k = 99;
	uint64_t u = 7;
	CHECK(run("key s3", 1000, &k, &u, reply) == 1 && k == AITOY_KEY_S3 && u == 1000 + AIT_KEYS_PRESS_MS &&
		      !strcmp(reply, "key S3 down for 120 ms, then up"),
	      "key s3: S3 for 120 ms (%d, %llu, %s)", k, (unsigned long long)u, reply);
	CHECK(run("key S1 300", 1000, &k, &u, reply) == 1 && k == AITOY_KEY_S1 && u == 1300, "key S1 300");
	CHECK(run("key s2 60000", 5, &k, &u, reply) == 1 && k == AITOY_KEY_S2 && u == 60005, "key s2 60000");
	CHECK(run("key s2 down", 1000, &k, &u, reply) == 1 && k == AITOY_KEY_S2 && u == AIT_KEYS_HELD &&
		      !strcmp(reply, "key S2 down: held until key s2 up"),
	      "key s2 down (%s)", reply);
	CHECK(run("key s2 up", 1000, &k, &u, reply) == 1 && k == AITOY_KEY_S2 && u == 0 && !strcmp(reply, "key S2 up"),
	      "key s2 up");
	for (size_t i = 0; i < sizeof(usage) / sizeof(usage[0]); i++) {
		k = 99;
		u = 7;
		CHECK(run(usage[i], 1000, &k, &u, reply) == 0 && k == 99 && u == 7 && !strncmp(reply, "key <s1|s2|s3>", 14),
		      "%s: the usage, nothing to apply (%s)", usage[i], reply);
	}
	uint64_t held[AITOY_KEY_COUNT] = { 0, 2000, AIT_KEYS_HELD };
	CHECK(ait_keys_held(held, 1999) == 6 && ait_keys_held(held, 2000) == 4 && ait_keys_held(held, 0) == 6,
	      "held: a key down while now < until, AIT_KEYS_HELD always, 0 never");
}

static void presses(void)
{
	uint64_t t = 1000;

	memset(until, 0, sizeof(until));
	ait_keys_core_init(on_key, NULL);
	samples(&t, 100);   /* every key settled up */
	CHECK(ait_keys_core_idle(), "settled up");
	ait_keys_core_show(7);   /* a showing; the next sample is its baseline, S3 read up there */
	samples(&t, 5);
	t += 2000;   /* the poller asleep, as with no key down */

	/* `key s3`: one press, from the poller's next sample, carrying S3's evidence at the showing, and its release */
	nev = 0;
	uint64_t at = t;
	word("key s3", at);
	samples(&t, 400);
	CHECK(nev == 2 && ev[0].event == AITOY_KEY_DOWN && ev[0].key == AITOY_KEY_S3 && ev[0].up_seq == 7 &&
		      ev[0].t_ms == (uint32_t)at && ev[1].event == AITOY_KEY_UP && ev[1].key == AITOY_KEY_S3 &&
		      ev[1].held_ms == AIT_KEYS_PRESS_MS,
	      "key s3: one press with the showing's evidence, 120 ms held (%d events, up_seq %u, held %u)", nev,
	      nev ? ev[0].up_seq : 0, nev > 1 ? ev[1].held_ms : 0);
	CHECK(ait_keys_core_idle(), "the keys idle again after it");

	/* shorter than the debounce: a bounce, no press (the debouncer's own rule) */
	nev = 0;
	word("key s3 10", t);
	samples(&t, 200);
	CHECK(nev == 0, "key s3 10: no press (%d events)", nev);

	/* `key s3 down` held through a new showing: no press with it, however long; `key s3 up` releases it, and only
	 * the next press carries the new showing */
	nev = 0;
	word("key s3 down", t);
	samples(&t, 100);
	CHECK(nev == 1 && ev[0].event == AITOY_KEY_DOWN && ev[0].up_seq == 7, "key s3 down: its press, the old showing");
	ait_keys_core_show(0);   /* the prompt hidden */
	samples(&t, 100);
	ait_keys_core_show(8);   /* back on the eyes: a new showing, S3 read down at its baseline */
	samples(&t, 2000);
	CHECK(count(AITOY_KEY_DOWN, 1) == 0 && count(AITOY_KEY_UP, 1) == 0, "held through the new showing: no press");
	int from = nev;
	word("key s3 up", t);
	samples(&t, 100);
	CHECK(nev == from + 1 && ev[from].event == AITOY_KEY_UP && count(AITOY_KEY_DOWN, from) == 0,
	      "key s3 up: its release, no press");
	from = nev;
	word("key s3", t);
	samples(&t, 300);
	CHECK(count(AITOY_KEY_DOWN, from) == 1 && ev[from].event == AITOY_KEY_DOWN && ev[from].up_seq == 8,
	      "then key s3: one press with the new showing's evidence (up_seq %u)", nev > from ? ev[from].up_seq : 0);
	CHECK(ait_keys_core_idle(), "idle at the end");
}
#endif

int main(void)
{
#if CONFIG_MG_AUTOMATION
	parse();
	presses();
	printf("%s keys word, bench build: %d failed\n", fails ? "FAIL" : "PASS", fails);
#else
	static const char *const lines[] = { "key s3", "key s3 down", "key s3 up", "key s1 300", "key" };
	char reply[128];
	for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
		int k = 99;
		uint64_t u = 7;
		CHECK(run(lines[i], 1000, &k, &u, reply) == -1 && k == 99 && u == 7 &&
			      !strcmp(reply, "key: a bench build word (tools/build.sh --bench)"),
		      "%s: a bench build word, nothing to apply (%s)", lines[i], reply);
	}
	printf("%s keys word, release build: a bench build word, %d failed\n", fails ? "FAIL" : "PASS", fails);
#endif
	return fails ? 1 : 0;
}
