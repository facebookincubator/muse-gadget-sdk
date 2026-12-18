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
 * The musegadgets BLE glue on Armino's Bluetooth host (bk_ble_gatts_*,
 * bk_ble_gap_*): the GATT table (musegadgets, Link setup, Nordic UART,
 * Battery, Device Information, MCUmgr SMP), advertising (the musegadgets
 * advertisement taking turns with Link setup's until the gadget is set up,
 * from one static random address), and the worker that runs the protocol
 * core (shared with the ESP32 SDK) and Link setup. BLE callbacks only copy
 * what they get onto the worker's queue (a stop_mic only marks its arrival,
 * control_write) and acknowledge a write only once it is there; every
 * protocol call runs on the worker or the voice task under mg_lock
 * (mg_ble_priv.h).
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <components/log.h>
#include <components/system.h>
#include <driver/aon_rtc.h>
#include <driver/trng.h>
#include <os/mem.h>
#include <os/os.h>

#include "components/bluetooth/bk_dm_bluetooth.h"
#include "components/bluetooth/bk_dm_gap_ble.h"
#include "components/bluetooth/bk_dm_gap_ble_types.h"
#include "components/bluetooth/bk_dm_gatt_types.h"
#include "components/bluetooth/bk_dm_gatts.h"

#include "esp_timer.h"
#include "mg_ble_priv.h"
#include "mg_link_setup.h"
#include "mg_play.h"
#include "mg_proto.h"
#include "mg_smp_backend.h"
#include "mgcommands.h"

#include "mg_bk.h"
#include "mg_bk_link.h"
#include "mg_bk_priv.h"
#include "mg_press_src.h"

#define TAG "mg.ble"

#define SYNC_MS 3000
#define ADV_INSTANCE 0
#define ADV_TURN_MS 1500          /* Link setup / musegadgets turns while not set up */
#define PLAY_BUFFER (64 * 1024)   /* reply stream buffer (PSRAM through malloc) */
#define WORKER_STACK (8 * 1024)
#define WORKER_PRIO 5
#define QUEUE_LEN 64
#define TX_INFLIGHT_MAX 10        /* notifications handed to the host and not yet confirmed */

/* ---- state ---- */
static mg_proto_t s_proto __attribute__((section(".psram.bss")));   /* PSRAM: SRAM heap is Wi-Fi's frames in flight */
static mg_play_t s_play;
static mg_capture_req_t s_capture;
static beken_mutex_t s_lock;
static beken_queue_t s_events;
static beken_thread_t s_worker;
static beken_semaphore_t s_sync;
static volatile bool s_active;

static bk_gatt_if_t s_gatts_if;
static volatile uint16_t s_conn = 0xFFFF;
static bk_bd_addr_t s_peer;
#if CONFIG_MG_AUTOMATION
/* Bench builds' `ble pause N`: the phone is dropped at once and at every reconnect for N s, so a bench tool can
 * connect. With no phone known yet (s_hold_any), the first one that completes a token proof is held off. */
static bk_bd_addr_t s_hold_addr;
static uint32_t s_hold_until;
static bool s_hold_any;
#endif
/* The link's parameters (1.25 ms / events / 10 ms; interval 0 = unknown): from the GAP connection-complete and
 * parameter-update events (the stack's bk_ble_get_current_conn_params is an empty stub in this SDK,
 * ble_gap_export_api.c:654). Written on the host task, read on the worker. */
static volatile mg_link_params_t s_link;
static mg_link_fast_t s_fast;   /* worker only */
static uint32_t s_fast_at;      /* when the last request went (no answer in 3 s counts as a refusal) */
static uint16_t s_mtu = 23;
static uint32_t s_inflight;   /* atomic: the worker and the Wi-Fi task take credits, the host's task gives them back */
static uint32_t s_tx_fail, s_tx_ok;
/* The phone's link as the host's task sees it: its connects and disconnects counted (the worker applies what it
 * hasn't seen each round and before each queued event, so neither is lost to a full queue), its MTU exchanges, the
 * last disconnect's reason. Atomic. */
static uint32_t s_conn_gen, s_disc_gen, s_mtu_gen;
static volatile uint8_t s_disc_reason;
/* Control writes numbered as they arrive, from 1 (0 means unnumbered; after UINT32_MAX it restarts at 1), as the
 * ESP32's are (mg_proto_write_at): the latest arrival, the last one before the latest connect, and the latest stop_mic's
 * (control_write). Written on the host's task, read by the worker. Atomic. */
static uint32_t s_ctl_seq, s_conn_seq0, s_stop_seq;
/* What the worker applied of them (worker only). */
static uint32_t s_w_conn_gen, s_w_disc_gen, s_w_mtu_gen, s_w_seq0, s_w_ctl_seq, s_w_stop_seq;
static bool s_w_up;
/* The link the worker applied (link_up): its connection and the host's connect and disconnect counts then. Every
 * notification goes on it alone, and only while the host has counted no connect or disconnect since, so what the
 * protocol holds for one link (a capture, the device session's output, a console reply) never reaches the next, from
 * the worker or the voice task. Written on the worker, read by every sender. */
static volatile uint16_t s_out_conn = 0xFFFF;
static volatile uint32_t s_out_conn_gen, s_out_disc_gen;

/* The applied link while it is still the host's live one: its connection. */
static bool out_link(uint16_t *conn)
{
	uint16_t c = __atomic_load_n(&s_out_conn, __ATOMIC_ACQUIRE);
	if (c == 0xFFFF || __atomic_load_n(&s_conn_gen, __ATOMIC_ACQUIRE) != s_out_conn_gen ||
	    __atomic_load_n(&s_disc_gen, __ATOMIC_ACQUIRE) != s_out_disc_gen) {
		return false;
	}
	*conn = c;
	return true;
}

static int send_ind(bk_gatt_if_t gif, uint16_t conn, uint16_t h, uint16_t len, uint8_t *data, bool confirm)
{
	return bk_ble_gatts_send_indicate(gif, conn, h, len, data, confirm);
}

/* A notification's credit (the host gives it back at its BK_GATTS_CONF_EVT): false while fewer than room + 1 of
 * TX_INFLIGHT_MAX are free. Every notification takes one, whichever characteristic it goes on. */
static bool tx_take(uint32_t room)
{
	uint32_t n = __atomic_load_n(&s_inflight, __ATOMIC_RELAXED);
	do {
		if (n + room >= TX_INFLIGHT_MAX) {
			return false;
		}
	} while (!__atomic_compare_exchange_n(&s_inflight, &n, n + 1, true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
	return true;
}

static void tx_give(void)
{
	uint32_t n = __atomic_load_n(&s_inflight, __ATOMIC_RELAXED);
	while (n && !__atomic_compare_exchange_n(&s_inflight, &n, n - 1, true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
	}
}

static uint32_t tx_used(void)
{
	return __atomic_load_n(&s_inflight, __ATOMIC_RELAXED);
}

/* One notification on the applied link (out_link) with its credit: 0 sent, 1 no credit, no live applied link, or the
 * host refused it. */
static int notify_on(uint16_t h, const void *data, uint16_t len, uint32_t room)
{
	uint16_t conn;
	if (!tx_take(room)) {
		return 1;
	}
	if (!out_link(&conn) || send_ind(s_gatts_if, conn, h, len, (uint8_t *)data, false) != 0) {
		tx_give();
		return 1;
	}
	return 0;
}


/* s_adv_on is the worker's alone: on once a start's completion says the controller started, off at a stop and at
 * every connection the worker counts (link_sync), where legacy connectable advertising ends. */
static bool s_adv_on, s_adv_dirty = true, s_adv_setup_turn;
static volatile bool s_adv_started;      /* the host's task: what the last start's completion said */
static uint16_t s_adv_ms = 100;          /* the advertising interval's minimum (the maximum 1.5x), ble.advertise */
static volatile bool s_adv_params_dirty;
/* The BLE central (components/mg_linkcmds, docs/linkcmds.md): its GAP events come through the one GAP callback; a
 * link the gadget made as a central never touches the phone's link state. */
static void (*volatile s_gap_ext)(int event, void *param);
static int64_t s_adv_turn_at;
static uint8_t s_bd_lsb[6];      /* the static random address as the host takes it (LSB first) */
static uint8_t s_bd_msb[6];
static char s_name[32], s_short[16];
static bool s_sub_nus, s_sub_setup;
/* The Nordic UART log mirror is on: a client subscribed and, on a release build, its token proof matched or the
 * gadget is neither set up nor holding a saved Wi-Fi network (nus_owner); silent otherwise. Bench builds mirror to
 * any client. Set each worker round with the owner generation it was read under (s_mirror_gen), and checked again
 * under mg_lock before each notification (nus_drain). */
static volatile bool s_nus_mirror;
static uint32_t s_mirror_gen;
static int64_t s_unix_base_ms;  /* unix ms at boot (clock sync), 0 never set */
static int16_t s_clock_off;
static uint8_t s_clock_flags;

/* ---- events ---- */
typedef enum {
	EV_KICK = 0,
	EV_CONNECT,
	EV_DISCONNECT,
	EV_MTU,
	EV_WRITE,     /* a: channel (MG_CH_*), data/len */
	EV_SUB,       /* a: channel, b: on */
	EV_SETUP_RX,  /* data/len */
	EV_NUS_RX,    /* data/len */
	EV_RUN,
	EV_SMP,       /* data/len: a write on the MCUmgr SMP characteristic (firmware update, mg_bk_smp.c) */
	EV_CONN_PARAMS, /* link parameters: b 0 an update completed (a: refused, len: status), 1 at the connect,
			 * 2 the central asked (len: its min interval) */
} ev_type_t;

typedef struct {
	uint32_t gen;   /* the link a GATT write came on (s_conn_gen): the worker drops an older link's */
	uint8_t type;
	uint8_t a, b;
	uint16_t len;
	uint8_t *data;
	union {
		void (*run)(void *arg);
		uint32_t seq;   /* EV_WRITE on Control: its arrival (s_ctl_seq) */
	};
} ev_t;

/* ---- the GATT table ---- */
enum {
	H_MG_SVC, H_MG_CTL, H_MG_CTL_CCC, H_MG_DATA, H_MG_DATA_CCC,
	H_LS_SVC, H_LS_RX, H_LS_TX, H_LS_TX_CCC,
	H_NUS_SVC, H_NUS_RX, H_NUS_TX, H_NUS_TX_CCC,
	H_BAS_SVC, H_BAS_LVL, H_BAS_LVL_CCC,
	H_DIS_SVC, H_DIS_MFR, H_DIS_MODEL, H_DIS_FW, H_DIS_SW, H_DIS_HW,
	H_SMP_SVC, H_SMP_CHR, H_SMP_CCC,
	H_COUNT
};
static uint16_t s_h[H_COUNT];

static const uint8_t UUID_MG_SVC[16] = {MG_SERVICE_UUID_LE_BYTES};
static const uint8_t UUID_MG_CTL[16] = {MG_CONTROL_UUID_LE_BYTES};
static const uint8_t UUID_MG_DATA[16] = {MG_DATA_UUID_LE_BYTES};
static const uint8_t UUID_LS_SVC[16] = {MGLS_SERVICE_UUID_LE};
static const uint8_t UUID_LS_RX[16] = {MGLS_RX_UUID_LE};
static const uint8_t UUID_LS_TX[16] = {MGLS_TX_UUID_LE};
static const uint8_t UUID_NUS_SVC[16] = {MG_NUS_SERVICE_UUID_LE_BYTES};
static const uint8_t UUID_NUS_RX[16] = {MG_NUS_RX_UUID_LE_BYTES};
static const uint8_t UUID_NUS_TX[16] = {MG_NUS_TX_UUID_LE_BYTES};
static const uint8_t UUID_SMP_SVC[16] = {MG_SMP_SERVICE_UUID_LE_BYTES};
static const uint8_t UUID_SMP_CHR[16] = {MG_SMP_CHAR_UUID_LE_BYTES};

static uint16_t s_ccc[6];
static uint8_t s_bat_level = 100;
static char s_dis_mfr[] = "Beken";
static char s_dis_model[] = "AI Toy (AIDK BK7258)";
static char s_dis_fw[] = MG_BK_FW_VERSION;
static char s_dis_sw[] = "mg1";
static char s_dis_hw[] = "AIDK AI Toy";

#define U16(x) {.len = BK_UUID_LEN_16, .uuid = {.uuid16 = (x)}}
#define U128(a) {.len = BK_UUID_LEN_128, .uuid = {.uuid128 = {a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], \
	a[8], a[9], a[10], a[11], a[12], a[13], a[14], a[15]}}}
#define VAL(n, p) {.attr_max_len = (n), .attr_len = (n), .attr_value = (uint8_t *)(p)}

#define SVC16(u) {.att_desc = {.attr_type = U16(BK_GATT_UUID_PRI_SERVICE), .attr_content = U16(u)}}
#define SVC128(u) {.att_desc = {.attr_type = U16(BK_GATT_UUID_PRI_SERVICE), .attr_content = U128(u)}}
#define CHR16(u, n, p, pr_, pm_, rs_) {.att_desc = {.attr_type = U16(BK_GATT_UUID_CHAR_DECLARE), \
	.attr_content = U16(u), .value = VAL(n, p), .prop = (pr_), .perm = (pm_)}, .attr_control = {.auto_rsp = (rs_)}}
#define CHR128(u, n, p, pr_, pm_, rs_) {.att_desc = {.attr_type = U16(BK_GATT_UUID_CHAR_DECLARE), \
	.attr_content = U128(u), .value = VAL(n, p), .prop = (pr_), .perm = (pm_)}, .attr_control = {.auto_rsp = (rs_)}}
#define CCC(i) {.att_desc = {.attr_type = U16(BK_GATT_UUID_CHAR_CLIENT_CONFIG), .value = VAL(2, &s_ccc[i]), \
	.perm = BK_GATT_PERM_READ | BK_GATT_PERM_WRITE}, .attr_control = {.auto_rsp = BK_GATT_RSP_BY_APP}}

#define WNR BK_GATT_CHAR_PROP_BIT_WRITE_NR
#define WR BK_GATT_CHAR_PROP_BIT_WRITE
#define NTF BK_GATT_CHAR_PROP_BIT_NOTIFY
#define RD BK_GATT_CHAR_PROP_BIT_READ
#define P_W BK_GATT_PERM_WRITE
#define P_R BK_GATT_PERM_READ

static bk_gatts_attr_db_t s_db_mg[] = {
	SVC128(UUID_MG_SVC),
	CHR128(UUID_MG_CTL, 0, NULL, WNR | WR | NTF, P_W, BK_GATT_RSP_BY_APP),
	CCC(0),
	CHR128(UUID_MG_DATA, 0, NULL, WNR | NTF, P_W, BK_GATT_RSP_BY_APP),
	CCC(1),
};
static bk_gatts_attr_db_t s_db_ls[] = {
	SVC128(UUID_LS_SVC),
	CHR128(UUID_LS_RX, 0, NULL, WR | WNR, P_W, BK_GATT_RSP_BY_APP),
	CHR128(UUID_LS_TX, 0, NULL, RD | NTF, P_R, BK_GATT_RSP_BY_APP),
	CCC(2),
};
static bk_gatts_attr_db_t s_db_nus[] = {
	SVC128(UUID_NUS_SVC),
	CHR128(UUID_NUS_RX, 0, NULL, WR | WNR, P_W, BK_GATT_RSP_BY_APP),
	CHR128(UUID_NUS_TX, 0, NULL, NTF, P_R, BK_GATT_RSP_BY_APP),
	CCC(3),
};
static bk_gatts_attr_db_t s_db_bas[] = {
	SVC16(MG_BAS_SERVICE_UUID16),
	CHR16(MG_BAS_BATTERY_LEVEL_UUID16, 1, &s_bat_level, RD | NTF, P_R, BK_GATT_AUTO_RSP),
	CCC(4),
};
/* MCUmgr SMP: write without response + notify as every SMP client expects; write with response too
 * (the ESP32 reference takes both). */
static bk_gatts_attr_db_t s_db_smp[] = {
	SVC128(UUID_SMP_SVC),
	CHR128(UUID_SMP_CHR, 0, NULL, WNR | WR | NTF, P_W, BK_GATT_RSP_BY_APP),
	CCC(5),
};
static bk_gatts_attr_db_t s_db_dis[] = {
	SVC16(MG_DIS_SERVICE_UUID16),
	CHR16(MG_DIS_MANUFACTURER_NAME_UUID16, sizeof(s_dis_mfr) - 1, s_dis_mfr, RD, P_R, BK_GATT_AUTO_RSP),
	CHR16(MG_DIS_MODEL_NUMBER_UUID16, sizeof(s_dis_model) - 1, s_dis_model, RD, P_R, BK_GATT_AUTO_RSP),
	CHR16(MG_DIS_FIRMWARE_REVISION_UUID16, sizeof(s_dis_fw) - 1, s_dis_fw, RD, P_R, BK_GATT_AUTO_RSP),
	CHR16(MG_DIS_SOFTWARE_REVISION_UUID16, sizeof(s_dis_sw) - 1, s_dis_sw, RD, P_R, BK_GATT_AUTO_RSP),
	CHR16(MG_DIS_HARDWARE_REVISION_UUID16, sizeof(s_dis_hw) - 1, s_dis_hw, RD, P_R, BK_GATT_AUTO_RSP),
};

static uint16_t *s_tab_handles;   /* where the table being created puts its handles */
static int s_tab_count;

/* ---- time, lock, random ---- */
uint32_t mg_now_ms(void)
{
	return (uint32_t)(bk_aon_rtc_get_us() / 1000);
}

int64_t mg_unix_ms_now(void)
{
	return s_unix_base_ms ? s_unix_base_ms + (int64_t)(bk_aon_rtc_get_us() / 1000) : 0;
}

bool mg_active(void)
{
	return s_active;
}

/* First thing at the start (mg_app.c), before the console words that take it can run. 0, or < 0. */
int mg_bk_lock_init(void)
{
	return s_lock || rtos_init_recursive_mutex(&s_lock) == BK_OK ? 0 : -1;
}

/* No lock only when none could be made at boot (BLE never starts then). */
void mg_lock(void)
{
	if (s_lock) {
		rtos_lock_recursive_mutex(&s_lock);
	}
}

void mg_unlock(void)
{
	if (s_lock) {
		rtos_unlock_recursive_mutex(&s_lock);
	}
}

mg_proto_t *mg_proto_get(void)
{
	return &s_proto;
}

mg_play_t *mg_play_get(void)
{
	return &s_play;
}

mg_queue_t *mg_queue_get(void)
{
	return NULL;   /* no offline clip queue on this board yet */
}

bool mg_queue_submit(uint8_t codec, uint32_t start_ms, uint64_t start_unix_ms, uint8_t *data, uint32_t bytes)
{
	(void)codec;
	(void)start_ms;
	(void)start_unix_ms;
	(void)bytes;
	free(data);
	return false;
}

mg_capture_req_t *mg_capture_req(void)
{
	return &s_capture;
}

/* The chip's true random number generator in whole 32-bit words (bk_rand() masks each to RAND_MAX, 31 bits).
 * The SDK starts and stops the generator around every draw, its own included, so a draw that overlapped another's
 * stop could read a stale word over and over: two equal words in a row are drawn again. */
bool mg_bk_random(uint8_t *out, size_t n)
{
	uint32_t w[16];
	while (n) {
		size_t k = n < sizeof(w) ? n : sizeof(w);
		for (int tries = 0;; tries++) {
			if (bk_fill_rand(w, sizeof(w)) != 0 || tries == 8) {
				return false;
			}
			bool stale = false;
			for (size_t i = 1; i < sizeof(w) / sizeof(w[0]); i++) {
				stale |= w[i] == w[i - 1];
			}
			if (!stale) {
				break;
			}
		}
		memcpy(out, w, k);
		out += k;
		n -= k;
	}
	memset(w, 0, sizeof(w));
	return true;
}

/* The UI hooks live in mg_bk_board.c, the audio hooks in the audio component
 * (mg_bk.h). No weak defaults: a weak one in this archive would keep the
 * linker from pulling the real one out of its archive. */

/* mg_vibrate, mg_haptic_cue, mg_haptic_interrupt and mg_ble_haptic_talk_cue: the motor on CN10 (P9),
 * components/aitoy_motion/aitoy_haptics.c. */

void mg_play_kick(void)
{
	mg_bk_audio_play_kick();
}

/* ---- worker queue ---- */
static bool post(ev_t *ev)
{
	if (!s_events || rtos_push_to_queue(&s_events, ev, 0) != BK_OK) {
		free(ev->data);
		return false;
	}
	return true;
}

void mg_ble_kick(void)
{
	ev_t ev = {.type = EV_KICK};
	post(&ev);
}

static uint32_t link_gen(void)
{
	return __atomic_load_n(&s_conn_gen, __ATOMIC_ACQUIRE);
}

/* The link the protocol was last connected on (link_up sets it under mg_lock). */
uint32_t mg_bk_link_gen(void)
{
	return s_out_conn_gen;
}

static bool s_clock_held;   /* under mg_lock: op_now gives s_clock_ms (mg_bk_clock_hold) */
static uint32_t s_clock_ms;

uint32_t mg_bk_clock_hold(void)
{
	s_clock_ms = mg_now_ms();
	s_clock_held = true;
	return s_clock_ms;
}

void mg_bk_clock_release(void)
{
	s_clock_held = false;
}

/* A GATT write onto the worker's queue: false when it isn't there (no memory, the queue full). */
static bool post_data(uint8_t type, uint8_t a, const uint8_t *data, uint16_t len, uint32_t seq)
{
	ev_t ev = {.type = type, .a = a, .gen = link_gen(), .len = len, .seq = seq};
	if (len) {
		ev.data = malloc(len);
		if (!ev.data) {
			BK_LOGE(TAG, "no memory for a %u B write: refused\r\n", len);
			return false;
		}
		memcpy(ev.data, data, len);
	}
	if (!post(&ev)) {
		BK_LOGE(TAG, "queue full: a %u B write refused\r\n", len);
		return false;
	}
	return true;
}

static uint32_t ctl_seq_next(void)
{
	uint32_t seq = s_ctl_seq + 1 ? s_ctl_seq + 1 : 1;   /* the host's task is its only writer */
	__atomic_store_n(&s_ctl_seq, seq, __ATOMIC_RELEASE);
	return seq;
}

/* A Control write, numbered. A stop_mic never waits in the queue nor is lost to a full one: its arrival is marked
 * and the worker applies it before anything still queued (link_sync), so the capture ends at once and a start_mic
 * written before it never runs (mg_proto, by arrival), as the ESP32 applies one as it is written. */
static bool control_write(const uint8_t *data, uint16_t len)
{
	uint32_t seq = ctl_seq_next();
	if (len && data[0] == mg_command_stop_mic && !s_proto.cfg.recovery_mode) {
		__atomic_store_n(&s_stop_seq, seq, __ATOMIC_RELEASE);
		mg_ble_kick();
		return true;
	}
	return post_data(EV_WRITE, MG_CH_CONTROL, data, len, seq);
}

/* ---- the protocol's ops ---- */
static bool op_notify(void *ctx, mg_ch_t ch, const uint8_t *data, size_t len)
{
	(void)ctx;
	uint16_t h = ch == MG_CH_CONTROL ? s_h[H_MG_CTL] : s_h[H_MG_DATA];
	if (!h || len > (size_t)(s_mtu - 3)) {
		return false;
	}
	if (notify_on(h, data, (uint16_t)len, 0) != 0) {
		s_tx_fail++;
		return false;
	}
	s_tx_ok++;
	return true;
}

static bool op_data_room(void *ctx)
{
	(void)ctx;
	return tx_used() + 2 < TX_INFLIGHT_MAX;   /* leave room for control messages */
}

static void *op_capq_alloc(void *ctx, size_t want, size_t *got)
{
	(void)ctx;
	void *b = malloc(want);
	*got = b ? want : 0;
	return b;
}

static void op_capq_free(void *ctx, void *buf)
{
	(void)ctx;
	free(buf);
}

bool mg_ble_can_hold(size_t bytes)
{
	return rtos_get_psram_free_heap_size() > bytes + 256 * 1024;
}

static uint32_t s_capq_ends_logged;

void mg_capture_note(void)
{
	const mg_capq_t *q = &s_proto.capq;
	if (q->ends_sent == s_capq_ends_logged) {
		return;
	}
	s_capq_ends_logged = q->ends_sent;
	char line[256];
	mg_proto_format_utterance(&s_proto, line, sizeof(line));
	BK_LOGI("mg.voice", "%s\r\n", line);
}

static void op_disconnect(void *ctx)
{
	(void)ctx;
	mg_bk_ble_disconnect();
}

static void op_capture(void *ctx, bool start, const mg_audio_format_t *fmt)
{
	(void)ctx;
	s_capture.requested = start;
	s_capture.armed_us = start ? esp_timer_get_time() : 0;   /* the core drops a request not begun in time */
	if (fmt) {
		s_capture.fmt = *fmt;
	}
	BK_LOGI("mg.voice", "client %s capture\r\n", start ? "started" : "stopped");
	mg_bk_audio_capture_request(start);
}

static void op_mic_gain(void *ctx, uint8_t gain)
{
	(void)ctx;
	mg_bk_audio_mic_gain(gain);
}

/* A central's settings: stored only on a set-up gadget, whose centrals prove; on an unset one (set_settings open to any
 * central) applied live, never stored. */
static void op_settings_changed(void *ctx)
{
	(void)ctx;
	if (mg_bk_set_up()) {
		mg_bk_store_save_settings(mg_proto_settings(&s_proto));
	}
}

static uint8_t op_speaker_volume(void *ctx)
{
	(void)ctx;
	return mg_bk_speaker_volume();
}

static void op_set_speaker_volume(void *ctx, uint8_t volume)
{
	(void)ctx;
	mg_bk_set_speaker_volume(volume, mg_bk_set_up());   /* stored only on a set-up gadget (op_settings_changed) */
	BK_LOGI(TAG, "speaker volume %u%s\r\n", volume, volume ? "" : " (speaker off)");
}

static uint32_t op_now(void *ctx)
{
	(void)ctx;
	return s_clock_held ? s_clock_ms : mg_now_ms();   /* one instant through a held check (mg_bk_clock_hold) */
}

/* The press window's clock (start_mic within MG_PRESS_WINDOW_MS of a press): 64-bit milliseconds from the AON timer,
 * as the ESP32's op_mono, so a press never comes back into the window when op_now's 32 bits wrap (49.7 days on). */
static int64_t op_mono(void *ctx)
{
	(void)ctx;
	return esp_timer_get_time() / 1000;
}

/* Push-to-talk switched off, where the core changes it (set_settings, a new challenge), under mg_lock: the press's
 * turn is cut, and the core drops the press's output still queued when the audio glue says there is one. */
static bool op_ptt_off(void *ctx)
{
	(void)ctx;
	return mg_bk_audio_ptt_off();
}

static bool op_random(void *ctx, uint8_t *out, size_t n)
{
	(void)ctx;
	return mg_bk_random(out, n);
}

static void op_play_kick(void *ctx)
{
	(void)ctx;
	mg_play_kick();
}

/* A client that passed the token proof (any on bench builds) moves the eyes and the turn's face timer, and its
 * responding holds Wi-Fi back only while that proof stands (assist_proof_round); an unproven one's thinking or
 * responding moves nothing, its idle, done or error ends a turn as anyone's. */
static void op_assistant_state(void *ctx, uint8_t state)
{
	(void)ctx;
	bool turn = state == mg_assistant_state_thinking || state == mg_assistant_state_responding;
	if (turn && MG_BK_RELEASE && !mg_proto_proof_matched(&s_proto)) {
		return;
	}
	mg_bk_ui_assistant_state(state);
}

/* Every worker round, under mg_lock: a responding's hold ends once the proof it came under no longer stands (the core
 * resets the proof for a new challenge, a failed re-proof, a cleared token, without an assistant_state). */
static void assist_proof_round(bool proven)
{
	if (MG_BK_RELEASE && !proven) {
		mg_bk_ui_assistant_unproven();
	}
}

static bool op_proof_key(void *ctx, uint8_t k[MG_TOKEN_PROOF_KEY_LEN])
{
	(void)ctx;
	return mg_bk_setup_proof_key(k);
}

static bool op_set_up(void *ctx)
{
	(void)ctx;
	return mg_bk_set_up();
}

/* The app's clear: the whole setup, the saved networks and the card's files too, as the ESP32's token proof clear. */
static void op_proof_clear(void *ctx)
{
	(void)ctx;
	mg_bk_setup_clear();
}

/* The sealed clear (mg_session_clear): the same erase, answered with its result as the ESP32's
 * mg_ble_proof_clear_done answers it: one whose owner data or set didn't go is answered as failed. The answer goes
 * out at the end of the worker's round (clear_answer), once the core holds the clear as pending. */
static int8_t s_clear_done = -1;   /* 1 erased, 0 not, -1 nothing to answer */

static bool op_proof_clear_async(void *ctx)
{
	(void)ctx;
	s_clear_done = mg_bk_setup_clear() == 0;
	return true;
}

/* Under mg_lock. */
static void clear_answer(void)
{
	if (s_clear_done >= 0) {
		bool erased = s_clear_done > 0;
		s_clear_done = -1;
		mg_proto_clear_done(&s_proto, erased);
	}
}

void mg_bk_ble_forget_owner(void)
{
	mg_settings_t s;
	mg_bk_store_settings(&s);   /* what the store holds now: no later save writes the former owner's back */
	s_proto.settings = s;
	mg_bk_store_clock(&s_clock_off, &s_clock_flags);
}

static void op_clock_set(void *ctx, int64_t ms, bool has_off, int16_t off, bool has_flags, uint8_t flags, bool persist)
{
	(void)ctx;
	s_unix_base_ms = ms - (int64_t)(bk_aon_rtc_get_us() / 1000);
	if (has_off) {
		s_clock_off = off;
	}
	if (has_flags) {
		s_clock_flags = flags;
	}
	if (persist && mg_bk_set_up()) {   /* stored only on a set-up gadget (op_settings_changed) */
		mg_bk_store_save_clock(s_clock_off, s_clock_flags);
	}
}

static void op_clock_get(void *ctx, int64_t *ms, int16_t *off, uint8_t *flags)
{
	(void)ctx;
	*ms = mg_unix_ms_now();
	*off = s_clock_off;
	*flags = s_clock_flags;
}

static bool op_battery_status(void *ctx, mg_battery_status_t *out)
{
	(void)ctx;
	return mg_bk_battery_status(out);
}

static void op_reboot(void *ctx)
{
	(void)ctx;
	BK_LOGW(TAG, "reboot asked by the client\r\n");
	mg_bk_store_flush();
	rtos_delay_milliseconds(200);
	bk_reboot();
}

/* Link modes (settings link_mode / link_params): no per-mode parameters on this host yet; it reports ready. */
static uint8_t s_link_mode = 0;

static uint8_t op_link_mode(void *ctx)
{
	(void)ctx;
	return s_link_mode;
}

static bool op_set_link_mode(void *ctx, uint8_t mode)
{
	(void)ctx;
	s_link_mode = mode;
	return true;
}

static void op_link_params(void *ctx, uint8_t out[6])
{
	(void)ctx;
	memset(out, 0, 6);
}

/* The link policy's hooks the voice task calls: nothing to move on this host yet. */
void mg_ble_link_turn(bool on)
{
	(void)on;
}

void mg_ble_link_activity(const char *what)
{
	(void)what;
}

void mg_ble_link_action(const char *what)
{
	(void)what;
}

/* ---- advertising ---- */
static bool wait_sync(const char *what)
{
	if (rtos_get_semaphore(&s_sync, SYNC_MS) != BK_OK) {
		BK_LOGW(TAG, "%s: no completion in %u ms\r\n", what, SYNC_MS);
		return false;
	}
	return true;
}

static size_t mg_adv_build(uint8_t *b)
{
	size_t n = 0;
	b[n++] = 2;
	b[n++] = 0x01;
	b[n++] = 0x06;
	b[n++] = 17;
	b[n++] = 0x07;   /* Complete List of 128-bit Service UUIDs */
	memcpy(b + n, UUID_MG_SVC, 16);
	n += 16;
	return n;
}

static size_t scan_rsp_build(uint8_t *b)
{
	size_t len = strlen(s_name);
	size_t n = 0;
	b[n++] = (uint8_t)(len + 1);
	b[n++] = 0x09;   /* Complete Local Name */
	memcpy(b + n, s_name, len);
	n += len;
	/* 16-bit Battery service UUID, room permitting */
	if (n + 4 <= 31) {
		b[n++] = 3;
		b[n++] = 0x03;
		b[n++] = MG_BAS_SERVICE_UUID16 & 0xFF;
		b[n++] = MG_BAS_SERVICE_UUID16 >> 8;
	}
	return n;
}

static void adv_set_data(bool setup_turn)
{
	uint8_t b[31];
	size_t n = setup_turn ? mg_bk_setup_adv(b, sizeof(b)) : mg_adv_build(b);
	if (bk_ble_gap_set_adv_data_raw(ADV_INSTANCE, (uint16_t)n, b) == 0) {
		wait_sync("adv data");
	}
}

static void adv_start(void)
{
	if (s_adv_on || s_conn != 0xFFFF) {
		return;
	}
	const bk_ble_gap_ext_adv_t ext = {.instance = ADV_INSTANCE, .duration = 0, .max_events = 0};
	if (bk_ble_gap_adv_start(1, &ext) == 0 && wait_sync("adv start") && s_adv_started) {
		s_adv_on = true;
	} else {   /* refused, or never answered: tried again next round */
		BK_LOGE(TAG, "advertising didn't start\r\n");
	}
}

static void adv_stop(void)
{
	if (!s_adv_on) {
		return;
	}
	const uint8_t inst = ADV_INSTANCE;
	if (bk_ble_gap_adv_stop(1, &inst) == 0) {
		wait_sync("adv stop");
	}
	s_adv_on = false;
}

static int adv_params(void)
{
	bk_ble_gap_ext_adv_params_t p = {
		.type = BK_BLE_GAP_SET_EXT_ADV_PROP_LEGACY_IND,
		.interval_min = s_adv_ms * 8u / 5u,       /* 100 ms by default */
		.interval_max = s_adv_ms * 12u / 5u,      /* 150 ms */
		.channel_map = BK_ADV_CHNL_ALL,
		.filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
		.primary_phy = BK_BLE_GAP_PRI_PHY_1M,
		.secondary_phy = BK_BLE_GAP_PHY_1M,
		.sid = 0,
		.scan_req_notif = 0,
		.own_addr_type = BLE_ADDR_TYPE_RANDOM,
	};
	if (bk_ble_gap_set_adv_params(ADV_INSTANCE, &p)) {
		return -1;
	}
	wait_sync("adv params");
	return 0;
}

static int adv_setup(void)
{
	if (adv_params()) {
		return -1;
	}
	if (bk_ble_gap_set_adv_rand_addr(ADV_INSTANCE, s_bd_lsb)) {
		return -2;
	}
	wait_sync("adv address");
	uint8_t sr[31];
	size_t n = scan_rsp_build(sr);
	if (bk_ble_gap_set_scan_rsp_data_raw(ADV_INSTANCE, (uint16_t)n, sr) == 0) {
		wait_sync("scan response");
	}
	adv_set_data(false);
	return 0;
}

void mg_bk_ble_adv_refresh(void)
{
	s_adv_dirty = true;
	mg_ble_kick();
}

void mg_bk_ble_set_central(void (*gap)(int event, void *param))
{
	s_gap_ext = gap;
}

void mg_bk_ble_adv_state(bool *on, uint16_t *interval_ms)
{
	*on = s_adv_on;
	*interval_ms = s_adv_ms;
}

/* ble.advertise: a new interval, applied by the worker (now if it advertises, else at the next start). */
void mg_bk_ble_set_adv_interval(uint16_t interval_ms)
{
	if (interval_ms < 20 || interval_ms > 10240 || interval_ms == s_adv_ms) {
		return;
	}
	s_adv_ms = interval_ms;
	s_adv_params_dirty = true;
	mg_ble_kick();
}

static void adv_params_apply(void)
{
	s_adv_params_dirty = false;
	bool was = s_adv_on;
	adv_stop();
	int rc = adv_params();
	BK_LOGI(TAG, "advertising interval %u ms%s%s\r\n", s_adv_ms, rc ? " refused by the stack" : "",
		was ? " (restarted)" : "");
}

/* Not set up: Link setup and musegadgets take turns from the same address. Set up: musegadgets only. */
static void adv_round(void)
{
	if (s_adv_params_dirty) {
		adv_params_apply();
	}
	if (s_conn != 0xFFFF) {
		return;
	}
	int64_t now = (int64_t)mg_now_ms();
	bool set_up = mg_bk_set_up();
	if (s_adv_dirty) {
		s_adv_dirty = false;
		s_adv_setup_turn = !set_up;
		adv_set_data(s_adv_setup_turn);
		s_adv_turn_at = now + ADV_TURN_MS;
	} else if (!set_up && now >= s_adv_turn_at) {
		s_adv_setup_turn = !s_adv_setup_turn;
		adv_set_data(s_adv_setup_turn);
		s_adv_turn_at = now + ADV_TURN_MS;
	}
	adv_start();
}

/* ---- GAP / GATT callbacks (the host's task: copy and post only) ---- */
static void gap_cb(bk_ble_gap_cb_event_t event, bk_ble_gap_cb_param_t *param)
{
	void (*ext)(int, void *) = s_gap_ext;
	if (ext) {
		ext((int)event, param);
	}
	/* The links we made as a central (we are the master) are never the phone's. */
	if ((event == BK_BLE_GAP_CONNECT_COMPLETE_EVT && param->connect_complete.link_role == 0) ||
	    (event == BK_BLE_GAP_DISCONNECT_COMPLETE_EVT && memcmp(param->disconnect_complete.remote_bda, s_peer, 6)) ||
	    (event == BK_BLE_GAP_UPDATE_CONN_PARAMS_EVT && memcmp(param->update_conn_params.bda, s_peer, 6))) {
		return;
	}
	if (event == BK_BLE_GAP_UPDATE_CONN_PARAMS_REQ_EVT && memcmp(param->update_conn_param_req.param.bda, s_peer, 6)) {
		param->update_conn_param_req.accept = 1;   /* a peripheral the central connected to asks: take it */
		return;
	}
	switch (event) {
	case BK_BLE_GAP_EXT_ADV_SET_RAND_ADDR_COMPLETE_EVT:
	case BK_BLE_GAP_EXT_ADV_PARAMS_SET_COMPLETE_EVT:
	case BK_BLE_GAP_EXT_ADV_DATA_RAW_SET_COMPLETE_EVT:
	case BK_BLE_GAP_EXT_SCAN_RSP_DATA_RAW_SET_COMPLETE_EVT:
	case BK_BLE_GAP_EXT_ADV_STOP_COMPLETE_EVT:
	case BK_BLE_GAP_ADV_DATA_RAW_SET_COMPLETE_EVT:
	case BK_BLE_GAP_SCAN_RSP_DATA_RAW_SET_COMPLETE_EVT:
		rtos_set_semaphore(&s_sync);
		break;
	case BK_BLE_GAP_EXT_ADV_START_COMPLETE_EVT:
		s_adv_started = param->adv_start.status == BK_BT_STATUS_SUCCESS;
		rtos_set_semaphore(&s_sync);
		break;
	case BK_BLE_GAP_CONNECT_COMPLETE_EVT:
		if (!param->connect_complete.status) {
			mg_link_params_t lp = {param->connect_complete.conn_intv, param->connect_complete.conn_latency,
					       param->connect_complete.supervision_timeout};
			ev_t ev = {.type = EV_CONN_PARAMS, .b = 1};
			s_link = mg_link_valid(&lp) ? lp : (mg_link_params_t){0};
			post(&ev);
		}
		break;
	case BK_BLE_GAP_DISCONNECT_COMPLETE_EVT:
		s_link = (mg_link_params_t){0};
		break;
	case BK_BLE_GAP_UPDATE_CONN_PARAMS_REQ_EVT: {
		/* the central asks for new parameters: take them (as Beken's own dm_gatt.c does) */
		ev_t ev = {.type = EV_CONN_PARAMS, .b = 2, .len = param->update_conn_param_req.param.min_int};
		param->update_conn_param_req.accept = 1;
		post(&ev);
		break;
	}
	case BK_BLE_GAP_UPDATE_CONN_PARAMS_EVT: {
		struct ble_update_conn_params_evt_param *u = &param->update_conn_params;
		ev_t ev = {.type = EV_CONN_PARAMS, .a = u->status != 0, .len = (uint16_t)u->status};
		if (!u->status) {
			mg_link_params_t lp = {u->conn_int, u->latency, u->timeout};
			if (mg_link_valid(&lp)) {
				s_link = lp;
			}
		}
		post(&ev);
		break;
	}
	default:
		break;
	}
}

static int handle_index(uint16_t h)
{
	for (int i = 0; i < H_COUNT; i++) {
		if (s_h[i] == h) {
			return i;
		}
	}
	return -1;
}

static void respond(bk_gatt_if_t gif, uint16_t conn, uint32_t trans, uint16_t handle, uint16_t offset,
		    const uint8_t *val, uint16_t len, bk_gatt_status_t st)
{
	bk_gatt_rsp_t rsp;
	memset(&rsp, 0, sizeof(rsp));
	rsp.attr_value.auth_req = BK_GATT_AUTH_REQ_NONE;
	rsp.attr_value.handle = handle;
	rsp.attr_value.offset = offset;
	rsp.attr_value.len = len;
	rsp.attr_value.value = (uint8_t *)val;
	bk_ble_gatts_send_response(gif, conn, trans, st, &rsp);
}

/* A write on the phone's link to our table (i: its handle's index), on the host's task: false when it couldn't be
 * queued for the worker. */
static bool write_in(int i, const uint8_t *v, uint16_t len)
{
	uint16_t ccc = len >= 2 ? (uint16_t)(v[0] | v[1] << 8) : (len ? v[0] : 0);
	switch (i) {
	case H_MG_CTL:
		return control_write(v, len);
	case H_MG_DATA:
		return post_data(EV_WRITE, MG_CH_DATA, v, len, 0);
	case H_LS_RX:
		return post_data(EV_SETUP_RX, 0, v, len, 0);
	case H_NUS_RX:
		return post_data(EV_NUS_RX, 0, v, len, 0);
	case H_SMP_CHR:
		return post_data(EV_SMP, 0, v, len, 0);
	case H_MG_CTL_CCC:
	case H_MG_DATA_CCC: {
		bool ctl = i == H_MG_CTL_CCC;
		ev_t ev = {.type = EV_SUB, .a = ctl ? MG_CH_CONTROL : MG_CH_DATA, .b = (ccc & 1) != 0, .gen = link_gen()};
		if (!post(&ev)) {
			return false;
		}
		s_ccc[ctl ? 0 : 1] = ccc;
		return true;
	}
	case H_LS_TX_CCC:
		s_ccc[2] = ccc;
		s_sub_setup = (ccc & 1) != 0;
		return true;
	case H_NUS_TX_CCC:
		s_ccc[3] = ccc;
		s_sub_nus = (ccc & 1) != 0;
		return true;
	case H_BAS_LVL_CCC:
		s_ccc[4] = ccc;
		return true;
	case H_SMP_CCC:
		s_ccc[5] = ccc;
		return true;
	default:
		return true;
	}
}

static int32_t gatts_cb(bk_gatts_cb_event_t event, bk_gatt_if_t gif, bk_ble_gatts_cb_param_t *cp)
{
	switch (event) {
	case BK_GATTS_REG_EVT:
		s_gatts_if = cp->reg.gatt_if;
		rtos_set_semaphore(&s_sync);
		break;
	case BK_GATTS_CREAT_ATTR_TAB_EVT:
		for (int i = 0; i < cp->add_attr_tab.num_handle && i < s_tab_count; i++) {
			s_tab_handles[i] = cp->add_attr_tab.handles[i];
		}
		rtos_set_semaphore(&s_sync);
		break;
	case BK_GATTS_START_EVT:
		rtos_set_semaphore(&s_sync);
		break;
	case BK_GATTS_CONNECT_EVT: {
		if (cp->connect.link_role == 0) {
			break;   /* a link we made as a central (components/mg_linkcmds) is never the phone's */
		}
		ev_t ev = {.type = EV_CONNECT};
		memcpy(s_peer, cp->connect.remote_bda, sizeof(s_peer));
		/* the link's own state starts here, before any of its writes */
		s_mtu = 23;
		memset(s_ccc, 0, sizeof(s_ccc));
		s_sub_nus = s_sub_setup = false;
		__atomic_store_n(&s_inflight, 0, __ATOMIC_RELEASE);
		s_conn = cp->connect.conn_id;
		__atomic_store_n(&s_conn_seq0, s_ctl_seq, __ATOMIC_RELAXED);   /* this link's Control writes come after it */
		__atomic_fetch_add(&s_conn_gen, 1, __ATOMIC_ACQ_REL);
		post(&ev);
		break;
	}
	case BK_GATTS_DISCONNECT_EVT: {
		if (cp->disconnect.conn_id != s_conn) {
			break;   /* not the phone's link */
		}
		ev_t ev = {.type = EV_DISCONNECT};
		s_disc_reason = (uint8_t)cp->disconnect.reason;
		s_conn = 0xFFFF;
		s_sub_nus = s_sub_setup = false;
		__atomic_store_n(&s_inflight, 0, __ATOMIC_RELEASE);
		__atomic_fetch_add(&s_disc_gen, 1, __ATOMIC_ACQ_REL);
		post(&ev);
		break;
	}
	case BK_GATTS_MTU_EVT: {
		if (cp->mtu.conn_id != s_conn) {
			break;
		}
		ev_t ev = {.type = EV_MTU};
		s_mtu = cp->mtu.mtu;
		__atomic_fetch_add(&s_mtu_gen, 1, __ATOMIC_ACQ_REL);
		post(&ev);
		break;
	}
	case BK_GATTS_CONF_EVT:
		if (cp->conf.conn_id == s_conn) {
			tx_give();
		}
		break;
	case BK_GATTS_READ_EVT: {
		struct gatts_read_evt_param *r = &cp->read;
		if (!r->need_rsp) {
			break;
		}
		int i = r->conn_id == s_conn ? handle_index(r->handle) : -1;   /* only the phone reads our table */
		uint8_t buf[40];
		uint16_t n = 0;
		if (i == H_LS_TX) {
			n = (uint16_t)mg_bk_setup_read_status((char *)buf, sizeof(buf));
		} else if (i == H_MG_CTL_CCC || i == H_MG_DATA_CCC || i == H_LS_TX_CCC || i == H_NUS_TX_CCC ||
			   i == H_BAS_LVL_CCC || i == H_SMP_CCC) {
			uint16_t v = i == H_MG_CTL_CCC ? s_ccc[0] : i == H_MG_DATA_CCC ? s_ccc[1] : i == H_LS_TX_CCC ? s_ccc[2]
				   : i == H_NUS_TX_CCC ? s_ccc[3] : i == H_SMP_CCC ? s_ccc[5] : s_ccc[4];
			buf[0] = v & 0xFF;
			buf[1] = v >> 8;
			n = 2;
		}
		uint16_t off = r->offset < n ? r->offset : n;
		respond(gif, r->conn_id, r->trans_id, r->handle, r->offset, buf + off, n - off,
			i >= 0 ? BK_GATT_OK : BK_GATT_READ_NOT_PERMIT);
		break;
	}
	case BK_GATTS_WRITE_EVT: {
		struct gatts_write_evt_param *w = &cp->write;
		int i = w->conn_id == s_conn ? handle_index(w->handle) : -1;   /* only the phone writes our table */
		if (w->is_prep) {
			/* no long writes: every value here fits one write (a refusal, never an OK for data that goes nowhere) */
			if (w->need_rsp) {
				respond(gif, w->conn_id, w->trans_id, w->handle, w->offset, NULL, 0, BK_GATT_REQ_NOT_SUPPORTED);
			}
			break;
		}
		if (w->len > (uint16_t)(s_mtu - 3)) {
			/* One write is one PDU here (long writes refused above), so a real value fits MTU-3 bytes; the
			 * host has delivered impossible lengths for malformed PDUs, and trusting one would copy memory
			 * far past the write. Refused, never read. */
			BK_LOGE(TAG, "a %u B write past the MTU's %u: refused\r\n", (unsigned)w->len, (unsigned)(s_mtu - 3));
			if (w->need_rsp) {
				respond(gif, w->conn_id, w->trans_id, w->handle, w->offset, NULL, 0, BK_GATT_INVALID_ATTR_LEN);
			}
			break;
		}
		bool taken = i >= 0 && write_in(i, w->value, w->len);
		if (w->need_rsp) {
			/* OK only for a write the worker has (or that needs nothing more): one the queue couldn't take is refused */
			respond(gif, w->conn_id, w->trans_id, w->handle, w->offset, w->value, w->len,
				taken ? BK_GATT_OK : i >= 0 ? BK_GATT_INSUF_RESOURCE : BK_GATT_WRITE_NOT_PERMIT);
		}
		break;
	}
	case BK_GATTS_EXEC_WRITE_EVT:
		/* nothing is ever prepared (above): answered, as Beken's own server does */
		if (cp->exec_write.need_rsp) {
			respond(gif, cp->exec_write.conn_id, cp->exec_write.trans_id, 0, 0, NULL, 0, BK_GATT_OK);
		}
		break;
	default:
		break;
	}
	return 0;
}

int mg_bk_ble_setup_notify(const uint8_t *data, size_t len)
{
	uint16_t conn = s_conn;
	if (conn == 0xFFFF || !s_sub_setup) {
		return -1;
	}
	if (len > (size_t)(s_mtu - 3)) {
		return -2;
	}
	return notify_on(s_h[H_LS_TX], data, (uint16_t)len, 0) ? MGLS_AGAIN : MGLS_OK;
}

int mg_bk_ble_smp_notify(const uint8_t *data, uint16_t len)
{
	uint16_t conn = s_conn;
	if (conn == 0xFFFF || !(s_ccc[5] & 1) || len > s_mtu - 3) {
		return -1;
	}
	return notify_on(s_h[H_SMP_CHR], data, len, 0);
}

uint16_t mg_bk_ble_mtu(void)
{
	return s_mtu;
}

#if CONFIG_MG_AUTOMATION
/* Hold off the connected (or last) phone for secs (0 clears): drop it now and at every reconnect. */
void mg_bk_ble_pause(uint32_t secs)
{
	if (!secs) {
		s_hold_until = 0;
		return;
	}
	static const bk_bd_addr_t none;
	memcpy(s_hold_addr, s_peer, sizeof(s_peer));
	s_hold_any = !memcmp(s_peer, none, sizeof(none));   /* no phone since the boot: the first one that proves */
	s_hold_until = mg_now_ms() + secs * 1000;
	if (!s_hold_until) {
		s_hold_until = 1;
	}
	if (s_conn != 0xFFFF) {
		bk_ble_gap_disconnect(s_peer);
	}
}

bool mg_bk_ble_pause_waiting(void)
{
	return s_hold_any && s_hold_until && (int32_t)(s_hold_until - mg_now_ms()) > 0;
}

/* A connection's token proof matched (worker, mg_lock held). During a pause every set-up phone is held off,
 * whatever address it uses (phones rotate private addresses between connections); a bench tool has no proof. */
static void proof_matched(void)
{
	if (!s_hold_until || (int32_t)(s_hold_until - mg_now_ms()) <= 0 || s_conn == 0xFFFF) {
		return;
	}
	s_hold_any = false;
	memcpy(s_hold_addr, s_peer, sizeof(s_peer));
	BK_LOGI(TAG, "ble pause: the phone that just proved is held off (%u s left)\r\n",
		(unsigned)((s_hold_until - mg_now_ms()) / 1000));
	bk_ble_gap_disconnect(s_peer);
}
#endif

/* ---- a short connection interval while an update runs (mg_bk_link.c decides; worker only) ---- */
static const char *ms(uint16_t units, char *buf)   /* "30.00 ms" from 1.25 ms units; "?" unknown */
{
	if (!units) {
		return "?";
	}
	snprintf(buf, 16, "%u.%02u ms", units * 5 / 4, units * 125 % 100);
	return buf;
}

static void link_now(mg_link_params_t *out)
{
	mg_link_params_t lp = s_link;
	*out = lp;
}

static void fast_send(const char *why, const mg_link_req_t *r)
{
	char a[16], b[16];
	bk_ble_conn_update_params_t p;
	memset(&p, 0, sizeof(p));
	memcpy(p.bda, s_peer, sizeof(p.bda));
	p.min_int = r->min_int;
	p.max_int = r->max_int;
	p.latency = r->latency;
	p.timeout = r->timeout;
	s_fast_at = mg_now_ms();
	int rc = bk_ble_gap_update_conn_params(&p);
	BK_LOGI(TAG, "%s: asked %s-%s, latency %u, timeout %u ms%s\r\n", why, ms(r->min_int, a), ms(r->max_int, b),
		r->latency, r->timeout * 10u, rc ? " (the stack refused to send it)" : "");
	if (rc && (s_fast.state == MG_FAST_ASK_WIDE || s_fast.state == MG_FAST_ASK_15)) {
		mg_link_params_t cur;
		mg_link_req_t next;
		link_now(&cur);
		if (mg_link_fast_answer(&s_fast, true, &cur, &next)) {
			fast_send("update: 15 ms", &next);
		}
	}
}

void mg_bk_ble_fast_link(bool on)
{
	char a[16];
	mg_link_params_t cur;
	mg_link_req_t r;
	if (s_conn == 0xFFFF) {
		return;
	}
	link_now(&cur);
	if (on) {
		if (s_fast.state != MG_FAST_OFF) {
			return;
		}
		if (mg_link_fast_begin(&s_fast, &cur, &r)) {
			BK_LOGI(TAG, "update: the link's interval is %s\r\n", ms(cur.interval, a));
			fast_send("update: 7.5-15 ms", &r);
		} else {
			BK_LOGI(TAG, "update: the interval is already %s: nothing asked\r\n", ms(cur.interval, a));
		}
	} else if (s_fast.state != MG_FAST_OFF) {
		if (mg_link_fast_end(&s_fast, &cur, &r)) {
			fast_send("update over: the link's own interval back", &r);
		} else {
			BK_LOGI(TAG, "update over: the interval stays %s (nothing of ours to give back)\r\n", ms(cur.interval, a));
		}
	}
}

/* A parameter update completed (refused: the stack's status), or nothing came for our request in 3 s. */
static void fast_answer(bool refused)
{
	mg_link_params_t cur;
	mg_link_req_t r;
	char a[16];
	uint8_t was = s_fast.state;
	link_now(&cur);
	if (mg_link_fast_answer(&s_fast, refused, &cur, &r)) {
		BK_LOGI(TAG, "update: 7.5-15 ms %s\r\n", refused ? "refused or unanswered" : "not granted");
		fast_send("update: 15 ms (Apple's form)", &r);
	} else if (was == MG_FAST_ASK_WIDE || was == MG_FAST_ASK_15) {
		BK_LOGI(TAG, "update: %s, the update runs at %s\r\n",
			s_fast.state == MG_FAST_ON ? "granted" : "not granted", ms(cur.interval, a));
	}
}

static void fast_tick(uint32_t now)
{
	if ((s_fast.state == MG_FAST_ASK_WIDE || s_fast.state == MG_FAST_ASK_15) && now - s_fast_at > 3000) {
		BK_LOGI(TAG, "update: no answer to the interval request in 3 s\r\n");
		fast_answer(true);
	}
}

void mg_bk_ble_disconnect(void)
{
	if (s_conn != 0xFFFF) {
		bk_ble_gap_disconnect(s_peer);
	}
}

/* The connection may read the log over the Nordic UART: bench builds, a central that passed this connection's token
 * proof, or a gadget that isn't set up and saves no Wi-Fi network (a record not loaded counts as saving one): the
 * Wi-Fi log names the saved networks, their access points and addresses, and an unpair whose wipe isn't done yet may
 * leave some on flash. Every input read in one hold of mg_lock, which a setup's commit, a clear and a proof take
 * too. */
static bool nus_owner(void)
{
#if CONFIG_MG_AUTOMATION
	return true;
#else
	return mg_proto_proof_matched(&s_proto) || (!mg_bk_set_up() && !mg_bk_wifi_saved());
#endif
}

/* The connection's Nordic UART lines may change state: bench builds, or a central that passed this connection's
 * token proof (set up or not, as the ESP32's release builds: an unset gadget has no proof to pass). Under mg_lock. */
static bool nus_proven(void)
{
#if CONFIG_MG_AUTOMATION
	return true;
#else
	return mg_proto_proof_matched(&s_proto);
#endif
}

/* NUS TX: one line of console output (never audio, keys or user content). */
static void nus_out(const char *s, void *ctx)
{
	(void)ctx;
	uint16_t conn = s_conn;
	if (conn == 0xFFFF || !s_sub_nus) {
		return;
	}
	size_t len = strlen(s), max = (size_t)(s_mtu - 3);
	while (len) {
		size_t n = len < max ? len : max;
		if (notify_on(s_h[H_NUS_TX], s, (uint16_t)n, 0) != 0) {
			return;
		}
		s += n;
		len -= n;
	}
}

/* ---- the Nordic UART log mirror ----
 * Every log line (bk_printf_ext, wrapped at link time) also goes into a ring the worker drains to NUS TX while
 * the mirror is on (s_nus_mirror). Lines never carry tokens or keys (the code never logs them). */
#define NUS_RING 4096
static char s_nus_ring[NUS_RING] __attribute__((section(".psram.bss")));
static volatile uint32_t s_nus_head, s_nus_tail;

void __real_bk_printf_ext(int level, char *tag, const char *fmt, ...);

static void (*volatile s_log_tap)(const char *line, size_t n);

void mg_bk_log_set_tap(void (*tap)(const char *line, size_t n))
{
	s_log_tap = tap;
}

/* The line for the mirror and the tap, in its own frame: gone before the SDK's own formatting runs, so a logging task's
 * stack holds one line buffer at a time. */
static void __attribute__((noinline)) mirror_line(void (*tap)(const char *line, size_t n), const char *tag,
						  const char *fmt, va_list ap)
{
	char line[200];
	int n = snprintf(line, sizeof(line), "%s:", tag ? tag : "");
	if (n > 0 && n < (int)sizeof(line)) {
		n += vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
	}
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	if (n > 0 && tap) {
		tap(line, (size_t)n);
	}
	if (!s_nus_mirror) {
		return;
	}
	GLOBAL_INT_DECLARATION();
	GLOBAL_INT_DISABLE();
	for (int i = 0; i < n; i++) {
		uint32_t next = (s_nus_head + 1) % NUS_RING;
		if (next == s_nus_tail) {
			break;   /* full: the rest of the line is dropped */
		}
		s_nus_ring[s_nus_head] = line[i];
		s_nus_head = next;
	}
	GLOBAL_INT_RESTORE();
}

void __wrap_bk_printf_ext(int level, char *tag, const char *fmt, ...)
{
	va_list ap;
	void (*tap)(const char *line, size_t n) = s_log_tap;
	if ((s_nus_mirror || tap) && level <= BK_LOG_INFO) {
		va_start(ap, fmt);
		mirror_line(tap, tag, fmt, ap);
		va_end(ap);
	}
	va_start(ap, fmt);
	bk_vprintf_ext(level, tag, fmt, ap);
	va_end(ap);
}

/* Up to a few notifications a round, whole lines where they fit. Each goes out in one hold of mg_lock with the check
 * that the gate the round opened still holds for the same owner (the link's proof, or an unset gadget saving no
 * network; the owner generation): a Forget, unpair, revocation, re-setup or a saved network, each under that lock, ends
 * the mirror before the next notification, and what the ring took while it was closed, or across an owner change,
 * never goes out. */
static void nus_drain(void)
{
	size_t max = (size_t)(s_mtu - 3) < 180 ? (size_t)(s_mtu - 3) : 180;
	for (int k = 0; k < 4; k++) {
		mg_lock();
		bool open = s_conn != 0xFFFF && s_sub_nus && s_nus_mirror && nus_owner() &&
			    (!MG_BK_RELEASE || s_mirror_gen == mg_bk_setup_owner_gen());
		if (!open) {
			s_nus_mirror = false;
			s_nus_tail = s_nus_head;   /* what the ring held when the mirror went off never goes out */
			mg_unlock();
			return;
		}
		char chunk[180];
		size_t n = 0;
		uint32_t t = s_nus_tail;
		while (t != s_nus_head && n < max) {
			chunk[n++] = s_nus_ring[t];
			t = (t + 1) % NUS_RING;
		}
		bool sent = n && notify_on(s_h[H_NUS_TX], chunk, (uint16_t)n, 4) == 0;
		if (sent) {
			s_nus_tail = t;
		}
		mg_unlock();
		if (!sent) {
			return;
		}
	}
}

/* ---- the worker ---- */
static void link_up(void)
{
#if CONFIG_MG_AUTOMATION
	if (s_hold_until && (int32_t)(s_hold_until - mg_now_ms()) > 0 && !memcmp(s_peer, s_hold_addr, sizeof(s_peer))) {
		BK_LOGI(TAG, "held-off phone dropped (ble pause, %u s left)\r\n", (unsigned)((s_hold_until - mg_now_ms()) / 1000));
		bk_ble_gap_disconnect(s_peer);
		return;
	}
#endif
	s_w_up = true;
	s_w_seq0 = __atomic_load_n(&s_conn_seq0, __ATOMIC_ACQUIRE);
	memset(&s_fast, 0, sizeof(s_fast));
	s_nus_tail = s_nus_head;   /* nothing logged before this link reaches it */
	BK_LOGI(TAG, "connected (conn %u)\r\n", s_conn);
	mg_lock();
	mg_proto_connect(&s_proto);
	mg_bk_setup_connected(mg_now_ms());
	mg_cmd_link(true);
	s_out_conn_gen = s_w_conn_gen;
	s_out_disc_gen = s_w_disc_gen;
	__atomic_store_n(&s_out_conn, s_conn, __ATOMIC_RELEASE);
	mg_unlock();
	mg_bk_ui_link_changed();
}

void aitoy_haptics_link_drop(void);   /* aitoy_motion_proto.h */

static void link_down(void)
{
	__atomic_store_n(&s_out_conn, 0xFFFF, __ATOMIC_RELEASE);   /* nothing more goes out for it */
	s_w_up = false;
	BK_LOGI(TAG, "disconnected (reason 0x%02x)\r\n", s_disc_reason);
	mg_lock();
	mg_proto_disconnect(&s_proto);
	aitoy_haptics_link_drop();   /* a client's pattern stops with its link */
	mg_bk_setup_disconnected();
	s_capture.requested = false;
	mg_cmd_link(false);
	mg_unlock();
	mg_bk_smp_disconnected();
	memset(&s_fast, 0, sizeof(s_fast));
	s_nus_mirror = false;
	mg_bk_ui_link_changed();
}

/* Catches up on the link changes the host's task counted: the old link's end, then a new link, then its MTU, then
 * the Control writes' arrivals and a stop_mic this link wrote (control_write). Each round and before each queued
 * event, so a full queue never loses one. A link that came and went unseen leaves nothing to undo. */
static void link_sync(void)
{
	/* The Control and stop_mic arrivals before the link counts: a stop written after a connect this round sees is
	 * applied after that connect's link_up (next round at the latest), never to the link before it. */
	uint32_t a = __atomic_load_n(&s_ctl_seq, __ATOMIC_ACQUIRE);
	uint32_t st = __atomic_load_n(&s_stop_seq, __ATOMIC_ACQUIRE);
	uint32_t d = __atomic_load_n(&s_disc_gen, __ATOMIC_ACQUIRE);
	if (d != s_w_disc_gen) {
		s_w_disc_gen = d;
		s_adv_dirty = true;
		if (s_w_up) {
			link_down();
		}
	}
	uint32_t c = __atomic_load_n(&s_conn_gen, __ATOMIC_ACQUIRE);
	if (c != s_w_conn_gen) {
		s_w_conn_gen = c;
		s_adv_on = false;   /* advertising stopped at that connection, wherever the worker was when it came */
		if (c != d) {   /* more connects than disconnects: a link is up */
			link_up();
		}
	}
	uint32_t m = __atomic_load_n(&s_mtu_gen, __ATOMIC_ACQUIRE);
	if (m != s_w_mtu_gen) {
		s_w_mtu_gen = m;
		if (s_w_up) {
			uint16_t mtu = s_mtu;
			BK_LOGI(TAG, "MTU %u\r\n", mtu);
			mg_lock();
			mg_proto_set_mtu(&s_proto, mtu);
			mg_bk_setup_mtu(mtu);
			mg_unlock();
		}
	}
	if (!s_w_up) {
		return;   /* with no link applied a stop stays unread: the next link's start decides whose it is (s_w_seq0) */
	}
	if (a != s_w_ctl_seq || st != s_w_stop_seq) {
		mg_lock();
		mg_proto_arrived(&s_proto, a);   /* what ends by itself meanwhile ended after the writes still queued */
		if (st != s_w_stop_seq && (int32_t)(st - s_w_seq0) > 0) {   /* an earlier link's stop goes with it */
			uint8_t stop = mg_command_stop_mic;
			mg_cmd_before_write();
			mg_proto_write_at(&s_proto, MG_CH_CONTROL, &stop, 1, st);
		}
		mg_unlock();
	}
	s_w_ctl_seq = a;
	s_w_stop_seq = st;
}

static void on_event(ev_t *ev)
{
	link_sync();
	switch (ev->type) {
	case EV_WRITE:
	case EV_SUB:
	case EV_SETUP_RX:
	case EV_NUS_RX:
	case EV_SMP:
		if (!s_w_up || ev->gen != s_w_conn_gen) {
			ev->type = EV_KICK;   /* an earlier link's: dropped */
		}
		break;
	default:
		break;
	}
	switch (ev->type) {
	case EV_CONNECT:
	case EV_DISCONNECT:
	case EV_MTU:
		break;   /* link_sync() took them */
	case EV_SUB:
		mg_lock();
		mg_proto_subscribe(&s_proto, (mg_ch_t)ev->a, ev->b);
		mg_unlock();
		mg_bk_ui_link_changed();
		break;
	case EV_WRITE:
		mg_lock();
		mg_cmd_before_write();
		mg_proto_write_at(&s_proto, (mg_ch_t)ev->a, ev->data, ev->len, ev->seq);
		mg_unlock();
		break;
	case EV_SETUP_RX:
		mg_lock();
		mg_bk_setup_rx(ev->data, ev->len);
		mg_unlock();
		break;
	case EV_NUS_RX: {
		char line[160];
		size_t n = ev->len;
		while (n && (ev->data[n - 1] == '\n' || ev->data[n - 1] == '\r')) {
			n--;
		}
		if (n >= sizeof(line)) {
			nus_out("@? a line of at most 159 characters\r\n", NULL);   /* never a shortened one (a URL) */
			break;
		}
		memcpy(line, ev->data, n);
		line[n] = 0;
		mg_lock();
		bool owner = nus_proven();
		uint32_t gen = mg_bk_setup_owner_gen();
		mg_unlock();
		mg_bk_console_nus_line(line, owner, gen, nus_out, NULL);
		break;
	}
	case EV_RUN:
		ev->run(ev->data);
		ev->data = NULL;
		break;
	case EV_SMP:
		mg_bk_smp_rx(ev->data, ev->len);
		break;
	case EV_CONN_PARAMS: {
		mg_link_params_t cur;
		char a[16];
		link_now(&cur);
		if (ev->b == 2) {
			BK_LOGI(TAG, "link: the central asks for new parameters (from %s): accepted\r\n", ms(ev->len, a));
			break;
		}
		if (ev->b) {
			BK_LOGI(TAG, "link: interval %s, latency %u, timeout %u ms\r\n", ms(cur.interval, a), cur.latency,
				cur.timeout * 10u);
			break;
		}
		if (ev->a) {
			BK_LOGI(TAG, "connection parameters: update refused (status 0x%x), interval stays %s\r\n", ev->len,
				ms(cur.interval, a));
		} else {
			BK_LOGI(TAG, "connection parameters updated: interval %s, latency %u, timeout %u ms\r\n",
				ms(cur.interval, a), cur.latency, cur.timeout * 10u);
		}
		fast_answer(ev->a != 0);
		break;
	}
	default:
		break;
	}
	if (ev->data) {
		memset(ev->data, 0, ev->len);
		free(ev->data);
	}
}

static volatile uint32_t s_worker_beat;
static bool s_was_ready, s_was_proven;   /* worker only */

static uint32_t now_plus(uint32_t ms)
{
	return mg_now_ms() + ms;
}

/* The Battery Service level changed: notify a subscribed client, and report_battery_status to the app. */
static void battery_changed(void)
{
	s_bat_level = mg_bk_battery_level();
	if (s_conn != 0xFFFF && (s_ccc[4] & 1)) {
		(void)notify_on(s_h[H_BAS_LVL], &s_bat_level, 1, 0);
	}
	mg_lock();
	mg_proto_report_battery(&s_proto);
	mg_unlock();
}

uint32_t mg_bk_worker_beat_ms(void)
{
	return s_worker_beat;
}

static void worker(void *arg)
{
	(void)arg;
	uint32_t next_tick = 0, next_battery = now_plus(5000);
	for (;;) {
		s_worker_beat = mg_now_ms();
		link_sync();   /* a link's end or start applied before anything is sent for it */
		mg_lock();
		bool transfer = mg_proto_transfer_active(&s_proto);
		bool streaming = mg_play_active(&s_play) || s_proto.flush_update_owed;
		bool capq = mg_proto_capture_pump(&s_proto);
		bool session = mg_proto_session_pump(&s_proto);
		bool held = mg_proto_output_waiting(&s_proto);
		mg_capture_note();
		bool setup_busy = !mg_bk_setup_idle();
		uint32_t gen = mg_bk_setup_owner_gen();
		if (MG_BK_RELEASE && gen != s_mirror_gen) {
			s_nus_tail = s_nus_head;   /* what the ring took under the former owner never goes out (bench mirrors all) */
		}
		s_mirror_gen = gen;
		s_nus_mirror = s_sub_nus && nus_owner();
		bool ready = mg_proto_ready(&s_proto), proven = mg_proto_proof_matched(&s_proto);
		assist_proof_round(proven);
#if CONFIG_MG_AUTOMATION
		if (proven && !s_was_proven) {
			proof_matched();
		}
#endif
		s_was_proven = proven;
		mg_unlock();
		if (ready != s_was_ready) {
			s_was_ready = ready;
			mg_bk_ui_link_changed();   /* the app subscribed and asked for status, or stopped being ready */
		}
		bool nus = s_nus_tail != s_nus_head && s_sub_nus;
		uint32_t wait = transfer || streaming || capq || session || mg_cmd_busy() ? 5
				: held || setup_busy || nus ? 20 : 500;
		uint32_t smp_wait = mg_bk_smp_wait_ms();
		if (smp_wait < wait) {
			wait = smp_wait;
		}
		ev_t ev;
		if (rtos_pop_from_queue(&s_events, &ev, wait) == BK_OK) {
			on_event(&ev);
			/* at most a queue's worth a round: the rest of the round (and its heartbeat) never waits on a peer */
			for (int n = 1; n < QUEUE_LEN && rtos_pop_from_queue(&s_events, &ev, 0) == BK_OK; n++) {
				on_event(&ev);
			}
		}
		uint32_t now = mg_now_ms();
		mg_lock();
		clear_answer();
		if (transfer) {
			mg_proto_pump(&s_proto);
		}
		if (streaming) {
			mg_proto_stream_tick(&s_proto);
		}
		mg_bk_setup_poll(now);
		if ((int32_t)(now - next_tick) >= 0) {
			next_tick = now + 1000;
			mg_proto_tick(&s_proto);
		}
		mg_unlock();
		mg_bk_store_poll(now);   /* the settings changed: at most one store a round, a burst as one */
		if ((int32_t)(now - next_battery) >= 0) {
			next_battery = now + 30000;
			if (mg_bk_battery_poll()) {
				battery_changed();
			}
		}
		mg_bk_smp_service();
		mg_cmd_worker();
		mg_bk_app_worker();
		fast_tick(now);
		nus_drain();
		link_sync();   /* a link that just ended is torn down before advertising lets the next one in */
		adv_round();
	}
}

/* ---- identity ---- */
static void identity_init(void)
{
	uint8_t mac[6];
	bk_get_mac(mac, MAC_TYPE_BLUETOOTH);
	/* A static random address from the chip's Bluetooth MAC (top two bits set), stable across boots. */
	memcpy(s_bd_msb, mac, 6);
	s_bd_msb[0] |= 0xC0;
	for (int i = 0; i < 6; i++) {
		s_bd_lsb[i] = s_bd_msb[5 - i];
	}
	mgls_format_name(s_name, sizeof(s_name), MG_BK_MODEL, s_bd_msb);
	snprintf(s_short, sizeof(s_short), "%s-%02X%02X%02X", MG_BK_MODEL, s_bd_msb[3], s_bd_msb[4], s_bd_msb[5]);
}

const uint8_t *mg_bk_bd_addr(void)
{
	return s_bd_msb;
}

const char *mg_bk_name(void)
{
	return s_name;
}

const char *mg_bk_short_name(void)
{
	return s_short;
}

bool mg_bk_connected(void)
{
	return s_conn != 0xFFFF;
}

bool mg_bk_ready(void)
{
	return s_active && mg_proto_ready(&s_proto);
}

int mg_bk_ble_status(char *out, size_t cap)
{
	char iv[16];
	mg_lock();
	bool proven = mg_proto_proof_matched(mg_proto_get());
	mg_unlock();
	return snprintf(out, cap,
			"%s %02X:%02X:%02X:%02X:%02X:%02X %s, %s%s, mtu %u, interval %s, ready %d, adv %s, tx ok %u fail %u, "
			"inflight %u",
			s_name, s_bd_msb[0], s_bd_msb[1], s_bd_msb[2], s_bd_msb[3], s_bd_msb[4], s_bd_msb[5],
			mg_bk_set_up() ? "set up" : "not set up", s_conn != 0xFFFF ? "connected" : "not connected",
			s_conn != 0xFFFF ? (proven ? " (token proof matched)" : " (no token proof)") : "",
			s_mtu, ms(s_link.interval, iv), mg_bk_ready(), !s_adv_on ? "off" : s_adv_setup_turn ? "link-setup" : "musegadgets",
			(unsigned)s_tx_ok, (unsigned)s_tx_fail, (unsigned)tx_used());
}

static int create_table(bk_gatts_attr_db_t *db, int n, uint16_t *handles, const char *what)
{
	s_tab_handles = handles;
	s_tab_count = n;
	if (bk_ble_gatts_create_attr_tab(db, s_gatts_if, n, 30) != 0) {
		BK_LOGE(TAG, "GATT: %s table refused\r\n", what);
		return -1;
	}
	if (rtos_get_semaphore(&s_sync, SYNC_MS) != BK_OK) {
		BK_LOGE(TAG, "GATT: %s table timed out\r\n", what);
		return -2;
	}
	bk_ble_gatts_start_service(handles[0]);
	rtos_get_semaphore(&s_sync, SYNC_MS);
	return 0;
}

void aitoy_motion_proto(mg_proto_config_t *cfg, mg_proto_ops_t *ops);   /* aitoy_motion_proto.h */

int mg_bk_ble_start(void)
{
	if (mg_bk_lock_init() != 0 || rtos_init_semaphore(&s_sync, 1) != BK_OK ||
	    rtos_init_queue(&s_events, "mg_ev", sizeof(ev_t), QUEUE_LEN) != BK_OK) {
		BK_LOGE(TAG, "no memory for the BLE glue\r\n");
		return -1;
	}
	identity_init();
	mg_bk_store_clock(&s_clock_off, &s_clock_flags);
	mg_bk_battery_init();

	mg_settings_t settings;
	mg_bk_store_settings(&settings);
	mg_play_init(&s_play, PLAY_BUFFER);
	mg_proto_config_t cfg = {
		.play = &s_play,
		.assistant = true,
		.ui_input = 0,
		/* Mic output only to a central that passed this connection's token proof; bench builds turn the
		 * bench switch on at boot instead (below). */
		.output_proof = true,
#if !CONFIG_MG_AUTOMATION
		.proof_inputs = true,   /* haptic_play waits for the proof on a set-up gadget */
		.press_gate = true,     /* the app's start_mic needs a press of the gadget's own key lately */
#else
		.bench_streams = true,
#endif
	};
	mg_proto_ops_t ops = {
		.notify = op_notify,
		.disconnect = op_disconnect,
		.capture = op_capture,
		.capq_alloc = op_capq_alloc,
		.capq_free = op_capq_free,
		.data_room = op_data_room,
		.mic_gain = op_mic_gain,
		.settings_changed = op_settings_changed,
		.now_ms = op_now,
		.mono_ms = op_mono,
		.ptt_off = op_ptt_off,
		.random = op_random,
		.play_kick = op_play_kick,
		.speaker_volume = op_speaker_volume,
		.set_speaker_volume = op_set_speaker_volume,
		.assistant_state = op_assistant_state,
		.proof_key = op_proof_key,
		.set_up = op_set_up,
		.proof_clear = op_proof_clear,
		.proof_clear_async = op_proof_clear_async,
		.clock_set = op_clock_set,
		.clock_get = op_clock_get,
		.reboot = op_reboot,
		.battery_status = op_battery_status,
		.link_mode = op_link_mode,
		.set_link_mode = op_set_link_mode,
		.link_params = op_link_params,
	};
	aitoy_motion_proto(&cfg, &ops);   /* the motor (haptics) and the app's power_off */
	mg_cmd_proto_setup(&cfg, &ops);   /* the device session and Muse commands (components/mg_cmd) */
	mg_lock();
	mg_proto_init(&s_proto, &cfg, &ops, &settings);
#if CONFIG_MG_AUTOMATION
	mg_proto_set_output_bench(&s_proto, true);   /* bench units: open output for the bench tools */
#endif
	mg_bk_setup_init(s_bd_msb);
	mg_unlock();

	bk_ble_gap_register_callback(gap_cb);
	bk_ble_gatts_register_callback(gatts_cb);
	if (bk_ble_gatts_app_register(0) != 0 || rtos_get_semaphore(&s_sync, SYNC_MS) != BK_OK) {
		BK_LOGE(TAG, "GATT app registration failed\r\n");
		return -2;
	}
	int rc = create_table(s_db_mg, sizeof(s_db_mg) / sizeof(s_db_mg[0]), &s_h[H_MG_SVC], "musegadgets");
	rc |= create_table(s_db_ls, sizeof(s_db_ls) / sizeof(s_db_ls[0]), &s_h[H_LS_SVC], "Link setup");
	rc |= create_table(s_db_nus, sizeof(s_db_nus) / sizeof(s_db_nus[0]), &s_h[H_NUS_SVC], "Nordic UART");
	rc |= create_table(s_db_bas, sizeof(s_db_bas) / sizeof(s_db_bas[0]), &s_h[H_BAS_SVC], "Battery");
	rc |= create_table(s_db_dis, sizeof(s_db_dis) / sizeof(s_db_dis[0]), &s_h[H_DIS_SVC], "Device Information");
	if (mg_bk_smp_check() == 0) {
		rc |= create_table(s_db_smp, sizeof(s_db_smp) / sizeof(s_db_smp[0]), &s_h[H_SMP_SVC], "MCUmgr SMP");
	} else {
		BK_LOGE(TAG, "SMP config refused: no firmware updates over Bluetooth\r\n");
	}
	if (rc) {
		return -3;
	}
	bk_ble_gap_set_device_name(s_name);
	if (adv_setup()) {
		BK_LOGE(TAG, "advertising setup failed\r\n");
	}
	s_active = true;
	if (rtos_create_thread(&s_worker, WORKER_PRIO, "mg_ble", worker, WORKER_STACK, NULL) != BK_OK) {
		BK_LOGE(TAG, "no memory for the worker\r\n");
		return -4;
	}
	BK_LOGI(TAG, "musegadgets BLE ready: %s, handles ctl %u data %u setup %u/%u nus %u/%u smp %u\r\n", s_name,
		s_h[H_MG_CTL], s_h[H_MG_DATA], s_h[H_LS_RX], s_h[H_LS_TX], s_h[H_NUS_RX], s_h[H_NUS_TX], s_h[H_SMP_CHR]);
	mg_ble_kick();
	return 0;
}
