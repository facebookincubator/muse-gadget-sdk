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
 * Muse's ble.* commands on the AI Toy (the ESP32 Home Link's, esp32/main/ble_commands.c and ble_client.h):
 * ble.state, ble.power, ble.advertise, ble.scan, ble.connect, ble.disconnect, ble.discover, ble.read, ble.write,
 * ble.subscribe. The commands (lc_ble_cmds.c) are portable; the central they drive is the
 * board's (lc_ble_bk.c on Armino's host, a fake in host/test_ble.c).
 *
 * Every lc_bc_* call blocks and runs on one task (the ble.* command task), calls serialized by the caller. Each
 * returns 0, a negative LC_BC_E* value, or the stack's own error: ATT errors from the peer at 0x100 + code, link
 * (HCI) errors at 0x200 + reason. Counts come back through out-parameters.
 */
#ifndef LC_BLE_H
#define LC_BLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LC_BC_MAX_CONNS 3
#define LC_BC_MAX_SVCS 16
#define LC_BC_MAX_CHRS 48
#define LC_BC_MAX_VALUE 512
#define LC_BC_MAX_NOTIFY 48
#define LC_BC_NOTIFY_BYTES 64

#define LC_BC_ENOTREADY (-1)   /* the central role is off (ble.power) or the stack isn't up */
#define LC_BC_ENOCONN (-2)     /* no such connection */
#define LC_BC_ETIMEOUT (-3)
#define LC_BC_EFULL (-4)       /* no free connection slot */
#define LC_BC_ENOTFOUND (-5)   /* handle or UUID not in the GATT database */
#define LC_BC_EINVAL (-6)
#define LC_BC_ENOMEM (-7)
#define LC_BC_EBUSY (-8)       /* the controller is busy with another procedure */

#define LC_BC_ATT(code) (0x100 + (code))
#define LC_BC_LINK(reason) (0x200 + (reason))

typedef struct {
	uint8_t type;        /* 16, 32 or 128 */
	uint8_t value[16];   /* little-endian, as on air */
} lc_uuid_t;

typedef struct {
	uint8_t addr[6];     /* little-endian, as on air */
	uint8_t addr_type;   /* 0 public, 1 random */
	int8_t rssi;
	bool connectable;
	char name[32];
	lc_uuid_t uuids[4];
	uint8_t num_uuids;
	uint8_t mfg[24];
	uint8_t mfg_len;
	int8_t tx_power;
	bool has_tx_power;
} lc_dev_t;

typedef struct {
	uint16_t conn;
	uint8_t addr[6];
	uint8_t addr_type;
	uint16_t mtu;
	bool central;
	bool encrypted;
} lc_conn_info_t;

typedef struct {
	lc_uuid_t uuid;
	uint16_t def_handle;
	uint16_t val_handle;
	uint16_t cccd_handle;   /* 0 when it has none */
	uint8_t properties;     /* the declaration's property bits */
	uint8_t svc;            /* index into svcs */
} lc_chr_t;

typedef struct {
	lc_uuid_t uuid;
	uint16_t start, end;
} lc_svc_t;

typedef struct {
	lc_svc_t svcs[LC_BC_MAX_SVCS];
	int num_svcs;
	lc_chr_t chrs[LC_BC_MAX_CHRS];
	int num_chrs;
	bool truncated;
} lc_db_t;

typedef struct {
	uint32_t ms;       /* since the subscription started */
	uint16_t handle;
	uint16_t len;      /* full length (data holds at most LC_BC_NOTIFY_BYTES) */
	uint8_t data[LC_BC_NOTIFY_BYTES];
} lc_notif_t;

/* ---- the central (the board's) ---- */

/* Scan for duration_ms (100..30000). With a non-empty name filter only devices whose name contains it
 * (case-insensitive) are kept. Fills up to max devices (the strongest kept when full); *found gets how many.
 * *reports gets the advertising reports seen, duplicates included. */
int lc_bc_scan(uint32_t duration_ms, bool active, const char *name_filter, lc_dev_t *out, int max, int *found,
	       uint32_t *reports);
/* Connect (or return the existing connection to that address) and exchange the MTU. */
int lc_bc_connect(const uint8_t addr[6], uint8_t addr_type, uint32_t timeout_ms, lc_conn_info_t *out);
int lc_bc_disconnect(uint16_t conn);
/* The connections the central made: how many. */
int lc_bc_connections(lc_conn_info_t *out, int max);
/* Pair (encryption) and wait for it. */
int lc_bc_secure(uint16_t conn, uint32_t timeout_ms);
/* Discover once per connection (later calls return the cache). */
int lc_bc_discover(uint16_t conn, const lc_db_t **db);
/* A characteristic by value handle, or by UUID (optionally within a service UUID); discovers first. */
int lc_bc_find_chr(uint16_t conn, uint16_t handle, const lc_uuid_t *uuid, const lc_uuid_t *svc_uuid, lc_chr_t *out);
int lc_bc_read(uint16_t conn, uint16_t handle, uint8_t *buf, size_t cap, size_t *len);
int lc_bc_write(uint16_t conn, uint16_t handle, const uint8_t *data, size_t len, bool response);
/* Subscribe (notify, else indicate), collect for duration_ms, unsubscribe unless keep. With keep, values that
 * arrive afterwards wait (ms 0) for the next call on the same characteristic. */
int lc_bc_subscribe(uint16_t conn, const lc_chr_t *chr, uint32_t duration_ms, bool keep, lc_notif_t *out, int max,
		    int *count, uint32_t *dropped);
/* The central role is going off: forget every connection and cache. */
void lc_bc_reset(void);

/* ---- what the commands need from the rest of the firmware ---- */
typedef struct {
	bool (*power)(bool on);                  /* the central role on or off (the phone's link stays) */
	bool (*is_on)(void);
	bool (*advertise)(bool on, int interval_ms);   /* interval 0: unchanged; false: refused */
	bool (*is_advertising)(void);
	int (*adv_interval_ms)(void);
	bool (*own_address)(uint8_t addr[6]);    /* little-endian */
	const char *(*name)(void);
	bool (*peripheral_connected)(void);      /* the phone is connected to us */
	int (*max_connections)(void);            /* the controller's, phone included (0: unknown) */
} lc_ble_ops_t;

void lc_ble_init(const lc_ble_ops_t *ops);
bool lc_ble_handles(const char *command);
/* One command now, on the calling task: {"ok":true,"payload":{...}} or {"ok":false,"error":{code,message}}. */
cJSON *lc_ble_run(const char *command, const cJSON *params);
/* The session ended: close what the commands opened (the ESP32 Home Link's ble_commands_cleanup). */
void lc_ble_cleanup(void);

/* The table Muse sees (link.register): name, description, params JSON, timeout. */
typedef struct {
	const char *name;
	const char *description;
	const char *params;
	uint32_t timeout_ms;
} lc_cmd_desc_t;
extern const lc_cmd_desc_t lc_ble_cmds[];
extern const int lc_ble_cmd_count;

/* Shared by the board's central: the advertising data's fields merged into d (name, UUIDs, manufacturer data,
 * TX power), and a case-insensitive "contains". */
void lc_adv_merge(lc_dev_t *d, const uint8_t *data, size_t len);
bool lc_name_matches(const char *name, const char *filter);
/* 0x180F == 0000180f-0000-1000-8000-00805f9b34fb. */
bool lc_uuid_eq(const lc_uuid_t *a, const lc_uuid_t *b);

#ifdef __cplusplus
}
#endif

#endif
