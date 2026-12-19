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
 * The home-network tunnel's netif on the AP's lwIP (docs/wifi.md), a port of the ESP32 Home Link's tunnel_netif.c:
 * an L3 netif ("tn", 10.42.0.1/24, the VM side 10.42.0.2, MTU 1280) whose wire is the tunnel's stream on the
 * gadget's Noise session (link/mg_tunnel_core.c). lwIP's output copies each packet into a preallocated PSRAM slot
 * (no malloc on the hot path); a writer task packs up to 16 packets (8 KB, 5 ms at most) into one tunnel batch
 * ([u16 LE len][packet]...); inbound batches are split into pbufs for lwIP. NAPT on this netif lets the VM reach
 * the home network through the gadget's Wi-Fi (CONFIG_IP_FORWARD and CONFIG_IP_NAPT, which the option selects). Its
 * link follows the tunnel's stream. Only packets from the VM's address with whole headers go into lwIP
 * (mgtun_vm_packet_ok); what the LAN sends is checked before NAPT too (mg_wifi_lwip_hook.c). Bound to the owner the
 * stream opened for: after an owner change nothing from the VM goes into lwIP or out through NAPT, nothing queued
 * before it goes on, and NAPT's replies reach the VM only on flows it opened for the current owner (mgtun_flows_t:
 * the SDK's lwIP can't clear NAPT's mappings). Never in SAFE mode; none at all without CONFIG_MG_HOME_TUNNEL.
 */
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "lwip/ip4_addr.h"
#include "lwip/lwip_napt.h"
#include "lwip/netif.h"
#include "lwip/netifapi.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"

#include "mg_tunnel_core.h"
#include "mg_wifi.h"
#include "mg_wifi_priv.h"

#if CONFIG_MG_HOME_TUNNEL
#if !CONFIG_AIT1_LWIP_CORE_INPUT
/* With lwIP's input on the tcpip thread a packet could wait in its mailbox across an owner change and a new tunnel
 * open, then pass the forward's owner check as the new owner's. */
#error "the tunnel needs CONFIG_AIT1_LWIP_CORE_INPUT (Kconfig.projbuild selects it)"
#endif

#define TAG "mg.tun"

#define TUNNEL_IP "10.42.0.1"
#define TUNNEL_NETMASK "255.255.255.0"
#define TUNNEL_GATEWAY "10.42.0.2"
#define TUNNEL_MTU 1280
#define TX_QUEUE_DEPTH 128   /* tunnel_netif.c with PSRAM: 128 * 1500 B */
#define TX_SLOT_SIZE 1500
#define TX_TASK_STACK 4096
#define BATCH_MAX_BYTES MGTUN_MAX_BATCH
#define BATCH_MAX_PACKETS 16
#define BATCH_FLUSH_MS 5

#if !IP_FORWARD || !IP_NAPT
#error "the tunnel needs CONFIG_IP_FORWARD and CONFIG_IP_NAPT"
#endif

typedef struct {
	uint8_t *buf;
	uint16_t len;
	uint32_t gen;   /* the owner it was queued for */
} tx_item_t;

static struct netif s_netif;
static bool s_started;
static beken_queue_t s_tx_q, s_free_q;   /* tx_item_t * */
static tx_item_t s_items[TX_QUEUE_DEPTH] __attribute__((section(".psram.bss")));   /* PSRAM: SRAM is what Wi-Fi sends from */
static beken_thread_t s_tx_task;
static beken_mutex_t s_mtx;
static beken_mutex_t s_rx_mtx;   /* an inbound batch's owner check through its handoff into lwIP (mgtun ops.rx_lock) */
static mgtun_t s_tun;
static volatile bool s_tun_ready;   /* s_tun is set up */
static uint32_t s_vm, s_own;   /* TUNNEL_GATEWAY and TUNNEL_IP, network order */
static volatile uint32_t s_open_gen;   /* the owner the stream last opened for (its session's setup) */
static mgtun_flows_t s_flows __attribute__((section(".psram.bss")));   /* under lwIP's core lock */
static volatile uint32_t s_rx_pkts, s_rx_bytes, s_tx_pkts, s_tx_bytes, s_tx_dropped, s_rx_dropped;

/* ---- the tunnel core's platform ---- */

static uint32_t cur_gen(void)
{
	const mg_wifi_ops_t *ops = mgw_ops();
	return ops && ops->setup_gen ? ops->setup_gen() : 0;
}

static void t_lock(void *ctx)
{
	(void)ctx;
	rtos_lock_mutex(&s_mtx);
}

static void t_unlock(void *ctx)
{
	(void)ctx;
	rtos_unlock_mutex(&s_mtx);
}

static uint32_t t_now(void *ctx)
{
	(void)ctx;
	return rtos_get_time();
}

static void t_log(void *ctx, int level, const char *line)
{
	(void)ctx;
	if (level) {
		BK_LOGW(TAG, "%s\r\n", line);
	} else {
		BK_LOGI(TAG, "%s\r\n", line);
	}
}

static void t_rx_lock(void *ctx)
{
	(void)ctx;
	rtos_lock_mutex(&s_rx_mtx);
}

static void t_rx_unlock(void *ctx)
{
	(void)ctx;
	rtos_unlock_mutex(&s_rx_mtx);
}

static uint32_t t_owner_gen(void *ctx)
{
	(void)ctx;
	return cur_gen();
}

static void t_link(void *ctx, bool up)
{
	(void)ctx;
	if (!s_started) {
		return;
	}
	if (up) {
		s_open_gen = mg_wifi_link_gen();
		netifapi_netif_set_link_up(&s_netif);
	} else {
		netifapi_netif_set_link_down(&s_netif);
	}
}

/* The owner the stream opened for still holds: the former owner's VM reaches nothing. */
static bool rx_owner_ok(void *ctx)
{
	(void)ctx;
	return s_open_gen == cur_gen();
}

/* One packet into its own pbuf (PBUF_LINK: lwIP may forward it on through the Wi-Fi station, which prepends its
 * Ethernet header), into lwIP: ip4_input and NAPT's forward run here, under the core lock. */
static bool rx_input(void *ctx, const uint8_t *pkt, size_t n)
{
	(void)ctx;
	struct pbuf *p = pbuf_alloc(PBUF_LINK, (u16_t)n, PBUF_POOL);
	if (!p) {
		return false;
	}
	if (pbuf_take(p, pkt, (u16_t)n) != ERR_OK || s_netif.input(p, &s_netif) != ERR_OK) {
		pbuf_free(p);
		return false;
	}
	return true;
}

/* Tunnel -> lwIP: [u16 LE len][packet].... On the link task, in the tunnel's inbound hold (t_rx_lock): the owner is
 * checked before each packet's input (mgtun_batch_walk), so an owner change waits for at most the packet in flight,
 * and none of the former owner's goes in once the generation has moved. */
static void t_packet(void *ctx, const uint8_t *data, size_t len)
{
	(void)ctx;
	mgtun_walk_t w;
	mgtun_batch_walk(data, len, s_vm, rx_owner_ok, rx_input, NULL, &w);
	s_rx_pkts += w.delivered;
	s_rx_bytes += w.bytes;
	s_rx_dropped += w.dropped;
	if (w.malformed) {
		BK_LOGW(TAG, "rx malformed batch: stopped at %u of %u\r\n", (unsigned)w.at, (unsigned)len);
	}
}

/* ---- lwIP -> tunnel ---- */

/* The writer: batches queued packets into one tunnel batch, packed straight into a tunnel pool buffer. With no
 * free batch buffer (the session is behind, or the tunnel is down) packets are dropped and counted; TCP backs off. */
static void tx_task(void *arg)
{
	(void)arg;
	for (;;) {
		tx_item_t *item = NULL;
		if (rtos_pop_from_queue(&s_tx_q, &item, BEKEN_WAIT_FOREVER) != BK_OK || !item) {
			continue;
		}
		size_t cap = 0;
		uint8_t *batch = mgtun_acquire(&s_tun, &cap);
		if (cap > BATCH_MAX_BYTES) {
			cap = BATCH_MAX_BYTES;
		}
		size_t blen = 0;
		int count = 0;
		uint32_t start = rtos_get_time();
		uint32_t gen = cur_gen();
		while (item) {
			uint16_t plen = item->len;
			if (!batch || item->gen != gen) {
				s_tx_dropped++;   /* no room, or queued for a former owner */
			} else if (plen > 0 && blen + 2 + plen <= cap) {
				batch[blen++] = (uint8_t)plen;
				batch[blen++] = (uint8_t)(plen >> 8);
				memcpy(batch + blen, item->buf, plen);
				blen += plen;
				count++;
			}
			rtos_push_to_queue(&s_free_q, &item, 0);
			item = NULL;
			if (!batch || count >= BATCH_MAX_PACKETS || blen > cap - TX_SLOT_SIZE - 2) {
				break;
			}
			uint32_t age = rtos_get_time() - start;
			uint32_t wait = age >= BATCH_FLUSH_MS ? 0 : BATCH_FLUSH_MS - age;
			if (rtos_pop_from_queue(&s_tx_q, &item, wait) != BK_OK) {
				item = NULL;
			}
		}
		if (batch) {
			if (blen) {
				if (!mgtun_commit(&s_tun, batch, blen, gen)) {
					s_tx_dropped += (uint32_t)count;
				}
			} else {
				mgtun_abort(&s_tun, batch);
			}
		}
	}
}

/* lwIP's IPv4 output (the TCP/IP thread): one copy into a PSRAM slot, queued for the writer. */
static err_t tunnel_output(struct netif *netif, struct pbuf *p, const ip4_addr_t *ipaddr)
{
	(void)netif;
	(void)ipaddr;
	tx_item_t *item = NULL;
	if (p->tot_len > TUNNEL_MTU) {
		s_tx_dropped++;
		return ERR_BUF;
	}
	if (rtos_pop_from_queue(&s_free_q, &item, 0) != BK_OK || !item) {
		s_tx_dropped++;   /* the writer is behind: lwIP backs off */
		return ERR_IF;
	}
	if (pbuf_copy_partial(p, item->buf, p->tot_len, 0) != p->tot_len) {
		rtos_push_to_queue(&s_free_q, &item, 0);
		s_tx_dropped++;
		return ERR_BUF;
	}
	item->len = p->tot_len;
	item->gen = cur_gen();
	if (!mgtun_flows_reply_ok(&s_flows, item->gen, item->buf, item->len, s_own)) {
		rtos_push_to_queue(&s_free_q, &item, 0);
		s_tx_dropped++;   /* a reply on a flow the VM didn't open for this owner (a former owner's mapping) */
		return ERR_OK;
	}
	if (rtos_push_to_queue(&s_tx_q, &item, 0) != BK_OK) {
		rtos_push_to_queue(&s_free_q, &item, 0);
		s_tx_dropped++;
		return ERR_IF;
	}
	s_tx_pkts++;
	s_tx_bytes += p->tot_len;
	return ERR_OK;
}

static err_t netif_init_cb(struct netif *netif)
{
	netif->name[0] = 't';
	netif->name[1] = 'n';
	netif->mtu = TUNNEL_MTU;
	netif->flags = 0;   /* link down until the tunnel's stream opens */
	netif->output = tunnel_output;
	netif->linkoutput = NULL;
	return ERR_OK;
}

mgtun_t *mg_wifi_tunnel(void)
{
	return s_started ? &s_tun : NULL;
}

/* One-time bring-up, at the first session (a failed step is kept and retried next time). */
mgtun_t *mg_wifi_tunnel_ensure(void)
{
	if (s_started) {
		return &s_tun;
	}
	const mg_wifi_ops_t *ops = mgw_ops();
	if (ops && ops->safe && ops->safe()) {
		return NULL;   /* no tunnel in SAFE mode */
	}
	if ((!s_mtx && rtos_init_mutex(&s_mtx) != BK_OK) || (!s_rx_mtx && rtos_init_mutex(&s_rx_mtx) != BK_OK)) {
		return NULL;
	}
	static uint8_t *slots;
	if (!slots) {
		slots = psram_malloc(MGTUN_SLOTS * MGTUN_MAX_BATCH);
		if (!slots) {
			BK_LOGE(TAG, "no memory for the tunnel's batch pool\r\n");
			return NULL;
		}
		mgtun_ops_t tops = {NULL,    t_lock,  t_unlock,    t_now,     t_packet,
				    t_link,  t_log,   t_owner_gen, t_rx_lock, t_rx_unlock};
		mgtun_init(&s_tun, &tops, slots);
		s_tun_ready = true;
	}
	if (!s_tx_q && rtos_init_queue(&s_tx_q, "tun_tx", sizeof(tx_item_t *), TX_QUEUE_DEPTH) != BK_OK) {
		s_tx_q = NULL;
		return NULL;
	}
	if (!s_free_q && rtos_init_queue(&s_free_q, "tun_free", sizeof(tx_item_t *), TX_QUEUE_DEPTH) != BK_OK) {
		s_free_q = NULL;
		return NULL;
	}
	for (int i = 0; i < TX_QUEUE_DEPTH; i++) {
		if (s_items[i].buf) {
			continue;
		}
		s_items[i].buf = psram_malloc(TX_SLOT_SIZE);
		if (!s_items[i].buf) {
			BK_LOGE(TAG, "tx slot %d: no memory\r\n", i);
			return NULL;
		}
		tx_item_t *p = &s_items[i];
		rtos_push_to_queue(&s_free_q, &p, 0);
	}
	if (!s_tx_task && rtos_create_thread(&s_tx_task, BEKEN_APPLICATION_PRIORITY, "tun_tx", tx_task, TX_TASK_STACK, NULL) != BK_OK) {
		s_tx_task = NULL;
		BK_LOGE(TAG, "no memory for the writer task\r\n");
		return NULL;
	}
	ip4_addr_t ip, mask, gw;
	ip4addr_aton(TUNNEL_IP, &ip);
	ip4addr_aton(TUNNEL_NETMASK, &mask);
	ip4addr_aton(TUNNEL_GATEWAY, &gw);
	s_vm = ip4_addr_get_u32(&gw);
	s_own = ip4_addr_get_u32(&ip);
	err_t err = netifapi_netif_add(&s_netif, &ip, &mask, &gw, NULL, netif_init_cb, tcpip_input);
	if (err != ERR_OK) {
		BK_LOGE(TAG, "netif_add failed (%d)\r\n", err);
		return NULL;
	}
	netifapi_netif_set_up(&s_netif);
	/* NAPT on this (inside) netif: what comes in here leaves translated through the station. Under the core lock:
	 * ip_napt_init publishes its sizes before it allocates the tables (tunnel_netif.c's crash note). */
	LOCK_TCPIP_CORE();
	ip_napt_enable_no(s_netif.num, 1);
	int napt = s_netif.napt;
	UNLOCK_TCPIP_CORE();
	s_started = true;
	BK_LOGI(TAG, "tunnel netif up: ip %s, mtu %d, index %u, NAPT %s\r\n", TUNNEL_IP, TUNNEL_MTU, (unsigned)s_netif.num,
		napt ? "on" : "FAILED");
	return &s_tun;
}

bool mg_wifi_tunnel_may_forward(uint32_t *gen)
{
	*gen = cur_gen();
	return s_open_gen == *gen;
}

void mg_wifi_tunnel_flow_opened(uint32_t gen, int flow)
{
	mgtun_flows_add(&s_flows, gen, flow);
}

void mg_wifi_tunnel_status(mg_wifi_tunnel_t *out)
{
	memset(out, 0, sizeof(*out));
	out->started = s_started;
	if (!s_started) {
		return;
	}
	out->connected = mgtun_connected(&s_tun);
	out->opens = s_tun.opens;
	out->downs = s_tun.downs;
	out->batches_in = s_tun.batches_in;
	out->batches_out = s_tun.batches_out;
	out->pings = s_tun.pings;
	out->pongs = s_tun.pongs;
	out->timeouts = s_tun.timeouts;
	out->rx_pkts = s_rx_pkts;
	out->rx_bytes = s_rx_bytes;
	out->tx_pkts = s_tx_pkts;
	out->tx_bytes = s_tx_bytes;
	out->tx_dropped = s_tx_dropped + s_tun.drops;
	out->rx_dropped = s_rx_dropped + s_tun.drops_in;
}

void mg_wifi_owner_changed(void)
{
	if (s_tun_ready) {
		mgtun_owner_changed(&s_tun);
	}
}

#else

void mg_wifi_owner_changed(void)
{
}

mgtun_t *mg_wifi_tunnel_ensure(void)
{
	return NULL;
}

bool mg_wifi_tunnel_may_forward(uint32_t *gen)
{
	*gen = 0;
	return true;
}

void mg_wifi_tunnel_flow_opened(uint32_t gen, int flow)
{
	(void)gen;
	(void)flow;
}

void mg_wifi_tunnel_status(mg_wifi_tunnel_t *out)
{
	memset(out, 0, sizeof(*out));
}

#endif
