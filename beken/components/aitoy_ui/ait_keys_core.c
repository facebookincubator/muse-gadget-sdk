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

#include <string.h>
#include "aitoy_keys.h"

/* The hold marks, ms (aitoy_keys.h). */
static const uint16_t marks[] = { 250, 600, 3000, 10000 };
#define NMARKS (int)(sizeof(marks) / sizeof(marks[0]))

static struct {
	aitoy_key_cb cb;
	void *arg;
	uint8_t stable, cand;           /* bit per key */
	uint8_t rel, back;              /* bit per key: a release under way; within it, the key down again */
	uint8_t uprun, upset;           /* bit per key: up at every sample since urun_at; and that for the debounce */
	bool sampled;
	bool restart;                        /* the prompt's request: every up run restarts at a sample after this */
	uint64_t restart_after;
	uint64_t last_at;                    /* the last sample, any key: 64-bit, so no gap is a whole wrap long */
	uint64_t urun_at[AITOY_KEY_COUNT];   /* the first sample of the key's current up run */
	uint32_t cand_at[AITOY_KEY_COUNT];   /* the press's first down sample, kept across its bounces */
	uint32_t crun_at[AITOY_KEY_COUNT];   /* within it, when the key's current down run began */
	uint64_t up_from[AITOY_KEY_COUNT];   /* the key's last settled-up run: its first sample (0: never) */
	uint64_t last_up[AITOY_KEY_COUNT];   /* and its last, 64-bit */
	uint64_t press_from[AITOY_KEY_COUNT];   /* the press's: up_from and last_up when its first down sample came */
	uint64_t press_up[AITOY_KEY_COUNT];
	uint32_t down_at[AITOY_KEY_COUNT];
	uint32_t up_at[AITOY_KEY_COUNT];    /* the release's first up sample */
	uint32_t run_at[AITOY_KEY_COUNT];   /* within a release, when the key's current level began */
	uint8_t marks_done[AITOY_KEY_COUNT];
	bool stuck[AITOY_KEY_COUNT];
} K;

const char *aitoy_key_name(aitoy_key_t k)
{
	static const char *const names[AITOY_KEY_COUNT] = { "S1", "S2", "S3" };
	return k < AITOY_KEY_COUNT ? names[k] : "?";
}

void ait_keys_core_init(aitoy_key_cb cb, void *arg)
{
	memset(&K, 0, sizeof(K));
	K.cb = cb;
	K.arg = arg;
}

static void emit(aitoy_key_t k, aitoy_key_event_t ev, uint32_t t, uint32_t held, uint64_t from, uint64_t up)
{
	aitoy_key_info_t info = { k, ev, t, held, K.stable, up, from };

	if (K.cb) {
		K.cb(&info, K.arg);
	}
}

/*
 * A key is settled up at a sample that ends an up run of the debounce (AITOY_KEY_DEBOUNCE_MS): up at every sample
 * from one that much earlier, with no gap longer than the debounce between samples (the time the poller didn't look
 * may hide a press), so one up sample, a bounce's, is never enough; a prompt's request restarts every run.
 *
 * A press counts once the key has stayed down the debounce, dated at its first down sample: a bounce open shorter
 * than the debounce keeps that date (only the key settled up makes it nothing), and the press carries the last sample
 * before it that saw the key settled up (up_ms) with the first sample of that run (up_from_ms). A release begins at the
 * first up sample: no hold mark or stuck report
 * comes after it. It counts once the key has stayed up the debounce, dated at that first up sample; down again for the
 * debounce before then, the press goes on (a contact drop shorter than that ends nothing and starts no new press) and
 * any mark that came due meanwhile comes then.
 */
void ait_keys_core_sample(uint64_t at, uint8_t raw)
{
	uint32_t now = (uint32_t)at;   /* the events' times and the debounce: the 32-bit clock's differences */
	uint64_t up = at ? at : 1;     /* an up run's times: 64-bit, so never wrapped onto a later one (0: never) */

	if (K.sampled && at - K.last_at > AITOY_KEY_DEBOUNCE_MS) {
		K.uprun = K.upset = 0;   /* a gap: no up run spans it */
	}
	if (K.restart && at > K.restart_after) {
		/* the first sample after the prompt showed: a settled up from here on is a whole run after it */
		K.restart = false;
		K.upset = 0;
		for (int k = 0; k < AITOY_KEY_COUNT; k++) {
			K.urun_at[k] = up;
		}
	}
	K.sampled = true;
	K.last_at = at;
	for (int k = 0; k < AITOY_KEY_COUNT; k++) {
		uint8_t bit = (uint8_t)(1u << k);
		bool r = (raw & bit) != 0;
		bool was_up = (K.uprun & bit) != 0;

		if (r) {
			K.uprun &= (uint8_t)~bit;
			K.upset &= (uint8_t)~bit;
		} else {
			if (!was_up) {
				K.uprun |= bit;
				K.urun_at[k] = up;
			}
			if (up - K.urun_at[k] >= AITOY_KEY_DEBOUNCE_MS) {
				K.upset |= bit;   /* settled up */
				K.up_from[k] = K.urun_at[k];
				K.last_up[k] = up;
			}
		}
		if (!(K.stable & bit)) {
			if (!r) {
				if ((K.cand & bit) && (K.upset & bit)) {
					K.cand &= (uint8_t)~bit;   /* settled up within it: the press was nothing */
					K.cand_at[k] = 0;
				}
				continue;
			}
			if (!(K.cand & bit) || K.cand_at[k] == 0) {
				/* a press: start timing it */
				K.cand |= bit;
				K.cand_at[k] = now ? now : 1;
				K.crun_at[k] = K.cand_at[k];
				K.press_from[k] = K.up_from[k];
				K.press_up[k] = K.last_up[k];
			} else if (was_up) {
				K.crun_at[k] = now;   /* closed again after a bounce: its date stays the first down sample */
			}
			if (now - K.crun_at[k] < AITOY_KEY_DEBOUNCE_MS) {
				continue;
			}
			uint32_t first = K.cand_at[k];
			K.cand_at[k] = 0;
			K.cand &= (uint8_t)~bit;
			K.stable |= bit;
			K.down_at[k] = first;
			K.marks_done[k] = 0;
			K.stuck[k] = false;
			emit((aitoy_key_t)k, AITOY_KEY_DOWN, first, 0, K.press_from[k], K.press_up[k]);
		} else if (!r) {
			if (!(K.rel & bit)) {
				K.rel |= bit;   /* the release's first up sample: the marks stop */
				K.up_at[k] = now;
				K.run_at[k] = now;
			} else if (K.back & bit) {
				K.back &= (uint8_t)~bit;   /* up again within the release */
				K.run_at[k] = now;
			}
			if (now - K.run_at[k] >= AITOY_KEY_DEBOUNCE_MS) {
				K.stable &= (uint8_t)~bit;
				K.rel &= (uint8_t)~bit;
				emit((aitoy_key_t)k, AITOY_KEY_UP, K.up_at[k], K.up_at[k] - K.down_at[k], 0, 0);
			}
			continue;
		} else if (K.rel & bit) {
			if (!(K.back & bit)) {
				K.back |= bit;   /* down again within the release */
				K.run_at[k] = now;
			}
			if (now - K.run_at[k] < AITOY_KEY_DEBOUNCE_MS) {
				continue;
			}
			K.rel &= (uint8_t)~bit;   /* only a contact drop: the press goes on */
			K.back &= (uint8_t)~bit;
		}
		uint32_t held = now - K.down_at[k];
		while (K.marks_done[k] < NMARKS && held >= marks[K.marks_done[k]]) {
			emit((aitoy_key_t)k, AITOY_KEY_HOLD, K.down_at[k] + marks[K.marks_done[k]], marks[K.marks_done[k]], 0, 0);
			K.marks_done[k]++;
		}
		if (!K.stuck[k] && held >= AITOY_KEY_STUCK_MS) {
			K.stuck[k] = true;
			emit((aitoy_key_t)k, AITOY_KEY_STUCK, now, held, 0, 0);
		}
	}
}

#define ALL_KEYS (uint8_t)((1u << AITOY_KEY_COUNT) - 1)

bool ait_keys_core_idle(void)
{
	for (int k = 0; k < AITOY_KEY_COUNT; k++) {
		if (K.cand_at[k]) {
			return false;
		}
	}
	return K.stable == 0 && K.upset == ALL_KEYS && !K.restart;
}

void ait_keys_core_observe(uint64_t after)
{
	K.restart = true;
	K.restart_after = after;
}

bool ait_keys_core_stuck(void)
{
	for (int k = 0; k < AITOY_KEY_COUNT; k++) {
		uint8_t bit = (uint8_t)(1u << k);
		if (K.cand_at[k] || ((K.stable & bit) && !K.stuck[k]) || !((K.stable | K.upset) & bit)) {
			return false;
		}
	}
	return K.stable != 0 && !K.rel && !K.restart;
}
