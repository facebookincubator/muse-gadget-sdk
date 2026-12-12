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
 * ble.* for Muse (lc_ble.h): the ESP32 Home Link's esp32/main/ble_commands.c with its names, parameters, results and
 * limits, over the board's central. Parameters arrive as Muse wrote them, so numbers and booleans are also taken
 * as strings ("5000", "true").
 *
 * The AI Toy's own link to the phone is its main path: ble.power turns only the central role on or off (the
 * phone's link and the advertising stay), and ble.advertise takes interval changes but never stops advertising
 * (docs/linkcmds.md).
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "lc_ble.h"

#ifndef LC_ALLOC
#define LC_ALLOC(n) calloc(1, (n))
#define LC_FREE(p) free(p)
#endif

#define SCAN_DEFAULT_MS 5000
#define SCAN_MAX_MS 30000
#define SCAN_MAX_DEVICES 40
#define SUB_DEFAULT_MS 5000
#define SUB_MAX_MS 60000

static lc_ble_ops_t s_ops;

/* The last scan's addresses and types, so ble.connect can take an address without its type. */
static struct {
	uint8_t addr[6];
	uint8_t type;
} s_seen[SCAN_MAX_DEVICES];
static int s_num_seen;

void lc_ble_init(const lc_ble_ops_t *ops)
{
	if (ops) {
		s_ops = *ops;
	}
}

/* ---- results ---- */

static cJSON *error_result(const char *code, const char *message)
{
	cJSON *result = cJSON_CreateObject();
	cJSON_AddBoolToObject(result, "ok", false);
	cJSON *error = cJSON_AddObjectToObject(result, "error");
	cJSON_AddStringToObject(error, "code", code);
	cJSON_AddStringToObject(error, "message", message);
	return result;
}

static cJSON *ok_result(cJSON *payload)
{
	cJSON *result = cJSON_CreateObject();
	cJSON_AddBoolToObject(result, "ok", true);
	cJSON_AddItemToObject(result, "payload", payload ? payload : cJSON_CreateObject());
	return result;
}

static cJSON *client_error(int rc, const char *what)
{
	char msg[112];
	const char *code = "ble_error";
	switch (rc) {
	case LC_BC_ENOTREADY:
		return error_result("ble_off", "the toy's BLE central role is off; turn it on with ble.power");
	case LC_BC_ENOCONN:
		return error_result("not_connected", "no such connection; connect with ble.connect");
	case LC_BC_ETIMEOUT:
		snprintf(msg, sizeof(msg), "%s timed out", what);
		return error_result("timeout", msg);
	case LC_BC_EFULL:
		return error_result("too_many_connections", "all 3 connections are in use; disconnect one first");
	case LC_BC_ENOTFOUND:
		return error_result("not_found", "no such characteristic; list them with ble.discover");
	case LC_BC_EINVAL:
		snprintf(msg, sizeof(msg), "%s: not supported by that characteristic", what);
		return error_result("invalid_params", msg);
	case LC_BC_ENOMEM:
		return error_result("out_of_memory", "out of memory");
	case LC_BC_EBUSY:
		snprintf(msg, sizeof(msg), "%s: the Bluetooth controller is busy; try again", what);
		return error_result("busy", msg);
	default:
		break;
	}
	if (rc >= 0x100 && rc < 0x200) {
		int att = rc - 0x100;
		const char *name = att == 0x01 ? "invalid handle"
				 : att == 0x02 ? "read not permitted"
				 : att == 0x03 ? "write not permitted"
				 : att == 0x05 ? "insufficient authentication"
				 : att == 0x06 ? "request not supported"
				 : att == 0x0d ? "invalid attribute value length"
				 : att == 0x0f ? "insufficient encryption"
				 : "error";
		snprintf(msg, sizeof(msg), "%s failed: the device answered %s (ATT 0x%02x)", what, name, att);
		code = "device_refused";
	} else if (rc >= 0x200 && rc < 0x300) {
		snprintf(msg, sizeof(msg), "%s failed: link error 0x%02x", what, rc - 0x200);
		code = rc == 0x23e ? "connect_failed" : rc == 0x208 || rc == 0x213 || rc == 0x216 ? "not_connected" : "link_error";
		if (rc == 0x208 || rc == 0x213 || rc == 0x216) {
			snprintf(msg, sizeof(msg), "%s failed: the device disconnected", what);
		}
	} else {
		snprintf(msg, sizeof(msg), "%s failed (error %d)", what, rc);
	}
	return error_result(code, msg);
}

/* ---- parameters ---- */

static const cJSON *param(const cJSON *params, const char *key)
{
	return params ? cJSON_GetObjectItemCaseSensitive(params, key) : NULL;
}

/* 1 true, 0 false, -1 absent, -2 malformed. */
static int get_bool(const cJSON *params, const char *key)
{
	const cJSON *v = param(params, key);
	if (!v || cJSON_IsNull(v)) {
		return -1;
	}
	if (cJSON_IsBool(v)) {
		return cJSON_IsTrue(v) ? 1 : 0;
	}
	if (cJSON_IsNumber(v)) {
		return v->valuedouble != 0;
	}
	if (cJSON_IsString(v) && v->valuestring) {
		const char *s = v->valuestring;
		if (!strcasecmp(s, "true") || !strcasecmp(s, "on") || !strcmp(s, "1") || !strcasecmp(s, "yes")) {
			return 1;
		}
		if (!strcasecmp(s, "false") || !strcasecmp(s, "off") || !strcmp(s, "0") || !strcasecmp(s, "no")) {
			return 0;
		}
	}
	return -2;
}

/* True with *out set (or left at its default when absent); false if malformed or out of range. */
static bool get_int(const cJSON *params, const char *key, long min, long max, long *out)
{
	const cJSON *v = param(params, key);
	if (!v || cJSON_IsNull(v)) {
		return true;
	}
	long n;
	if (cJSON_IsNumber(v)) {
		double d = v->valuedouble;
		/* in range before converting: a double past long's range (1e100) has no defined conversion */
		if (!(d >= (double)min && d <= (double)max) || d != (double)(long)d) {
			return false;
		}
		n = (long)d;
	} else if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
		char *end;
		n = strtol(v->valuestring, &end, 0);
		if (*end) {
			return false;
		}
	} else {
		return false;
	}
	if (n < min || n > max) {
		return false;
	}
	*out = n;
	return true;
}

static const char *get_str(const cJSON *params, const char *key)
{
	const cJSON *v = param(params, key);
	return (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) ? v->valuestring : NULL;
}

static int hexval(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	c = (char)tolower((unsigned char)c);
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	return -1;
}

/* "AA:BB:CC:DD:EE:FF", "aa-bb-...", or 12 hex digits, most significant first. */
static bool parse_addr(const char *s, uint8_t out[6])
{
	uint8_t be[6];
	int n = 0;
	for (const char *p = s; *p && n < 12; p++) {   /* what follows the 12th digit is ignored, as the ESP32 Home Link does */
		if (*p == ':' || *p == '-') {
			continue;
		}
		int h = hexval(*p);
		if (h < 0) {
			return false;
		}
		if (n % 2 == 0) {
			be[n / 2] = (uint8_t)(h << 4);
		} else {
			be[n / 2] |= (uint8_t)h;
		}
		n++;
	}
	if (n != 12) {
		return false;
	}
	for (int i = 0; i < 6; i++) {
		out[i] = be[5 - i];
	}
	return true;
}

static void format_addr(const uint8_t a[6], char out[18])
{
	snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
}

static const char *addr_type_name(uint8_t t)
{
	return t == 0 ? "public" : t == 1 ? "random" : t == 2 ? "public_id" : "random_id";
}

static int parse_addr_type(const char *s)
{
	if (!strcasecmp(s, "public")) {
		return 0;
	}
	if (!strcasecmp(s, "random")) {
		return 1;
	}
	if (!strcasecmp(s, "public_id")) {
		return 2;
	}
	if (!strcasecmp(s, "random_id")) {
		return 3;
	}
	return -1;
}

/* "180f", "0x180F", 8 hex digits, or a 128-bit UUID with or without dashes. */
static bool parse_uuid(const char *s, lc_uuid_t *out)
{
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		s += 2;
	}
	uint8_t be[16];
	int n = 0;
	for (const char *p = s; *p; p++) {
		if (*p == '-') {
			continue;
		}
		int h = hexval(*p);
		if (h < 0 || n >= 32) {
			return false;
		}
		if (n % 2 == 0) {
			be[n / 2] = (uint8_t)(h << 4);
		} else {
			be[n / 2] |= (uint8_t)h;
		}
		n++;
	}
	if (n != 4 && n != 8 && n != 32) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->type = (uint8_t)(n * 4);
	for (int i = 0; i < n / 2; i++) {
		out->value[i] = be[n / 2 - 1 - i];
	}
	return true;
}

static void format_uuid(const lc_uuid_t *u, char out[37])
{
	const uint8_t *v = u->value;
	if (u->type == 16) {
		snprintf(out, 37, "%02x%02x", v[1], v[0]);
	} else if (u->type == 32) {
		snprintf(out, 37, "%02x%02x%02x%02x", v[3], v[2], v[1], v[0]);
	} else {
		snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", v[15], v[14], v[13],
			 v[12], v[11], v[10], v[9], v[8], v[7], v[6], v[5], v[4], v[3], v[2], v[1], v[0]);
	}
}

static void add_hex(cJSON *obj, const char *key, const uint8_t *data, size_t len)
{
	char *hex = LC_ALLOC(len * 2 + 1);
	if (!hex) {
		return;
	}
	for (size_t i = 0; i < len; i++) {
		snprintf(hex + 2 * i, 3, "%02x", data[i]);
	}
	hex[len * 2] = '\0';
	cJSON_AddStringToObject(obj, key, hex);
	LC_FREE(hex);
}

/* Printable UTF-8 (no control characters but tab/newline) as text. */
static void add_text_if_printable(cJSON *obj, const uint8_t *data, size_t len)
{
	/* One byte is a number far more often than a character (a battery level of 0x64 isn't "d"). */
	if (len < 2) {
		return;
	}
	size_t i = 0;
	while (i < len) {
		uint8_t c = data[i];
		if (c == 0 && i + 1 == len) {   /* a trailing NUL is fine */
			break;
		}
		if (c < 0x80) {
			if (c < 0x20 && c != '\t' && c != '\n' && c != '\r') {
				return;
			}
			i++;
			continue;
		}
		int extra = (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : -1;
		if (extra < 0 || i + (size_t)extra >= len) {
			return;
		}
		for (int k = 1; k <= extra; k++) {
			if ((data[i + k] & 0xc0) != 0x80) {
				return;
			}
		}
		i += (size_t)extra + 1;
	}
	char *text = LC_ALLOC(len + 1);
	if (!text) {
		return;
	}
	memcpy(text, data, len);
	text[len] = '\0';
	cJSON_AddStringToObject(obj, "text", text);
	LC_FREE(text);
}

static size_t parse_hex_bytes(const char *s, uint8_t *out, size_t cap, bool *ok)
{
	size_t n = 0;
	int half = -1;
	*ok = false;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		s += 2;
	}
	for (const char *p = s; *p; p++) {
		if (*p == ' ' || *p == ':' || *p == '-' || *p == ',') {
			continue;
		}
		int h = hexval(*p);
		if (h < 0) {
			return 0;
		}
		if (half < 0) {
			half = h;
		} else {
			if (n >= cap) {
				return 0;
			}
			out[n++] = (uint8_t)(half << 4 | h);
			half = -1;
		}
	}
	if (half >= 0) {
		return 0;
	}
	*ok = true;
	return n;
}

static void add_properties(cJSON *obj, uint8_t p)
{
	static const char *names[8] = {"broadcast", "read", "write_no_response", "write",
				       "notify", "indicate", "signed_write", "extended"};
	cJSON *arr = cJSON_AddArrayToObject(obj, "properties");
	for (int i = 0; i < 8; i++) {
		if (p & (1u << i)) {
			cJSON_AddItemToArray(arr, cJSON_CreateString(names[i]));
		}
	}
}

static bool get_conn(const cJSON *params, uint16_t *conn)
{
	long c = -1;
	if (!get_int(params, "conn", 0, 0xffff, &c) || c < 0) {
		return false;
	}
	*conn = (uint16_t)c;
	return true;
}

/* The characteristic a read, write or subscribe names: handle, or uuid (optionally within service). */
static cJSON *resolve_chr(const cJSON *params, uint16_t conn, lc_chr_t *chr)
{
	long handle = 0;
	if (!get_int(params, "handle", 1, 0xffff, &handle)) {
		return error_result("invalid_params", "handle must be 1-65535");
	}
	lc_uuid_t uuid, svc;
	bool have_uuid = false, have_svc = false;
	const char *u = get_str(params, "uuid");
	if (u) {
		if (!parse_uuid(u, &uuid)) {
			return error_result("invalid_params", "uuid is not a BLE UUID");
		}
		have_uuid = true;
	}
	const char *sv = get_str(params, "service");
	if (sv) {
		if (!parse_uuid(sv, &svc)) {
			return error_result("invalid_params", "service is not a BLE UUID");
		}
		have_svc = true;
	}
	if (!handle && !have_uuid) {
		return error_result("missing_param", "handle or uuid is required");
	}
	int rc = lc_bc_find_chr(conn, (uint16_t)handle, have_uuid ? &uuid : NULL, have_svc ? &svc : NULL, chr);
	if (rc == LC_BC_ENOTFOUND && handle) {
		/* Not in the discovered database (or discovery failed): use the handle as given. */
		memset(chr, 0, sizeof(*chr));
		chr->val_handle = (uint16_t)handle;
		chr->properties = 0xff;
		return NULL;
	}
	return rc == 0 ? NULL : client_error(rc, "discovery");
}

/* ---- commands ---- */

static cJSON *cmd_state(void)
{
	cJSON *p = cJSON_CreateObject();
	bool on = s_ops.is_on && s_ops.is_on();
	cJSON_AddBoolToObject(p, "enabled", on);
	cJSON_AddBoolToObject(p, "advertising", s_ops.is_advertising && s_ops.is_advertising());
	if (s_ops.name) {
		cJSON_AddStringToObject(p, "name", s_ops.name());
	}
	uint8_t a[6];
	char as[18];
	if (s_ops.own_address && s_ops.own_address(a)) {
		format_addr(a, as);
		cJSON_AddStringToObject(p, "address", as);
	}
	if (s_ops.adv_interval_ms) {
		cJSON_AddNumberToObject(p, "advertise_interval_ms", s_ops.adv_interval_ms());
	}
	/* The BK7258's Wi-Fi/Bluetooth sharing is the controller's own: nothing gives Wi-Fi priority. */
	cJSON_AddBoolToObject(p, "wifi_first", false);
	cJSON *conns = cJSON_AddArrayToObject(p, "connections");
	lc_conn_info_t info[LC_BC_MAX_CONNS];
	int n = on ? lc_bc_connections(info, LC_BC_MAX_CONNS) : 0;
	for (int i = 0; i < n; i++) {
		cJSON *c = cJSON_CreateObject();
		cJSON_AddNumberToObject(c, "conn", info[i].conn);
		format_addr(info[i].addr, as);
		cJSON_AddStringToObject(c, "address", as);
		cJSON_AddStringToObject(c, "address_type", addr_type_name(info[i].addr_type));
		cJSON_AddNumberToObject(c, "mtu", info[i].mtu);
		cJSON_AddBoolToObject(c, "encrypted", info[i].encrypted);
		cJSON_AddItemToArray(conns, c);
	}
	cJSON_AddBoolToObject(p, "phone_connected", s_ops.peripheral_connected && s_ops.peripheral_connected());
	if (s_ops.max_connections && s_ops.max_connections() > 0) {
		cJSON_AddNumberToObject(p, "max_connections", s_ops.max_connections());
	}
	return ok_result(p);
}

static cJSON *cmd_power(const cJSON *params)
{
	int on = get_bool(params, "enabled");
	if (on < 0) {
		return error_result(on == -1 ? "missing_param" : "invalid_params", "enabled (true or false) is required");
	}
	int wifi_first = get_bool(params, "wifi_first");
	if (wifi_first == -2) {
		return error_result("invalid_params", "wifi_first must be true or false");
	}
	if (!s_ops.power) {
		return error_result("unsupported", "BLE power control is unavailable");
	}
	if (!on) {
		lc_bc_reset();
	}
	if (!s_ops.power(on != 0)) {
		return error_result(on ? "ble_start_failed" : "ble_stop_failed",
				    on ? "the central role didn't start" : "the central role didn't stop");
	}
	return cmd_state();
}

static cJSON *cmd_advertise(const cJSON *params)
{
	int on = get_bool(params, "enabled");
	if (on < 0) {
		return error_result(on == -1 ? "missing_param" : "invalid_params", "enabled (true or false) is required");
	}
	long interval = 0;
	if (!get_int(params, "interval_ms", 20, 10240, &interval)) {
		return error_result("invalid_params", "interval_ms must be 20-10240");
	}
	if (!s_ops.advertise || !s_ops.advertise(on != 0, (int)interval)) {
		return error_result("unsupported",
				    "the AI Toy keeps advertising: it is how the Muse app finds it again; only interval_ms changes");
	}
	return cmd_state();
}

static int by_rssi(const void *a, const void *b)
{
	return ((const lc_dev_t *)b)->rssi - ((const lc_dev_t *)a)->rssi;
}

static cJSON *cmd_scan(const cJSON *params)
{
	long ms = SCAN_DEFAULT_MS, limit = 20;
	if (!get_int(params, "duration_ms", 100, SCAN_MAX_MS, &ms)) {
		return error_result("invalid_params", "duration_ms must be 100-30000");
	}
	if (!get_int(params, "limit", 1, SCAN_MAX_DEVICES, &limit)) {
		return error_result("invalid_params", "limit must be 1-40");
	}
	int active = get_bool(params, "active");
	if (active == -2) {
		return error_result("invalid_params", "active must be true or false");
	}
	const char *name = get_str(params, "name");
	lc_dev_t *devs = LC_ALLOC(sizeof(lc_dev_t) * SCAN_MAX_DEVICES);
	if (!devs) {
		return error_result("out_of_memory", "out of memory");
	}
	uint32_t reports = 0;
	int n = 0;
	int rc = lc_bc_scan((uint32_t)ms, active != 0, name, devs, SCAN_MAX_DEVICES, &n, &reports);
	if (rc != 0) {
		LC_FREE(devs);
		return client_error(rc, "scan");
	}
	if (n < 0) {
		n = 0;
	}
	if (n > SCAN_MAX_DEVICES) {
		n = SCAN_MAX_DEVICES;
	}
	qsort(devs, (size_t)n, sizeof(*devs), by_rssi);
	s_num_seen = 0;
	for (int i = 0; i < n && s_num_seen < SCAN_MAX_DEVICES; i++) {
		memcpy(s_seen[s_num_seen].addr, devs[i].addr, 6);
		s_seen[s_num_seen++].type = devs[i].addr_type;
	}
	cJSON *p = cJSON_CreateObject();
	cJSON_AddNumberToObject(p, "found", n);
	cJSON_AddNumberToObject(p, "reports", reports);
	cJSON *arr = cJSON_AddArrayToObject(p, "devices");
	for (int i = 0; i < n && i < limit; i++) {
		const lc_dev_t *d = &devs[i];
		cJSON *o = cJSON_CreateObject();
		char s[37];
		format_addr(d->addr, s);
		cJSON_AddStringToObject(o, "address", s);
		cJSON_AddStringToObject(o, "address_type", addr_type_name(d->addr_type));
		cJSON_AddNumberToObject(o, "rssi", d->rssi);
		if (d->name[0]) {
			cJSON_AddStringToObject(o, "name", d->name);
		}
		cJSON_AddBoolToObject(o, "connectable", d->connectable);
		if (d->num_uuids) {
			cJSON *u = cJSON_AddArrayToObject(o, "services");
			for (int k = 0; k < d->num_uuids; k++) {
				format_uuid(&d->uuids[k], s);
				cJSON_AddItemToArray(u, cJSON_CreateString(s));
			}
		}
		if (d->mfg_len) {
			add_hex(o, "manufacturer_data", d->mfg, d->mfg_len);
		}
		if (d->has_tx_power) {
			cJSON_AddNumberToObject(o, "tx_power", d->tx_power);
		}
		cJSON_AddItemToArray(arr, o);
	}
	LC_FREE(devs);
	return ok_result(p);
}

static cJSON *cmd_connect(const cJSON *params)
{
	const char *as = get_str(params, "address");
	uint8_t addr[6];
	if (!as) {
		return error_result("missing_param", "address is required");
	}
	if (!parse_addr(as, addr)) {
		return error_result("invalid_params", "address must look like AA:BB:CC:DD:EE:FF");
	}
	int type = -1;
	const char *ts = get_str(params, "address_type");
	if (ts) {
		type = parse_addr_type(ts);
		if (type < 0) {
			return error_result("invalid_params", "address_type must be public or random");
		}
	} else {
		for (int i = 0; i < s_num_seen; i++) {
			if (memcmp(s_seen[i].addr, addr, 6) == 0) {
				type = s_seen[i].type;
			}
		}
		if (type < 0) {
			type = 0;
		}
	}
	long timeout = 10000;
	if (!get_int(params, "timeout_ms", 1000, 30000, &timeout)) {
		return error_result("invalid_params", "timeout_ms must be 1000-30000");
	}
	int secure = get_bool(params, "secure");
	if (secure == -2) {
		return error_result("invalid_params", "secure must be true or false");
	}
	lc_conn_info_t info;
	int rc = lc_bc_connect(addr, (uint8_t)type, (uint32_t)timeout, &info);
	if (rc != 0) {
		return client_error(rc, "connect");
	}
	if (secure == 1) {
		rc = lc_bc_secure(info.conn, 30000);
		if (rc != 0) {
			return client_error(rc, "pairing");
		}
		info.encrypted = true;
	}
	cJSON *p = cJSON_CreateObject();
	char s[18];
	cJSON_AddNumberToObject(p, "conn", info.conn);
	format_addr(info.addr, s);
	cJSON_AddStringToObject(p, "address", s);
	cJSON_AddNumberToObject(p, "mtu", info.mtu);
	cJSON_AddBoolToObject(p, "encrypted", info.encrypted);
	return ok_result(p);
}

static cJSON *cmd_disconnect(const cJSON *params)
{
	uint16_t conn;
	if (!get_conn(params, &conn)) {
		return error_result("missing_param", "conn (from ble.connect) is required");
	}
	int rc = lc_bc_disconnect(conn);
	if (rc != 0) {
		return client_error(rc, "disconnect");
	}
	cJSON *p = cJSON_CreateObject();
	cJSON_AddNumberToObject(p, "conn", conn);
	cJSON_AddBoolToObject(p, "disconnected", true);
	return ok_result(p);
}

static cJSON *cmd_discover(const cJSON *params)
{
	uint16_t conn;
	if (!get_conn(params, &conn)) {
		return error_result("missing_param", "conn (from ble.connect) is required");
	}
	const lc_db_t *db;
	int rc = lc_bc_discover(conn, &db);
	if (rc != 0) {
		return client_error(rc, "discovery");
	}
	cJSON *p = cJSON_CreateObject();
	cJSON_AddNumberToObject(p, "conn", conn);
	cJSON *svcs = cJSON_AddArrayToObject(p, "services");
	char s[37];
	for (int i = 0; i < db->num_svcs; i++) {
		cJSON *so = cJSON_CreateObject();
		format_uuid(&db->svcs[i].uuid, s);
		cJSON_AddStringToObject(so, "uuid", s);
		cJSON *chrs = cJSON_AddArrayToObject(so, "characteristics");
		for (int k = 0; k < db->num_chrs; k++) {
			const lc_chr_t *c = &db->chrs[k];
			if (c->svc != i) {
				continue;
			}
			cJSON *co = cJSON_CreateObject();
			format_uuid(&c->uuid, s);
			cJSON_AddStringToObject(co, "uuid", s);
			cJSON_AddNumberToObject(co, "handle", c->val_handle);
			add_properties(co, c->properties);
			cJSON_AddItemToArray(chrs, co);
		}
		cJSON_AddItemToArray(svcs, so);
	}
	if (db->truncated) {
		cJSON_AddBoolToObject(p, "truncated", true);
	}
	return ok_result(p);
}

static cJSON *cmd_read(const cJSON *params)
{
	uint16_t conn;
	if (!get_conn(params, &conn)) {
		return error_result("missing_param", "conn (from ble.connect) is required");
	}
	lc_chr_t chr;
	cJSON *err = resolve_chr(params, conn, &chr);
	if (err) {
		return err;
	}
	if (chr.properties != 0xff && !(chr.properties & 0x02)) {
		return error_result("invalid_params", "that characteristic can't be read");
	}
	uint8_t *buf = LC_ALLOC(LC_BC_MAX_VALUE);
	if (!buf) {
		return error_result("out_of_memory", "out of memory");
	}
	size_t len = 0;
	int rc = lc_bc_read(conn, chr.val_handle, buf, LC_BC_MAX_VALUE, &len);
	if (rc != 0) {
		LC_FREE(buf);
		return client_error(rc, "read");
	}
	cJSON *p = cJSON_CreateObject();
	cJSON_AddNumberToObject(p, "conn", conn);
	cJSON_AddNumberToObject(p, "handle", chr.val_handle);
	cJSON_AddNumberToObject(p, "length", (double)len);
	add_hex(p, "hex", buf, len);
	add_text_if_printable(p, buf, len);
	LC_FREE(buf);
	return ok_result(p);
}

static cJSON *cmd_write(const cJSON *params)
{
	uint16_t conn;
	if (!get_conn(params, &conn)) {
		return error_result("missing_param", "conn (from ble.connect) is required");
	}
	const char *hex = get_str(params, "hex");
	const char *text = get_str(params, "text");
	if (!!hex == !!text) {
		return error_result("missing_param", "give either hex or text");
	}
	int response = get_bool(params, "response");
	if (response == -2) {
		return error_result("invalid_params", "response must be true or false");
	}
	uint8_t *data = LC_ALLOC(LC_BC_MAX_VALUE);
	if (!data) {
		return error_result("out_of_memory", "out of memory");
	}
	size_t len;
	if (hex) {
		bool ok;
		len = parse_hex_bytes(hex, data, LC_BC_MAX_VALUE, &ok);
		if (!ok || len == 0) {
			LC_FREE(data);
			return error_result("invalid_params", "hex must be 1-512 bytes of hex digits");
		}
	} else {
		len = strlen(text);
		if (len > LC_BC_MAX_VALUE) {
			LC_FREE(data);
			return error_result("invalid_params", "text is longer than 512 bytes");
		}
		memcpy(data, text, len);
	}
	lc_chr_t chr;
	cJSON *err = resolve_chr(params, conn, &chr);
	if (err) {
		LC_FREE(data);
		return err;
	}
	/* Default to the kind of write the characteristic supports. */
	if (response < 0) {
		response = (chr.properties != 0xff && !(chr.properties & 0x08) && (chr.properties & 0x04)) ? 0 : 1;
	}
	int rc = lc_bc_write(conn, chr.val_handle, data, len, response != 0);
	LC_FREE(data);
	if (rc != 0) {
		return client_error(rc, "write");
	}
	cJSON *p = cJSON_CreateObject();
	cJSON_AddNumberToObject(p, "conn", conn);
	cJSON_AddNumberToObject(p, "handle", chr.val_handle);
	cJSON_AddNumberToObject(p, "written", (double)len);
	cJSON_AddBoolToObject(p, "with_response", response != 0);
	return ok_result(p);
}

static cJSON *cmd_subscribe(const cJSON *params)
{
	uint16_t conn;
	if (!get_conn(params, &conn)) {
		return error_result("missing_param", "conn (from ble.connect) is required");
	}
	long ms = SUB_DEFAULT_MS;
	if (!get_int(params, "duration_ms", 100, SUB_MAX_MS, &ms)) {
		return error_result("invalid_params", "duration_ms must be 100-60000");
	}
	int keep = get_bool(params, "keep");
	if (keep == -2) {
		return error_result("invalid_params", "keep must be true or false");
	}
	lc_chr_t chr;
	cJSON *err = resolve_chr(params, conn, &chr);
	if (err) {
		return err;
	}
	if (chr.properties == 0xff) {
		chr.properties = 0x10;   /* unknown: try notify */
	}
	if (!(chr.properties & 0x30)) {
		return error_result("invalid_params", "that characteristic doesn't notify or indicate");
	}
	lc_notif_t *n = LC_ALLOC(sizeof(*n) * LC_BC_MAX_NOTIFY);
	if (!n) {
		return error_result("out_of_memory", "out of memory");
	}
	uint32_t dropped = 0;
	int count = 0;
	int rc = lc_bc_subscribe(conn, &chr, (uint32_t)ms, keep == 1, n, LC_BC_MAX_NOTIFY, &count, &dropped);
	if (rc != 0) {
		LC_FREE(n);
		return client_error(rc, "subscribe");
	}
	if (count < 0) {
		count = 0;
	}
	if (count > LC_BC_MAX_NOTIFY) {
		count = LC_BC_MAX_NOTIFY;
	}
	cJSON *p = cJSON_CreateObject();
	cJSON_AddNumberToObject(p, "conn", conn);
	cJSON_AddNumberToObject(p, "handle", chr.val_handle);
	cJSON_AddNumberToObject(p, "count", count);
	if (dropped) {
		cJSON_AddNumberToObject(p, "dropped", dropped);
	}
	cJSON *arr = cJSON_AddArrayToObject(p, "values");
	for (int i = 0; i < count; i++) {
		cJSON *o = cJSON_CreateObject();
		cJSON_AddNumberToObject(o, "ms", n[i].ms);
		size_t len = n[i].len < LC_BC_NOTIFY_BYTES ? n[i].len : LC_BC_NOTIFY_BYTES;
		add_hex(o, "hex", n[i].data, len);
		if (n[i].len > len) {
			cJSON_AddNumberToObject(o, "length", n[i].len);
		}
		cJSON_AddItemToArray(arr, o);
	}
	LC_FREE(n);
	return ok_result(p);
}

/* ---- the table ---- */

#define CHR_PARAMS \
	"\"handle\":{\"type\":\"integer\",\"description\":\"ble.discover's.\"}," \
	"\"uuid\":{\"type\":\"string\",\"description\":\"Or UUID, 2a19.\"}," \
	"\"service\":{\"type\":\"string\",\"description\":\"Its service.\"}"
#define CONN_REQUIRED "\"required\":{\"conn\":{\"type\":\"integer\",\"description\":\"ble.connect's.\"}}"

/* The ESP32 Home Link's descriptions, tightened so the toy's whole link.register stays small (the ESP32 keeps its
 * under 8 KB; mgc_core prints up to MGC_REGISTER_MAX). */
const lc_cmd_desc_t lc_ble_cmds[] = {
	{"ble.state",
	 "The toy's BLE: central role on/off, advertising (name, address, interval), connections, phone link.",
	 NULL, 0},
	{"ble.power",
	 "The BLE central role (scan, connect) on or off; off drops its connections, never the phone's.",
	 "{\"required\":{\"enabled\":{\"type\":\"boolean\",\"description\":\"On (true) or off.\"}}}", 0},
	{"ble.advertise",
	 "Advertising (how the phone finds the toy) stays on; interval_ms sets it.",
	 "{\"required\":{\"enabled\":{\"type\":\"boolean\",\"description\":\"true.\"}},\"optional\":{\"interval_ms\":"
	 "{\"type\":\"integer\",\"description\":\"20-10240 (default 100).\"}}}",
	 0},
	{"ble.scan",
	 "Scan for BLE devices, strongest first: address, address_type, rssi, name, connectable, service UUIDs, "
	 "manufacturer_data (hex, company ID first), tx_power.",
	 "{\"optional\":{\"duration_ms\":{\"type\":\"integer\",\"description\":\"100-30000 (default 5000).\"},"
	 "\"name\":{\"type\":\"string\",\"description\":\"Only names containing this.\"},"
	 "\"active\":{\"type\":\"boolean\",\"description\":\"Scan responses (default true).\"},"
	 "\"limit\":{\"type\":\"integer\",\"description\":\"1-40 (default 20).\"}}}",
	 40000},
	{"ble.connect",
	 "Connect to a BLE device (up to 3 at once). Returns conn for the other ble.* commands, and MTU.",
	 "{\"required\":{\"address\":{\"type\":\"string\",\"description\":\"From ble.scan.\"}},"
	 "\"optional\":{\"address_type\":{\"type\":\"string\",\"description\":\"public or random.\"},"
	 "\"timeout_ms\":{\"type\":\"integer\",\"description\":\"1000-30000 (default 10000).\"},"
	 "\"secure\":{\"type\":\"boolean\",\"description\":\"Pair now.\"}}}",
	 45000},
	{"ble.disconnect", "Close a connection from ble.connect.", "{" CONN_REQUIRED "}", 0},
	{"ble.discover",
	 "Services and characteristics: UUID, value handle, properties (180f battery, 2a19 its level).",
	 "{" CONN_REQUIRED "}", 45000},
	{"ble.read", "Read a characteristic by handle or uuid: hex, and text when printable.",
	 "{" CONN_REQUIRED ",\"optional\":{" CHR_PARAMS "}}", 45000},
	{"ble.write", "Write a characteristic by handle or uuid; only what the user asked for.",
	 "{" CONN_REQUIRED ",\"optional\":{" CHR_PARAMS ",\"hex\":{\"type\":\"string\",\"description\":\"Bytes as hex.\"},"
	 "\"text\":{\"type\":\"string\",\"description\":\"Or UTF-8 text.\"},"
	 "\"response\":{\"type\":\"boolean\",\"description\":\"false: without response.\"}}}",
	 45000},
	{"ble.subscribe",
	 "Collect notifications or indications for duration_ms: hex, ms since the start.",
	 "{" CONN_REQUIRED ",\"optional\":{" CHR_PARAMS ",\"duration_ms\":{\"type\":\"integer\",\"description\":"
	 "\"100-60000 (default 5000).\"},\"keep\":{\"type\":\"boolean\",\"description\":\"Stay subscribed.\"}}}",
	 75000},
};
const int lc_ble_cmd_count = sizeof(lc_ble_cmds) / sizeof(lc_ble_cmds[0]);

bool lc_ble_handles(const char *command)
{
	if (!command || strncmp(command, "ble.", 4) != 0) {
		return false;
	}
	for (int i = 0; i < lc_ble_cmd_count; i++) {
		if (!strcmp(command, lc_ble_cmds[i].name)) {
			return true;
		}
	}
	return false;
}

cJSON *lc_ble_run(const char *command, const cJSON *params)
{
	if (!strcmp(command, "ble.state")) {
		return cmd_state();
	}
	if (!strcmp(command, "ble.power")) {
		return cmd_power(params);
	}
	if (!strcmp(command, "ble.advertise")) {
		return cmd_advertise(params);
	}
	if (!strcmp(command, "ble.scan")) {
		return cmd_scan(params);
	}
	if (!strcmp(command, "ble.connect")) {
		return cmd_connect(params);
	}
	if (!strcmp(command, "ble.disconnect")) {
		return cmd_disconnect(params);
	}
	if (!strcmp(command, "ble.discover")) {
		return cmd_discover(params);
	}
	if (!strcmp(command, "ble.read")) {
		return cmd_read(params);
	}
	if (!strcmp(command, "ble.write")) {
		return cmd_write(params);
	}
	if (!strcmp(command, "ble.subscribe")) {
		return cmd_subscribe(params);
	}
	return error_result("unsupported", "unknown BLE command");
}

void lc_ble_cleanup(void)
{
	lc_conn_info_t info[LC_BC_MAX_CONNS];
	int n = lc_bc_connections(info, LC_BC_MAX_CONNS);
	for (int i = 0; i < n; i++) {
		if (info[i].central) {
			(void)lc_bc_disconnect(info[i].conn);
		}
	}
}

/* ---- advertising data (shared with the board's central) ---- */

bool lc_name_matches(const char *name, const char *filter)
{
	if (!filter || !filter[0]) {
		return true;
	}
	size_t n = strlen(name), f = strlen(filter);
	for (size_t i = 0; i + f <= n; i++) {
		size_t j = 0;
		while (j < f && tolower((unsigned char)name[i + j]) == tolower((unsigned char)filter[j])) {
			j++;
		}
		if (j == f) {
			return true;
		}
	}
	return false;
}

static void add_uuid(lc_dev_t *d, const lc_uuid_t *x)
{
	for (int i = 0; i < d->num_uuids; i++) {
		if (d->uuids[i].type == x->type && !memcmp(d->uuids[i].value, x->value, 16)) {
			return;
		}
	}
	if (d->num_uuids < 4) {
		d->uuids[d->num_uuids++] = *x;
	}
}

/* Valid UTF-8 a name never keeps: the C1 controls, and the invisible or direction-changing format characters (soft
 * hyphen, zero widths and joiners, bidi marks, embeddings, overrides and isolates, line and paragraph separators,
 * the BOM, interlinear annotations, tags), which can hide or reorder text for whoever reads it. */
static bool hidden(const uint8_t *s, size_t len)
{
	uint32_t u = len == 2 ? (uint32_t)(s[0] & 0x1f) << 6 | (s[1] & 0x3f)
		   : len == 3 ? (uint32_t)(s[0] & 0x0f) << 12 | (uint32_t)(s[1] & 0x3f) << 6 | (s[2] & 0x3f)
			      : (uint32_t)(s[0] & 0x07) << 18 | (uint32_t)(s[1] & 0x3f) << 12 | (uint32_t)(s[2] & 0x3f) << 6 |
				    (s[3] & 0x3f);
	return u <= 0x9f || u == 0xad || u == 0x61c || u == 0x180e || (u >= 0x200b && u <= 0x200f) ||
	       (u >= 0x2028 && u <= 0x202e) || (u >= 0x2060 && u <= 0x206f) || u == 0xfeff || (u >= 0xfff9 && u <= 0xfffb) ||
	       (u >= 0xe0000 && u <= 0xe007f);
}

/* A name from the air (any device in range writes it), as kept: printable ASCII and whole, valid UTF-8 characters;
 * control characters (C0 and C1), invisible and bidi format characters (hidden), stray bytes and a character cut at
 * the end are dropped. */
static void name_from_air(char *out, size_t cap, const uint8_t *v, size_t n)
{
	size_t k = 0;
	for (size_t i = 0; i < n && v[i];) {
		uint8_t c = v[i];
		size_t len = c < 0x80 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 ? 4 : 0;
		bool ok = len == 1 ? c >= 0x20 && c != 0x7f : len && i + len <= n;
		for (size_t j = 1; ok && j < len; j++) {
			ok = (v[i + j] & 0xc0) == 0x80;
		}
		if (ok && len > 1) {   /* no overlong forms, surrogates or code points past U+10FFFF */
			uint8_t c1 = v[i + 1];
			ok = !(len == 2 && c < 0xc2) && !(len == 3 && ((c == 0xe0 && c1 < 0xa0) || (c == 0xed && c1 >= 0xa0))) &&
			     !(len == 4 && (c > 0xf4 || (c == 0xf0 && c1 < 0x90) || (c == 0xf4 && c1 >= 0x90)));
		}
		if (!ok) {
			i++;
			continue;
		}
		if (len > 1 && hidden(v + i, len)) {
			i += len;
			continue;
		}
		if (k + len >= cap) {
			break;
		}
		memcpy(out + k, v + i, len);
		k += len;
		i += len;
	}
	out[k] = '\0';
}

void lc_adv_merge(lc_dev_t *d, const uint8_t *data, size_t len)
{
	size_t i = 0;
	while (i < len) {
		uint8_t l = data[i];
		if (l == 0 || i + 1 + l > len) {
			break;   /* padding, or a field that runs past the end */
		}
		uint8_t type = data[i + 1];
		const uint8_t *v = data + i + 2;
		size_t vl = (size_t)l - 1;
		switch (type) {
		case 0x08:   /* shortened local name: the complete one wins */
		case 0x09:
			if (vl && (type == 0x09 || !d->name[0])) {
				name_from_air(d->name, sizeof(d->name), v, vl);
			}
			break;
		case 0x02:   /* 16-bit service UUIDs, incomplete / complete */
		case 0x03:
			for (size_t k = 0; k + 2 <= vl; k += 2) {
				lc_uuid_t u = {.type = 16};
				memcpy(u.value, v + k, 2);
				add_uuid(d, &u);
			}
			break;
		case 0x04:   /* 32-bit */
		case 0x05:
			for (size_t k = 0; k + 4 <= vl; k += 4) {
				lc_uuid_t u = {.type = 32};
				memcpy(u.value, v + k, 4);
				add_uuid(d, &u);
			}
			break;
		case 0x06:   /* 128-bit */
		case 0x07:
			for (size_t k = 0; k + 16 <= vl; k += 16) {
				lc_uuid_t u = {.type = 128};
				memcpy(u.value, v + k, 16);
				add_uuid(d, &u);
			}
			break;
		case 0x0a:   /* TX power level */
			if (vl >= 1) {
				d->tx_power = (int8_t)v[0];
				d->has_tx_power = true;
			}
			break;
		case 0xff:   /* manufacturer specific data */
			if (vl) {
				d->mfg_len = (uint8_t)(vl < sizeof(d->mfg) ? vl : sizeof(d->mfg));
				memcpy(d->mfg, v, d->mfg_len);
			}
			break;
		default:
			break;
		}
		i += 1 + l;
	}
}

bool lc_uuid_eq(const lc_uuid_t *a, const lc_uuid_t *b)
{
	static const uint8_t base[16] = {0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
					 0x00, 0x10, 0x00, 0x00, 0, 0, 0, 0};
	uint8_t x[16], y[16];
	const lc_uuid_t *in[2] = {a, b};
	uint8_t *o[2] = {x, y};
	for (int k = 0; k < 2; k++) {
		if (in[k]->type == 128) {
			memcpy(o[k], in[k]->value, 16);
		} else {
			memcpy(o[k], base, 16);
			o[k][12] = in[k]->value[0];
			o[k][13] = in[k]->value[1];
			o[k][14] = in[k]->type == 32 ? in[k]->value[2] : 0;
			o[k][15] = in[k]->type == 32 ? in[k]->value[3] : 0;
		}
	}
	return memcmp(x, y, 16) == 0;
}
