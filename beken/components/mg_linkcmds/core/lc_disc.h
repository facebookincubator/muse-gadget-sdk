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
 * device.discover (the ESP32 Home Link's esp32/main/net_discovery.c): LAN discovery by ARP sweep, mDNS/DNS-SD,
 * SSDP, WS-Discovery, SNMP, NetBIOS and the vendors' own discovery packets, with the host hints, its result shape
 * and limits, over the board's sockets (lc_net_bk.c on lwIP; host/test_disc.c fakes them).
 */
#ifndef LC_DISC_H
#define LC_DISC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Addresses are IPv4 in network byte order (as in struct in_addr). */
typedef struct {
	uint32_t ip, netmask, gw;
} lc_net_info_t;

/* recv_from: no datagram came in time. */
#define LC_NET_TIMEOUT (-2)

typedef struct {
	void *ctx;
	/* A UDP socket bound to port (0: any), SO_REUSEADDR and SO_BROADCAST as asked: its fd, or < 0. */
	int (*udp_open)(void *ctx, uint16_t port, bool reuse, bool broadcast);
	/* IP_ADD_MEMBERSHIP / IP_DROP_MEMBERSHIP on the station's interface: 0, or < 0 refused. */
	int (*membership)(void *ctx, int fd, uint32_t group, bool join);
	/* The bytes sent, or < 0 not sent. */
	int (*send_to)(void *ctx, int fd, const void *buf, size_t len, uint32_t ip, uint16_t port);
	/* One datagram within timeout_ms (0: one already there, no wait): its length (0 an empty datagram) with *from
	 * and *port its source, LC_NET_TIMEOUT none in time, another < 0 the socket failed. */
	int (*recv_from)(void *ctx, int fd, void *buf, size_t cap, uint32_t timeout_ms, uint32_t *from, uint16_t *port);
	void (*close)(void *ctx, int fd);
	uint32_t (*now_ms)(void *ctx);
	void (*sleep_ms)(void *ctx, uint32_t ms);
	/* ARP, under the stack's core lock: a request for ip (0 sent, 1 out of buffers for now, < 0 failed), and
	 * the table's entry i on the station's interface (1 with ip and mac, 0 empty or another interface). */
	int (*arp_request)(void *ctx, uint32_t ip);
	int (*arp_entry)(void *ctx, int i, uint32_t *ip, uint8_t mac[6]);
	int arp_table_size;
	void (*log)(void *ctx, const char *line);
} lc_net_ops_t;

/* params (may be NULL): sources ["arp","mdns","ssdp","wsd","snmp","netbios","vendor"], default all. net NULL: no
 * network.
 * Returns the ESP32 Home Link's result object ({"ok":...,"network":...,"observations":[...],"sources":{...},
 * "complete":...}), or NULL out of memory. Blocking: from its own task. */
cJSON *lc_disc_run(const lc_net_ops_t *ops, const lc_net_info_t *net, const cJSON *params);

/* Pieces the host test checks one by one. */
int lc_dns_encode_name(const char *name, uint8_t *buf, int buf_len);
int lc_dns_decode_name(const uint8_t *pkt, int pkt_len, int pos, char *out, int out_len);
int lc_sanitize_ascii(char *s);

#define LC_DISC_TIMEOUT_MS 90000

#ifdef __cplusplus
}
#endif

#endif
