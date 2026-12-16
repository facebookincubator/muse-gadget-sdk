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
 * lwIP's input hook (include/mg_lwip_hook.h, forced into lwIP's sources in every build): ip4_input calls it first,
 * before NAPT and before it checks a packet's transport header.
 *
 * In every build, every packet that came in on the station that lwIP may quote must carry at least 8 bytes after its
 * IP header (a TCP one its 20): one to the station's own address, and every whole packet or first fragment whatever its
 * address, broadcast and multicast included. lwIP answers a packet it can't deliver (a protocol it doesn't take, a
 * reassembly that timed out or was evicted) with an ICMP error quoting the header and 8 bytes, and a received frame's
 * buffer is the frame's own size; the SDK's lwIP is patched to quote no more than the packet holds
 * (tools/sdk_lwip_icmp_quote.patch), and this keeps the board from resting on that alone (mgtun_station_short, the
 * same floor as the tunnel's input).
 *
 * With CONFIG_IP_NAPT (the home-network tunnel), as the ESP32's tunnel_napt_guard.h: NAPT rewrites a TCP, UDP or ICMP
 * header it reads before lwIP checks it is there, which the same check covers; and a LAN packet for the subnet of a
 * netif NAPT hides (the tunnel's) but the station's own address is dropped, even on a LAN that overlaps it: no LAN
 * host has reason to send one, and lwIP would route it to the VM, or to a listener on the tunnel side, with whatever
 * source it claims. NAPT's rewrite of replies to the VM comes after this, so those pass.
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "lwip/netif.h"
#include "lwip/pbuf.h"

#include "mg_lwip_hook.h"
#include "mg_tunnel_core.h"

/* 1: dropped (freed). */
int mg_lwip_ip4_input(struct pbuf *p, struct netif *inp)
{
	const uint8_t *pkt = (const uint8_t *)p->payload;
	if (!inp || p->len < 20 || (pkt[0] >> 4) != 4) {
		return 0;   /* ip4_input drops what isn't a whole IPv4 header */
	}
#if IP_NAPT
	if (inp->napt) {
		return 0;   /* the tunnel's own input is checked before it reaches lwIP (mgtun_vm_packet_ok) */
	}
#endif
	uint32_t own = ip4_addr_get_u32(netif_ip4_addr(inp));
	bool drop = mgtun_station_short(pkt, p->len, own);
#if IP_NAPT
	uint32_t dest;
	memcpy(&dest, pkt + 16, sizeof(dest));
	struct netif *n;
	NETIF_FOREACH(n) {
		uint32_t mask = ip4_addr_get_u32(netif_ip4_netmask(n));
		if (!drop && dest != own && n->napt && mask && ((dest ^ ip4_addr_get_u32(netif_ip4_addr(n))) & mask) == 0) {
			drop = true;
		}
	}
#endif
	if (drop) {
		pbuf_free(p);
		return 1;
	}
	return 0;
}
