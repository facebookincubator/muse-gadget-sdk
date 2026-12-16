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
 * The MFRC522 NFC reader: UART protocol (A1/A0 pulled low through R90/R91; R87/R88 for I2C/SPI not
 * fitted), its TXD (D7) to UART1_RXD = P1 through R94, RXD (pin 24) from UART1_TXD = P0 through R95.
 * VCC_NFC is LDO_3V3 through R85 (0R). NRST has only R86's pull-up (no GPIO: soft reset only). NFC_IRQ (P53),
 * NFC_MX (P54) and NFC_DTRQ (P55) are left alone: the reader is polled. The antenna is on the P2
 * U.FL connector: the reader answers without one, cards don't.
 *
 * UART protocol (datasheet 8.1.3): a read sends the address with bit 7 set and gets the value back;
 * a write sends the address, waits for its echo, then sends the value. 9600 baud after power-up or a
 * soft reset; SerialSpeedReg takes it to 115200.
 *
 * The task polls with the field on only for each look (5 ms to power the card, then WUPA and select:
 * ~10-30 ms at 115200), so a card on the reader is seen within poll_ms and reported once.
 */
#include <stdio.h>
#include <string.h>

#include <components/log.h>
#include <driver/uart.h>
#include <os/os.h>

#include "bk_private/bk_uart.h"

#include "aitoy_storage.h"
#include "aitoy_ui.h"
#include "ait_storage_priv.h"
#include "ait_text.h"
#include "mg_bk.h"

#define TAG "ait.nfc"
#define NFC_UART UART_ID_1
#define POLL_MS_DEFAULT 300
#define GONE_MS 700
#define FIELD_SETTLE_MS 5
#define RING 64

static struct {
	beken_semaphore_t rx_sem, wake;
	beken_mutex_t lock;
	beken_thread_t task;
	volatile uint8_t ring[RING];
	volatile uint32_t head, tail;
	uint32_t baud;
	bool uart_up;
	ait_rc522_io_t io;
	aitoy_nfc_info_t info;
	ait_nfc_tag_t last;     /* the last card tapped: the owner's data (nfc.last) */
	bool have_last;
	uint32_t last_gen;      /* the setup's owner generation it was read under (mg_bk_setup_owner_gen) */
	ait_nfc_track_t track;
	volatile bool scan_now, probe_now;
	bool eyes;
	int io_errors;
} N = { .eyes = true };

/* ---- UART1 ---- */
static void rx_isr(uart_id_t id, void *param)
{
	(void)id;
	(void)param;
	uint8_t c;
	while (uart_read_byte_ex(NFC_UART, &c) != -1) {
		uint32_t next = (N.head + 1) % RING;
		if (next != N.tail) {
			N.ring[N.head] = c;
			N.head = next;
		}
	}
	rtos_set_semaphore(&N.rx_sem);
}

static void flush_rx(void)
{
	N.tail = N.head;
	while (rtos_get_semaphore(&N.rx_sem, 0) == BK_OK) {
	}
}

static int get_byte(uint8_t *c, uint32_t timeout_ms)
{
	uint32_t t0 = rtos_get_time();
	for (;;) {
		if (N.tail != N.head) {
			*c = N.ring[N.tail];
			N.tail = (N.tail + 1) % RING;
			return 0;
		}
		uint32_t el = rtos_get_time() - t0;
		if (el >= timeout_ms) {
			return -1;
		}
		rtos_get_semaphore(&N.rx_sem, timeout_ms - el);
	}
}

static uint32_t byte_timeout(void)
{
	return N.baud >= 115200 ? 4 : 12;
}

static int rd(void *ctx, uint8_t reg, uint8_t *val)
{
	(void)ctx;
	uint8_t a = (uint8_t)(0x80 | (reg & 0x3F));
	flush_rx();
	bk_uart_write_bytes(NFC_UART, &a, 1);
	return get_byte(val, byte_timeout());
}

static int wr(void *ctx, uint8_t reg, uint8_t v)
{
	(void)ctx;
	uint8_t a = (uint8_t)(reg & 0x3F), e = 0;
	flush_rx();
	bk_uart_write_bytes(NFC_UART, &a, 1);
	if (get_byte(&e, byte_timeout()) || e != a) {
		return -1;
	}
	bk_uart_write_bytes(NFC_UART, &v, 1);
	return 0;
}

static void sleep_ms(void *ctx, uint32_t ms)
{
	(void)ctx;
	rtos_delay_milliseconds(ms);
}

static uint32_t now_ms(void *ctx)
{
	(void)ctx;
	return rtos_get_time();
}

static int uart_up(uint32_t baud)
{
	if (N.uart_up) {
		if (baud != N.baud) {
			bk_uart_wait_tx_over(NFC_UART);
			bk_uart_set_baud_rate(NFC_UART, baud);
			N.baud = baud;
		}
		return 0;
	}
	uart_config_t cfg = { 0 };
	cfg.baud_rate = baud;
	cfg.data_bits = UART_DATA_8_BITS;
	cfg.parity = UART_PARITY_NONE;
	cfg.stop_bits = UART_STOP_BITS_1;
	cfg.flow_ctrl = UART_FLOWCTRL_DISABLE;
	cfg.src_clk = UART_SCLK_XTAL_26M;
	if (bk_uart_init(NFC_UART, &cfg) != BK_OK) {
		return -1;
	}
	bk_uart_disable_sw_fifo(NFC_UART);
	bk_uart_register_rx_isr(NFC_UART, rx_isr, NULL);
	bk_uart_set_rx_full_threshold(NFC_UART, 1);
	bk_uart_enable_rx_interrupt(NFC_UART);
	N.uart_up = true;
	N.baud = baud;
	return 0;
}

static void uart_down(void)
{
	if (!N.uart_up) {
		return;
	}
	bk_uart_disable_rx_interrupt(NFC_UART);
	bk_uart_register_rx_isr(NFC_UART, NULL, NULL);
	bk_uart_deinit(NFC_UART);
	N.uart_up = false;
}

/* VersionReg at the current speed: twice, the first answer may be stale line noise. */
static int version_at(uint32_t baud, uint8_t *v)
{
	if (uart_up(baud)) {
		return -1;
	}
	uint8_t a = 0, b = 0;
	rtos_delay_milliseconds(2);
	if (rd(NULL, RC_VERSION, &a) || rd(NULL, RC_VERSION, &b) || a != b || b == 0x00 || b == 0xFF) {
		return -1;
	}
	*v = b;
	return 0;
}

static bool scratch_ok(void)
{
	uint8_t v = 0;
	return !wr(NULL, RC_TRELOAD_L, 0x5A) && !rd(NULL, RC_TRELOAD_L, &v) && v == 0x5A;
}

/* Finds the reader at 9600 or 115200, soft-resets it, moves it to 115200 and sets it up. */
static int probe(void)
{
	uint8_t v = 0;
	if (version_at(9600, &v) && version_at(115200, &v)) {
		uart_down();
		return -1;
	}
	wr(NULL, RC_COMMAND, RC_CMD_SOFTRESET);
	rtos_delay_milliseconds(50);
	if (version_at(9600, &v) && version_at(115200, &v)) {
		uart_down();
		return -2;
	}
	if (N.baud != 115200) {
		if (!wr(NULL, RC_SERIALSPEED, RC_SPEED_115200)) {
			rtos_delay_milliseconds(2);
			if (version_at(115200, &v) && version_at(9600, &v)) {
				uart_down();
				return -3;
			}
		}
	}
	if (!scratch_ok() || ait_rc522_setup(&N.io)) {
		uart_down();
		return -4;
	}
	N.info.version = v;
	N.info.baud = N.baud;
	return 0;
}

const char *aitoy_nfc_state_name(uint8_t s)
{
	switch (s) {
	case AITOY_NFC_STARTING:
		return "starting";
	case AITOY_NFC_READY:
		return "ready";
	case AITOY_NFC_ABSENT:
		return "absent";
	case AITOY_NFC_OFF:
		return "off";
	default:
		return "?";
	}
}

/* ---- reporting ---- */
static void say_tag(const char *what, const ait_nfc_tag_t *t)
{
	char uid[24], line[300];
	size_t n = 0;
	if (!ait_owner_log_ok()) {
		BK_LOGI(TAG, "@nfc %s %s (its UID and records stay off the log while an unproven central is connected)\r\n",
			what, ait_tag_type_name(t->type));
		return;
	}
	ait_uid_hex(&t->card, uid);
	n += (size_t)snprintf(line + n, sizeof(line) - n, "@nfc %s %s %s (atqa %02X%02X sak %02X)", what, uid,
			      ait_tag_type_name(t->type), t->card.atqa[0], t->card.atqa[1], t->card.sak);
	if (t->ndef == 0) {
		n += (size_t)snprintf(line + n, sizeof(line) - n, ", %d record%s", t->nrec, t->nrec == 1 ? "" : "s");
		for (int i = 0; i < t->nrec && i < AIT_NFC_MAX_REC && n < sizeof(line) - 8; i++) {
			const ait_ndef_record_t *r = &t->rec[i];
			n += (size_t)snprintf(line + n, sizeof(line) - n, "%s %s%s%s \"%.*s\"%s", i ? ";" : ":",
					      ait_ndef_kind_name(r->kind), r->lang[0] ? " " : "", r->lang,
					      (int)ait_utf8_cut(r->value, 60), r->value, r->truncated ? "..." : "");
		}
	} else if (t->ndef == AIT_NDEF_NONE) {
		snprintf(line + n, sizeof(line) - n, ", no NDEF");
	} else if (t->ndef == 1) {
		snprintf(line + n, sizeof(line) - n, ", UID only");
	} else {
		snprintf(line + n, sizeof(line) - n, ", NDEF unread (%d)", t->ndef);
	}
	BK_LOGI(TAG, "%s\r\n", line);
}

static void eyes_feedback(const ait_nfc_tag_t *t)
{
	char cap[44];
	cap[0] = 0;
	for (int i = 0; i < t->nrec && i < AIT_NFC_MAX_REC; i++) {
		if (t->rec[i].kind == AIT_NDEF_TEXT && t->rec[i].value[0]) {
			snprintf(cap, sizeof(cap), "%.*s", (int)ait_utf8_cut(t->rec[i].value, sizeof(cap) - 1), t->rec[i].value);
			break;
		}
	}
	if (!cap[0]) {
		char uid[24];
		ait_uid_hex(&t->card, uid);
		size_t l = strlen(uid);
		snprintf(cap, sizeof(cap), "Card %s", l > 4 ? uid + l - 4 : uid);
	}
	aitoy_ui_bounce();
	aitoy_ui_caption(cap, 2500);
}

static void poll_once(bool force)
{
	ait_picc_t c;
	int r;
	uint32_t gen = mg_bk_setup_owner_gen();   /* the owner this read is for, taken before it starts */
	N.info.polls++;
	if (ait_rc522_antenna(&N.io, true)) {
		r = AIT_RC_IO;
	} else {
		rtos_delay_milliseconds(FIELD_SETTLE_MS);
		r = ait_nfc_find(&N.io, &c);
	}
	bool fresh = r == AIT_RC_OK && (force || !N.track.present || !ait_picc_same(&N.track.card, &c));
	static ait_nfc_tag_t tag;       /* the NFC task's own */
	if (fresh) {
		ait_nfc_read(&N.io, &c, &tag);
		N.info.reads++;
	}
	ait_rc522_antenna(&N.io, false);
	if (r == AIT_RC_IO) {
		N.info.errors++;
		if (++N.io_errors == 3) {
			BK_LOGW(TAG, "@nfc the reader stopped answering; still trying\r\n");
		}
		return;
	}
	if (N.io_errors >= 3) {
		BK_LOGI(TAG, "@nfc the reader answers again\r\n");
	}
	N.io_errors = 0;
	int ev = ait_nfc_track(&N.track, r == AIT_RC_OK ? &c : NULL, rtos_get_time());
	if (ev == AIT_NFC_EV_ARRIVED || (force && fresh)) {
		/* kept only for the owner it was read for: an owner change that landed during the read (its forget already
		 * ran) drops it, with no log line or eyes. The owner lock before N.lock, as the forget takes them, and held
		 * through the log line and the eyes: no owner change lands before they're out. */
		mg_bk_setup_owner_lock();
		bool stale = gen != mg_bk_setup_owner_gen();
		rtos_lock_mutex(&N.lock);
		if (!stale) {
			N.last = tag;
			N.have_last = true;
			N.last_gen = gen;
		}
		if (ev == AIT_NFC_EV_ARRIVED) {
			N.info.seq++;
			N.info.last_ms = rtos_get_time();
		}
		N.info.present = true;
		rtos_unlock_mutex(&N.lock);
		if (stale) {
			mg_bk_setup_owner_unlock();
			memset(&tag, 0, sizeof(tag));
			BK_LOGI(TAG, "@nfc a card read just before an owner change: dropped\r\n");
			return;
		}
		say_tag(ev == AIT_NFC_EV_ARRIVED ? "card" : "scan", &tag);
		if (ev == AIT_NFC_EV_ARRIVED && N.eyes) {
			eyes_feedback(&tag);
		}
		mg_bk_setup_owner_unlock();
	} else if (ev == AIT_NFC_EV_LEFT) {
		/* the card's UID only for the owner it was read for, and out before any owner change lands */
		char uid[24] = "";
		mg_bk_setup_owner_lock();
		rtos_lock_mutex(&N.lock);
		if (N.have_last && N.last_gen == mg_bk_setup_owner_gen() && ait_owner_log_ok()) {
			ait_uid_hex(&N.last.card, uid);
		}
		rtos_unlock_mutex(&N.lock);
		N.info.present = false;
		BK_LOGI(TAG, "@nfc card %s%sleft\r\n", uid, uid[0] ? " " : "");
		mg_bk_setup_owner_unlock();
	} else if (force && r == AIT_RC_TIMEOUT) {
		BK_LOGI(TAG, "@nfc scan: no card on the reader\r\n");
	} else if (force && r != AIT_RC_OK) {
		BK_LOGI(TAG, "@nfc scan: a card answered but didn't select (%d)\r\n", r);
	}
}

static void nfc_task(beken_thread_arg_t arg)
{
	(void)arg;
	for (;;) {
		if (N.info.state == AITOY_NFC_STARTING || N.probe_now) {
			N.probe_now = false;
			int r = probe();
			if (r) {
				N.info.state = AITOY_NFC_ABSENT;
				BK_LOGW(TAG, "@nfc absent: no MFRC522 answer on UART1 (P0 TX, P1 RX) at 9600 or 115200 (%d): "
					"not fitted, or strapped for I2C/SPI (R90/R91 select UART)\r\n", r);
			} else {
				N.info.state = N.info.poll_ms ? AITOY_NFC_READY : AITOY_NFC_OFF;
				BK_LOGI(TAG, "@nfc %s (0x%02X) on UART1 at %u baud, polling every %u ms\r\n",
					ait_rc522_version_name(N.info.version), N.info.version, (unsigned)N.baud,
					(unsigned)N.info.poll_ms);
			}
		}
		bool ready = N.info.state == AITOY_NFC_READY || (N.info.state == AITOY_NFC_OFF && N.scan_now);
		if (!ready) {
			if (N.scan_now) {
				N.scan_now = false;
				BK_LOGI(TAG, "@nfc scan: no reader (%s)\r\n", aitoy_nfc_state_name(N.info.state));
			}
			rtos_get_semaphore(&N.wake, BEKEN_WAIT_FOREVER);
			continue;
		}
		bool force = N.scan_now;
		N.scan_now = false;
		poll_once(force);
		uint32_t wait = N.info.state == AITOY_NFC_READY ? N.info.poll_ms : BEKEN_WAIT_FOREVER;
		rtos_get_semaphore(&N.wake, wait);
	}
}

void ait_nfc_start(void)
{
	if (N.task) {
		return;
	}
	N.io.rd = rd;
	N.io.wr = wr;
	N.io.sleep_ms = sleep_ms;
	N.io.now_ms = now_ms;
	N.io.ctx = NULL;
	N.info.poll_ms = POLL_MS_DEFAULT;
	ait_nfc_track_init(&N.track, GONE_MS);
	if (rtos_init_semaphore(&N.rx_sem, 1) != BK_OK || rtos_init_semaphore(&N.wake, 1) != BK_OK ||
	    rtos_init_mutex(&N.lock) != BK_OK) {
		BK_LOGE(TAG, "no semaphores\r\n");
		return;
	}
	if (rtos_create_thread(&N.task, AIT_PRIO_NFC, "ait_nfc", nfc_task, 4096, NULL) != BK_OK) {
		BK_LOGE(TAG, "no task\r\n");
	}
}

void ait_nfc_scan(void)
{
	N.scan_now = true;
	if (N.wake) {
		rtos_set_semaphore(&N.wake);
	}
}

void ait_nfc_probe(void)
{
	N.probe_now = true;
	if (N.wake) {
		rtos_set_semaphore(&N.wake);
	}
}

void ait_nfc_set_poll(uint32_t ms)
{
	N.info.poll_ms = ms;
	if (N.info.state == AITOY_NFC_READY || N.info.state == AITOY_NFC_OFF) {
		N.info.state = ms ? AITOY_NFC_READY : AITOY_NFC_OFF;
	}
	if (N.wake) {
		rtos_set_semaphore(&N.wake);
	}
}

void aitoy_nfc_info(aitoy_nfc_info_t *out)
{
	if (N.lock) {
		rtos_lock_mutex(&N.lock);
	}
	*out = N.info;
	if (N.lock) {
		rtos_unlock_mutex(&N.lock);
	}
}

/* Only the owner it was read under gets it: an owner change forgets it (ait_nfc_forget_owner), and one that lands
 * before that runs already hides it. */
bool aitoy_nfc_last(ait_nfc_tag_t *out)
{
	if (!N.lock) {
		return false;
	}
	rtos_lock_mutex(&N.lock);
	bool ok = N.have_last && N.last_gen == mg_bk_setup_owner_gen();
	if (ok) {
		*out = N.last;
	}
	rtos_unlock_mutex(&N.lock);
	return ok;
}

void ait_nfc_forget_owner(void)
{
	if (!N.lock) {
		return;
	}
	rtos_lock_mutex(&N.lock);
	N.have_last = false;
	memset(&N.last, 0, sizeof(N.last));
	rtos_unlock_mutex(&N.lock);
}

void aitoy_nfc_set_eyes(bool on)
{
	N.eyes = on;
}
