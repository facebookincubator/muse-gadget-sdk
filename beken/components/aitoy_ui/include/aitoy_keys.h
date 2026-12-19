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
#include <stddef.h>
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
	                         * debounce (pre-roll starts here); up_seq: see below */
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
	uint32_t up_seq;        /* DOWN: the board's shown (aitoy_keys_show) at the last sample before the press that
	                         * read the key up with its debounced state up: the press began after it, however late
	                         * it is reported (0: none while a prompt showed) */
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
/* From any task: the board's shown changed (Link setup's showing while its prompt is on the lit eyes, else 0;
 * xplat/mg_link_setup/INTEGRATION.md section 5). The key task takes it before its next sample, waking for it: a new
 * value's first sample is its baseline (a key read up there with its debounced state up takes it; one read down, or
 * still debouncing a release, needs a release first), and 0 drops every key's up_seq and every press's under way. */
void aitoy_keys_show(uint32_t shown);

/* The debouncer, without GPIOs (the host checks drive it). */
void ait_keys_core_init(aitoy_key_cb cb, void *arg);
/* now: the 64-bit AON clock in ms; an event's t_ms is its low 32 bits. */
void ait_keys_core_sample(uint64_t now, uint8_t raw_down);
/* Nothing is settling: no key down or being timed, and every key settled up (after a gap, the debounce of samples). */
bool ait_keys_core_idle(void);
/* The board's shown, from the next sample on (aitoy_keys_show): each sample that reads a key up with its debounced
 * state up gives it up_seq = shown, and 0 drops every key's and every press's under way at once. */
void ait_keys_core_show(uint32_t shown);
/* Every key down has reported STUCK and nothing is settling: the poller may slow down. */
bool ait_keys_core_stuck(void);

/* The `key` word on the wired consoles (ait_keys_word.c, docs/ui.md): on a bench build (CONFIG_MG_AUTOMATION) the
 * poller reads a key down as if its contact were closed, through the same sampling and debouncer as a finger's press:
 * `key <s1|s2|s3> [ms]` for ms (AIT_KEYS_PRESS_MS by default), `key <k> down` until `key <k> up`. ait_keys_word()
 * takes the line's words (argv[0] "key") at now, the poller's clock, and writes its answer into reply (no "@"): 1 with
 * *key and *until for the caller to apply (the key reads down while now < until: now + ms, AIT_KEYS_HELD, or 0 for
 * up), 0 for a usage, -1 on a release build, whose word only answers that it is a bench build word. */
#define AIT_KEYS_PRESS_MS 120
#define AIT_KEYS_HELD UINT64_MAX
int ait_keys_word(int argc, char **argv, uint64_t now, int *key, uint64_t *until, char *reply, size_t cap);
/* The keys the word holds down at now, bit per key (until: each key's, as ait_keys_word gave it); only a bench build's
 * poller adds them to what it reads. */
uint8_t ait_keys_held(const uint64_t until[AITOY_KEY_COUNT], uint64_t now);

#ifdef __cplusplus
}
#endif

#endif
