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
 * test_icmp_quote: the patched SDK's ICMP error builder (icmp_send_response(), tools/sdk_lwip_icmp_quote.patch, out of
 * the SDK by sdk_icmp_quote.py) on the host, with lwIP's types and the calls it makes around it. Its quote is the
 * packet's IP header and 8 bytes, never more than the packet holds: a 20- or 24-byte packet in a buffer its own size is
 * quoted whole and no further (under ASan, a read past it fails the run), a longer one gives its first 28 bytes, and a
 * packet in a chain of pbufs is quoted across them.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8_t;
typedef uint16_t u16_t;
typedef uint32_t u32_t;
typedef int8_t err_t;

struct pbuf {
	struct pbuf *next;
	void *payload;
	u16_t tot_len, len;
};
typedef struct {
	u32_t addr;
} ip4_addr_t;
struct ip_hdr {
	u8_t _v_hl, _tos;
	u16_t _len, _id, _offset;
	u8_t _ttl, _proto;
	u16_t _chksum;
	ip4_addr_t src, dest;
} __attribute__((packed));
struct icmp_echo_hdr {
	u8_t type, code;
	u16_t chksum, id, seqno;
} __attribute__((packed));
struct netif {
	int unused;
};
enum { PBUF_IP = 1, PBUF_RAM = 1 };

static int fails, checks;
#define CHECK(c, what)                                                     \
	do {                                                               \
		checks++;                                                  \
		if (!(c)) {                                                \
			fails++;                                           \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, what); \
		}                                                          \
	} while (0)

#define BK_LWIP 1
#define ICMP_ERR_RATELIMIT 0
#define CHECKSUM_GEN_ICMP 1
#define IP_HLEN 20
#define ICMP_TTL 255
#define IP_PROTO_ICMP 1
#define MIB2_STATS_INC(x)
#define ICMP_STATS_INC(x)
#define LWIP_DEBUGF(debug, message)
#define ip4_addr_debug_print_val(debug, ipaddr)
#define LWIP_ASSERT(message, assertion) CHECK(assertion, message)
#define LWIP_ERROR(message, expression, handler) \
	do {                                     \
		if (!(expression)) {             \
			handler;                 \
		}                                \
	} while (0)
#define MEMCPY memcpy
#define SMEMCPY memcpy
#define IF__NETIF_CHECKSUM_ENABLED(netif, chksumflag)
#define ip4_addr_copy(dest, src) ((dest).addr = (src).addr)

/* ---- what the builder calls ---- */
static struct netif route;
static u8_t sent[64];
static int sent_len = -1;

static struct pbuf *pbuf_alloc(int layer, u16_t length, int type)
{
	(void)layer, (void)type;
	struct pbuf *q = malloc(sizeof(*q) + length);   /* the payload exactly its size */
	if (q) {
		q->next = NULL;
		q->payload = q + 1;
		q->tot_len = q->len = length;
	}
	return q;
}
static u8_t pbuf_free(struct pbuf *p)
{
	free(p);
	return 1;
}
static struct netif *ip4_route(const ip4_addr_t *dest)
{
	(void)dest;
	return &route;
}
static u16_t inet_chksum(const void *dataptr, u16_t len)
{
	(void)dataptr, (void)len;
	return 0;
}
static err_t ip4_output_if(struct pbuf *p, const ip4_addr_t *src, const ip4_addr_t *dest, u8_t ttl, u8_t tos,
			   u8_t proto, struct netif *netif)
{
	(void)src, (void)dest, (void)ttl, (void)tos, (void)proto, (void)netif;
	sent_len = p->len <= (int)sizeof(sent) ? p->len : -2;
	if (sent_len > 0) {
		memcpy(sent, p->payload, (size_t)sent_len);
	}
	return 0;
}

#include "sdk_icmp_quote.c"

/* A packet of n bytes in a buffer exactly its size (as the AP copies a received frame), from 192.168.1.20. */
static struct pbuf *packet(u16_t n, u8_t fill)
{
	struct pbuf *p = malloc(sizeof(*p));
	u8_t *b = malloc(n);
	memset(b, fill, n);
	b[0] = 0x45;
	b[2] = (u8_t)(n >> 8);
	b[3] = (u8_t)n;
	b[12] = 192, b[13] = 168, b[14] = 1, b[15] = 20;
	p->next = NULL;
	p->payload = b;
	p->tot_len = p->len = n;
	return p;
}

static void drop(struct pbuf *p)
{
	while (p) {
		struct pbuf *n = p->next;
		free(p->payload);
		free(p);
		p = n;
	}
}

/* The ICMP error sent for p: its quote is the bytes after the 8-byte ICMP header. */
static int quoted(struct pbuf *p)
{
	sent_len = -1;
	icmp_send_response(p, 3, 2);
	return sent_len - (int)sizeof(struct icmp_echo_hdr);
}

int main(void)
{
	struct pbuf *p = packet(20, 0xAA);
	CHECK(quoted(p) == 20 && !memcmp(sent + 8, p->payload, 20) && sent[0] == 3 && sent[1] == 2,
	      "a 20-byte packet: quoted whole, nothing past it");
	drop(p);
	p = packet(24, 0xBB);
	CHECK(quoted(p) == 24 && !memcmp(sent + 8, p->payload, 24), "24 bytes: quoted whole");
	drop(p);
	p = packet(60, 0xCC);
	CHECK(quoted(p) == 28 && !memcmp(sent + 8, p->payload, 28), "60 bytes: its header and 8 bytes");
	drop(p);
	/* a chain: the header in a pbuf of its own, the data in the next */
	p = packet(20, 0xDD);
	struct pbuf *data = packet(20, 0xEE);
	p->next = data;
	p->tot_len = 40;
	((u8_t *)p->payload)[3] = 40;
	CHECK(quoted(p) == 28 && !memcmp(sent + 8, p->payload, 20) && sent[28] == 0x45 && sent[29] == 0xEE,
	      "a chain: 20 bytes from the first pbuf, 8 from the next");
	drop(p);

	printf("%s the SDK's ICMP error quote: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
