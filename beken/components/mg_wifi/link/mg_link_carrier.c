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

/* The bridge between the link task and the command path's worker (mg_link_carrier.h). */
#include <string.h>

#include "mg_link_carrier.h"

/* ---- the message queue ---- */

static void q_reset(mglq_t *q)
{
	q->head = q->used = 0;
	q->count = 0;
}

static void q_copy_in(mglq_t *q, size_t at, const uint8_t *src, size_t n)
{
	at %= q->cap;
	size_t k = q->cap - at < n ? q->cap - at : n;
	memcpy(q->buf + at, src, k);
	memcpy(q->buf, src + k, n - k);
}

static void q_copy_out(const mglq_t *q, size_t at, uint8_t *dst, size_t n)
{
	at %= q->cap;
	size_t k = q->cap - at < n ? q->cap - at : n;
	memcpy(dst, q->buf + at, k);
	memcpy(dst + k, q->buf, n - k);
}

static size_t q_room(const mglq_t *q)
{
	size_t free_ = q->cap - q->used;
	return free_ > 4 ? free_ - 4 : 0;
}

static bool q_push(mglq_t *q, const uint8_t *m, size_t n)
{
	if (n > q_room(q)) {
		return false;
	}
	uint8_t h[4] = {(uint8_t)n, (uint8_t)(n >> 8), (uint8_t)(n >> 16), (uint8_t)(n >> 24)};
	q_copy_in(q, q->head + q->used, h, 4);
	q_copy_in(q, q->head + q->used + 4, m, n);
	q->used += 4 + n;
	q->count++;
	return true;
}

static uint32_t q_next_len(const mglq_t *q)
{
	if (!q->count) {
		return 0;
	}
	uint8_t h[4];
	q_copy_out(q, q->head, h, 4);
	return (uint32_t)h[0] | (uint32_t)h[1] << 8 | (uint32_t)h[2] << 16 | (uint32_t)h[3] << 24;
}

/* Pops the head into out (cap): its length; one over cap is dropped (returns 0 with *dropped). */
static size_t q_pop(mglq_t *q, uint8_t *out, size_t cap, bool *dropped)
{
	*dropped = false;
	uint32_t n = q_next_len(q);
	if (!q->count) {
		return 0;
	}
	if (n <= cap) {
		q_copy_out(q, q->head + 4, out, n);
	} else {
		*dropped = true;
	}
	q->head = (q->head + 4 + n) % q->cap;
	q->used -= 4 + n;
	q->count--;
	if (!q->used) {
		q->head = 0;
	}
	return *dropped ? 0 : n;
}

/* ---- the bridge ---- */

static void lock(mglc_t *c)
{
	if (c->ops.lock) {
		c->ops.lock(c->ops.ctx);
	}
}

static void unlock(mglc_t *c)
{
	if (c->ops.unlock) {
		c->ops.unlock(c->ops.ctx);
	}
}

static void kick(mglc_t *c)
{
	if (c->ops.kick) {
		c->ops.kick(c->ops.ctx);
	}
}

void mglc_init(mglc_t *c, const mglc_ops_t *ops, uint8_t *out_buf, size_t out_cap, uint8_t *in_buf, size_t in_cap)
{
	memset(c, 0, sizeof(*c));
	if (ops) {
		c->ops = *ops;
	}
	c->out.buf = out_buf;
	c->out.cap = out_cap;
	c->in.buf = in_buf;
	c->in.cap = in_cap;
}

uint32_t mglc_up(mglc_t *c, uint32_t owner)
{
	lock(c);
	c->owner = owner;
	q_reset(&c->out);
	q_reset(&c->in);
	c->end_asked = false;
	c->registered = false;
	if (++c->next_sid == 0 || c->next_sid >= 0x80000000u) {
		c->next_sid = 1;
	}
	c->sid = c->next_sid;
	uint32_t sid = c->sid;
	unlock(c);
	kick(c);
	return sid;
}

void mglc_down(mglc_t *c)
{
	lock(c);
	c->sid = 0;
	c->registered = false;
	q_reset(&c->out);
	q_reset(&c->in);
	unlock(c);
	kick(c);
}

size_t mglc_next_out(mglc_t *c, uint8_t *out, size_t cap)
{
	bool dropped;
	lock(c);
	size_t n = q_pop(&c->out, out, cap, &dropped);
	if (n) {
		c->msgs_out++;
		c->bytes_out += n;
	}
	unlock(c);
	if (n) {
		kick(c);   /* room for the worker's next piece */
	}
	return n;
}

int mglc_in(mglc_t *c, const uint8_t *msg, size_t len)
{
	if (len + 4 > c->in.cap) {
		return -1;
	}
	lock(c);
	bool ok = c->sid && q_push(&c->in, msg, len);
	if (ok) {
		c->msgs_in++;
		c->bytes_in += len;
	} else if (c->sid) {
		c->full_in++;
	}
	unlock(c);
	if (ok) {
		kick(c);
	}
	return ok ? 0 : 1;
}

bool mglc_end_asked(mglc_t *c)
{
	lock(c);
	bool e = c->end_asked;
	unlock(c);
	return e;
}

bool mglc_registered(mglc_t *c)
{
	lock(c);
	bool r = c->sid && c->registered;
	unlock(c);
	return r;
}

uint32_t mglc_session_id(mglc_t *c, uint32_t owner)
{
	lock(c);
	if (c->sid && c->owner != owner) {
		c->end_asked = true;   /* a former owner's session (its try outlived an owner change): ended unseen */
	}
	uint32_t s = c->end_asked ? 0 : c->sid;
	unlock(c);
	return s;
}

size_t mglc_room(mglc_t *c)
{
	lock(c);
	size_t r = c->sid && !c->end_asked ? q_room(&c->out) : 0;
	unlock(c);
	return r;
}

bool mglc_send(mglc_t *c, uint32_t sid, const uint8_t *msg, size_t len)
{
	lock(c);
	bool ok = sid && sid == c->sid && !c->end_asked && q_push(&c->out, msg, len);
	unlock(c);
	return ok;
}

uint32_t mglc_next_len(mglc_t *c, uint32_t sid)
{
	lock(c);
	uint32_t n = sid && sid == c->sid ? q_next_len(&c->in) : 0;
	unlock(c);
	return n;
}

/* A message longer than cap is dropped (0): left at the head, it would block the queue for good. */
size_t mglc_take(mglc_t *c, uint32_t sid, uint8_t *out, size_t cap)
{
	bool dropped = false;
	size_t n = 0;
	lock(c);
	if (sid && sid == c->sid) {
		n = q_pop(&c->in, out, cap, &dropped);
	}
	unlock(c);
	return n;
}

void mglc_end(mglc_t *c, uint32_t sid)
{
	lock(c);
	if (sid && sid == c->sid) {
		c->end_asked = true;
	}
	unlock(c);
}

void mglc_set_registered(mglc_t *c, uint32_t sid, bool acked)
{
	lock(c);
	if (sid && sid == c->sid) {
		c->registered = acked;
	}
	unlock(c);
}
