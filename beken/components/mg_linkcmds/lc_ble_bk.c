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
 * The AI Toy's BLE central for Muse's ble.* commands (lc_ble.h), on Armino's host beside the gadget's own
 * peripheral link to the phone (components/muse_gadget/mg_bk_ble.c), and the ble.* command task.
 *
 * - One operation at a time, on the command task. GAP events reach it through the glue's one GAP callback
 *   (mg_bk_ble_set_central), GATT client events through its own GATT client app (registered at the first
 *   connect). Callbacks run on the host's task: they touch an operation's buffers only under s_mtx and only while
 *   it is the operation waiting for that event, so a late answer never writes into a buffer the task freed.
 * - The phone's link is the main path: the glue never takes a link the gadget made as a central (master role) for
 *   the phone's, and nothing here ever touches the phone's connection; a link of ours nothing waits for is dropped.
 * - Scans and connection setup take at most half the radio with no phone, a quarter with the phone connected and
 *   a tenth while a voice turn streams (scan_duty); a scan that runs into a turn is restarted at the lower duty.
 * - Only with CONFIG_MG_BLE_COMMANDS, as the ESP32's HOMEHUB_BLE_COMMANDS.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "components/bluetooth/bk_ble.h"
#include "components/bluetooth/bk_dm_bluetooth.h"
#include "components/bluetooth/bk_dm_gap_ble.h"
#include "components/bluetooth/bk_dm_gap_ble_types.h"
#include "components/bluetooth/bk_dm_gatt_common.h"
#include "components/bluetooth/bk_dm_gatt_types.h"
#include "components/bluetooth/bk_dm_gattc.h"

#include "lc_ble.h"
#include "lc_bk.h"
#include "mg_bk.h"

#if CONFIG_MG_BLE_COMMANDS

#define TAG "mg.blec"
#define APP_ID 0x4c43              /* "LC": our GATT client app */
#define EVT_MS 1500                /* a controller command's completion */

bool mg_bk_turn_streaming(void);   /* mg_bk_priv.h: a voice turn streams to or from the phone */

enum { OP_NONE = 0, OP_SYNC, OP_SCAN, OP_CONNECT, OP_CANCEL, OP_MTU, OP_DISC, OP_READ, OP_WRITE, OP_SEC, OP_DISCONNECT };

typedef struct {
	bool used;
	bool up;          /* the GATT client saw the link come up */
	bool gone;        /* it dropped: freed on the task (reap) */
	uint16_t conn;    /* the GATT connection id: Muse's "conn" */
	uint8_t addr[6];  /* LSB first, as the host keeps it */
	uint8_t addr_type;
	uint16_t mtu;
	bool encrypted;
	uint8_t disc;     /* 0 not started, 1 running, 2 done, 3 failed */
	ble_client_db_t *db;      /* PSRAM */
} slot_t;

static beken_mutex_t s_mtx;
static beken_semaphore_t s_done;
static bool s_ready;
static bk_gatt_if_t s_gattc_if;
static volatile bool s_gattc_reg;
static volatile bool s_central_on = true;
static slot_t s_conns[BLE_CLIENT_MAX_CONNS];

/* The operation the task waits for (under s_mtx). */
static struct {
	int kind;
	int status;
	uint16_t conn;
	uint8_t addr[6];           /* connect, secure: the peer */
	/* scan */
	ble_client_dev_t *devs;
	int max, count;
	uint32_t reports;
	const char *filter;
	bool scan_over;
	/* read, write: the attribute asked for */
	uint16_t handle;
	uint8_t *buf;
	size_t cap, len;
	/* connect */
	ble_client_db_t *db;               /* handed to the slot when the link comes up */
	uint16_t got_conn;
	bool gap_up;               /* the link layer connected (the GATT client's event not yet seen) */
} s_op;

/* A connect that completed after its wait: dropped as soon as the GATT client reports it. */
static uint8_t s_late_addr[6];
static volatile bool s_late;
static uint32_t s_late_until;

static struct {
	bool active;
	uint16_t conn, handle;
	uint32_t t0;
	ble_client_notification_t *out;
	int max, count;
	uint32_t dropped;
} s_sub;

#define KEPT_MAX 4
static struct {
	bool used;
	uint16_t conn, handle;
	ble_client_notification_t *buf;   /* BLE_CLIENT_MAX_NOTIFY, PSRAM */
	int count;
	uint32_t dropped;
} s_kept[KEPT_MAX];

static uint32_t s_scans, s_connects, s_fails;

/* ---- the operation ---- */

static void lock(void)
{
	rtos_lock_mutex(&s_mtx);
}

static void unlock(void)
{
	rtos_unlock_mutex(&s_mtx);
}

/* With s_mtx held: arm the operation after its own fields are set in the same hold. */
static void op_begin_locked(int kind, uint16_t conn, uint16_t handle)
{
	s_op.kind = kind;
	s_op.status = 0;
	s_op.conn = conn;
	s_op.handle = handle;
	while (rtos_get_semaphore(&s_done, 0) == BK_OK) {
	}
}

static void op_begin(int kind, uint16_t conn)
{
	lock();
	op_begin_locked(kind, conn, 0);
	unlock();
}

/* With s_mtx held: the result, and wake the task. */
static void op_complete(int status)
{
	s_op.status = status;
	s_op.kind = OP_NONE;
	rtos_set_semaphore(&s_done);
}

/* A link the peer or a supervision timeout ended, or this side's host: a dropped link to the commands. */
static int link_rc(int rc)
{
	return rc == LC_BC_LINK(0x08) || rc == LC_BC_LINK(0x13) || rc == LC_BC_LINK(0x16) ? BLE_CLIENT_EDISCONNECTED : rc;
}

/* Wait for the answer; afterwards no callback touches the operation. */
static int op_wait(uint32_t ms)
{
	bool done = rtos_get_semaphore(&s_done, ms) == BK_OK;
	lock();
	int status = s_op.status;
	if (!done) {
		s_op.kind = OP_NONE;
		s_op.len = 0;
	}
	s_op.buf = NULL;
	s_op.cap = 0;
	unlock();
	return done ? link_rc(status) : BLE_CLIENT_ETIMEOUT;
}

/* rc: the call that starts the operation. */
static int op_run(int rc, uint32_t ms)
{
	if (rc != 0) {
		lock();
		s_op.kind = OP_NONE;
		s_op.buf = NULL;
		s_op.cap = 0;
		s_op.len = 0;
		unlock();
		return rc == BK_ERR_BLE_NO_MEM ? BLE_CLIENT_ENOMEM : BLE_CLIENT_EBUSY;
	}
	return op_wait(ms);
}

static slot_t *slot_for(uint16_t conn)
{
	for (int i = 0; i < BLE_CLIENT_MAX_CONNS; i++) {
		if (s_conns[i].used && s_conns[i].up && !s_conns[i].gone && s_conns[i].conn == conn) {
			return &s_conns[i];
		}
	}
	return NULL;
}

static slot_t *slot_by_addr(const uint8_t *addr)
{
	for (int i = 0; i < BLE_CLIENT_MAX_CONNS; i++) {
		if (s_conns[i].used && !memcmp(s_conns[i].addr, addr, 6)) {
			return &s_conns[i];
		}
	}
	return NULL;
}

static void kept_drop(int i)
{
	lock();
	ble_client_notification_t *buf = s_kept[i].buf;
	memset(&s_kept[i], 0, sizeof(s_kept[i]));
	unlock();
	os_free(buf);
}

static void slot_free(slot_t *s)
{
	for (int i = 0; i < KEPT_MAX; i++) {
		if (s_kept[i].used && s_kept[i].conn == s->conn) {
			kept_drop(i);
		}
	}
	lock();
	ble_client_db_t *db = s->db;
	memset(s, 0, sizeof(*s));
	unlock();
	os_free(db);
}

static void reap(void)
{
	for (int i = 0; i < BLE_CLIENT_MAX_CONNS; i++) {
		if (s_conns[i].used && s_conns[i].gone) {
			BK_LOGI(TAG, "conn %u gone\r\n", s_conns[i].conn);
			slot_free(&s_conns[i]);
		}
	}
}

/* A link to bda came up for a connect that already gave up (within its 10 s). */
static bool late_for(const uint8_t *bda)
{
	if (s_late && (int32_t)(rtos_get_time() - s_late_until) > 0) {
		s_late = false;
	}
	return s_late && !memcmp(s_late_addr, bda, 6);
}

/* ---- scan duty ---- */

typedef struct {
	uint16_t itvl, win;   /* 0.625 ms units */
	const char *why;
} duty_t;

static duty_t scan_duty(void)
{
	if (mg_bk_turn_streaming()) {
		return (duty_t){256, 26, "a voice turn streams: 16 of 160 ms"};
	}
	if (mg_bk_connected()) {
		return (duty_t){192, 48, "the phone is connected: 30 of 120 ms"};
	}
	return (duty_t){96, 48, "30 of 60 ms"};
}

/* ---- GAP events (host task) ---- */

static void on_scan_report(const bk_ble_gap_ext_adv_reprot_t *r)
{
	s_op.reports++;
	int i;
	for (i = 0; i < s_op.count; i++) {
		if (!memcmp(s_op.devs[i].addr, r->addr, 6)) {
			break;
		}
	}
	ble_client_dev_t tmp, *d;
	if (i < s_op.count) {
		d = &s_op.devs[i];
	} else {
		d = &tmp;
		memset(d, 0, sizeof(*d));
		memcpy(d->addr, r->addr, 6);
		d->addr_type = r->addr_type;
	}
	d->rssi = r->rssi;
	if (r->event_type & 0x01) {   /* the report's connectable bit (legacy ADV_IND, DIRECT_IND and their responses) */
		d->connectable = true;
	}
	lc_adv_merge(d, r->adv_data, r->adv_data_len);
	if (d != &tmp) {
		return;
	}
	/* A new device: kept if there's room or it's stronger than the weakest kept. A name filter needs a name (it may
	 * come in the scan response, so a nameless device is kept until the list fills). */
	if (s_op.filter && s_op.filter[0] && d->name[0] && !lc_name_matches(d->name, s_op.filter)) {
		return;
	}
	if (s_op.count < s_op.max) {
		s_op.devs[s_op.count++] = *d;
		return;
	}
	int weakest = -1;
	for (int k = 0; k < s_op.count; k++) {
		if (weakest < 0 || s_op.devs[k].rssi < s_op.devs[weakest].rssi) {
			weakest = k;
		}
	}
	if (weakest >= 0 && s_op.devs[weakest].rssi < d->rssi) {
		s_op.devs[weakest] = *d;
	}
}

static void gap_ext(int event, void *arg)
{
	bk_ble_gap_cb_param_t *p = arg;
	if (!s_ready) {
		return;
	}
	lock();
	switch (event) {
	case BK_BLE_GAP_EXT_SCAN_PARAMS_SET_COMPLETE_EVT:
	case BK_BLE_GAP_SCAN_PARAM_SET_COMPLETE_EVT:
		if (s_op.kind == OP_SYNC) {
			op_complete(p->scan_params_set.status ? LC_BC_LINK(p->scan_params_set.status & 0xff) : 0);
		}
		break;
	case BK_BLE_GAP_EXT_SCAN_START_COMPLETE_EVT:
	case BK_BLE_GAP_SCAN_START_COMPLETE_EVT:
		if (s_op.kind == OP_SYNC) {
			op_complete(p->scan_start.status ? LC_BC_LINK(p->scan_start.status & 0xff) : 0);
		}
		break;
	case BK_BLE_GAP_SET_STATIC_RAND_ADDR_EVT:
		if (s_op.kind == OP_SYNC) {
			op_complete(p->set_rand_addr_cmpl.status ? LC_BC_LINK(p->set_rand_addr_cmpl.status & 0xff) : 0);
		}
		break;
	case BK_BLE_GAP_EXT_SCAN_STOP_COMPLETE_EVT:
	case BK_BLE_GAP_SCAN_STOP_COMPLETE_EVT:
		if (s_op.kind == OP_SYNC) {
			op_complete(0);
		}
		break;
	case BK_BLE_GAP_SCAN_TIMEOUT_EVT:
		if (s_op.kind == OP_SCAN) {
			s_op.scan_over = true;
			op_complete(0);
		}
		break;
	case BK_BLE_GAP_EXT_ADV_REPORT_EVT:
		if (s_op.devs) {
			on_scan_report(&p->ext_adv_report.params);
		}
		break;
	case BK_BLE_GAP_CONNECT_COMPLETE_EVT:
		if (p->connect_complete.link_role != 0) {
			break;
		}
		/* the running attempt's first: a new one to the same address isn't a late one */
		if (s_op.kind == OP_CONNECT && !memcmp(p->connect_complete.remote_bda, s_op.addr, 6)) {
			if (p->connect_complete.status) {
				op_complete(LC_BC_LINK(p->connect_complete.status & 0xff));
			} else {
				s_op.gap_up = true;   /* the GATT client's connect event follows */
			}
		} else if (!p->connect_complete.status &&
			   (late_for(p->connect_complete.remote_bda) || !slot_by_addr(p->connect_complete.remote_bda))) {
			/* A link of this central's that nothing waits for: it came up after its wait, even past the late window
			 * (a cancel that didn't take). Dropped. */
			bk_ble_gap_disconnect(p->connect_complete.remote_bda);
		}
		break;
	case BK_BLE_GAP_CONNECT_CANCEL_EVT:
		if (s_op.kind == OP_CANCEL) {
			op_complete(0);
		}
		break;
	case BK_BLE_GAP_DISCONNECT_COMPLETE_EVT: {
		slot_t *s = slot_by_addr(p->disconnect_complete.remote_bda);
		if (s && !s->gone) {
			s->gone = true;
			if (s_sub.active && s_sub.conn == s->conn) {
				s_sub.active = false;
			}
			if (s_op.kind != OP_NONE && s_op.conn == s->conn) {
				op_complete(s_op.kind == OP_DISCONNECT ? 0 : BLE_CLIENT_EDISCONNECTED);
			}
		}
		break;
	}
	case BK_BLE_GAP_AUTH_CMPL_EVT: {
		const bk_ble_auth_cmpl_t *a = &p->ble_security.auth_cmpl;
		slot_t *s = slot_by_addr(a->bd_addr);
		if (s && a->success) {
			s->encrypted = true;
		}
		if (s_op.kind == OP_SEC && !memcmp(a->bd_addr, s_op.addr, 6)) {
			op_complete(a->success ? 0 : LC_BC_LINK(a->fail_reason ? a->fail_reason : 0x05));
		}
		break;
	}
	default:
		break;
	}
	unlock();
}

/* ---- GATT client events (host task) ---- */

static void uuid_from_bk(const bk_bt_uuid_t *in, ble_client_uuid_t *out)
{
	memset(out, 0, sizeof(*out));
	if (in->len == BK_UUID_LEN_16) {
		out->type = 16;
		out->value[0] = in->uuid.uuid16 & 0xff;
		out->value[1] = in->uuid.uuid16 >> 8;
	} else if (in->len == BK_UUID_LEN_32) {
		out->type = 32;
		for (int i = 0; i < 4; i++) {
			out->value[i] = (in->uuid.uuid32 >> (8 * i)) & 0xff;
		}
	} else {
		out->type = 128;
		memcpy(out->value, in->uuid.uuid128, 16);
	}
}

static void disc_services(slot_t *s, const struct gattc_dis_res_service_evt_param *e)
{
	ble_client_db_t *db = s->db;
	for (uint32_t i = 0; db && i < e->count; i++) {
		if (db->num_svcs >= BLE_CLIENT_MAX_SVCS) {
			db->truncated = true;
			break;
		}
		ble_client_svc_t *v = &db->svcs[db->num_svcs++];
		uuid_from_bk(&e->array[i].srvc_id.uuid, &v->uuid);
		v->start = e->array[i].start_handle;
		v->end = e->array[i].end_handle;
	}
}

static void disc_chars(slot_t *s, const struct gattc_dis_res_char_evt_param *e)
{
	ble_client_db_t *db = s->db;
	for (uint32_t i = 0; db && i < e->count; i++) {
		uint16_t vh = e->array[i].char_value_handle;
		int svc = -1;
		for (int k = 0; k < db->num_svcs; k++) {
			if (db->svcs[k].start <= vh && vh <= db->svcs[k].end) {
				svc = k;
			}
		}
		bool dup = false;
		for (int k = 0; k < db->num_chrs; k++) {
			dup |= db->chrs[k].val_handle == vh;
		}
		if (svc < 0 || dup) {
			continue;
		}
		if (db->num_chrs >= BLE_CLIENT_MAX_CHRS) {
			db->truncated = true;
			break;
		}
		ble_client_chr_t *c = &db->chrs[db->num_chrs++];
		memset(c, 0, sizeof(*c));
		uuid_from_bk(&e->array[i].uuid.uuid, &c->uuid);
		c->def_handle = e->array[i].start_handle;
		c->val_handle = vh;
		c->properties = (uint8_t)e->array[i].prop;
		c->svc = (uint8_t)svc;
	}
}

static void disc_descs(slot_t *s, const struct gattc_dis_res_char_desc_evt_param *e)
{
	ble_client_db_t *db = s->db;
	for (uint32_t i = 0; db && i < e->count; i++) {
		if (e->array[i].uuid.uuid.len != BK_UUID_LEN_16 || e->array[i].uuid.uuid.uuid.uuid16 != BK_GATT_UUID_CHAR_CLIENT_CONFIG) {
			continue;
		}
		for (int k = 0; k < db->num_chrs; k++) {
			if (db->chrs[k].val_handle == e->array[i].char_handle) {
				db->chrs[k].cccd_handle = e->array[i].desc_handle;
			}
		}
	}
}

/* A connection's slot by its GATT id, the one coming up included. */
static slot_t *slot_any(uint16_t conn)
{
	for (int i = 0; i < BLE_CLIENT_MAX_CONNS; i++) {
		if (s_conns[i].used && !s_conns[i].gone && s_conns[i].conn == conn && s_conns[i].up) {
			return &s_conns[i];
		}
	}
	return NULL;
}

static int32_t gattc_cb(bk_gattc_cb_event_t event, bk_gatt_if_t gif, bk_ble_gattc_cb_param_t *p)
{
	lock();
	switch (event) {
	case BK_GATTC_REG_EVT:
		s_gattc_if = p->reg.gatt_if;
		s_gattc_reg = true;
		if (s_op.kind == OP_SYNC) {
			op_complete(p->reg.status ? LC_BC_LINK(p->reg.status & 0xff) : 0);
		}
		break;
	case BK_GATTC_CONNECT_EVT: {
		if (p->connect.link_role != 0) {
			break;   /* the phone's link to us */
		}
		if (s_op.kind != OP_CONNECT || memcmp(p->connect.remote_bda, s_op.addr, 6)) {
			if (late_for(p->connect.remote_bda)) {
				bk_ble_gap_disconnect(p->connect.remote_bda);   /* came up after its wait */
			}
			break;
		}
		/* the slot exists from here: the host's own discovery may start at once */
		slot_t *s = NULL;
		for (int i = 0; i < BLE_CLIENT_MAX_CONNS && !s; i++) {
			if (!s_conns[i].used) {
				s = &s_conns[i];
			}
		}
		if (!s) {
			op_complete(BLE_CLIENT_EFULL);
			break;
		}
		memset(s, 0, sizeof(*s));
		s->used = s->up = true;
		s->conn = p->connect.conn_id;
		memcpy(s->addr, p->connect.remote_bda, 6);
		s->mtu = 23;
		s->db = s_op.db;
		s_op.db = NULL;
		s_op.got_conn = s->conn;
		op_complete(0);
		break;
	}
	case BK_GATTC_DISCONNECT_EVT: {
		slot_t *s = slot_any(p->disconnect.conn_id);
		if (!s) {
			break;
		}
		s->gone = true;
		if (s_sub.active && s_sub.conn == s->conn) {
			s_sub.active = false;
		}
		for (int i = 0; i < KEPT_MAX; i++) {
			if (s_kept[i].used && s_kept[i].conn == s->conn) {
				s_kept[i].handle = 0;   /* takes nothing more */
			}
		}
		if (s_op.kind != OP_NONE && s_op.conn == s->conn) {
			op_complete(s_op.kind == OP_DISCONNECT ? 0 : BLE_CLIENT_EDISCONNECTED);
		}
		break;
	}
	case BK_GATTC_CFG_MTU_EVT: {
		slot_t *s = slot_any(p->cfg_mtu.conn_id);
		if (s && !p->cfg_mtu.status) {
			s->mtu = p->cfg_mtu.mtu;
		}
		if (s_op.kind == OP_MTU && s_op.conn == p->cfg_mtu.conn_id) {
			op_complete(p->cfg_mtu.status ? LC_BC_ATT(p->cfg_mtu.status & 0xff) : 0);
		}
		break;
	}
	case BK_GATTC_DIS_RES_SERVICE_EVT: {
		slot_t *s = slot_any(p->dis_res_service.conn_id);
		if (s) {
			if (s->disc != 1 && s->db) {
				memset(s->db, 0, sizeof(*s->db));
			}
			s->disc = 1;
			disc_services(s, &p->dis_res_service);
		}
		break;
	}
	case BK_GATTC_DIS_RES_CHAR_EVT: {
		slot_t *s = slot_any(p->dis_res_char.conn_id);
		if (s) {
			disc_chars(s, &p->dis_res_char);
		}
		break;
	}
	case BK_GATTC_DIS_RES_CHAR_DESC_EVT: {
		slot_t *s = slot_any(p->dis_res_char_desc.conn_id);
		if (s) {
			disc_descs(s, &p->dis_res_char_desc);
		}
		break;
	}
	case BK_GATTC_DIS_SRVC_CMPL_EVT: {
		slot_t *s = slot_any(p->dis_srvc_cmpl.conn_id);
		if (s) {
			s->disc = p->dis_srvc_cmpl.status ? 3 : 2;
		}
		if (s_op.kind == OP_DISC && s_op.conn == p->dis_srvc_cmpl.conn_id) {
			op_complete(p->dis_srvc_cmpl.status ? LC_BC_ATT(p->dis_srvc_cmpl.status & 0xff) : 0);
		}
		break;
	}
	/* A late answer to a read or write that timed out comes before the next one's (one ATT request at a time): its
	 * handle, when the host reports one, keeps it from completing another attribute's. */
	case BK_GATTC_READ_CHAR_EVT:
	case BK_GATTC_READ_DESCR_EVT:
		if (s_op.kind == OP_READ && s_op.conn == p->read.conn_id && (!p->read.handle || p->read.handle == s_op.handle)) {
			if (!p->read.status && s_op.buf) {
				size_t n = p->read.value_len < s_op.cap ? p->read.value_len : s_op.cap;
				memcpy(s_op.buf, p->read.value, n);
				s_op.len = n;
			}
			op_complete(p->read.status ? LC_BC_ATT(p->read.status & 0xff) : 0);
		}
		break;
	case BK_GATTC_WRITE_CHAR_EVT:
	case BK_GATTC_WRITE_DESCR_EVT:
	case BK_GATTC_PREP_WRITE_EVT:
		if (s_op.kind == OP_WRITE && s_op.conn == p->write.conn_id && (!p->write.handle || p->write.handle == s_op.handle)) {
			op_complete(p->write.status ? LC_BC_ATT(p->write.status & 0xff) : 0);
		}
		break;
	case BK_GATTC_EXEC_EVT:
		if (s_op.kind == OP_WRITE && s_op.conn == p->exec_cmpl.conn_id) {
			op_complete(p->exec_cmpl.status ? LC_BC_ATT(p->exec_cmpl.status & 0xff) : 0);
		}
		break;
	case BK_GATTC_NOTIFY_EVT: {
		uint16_t conn = p->notify.conn_id, handle = p->notify.handle;
		if (!slot_any(conn)) {
			break;
		}
		ble_client_notification_t v = {.handle = handle, .len = p->notify.value_len};
		uint16_t copy = v.len < BLE_CLIENT_NOTIFY_BYTES ? v.len : BLE_CLIENT_NOTIFY_BYTES;
		memcpy(v.data, p->notify.value, copy);
		if (s_sub.active && s_sub.conn == conn && s_sub.handle == handle) {
			if (s_sub.count < s_sub.max) {
				v.ms = rtos_get_time() - s_sub.t0;
				s_sub.out[s_sub.count++] = v;
			} else {
				s_sub.dropped++;
			}
		} else {
			for (int i = 0; i < KEPT_MAX; i++) {
				if (!s_kept[i].used || s_kept[i].conn != conn || s_kept[i].handle != handle) {
					continue;
				}
				if (s_kept[i].count < BLE_CLIENT_MAX_NOTIFY) {
					s_kept[i].buf[s_kept[i].count++] = v;
				} else {
					s_kept[i].dropped++;
				}
				break;
			}
		}
		break;
	}
	default:
		break;
	}
	unlock();
	(void)gif;
	return 0;
}

/* ---- setup ---- */

static bool ensure_ready(void)
{
	if (!s_ready || !s_central_on) {
		return false;
	}
	reap();
	return true;
}

/* The call this runs for (lc_job_left_ms): nothing that changes a peer starts once its time is up or its owner
 * changed, and a connect's or a pairing's wait ends with its time. */
static bool call_over(void)
{
	return lc_job_left_ms() == 0;
}

static uint32_t within_call(uint32_t ms)
{
	uint32_t l = lc_job_left_ms();
	return ms < l ? ms : l;
}

static int ensure_gattc(void)
{
	if (s_gattc_reg) {
		return 0;
	}
	bk_ble_gattc_register_callback(gattc_cb);
	op_begin(OP_SYNC, 0);
	int rc = op_run(bk_ble_gattc_app_register(APP_ID), EVT_MS);
	if (rc || !s_gattc_reg) {
		BK_LOGW(TAG, "the GATT client app didn't register (%d)\r\n", rc);
		return rc ? rc : BLE_CLIENT_ENOTREADY;
	}
	BK_LOGI(TAG, "GATT client registered (if %u)\r\n", s_gattc_if);
	return 0;
}

/* ---- our address when scanning and connecting ----
 * The controller scans and initiates from its own random address (HCI LE Set Random Address), not the advertising
 * set's: left unset, a scan or connect from a random address is refused as invalid parameters (0x12). It gets the
 * gadget's static address (the one the phone sees) before the first; if it won't take it, or a scan or connect is
 * refused for it, they go from the controller's public address from then on. */
static uint8_t s_own_type = BLE_ADDR_TYPE_RANDOM;
static bool s_own_done;

static uint8_t own_type(void)
{
	if (s_own_done) {
		return s_own_type;
	}
	s_own_done = true;
	const uint8_t *msb = mg_bk_bd_addr();
	uint8_t lsb[6];
	for (int i = 0; i < 6; i++) {
		lsb[i] = msb[5 - i];
	}
	op_begin(OP_SYNC, 0);
	int rc = op_run(bk_ble_gap_set_rand_addr(lsb), EVT_MS);
	if (rc) {
		s_own_type = BLE_ADDR_TYPE_PUBLIC;
		BK_LOGW(TAG, "the controller didn't take the static address (%d): scanning and connecting from its public one\r\n",
			rc);
	} else {
		BK_LOGI(TAG, "scanning and connecting from the static address %02X:%02X:%02X:%02X:%02X:%02X\r\n", msb[0], msb[1],
			msb[2], msb[3], msb[4], msb[5]);
	}
	return s_own_type;
}

/* Refused as invalid parameters from the random address: true once, the public address from then on. */
static bool own_fallback(int rc)
{
	if (rc != LC_BC_LINK(0x12) || s_own_type != BLE_ADDR_TYPE_RANDOM) {
		return false;
	}
	s_own_type = BLE_ADDR_TYPE_PUBLIC;
	BK_LOGW(TAG, "refused from the static address (0x12): scanning and connecting from the public one\r\n");
	return true;
}

/* ---- scan ---- */

static int scan_params(bool active, duty_t d)
{
	bk_ble_ext_scan_params_t p = {
		.own_addr_type = own_type(),   /* the gadget's own static address (above) */
		.filter_policy = BLE_SCAN_FILTER_ALLOW_ALL,
		.scan_duplicate = BLE_SCAN_DUPLICATE_DISABLE,
		.cfg_mask = BK_BLE_GAP_EXT_SCAN_CFG_UNCODE_MASK,
		.uncoded_cfg = {.scan_type = active ? BLE_SCAN_TYPE_ACTIVE : BLE_SCAN_TYPE_PASSIVE, .scan_interval = d.itvl,
				.scan_window = d.win},
		.coded_cfg = {.scan_type = active ? BLE_SCAN_TYPE_ACTIVE : BLE_SCAN_TYPE_PASSIVE, .scan_interval = d.itvl,
			      .scan_window = d.win},
	};
	op_begin(OP_SYNC, 0);
	int rc = op_run(bk_ble_gap_set_scan_params(&p), EVT_MS);
	return rc == BLE_CLIENT_ETIMEOUT ? 0 : rc;   /* some builds don't report the parameters: carry on */
}

static void scan_stop(void)
{
	op_begin(OP_SYNC, 0);
	(void)op_run(bk_ble_gap_stop_scan(), EVT_MS);
}

int ble_client_scan(uint32_t duration_ms, bool active, const char *name_filter, ble_client_dev_t *out, int max,
		    int *found, uint32_t *reports)
{
	if (found) {
		*found = 0;
	}
	if (reports) {
		*reports = 0;
	}
	if (!ensure_ready()) {
		return BLE_CLIENT_ENOTREADY;
	}
	if (!out || !found || max <= 0 || duration_ms < 100 || duration_ms > 30000) {
		return BLE_CLIENT_EINVAL;
	}
	s_scans++;
	lock();
	s_op.devs = out;
	s_op.max = max;
	s_op.count = 0;
	s_op.reports = 0;
	s_op.filter = name_filter;
	unlock();
	uint32_t t0 = rtos_get_time(), restarts = 0;
	int rc = 0;
	duty_t d = scan_duty();
	BK_LOGI(TAG, "scan %u ms (%s), duty %s\r\n", (unsigned)duration_ms, active ? "active" : "passive", d.why);
	for (;;) {
		uint32_t elapsed = rtos_get_time() - t0;
		if (elapsed + 50 >= duration_ms) {
			break;
		}
		uint32_t left = duration_ms - elapsed;
		if ((rc = scan_params(active, d)) != 0) {
			if (own_fallback(rc)) {
				continue;
			}
			break;
		}
		op_begin(OP_SYNC, 0);
		rc = op_run(bk_ble_gap_start_scan((left + 9) / 10, 0), EVT_MS);
		if (rc == BLE_CLIENT_ETIMEOUT) {
			rc = 0;   /* no start report from this host: the reports tell */
		}
		if (rc != 0) {
			if (own_fallback(rc)) {
				continue;
			}
			break;
		}
		/* Collect until the controller's timeout; restart at a lower duty if a voice turn starts meanwhile. */
		lock();
		s_op.kind = OP_SCAN;
		s_op.scan_over = false;
		unlock();
		bool over = false, retune = false;
		while (!over && !retune) {
			uint32_t now = rtos_get_time() - t0;
			if (now >= duration_ms + 2000) {
				break;
			}
			uint32_t wait = duration_ms + 2000 - now < 500 ? duration_ms + 2000 - now : 500;
			if (rtos_get_semaphore(&s_done, wait) == BK_OK) {
				over = true;
				break;
			}
			duty_t nd = scan_duty();
			retune = nd.win * 1000u / nd.itvl < d.win * 1000u / d.itvl;
			if (retune) {
				d = nd;
			}
		}
		lock();
		bool timed_out = !over;
		s_op.kind = OP_NONE;
		unlock();
		if (timed_out) {
			scan_stop();
		}
		if (!retune) {
			break;
		}
		restarts++;
		BK_LOGI(TAG, "scan: duty now %s\r\n", d.why);
	}
	lock();
	s_op.devs = NULL;
	int count = s_op.count < max ? s_op.count : max;
	uint32_t nrep = s_op.reports;
	unlock();
	if (rc != 0) {
		BK_LOGW(TAG, "scan didn't run (%d)\r\n", rc);
		return rc;
	}
	/* Nameless devices a name filter can't have matched go. */
	int n = 0;
	for (int i = 0; i < count; i++) {
		if (name_filter && name_filter[0] && !lc_name_matches(out[i].name, name_filter)) {
			continue;
		}
		out[n++] = out[i];
	}
	*found = n;
	if (reports) {
		*reports = nrep;
	}
	BK_LOGI(TAG, "scan: %d devices, %u reports in %u ms%s\r\n", n, (unsigned)nrep, (unsigned)(rtos_get_time() - t0),
		restarts ? " (restarted for a voice turn)" : "");
	return 0;
}

/* ---- connections ---- */

static void fill_info(const slot_t *s, ble_client_conn_info_t *out)
{
	out->conn = s->conn;
	memcpy(out->addr, s->addr, 6);
	out->addr_type = s->addr_type;
	out->mtu = s->mtu ? s->mtu : 23;
	out->central = true;
	out->encrypted = s->encrypted;
}

static int max_conns(void)
{
	return (int)bk_ble_get_max_conn_idx_count();
}

int ble_client_connect(const uint8_t addr[6], uint8_t addr_type, uint32_t timeout_ms, ble_client_conn_info_t *out)
{
	if (!ensure_ready()) {
		return BLE_CLIENT_ENOTREADY;
	}
	slot_t *have = slot_by_addr(addr);
	if (have && have->up && !have->gone) {
		if (out) {
			fill_info(have, out);
		}
		return 0;
	}
	int used = mg_bk_connected() ? 1 : 0, free_slot = 0;
	for (int i = 0; i < BLE_CLIENT_MAX_CONNS; i++) {
		used += s_conns[i].used;
		free_slot += !s_conns[i].used;
	}
	int maxc = max_conns();
	if (!free_slot || (maxc > 0 && used >= maxc)) {
		return BLE_CLIENT_EFULL;
	}
	int rc = ensure_gattc();
	if (rc) {
		return rc;
	}
	if (call_over()) {
		return BLE_CLIENT_ETIMEOUT;
	}
	timeout_ms = within_call(timeout_ms);
	ble_client_db_t *db = psram_zalloc(sizeof(ble_client_db_t));
	if (!db) {
		return BLE_CLIENT_ENOMEM;
	}
	s_connects++;
	duty_t d = scan_duty();
	bk_gap_create_conn_params_t p = {
		.scan_interval = d.itvl,
		.scan_window = d.win,
		.initiator_filter_policy = 0,
		.local_addr_type = own_type(),
		.peer_addr_type = addr_type == 1 || addr_type == 3 ? BLE_ADDR_TYPE_RANDOM : BLE_ADDR_TYPE_PUBLIC,
		.conn_interval_min = 24,     /* 30-50 ms: room for the phone's link and audio */
		.conn_interval_max = 40,
		.conn_latency = 0,
		.supervision_timeout = 500,  /* 5 s */
		.min_ce = 0,
		.max_ce = 0,
	};
	memcpy(p.peer_addr, addr, 6);
	lock();
	if (late_for(addr)) {
		s_late = false;   /* this attempt's link is the one wanted now */
	}
	memcpy(s_op.addr, addr, 6);
	s_op.db = db;
	s_op.got_conn = 0xFFFF;
	s_op.gap_up = false;
	op_begin_locked(OP_CONNECT, 0xFFFF, 0);
	unlock();
	BK_LOGI(TAG, "connect %02X:%02X:%02X:%02X:%02X:%02X (%s), %u ms\r\n", addr[5], addr[4], addr[3], addr[2], addr[1],
		addr[0], p.peer_addr_type ? "random" : "public", (unsigned)timeout_ms);
	rc = op_run(bk_ble_gap_connect(&p), timeout_ms);
	if (rc == BLE_CLIENT_ETIMEOUT) {
		/* Cancel; a link that comes up after all (or is up without its GATT client event) is dropped. */
		lock();
		bool up = s_op.gap_up;
		memcpy(s_late_addr, addr, 6);
		s_late_until = rtos_get_time() + 10000;
		s_late = true;
		unlock();
		if (up) {
			bk_ble_gap_disconnect((uint8_t *)addr);
		} else {
			op_begin(OP_CANCEL, 0xFFFF);
			(void)op_run(bk_ble_gap_cancel_connect(), EVT_MS);
		}
	}
	lock();
	ble_client_db_t *left = s_op.db;   /* not taken by a slot */
	s_op.db = NULL;
	uint16_t conn = s_op.got_conn;
	unlock();
	os_free(left);
	if (rc != 0) {
		if (own_fallback(rc)) {
			return ble_client_connect(addr, addr_type, timeout_ms, out);   /* once: from the public address */
		}
		s_fails++;
		BK_LOGW(TAG, "connect failed (%d)\r\n", rc);
		return rc;
	}
	slot_t *s = slot_for(conn);
	if (!s) {
		return LC_BC_LINK(0x3e);
	}
	s->addr_type = addr_type;
	op_begin(OP_MTU, conn);
	(void)op_run(bk_ble_gattc_send_mtu_req(s_gattc_if, conn), 5000);   /* a peer that refuses keeps 23 */
	s = slot_for(conn);
	if (!s) {
		return BLE_CLIENT_EDISCONNECTED;
	}
	BK_LOGI(TAG, "connected: conn %u, mtu %u\r\n", s->conn, s->mtu);
	if (out) {
		fill_info(s, out);
	}
	return 0;
}

int ble_client_disconnect(uint16_t conn)
{
	if (!ensure_ready()) {
		return BLE_CLIENT_ENOTREADY;
	}
	slot_t *s = slot_for(conn);
	if (!s) {
		return BLE_CLIENT_ENOCONN;
	}
	op_begin(OP_DISCONNECT, conn);
	int rc = op_run(bk_ble_gap_disconnect(s->addr), 3000);
	if (rc && rc != BLE_CLIENT_ETIMEOUT) {
		return rc;
	}
	if (s->used && s->conn == conn) {
		slot_free(s);
	}
	BK_LOGI(TAG, "conn %u closed%s\r\n", conn, rc ? " (no answer in 3 s)" : "");
	return 0;
}

int ble_client_connections(ble_client_conn_info_t *out, int max)
{
	reap();
	int n = 0;
	for (int i = 0; i < BLE_CLIENT_MAX_CONNS && n < max; i++) {
		if (s_conns[i].used && s_conns[i].up && !s_conns[i].gone) {
			fill_info(&s_conns[i], &out[n++]);
		}
	}
	return n;
}

int ble_client_secure(uint16_t conn, uint32_t timeout_ms)
{
	if (!ensure_ready()) {
		return BLE_CLIENT_ENOTREADY;
	}
	slot_t *s = slot_for(conn);
	if (!s) {
		return BLE_CLIENT_ENOCONN;
	}
	if (s->encrypted) {
		return 0;
	}
	if (call_over()) {
		return BLE_CLIENT_ETIMEOUT;
	}
	lock();
	memcpy(s_op.addr, s->addr, 6);
	op_begin_locked(OP_SEC, conn, 0);
	unlock();
	/* bk_ble_set_encryption is an empty stub in this SDK: pairing (keys kept for this boot only) */
	return op_run(bk_ble_gap_create_bond(s->addr), within_call(timeout_ms));
}

/* ---- GATT ---- */

int ble_client_discover(uint16_t conn, const ble_client_db_t **out)
{
	if (!ensure_ready()) {
		return BLE_CLIENT_ENOTREADY;
	}
	slot_t *s = slot_for(conn);
	if (!s) {
		return BLE_CLIENT_ENOCONN;
	}
	if (!s->db) {
		return BLE_CLIENT_ENOMEM;
	}
	/* The host discovers every new link by itself (CONFIG_BLUETOOTH_BLE_DISCOVER_AUTO): take that one, or wait
	 * for it, else ask. */
	for (int i = 0; i < 20 && s->disc == 0; i++) {
		rtos_delay_milliseconds(50);
		if (!(s = slot_for(conn))) {
			return BLE_CLIENT_EDISCONNECTED;
		}
	}
	int rc = 0;
	if (s->disc == 1) {
		lock();
		bool done = s->disc != 1;
		if (!done) {
			op_begin_locked(OP_DISC, conn, 0);
		}
		unlock();
		rc = done ? 0 : op_wait(20000);
		if (!done && rc == 0) {
			rc = s->disc == 3 ? LC_BC_ATT(0x0e) : 0;
		}
	}
	s = slot_for(conn);
	if (!s) {
		return BLE_CLIENT_EDISCONNECTED;
	}
	if (s->disc != 2 || (s->db->num_svcs && !s->db->num_chrs)) {   /* none, failed, or services only */
		lock();
		memset(s->db, 0, sizeof(*s->db));
		s->disc = 0;
		op_begin_locked(OP_DISC, conn, 0);
		unlock();
		rc = op_run(bk_ble_gattc_discover(s_gattc_if, conn, BK_GATT_AUTH_REQ_NONE), 20000);
		s = slot_for(conn);
		if (!s) {
			return BLE_CLIENT_EDISCONNECTED;
		}
		if (rc == 0 && s->disc != 2) {
			rc = LC_BC_ATT(0x0e);
		}
	}
	if (rc) {
		return rc;
	}
	*out = s->db;
	BK_LOGI(TAG, "conn %u: %d services, %d characteristics%s\r\n", conn, s->db->num_svcs, s->db->num_chrs,
		s->db->truncated ? " (truncated)" : "");
	return 0;
}

int ble_client_find_chr(uint16_t conn, uint16_t handle, const ble_client_uuid_t *uuid, const ble_client_uuid_t *svc_uuid,
			ble_client_chr_t *out)
{
	const ble_client_db_t *db;
	int rc = ble_client_discover(conn, &db);
	if (rc != 0) {
		return rc;
	}
	for (int i = 0; i < db->num_chrs; i++) {
		const ble_client_chr_t *c = &db->chrs[i];
		if (handle ? c->val_handle != handle : !uuid || !lc_uuid_eq(&c->uuid, uuid)) {
			continue;
		}
		if (!handle && svc_uuid && !lc_uuid_eq(&db->svcs[c->svc].uuid, svc_uuid)) {
			continue;
		}
		*out = *c;
		return 0;
	}
	return BLE_CLIENT_ENOTFOUND;
}

static bool needs_security(int rc)
{
	return rc == LC_BC_ATT(BK_GATT_INSUF_AUTHENTICATION) || rc == LC_BC_ATT(BK_GATT_INSUF_ENCRYPTION);
}

static int do_read(uint16_t conn, uint16_t handle, uint8_t *buf, size_t cap, size_t *len)
{
	lock();
	s_op.buf = buf;
	s_op.cap = cap;
	s_op.len = 0;
	op_begin_locked(OP_READ, conn, handle);
	unlock();
	int rc = op_run(bk_ble_gattc_read_char(s_gattc_if, conn, handle, BK_GATT_AUTH_REQ_NONE), 10000);
	lock();
	*len = s_op.len;
	s_op.len = 0;
	unlock();
	return rc;
}

int ble_client_read(uint16_t conn, uint16_t handle, uint8_t *buf, size_t cap, size_t *len)
{
	*len = 0;
	if (!ensure_ready()) {
		return BLE_CLIENT_ENOTREADY;
	}
	if (!slot_for(conn)) {
		return BLE_CLIENT_ENOCONN;
	}
	int rc = do_read(conn, handle, buf, cap, len);
	if (needs_security(rc) && ble_client_secure(conn, 15000) == 0) {
		rc = do_read(conn, handle, buf, cap, len);
	}
	return rc;
}

static int write_once(uint16_t conn, uint16_t handle, const uint8_t *data, size_t len, bool response, bool desc)
{
	if (!response) {
		/* no answer comes back for a write without response */
		ble_err_t e = bk_ble_gattc_write_char(s_gattc_if, conn, handle, (uint16_t)len, (uint8_t *)data,
						      BK_GATT_WRITE_TYPE_NO_RSP, BK_GATT_AUTH_REQ_NONE);
		return e == 0 ? 0 : BLE_CLIENT_EBUSY;
	}
	lock();
	op_begin_locked(OP_WRITE, conn, handle);
	unlock();
	ble_err_t e = desc ? bk_ble_gattc_write_char_descr(s_gattc_if, conn, handle, (uint16_t)len, (uint8_t *)data,
							     BK_GATT_WRITE_TYPE_RSP, BK_GATT_AUTH_REQ_NONE)
			   : bk_ble_gattc_write_char(s_gattc_if, conn, handle, (uint16_t)len, (uint8_t *)data,
						     BK_GATT_WRITE_TYPE_RSP, BK_GATT_AUTH_REQ_NONE);
	return op_run(e, 10000);
}

static int do_write(uint16_t conn, uint16_t handle, const uint8_t *data, size_t len, bool response, bool desc)
{
	slot_t *s = slot_for(conn);
	size_t att_max = (s && s->mtu > 3) ? s->mtu - 3u : 20u;
	if (len <= att_max) {
		return write_once(conn, handle, data, len, response, desc);
	}
	if (!response) {
		return BLE_CLIENT_EINVAL;
	}
	/* A long write: prepared pieces, then execute. */
	size_t piece = att_max - 2;
	for (size_t off = 0; off < len; off += piece) {
		size_t n = len - off < piece ? len - off : piece;
		int rc = call_over() ? BLE_CLIENT_ETIMEOUT : 0;
		if (!rc) {
			lock();
			op_begin_locked(OP_WRITE, conn, handle);
			unlock();
			rc = op_run(bk_ble_gattc_prepare_write(s_gattc_if, conn, handle, (uint16_t)off, (uint16_t)n,
							       (uint8_t *)data + off, BK_GATT_AUTH_REQ_NONE),
				    10000);
		}
		if (rc) {
			op_begin(OP_WRITE, conn);
			(void)op_run(bk_ble_gattc_execute_write(s_gattc_if, conn, false), 3000);
			return rc;
		}
	}
	if (call_over()) {   /* the call stopped waiting: what was prepared is cancelled, never written */
		op_begin(OP_WRITE, conn);
		(void)op_run(bk_ble_gattc_execute_write(s_gattc_if, conn, false), 3000);
		return BLE_CLIENT_ETIMEOUT;
	}
	op_begin(OP_WRITE, conn);
	return op_run(bk_ble_gattc_execute_write(s_gattc_if, conn, true), 10000);
}

int ble_client_write(uint16_t conn, uint16_t handle, const uint8_t *data, size_t len, bool response)
{
	if (!ensure_ready()) {
		return BLE_CLIENT_ENOTREADY;
	}
	if (!slot_for(conn)) {
		return BLE_CLIENT_ENOCONN;
	}
	if (call_over()) {
		return BLE_CLIENT_ETIMEOUT;
	}
	int rc = do_write(conn, handle, data, len, response, false);
	if (needs_security(rc) && ble_client_secure(conn, 15000) == 0) {
		rc = call_over() ? BLE_CLIENT_ETIMEOUT : do_write(conn, handle, data, len, response, false);
	}
	return rc;
}

int ble_client_subscribe(uint16_t conn, const ble_client_chr_t *chr, uint32_t duration_ms, bool keep,
			 ble_client_notification_t *out, int max, int *count_out, uint32_t *dropped)
{
	if (count_out) {
		*count_out = 0;
	}
	if (dropped) {
		*dropped = 0;
	}
	if (!ensure_ready()) {
		return BLE_CLIENT_ENOTREADY;
	}
	if (!slot_for(conn)) {
		return BLE_CLIENT_ENOCONN;
	}
	if (!out || !count_out || max <= 0 || !(chr->properties & 0x30)) {
		return BLE_CLIENT_EINVAL;
	}
	if (call_over()) {
		return BLE_CLIENT_ETIMEOUT;
	}
	/* Most peers put the CCCD right after the value: that one if discovery found none. */
	uint16_t cccd = chr->cccd_handle ? chr->cccd_handle : chr->val_handle + 1;
	uint8_t on[2] = {(chr->properties & 0x10) ? 0x01 : 0x02, 0x00};
	int kept = -1;
	for (int i = 0; i < KEPT_MAX; i++) {
		if (s_kept[i].used && s_kept[i].conn == conn && s_kept[i].handle == chr->val_handle) {
			kept = i;
		}
	}
	lock();
	/* Values buffered since a kept subscription come first (ms 0: before this call). */
	int count = 0;
	uint32_t drop = 0;
	if (kept >= 0) {
		for (int i = 0; i < s_kept[kept].count && count < max; i++) {
			out[count] = s_kept[kept].buf[i];
			out[count++].ms = 0;
		}
		drop = s_kept[kept].dropped + (uint32_t)(s_kept[kept].count > max ? s_kept[kept].count - max : 0);
		s_kept[kept].count = 0;
		s_kept[kept].dropped = 0;
	}
	s_sub.conn = conn;
	s_sub.handle = chr->val_handle;
	s_sub.out = out;
	s_sub.max = max;
	s_sub.count = count;
	s_sub.dropped = drop;
	s_sub.t0 = rtos_get_time();
	s_sub.active = true;
	unlock();
	int rc = kept >= 0 ? 0 : do_write(conn, cccd, on, sizeof(on), true, true);
	if (rc == 0) {
		rtos_delay_milliseconds(within_call(duration_ms));
	}
	lock();
	s_sub.active = false;
	count = s_sub.count < max ? s_sub.count : max;
	uint32_t drop_total = s_sub.dropped;
	unlock();
	if (rc != 0) {
		return rc;
	}
	*count_out = count;
	if (dropped) {
		*dropped = drop_total;
	}
	if (!keep) {
		if (slot_for(conn)) {
			static const uint8_t off[2] = {0, 0};
			(void)do_write(conn, cccd, off, sizeof(off), true, true);
		}
		if (kept >= 0) {
			kept_drop(kept);
		}
	} else if (kept < 0 && slot_for(conn)) {
		ble_client_notification_t *buf = psram_zalloc(BLE_CLIENT_MAX_NOTIFY * sizeof(*buf));
		for (int i = 0; buf && i < KEPT_MAX; i++) {
			if (s_kept[i].used) {
				continue;
			}
			lock();
			s_kept[i].conn = conn;
			s_kept[i].handle = chr->val_handle;
			s_kept[i].buf = buf;
			s_kept[i].count = 0;
			s_kept[i].dropped = 0;
			s_kept[i].used = true;
			unlock();
			buf = NULL;
		}
		os_free(buf);   /* no free slot: values between calls are dropped */
	}
	return 0;
}

void ble_client_reset(void)
{
	lock();
	s_op.kind = OP_NONE;
	s_op.buf = NULL;
	s_op.cap = 0;
	s_op.len = 0;
	s_sub.active = false;
	unlock();
	for (int i = 0; i < KEPT_MAX; i++) {
		if (s_kept[i].used) {
			kept_drop(i);
		}
	}
	for (int i = 0; i < BLE_CLIENT_MAX_CONNS; i++) {
		if (s_conns[i].used) {
			if (!s_conns[i].gone) {
				bk_ble_gap_disconnect(s_conns[i].addr);
			}
			slot_free(&s_conns[i]);
		}
	}
}

/* ---- the firmware's side (ble_commands_ops_t) ---- */

static bool op_power(bool on)
{
	s_central_on = on;
	BK_LOGI(TAG, "central role %s (the phone's link stays)\r\n", on ? "on" : "off");
	return true;
}

static bool op_is_on(void)
{
	return s_ready && s_central_on;
}

/* Never stops (lc_ble_text.keeps_advertising answers enabled false): the interval alone. */
static void op_advertise(bool on, int interval_ms)
{
	if (on && interval_ms) {
		mg_bk_ble_set_adv_interval((uint16_t)interval_ms);
	}
}

static bool op_is_adv(void)
{
	bool on;
	uint16_t ms;
	mg_bk_ble_adv_state(&on, &ms);
	return on;
}

static int op_adv_ms(void)
{
	bool on;
	uint16_t ms;
	mg_bk_ble_adv_state(&on, &ms);
	return ms;
}

static bool op_own(uint8_t a[6])
{
	const uint8_t *msb = mg_bk_bd_addr();
	for (int i = 0; i < 6; i++) {
		a[i] = msb[5 - i];
	}
	return true;
}

static const ble_commands_ops_t s_ble_ops = {
	.power = op_power,
	.is_on = op_is_on,
	.advertise = op_advertise,
	.is_advertising = op_is_adv,
	.adv_interval_ms = op_adv_ms,
	.own_address = op_own,
	.name = mg_bk_name,
	.peripheral_connected = mg_bk_connected,
	.max_connections = max_conns,
	.central_only = true,
	.text = &lc_ble_text,
};

/* ---- the commands: one at a time on the component's command task (the ESP32 Home Link's worker) ---- */

static cJSON *run(const char *name, const cJSON *params)
{
	return ble_commands_run(name, params);
}

static void on_invoke(uint32_t call, const cJSON *params, void *arg)
{
	const lc_cmd_desc_t *d = arg;
	lc_job_submit(call, d->name, params, run);
}

static mg_bk_cmd_t s_reg[16];

void lc_ble_bk_start(void)
{
	if (rtos_init_mutex(&s_mtx) != BK_OK || rtos_init_semaphore(&s_done, 1) != BK_OK) {
		BK_LOGE(TAG, "no memory for the BLE central\r\n");
		return;
	}
	ble_commands_init(&s_ble_ops);
	s_ready = true;
	mg_bk_ble_set_central(gap_ext);
	for (int i = 0; i < lc_ble_cmd_count && i < (int)(sizeof(s_reg) / sizeof(s_reg[0])); i++) {
		s_reg[i] = (mg_bk_cmd_t){
			.name = lc_ble_cmds[i].name,
			.description = lc_ble_cmds[i].description,
			.params = lc_ble_cmds[i].params,
			.timeout_ms = lc_ble_cmds[i].timeout_ms,
			.fn = on_invoke,
			.arg = (void *)&lc_ble_cmds[i],
		};
		lc_register(&s_reg[i]);
	}
	BK_LOGI(TAG, "BLE central ready: up to %d connections of ours, %d in the controller (the phone's included)\r\n",
		BLE_CLIENT_MAX_CONNS, max_conns());
}

void lc_ble_bk_close(const char *why)
{
	if (!s_ready) {
		return;
	}
	int n = ble_client_connections((ble_client_conn_info_t[BLE_CLIENT_MAX_CONNS]){0}, BLE_CLIENT_MAX_CONNS);
	if (n) {
		BK_LOGI(TAG, "%s: closing the %d connection(s) Muse opened\r\n", why, n);
		ble_commands_cleanup();
	}
}

/* From the console's task: a snapshot under s_mtx that frees nothing (reaping is the command task's). */
size_t lc_ble_bk_status(char *out, size_t cap)
{
	ble_client_conn_info_t info[BLE_CLIENT_MAX_CONNS];
	int n = 0;
	if (s_ready) {
		lock();
		for (int i = 0; i < BLE_CLIENT_MAX_CONNS; i++) {
			if (s_conns[i].used && s_conns[i].up && !s_conns[i].gone) {
				fill_info(&s_conns[i], &info[n++]);
			}
		}
		unlock();
	}
	bool adv;
	uint16_t ms;
	mg_bk_ble_adv_state(&adv, &ms);
	int k = snprintf(out, cap, "central %s, %d of %d connections (controller %d), gattc %s (at the first connect), "
			 "scans and connects from the %s address, scans %u, connects %u (%u failed), advertising %s every %u ms, "
			 "phone %s",
			 s_central_on ? "on" : "off", n, BLE_CLIENT_MAX_CONNS, max_conns(), s_gattc_reg ? "registered" : "not yet",
			 !s_own_done ? "static (set at the first)" : s_own_type == BLE_ADDR_TYPE_RANDOM ? "static" : "public",
			 (unsigned)s_scans, (unsigned)s_connects, (unsigned)s_fails, adv ? "on" : "off", ms,
			 mg_bk_connected() ? "connected" : "not connected");
	for (int i = 0; i < n && k > 0 && (size_t)k < cap; i++) {
		k += snprintf(out + k, cap - (size_t)k, "; conn %u %02X:%02X:%02X:%02X:%02X:%02X mtu %u%s", info[i].conn,
			      info[i].addr[5], info[i].addr[4], info[i].addr[3], info[i].addr[2], info[i].addr[1], info[i].addr[0],
			      info[i].mtu, info[i].encrypted ? " encrypted" : "");
	}
	return k > 0 ? (size_t)k : 0;
}

/* ---- console words (one at a time on the command task) ----
 *   blec scan [ms] [name]   the devices around, strongest first, one line each
 *   blec name <address>     connect, read its GAP Device Name (2a00), disconnect: a read, never a write
 */
static void console_line(const cJSON *d)
{
	const char *a = cJSON_GetStringValue(cJSON_GetObjectItem(d, "address"));
	const char *t = cJSON_GetStringValue(cJSON_GetObjectItem(d, "address_type"));
	const char *n = cJSON_GetStringValue(cJSON_GetObjectItem(d, "name"));
	const cJSON *mfg = cJSON_GetObjectItem(d, "manufacturer_data");
	BK_LOGI("mg.con", "@blec %s %s rssi %d%s%s%s%s%s\r\n", a ? a : "?", t ? t : "?",
		(int)cJSON_GetNumberValue(cJSON_GetObjectItem(d, "rssi")), n ? " \"" : "", n ? n : "", n ? "\"" : "",
		cJSON_IsTrue(cJSON_GetObjectItem(d, "connectable")) ? " connectable" : "",
		cJSON_IsString(mfg) ? " mfg" : "");
}

static void console_error(const char *what, const cJSON *r)
{
	const cJSON *e = cJSON_GetObjectItem(r, "error");
	BK_LOGI("mg.con", "@blec %s error: %s (%s)\r\n", what, cJSON_GetStringValue(cJSON_GetObjectItem(e, "message")),
		cJSON_GetStringValue(cJSON_GetObjectItem(e, "code")));
}

static cJSON *console_scan(const char *name, const cJSON *params)
{
	(void)name;
	cJSON *r = ble_commands_run("ble.scan", params);
	if (cJSON_IsTrue(cJSON_GetObjectItem(r, "ok"))) {
		const cJSON *p = cJSON_GetObjectItem(r, "payload");
		const cJSON *d;
		cJSON_ArrayForEach(d, cJSON_GetObjectItem(p, "devices")) {
			console_line(d);
		}
		BK_LOGI("mg.con", "@blec scan: %d devices, %d reports\r\n", (int)cJSON_GetNumberValue(cJSON_GetObjectItem(p, "found")),
			(int)cJSON_GetNumberValue(cJSON_GetObjectItem(p, "reports")));
	} else {
		console_error("scan", r);
	}
	cJSON_Delete(r);
	return NULL;
}

static cJSON *console_name(const char *name, const cJSON *params)
{
	(void)name;
	uint32_t t0 = rtos_get_time();
	cJSON *r = ble_commands_run("ble.connect", params);
	if (!cJSON_IsTrue(cJSON_GetObjectItem(r, "ok"))) {
		console_error("connect", r);
		cJSON_Delete(r);
		return NULL;
	}
	int conn = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "payload"), "conn"));
	int mtu = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "payload"), "mtu"));
	cJSON_Delete(r);
	uint32_t t1 = rtos_get_time();
	cJSON *q = cJSON_CreateObject();
	cJSON_AddNumberToObject(q, "conn", conn);
	cJSON_AddStringToObject(q, "uuid", "2a00");
	r = ble_commands_run("ble.read", q);
	if (cJSON_IsTrue(cJSON_GetObjectItem(r, "ok"))) {
		const cJSON *p = cJSON_GetObjectItem(r, "payload");
		const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(p, "text"));
		BK_LOGI("mg.con", "@blec name \"%s\" (hex %s, handle %d) conn %d mtu %d, connect %u ms, read %u ms\r\n",
			text ? text : "", cJSON_GetStringValue(cJSON_GetObjectItem(p, "hex")),
			(int)cJSON_GetNumberValue(cJSON_GetObjectItem(p, "handle")), conn, mtu, (unsigned)(t1 - t0),
			(unsigned)(rtos_get_time() - t1));
	} else {
		console_error("read", r);
	}
	cJSON_Delete(r);
	r = ble_commands_run("ble.disconnect", q);
	if (!cJSON_IsTrue(cJSON_GetObjectItem(r, "ok"))) {
		console_error("disconnect", r);
	}
	cJSON_Delete(r);
	cJSON_Delete(q);
	return NULL;
}

bool lc_ble_console(const char *l)
{
	if (strncmp(l, "blec ", 5)) {
		return false;
	}
	cJSON *p = cJSON_CreateObject();
	if (!strncmp(l + 5, "scan", 4)) {
		char name[32] = "";
		int ms = 5000;
		sscanf(l + 9, "%d %31s", &ms, name);
		cJSON_AddNumberToObject(p, "duration_ms", ms);
		cJSON_AddNumberToObject(p, "limit", 40);
		if (name[0]) {
			cJSON_AddStringToObject(p, "name", name);
		}
		BK_LOGI("mg.con", "@blec scan %d ms%s%s\r\n", ms, name[0] ? " for " : "", name);
		lc_job_submit(0, "blec.scan", p, console_scan);
	} else if (!strncmp(l + 5, "name ", 5)) {
		cJSON_AddStringToObject(p, "address", l + 10);
		BK_LOGI("mg.con", "@blec name %s: connecting\r\n", l + 10);
		lc_job_submit(0, "blec.name", p, console_name);
	} else {
		BK_LOGI("mg.con", "@blec scan [ms] [name] | blec name <AA:BB:CC:DD:EE:FF> | ble?\r\n");
	}
	cJSON_Delete(p);
	return true;
}

#else /* !CONFIG_MG_BLE_COMMANDS: no central, no ble.*; the console words still answer */

void lc_ble_bk_start(void)
{
}

void lc_ble_bk_close(const char *why)
{
	(void)why;
}

size_t lc_ble_bk_status(char *out, size_t cap)
{
	int k = snprintf(out, cap, "ble.* not in this build (CONFIG_MG_BLE_COMMANDS)");
	return k > 0 ? (size_t)k : 0;
}

bool lc_ble_console(const char *l)
{
	if (strncmp(l, "blec ", 5)) {
		return false;
	}
	BK_LOGI("mg.con", "@blec ble.* is not in this build (CONFIG_MG_BLE_COMMANDS)\r\n");
	return true;
}

#endif
