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
#include "mg_link_answer.h"

#include <string.h>

void mg_link_answer_start(mg_link_answer_t *a)
{
    uint32_t run = a->in_a_row, restarts = a->restarts;
    memset(a, 0, sizeof(*a));
    a->in_a_row = run;
    a->restarts = restarts;
}

void mg_link_answer_mtu(mg_link_answer_t *a)
{
    a->client = true;
}

void mg_link_answer_asked(mg_link_answer_t *a, int64_t now_us)
{
    if (!a->asked) {
        a->asked = true;
        a->asked_us = now_us;
    }
}

void mg_link_answer_answered(mg_link_answer_t *a)
{
    a->answered = true;
}

void mg_link_answer_proven(mg_link_answer_t *a)
{
    a->proven = true;
}

bool mg_link_answer_end(mg_link_answer_t *a, int64_t now_us)
{
    if (a->answered) {
        a->in_a_row = 0;
        if (a->proven) {
            a->restarts = 0;   /* the host answers its owner: the backoff starts over too */
        }
        return false;
    }
    bool waited = a->asked && now_us - a->asked_us >= (int64_t)MG_LINK_ANSWER_WAIT_MS * 1000;
    if (!a->client || !waited) {
        return false;   /* a scanner, a link that ended sooner, a read that never started: no evidence */
    }
    if (a->in_a_row < UINT32_MAX) {
        a->in_a_row++;
    }
    return true;
}

uint32_t mg_link_answer_floor_ms(uint32_t restarts)
{
    uint32_t ms = MG_LINK_UNANSWERED_UP_MS;
    for (uint32_t i = 0; i < restarts && ms < MG_LINK_UNANSWERED_UP_MAX_MS; i++) {
        ms *= 2;
    }
    return ms < MG_LINK_UNANSWERED_UP_MAX_MS ? ms : MG_LINK_UNANSWERED_UP_MAX_MS;
}

bool mg_link_answer_restart_due(const mg_link_answer_t *a, uint32_t up_ms)
{
    return a->in_a_row >= MG_LINK_UNANSWERED_LINKS && up_ms >= mg_link_answer_floor_ms(a->restarts);
}

static uint32_t stall_check(const mg_link_stall_t *rec)
{
    return ~(rec->magic ^ rec->restarts);
}

void mg_link_stall_boot(mg_link_stall_t *rec, bool from_stall, mg_link_answer_t *a)
{
    bool valid = rec->magic == MG_LINK_STALL_MAGIC && rec->check == stall_check(rec) &&
                 rec->restarts >= 1 && rec->restarts <= MG_LINK_STALL_MAX;
    a->restarts = from_stall && valid ? rec->restarts : 0;
    memset(rec, 0, sizeof(*rec));
}

void mg_link_stall_restarting(mg_link_stall_t *rec, const mg_link_answer_t *a)
{
    rec->magic = MG_LINK_STALL_MAGIC;
    rec->restarts = a->restarts < MG_LINK_STALL_MAX ? a->restarts + 1 : MG_LINK_STALL_MAX;
    rec->check = stall_check(rec);
}
