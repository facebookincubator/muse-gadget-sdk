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

/* mg_bk_link.c: see mg_bk_link.h. */
#include "mg_bk_link.h"

#include <string.h>

#define TO_MIN 200    /* 2 s: Apple's floor */
#define TO_MAX 600    /* 6 s: Apple's ceiling */
#define TO_DEFAULT 500

bool mg_link_valid(const mg_link_params_t *p)
{
	return p->interval >= 6 && p->interval <= 3200 && p->latency <= 499 && p->timeout >= 10 && p->timeout <= 3200;
}

static uint16_t timeout_of(const mg_link_params_t *p)
{
	uint16_t t = p->interval ? p->timeout : TO_DEFAULT;
	return t < TO_MIN ? TO_MIN : t > TO_MAX ? TO_MAX : t;
}

static bool ask(mg_link_req_t *req, uint16_t min_int, uint16_t max_int, uint16_t latency, uint16_t timeout)
{
	/* 2 s per wake at most, latency 30 at most; then a timeout that covers three wakes (6 s at most), shedding
	 * latency and then interval if even 6 s doesn't */
	while (latency && ((uint32_t)max_int * 125 * (latency + 1u) > 200000u || latency > 30)) {
		latency--;
	}
	uint32_t need = (uint32_t)max_int * 125 * (latency + 1u) * 3 / 1000 + 1;
	if (timeout < need) {
		timeout = need > TO_MAX ? TO_MAX : (uint16_t)need;
	}
	while (latency && (uint32_t)max_int * 125 * (latency + 1u) * 3 >= (uint32_t)timeout * 1000) {
		latency--;
	}
	while (max_int > min_int && (uint32_t)max_int * 125 * (latency + 1u) * 3 >= (uint32_t)timeout * 1000) {
		max_int--;
	}
	req->min_int = min_int;
	req->max_int = max_int;
	req->latency = latency;
	req->timeout = timeout;
	return true;
}

static bool fast(const mg_link_params_t *cur)
{
	return mg_link_valid(cur) && cur->interval <= MG_LINK_FAST_MAX;
}

bool mg_link_fast_begin(mg_link_fast_t *f, const mg_link_params_t *cur, mg_link_req_t *req)
{
	if (f->state != MG_FAST_OFF) {
		return false;
	}
	memset(&f->saved, 0, sizeof(f->saved));
	f->asked = false;
	if (mg_link_valid(cur)) {
		f->saved = *cur;
	}
	if (fast(cur)) {
		f->state = MG_FAST_ON;   /* already 15 ms or less: nothing to ask, nothing to give back */
		return false;
	}
	f->state = MG_FAST_ASK_WIDE;
	f->asked = true;
	return ask(req, 6, MG_LINK_FAST_MAX, 0, timeout_of(&f->saved));
}

bool mg_link_fast_answer(mg_link_fast_t *f, bool refused, const mg_link_params_t *cur, mg_link_req_t *req)
{
	if (f->state == MG_FAST_ASK_WIDE) {
		if (!refused && fast(cur)) {
			f->state = MG_FAST_ON;
			return false;
		}
		f->state = MG_FAST_ASK_15;
		return ask(req, MG_LINK_FAST_MAX, MG_LINK_FAST_MAX, 0, timeout_of(&f->saved));
	}
	if (f->state == MG_FAST_ASK_15) {
		f->state = !refused && fast(cur) ? MG_FAST_ON : MG_FAST_NONE;
	}
	return false;
}

bool mg_link_fast_end(mg_link_fast_t *f, const mg_link_params_t *cur, mg_link_req_t *req)
{
	bool asked = f->asked && f->state != MG_FAST_OFF;
	f->state = MG_FAST_OFF;
	f->asked = false;
	if (!asked || !fast(cur)) {
		return false;   /* we changed nothing (or it isn't ours to change back) */
	}
	if (f->saved.interval > MG_LINK_FAST_MAX) {
		uint16_t max = f->saved.interval + MG_LINK_FAST_MAX > 3200 ? 3200 : f->saved.interval + MG_LINK_FAST_MAX;
		return ask(req, f->saved.interval, max, f->saved.latency, timeout_of(&f->saved));
	}
	return ask(req, 24, 36, 0, TO_DEFAULT);   /* the start wasn't known: 30-45 ms */
}

bool mg_link_apple_ok(const mg_link_req_t *r)
{
	uint32_t max_us = (uint32_t)r->max_int * 1250;
	bool interval = (r->min_int == 12 && r->max_int == 12) || (r->min_int >= 12 && r->max_int >= r->min_int + 12);
	return interval && r->latency <= 30 && max_us * (r->latency + 1u) <= 2000000u && r->timeout >= TO_MIN &&
	       r->timeout <= TO_MAX && max_us * (r->latency + 1u) * 3 < (uint32_t)r->timeout * 10000;
}
