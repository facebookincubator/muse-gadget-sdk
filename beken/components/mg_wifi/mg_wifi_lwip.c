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
 * Where lwIP's buffers live on the AP, and how its frames reach the Wi-Fi driver.
 *
 * CONFIG_AIT1_LWIP_RX_PSRAM: lwIP's receive-side allocations (MEM_TYPE_RX: the AP's copy of every frame the CP hands
 * up, and what TCP holds of them) come from PSRAM, so receiving takes none of the SRAM heap the CP's MAC sends from;
 * what lwIP sends (MEM_TYPE_TX) stays in SRAM. lwIP's mem.c calls mem_clib_malloc() inside mem_malloc_trx(size,
 * type); include/mg_lwip_mem.h, forced into lwIP's sources, makes that mg_lwip_malloc(n, type). The CP's MAC can't
 * read the AP's PSRAM, so a received buffer sent out again (a forward through the tunnel's NAPT) is copied to SRAM
 * on its way to the driver.
 *
 * CONFIG_AIT1_LWIP_CORE_INPUT: lwIP's input runs on the driver task, so that task also sends (a TCP ACK, a reply).
 * The driver's own entry would post such a frame to the driver task's queue, which, full, it would wait on itself;
 * a frame sent from the driver task is queued for the CP right there instead, as the task does with its messages.
 *
 * lwIP's input hook is mg_wifi_lwip_hook.c's. With CONFIG_IP_NAPT, NAPT's forward, wrapped at link time
 * (--wrap=ip_napt_forward): a packet from the tunnel goes out only while the tunnel's stream is the current owner's,
 * and the flow it makes is that owner's (mg_wifi_tunnel.c).
 */
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "lwip/mem.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"

#include "mg_tunnel_core.h"
#include "mg_wifi_priv.h"

#include "FreeRTOS.h"
#include "task.h"
#include "wdrv_main.h"
#include "wdrv_tx.h"

#if CONFIG_AIT1_LWIP_CORE_INPUT
/* One set of lwIP options for the whole build (CMakeLists.txt): a unit outside lwIP's library, as this one is, that
 * saw another would lay out lwIP's pools and statistics differently from lwIP itself. */
_Static_assert(LWIP_TCPIP_CORE_LOCKING_INPUT, "LWIP_TCPIP_CORE_LOCKING_INPUT is set for lwIP's own sources only");
#endif

#define TAG "mg.lwip"

void *mg_lwip_malloc(size_t n, uint8_t type)
{
#if CONFIG_AIT1_LWIP_RX_PSRAM
	return type == MEM_TYPE_RX ? psram_malloc(n) : os_malloc(n);
#else
	(void)type;
	return os_malloc(n);
#endif
}

void mg_lwip_free(void *p)
{
	os_free(p);   /* frees either heap */
}

#if IP_NAPT
struct ip_hdr;
err_t __real_ip_napt_forward(struct pbuf *p, struct ip_hdr *iphdr, struct netif *inp, struct netif *outp);
err_t __wrap_ip_napt_forward(struct pbuf *p, struct ip_hdr *iphdr, struct netif *inp, struct netif *outp);

/* NAPT's forward (ip4_forward, under the core lock): for a packet from the netif NAPT hides (the tunnel), a former
 * owner's VM gets nothing out (ERR_RTE: ip4_forward drops it, as NAPT drops an unknown flow's), and a flow NAPT makes
 * or re-points for the current one is recorded as that owner's, read before NAPT rewrites the packet. */
err_t __wrap_ip_napt_forward(struct pbuf *p, struct ip_hdr *iphdr, struct netif *inp, struct netif *outp)
{
	if (!inp || !inp->napt) {
		return __real_ip_napt_forward(p, iphdr, inp, outp);
	}
	uint32_t gen;
	if (!mg_wifi_tunnel_may_forward(&gen)) {
		return ERR_RTE;
	}
	int flow = mgtun_flow_opened((const uint8_t *)p->payload, p->len);
	err_t rc = __real_ip_napt_forward(p, iphdr, inp, outp);
	if (rc == ERR_OK && flow != MGTUN_FLOW_NONE) {
		mg_wifi_tunnel_flow_opened(gen, flow);
	}
	return rc;
}
#endif

#if CONFIG_AIT1_LWIP_RX_PSRAM || CONFIG_AIT1_LWIP_CORE_INPUT

/* The driver's header (struct cpdu_t: next pointer, then length:16, type:4 dst:4, need_free:1 ...) after struct pbuf;
 * need_free marks a received frame's CP buffer going back to the CP. */
static inline bool cpdu_need_free(const void *cpdu)
{
	return ((const uint8_t *)cpdu)[sizeof(void *) + 3] & 1;
}

int __real_wdrv_txdata_sender(struct pbuf *p, uint32_t vif_idx);

static int send_to_cp(struct pbuf *p, uint32_t vif_idx)
{
	if (xTaskGetCurrentTaskHandle() != (TaskHandle_t)wdrv_env.handle) {
		return __real_wdrv_txdata_sender(p, vif_idx);
	}
	struct cpdu_t *cpdu = (struct cpdu_t *)(p + 1);
	cpdu->co_hdr.vif_idx = vif_idx;
	cpdu->co_hdr.type = TX_MSDU_DATA;
	cpdu->next = NULL;
	WDRV_STATS_INC(wdrv_tx_cnt, 1);
	WDRV_STATS_INC(tx_alloc_num, 1);
	pbuf_ref(p);
	wdrv_txdata_pre_process(TX_MSDU_DATA, cpdu, 0);
	return 0;
}

#if CONFIG_AIT1_LWIP_RX_PSRAM
static bool chain_in_psram(const struct pbuf *p)
{
	for (; p; p = p->next) {
		uintptr_t a = (uintptr_t)p, b = (uintptr_t)p->payload;
		if ((a >= 0x60000000u && a < 0x70000000u) || (b >= 0x60000000u && b < 0x70000000u)) {
			return true;
		}
	}
	return false;
}
#endif

int __wrap_wdrv_txdata_sender(struct pbuf *p, uint32_t vif_idx)
{
	if (cpdu_need_free(p + 1)) {
		return __real_wdrv_txdata_sender(p, vif_idx);   /* a received frame's CP buffer going back */
	}
#if CONFIG_AIT1_LWIP_RX_PSRAM
	if (chain_in_psram(p)) {
		struct pbuf *q = pbuf_clone(PBUF_RAW_TX, PBUF_RAM, p);   /* PBUF_RAM: a send-side (SRAM) allocation */
		if (!q) {
			return -1;
		}
		/* the driver's header (next pointer and common header) right after struct pbuf */
		memcpy((void *)(q + 1), (const void *)(p + 1), 2 * sizeof(uint32_t));
		int rc = send_to_cp(q, vif_idx);   /* the driver path takes its own reference */
		pbuf_free(q);
		return rc;
	}
#endif
	return send_to_cp(p, vif_idx);
}

#endif
