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
/* mg_link_answer.c on the host (tests/test_mg_link_answer.py): a failed CHECK prints its line and fails the run;
 * each section prints its PASS line only when all its CHECKs held. */
#include <stdio.h>
#include <stdlib.h>

#include "mg_link_answer.h"

static int failures;
#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);       \
            failures++;                                                   \
        }                                                                 \
    } while (0)

/* A section's PASS line, only when none of its CHECKs failed (before: the failures when it began). */
static void pass(int before, const char *what)
{
    if (failures == before) {
        printf("PASS %s\n", what);
    }
}

static int64_t t;   /* us */

/* One link: up for up_ms; the peer exchanges MTU if mtu; our read goes out at 1.5 s if asked (and the link is still
 * up); answered: a value or an ATT error comes back 50 ms later. Returns mg_link_answer_end's verdict. */
static bool link(mg_link_answer_t *a, bool mtu, bool asked, bool answered, int64_t up_ms)
{
    mg_link_answer_start(a);
    int64_t t0 = t;
    if (mtu) mg_link_answer_mtu(a);
    if (asked && up_ms > 1500) {
        mg_link_answer_asked(a, t0 + 1500000);
        if (answered && up_ms > 1550) mg_link_answer_answered(a);
    }
    t = t0 + up_ms * 1000;
    bool r = mg_link_answer_end(a, t);
    t += 300000;   /* the gap before the next connect */
    return r;
}

int main(void)
{
    mg_link_answer_t a = { 0 };
    int f = failures;
    /* The wedge: MTU, our read out, nothing back; the central quits at ~20 s. Three in a row. */
    CHECK(link(&a, true, true, false, 20000) && a.in_a_row == 1);
    CHECK(link(&a, true, true, false, 20000) && a.in_a_row == 2);
    CHECK(!mg_link_answer_restart_due(&a, 30u * 60u * 1000u));   /* two: not yet */
    CHECK(link(&a, true, true, false, 20000) && a.in_a_row == 3);
    CHECK(mg_link_answer_restart_due(&a, 30u * 60u * 1000u));
    CHECK(!mg_link_answer_restart_due(&a, MG_LINK_UNANSWERED_UP_MS - 1));   /* the boot's 10 min floor */
    CHECK(mg_link_answer_restart_due(&a, MG_LINK_UNANSWERED_UP_MS));
    pass(f, "the wedge: three links in a row with our request unanswered, then a restart past 10 min up");

    /* Not evidence either way: a scanner (no MTU), a link gone before 5 s past the ask, a read that never started.
     * The run stays where it was. */
    f = failures;
    a = (mg_link_answer_t){ 0 };
    CHECK(link(&a, true, true, false, 20000) && a.in_a_row == 1);
    CHECK(!link(&a, false, true, false, 20000) && a.in_a_row == 1);   /* a scanner that connected: no MTU */
    CHECK(!link(&a, false, false, false, 800) && a.in_a_row == 1);    /* a scanner gone at once */
    CHECK(!link(&a, true, true, false, 1500 + MG_LINK_ANSWER_WAIT_MS - 1) && a.in_a_row == 1);   /* left too soon */
    CHECK(!link(&a, true, false, false, 20000) && a.in_a_row == 1);   /* the read never started */
    CHECK(link(&a, true, true, false, 1500 + MG_LINK_ANSWER_WAIT_MS) && a.in_a_row == 2);   /* exactly 5 s: counts */
    pass(f, "no evidence: scanners, early leavers and a read that never started leave the run");

    /* Any answer (a value, or an ATT error from a central that guards its name) starts the run over. */
    f = failures;
    a = (mg_link_answer_t){ 0 };
    CHECK(link(&a, true, true, false, 20000));
    CHECK(link(&a, true, true, false, 20000) && a.in_a_row == 2);
    CHECK(!link(&a, true, true, true, 20000) && a.in_a_row == 0);
    CHECK(link(&a, true, true, false, 20000) && a.in_a_row == 1);
    CHECK(!mg_link_answer_restart_due(&a, 30u * 60u * 1000u));
    /* An answer counts even on a link the peer left quickly, and with no MTU exchange seen. */
    CHECK(!link(&a, false, true, true, 1600) && a.in_a_row == 0);
    pass(f, "an answered link starts the run over");

    /* The ask is noted once per link (a retry's later ask doesn't move the clock); a new link starts clean but keeps
     * the run. */
    f = failures;
    a = (mg_link_answer_t){ 0 };
    mg_link_answer_start(&a);
    mg_link_answer_mtu(&a);
    mg_link_answer_asked(&a, 1000000);
    mg_link_answer_asked(&a, 4000000);
    CHECK(mg_link_answer_end(&a, 1000000 + MG_LINK_ANSWER_WAIT_MS * 1000LL) && a.in_a_row == 1);
    mg_link_answer_start(&a);
    CHECK(!a.client && !a.asked && !a.answered && a.in_a_row == 1);
    pass(f, "one ask per link, and a new link keeps the run");
    return failures ? 1 : 0;
}
