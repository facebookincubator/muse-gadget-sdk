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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * >opus.bench on the USB console (a board's check before its overlay turns
 * CONFIG_MUSE_GADGET_BLE_OPUS on): 5 s of a generated speech-like signal
 * (integer arithmetic only, so the same samples on every compiler) through
 * the capture encoder (mg_encoder_t, Opus) on a task with the voice task's
 * stack, then the playback decoder (mg_dec_t) on one with the player's, both
 * in PSRAM as theirs are. One line:
 *
 *   @opus.bench {"frames":250,"bad":0,"bytes":40,"toc":"b8",
 *     "enc_us":{"avg":..,"max":..},"dec_us":{..},"conceal_us":..,
 *     "cpu_pct":..,"enc_stack":{"size":..,"used":..},"dec_stack":{..},
 *     "enc_state":..,"dec_state":..,"packets":"<fnv64>","pcm":"<fnv64>"}
 *
 * cpu_pct is encode and decode's share of one core in real time; the stacks
 * show the room the voice task and the player keep. The hashes identify the
 * run's packets and decoded audio: a build gives the same two every time, on
 * every board of its chip. A 64-bit host differs in a few packets (libopus's
 * fixed point takes 64-bit paths there, OPUS_FAST_INT64), so the check of the
 * packets themselves is opus.bench=dump, which also prints each one,
 * "@opus.pkt <index> <hex>", for a desktop's stock Opus decoder. The signal
 * is generated, never the mic. Nothing is sent.
 */

/* Starts a run on the bench task (made at the first, then kept): false if one is running or there's no memory. */
bool mg_opus_bench_start(bool dump);

/* The bench's signal and hash, for the host's side of the comparison. */
void mg_opus_bench_signal(int16_t *out, size_t n);
uint64_t mg_opus_bench_fnv(uint64_t h, const void *p, size_t n);
#define MG_OPUS_BENCH_FNV_INIT 0xcbf29ce484222325ull

#ifdef __cplusplus
}
#endif
