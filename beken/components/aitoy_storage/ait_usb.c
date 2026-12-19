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
 * The chip's own USB port (USB_DP/USB_DM, pins 39/40; the Type-C USB1 with 5.1K CC pull-downs, so a
 * device port; USB2 is the CH340 on UART0, untouched).
 *
 * A composite full-speed device on the SDK's CherryUSB device stack:
 *   - CDC-ACM serial console: every line runs as a console word (the UART shell's words, mg.reboot
 *     included) and the AP's log comes back on it; a host setting 1200 baud restarts the chip (a way
 *     back to the UART download: the BootROM's download window opens at that reset), unless an update,
 *     a recording or a capture is under way; once it is decided, none of them starts before the reset.
 *   - USB mass storage: the SD NAND, only while lent ("usb disk on" from a wired console or a proven
 *     central; FatFs here lets go of it first); otherwise the disk reports no medium.
 * It comes up the first time USB power shows on 5V_DET (P51) and stays up.
 */
#include <stdio.h>
#include <string.h>

#include <components/log.h>
#include <components/shell_task.h>
#include <components/system.h>
#include <components/usb.h>
#include <components/usb_types.h>
#include <driver/gpio.h>
#include <os/mem.h>
#include <os/os.h>

#include <components/cherryusb/usbd_core.h>
#include <components/cherryusb/usb_cdc.h>
#include <components/cherryusb/usb_msc.h>

#include "aitoy_motion.h"
#include "aitoy_voice.h"
#include "mg_bk.h"
#include "mg_bk_ota.h"

#include "aitoy_storage.h"
#include "ait_msc.h"
#include "ait_storage_priv.h"
#include "ait_text.h"

#define TAG "ait.usb"
#define GPIO_5V_DET GPIO_51

#define EP_CDC_INT 0x81
#define EP_CDC_OUT 0x02
#define EP_CDC_IN 0x82
#define EP_MSC_OUT 0x03
#define EP_MSC_IN 0x83
#define MPS 64

/* The device IDs. A release build keeps the SDK's own default descriptor IDs (its CherryUSB mass storage class,
 * usbd_msc.c: 0000:0000), not a shared test pair; a bench build the pid.codes test pair 1209:0001. Hosts take the
 * console and the disk by their interface classes either way. Every unit has its own serial number. */
#if MG_BK_RELEASE
#define USB_VID 0x0000
#define USB_PID 0x0000
#else
#define USB_VID 0x1209
#define USB_PID 0x0001
#endif

#define TX_RING 4096
#define RX_RING 512
#define TX_CHUNK 512

#define CONFIG_LEN (9 + CDC_ACM_DESCRIPTOR_LEN + MSC_DESCRIPTOR_LEN)

static const uint8_t s_head[] = {
	USB_DEVICE_DESCRIPTOR_INIT(USB_2_0, 0xEF, 0x02, 0x01, USB_VID, USB_PID, 0x0100, 0x01),
	USB_CONFIG_DESCRIPTOR_INIT(CONFIG_LEN, 0x03, 0x01, USB_CONFIG_BUS_POWERED, 100),
	CDC_ACM_DESCRIPTOR_INIT(0x00, EP_CDC_INT, EP_CDC_OUT, EP_CDC_IN, MPS, 0x00),
	MSC_DESCRIPTOR_INIT(0x02, EP_MSC_OUT, EP_MSC_IN, 0x00),
};

static struct {
	beken_semaphore_t ev;
	beken_thread_t task;
	uint8_t desc[sizeof(s_head) + 4 + 2 + 2 * 16 + 2 + 2 * 40 + 2 + 2 * 16 + 1];
	bool open, vbus;
	uint32_t vbus_lost_at;
	/* CDC */
	volatile bool configured, dtr, rx_seen, tx_busy, reboot;
	volatile uint32_t reboot_at;
	struct cdc_line_coding coding;
	uint8_t rx_pkt[MPS] __attribute__((aligned(4)));
	volatile uint8_t rx[RX_RING];
	volatile uint32_t rx_head, rx_tail;
	uint8_t tx[TX_RING];
	volatile uint32_t tx_head, tx_tail;
	uint8_t tx_buf[TX_CHUNK] __attribute__((aligned(4)));
	ait_line_t line;
	bool echo;
	uint32_t rx_bytes, tx_bytes, dropped;
	/* MSC */
	volatile bool msc_reset, msc_out, msc_in, eject;
	volatile uint32_t msc_out_n;
	/* the disk's block I/O and its return: a return waits out a block transfer under way, and none runs after it */
	beken_mutex_t io;
	/* one loan or return at a time, whole: its SD request, its wait and U.disk (a new loan never overtakes a return) */
	beken_mutex_t op;
	bool disk;
	uint8_t zero_lun;
} U = { .echo = true, .coding = { 115200, 0, 0, 8 } };

static ait_msc_t s_msc;

static struct usbd_interface s_if_cdc, s_if_data, s_if_msc;
static struct usbd_endpoint s_ep_cdc_out, s_ep_cdc_in, s_ep_msc_out, s_ep_msc_in;

/* ---- the console's output ring: log lines and replies, oldest dropped when full ---- */
static void tx_push(const void *data, size_t n)
{
	const uint8_t *p = data;
	uint32_t f = rtos_enter_critical();
	for (size_t i = 0; i < n; i++) {
		uint32_t next = (U.tx_head + 1) % TX_RING;
		if (next == U.tx_tail) {
			U.tx_tail = (U.tx_tail + 1) % TX_RING;
			U.dropped++;
		}
		U.tx[U.tx_head] = p[i];
		U.tx_head = next;
	}
	rtos_exit_critical(f);
}

/* The log tap (mg_bk_log_set_tap): every AP log line at INFO and above, any context. Lines end in CR LF
 * on the terminal (some loggers end in LF alone; a line cut at 200 bytes has no end). */
static void log_tap(const char *line, size_t n)
{
	if (!U.open || !n) {
		return;
	}
	size_t from = 0;
	for (size_t i = 0; i < n; i++) {
		if (line[i] == '\n' && (i == 0 || line[i - 1] != '\r')) {
			tx_push(line + from, i - from);
			tx_push("\r", 1);
			from = i;
		}
	}
	tx_push(line + from, n - from);
	if (line[n - 1] != '\n') {
		tx_push("\r\n", 2);
	}
}

static void say(const char *s)
{
	tx_push(s, strlen(s));
}

/* ---- ISR side ---- */
static void cdc_out_cb(uint8_t ep, uint32_t nbytes)
{
	(void)ep;
	for (uint32_t i = 0; i < nbytes && i < MPS; i++) {
		uint32_t next = (U.rx_head + 1) % RX_RING;
		if (next != U.rx_tail) {
			U.rx[U.rx_head] = U.rx_pkt[i];
			U.rx_head = next;
		}
	}
	U.rx_seen = true;
	usbd_ep_start_read(EP_CDC_OUT, U.rx_pkt, MPS);
	rtos_set_semaphore(&U.ev);
}

static void cdc_in_cb(uint8_t ep, uint32_t nbytes)
{
	(void)ep;
	U.tx_bytes += nbytes;
	U.tx_busy = false;
	rtos_set_semaphore(&U.ev);
}

static void msc_out_cb(uint8_t ep, uint32_t nbytes)
{
	(void)ep;
	U.msc_out_n = nbytes;
	U.msc_out = true;
	rtos_set_semaphore(&U.ev);
}

static void msc_in_cb(uint8_t ep, uint32_t nbytes)
{
	(void)ep;
	(void)nbytes;
	U.msc_in = true;
	rtos_set_semaphore(&U.ev);
}

static int cdc_request(struct usb_setup_packet *setup, uint8_t **data, uint32_t *len)
{
	switch (setup->bRequest) {
	case CDC_REQUEST_SET_LINE_CODING:
		if (setup->wLength >= 7) {
			memcpy(&U.coding, *data, 7);
			if (U.coding.dwDTERate == 1200) {
				U.reboot = true;        /* the 1200-baud touch */
				U.reboot_at = rtos_get_time();
				rtos_set_semaphore(&U.ev);
			}
		}
		*len = 0;
		return 0;
	case CDC_REQUEST_GET_LINE_CODING:
		*data = (uint8_t *)&U.coding;
		*len = 7;
		return 0;
	case CDC_REQUEST_SET_CONTROL_LINE_STATE:
		U.dtr = (setup->wValue & 0x0001) != 0;
		*len = 0;
		rtos_set_semaphore(&U.ev);
		return 0;
	case CDC_REQUEST_SEND_BREAK:
		*len = 0;
		return 0;
	default:
		return -1;
	}
}

static int msc_request(struct usb_setup_packet *setup, uint8_t **data, uint32_t *len)
{
	switch (setup->bRequest) {
	case MSC_REQUEST_RESET:
		U.msc_reset = true;
		rtos_set_semaphore(&U.ev);
		*len = 0;
		return 0;
	case MSC_REQUEST_GET_MAX_LUN:
		*data = &U.zero_lun;
		*len = 1;
		return 0;
	default:
		return -1;
	}
}

static void cdc_notify(uint8_t event, void *arg)
{
	(void)arg;
	switch (event) {
	case USBD_EVENT_RESET:
		U.configured = false;
		U.dtr = false;
		U.tx_busy = false;
		break;
	case USBD_EVENT_CONFIGURED:
		U.configured = true;
		U.tx_busy = false;
		usbd_ep_start_read(EP_CDC_OUT, U.rx_pkt, MPS);
		rtos_set_semaphore(&U.ev);
		break;
	default:
		break;
	}
}

static void msc_notify(uint8_t event, void *arg)
{
	(void)arg;
	if (event == USBD_EVENT_RESET || event == USBD_EVENT_CONFIGURED) {
		U.msc_reset = true;
		rtos_set_semaphore(&U.ev);
	}
}

/* ---- MSC over the SD NAND ---- */
static uint32_t m_blocks(void *c)
{
	(void)c;
	return U.disk ? ait_sd_blocks() : 0;
}

static int m_read(void *c, uint32_t lba, uint32_t n, uint8_t *buf)
{
	(void)c;
	rtos_lock_mutex(&U.io);
	int r = U.disk ? ait_sd_read_blocks(lba, n, buf) : -1;
	rtos_unlock_mutex(&U.io);
	return r;
}

static int m_write(void *c, uint32_t lba, uint32_t n, const uint8_t *buf)
{
	(void)c;
	rtos_lock_mutex(&U.io);
	int r = U.disk ? ait_sd_write_blocks(lba, n, buf) : -1;
	rtos_unlock_mutex(&U.io);
	return r;
}

static int m_sync(void *c)
{
	(void)c;
	rtos_lock_mutex(&U.io);
	int r = U.disk ? ait_sd_sync() : -1;
	rtos_unlock_mutex(&U.io);
	return r;
}

static void m_eject(void *c)
{
	(void)c;
	U.eject = true;
}

static void m_send(void *c, const uint8_t *buf, uint32_t len)
{
	(void)c;
	usbd_ep_start_write(EP_MSC_IN, buf, len);
}

static void m_recv(void *c, uint8_t *buf, uint32_t len)
{
	(void)c;
	usbd_ep_start_read(EP_MSC_OUT, buf, len);
}

static void m_stall(void *c)
{
	(void)c;
	usbd_ep_set_stall(EP_MSC_IN);
	usbd_ep_set_stall(EP_MSC_OUT);
}

static const ait_msc_io_t s_msc_io = {
	m_blocks, m_read, m_write, m_sync, m_eject, m_send, m_recv, m_stall, NULL, "Muse", "Gadget AIT1 SD", "0100",
};

/* ---- descriptors ---- */
static size_t put_string(uint8_t *p, const char *s)
{
	size_t n = strlen(s);
	p[0] = (uint8_t)(2 + 2 * n);
	p[1] = USB_DESCRIPTOR_TYPE_STRING;
	for (size_t i = 0; i < n; i++) {
		p[2 + 2 * i] = (uint8_t)s[i];
		p[3 + 2 * i] = 0;
	}
	return 2 + 2 * n;
}

static void build_descriptors(void)
{
	char name[40], serial[16];
	const char *mg = mg_bk_name();
	uint8_t mac[6];
	bk_get_mac(mac, MAC_TYPE_BLUETOOTH);
	mac[0] |= 0xC0;         /* the BLE identity address (mg_bk_ble.c identity_init) */
	if (mg && mg[0]) {
		snprintf(name, sizeof(name), "%s", mg);
	} else {
		snprintf(name, sizeof(name), "MuseGadget-%s-%02X%02X%02X", MG_BK_MODEL, mac[3], mac[4], mac[5]);
	}
	snprintf(serial, sizeof(serial), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	size_t n = 0;
	memcpy(U.desc, s_head, sizeof(s_head));
	n += sizeof(s_head);
	U.desc[n++] = 0x04;     /* string 0: US English */
	U.desc[n++] = USB_DESCRIPTOR_TYPE_STRING;
	U.desc[n++] = 0x09;
	U.desc[n++] = 0x04;
	n += put_string(U.desc + n, "Muse Gadgets");
	n += put_string(U.desc + n, name);
	n += put_string(U.desc + n, serial);
	U.desc[n] = 0;
}

static int usb_open(void)
{
	build_descriptors();
	usbd_desc_register(U.desc);

	s_if_cdc.class_interface_handler = cdc_request;
	s_if_cdc.notify_handler = cdc_notify;
	usbd_add_interface(&s_if_cdc);
	usbd_add_interface(&s_if_data);
	s_if_msc.class_interface_handler = msc_request;
	s_if_msc.notify_handler = msc_notify;
	usbd_add_interface(&s_if_msc);

	s_ep_cdc_out.ep_addr = EP_CDC_OUT;
	s_ep_cdc_out.ep_cb = cdc_out_cb;
	s_ep_cdc_in.ep_addr = EP_CDC_IN;
	s_ep_cdc_in.ep_cb = cdc_in_cb;
	s_ep_msc_out.ep_addr = EP_MSC_OUT;
	s_ep_msc_out.ep_cb = msc_out_cb;
	s_ep_msc_in.ep_addr = EP_MSC_IN;
	s_ep_msc_in.ep_cb = msc_in_cb;
	usbd_add_endpoint(&s_ep_cdc_out);
	usbd_add_endpoint(&s_ep_cdc_in);
	usbd_add_endpoint(&s_ep_msc_out);
	usbd_add_endpoint(&s_ep_msc_in);

	ait_msc_init(&s_msc, &s_msc_io);
	bk_err_t r = bk_usb_open(USB_DEVICE_MODE);
	if (r != BK_OK) {
		BK_LOGE(TAG, "@usb open failed (%d)\r\n", r);
		return -1;
	}
	U.open = true;
	mg_bk_log_set_tap(log_tap);
	BK_LOGI(TAG, "@usb up: serial console + disk (%04x:%04x), USB power seen\r\n", USB_VID, USB_PID);
	return 0;
}

/* ---- the task ---- */
static void run_line(char *line)
{
	char out[160];
	char copy[AIT_LINE_MAX + 1];
	snprintf(copy, sizeof(copy), "%s", line);
	out[0] = 0;
	int r = handle_shell_input(line, (int)strlen(line) + 1, out, sizeof(out));
	if (r == 1) {
		char e[AIT_LINE_MAX + 16];
		snprintf(e, sizeof(e), "@? %s\r\n", copy);
		say(e);
	} else if (out[0]) {
		say(out);
	}
}

static void tx_drain(void)
{
	if (!U.configured) {
		return;
	}
	if (!U.dtr && !U.rx_seen) {
		return;         /* nobody has the port open: keep the newest output for when they do */
	}
	if (U.tx_busy || U.tx_tail == U.tx_head) {
		return;
	}
	uint32_t f = rtos_enter_critical();
	uint32_t n = 0;
	while (U.tx_tail != U.tx_head && n < TX_CHUNK) {
		U.tx_buf[n++] = U.tx[U.tx_tail];
		U.tx_tail = (U.tx_tail + 1) % TX_RING;
	}
	if (n % MPS == 0 && n) {
		n--;            /* no transfer of whole packets: it would need a zero-length packet to end */
		U.tx_tail = (U.tx_tail + TX_RING - 1) % TX_RING;
	}
	rtos_exit_critical(f);
	U.tx_busy = true;
	if (usbd_ep_start_write(EP_CDC_IN, U.tx_buf, n) != 0) {
		U.tx_busy = false;
	}
}

/* Under U.op. Gives the card back whenever the SD side has it lent, also when U.disk is already off (a loan
 * that answered late), or always (after a loan that didn't answer in time: the return queues behind it). A
 * return that meets another SD request (-10) is tried again for up to 15 s. */
static void return_locked(const char *why, bool always)
{
	rtos_lock_mutex(&U.io);
	bool was = U.disk;
	U.disk = false;
	rtos_unlock_mutex(&U.io);
	if (!was && !always && !ait_sd_lent()) {
		return;
	}
	if (was) {
		ait_msc_medium_changed(&s_msc);
	}
	ait_sd_sync();
	uint32_t t0 = rtos_get_time();
	int r;
	while ((r = ait_sd_request("return", 15000)) == -10 && rtos_get_time() - t0 < 15000) {
		rtos_delay_milliseconds(50);
	}
	if (r == -10) {
		BK_LOGW(TAG, "@usb disk off (%s): the card stays lent, the SD task is busy (\"usb disk off\" tries again)\r\n",
			why);
	} else {
		BK_LOGI(TAG, "@usb disk off (%s): the card is back here%s\r\n", why,
			r == -11 ? " (still mounting)" : r ? " (mount failed)" : "");
	}
}

void ait_usb_disk_drop(void)
{
	if (!U.io) {
		return;
	}
	rtos_lock_mutex(&U.io);
	bool was = U.disk;
	U.disk = false;
	rtos_unlock_mutex(&U.io);
	if (was) {
		ait_msc_medium_changed(&s_msc);
	}
}

/* ---- a host's 1200-baud restart, against the work it must never cut ---- */

/* Work a restart must never cut (an update from its engine claim, a mic turn, a camera capture) takes a hold as it
 * starts and gives it back when it ends. The USB task decides on a restart only with no hold out, in the same
 * critical section, and from then on, until the reset, no hold is given: that work doesn't start. */
static struct {
	uint32_t holds;
	bool restarting;
} s_rs;

bool aitoy_restart_hold(void)
{
	uint32_t f = rtos_enter_critical();
	bool ok = !s_rs.restarting;
	if (ok) {
		s_rs.holds++;
	}
	rtos_exit_critical(f);
	return ok;
}

void aitoy_restart_release(void)
{
	uint32_t f = rtos_enter_critical();
	if (s_rs.holds) {
		s_rs.holds--;
	}
	rtos_exit_critical(f);
}

/* on: the restart decided, unless a hold is out (false); off: not after all. */
static bool restart_reserve(bool on)
{
	uint32_t f = rtos_enter_critical();
	bool ok = !on || !s_rs.holds;
	if (ok) {
		s_rs.restarting = on;
	}
	rtos_exit_critical(f);
	return ok;
}

/* Why a host's 1200-baud restart can't happen now, or NULL: it never cuts an update (the engine's phase; its claim
 * holds the restart off from before it), a recording (the mic from the talk key's touch-down, or a turn's) or a
 * capture. */
static const char *restart_refused(void)
{
	mg_bk_ota_status_t st;
	mg_bk_ota_status(&st);
	if (st.phase != MG_BK_OTA_IDLE) {
		return "an update is under way";
	}
	if (aitoy_voice_mic_on() || aitoy_leds_privacy_on()) {
		return "the mic or the camera is live";
	}
	return NULL;
}

static void disk_return(const char *why)
{
	rtos_lock_mutex(&U.op);
	return_locked(why, false);
	rtos_unlock_mutex(&U.op);
}

static void usb_task(beken_thread_arg_t arg)
{
	(void)arg;
	uint32_t last_vbus = 0;
	for (;;) {
		rtos_get_semaphore(&U.ev, U.configured ? 20 : 250);
		uint32_t now = rtos_get_time();
		if (now - last_vbus >= 250) {
			last_vbus = now;
			bool vbus = bk_gpio_get_input(GPIO_5V_DET) != 0;
			if (vbus && !U.open) {
				usb_open();
			}
			if (!vbus && U.vbus) {
				U.vbus_lost_at = now;
			}
			U.vbus = vbus;
			if (!vbus && (U.disk || ait_sd_lent()) && now - U.vbus_lost_at > 2000) {
				disk_return("USB power gone");
			}
		}
		if (!U.open) {
			continue;
		}
		if (U.reboot && now - U.reboot_at > 200) {
			/* refused, not kept, when it would cut work: decided only with no hold out (nothing that takes
			 * one starts after that), and the state checked then and again right before the restart, after
			 * the wait that lets the line out */
			U.reboot = false;
			const char *busy = restart_reserve(true) ? restart_refused()
								 : "an update, a recording or a capture is under way";
			if (!busy) {
				BK_LOGI(TAG, "@usb 1200 baud: restarting (the BootROM's UART download window opens at the reset)\r\n");
				rtos_delay_milliseconds(100);
				busy = restart_refused();
			}
			if (busy) {
				restart_reserve(false);
				BK_LOGI(TAG, "@usb 1200 baud: %s: not now\r\n", busy);
			} else {
				mg_bk_store_flush();
				bk_reboot();   /* reserved through it */
			}
		}
		if (U.msc_reset) {
			U.msc_reset = false;
			U.msc_out = U.msc_in = false;
			ait_msc_reset(&s_msc);
		}
		if (U.msc_out) {
			U.msc_out = false;
			ait_msc_out_done(&s_msc, U.msc_out_n);
		}
		if (U.msc_in) {
			U.msc_in = false;
			ait_msc_in_done(&s_msc);
		}
		if (U.eject) {
			U.eject = false;
			disk_return("ejected by the host");
		}
		while (U.rx_tail != U.rx_head) {
			uint8_t c = U.rx[U.rx_tail];
			U.rx_tail = (U.rx_tail + 1) % RX_RING;
			U.rx_bytes++;
			uint8_t e[4];
			size_t en = 0;
			if (ait_line_feed(&U.line, c, U.echo ? e : NULL, &en)) {
				if (en) {
					tx_push(e, en);
				}
				run_line(U.line.buf);
			} else if (en) {
				tx_push(e, en);
			}
		}
		tx_drain();
	}
}

void aitoy_usb_start(void)
{
	if (U.task) {
		return;
	}
	ait_line_init(&U.line);
	ait_storage_words_init();
	if (rtos_init_semaphore(&U.ev, 1) != BK_OK || rtos_init_mutex(&U.io) != BK_OK || rtos_init_mutex(&U.op) != BK_OK) {
		BK_LOGE(TAG, "no semaphore\r\n");
		return;
	}
	if (rtos_create_thread(&U.task, AIT_PRIO_USB, "ait_usb", usb_task, 6144, NULL) != BK_OK) {
		BK_LOGE(TAG, "no task\r\n");
	}
}

void aitoy_usb_info(aitoy_usb_info_t *out)
{
	memset(out, 0, sizeof(*out));
	out->vbus = U.vbus;
	out->open = U.open;
	out->configured = U.configured;
	out->dtr = U.dtr;
	out->disk = U.disk;
	out->rx_bytes = U.rx_bytes;
	out->tx_bytes = U.tx_bytes;
	out->dropped = U.dropped;
	out->disk_reads = s_msc.reads;
	out->disk_writes = s_msc.writes;
}

void ait_usb_set_echo(bool on)
{
	U.echo = on;
}

/* Under U.op. */
static int lend_locked(char *why, size_t cap)
{
	if (U.disk) {
		return 0;
	}
	if (!U.open) {
		snprintf(why, cap, "USB isn't up (no USB power seen yet)");
		return -1;
	}
	char users[64];
	if (ait_sd_users(users, sizeof(users))) {
		snprintf(why, cap, "the card is in use: %s", users);
		return -2;
	}
	/* a Nordic UART line's loan only while the owner it came under holds, checked as the loan is handed to the SD task
	 * and again as that task takes the card */
	int r = ait_sd_request_owned("lend", 10000);
	if (r) {
		snprintf(why, cap, r == -20 ? "the gadget's owner changed since this line came" : r == -3 ? "the card is in use" :
			 r == -1 ? "no card" : "the card didn't let go (%d)", r);
		if (r == -11) {
			return_locked("the loan didn't answer in time", true);   /* a late loan doesn't leave the card lent */
		}
		return -3;
	}
	rtos_lock_mutex(&U.io);
	U.disk = true;
	rtos_unlock_mutex(&U.io);
	ait_msc_medium_changed(&s_msc);
	BK_LOGI(TAG, "@usb disk on: the SD NAND is the USB host's (%u MB); \"usb disk off\" or eject gives it back\r\n",
		(unsigned)(ait_sd_blocks() / 2048));
	return 0;
}

int aitoy_usb_disk(bool on, char *why, size_t cap)
{
	why[0] = 0;
	if (!U.op) {
		snprintf(why, cap, "USB didn't start");
		return on ? -1 : 0;
	}
	rtos_lock_mutex(&U.op);
	int r = 0;
	if (on) {
		r = lend_locked(why, cap);
	} else {
		return_locked("usb disk off", false);
	}
	rtos_unlock_mutex(&U.op);
	return r;
}
