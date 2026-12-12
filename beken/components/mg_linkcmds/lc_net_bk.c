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
 * device.discover on the AI Toy (lc_disc.h) over the station's lwIP: UDP sockets, IGMP for mDNS, ARP through
 * etharp under the core lock. It runs while the gadget's Wi-Fi is up (components/mg_wifi) and answers the
 * ESP32 Home Link's no_network result otherwise. One discovery at a time, on its own task. Only with
 * CONFIG_MG_HOME_TUNNEL, as the ESP32's HOMEHUB_TUNNEL.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "lwip/etharp.h"
#include "lwip/inet.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "lwip/sockets.h"
#include "lwip/tcpip.h"

#include "lc_bk.h"
#include "lc_cmds.h"
#include "lc_disc.h"
#include "mg_wifi.h"

#define TAG "mg.disc"

void *net_get_sta_handle(void);   /* lwip_intf_v2_1 port/net.h: the station's struct netif */

bool lc_net_up(uint32_t *ip, uint32_t *netmask, uint32_t *gw)
{
	mg_wifi_status_t st;
	mg_wifi_status(&st);
	struct netif *nif = net_get_sta_handle();
	if (st.state != MG_WIFI_UP || !nif || !netif_is_up(nif) || ip4_addr_isany_val(*netif_ip4_addr(nif))) {
		return false;
	}
	if (ip) {
		*ip = ip4_addr_get_u32(netif_ip4_addr(nif));
	}
	if (netmask) {
		*netmask = ip4_addr_get_u32(netif_ip4_netmask(nif));
	}
	if (gw) {
		*gw = ip4_addr_get_u32(netif_ip4_gw(nif));
	}
	return true;
}

#if CONFIG_MG_HOME_TUNNEL

static volatile bool s_busy;
static uint32_t s_runs, s_last_obs, s_last_ms;
static bool s_last_complete;

/* ---- lc_net_ops_t on lwIP ---- */

static int n_udp_open(void *ctx, uint16_t port, bool reuse, bool broadcast)
{
	(void)ctx;
	int fd = lwip_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (fd < 0) {
		return -1;
	}
	int on = 1;
	if (reuse) {
		lwip_setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	}
	if (broadcast) {
		lwip_setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));
	}
	if (port) {
		struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY)};
		if (lwip_bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
			lwip_close(fd);
			return -1;
		}
	}
	return fd;
}

static int n_membership(void *ctx, int fd, uint32_t group, bool join)
{
	(void)ctx;
	struct ip_mreq mr = {.imr_multiaddr.s_addr = group, .imr_interface.s_addr = htonl(INADDR_ANY)};
	return lwip_setsockopt(fd, IPPROTO_IP, join ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP, &mr, sizeof(mr)) == 0 ? 0 : -1;
}

static int n_send_to(void *ctx, int fd, const void *buf, size_t len, uint32_t ip, uint16_t port)
{
	(void)ctx;
	struct sockaddr_in d = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = ip};
	return lwip_sendto(fd, buf, len, 0, (struct sockaddr *)&d, sizeof(d));
}

static int n_recv_from(void *ctx, int fd, void *buf, size_t cap, uint32_t timeout_ms, uint32_t *from, uint16_t *port)
{
	(void)ctx;
	if (timeout_ms) {
		struct timeval tv = {.tv_sec = (long)(timeout_ms / 1000), .tv_usec = (long)(timeout_ms % 1000) * 1000};
		lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	}
	struct sockaddr_in a;
	socklen_t al = sizeof(a);
	int n = lwip_recvfrom(fd, buf, cap, timeout_ms ? 0 : MSG_DONTWAIT, (struct sockaddr *)&a, &al);
	if (n < 0) {
		return errno == EAGAIN || errno == EWOULDBLOCK ? LC_NET_TIMEOUT : -1;
	}
	*from = a.sin_addr.s_addr;
	*port = ntohs(a.sin_port);
	return n;
}

static void n_close(void *ctx, int fd)
{
	(void)ctx;
	lwip_close(fd);
}

static uint32_t n_now(void *ctx)
{
	(void)ctx;
	return rtos_get_time();
}

static void n_sleep(void *ctx, uint32_t ms)
{
	(void)ctx;
	rtos_delay_milliseconds(ms);
}

static int n_arp_request(void *ctx, uint32_t ip)
{
	(void)ctx;
	struct netif *nif = net_get_sta_handle();
	ip4_addr_t target;
	ip4_addr_set_u32(&target, ip);
	/* synchronous under the core lock: a queued callback could outlive the batch's coordinates */
	LOCK_TCPIP_CORE();
	err_t err = etharp_request(nif, &target);
	UNLOCK_TCPIP_CORE();
	return err == ERR_OK ? 0 : err == ERR_MEM ? 1 : -1;
}

static int n_arp_entry(void *ctx, int i, uint32_t *ip, uint8_t mac[6])
{
	(void)ctx;
	struct netif *want = net_get_sta_handle();
	ip4_addr_t *eip;
	struct netif *enif;
	struct eth_addr *emac;
	int ok = 0;
	LOCK_TCPIP_CORE();
	if (etharp_get_entry((size_t)i, &eip, &enif, &emac) && enif == want && eip && emac) {
		*ip = ip4_addr_get_u32(eip);
		memcpy(mac, emac->addr, 6);
		ok = 1;
	}
	UNLOCK_TCPIP_CORE();
	return ok;
}

static void n_log(void *ctx, const char *line)
{
	(void)ctx;
	BK_LOGI(TAG, "%s\r\n", line);
}

static const lc_net_ops_t s_ops = {
	.udp_open = n_udp_open,
	.membership = n_membership,
	.send_to = n_send_to,
	.recv_from = n_recv_from,
	.close = n_close,
	.now_ms = n_now,
	.sleep_ms = n_sleep,
	.arp_request = n_arp_request,
	.arp_entry = n_arp_entry,
	.arp_table_size = ARP_TABLE_SIZE,
	.log = n_log,
};

/* ---- the command ---- */

typedef struct {
	uint32_t call;
	char *params;
} job_t;

static void discover_task(beken_thread_arg_t arg)
{
	job_t *job = arg;
	uint32_t t0 = rtos_get_time();
	cJSON *params = job->params ? cJSON_Parse(job->params) : NULL;
	lc_net_info_t net;
	bool up = lc_net_up(&net.ip, &net.netmask, &net.gw);
	BK_LOGI(TAG, "starting network discovery%s\r\n", up ? "" : ": no network");
	cJSON *r = lc_disc_run(&s_ops, up ? &net : NULL, params);
	cJSON_Delete(params);
	os_free(job->params);
	cJSON *wrapper = r ? cJSON_CreateObject() : NULL;
	if (wrapper && cJSON_AddBoolToObject(wrapper, "ok", true)) {
		s_last_obs = (uint32_t)cJSON_GetArraySize(cJSON_GetObjectItem(r, "observations"));
		s_last_complete = cJSON_IsTrue(cJSON_GetObjectItem(r, "complete"));
		cJSON_AddItemToObject(wrapper, "payload", r);   /* the ESP32 Home Link's payload: the run's whole object */
	} else {
		BK_LOGW(TAG, "network discovery ran out of memory\r\n");
		cJSON_Delete(wrapper);
		cJSON_Delete(r);
		wrapper = lc_error("out_of_memory", "not enough memory for the discovery results");
	}
	s_last_ms = rtos_get_time() - t0;
	s_runs++;
	lc_answer(job->call, "device.discover", wrapper, s_last_ms);
	os_free(job);
	s_busy = false;
	rtos_delete_thread(NULL);
}

static void discover_cmd(uint32_t call, const cJSON *params, void *arg)
{
	(void)arg;
	if (s_busy) {
		mg_bk_cmd_error(call, "busy: a discovery is already running");
		return;
	}
	bool oom = false;
	job_t *job = os_zalloc(sizeof(*job));
	char *p = job ? lc_params_copy(params, &oom) : NULL;
	if (!job || oom) {
		os_free(job);
		mg_bk_cmd_error(call, "failed to allocate");
		return;
	}
	job->call = call;
	job->params = p;
	s_busy = true;
	beken_thread_t t;
	/* PSRAM stack: sockets only, no flash access */
	if (rtos_create_psram_thread(&t, BEKEN_APPLICATION_PRIORITY + 1, "lc_disc", discover_task, 8192, job) != BK_OK) {
		s_busy = false;
		os_free(job->params);
		os_free(job);
		mg_bk_cmd_error(call, "failed to start task");
	}
}

static mg_bk_cmd_t s_discover;

void lc_net_bk_start(void)
{
	s_discover = (mg_bk_cmd_t){
		.name = lc_cmd_discover.name,
		.description = lc_cmd_discover.description,
		.params = lc_cmd_discover.params,
		.timeout_ms = lc_cmd_discover.timeout_ms,
		.fn = discover_cmd,
	};
	lc_register(&s_discover);
}

#else /* !CONFIG_MG_HOME_TUNNEL: no device.discover */

void lc_net_bk_start(void)
{
}

#endif

size_t lc_net_bk_status(char *out, size_t cap)
{
	uint32_t ip, mask, gw;
	bool up = lc_net_up(&ip, &mask, &gw);
	char a[16] = "-", m[16] = "-";
	if (up) {
		ip4_addr_t x;
		ip4_addr_set_u32(&x, ip);
		snprintf(a, sizeof(a), "%s", ip4addr_ntoa(&x));
		ip4_addr_set_u32(&x, mask);
		snprintf(m, sizeof(m), "%s", ip4addr_ntoa(&x));
	}
#if CONFIG_MG_HOME_TUNNEL
	int n = snprintf(out, cap, "network %s (ip %s mask %s), discovery %s, runs %u, last %u observations in %u ms%s",
			 up ? "up" : "down", a, m, s_busy ? "running" : "idle", (unsigned)s_runs, (unsigned)s_last_obs,
			 (unsigned)s_last_ms, s_runs ? (s_last_complete ? " (complete)" : " (not complete)") : "");
#else
	int n = snprintf(out, cap, "network %s (ip %s mask %s), device.discover not in this build (CONFIG_MG_HOME_TUNNEL)",
			 up ? "up" : "down", a, m);
#endif
	return n > 0 ? (size_t)n : 0;
}

bool lc_net_console(const char *line)
{
	if (!strcmp(line, "disc?") || !strcmp(line, "disc")) {
		char s[200];
		lc_net_bk_status(s, sizeof(s));
		BK_LOGI("mg.con", "@disc %s\r\n", s);
		return true;
	}
	return false;
}
