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

/* Host stand-in for the BLE core's protocol state (test/host_mg.c): what the audio glue reads of it. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MG_MAX_UTTERANCE_S 30

#define MG_CAPQ_CTL_MAX 12

typedef struct {
    uint8_t nctl;
    bool gate;
    bool stale_armed;
    uint32_t stale_at;
    uint32_t ht_live;
} mg_capq_t;

typedef struct {
    bool ptt_enabled;
    bool held_turn;
    bool live;
    bool reports_state;
    mg_capq_t capq;
} mg_proto_t;

typedef struct {
    uint32_t ms;
} mg_capture_level_t;

bool mg_proto_ptt_enabled(const mg_proto_t *p);
bool mg_proto_held_turn(const mg_proto_t *p);
bool mg_proto_live(const mg_proto_t *p);
bool mg_proto_turn_drop(mg_proto_t *p, bool nothing_heard);
size_t mg_proto_held_turn_take(mg_proto_t *p, uint8_t *out, size_t cap);
bool mg_proto_capture_pending(const mg_proto_t *p);
bool mg_proto_held_turn_queueable(const mg_proto_t *p);
void mg_proto_capture_level(mg_proto_t *p, const mg_capture_level_t *lv);
