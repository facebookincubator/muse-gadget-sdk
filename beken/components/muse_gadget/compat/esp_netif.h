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

/* ESP-IDF's esp_netif as the ESP32 code built here uses it (esp32/main/net_discovery.c): an esp_netif_t is the
 * station's lwIP netif, and its addresses are lwIP's. */
#pragma once
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"

#ifndef ESP_OK
#define ESP_OK 0
#endif

typedef struct netif esp_netif_t;

typedef struct {
	ip4_addr_t ip, netmask, gw;
} esp_netif_ip_info_t;

#define IPSTR "%d.%d.%d.%d"
#define IP2STR(ipaddr) ip4_addr1_16(ipaddr), ip4_addr2_16(ipaddr), ip4_addr3_16(ipaddr), ip4_addr4_16(ipaddr)

static inline int esp_netif_get_ip_info(esp_netif_t *netif, esp_netif_ip_info_t *info)
{
	if (!netif || !info) {
		return -1;
	}
	ip4_addr_copy(info->ip, *netif_ip4_addr(netif));
	ip4_addr_copy(info->netmask, *netif_ip4_netmask(netif));
	ip4_addr_copy(info->gw, *netif_ip4_gw(netif));
	return ESP_OK;
}
