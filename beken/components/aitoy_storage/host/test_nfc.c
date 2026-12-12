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
 * test_nfc: ait_nfc.c's last card (nfc.last's answer, the owner's data) across an owner change, on the core's reader
 * simulation: a card read under one owner isn't handed to the next, whether the change has forgotten it yet
 * (ait_nfc_forget_owner, from aitoy_storage_forget_owner) or not, nor is one the change landed during (its read done,
 * not yet kept); one read under the new owner is. A change waiting for the owner lock lands only after a tap's log line
 * and eyes, and after the line its leaving logs: neither carries the card past it. The file under
 * test is included whole (its state is static); its task isn't started: the test runs its polls. V=1 shows the log.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../ait_nfc.c"
#include "sim_rc522.h"

static int fails, checks;
#define CHECK(c, what)                                                     \
	do {                                                               \
		checks++;                                                  \
		if (!(c)) {                                                \
			fails++;                                           \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, what); \
		}                                                          \
	} while (0)

static char logbuf[16384];   /* every log line, in order */
static size_t log_len;

void host_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(logbuf + log_len, sizeof(logbuf) - log_len, fmt, ap);
	va_end(ap);
	if (getenv("V")) {
		fputs(logbuf + log_len, stdout);
	}
	if (n > 0) {
		log_len += (size_t)n < sizeof(logbuf) - log_len ? (size_t)n : sizeof(logbuf) - 1 - log_len;
	}
}

static void owner_change_waiting(void);

/* ---- one task: the OS layer as no-ops on a clock ---- */
struct host_mutex {
	int held;
};
struct host_sem {
	int count;
};
static uint32_t clock_ms = 1000;

bk_err_t rtos_init_mutex(beken_mutex_t *m)
{
	*m = calloc(1, sizeof(**m));
	return *m ? BK_OK : -1;
}

bk_err_t rtos_lock_mutex(beken_mutex_t *m)
{
	CHECK(!(*m)->held++, "the lock isn't taken twice");
	return BK_OK;
}

bk_err_t rtos_unlock_mutex(beken_mutex_t *m)
{
	(*m)->held--;
	owner_change_waiting();
	return BK_OK;
}

bk_err_t rtos_init_semaphore(beken_semaphore_t *s, int max)
{
	(void)max;
	*s = calloc(1, sizeof(**s));
	return *s ? BK_OK : -1;
}

bk_err_t rtos_get_semaphore(beken_semaphore_t *s, uint32_t ms)
{
	(void)ms;
	return (*s)->count ? ((*s)->count--, BK_OK) : -1;
}

bk_err_t rtos_set_semaphore(beken_semaphore_t *s)
{
	(*s)->count = 1;
	return BK_OK;
}

bk_err_t rtos_create_thread(beken_thread_t *t, uint8_t prio, const char *name, beken_thread_function_t fn,
			    uint32_t stack, beken_thread_arg_t arg)
{
	(void)prio, (void)name, (void)fn, (void)stack, (void)arg;
	*t = (beken_thread_t)1;   /* never run: the test polls */
	return BK_OK;
}

void rtos_delay_milliseconds(uint32_t ms)
{
	clock_ms += ms;
}

uint32_t rtos_get_time(void)
{
	return clock_ms;
}

/* ---- the UART: unused (the reader is the simulation's) ---- */
bk_err_t bk_uart_init(uart_id_t id, const uart_config_t *config) { (void)id, (void)config; return BK_OK; }
bk_err_t bk_uart_deinit(uart_id_t id) { (void)id; return BK_OK; }
bk_err_t bk_uart_set_baud_rate(uart_id_t id, uint32_t baud_rate) { (void)id, (void)baud_rate; return BK_OK; }
bk_err_t bk_uart_write_bytes(uart_id_t id, const void *data, uint32_t size) { (void)id, (void)data, (void)size; return BK_OK; }
bk_err_t bk_uart_wait_tx_over(uart_id_t id) { (void)id; return BK_OK; }
bk_err_t bk_uart_disable_sw_fifo(uart_id_t id) { (void)id; return BK_OK; }
bk_err_t bk_uart_register_rx_isr(uart_id_t id, uart_isr_t isr, void *param) { (void)id, (void)isr, (void)param; return BK_OK; }
bk_err_t bk_uart_set_rx_full_threshold(uart_id_t id, uint8_t t) { (void)id, (void)t; return BK_OK; }
bk_err_t bk_uart_enable_rx_interrupt(uart_id_t id) { (void)id; return BK_OK; }
bk_err_t bk_uart_disable_rx_interrupt(uart_id_t id) { (void)id; return BK_OK; }
int uart_read_byte_ex(uart_id_t id, uint8_t *c) { (void)id, (void)c; return -1; }

/* ---- the rest of the board ---- */
static uint32_t owner_gen = 1;   /* mg_bk_setup_owner_gen */
static int owner_held, captions;
uint32_t mg_bk_setup_owner_gen(void) { return owner_gen; }
void mg_bk_setup_owner_lock(void)
{
	CHECK(!N.lock->held, "the owner lock before N.lock, never inside it");
	owner_held++;
}
void mg_bk_setup_owner_unlock(void)
{
	owner_held--;
	owner_change_waiting();
}
bool ait_owner_log_ok(void) { return true; }
void aitoy_ui_bounce(void) {}
static char caption_text[64];
void aitoy_ui_caption(const char *text, uint32_t ms)
{
	(void)ms;
	captions++;
	snprintf(caption_text, sizeof(caption_text), "%s", text ? text : "");
}

/* A commit on another task, waiting for the owner lock: it runs wherever the NFC task doesn't hold it (at each lock
 * release), as the setup makes one. What either sink got after it is what the next owner sees. */
static bool change_waiting;
static size_t log_at_change;
static int captions_at_change;
static void owner_change_waiting(void)
{
	if (!change_waiting || owner_held || (N.lock && N.lock->held)) {
		return;
	}
	change_waiting = false;
	log_at_change = log_len;
	captions_at_change = captions;
	owner_held++;
	owner_gen++;
	ait_nfc_forget_owner();
	owner_held--;
}

static bool log_after_change_has(const char *s)
{
	return strstr(logbuf + log_at_change, s) != NULL;
}

static bool log_before_change_has(const char *s)
{
	char at = logbuf[log_at_change];
	logbuf[log_at_change] = 0;
	bool has = strstr(logbuf, s) != NULL;
	logbuf[log_at_change] = at;
	return has;
}

/* An owner change as the setup makes one (the generation, then the storage's forget, under the owner lock), landing
 * when the reader's field goes off: after the card was read, before it's kept. */
static ait_rc522_io_t sim_ops;
static bool change_after_read;
static int wr_change(void *ctx, uint8_t reg, uint8_t val)
{
	int rc = sim_ops.wr(ctx, reg, val);
	if (change_after_read && reg == RC_TXCONTROL && !(val & 0x03)) {
		change_after_read = false;
		mg_bk_setup_owner_lock();
		owner_gen++;
		ait_nfc_forget_owner();
		mg_bk_setup_owner_unlock();
	}
	return rc;
}

static bool last_is(const uint8_t *uid, int len)
{
	ait_nfc_tag_t t;
	return aitoy_nfc_last(&t) && t.card.uid_len == len && !memcmp(t.card.uid, uid, (size_t)len);
}

static bool wiped(void)
{
	static const ait_nfc_tag_t zero;
	return !N.have_last && !memcmp(&N.last, &zero, sizeof(zero));
}

int main(void)
{
	static const uint8_t uid_a[7] = {0x04, 0xA1, 0xB2, 0xC3, 0xD4, 0xE5, 0xF6}, uid_b[7] = {0x04, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
	sim_t s;
	sim_tag_t a, b;
	sim_init(&s);
	ait_nfc_start();
	sim_io(&s, &N.io);
	CHECK(ait_rc522_setup(&N.io) == 0, "the reader's setup");
	N.info.state = AITOY_NFC_READY;
	sim_tag_t2(&a, uid_a, NULL, 0, 48);
	sim_tag_t2(&b, uid_b, NULL, 0, 48);

	sim_add(&s, &a);
	poll_once(false);
	CHECK(last_is(uid_a, 7), "a card tapped: nfc.last has it");
	owner_gen++;
	CHECK(!last_is(uid_a, 7), "an owner change not yet told: the former owner's card isn't handed out");
	poll_once(false);
	CHECK(!last_is(uid_a, 7), "the card still on the reader isn't read again for the new owner");
	ait_nfc_forget_owner();
	CHECK(wiped(), "the owner change forgets it, wiped");
	sim_clear(&s);
	clock_ms += 2 * GONE_MS;
	poll_once(false);   /* the card left */
	sim_add(&s, &b);
	clock_ms += 10;
	poll_once(false);
	CHECK(last_is(uid_b, 7), "a card tapped under the new owner: nfc.last has it");
	ait_nfc_forget_owner();
	CHECK(wiped() && !last_is(uid_b, 7), "forgotten at the next owner change, the same generation or not");

	/* an owner change lands between the read and keeping it */
	sim_clear(&s);
	clock_ms += 2 * GONE_MS;
	poll_once(false);
	sim_ops = N.io;
	N.io.wr = wr_change;
	N.eyes = true;
	captions = 0;
	change_after_read = true;
	sim_add(&s, &a);
	clock_ms += 10;
	poll_once(false);
	CHECK(!change_after_read && !last_is(uid_a, 7) && wiped() && !captions && !owner_held,
	      "a read the owner changed under: not kept for the new owner, no eyes");
	sim_clear(&s);
	clock_ms += 2 * GONE_MS;
	poll_once(false);
	sim_add(&s, &a);
	clock_ms += 10;
	poll_once(false);
	CHECK(last_is(uid_a, 7) && captions == 1, "tapped again: read for the new owner");

	/* an owner change waiting for the lock while a card is read, kept, logged and shown, then while it leaves */
	N.io.wr = sim_ops.wr;
	char hex_b[24];
	ait_picc_t pb = {.uid_len = 7};
	memcpy(pb.uid, uid_b, 7);
	ait_uid_hex(&pb, hex_b);
	sim_clear(&s);
	clock_ms += 2 * GONE_MS;
	poll_once(false);
	uint32_t gen_before = owner_gen;
	int captions_start = captions;
	change_waiting = true;
	sim_add(&s, &b);
	clock_ms += 10;
	poll_once(false);
	int captions_before = captions;
	CHECK(!change_waiting && owner_gen == gen_before + 1 && captions == captions_at_change &&
		      !log_after_change_has(hex_b) && wiped(),
	      "a tap's log line and eyes go out before the change lands, never after it");
	CHECK(captions_before == captions_start + 1 && log_before_change_has(hex_b),
	      "(both went out, under the owner it was read for)");
	sim_clear(&s);
	clock_ms += 2 * GONE_MS;
	poll_once(false);
	sim_add(&s, &b);
	clock_ms += 10;
	poll_once(false);   /* read for the owner of now */
	CHECK(last_is(uid_b, 7), "read again for the new owner");
	change_waiting = true;
	sim_clear(&s);
	clock_ms += 2 * GONE_MS;
	poll_once(false);   /* the card leaves */
	CHECK(!change_waiting && !log_after_change_has(hex_b), "the card's leaving names it before the change, never after");
	(void)caption_text;

	printf("%s nfc's last card across an owner change: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
