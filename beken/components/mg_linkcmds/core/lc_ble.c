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
 * The AI Toy's side of Muse's ble.* commands (lc_ble.h): how link.register describes them on this board, its wording
 * where its Bluetooth differs from the ESP32's, and the advertising data its central decodes. The commands are the
 * shared xplat/ble_commands.
 */
#include <ctype.h>
#include <string.h>

#include "lc_ble.h"

/* The central role is all ble.power turns; the phone's link and the advertising stay (docs/linkcmds.md). */
const ble_commands_text_t lc_ble_text = {
	.off = "the toy's BLE central role is off; turn it on with ble.power",
	.start_failed = "the central role didn't start",
	.stop_failed = "the central role didn't stop",
	.keeps_advertising = "the AI Toy keeps advertising: it is how the Muse app finds it again; only interval_ms changes",
	.error_label = "error",
};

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

static void add_uuid(ble_client_dev_t *d, const ble_client_uuid_t *x)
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

void lc_adv_merge(ble_client_dev_t *d, const uint8_t *data, size_t len)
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
				ble_client_uuid_t u = {.type = 16};
				memcpy(u.value, v + k, 2);
				add_uuid(d, &u);
			}
			break;
		case 0x04:   /* 32-bit */
		case 0x05:
			for (size_t k = 0; k + 4 <= vl; k += 4) {
				ble_client_uuid_t u = {.type = 32};
				memcpy(u.value, v + k, 4);
				add_uuid(d, &u);
			}
			break;
		case 0x06:   /* 128-bit */
		case 0x07:
			for (size_t k = 0; k + 16 <= vl; k += 16) {
				ble_client_uuid_t u = {.type = 128};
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

bool lc_uuid_eq(const ble_client_uuid_t *a, const ble_client_uuid_t *b)
{
	static const uint8_t base[16] = {0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
					 0x00, 0x10, 0x00, 0x00, 0, 0, 0, 0};
	uint8_t x[16], y[16];
	const ble_client_uuid_t *in[2] = {a, b};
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
