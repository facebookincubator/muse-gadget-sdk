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
 * device.discover on the AI Toy: the ESP32 Home Link's esp32/main/net_discovery.c, built in place
 * (cmake/mg_paths.cmake) over the station's lwIP (UDP sockets, IGMP for mDNS, ARP through etharp under the core
 * lock) and the compat layer (components/muse_gadget/compat: esp_netif is the station's netif). It runs while the
 * gadget's Wi-Fi is up (components/mg_wifi) and answers its no_network result otherwise. One discovery at a time, on
 * its own task. Only with CONFIG_MG_HOME_TUNNEL, as the ESP32's HOMEHUB_TUNNEL.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "lwip/inet.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"

#include "esp_netif.h"
#include "lc_bk.h"
#include "lc_cmds.h"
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

/* ---- what the ESP32 Home Link's net_discovery.c (built here, esp32/main) asks of wifi_mgr.h ---- */

cJSON *net_discovery_run(cJSON *params);   /* esp32/main/net_discovery.h */

esp_netif_t *wifi_mgr_get_netif(void)
{
	return net_get_sta_handle();
}

bool wifi_mgr_is_connected(void)
{
	return lc_net_up(NULL, NULL, NULL);
}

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
	BK_LOGI(TAG, "starting network discovery%s\r\n", lc_net_up(NULL, NULL, NULL) ? "" : ": no network");
	cJSON *r = net_discovery_run(params);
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
