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

/*
 * Self-recovery from a BLE host whose ATT path is dead in both directions (seen on a StopWatch after more than a
 * day up: links kept connecting, exchanging MTU and having their parameters updated, but no central's service
 * discovery was answered and our own GATT-client read was never answered either; the msys pools stayed full, so
 * no pool-based check could see it).
 *
 * NimBLE doesn't show the firmware the ATT responses it sends, so the evidence is the other direction: our own
 * request (the central's GAP Device Name, read 1.5 s into each link: MUSE_GADGET_BLE_PEER_NAME) that the peer must
 * answer. A link is UNANSWERED when the peer showed it's a GATT client (its MTU exchange), our request went out,
 * and the link stayed up MG_LINK_ANSWER_WAIT_MS after it with neither a value nor an ATT error back (a live peer
 * answers within a connection event or two: under 0.5 s at the slowest parameters we grant). Not evidence either
 * way: a scanner (no MTU exchange), a link that ends sooner, a read that never started. Any answer, an ATT error
 * included, starts the run over. A subscribe or a write that reaches our attributes doesn't: it shows the peer's
 * requests arrive, not that our answers do (the same unit's centrals' CCCD writes arrived, unanswered).
 *
 * MG_LINK_UNANSWERED_LINKS such links in a row are a dead host: mg_ble restarts (MUSE_RESTART_LINK_STALL) once
 * the boot has been up MG_LINK_UNANSWERED_UP_MS (mg_link_answer_restart_due), so a restart loop can't follow.
 * The run is RAM: zero at boot, reset by any answered link. Pure, for the host tests.
 */

#include <stdbool.h>
#include <stdint.h>

#define MG_LINK_ANSWER_WAIT_MS 5000                     /* our request unanswered this long on a live link */
#define MG_LINK_UNANSWERED_LINKS 3                      /* in a row: a dead host */
#define MG_LINK_UNANSWERED_UP_MS (10u * 60u * 1000u)    /* ...restarting only once the boot is up this long */

typedef struct {
    bool client;        /* this link: the peer exchanged MTU (a GATT client) */
    bool asked;         /* this link: our request went out */
    bool answered;      /* this link: a value or an ATT error came back */
    int64_t asked_us;   /* when it went out */
    uint32_t in_a_row;  /* unanswered links in a row, across links */
} mg_link_answer_t;

void mg_link_answer_start(mg_link_answer_t *a);                /* a link came up */
void mg_link_answer_mtu(mg_link_answer_t *a);                  /* its MTU exchange */
void mg_link_answer_asked(mg_link_answer_t *a, int64_t now_us); /* our request went out */
void mg_link_answer_answered(mg_link_answer_t *a);             /* a value or an ATT error came back */
/* The link ended: true if it was unanswered (counted in in_a_row); an answered link sets in_a_row to 0, and a link
 * that was no evidence leaves it. */
bool mg_link_answer_end(mg_link_answer_t *a, int64_t now_us);
/* mg_ble's policy: MG_LINK_UNANSWERED_LINKS in a row and the boot up MG_LINK_UNANSWERED_UP_MS. */
bool mg_link_answer_restart_due(const mg_link_answer_t *a, uint32_t up_ms);
