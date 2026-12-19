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
 * Host checks of the ble.* commands (xplat/ble_commands, in the board's wording from core/lc_ble.c) over a fake
 * central: parameters as Muse writes them,
 * the ESP32 Home Link's result shapes and limits, error messages, and the advertising data parser.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lc_ble.h"

static int s_fails;
#define CHECK(c)                                                                \
	do {                                                                    \
		if (!(c)) {                                                     \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);     \
			s_fails++;                                              \
		}                                                               \
	} while (0)

/* ---- the fake central ---- */

static ble_client_dev_t s_devs[50];
static int s_ndevs;
static uint32_t s_last_scan_ms;
static bool s_last_active;
static char s_last_filter[32];
static ble_client_conn_info_t s_conn[BLE_CLIENT_MAX_CONNS];
static int s_nconn;
static uint8_t s_last_type;
static ble_client_db_t s_db;
static uint8_t s_value[600];
static size_t s_value_len;
static uint8_t s_written[600];
static size_t s_written_len;
static bool s_written_rsp;
static int s_read_rc;
static bool s_central = true;

int ble_client_scan(uint32_t duration_ms, bool active, const char *name_filter, ble_client_dev_t *out, int max,
		    int *found, uint32_t *reports)
{
	s_last_scan_ms = duration_ms;
	s_last_active = active;
	snprintf(s_last_filter, sizeof(s_last_filter), "%s", name_filter ? name_filter : "");
	if (!s_central) {
		return BLE_CLIENT_ENOTREADY;
	}
	int n = 0;
	for (int i = 0; i < s_ndevs && n < max; i++) {
		if (name_filter && name_filter[0] && !lc_name_matches(s_devs[i].name, name_filter)) {
			continue;
		}
		out[n++] = s_devs[i];
	}
	*found = n;
	*reports = (uint32_t)s_ndevs * 3;
	return 0;
}

int ble_client_connect(const uint8_t addr[6], uint8_t addr_type, uint32_t timeout_ms, ble_client_conn_info_t *out)
{
	(void)timeout_ms;
	s_last_type = addr_type;
	for (int i = 0; i < s_nconn; i++) {
		if (!memcmp(s_conn[i].addr, addr, 6)) {
			*out = s_conn[i];
			return 0;
		}
	}
	if (s_nconn == BLE_CLIENT_MAX_CONNS) {
		return BLE_CLIENT_EFULL;
	}
	if (addr[0] == 0xEE) {
		return LC_BC_LINK(0x3e);   /* fails to be established */
	}
	ble_client_conn_info_t c = {.conn = (uint16_t)(1 + s_nconn), .addr_type = addr_type, .mtu = 247, .central = true};
	memcpy(c.addr, addr, 6);
	s_conn[s_nconn++] = c;
	*out = c;
	return 0;
}

int ble_client_disconnect(uint16_t conn)
{
	for (int i = 0; i < s_nconn; i++) {
		if (s_conn[i].conn == conn) {
			s_conn[i] = s_conn[--s_nconn];
			return 0;
		}
	}
	return BLE_CLIENT_ENOCONN;
}

int ble_client_connections(ble_client_conn_info_t *out, int max)
{
	int n = s_nconn < max ? s_nconn : max;
	memcpy(out, s_conn, sizeof(*out) * (size_t)n);
	return n;
}

int ble_client_secure(uint16_t conn, uint32_t timeout_ms)
{
	(void)timeout_ms;
	for (int i = 0; i < s_nconn; i++) {
		if (s_conn[i].conn == conn) {
			s_conn[i].encrypted = true;
			return 0;
		}
	}
	return BLE_CLIENT_ENOCONN;
}

static bool conn_ok(uint16_t conn)
{
	for (int i = 0; i < s_nconn; i++) {
		if (s_conn[i].conn == conn) {
			return true;
		}
	}
	return false;
}

int ble_client_discover(uint16_t conn, const ble_client_db_t **db)
{
	if (!conn_ok(conn)) {
		return BLE_CLIENT_ENOCONN;
	}
	*db = &s_db;
	return 0;
}

int ble_client_find_chr(uint16_t conn, uint16_t handle, const ble_client_uuid_t *uuid, const ble_client_uuid_t *svc,
			ble_client_chr_t *out)
{
	const ble_client_db_t *db;
	int rc = ble_client_discover(conn, &db);
	if (rc) {
		return rc;
	}
	for (int i = 0; i < db->num_chrs; i++) {
		const ble_client_chr_t *c = &db->chrs[i];
		if (handle ? c->val_handle != handle : !uuid || !lc_uuid_eq(&c->uuid, uuid)) {
			continue;
		}
		if (!handle && svc && !lc_uuid_eq(&db->svcs[c->svc].uuid, svc)) {
			continue;
		}
		*out = *c;
		return 0;
	}
	return BLE_CLIENT_ENOTFOUND;
}

int ble_client_read(uint16_t conn, uint16_t handle, uint8_t *buf, size_t cap, size_t *len)
{
	(void)handle;
	if (!conn_ok(conn)) {
		return BLE_CLIENT_ENOCONN;
	}
	if (s_read_rc) {
		return s_read_rc;
	}
	*len = s_value_len < cap ? s_value_len : cap;
	memcpy(buf, s_value, *len);
	return 0;
}

int ble_client_write(uint16_t conn, uint16_t handle, const uint8_t *data, size_t len, bool response)
{
	(void)handle;
	if (!conn_ok(conn)) {
		return BLE_CLIENT_ENOCONN;
	}
	memcpy(s_written, data, len);
	s_written_len = len;
	s_written_rsp = response;
	return 0;
}

int ble_client_subscribe(uint16_t conn, const ble_client_chr_t *chr, uint32_t duration_ms, bool keep,
			 ble_client_notification_t *out, int max, int *count, uint32_t *dropped)
{
	(void)chr;
	(void)duration_ms;
	(void)keep;
	if (!conn_ok(conn)) {
		return BLE_CLIENT_ENOCONN;
	}
	int n = max < 3 ? max : 3;
	for (int i = 0; i < n; i++) {
		memset(&out[i], 0, sizeof(out[i]));
		out[i].ms = (uint32_t)(i * 100);
		out[i].len = i == 2 ? 100 : 2;   /* the third longer than what is kept */
		out[i].data[0] = (uint8_t)(0x10 + i);
		out[i].data[1] = 0xAB;
	}
	*count = n;
	*dropped = 5;
	return 0;
}

void ble_client_reset(void)
{
	s_nconn = 0;
}

/* ---- the firmware's side ---- */

static bool s_power_on = true;
static int s_adv_ms = 100;

static bool f_power(bool on)
{
	s_power_on = on;
	s_central = on;
	return true;
}

static bool f_is_on(void)
{
	return s_power_on;
}

static void f_advertise(bool on, int interval_ms)
{
	if (on && interval_ms) {
		s_adv_ms = interval_ms;
	}
}

static bool f_is_adv(void)
{
	return true;
}

static int f_adv_ms(void)
{
	return s_adv_ms;
}

static bool f_own(uint8_t a[6])
{
	static const uint8_t mine[6] = {0x83, 0x53, 0x9F, 0x12, 0x34, 0xC5};
	memcpy(a, mine, 6);
	return true;
}

static const char *f_name(void)
{
	return "MuseGadget-AIT1-9F5383";
}

static bool f_phone(void)
{
	return true;
}

static int f_max(void)
{
	return 4;
}

static const ble_commands_ops_t s_ops = {
	.power = f_power,
	.is_on = f_is_on,
	.advertise = f_advertise,
	.is_advertising = f_is_adv,
	.adv_interval_ms = f_adv_ms,
	.own_address = f_own,
	.name = f_name,
	.peripheral_connected = f_phone,
	.max_connections = f_max,
	.central_only = true,
	.text = &lc_ble_text,
};

/* ---- helpers ---- */

static cJSON *run(const char *cmd, const char *params)
{
	cJSON *p = params ? cJSON_Parse(params) : NULL;
	if (params) {
		assert(p);
	}
	cJSON *r = ble_commands_run(cmd, p);
	cJSON_Delete(p);
	assert(r);
	return r;
}

static bool ok(const cJSON *r)
{
	return cJSON_IsTrue(cJSON_GetObjectItem(r, "ok"));
}

static const cJSON *payload(const cJSON *r)
{
	return cJSON_GetObjectItem(r, "payload");
}

static const char *err_code(const cJSON *r)
{
	return cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "error"), "code"));
}

static const char *err_msg(const cJSON *r)
{
	return cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "error"), "message"));
}

static double num(const cJSON *o, const char *k)
{
	return cJSON_GetNumberValue(cJSON_GetObjectItem(o, k));
}

static const char *str(const cJSON *o, const char *k)
{
	return cJSON_GetStringValue(cJSON_GetObjectItem(o, k));
}

static void add_dev(const char *addr_be, uint8_t type, int rssi, const char *name, bool conn)
{
	ble_client_dev_t *d = &s_devs[s_ndevs++];
	memset(d, 0, sizeof(*d));
	unsigned b[6];
	sscanf(addr_be, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]);
	for (int i = 0; i < 6; i++) {
		d->addr[i] = (uint8_t)b[5 - i];
	}
	d->addr_type = type;
	d->rssi = (int8_t)rssi;
	d->connectable = conn;
	snprintf(d->name, sizeof(d->name), "%s", name);
}

/* ---- tests ---- */

static void test_adv(void)
{
	/* flags, 16-bit UUIDs (180f, 180a), a 128-bit one, a shortened then a complete name, TX power, mfg data */
	const uint8_t adv[] = {2, 0x01, 0x06, 5, 0x03, 0x0f, 0x18, 0x0a, 0x18, 17, 0x07, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10,
			       11, 12, 13, 14, 15, 16, 4, 0x08, 'S', 'h', 'o', 2, 0x0a, 0xF4, 5, 0xff, 0x4c, 0x00, 0x02, 0x15};
	const uint8_t rsp[] = {11, 0x09, 'S', 'h', 'o', 'r', 't', ' ', 'N', 'a', 'm', 'e', 3, 0x03, 0x0f, 0x18, 0, 0, 0};
	ble_client_dev_t d = {0};
	lc_adv_merge(&d, adv, sizeof(adv));
	CHECK(!strcmp(d.name, "Sho"));
	CHECK(d.num_uuids == 3 && d.uuids[0].type == 16 && d.uuids[0].value[0] == 0x0f && d.uuids[2].type == 128);
	CHECK(d.has_tx_power && d.tx_power == -12);
	CHECK(d.mfg_len == 4 && d.mfg[0] == 0x4c);
	lc_adv_merge(&d, rsp, sizeof(rsp));
	CHECK(!strcmp(d.name, "Short Name"));   /* the complete name wins */
	CHECK(d.num_uuids == 3);                  /* no duplicates */
	/* a field running past the end is dropped, what came before kept */
	const uint8_t bad[] = {3, 0x09, 'A', 'B', 9, 0x09, 'X'};
	ble_client_dev_t e = {0};
	lc_adv_merge(&e, bad, sizeof(bad));
	CHECK(!strcmp(e.name, "AB"));
	/* a name is kept as text the agent can take: control characters, stray bytes and a character cut short go */
	const uint8_t odd[] = {14, 0x09, 'L', 'a', 'm', 'p', '\n', 0x1b, 0xc3, 0xa9, 0xff, 'X', 0xe2, 0x82, 0xac};
	ble_client_dev_t g = {0};
	lc_adv_merge(&g, odd, sizeof(odd));
	CHECK(!strcmp(g.name, "Lamp\xc3\xa9X\xe2\x82\xac"));
	/* C1 controls, zero widths, bidi overrides, tags, the BOM and soft hyphens go; other characters stay */
	const uint8_t hid[] = {26,   0x09, 'A',  0xc2, 0x85, 0xe2, 0x80, 0x8b, 0xc3, 0xa9, 0xe2, 0x80, 0xae, 'B', 0xf3, 0xa0,
			       0x80, 0x81, 0xef, 0xbb, 0xbf, 0xc2, 0xad, 0xf0, 0x9f, 0x98, 0x80};
	ble_client_dev_t hd = {0};
	lc_adv_merge(&hd, hid, sizeof(hid));
	CHECK(!strcmp(hd.name, "A\xc3\xa9" "B\xf0\x9f\x98\x80"));
	const uint8_t cut[] = {4, 0x09, 'A', 0xe2, 0x82};
	ble_client_dev_t h = {0};
	lc_adv_merge(&h, cut, sizeof(cut));
	CHECK(!strcmp(h.name, "A"));
	CHECK(lc_name_matches("Smart Bulb", "BULB") && !lc_name_matches("Smart", "Bulb") && lc_name_matches("x", ""));
	ble_client_uuid_t a = {.type = 16, .value = {0x0f, 0x18}}, b = {.type = 128};
	const uint8_t full[16] = {0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00, 0x0f, 0x18, 0, 0};
	memcpy(b.value, full, 16);
	CHECK(lc_uuid_eq(&a, &b));
}

static void test_scan_connect(void)
{
	s_ndevs = 0;
	add_dev("11:22:33:44:55:01", 0, -80, "Weak", true);
	add_dev("11:22:33:44:55:02", 1, -40, "Strong Bulb", true);
	add_dev("11:22:33:44:55:03", 1, -60, "", false);
	cJSON *r = run("ble.scan", NULL);
	CHECK(ok(r) && s_last_scan_ms == 5000 && s_last_active);
	const cJSON *p = payload(r);
	CHECK(num(p, "found") == 3 && num(p, "reports") == 9);
	const cJSON *devs = cJSON_GetObjectItem(p, "devices");
	CHECK(cJSON_GetArraySize(devs) == 3);
	const cJSON *d0 = cJSON_GetArrayItem(devs, 0);
	CHECK(!strcmp(str(d0, "address"), "11:22:33:44:55:02") && num(d0, "rssi") == -40);   /* strongest first */
	CHECK(!strcmp(str(d0, "address_type"), "random") && !strcmp(str(d0, "name"), "Strong Bulb"));
	CHECK(!cJSON_GetObjectItem(cJSON_GetArrayItem(devs, 1), "name"));                  /* nameless: no name */
	cJSON_Delete(r);

	r = run("ble.scan", "{\"duration_ms\":\"200\",\"limit\":1,\"active\":false,\"name\":\"bulb\"}");
	CHECK(ok(r) && s_last_scan_ms == 200 && !s_last_active && !strcmp(s_last_filter, "bulb"));
	CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(payload(r), "devices")) == 1);
	cJSON_Delete(r);
	r = run("ble.scan", "{\"duration_ms\":31000}");
	CHECK(!ok(r) && !strcmp(err_msg(r), "duration_ms must be 100-30000"));
	cJSON_Delete(r);
	r = run("ble.scan", "{\"limit\":41}");
	CHECK(!ok(r) && !strcmp(err_msg(r), "limit must be 1-40"));
	cJSON_Delete(r);
	/* past long's range, or not whole: refused, never converted */
	r = run("ble.scan", "{\"duration_ms\":1e100}");
	CHECK(!ok(r) && !strcmp(err_msg(r), "duration_ms must be 100-30000"));
	cJSON_Delete(r);
	r = run("ble.scan", "{\"limit\":-1e300}");
	CHECK(!ok(r) && !strcmp(err_msg(r), "limit must be 1-40"));
	cJSON_Delete(r);
	r = run("ble.scan", "{\"limit\":2.5}");
	CHECK(!ok(r) && !strcmp(err_msg(r), "limit must be 1-40"));
	cJSON_Delete(r);

	/* the address type from the last scan */
	r = run("ble.connect", "{\"address\":\"11:22:33:44:55:02\"}");
	CHECK(ok(r) && s_last_type == 1 && num(payload(r), "conn") == 1 && num(payload(r), "mtu") == 247);
	CHECK(!strcmp(str(payload(r), "address"), "11:22:33:44:55:02"));
	cJSON_Delete(r);
	r = run("ble.connect", "{\"address\":\"112233445501\",\"address_type\":\"public\",\"secure\":true}");
	CHECK(ok(r) && s_last_type == 0 && cJSON_IsTrue(cJSON_GetObjectItem(payload(r), "encrypted")));
	cJSON_Delete(r);
	r = run("ble.connect", "{\"address\":\"11:22:33:44:55:02 (random)\"}");   /* the ESP32 Home Link reads 12 digits */
	CHECK(ok(r) && num(payload(r), "conn") == 1);
	cJSON_Delete(r);
	r = run("ble.connect", "{\"address\":\"11:22:33:44:55\"}");
	CHECK(!ok(r) && !strcmp(err_msg(r), "address must look like AA:BB:CC:DD:EE:FF"));
	cJSON_Delete(r);
	r = run("ble.connect", "{\"address\":\"11:22:33:44:55:66\",\"timeout_ms\":500}");
	CHECK(!ok(r) && !strcmp(err_msg(r), "timeout_ms must be 1000-30000"));
	cJSON_Delete(r);
	r = run("ble.connect", "{\"address\":\"AA:BB:CC:DD:EE:EE\"}");   /* the fake fails EE devices */
	CHECK(!ok(r) && !strcmp(err_code(r), "connect_failed"));
	cJSON_Delete(r);
	r = run("ble.connect", "{\"address\":\"11:22:33:44:55:03\"}");
	CHECK(ok(r));
	cJSON_Delete(r);
	r = run("ble.connect", "{\"address\":\"11:22:33:44:55:04\"}");
	CHECK(!ok(r) && !strcmp(err_msg(r), "all 3 connections are in use; disconnect one first"));
	cJSON_Delete(r);
	r = run("ble.state", NULL);
	CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(payload(r), "connections")) == 3);
	cJSON_Delete(r);
	r = run("ble.disconnect", "{\"conn\":\"3\"}");
	CHECK(ok(r) && num(payload(r), "conn") == 3 && cJSON_IsTrue(cJSON_GetObjectItem(payload(r), "disconnected")));
	cJSON_Delete(r);
	r = run("ble.disconnect", "{\"conn\":9}");
	CHECK(!ok(r) && !strcmp(err_code(r), "not_connected"));
	cJSON_Delete(r);
	r = run("ble.disconnect", "{}");
	CHECK(!ok(r) && !strcmp(err_msg(r), "conn (from ble.connect) is required"));
	cJSON_Delete(r);
}

static void test_gatt(void)
{
	memset(&s_db, 0, sizeof(s_db));
	s_db.num_svcs = 2;
	s_db.svcs[0] = (ble_client_svc_t){.uuid = {.type = 16, .value = {0x00, 0x18}}, .start = 1, .end = 5};
	s_db.svcs[1] = (ble_client_svc_t){.uuid = {.type = 16, .value = {0x0f, 0x18}}, .start = 6, .end = 9};
	s_db.num_chrs = 3;
	s_db.chrs[0] = (ble_client_chr_t){.uuid = {.type = 16, .value = {0x00, 0x2a}}, .def_handle = 2, .val_handle = 3,
				  .properties = 0x02, .svc = 0};
	s_db.chrs[1] = (ble_client_chr_t){.uuid = {.type = 16, .value = {0x19, 0x2a}}, .def_handle = 7, .val_handle = 8,
				  .cccd_handle = 9, .properties = 0x12, .svc = 1};
	s_db.chrs[2] = (ble_client_chr_t){.uuid = {.type = 16, .value = {0x06, 0x2a}}, .def_handle = 4, .val_handle = 5,
				  .properties = 0x04, .svc = 0};
	cJSON *r = run("ble.discover", "{\"conn\":1}");
	CHECK(ok(r));
	const cJSON *svcs = cJSON_GetObjectItem(payload(r), "services");
	CHECK(cJSON_GetArraySize(svcs) == 2 && !strcmp(str(cJSON_GetArrayItem(svcs, 0), "uuid"), "1800"));
	const cJSON *chrs = cJSON_GetObjectItem(cJSON_GetArrayItem(svcs, 1), "characteristics");
	const cJSON *c = cJSON_GetArrayItem(chrs, 0);
	CHECK(!strcmp(str(c, "uuid"), "2a19") && num(c, "handle") == 8);
	const cJSON *props = cJSON_GetObjectItem(c, "properties");
	CHECK(cJSON_GetArraySize(props) == 2 && !strcmp(cJSON_GetStringValue(cJSON_GetArrayItem(props, 1)), "notify"));
	cJSON_Delete(r);

	/* the GAP Device Name by uuid: hex and text */
	memcpy(s_value, "Bulb 7", 6);
	s_value_len = 6;
	r = run("ble.read", "{\"conn\":1,\"uuid\":\"2A00\"}");
	CHECK(ok(r) && num(payload(r), "handle") == 3 && num(payload(r), "length") == 6);
	CHECK(!strcmp(str(payload(r), "hex"), "42756c622037") && !strcmp(str(payload(r), "text"), "Bulb 7"));
	cJSON_Delete(r);
	/* one byte is a number, not text */
	s_value[0] = 0x64;
	s_value_len = 1;
	r = run("ble.read", "{\"conn\":1,\"uuid\":\"0x2a19\",\"service\":\"180f\"}");
	CHECK(ok(r) && !strcmp(str(payload(r), "hex"), "64") && !cJSON_GetObjectItem(payload(r), "text"));
	cJSON_Delete(r);
	r = run("ble.read", "{\"conn\":1,\"uuid\":\"2a06\"}");
	CHECK(!ok(r) && !strcmp(err_msg(r), "that characteristic can't be read"));
	cJSON_Delete(r);
	r = run("ble.read", "{\"conn\":1}");
	CHECK(!ok(r) && !strcmp(err_msg(r), "handle or uuid is required"));
	cJSON_Delete(r);
	r = run("ble.read", "{\"conn\":1,\"uuid\":\"2a99\"}");
	CHECK(!ok(r) && !strcmp(err_code(r), "not_found"));
	cJSON_Delete(r);
	/* a handle not in the database is used as given */
	s_value_len = 2;
	r = run("ble.read", "{\"conn\":1,\"handle\":40}");
	CHECK(ok(r) && num(payload(r), "handle") == 40);
	cJSON_Delete(r);
	s_read_rc = LC_BC_ATT(0x05);
	r = run("ble.read", "{\"conn\":1,\"handle\":3}");
	CHECK(!ok(r) && !strcmp(err_code(r), "device_refused") &&
	      !strcmp(err_msg(r), "read failed: the device answered insufficient authentication (ATT 0x05)"));
	cJSON_Delete(r);
	s_read_rc = BLE_CLIENT_EDISCONNECTED;
	r = run("ble.read", "{\"conn\":1,\"handle\":3}");
	CHECK(!ok(r) && !strcmp(err_code(r), "not_connected"));
	cJSON_Delete(r);
	s_read_rc = 0;

	/* writes: the default kind follows the characteristic (2a06 takes only without response) */
	r = run("ble.write", "{\"conn\":1,\"uuid\":\"2a06\",\"hex\":\"0x01 02:0a\"}");
	CHECK(ok(r) && s_written_len == 3 && s_written[2] == 0x0a && !s_written_rsp);
	CHECK(cJSON_IsFalse(cJSON_GetObjectItem(payload(r), "with_response")) && num(payload(r), "written") == 3);
	cJSON_Delete(r);
	r = run("ble.write", "{\"conn\":1,\"handle\":3,\"text\":\"hi\",\"response\":\"true\"}");
	CHECK(ok(r) && s_written_len == 2 && s_written_rsp);
	cJSON_Delete(r);
	r = run("ble.write", "{\"conn\":1,\"handle\":3,\"text\":\"hi\",\"hex\":\"00\"}");
	CHECK(!ok(r) && !strcmp(err_msg(r), "give either hex or text"));
	cJSON_Delete(r);
	r = run("ble.write", "{\"conn\":1,\"handle\":3,\"hex\":\"abc\"}");
	CHECK(!ok(r) && !strcmp(err_msg(r), "hex must be 1-512 bytes of hex digits"));
	cJSON_Delete(r);

	/* subscribe: hex values with ms, the long one's length, dropped */
	r = run("ble.subscribe", "{\"conn\":1,\"uuid\":\"2a19\",\"duration_ms\":1000}");
	CHECK(ok(r) && num(payload(r), "count") == 3 && num(payload(r), "dropped") == 5 && num(payload(r), "handle") == 8);
	const cJSON *vals = cJSON_GetObjectItem(payload(r), "values");
	CHECK(!strcmp(str(cJSON_GetArrayItem(vals, 0), "hex"), "10ab") && num(cJSON_GetArrayItem(vals, 1), "ms") == 100);
	CHECK(num(cJSON_GetArrayItem(vals, 2), "length") == 100 && strlen(str(cJSON_GetArrayItem(vals, 2), "hex")) == 128);
	cJSON_Delete(r);
	r = run("ble.subscribe", "{\"conn\":1,\"uuid\":\"2a00\"}");
	CHECK(!ok(r) && !strcmp(err_msg(r), "that characteristic doesn't notify or indicate"));
	cJSON_Delete(r);
	r = run("ble.subscribe", "{\"conn\":1,\"handle\":8,\"duration_ms\":70000}");
	CHECK(!ok(r) && !strcmp(err_msg(r), "duration_ms must be 100-60000"));
	cJSON_Delete(r);
	r = run("ble.nope", NULL);
	CHECK(!ok(r) && !strcmp(err_code(r), "unsupported"));
	cJSON_Delete(r);
	CHECK(ble_commands_handles("ble.scan") && !ble_commands_handles("ble.nope") && !ble_commands_handles("device.health"));

	/* the session's end closes what Muse opened */
	ble_commands_cleanup();
	CHECK(s_nconn == 0);
}

int main(void)
{
	ble_commands_init(&s_ops);
	test_adv();
	test_scan_connect();
	test_gatt();
	printf("test_ble: %s\n", s_fails ? "FAILED" : "ok");
	return s_fails ? 1 : 0;
}
