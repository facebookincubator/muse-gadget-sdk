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

/* The host shims behind tests/host/shim, and fakes for the firmware modules
 * the portable ones call (transport, LED, core, session). */

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>

#include "host_fakes.h"
#include "mg_button.h"
#include "mg_core.h"
#include "mg_led.h"
#include "mg_session.h"
#include "mg_transport.h"

int host_log_verbose;

/* ---- logging: printed with HOST_VERBOSE, always kept for the tests ---- */

char host_log_buf[32768];
size_t host_log_len;

void host_log_line(const char *lvl, const char *fmt, ...)
{
	char line[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (host_log_verbose) {
		printf("    [%s] %s\n", lvl, line);
	}
	size_t n = strlen(line);

	if (host_log_len + n + 2 >= sizeof(host_log_buf)) {
		host_log_len = 0; /* keep the newest lines */
	}
	memcpy(host_log_buf + host_log_len, line, n);
	host_log_len += n;
	host_log_buf[host_log_len++] = '\n';
	host_log_buf[host_log_len] = '\0';
}

void host_log_clear(void)
{
	host_log_len = 0;
	host_log_buf[0] = '\0';
}

/* ---- kernel: fake clock and delayed work ---- */

int64_t host_now_ms = 1000;
static struct k_work_delayable *works[16];
static int nworks;
static uint32_t work_seq;

static void work_register(struct k_work_delayable *dw)
{
	for (int i = 0; i < nworks; i++) {
		if (works[i] == dw) {
			return;
		}
	}
	works[nworks++] = dw;
}

void k_work_init_delayable(struct k_work_delayable *dw, k_work_handler_t handler)
{
	memset(dw, 0, sizeof(*dw));
	dw->work.handler = handler;
	work_register(dw);
}

int k_work_reschedule(struct k_work_delayable *dw, k_timeout_t delay)
{
	work_register(dw); /* K_WORK_DELAYABLE_DEFINE's */
	dw->pending = true;
	dw->due = host_now_ms + delay.ms;
	dw->seq = ++work_seq;
	return 0;
}

int k_work_reschedule_for_queue(struct k_work_q *q, struct k_work_delayable *dw,
				k_timeout_t delay)
{
	(void)q;
	return k_work_reschedule(dw, delay);
}

int k_work_cancel_delayable(struct k_work_delayable *dw)
{
	dw->pending = false;
	return 0;
}

int64_t k_uptime_get(void)
{
	return host_now_ms;
}

uint32_t k_uptime_get_32(void)
{
	return (uint32_t)host_now_ms;
}

int host_null_work_submits;
bool host_hold_work;
int64_t host_busy_until;
static struct k_work *held_work[8];
static int nheld_work;

int k_work_submit_to_queue(struct k_work_q *q, struct k_work *w)
{
	(void)q;
	if (w->handler == NULL) {
		host_null_work_submits++;
		return -EINVAL;
	}
	if (host_hold_work) {
		for (int i = 0; i < nheld_work; i++) {
			if (held_work[i] == w) {
				return 0; /* already queued */
			}
		}
		if (nheld_work < (int)ARRAY_SIZE(held_work)) {
			held_work[nheld_work++] = w;
		}
		return 1;
	}
	w->handler(w);
	return 1;
}

void host_release_work(void)
{
	host_hold_work = false;
	for (int i = 0; i < nheld_work; i++) {
		held_work[i]->handler(held_work[i]);
	}
	nheld_work = 0;
}

int k_msgq_put(struct k_msgq *q, const void *data, k_timeout_t timeout)
{
	if (q->used == q->max_msgs && timeout.ms != 0 && host_hold_work) {
		/* It waits: the consumer runs once its queue is free. */
		if (host_now_ms < host_busy_until) {
			host_now_ms = host_busy_until;
		}
		host_release_work();
	}
	if (q->used == q->max_msgs) {
		return -ENOMSG;
	}
	memcpy(q->buf + ((q->head + q->used) % q->max_msgs) * q->msg_size, data, q->msg_size);
	q->used++;
	return 0;
}

int k_msgq_get(struct k_msgq *q, void *data, k_timeout_t timeout)
{
	(void)timeout;
	if (q->used == 0) {
		return -ENOMSG;
	}
	memcpy(data, q->buf + q->head * q->msg_size, q->msg_size);
	q->head = (q->head + 1) % q->max_msgs;
	q->used--;
	return 0;
}

void host_advance(int64_t ms)
{
	int64_t end = host_now_ms + ms;

	for (;;) {
		struct k_work_delayable *next = NULL;

		for (int i = 0; i < nworks; i++) {
			if (works[i]->pending && works[i]->due <= end &&
			    (!next || works[i]->due < next->due ||
			     (works[i]->due == next->due && works[i]->seq < next->seq))) {
				next = works[i];
			}
		}
		if (!next) {
			break;
		}
		if (next->due > host_now_ms) {
			host_now_ms = next->due;
		}
		next->pending = false;
		next->work.handler(&next->work);
	}
	host_now_ms = end;
}

/* ---- settings ---- */

struct entry {
	char name[48];
	uint8_t *val;
	size_t len;
};

static struct entry store[32];
static int fail_save_in;
static int fail_read_in;
static int fail_delete_in;
static int fail_deletes_from;
static int list_only = -1;
static int fail_len_in;

void host_settings_clear(void)
{
	for (int i = 0; i < 32; i++) {
		free(store[i].val);
	}
	memset(store, 0, sizeof(store));
	fail_save_in = 0;
	fail_delete_in = 0;
	fail_deletes_from = 0;
	fail_read_in = 0;
	list_only = -1;
	fail_len_in = 0;
}

void host_settings_fail_read(int nth)
{
	fail_read_in = nth;
}

void host_settings_list_only(int n)
{
	list_only = n;
}

void host_settings_fail_len(int nth)
{
	fail_len_in = nth;
}

void host_settings_fail_save(int nth)
{
	fail_save_in = nth;
}

void host_settings_fail_delete(int nth)
{
	fail_delete_in = nth;
}

void host_settings_fail_deletes_from(int nth)
{
	fail_deletes_from = nth;
}

static struct entry *find(const char *name)
{
	for (int i = 0; i < 32; i++) {
		if (store[i].val && strcmp(store[i].name, name) == 0) {
			return &store[i];
		}
	}
	return NULL;
}

int settings_save_one(const char *name, const void *value, size_t len)
{
	if (fail_save_in > 0 && --fail_save_in == 0) {
		return -EIO;
	}
	struct entry *e = find(name);

	if (!e) {
		for (int i = 0; i < 32 && !e; i++) {
			if (!store[i].val) {
				e = &store[i];
			}
		}
		if (!e) {
			return -ENOSPC;
		}
		strncpy(e->name, name, sizeof(e->name) - 1);
	} else {
		free(e->val);
	}
	e->val = malloc(len ? len : 1);
	memcpy(e->val, value, len);
	e->len = len;
	return 0;
}

int settings_delete(const char *name)
{
	if (fail_delete_in > 0 && --fail_delete_in == 0) {
		return -EIO;
	}
	if (fail_deletes_from == 1) {
		return -EIO; /* the nth delete and every one after it */
	}
	if (fail_deletes_from > 1) {
		fail_deletes_from--;
	}
	struct entry *e = find(name);

	if (e) {
		free(e->val);
		memset(e, 0, sizeof(*e));
	}
	return 0;
}

struct rd {
	const struct entry *e;
};

static ssize_t read_cb(void *arg, void *data, size_t len)
{
	struct rd *r = arg;
	size_t n = len < r->e->len ? len : r->e->len;

	if (fail_read_in > 0 && --fail_read_in == 0) {
		return -EIO;
	}
	memcpy(data, r->e->val, n);
	return (ssize_t)n;
}

int settings_load_subtree_direct(const char *subtree, settings_load_direct_cb cb, void *param)
{
	size_t sl = strlen(subtree);
	int listed = 0;

	for (int i = 0; i < 32; i++) {
		struct entry *e = &store[i];

		if (!e->val || strncmp(e->name, subtree, sl) != 0) {
			continue;
		}
		const char *rest = NULL;

		if (e->name[sl] == '/') {
			rest = &e->name[sl + 1];
		} else if (e->name[sl] != '\0') {
			continue;
		}
		struct rd r = {.e = e};

		if (list_only >= 0 && listed++ >= list_only) {
			break;
		}
		cb(rest, e->len, read_cb, &r, param);
	}
	return 0;
}

ssize_t settings_get_val_len(const char *name)
{
	if (fail_len_in > 0 && --fail_len_in == 0) {
		return -EIO;
	}
	struct entry *e = find(name);

	return e ? (ssize_t)e->len : 0;
}

int host_settings_len(const char *name)
{
	struct entry *e = find(name);

	return e ? (int)e->len : -1;
}

const void *host_settings_get(const char *name)
{
	struct entry *e = find(name);

	return e ? e->val : NULL;
}

int host_settings_count(void)
{
	int n = 0;

	for (int i = 0; i < 32; i++) {
		n += store[i].val != NULL;
	}
	return n;
}

/* ---- firmware fakes ---- */

struct host_note host_notes[HOST_MAX_NOTES];
int host_nnotes;
uint16_t host_mtu = 185;
int host_disconnects;
int host_adv_refreshes;
int host_link_refreshes;
bool host_pair_led;
bool host_encrypted = true;
int host_notify_skip;
int host_notify_fail;
int host_notify_wait_ms;
int host_sw0_interrupt; /* shim/zephyr/drivers/gpio.h */
bool host_notify_unsubscribed;
static struct k_work_q app_q;

void host_notes_clear(void)
{
	host_nnotes = 0;
}

static void note(uint8_t ch, const uint8_t *buf, size_t len)
{
	if (host_nnotes < HOST_MAX_NOTES) {
		struct host_note *n = &host_notes[host_nnotes++];

		n->ch = ch;
		n->len = (uint16_t)len;
		memcpy(n->data, buf, len);
	}
}

/* The transport's numbering and sent callbacks (mg_transport_notify_went()):
 * each notification goes out as it's queued, unless host_notify_hold keeps
 * Link setup's queued (host_notify_send() lets them go). */
bool host_notify_hold;
static uint32_t ord_last[MG_ATT_CHAN_COUNT], sent_ord[MG_ATT_CHAN_COUNT];
static uint32_t follow_first[MG_ATT_CHAN_COUNT];
static bool follow_dropped[MG_ATT_CHAN_COUNT];
static struct k_work *follow_work[MG_ATT_CHAN_COUNT];

int mg_transport_notify(enum mg_att_chan ch, const uint8_t *buf, size_t len, k_timeout_t wait)
{
	(void)wait;
	if (len + 3 > (size_t)host_mtu) {
		return -EMSGSIZE;
	}
	host_now_ms += host_notify_wait_ms; /* it waited that long for a buffer */
	note(ch, buf, len);
	ord_last[ch]++;
	if (!(host_notify_hold && ch == MG_ATT_SETUP)) {
		sent_ord[ch] = ord_last[ch]; /* out at once: nothing waits to be told */
	}
	return 0;
}

uint32_t mg_transport_notify_next(enum mg_att_chan ch)
{
	return ord_last[ch] + 1;
}

void mg_transport_notify_follow(enum mg_att_chan ch, uint32_t first, struct k_work *w)
{
	follow_first[ch] = first;
	follow_dropped[ch] = false;
	follow_work[ch] = w;
}

int mg_transport_notify_went(enum mg_att_chan ch, uint32_t first, uint32_t last)
{
	return first != follow_first[ch] || follow_dropped[ch] ? -EIO
	       : (int32_t)(sent_ord[ch] - last) >= 0	     ? 1
							     : 0;
}

void host_notify_send(int n, bool drop)
{
	const enum mg_att_chan ch = MG_ATT_SETUP;

	while (n-- > 0 && sent_ord[ch] != ord_last[ch]) {
		uint32_t ord = ++sent_ord[ch];
		bool f = follow_work[ch] && (int32_t)(ord - follow_first[ch]) >= 0;

		if (drop && f) {
			follow_dropped[ch] = true;
		}
		if (f) {
			k_work_submit_to_queue(mg_app_wq(), follow_work[ch]);
		}
	}
}

uint16_t mg_transport_att_mtu(void)
{
	return host_mtu;
}

bool mg_transport_link_up(void)
{
	return true;
}

bool mg_transport_att_ok(void)
{
	return true;
}

void mg_transport_disconnect(void)
{
	host_disconnects++;
}

uint32_t host_conn_gen;

uint32_t mg_transport_conn_gen(void)
{
	return host_conn_gen;
}

bool mg_transport_encrypted(void)
{
	return host_encrypted;
}

struct k_work_q *mg_app_wq(void)
{
	return &app_q;
}

const char *mg_app_version(void)
{
	return "1.0.0";
}

int host_adv_boosts; /* mg_transport_adv_boost */
int host_owner_forgets;

void mg_app_owner_forget(void)
{
	host_owner_forgets++;
}

int host_crash_forgets;

void mg_app_crash_forget(void)
{
	host_crash_forgets++;
}


void mg_transport_adv_boost(void)
{
	host_adv_boosts++;
}

void mg_ble_refresh_advertising(void)
{
	host_adv_refreshes++;
}

int host_proof_challenges; /* mg_core_proof_challenge */

/* mg_button.c's, where a test links it (test_button): the prompts arm the
 * button's queue here. */
int host_button_flushes;
__attribute__((weak)) void mg_button_flush_injected(enum mg_button_prompt p)
{
	(void)p;
	host_button_flushes++;
}

int host_proof_results; /* mg_core_proof_result */
void mg_core_proof_result(bool matched)
{
	(void)matched;
	host_proof_results++;
}

void mg_core_proof_challenge(void)
{
	host_proof_challenges++;
}

void mg_core_output_revoked(void)
{
}

void mg_core_link_refresh(void)
{
	host_link_refreshes++;
}

/* mg_led.c's, where a test links it (test_button). */
int host_led_events[4];

__attribute__((weak)) void mg_led_event(enum mg_led_event e)
{
	if ((unsigned int)e < 4) {
		host_led_events[e]++;
	}
}

__attribute__((weak)) void mg_led_set(uint32_t flag, bool on)
{
	if (flag == MG_LED_PAIR_PENDING) {
		host_pair_led = on;
	}
}

int mg_session_send_control(const uint8_t *buf, size_t len)
{
	return mg_session_try_control(buf, len);
}

int mg_session_try_control(const uint8_t *buf, size_t len)
{
	if (host_notify_unsubscribed) {
		return -ENOTCONN;
	}
	if (host_notify_skip > 0) {
		host_notify_skip--;
	} else if (host_notify_fail > 0) {
		host_notify_fail--;
		return -ENOMEM;
	}
	if (len > (size_t)host_mtu - 3) {
		return -EMSGSIZE;
	}
	note(MG_ATT_CONTROL, buf, len);
	return 0;
}

void mg_core_send_error(uint8_t cmd, uint16_t code, const char *log)
{
	uint8_t b[5] = {mg_command_error, cmd, mg_error_data_code, (uint8_t)code,
			(uint8_t)(code >> 8)};

	(void)log;
	note(MG_ATT_CONTROL, b, sizeof(b));
}

int host_drops; /* mg_session_count_drop */

void mg_session_count_drop(const char *what)
{
	(void)what;
	host_drops++;
}

int host_urgent_notes; /* mg_session_send_urgent / mg_core_send_error_urgent */

int mg_core_send_error_urgent(uint8_t cmd, uint16_t code, const char *log)
{
	host_urgent_notes++;
	mg_core_send_error(cmd, code, log);
	return 0;
}

int mg_session_send_urgent(const uint8_t *buf, size_t len)
{
	host_urgent_notes++;
	return mg_session_send_control(buf, len);
}

/* ---- connection parameters (mg_connparam.c isn't built here) ---- */

#include "mg_connparam.h"

unsigned int host_connparam_holds;

void mg_connparam_hold(unsigned int bit, bool on)
{
	host_connparam_holds = on ? (host_connparam_holds | bit) : (host_connparam_holds & ~bit);
}
