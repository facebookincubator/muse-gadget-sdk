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

/* lwIP's netif as mg_wifi_lwip_hook.c reads it (test_hook.c builds it with IP_NAPT 1 and 0, as lwipopts sets it). */
#pragma once

#include <stdint.h>

typedef struct {
	uint32_t addr;
} ip4_addr_t;

struct netif {
	struct netif *next;
	ip4_addr_t ip_addr, netmask;
#if IP_NAPT
	uint8_t napt;
#endif
};

extern struct netif *netif_list;
#define NETIF_FOREACH(n) for ((n) = netif_list; (n) != NULL; (n) = (n)->next)
#define netif_ip4_addr(n) (&(n)->ip_addr)
#define netif_ip4_netmask(n) (&(n)->netmask)
#define ip4_addr_get_u32(a) ((a)->addr)
