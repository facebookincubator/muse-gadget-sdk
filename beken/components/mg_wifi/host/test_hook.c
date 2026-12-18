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
 * test_hook: mg_wifi_lwip_hook.c, lwIP's input hook, built as the board builds it with the home-network tunnel
 * (IP_NAPT 1) and without it (IP_NAPT 0). In both, a packet whose IPv4 header isn't whole in its first buffer, or
 * claims a length it doesn't have, is dropped whatever its address (lwIP walks a header's options before its own
 * length check), and so is a UDP packet, a later fragment included, without the 4 bytes after its header (lwIP reads
 * the destination port of one that isn't its own), and a packet lwIP may quote in an ICMP error with fewer than 8 bytes
 * after its IP header (a TCP one with fewer than 20) is dropped: one to the station's own address, and a whole packet
 * or first fragment to a broadcast or multicast address (reassembly quotes a first fragment that times out, broadcast
 * or not). One with its 8 bytes goes on, and so does a later fragment, which lwIP never quotes. With the tunnel, a LAN
 * packet for its subnet is dropped too, and the tunnel's own input is left to its check before lwIP.
 */
#include <stdio.h>
#include <string.h>

#include "../mg_wifi_lwip_hook.c"

static int fails, checks;
#define CHECK(c, what)                                                     \
	do {                                                               \
		checks++;                                                  \
		if (!(c)) {                                                \
			fails++;                                           \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, what); \
		}                                                          \
	} while (0)

struct netif *netif_list;
static int freed;
uint8_t pbuf_free(struct pbuf *p)
{
	(void)p;
	freed++;
	return 1;
}

static uint32_t a4(uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
	uint8_t v[4] = {a, b, c, d};
	uint32_t r;
	memcpy(&r, v, 4);
	return r;
}

/* an IPv4 packet of total length 20 + after, protocol proto, to dest; frag: its flags and offset field */
static uint8_t buf[64];
static struct pbuf pktf(uint8_t proto, size_t after, uint32_t dest, uint16_t frag)
{
	memset(buf, 0, sizeof(buf));
	buf[0] = 0x45;
	buf[3] = (uint8_t)(20 + after);
	buf[6] = (uint8_t)(frag >> 8);
	buf[7] = (uint8_t)frag;
	buf[8] = 64;
	buf[9] = proto;
	uint32_t src = a4(192, 168, 1, 20);
	memcpy(buf + 12, &src, 4);
	memcpy(buf + 16, &dest, 4);
	struct pbuf p = {NULL, buf, (uint16_t)(20 + after), (uint16_t)(20 + after)};
	return p;
}

static struct pbuf pkt(uint8_t proto, size_t after, uint32_t dest)
{
	return pktf(proto, after, dest, 0);
}

#define MF 0x2000   /* more fragments */

/* The last packet built, with a header of ihl bytes that says total, as first bytes of its tot that came. */
static struct pbuf claims(struct pbuf p, size_t ihl, size_t total, size_t first, size_t tot)
{
	buf[0] = (uint8_t)(0x40 | ihl / 4);
	buf[2] = (uint8_t)(total >> 8);
	buf[3] = (uint8_t)total;
	p.len = (uint16_t)first;
	p.tot_len = (uint16_t)tot;
	return p;
}

static int input(struct pbuf p, struct netif *inp)
{
	int before = freed;
	int rc = mg_lwip_ip4_input(&p, inp);
	CHECK((rc == 1) == (freed == before + 1), "a dropped packet is freed, a passed one isn't");
	return rc;
}

int main(void)
{
	struct netif sta;
	memset(&sta, 0, sizeof(sta));
	sta.ip_addr.addr = a4(192, 168, 1, 5);
	sta.netmask.addr = a4(255, 255, 255, 0);
	netif_list = &sta;
	uint32_t own = sta.ip_addr.addr, other = a4(192, 168, 1, 9);

	CHECK(input(pkt(47, 0, own), &sta) == 1, "20 bytes of an unhandled protocol to the station: dropped");
	CHECK(input(pkt(47, 7, own), &sta) == 1, "27 bytes: dropped");
	CHECK(input(pkt(47, 8, own), &sta) == 0, "28 bytes: on to lwIP");
	CHECK(input(pkt(6, 19, own), &sta) == 1 && input(pkt(6, 20, own), &sta) == 0, "TCP: its whole header");
	CHECK(input(pkt(17, 7, own), &sta) == 1 && input(pkt(17, 8, own), &sta) == 0, "UDP: its 8");
	CHECK(input(pktf(47, 0, other, 2), &sta) == 0, "a later fragment for another address: not this check's");
	struct pbuf cut = pkt(47, 8, own);
	cut.len = 27;   /* whole, but not all in the first buffer the quote reads */
	CHECK(input(cut, &sta) == 1, "the quote's 28 bytes not in the first buffer: dropped");
	/* broadcast and multicast: lwIP's own too, and reassembly quotes a first fragment that times out */
	uint32_t all = a4(255, 255, 255, 255), subnet = a4(192, 168, 1, 255), mcast = a4(224, 0, 0, 1);
	CHECK(input(pktf(17, 0, all, MF), &sta) == 1 && input(pktf(17, 7, all, MF), &sta) == 1,
	      "a first fragment of 20 or 27 bytes to 255.255.255.255: dropped");
	CHECK(input(pktf(17, 0, subnet, MF), &sta) == 1, "to the subnet's broadcast: dropped");
	CHECK(input(pktf(17, 0, mcast, MF), &sta) == 1, "to 224.0.0.1: dropped");
	CHECK(input(pktf(17, 8, all, MF), &sta) == 0 && input(pktf(17, 8, mcast, MF), &sta) == 0,
	      "28 bytes: on to lwIP");
	CHECK(input(pkt(47, 0, subnet), &sta) == 1, "a whole 20-byte packet to the broadcast: dropped");
	CHECK(input(pktf(17, 4, all, MF | 2), &sta) == 0, "a later fragment to the broadcast (never quoted): on to lwIP");
	CHECK(input(pktf(6, 4, own, 2), &sta) == 1, "a later fragment to the station's own address: NAPT reads it, dropped");
	/* the header whole in the first buffer and its lengths within what came, for any address: later fragments to
	 * another address here, which no other check of the hook takes */
	struct pbuf later = pktf(47, 8, other, 2);
	CHECK(input(claims(later, 20, 28, 19, 19), &sta) == 1 && input(claims(later, 20, 28, 1, 1), &sta) == 1,
	      "19 bytes, or 1, of a header: dropped");
	CHECK(input(claims(later, 60, 28, 28, 28), &sta) == 1, "a 60-byte header in a 28-byte packet: dropped");
	CHECK(input(claims(later, 24, 28, 23, 28), &sta) == 1, "a header's options past the first buffer: dropped");
	CHECK(input(claims(later, 20, 100, 28, 28), &sta) == 1, "a total length over what came: dropped");
	CHECK(input(claims(later, 24, 20, 28, 28), &sta) == 1, "a total length under the header's own: dropped");
	CHECK(input(claims(later, 16, 28, 28, 28), &sta) == 1, "a header length under 20: dropped");
	CHECK(input(claims(later, 24, 24, 24, 24), &sta) == 1 && input(claims(later, 24, 28, 24, 28), &sta) == 1,
	      "options with nothing after them in the first buffer (lwIP reads an option's third byte there): dropped");
	CHECK(input(claims(later, 24, 25, 25, 25), &sta) == 0 && input(claims(later, 60, 61, 61, 61), &sta) == 0,
	      "options and a byte after them: on to lwIP");
	CHECK(input(claims(later, 20, 20, 20, 20), &sta) == 0 && input(claims(later, 20, 20, 28, 28), &sta) == 0,
	      "a whole 20-byte header, padded or not: on to lwIP");
	CHECK(input(claims(pkt(17, 12, own), 24, 32, 32, 32), &sta) == 0,
	      "to the station, options and its 8 bytes: on to lwIP");
	/* UDP: ip4_input reads the destination port (the 4 bytes after the header hold it) of a packet no netif takes,
	 * before reassembly: a later fragment to another address, to a group the station hasn't joined, or to anything
	 * while the station has no address */
	struct netif none;
	memset(&none, 0, sizeof(none));
	struct pbuf udp = pktf(17, 8, other, 2);
	CHECK(input(claims(udp, 20, 20, 20, 20), &sta) == 1 && input(claims(udp, 20, 23, 23, 23), &sta) == 1 &&
	      input(claims(udp, 20, 20, 28, 28), &sta) == 1 && input(claims(udp, 20, 28, 23, 28), &sta) == 1,
	      "a UDP later fragment with 0 or 3 bytes after its header, in the packet or in the first buffer: dropped");
	CHECK(input(claims(udp, 24, 25, 25, 25), &sta) == 1 && input(claims(udp, 60, 63, 63, 63), &sta) == 1,
	      "with options and 1 or 3 bytes after them: dropped");
	CHECK(input(claims(udp, 20, 24, 24, 24), &sta) == 0 && input(claims(udp, 60, 64, 64, 64), &sta) == 0,
	      "with its 4: on to lwIP");
	CHECK(input(pktf(17, 3, a4(224, 0, 0, 251), 2), &sta) == 1 && input(pktf(17, 3, own, 2), &none) == 1 &&
	      input(pktf(17, 3, other, 2), NULL) == 1,
	      "to a multicast group, to a station with no address, with no netif named: dropped");
#if IP_NAPT
	struct netif tun;
	memset(&tun, 0, sizeof(tun));
	tun.ip_addr.addr = a4(10, 42, 0, 1);
	tun.netmask.addr = a4(255, 255, 255, 0);
	tun.napt = 1;
	sta.next = &tun;
	CHECK(input(pkt(17, 8, a4(10, 42, 0, 2)), &sta) == 1, "a LAN packet for the tunnel's subnet: dropped");
	CHECK(input(pkt(47, 0, own), &tun) == 0, "the tunnel's own input: its check is before lwIP");
	CHECK(input(pkt(17, 3, other), &tun) == 1 && input(pkt(17, 4, other), &tun) == 0,
	      "but a header's own rules hold there too: a UDP packet without its 4 bytes is dropped");
	CHECK(input(pkt(47, 0, own), &sta) == 1, "and the station's floor holds beside the tunnel");
	printf("%s lwIP's input hook, with the tunnel: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
#else
	printf("%s lwIP's input hook, without the tunnel: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
#endif
	return fails ? 1 : 0;
}
