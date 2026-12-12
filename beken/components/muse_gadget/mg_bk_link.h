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
 * A short connection interval while a firmware update runs: the decisions,
 * apart from the BLE stack (mg_bk_ble.c sends the requests and feeds the
 * answers; host/ota/test_link.c checks the sequences). Units as on the air:
 * interval 1.25 ms, latency in events, timeout 10 ms.
 *
 * Ask 7.5-15 ms first (Android grants it). iOS and macOS take only 15 ms as
 * min = max (Apple's accessory rules), so a refusal, a grant above 15 ms, or
 * no answer asks that. At the end, if the interval is still one we asked for,
 * ask the link's own back as min..min + 15 ms (the form Apple takes); with no
 * known start, 30-45 ms.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
	uint16_t interval;   /* 0 = unknown */
	uint16_t latency;
	uint16_t timeout;
} mg_link_params_t;

typedef struct {
	uint16_t min_int, max_int, latency, timeout;
} mg_link_req_t;

enum {
	MG_FAST_OFF = 0,     /* no update running */
	MG_FAST_ASK_WIDE,    /* 7.5-15 ms asked */
	MG_FAST_ASK_15,      /* 15 ms asked */
	MG_FAST_ON,          /* 15 ms or less */
	MG_FAST_NONE,        /* not granted: the update runs at the link's own interval */
};

typedef struct {
	uint8_t state;
	bool asked;               /* a request went this update: the end gives the link's own back */
	mg_link_params_t saved;   /* the link's own, from before the first request (interval 0: unknown) */
} mg_link_fast_t;

#define MG_LINK_FAST_MAX 12    /* 15 ms */

bool mg_link_valid(const mg_link_params_t *p);

/* The update starts: true = send *req now. */
bool mg_link_fast_begin(mg_link_fast_t *f, const mg_link_params_t *cur, mg_link_req_t *req);
/* The stack answered our request (refused = its status said no) or nothing came in time (refused = true): true =
 * send *req now. An answer when we asked nothing is ignored. */
bool mg_link_fast_answer(mg_link_fast_t *f, bool refused, const mg_link_params_t *cur, mg_link_req_t *req);
/* The update is over: true = send *req now (the link's own interval back). */
bool mg_link_fast_end(mg_link_fast_t *f, const mg_link_params_t *cur, mg_link_req_t *req);

/* Apple's accessory rules for a request (the ones iOS and macOS check). */
bool mg_link_apple_ok(const mg_link_req_t *r);

#ifdef __cplusplus
}
#endif
