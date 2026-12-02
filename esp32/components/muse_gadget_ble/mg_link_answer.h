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
 * the boot has been up its floor (mg_link_answer_restart_due), with no link up, and not while a firmware update or
 * a recording is under way (it waits for them to end, and goes then if it's still due). The run is RAM: zero at
 * boot, reset by any answered link.
 *
 * The floor backs off, so a central that only looks like a wedge (it never answers our read) can't restart the
 * gadget every few minutes: MG_LINK_UNANSWERED_UP_MS on a boot that didn't begin with a link-stall restart, doubled
 * for each one in a row before it, at most MG_LINK_UNANSWERED_UP_MAX_MS. The count of restarts in a row lives in
 * mg_link_stall_t (RTC no-init memory in mg_ble.c): any boot that didn't begin with a link-stall restart starts it
 * at zero, and so does an answered link that passed its token proof (a central that answers but never proves, the
 * one that could fake the wedge, leaves it). Pure, for the host tests.
 */

#include <stdbool.h>
#include <stdint.h>

#define MG_LINK_ANSWER_WAIT_MS 5000                     /* our request unanswered this long on a live link */
#define MG_LINK_UNANSWERED_LINKS 3                      /* in a row: a dead host */
#define MG_LINK_UNANSWERED_UP_MS (10u * 60u * 1000u)    /* ...restarting only once the boot is up this long */
#define MG_LINK_UNANSWERED_UP_MAX_MS (4u * 60u * 60u * 1000u)   /* the floor after restarts in a row, at most */

typedef struct {
    bool client;        /* this link: the peer exchanged MTU (a GATT client) */
    bool asked;         /* this link: our request went out */
    bool answered;      /* this link: a value or an ATT error came back */
    bool proven;        /* this link: the central passed its token proof */
    int64_t asked_us;   /* when it went out */
    uint32_t in_a_row;  /* unanswered links in a row, across links */
    uint32_t restarts;  /* link-stall restarts in a row before this boot (mg_link_stall_t); 0 after a proven answer */
} mg_link_answer_t;

void mg_link_answer_start(mg_link_answer_t *a);                /* a link came up */
void mg_link_answer_mtu(mg_link_answer_t *a);                  /* its MTU exchange */
void mg_link_answer_asked(mg_link_answer_t *a, int64_t now_us); /* our request went out */
void mg_link_answer_answered(mg_link_answer_t *a);             /* a value or an ATT error came back */
void mg_link_answer_proven(mg_link_answer_t *a);               /* the central passed its token proof */
/* The link ended: true if it was unanswered (counted in in_a_row); an answered link sets in_a_row to 0, and restarts
 * too if it was proven; a link that was no evidence leaves them. */
bool mg_link_answer_end(mg_link_answer_t *a, int64_t now_us);
/* The uptime floor after restarts link-stall restarts in a row: MG_LINK_UNANSWERED_UP_MS doubled for each, at most
 * MG_LINK_UNANSWERED_UP_MAX_MS. */
uint32_t mg_link_answer_floor_ms(uint32_t restarts);
/* mg_ble's policy: MG_LINK_UNANSWERED_LINKS in a row and the boot up its floor (mg_link_answer_floor_ms). */
bool mg_link_answer_restart_due(const mg_link_answer_t *a, uint32_t up_ms);

/* Link-stall restarts in a row, kept across them (RTC no-init memory): checked against its own complement, so what a
 * power-on leaves there never passes. */
typedef struct {
    uint32_t magic;
    uint32_t restarts;
    uint32_t check;   /* ~(magic ^ restarts) */
} mg_link_stall_t;

#define MG_LINK_STALL_MAGIC 0x4D474C53u   /* "MGLS" */
#define MG_LINK_STALL_MAX 64u             /* restarts in a row counted at most (the floor is capped long before) */

/* At boot: a->restarts is the record's count when this boot began with a link-stall restart (from_stall) and the
 * record is valid, else 0. The record is cleared either way: only the next link-stall restart writes it. */
void mg_link_stall_boot(mg_link_stall_t *rec, bool from_stall, mg_link_answer_t *a);
/* A link-stall restart is on its way: the record holds a->restarts + 1 for the next boot. */
void mg_link_stall_restarting(mg_link_stall_t *rec, const mg_link_answer_t *a);
