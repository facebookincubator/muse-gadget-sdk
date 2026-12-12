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
 * The board's three keys, S1 S2 S3 as printed beside them (KEY1 P13, KEY2
 * P12, KEY3 P8; active low with the internal pull-up). A debounced down; a
 * debounced up, dated at the first sample that saw the key released (no hold
 * mark comes once a release begins), with the time held; hold marks while
 * down; one callback. What a key does is the caller's: on the AI Toy, on_key()
 * in components/muse_gadget/mg_bk_board.c (docs/ui.md, Keys).
 */
#ifndef AITOY_KEYS_H
#define AITOY_KEYS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
	AITOY_KEY_S1 = 0,       /* KEY1, GPIO 13 */
	AITOY_KEY_S2,           /* KEY2, GPIO 12: the deep-sleep wake pin */
	AITOY_KEY_S3,           /* KEY3, GPIO 8 */
	AITOY_KEY_COUNT,
} aitoy_key_t;

typedef enum {
	AITOY_KEY_DOWN,         /* t_ms: the first sample that saw it down, kept across bounces shorter than the
	                         * debounce (pre-roll starts here); up_ms: see below */
	AITOY_KEY_HOLD,         /* still down at a hold mark; held_ms = the mark */
	AITOY_KEY_UP,           /* up for the debounce; t_ms: the first sample that saw it up, held_ms: to then */
	AITOY_KEY_STUCK,        /* down 60 s: no longer activity, no longer wakes */
} aitoy_key_event_t;

typedef struct {
	aitoy_key_t key;
	aitoy_key_event_t event;
	uint32_t t_ms;          /* when it happened, AON clock ms (mg_now_ms); debounce already taken out; a sample's
	                         * time, so some time after the contact changed: no bound on how long (the key task's
	                         * wake from idle, a callback that holds it up) */
	uint32_t held_ms;
	uint8_t down_mask;      /* every key down after this event, bit per key */
	uint64_t up_ms;         /* DOWN: the last sample before the press that saw the key settled up (up at every
	                         * sample for the debounce, none of them a gap apart: a bounce's open sample isn't one),
	                         * on the 64-bit AON clock in ms (no wrap; 0: never since the keys started): the press
	                         * began after it, whatever the sampling's delays */
	uint64_t up_from_ms;    /* DOWN: the first sample of that up run (0: never), at least the debounce before up_ms;
	                         * a prompt's request restarts every run, so a run from before the prompt keeps its
	                         * start before it */
} aitoy_key_info_t;

typedef void (*aitoy_key_cb)(const aitoy_key_info_t *info, void *arg);

#define AITOY_KEY_DEBOUNCE_MS 20
#define AITOY_KEY_STUCK_MS 60000

/* HOLD events come at 250, 600, 3000 and 10000 ms. */
const char *aitoy_key_name(aitoy_key_t k);

/* Board: configures the GPIOs and starts the poller. The callback runs on
 * the key task; keep it short. */
int aitoy_keys_init(aitoy_key_cb cb, void *arg);
/* Logs every key event to the console (the "ui keys 1" word). */
void aitoy_keys_set_log(bool on);
/* From any task: the keys' up runs restart at their first sample later than after_ms (the keys' 64-bit clock), and the
 * poller samples on until each key up then has settled up (the debounce), whether it was waiting or already running:
 * a key that stays up has up_from_ms past after_ms when it is next pressed, and only then; a run from before keeps
 * its start, however late this arrives (the pairing prompt asks this once it is on the lit eyes). */
void aitoy_keys_observe(uint64_t after_ms);

/* The debouncer, without GPIOs (the host checks drive it). */
void ait_keys_core_init(aitoy_key_cb cb, void *arg);
/* now: the 64-bit AON clock in ms; an event's t_ms is its low 32 bits. */
void ait_keys_core_sample(uint64_t now, uint8_t raw_down);
/* Nothing is settling: no key down or being timed, every key settled up (after a gap, the debounce of samples), and
 * no prompt's request waiting. */
bool ait_keys_core_idle(void);
/* The prompt showed at after (the 64-bit clock): every key's up run restarts at the first sample later than that, so a
 * settled up after the prompt is a whole debounce of samples taken after it, whether or not the poller was running. */
void ait_keys_core_observe(uint64_t after);
/* Every key down has reported STUCK and nothing is settling (no prompt's request waiting either): the poller may slow
 * down. */
bool ait_keys_core_stuck(void);

#ifdef __cplusplus
}
#endif

#endif
