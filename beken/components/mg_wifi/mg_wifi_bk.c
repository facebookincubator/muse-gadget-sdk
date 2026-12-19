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
 * The gadget's Wi-Fi on Armino (mg_wifi.h). The CP runs the radio and the supplicant; this AP side drives them
 * through the SDK's Wi-Fi API (bk_wifi_*, mailbox calls to the CP) and hears back through its events.
 *
 * One attempt = configure the network and start the station; the supplicant tries a couple of scans, then reports
 * the outcome (connected and an address, or a disconnect with a reason). Every retry, and every drop after a link
 * was up, goes through mgw_backoff_ms(): 1, 2, 4 ... 60 s. A background retry waits while a voice turn streams.
 *
 * A saved network's kind (MGW_AUTH_*) is pinned at every join, as the ESP32's threshold is: a PSK network joins only
 * an access point with WPA2-Personal or better, an SAE one only WPA3 (its transition mode too), never open, WEP or
 * WPA; a network with a password and no kind is PSK (mgw_auth_floor). The join is held to it before it starts, in the
 * station config's security, which tools/sdk_wifi_sae_only.patch makes the CP honor: SAE alone with protected
 * management frames required for SAE, WPA2-Personal or better (PSK, PSK-SHA256 or SAE on RSN, never open or WEP) for
 * PSK; an open network's security stays unset. The check is also on the link as it comes up (and on the access points
 * a move to a stronger one picks): a weaker one is left as a failed attempt. A setup join without a kind takes one
 * from the saved network or the scans (mgw_kind_for, after a scan), and the setup's commit saves that kind. A PSK
 * network whose name the scans heard only as WPA3 rises to SAE: its join is held to SAE alone, and once that join is
 * up it is saved as SAE (mgw_rise_to_sae); a held join that doesn't take joins as PSK next.
 *
 * A re-setup's network is on trial (mgw_trial_begin, protocols/README.md): kept once Muse answers over it (an HTTP
 * status from the Muse API over a link to it, mg_wifi_muse_answered), else after 2 minutes on it since the gadget
 * started, or a 6th join of it (counted in the record across restarts), the networks saved before it come back.
 *
 * SDK notes: the fast-connect info (BSSID, PSK) stays in the CP's RAM (is_not_support_auto_fci): left on, the CP
 * writes it to easyflash at every new link. bk_wifi_sta_stop() on the AP removes the station's lwIP netif and
 * nothing in the SDK adds it back, so a restart adds it again (host_wlan_add_netif).
 */
#include <stdio.h>
#include <string.h>

#include <components/event.h>
#include <components/log.h>
#include <components/netif.h>
#include <modules/wifi.h>
#include <modules/wifi_types.h>
#include <os/mem.h>
#include <os/os.h>

#include "mg_wifi.h"
#include "mg_wifi_priv.h"

#define TAG "mg.wifi"

#define TASK_STACK 4096
#define QUEUE_LEN 16
#define ATTEMPT_MS 30000        /* no outcome by then: a failed attempt (the SDK's DHCP timeout is 20 s) */
#define TRIAL_MS 60000          /* a setup join's whole budget (the phone's window is 120 s) */
#define TRIAL_TRIES 3
#define BUSY_DEFER_MS 5000
#define IGNORE_LOCAL_MS 2000    /* the disconnect our own restart causes */
#define RSSI_EVERY_MS 10000
#define SCAN_MS 8000
#define SCAN_MAX_APS 48

int host_wlan_add_netif(uint8_t *mac);   /* lwip_intf_v2_1 port/net.h */
bool wifi_sta_is_started(void);          /* bk_wifi wifi_api.c */

enum {
	M_WAKE = 1,       /* Link setup's request (s_req) or the saved networks (s_stored) changed */
	M_SCAN,           /* a = token, or -1 */
	M_CONNECTED,
	M_DISCONNECTED,   /* a = reason, b = local */
	M_GOT_IP,
	M_DHCP_TIMEOUT,
	M_SCAN_DONE,
	M_ANSWER,         /* a = the link a Muse answer came over (mg_wifi_muse_answered) */
};

typedef struct {
	uint8_t type;
	uint8_t b;
	uint8_t attempt;   /* the radio attempt an SDK event was posted under (s_attempt) */
	uint8_t pad;
	int32_t a;
} msg_t;

typedef struct {
	char ssid[MGW_SSID_MAX + 1];
	char pass[MGW_PASS_MAX + 1];
	int auth;   /* MGW_AUTH_* */
} net_t;

static const mg_wifi_ops_t *s_ops;
static beken_mutex_t s_mtx;
static beken_queue_t s_q;
static beken_thread_t s_task;
static volatile bool s_started;

/* under s_mtx */
static mgw_store_t s_store;
#ifndef MG_PSRAM_BSS
#define MG_PSRAM_BSS
#endif
static mgw_rec_t s_rec MG_PSRAM_BSS;   /* PSRAM: the SRAM heap is what Wi-Fi sends from */
static mgw_rec_t s_undo MG_PSRAM_BSS;  /* the record the last mg_wifi_save replaced */
static uint32_t s_undo_seq;            /* the store's seq that save wrote (0: nothing to take back) */
static mg_wifi_status_t s_st;
static int8_t s_cand;            /* the saved network being joined (0: the first) */
/* Link setup's latest request: its callers only write it, the task takes it every round (M_WAKE, else within a
 * second), so a full queue loses none, and a request the task hasn't taken yet is replaced by a later one. */
enum { REQ_NONE = 0, REQ_JOIN, REQ_END };
static uint8_t s_req, s_req_token;
/* The saved networks changed (a join from the console, a forget): the task retargets at its next round, whether or not
 * its wake-up found room in the queue. Under s_mtx. */
static bool s_stored;
static bool s_count_owed;        /* the saved networks' count changed (a forget): the task refreshes the status */
static bool s_req_adopt;
static net_t s_req_net;

/* the task's own: the join across the saved networks (app.c join_saved_networks) */
static bool s_tried[MGW_KNOWN_MAX];   /* this round */
#define SCAN_JOIN (-3)                /* s_scan_token: a scan for the join */
#define SCAN_STALE (-4)               /* ...that the join no longer waits for (retargeted meanwhile) */
#define SCAN_NODE (-5)                /* ...a look for a stronger access point of the network we're on */
#define SCAN_KIND (-6)                /* ...what's under a setup network's name, for its kind */
/* The strongest access point of a network, as the ESP32 joins it (WIFI_CONNECT_AP_BY_SIGNAL): Beken's supplicant
 * joins by name and takes whichever access point it sees first, which in a mesh is often a far one. Some seconds
 * after a join by name the task scans; an access point of the same network >= NODE_MARGIN_DB stronger becomes the
 * one the radio joins (wifi_sta_config_t.bssid with CONFIG_BSSID_CONNECT on the CP), until a join to it fails or
 * the network changes. */
#define NODE_CHECK_MS 6000
#define NODE_MARGIN_DB 10
static bool s_node_lock;
static uint8_t s_node_bssid[6], s_node_chan;
static char s_node_ssid[MGW_SSID_MAX + 1];
static uint32_t s_node_check_at;      /* 0: none due */
static mgw_heard_t s_heard MG_PSRAM_BSS;   /* every access point's kind, by name, across scans (under s_mtx) */
static uint32_t s_seen[SCAN_MAX_APS]; /* the last scan's names (CRC-32), for "hidden" */
static int s_seen_n;
static uint32_t s_seen_at;
#define SEEN_FRESH_MS (10u * 60u * 1000u)

/* the task's own */
static bool s_sta_on;            /* the station is started with s_radio */
static bool s_drain_owed;        /* a stop's event barrier didn't reach the event task: its attempt number stays */
static net_t s_radio;            /* the network configured into the radio */
static volatile uint8_t s_attempt;   /* each radio start and stop: an SDK event posted under an earlier one is stale */
static net_t s_kind_net;         /* a setup join without a kind, waiting for a scan to give it one */
static uint8_t s_kind_token;
static bool s_kind_on;
static net_t s_setup_net MG_PSRAM_BSS;   /* the last setup join with the kind it took, for its commit (under s_mtx) */
static bool s_rising;            /* this attempt joins a PSK network held to WPA3 (mgw_rise_to_sae) */
static uint32_t s_rise_skip;     /* a name (CRC-32 | 1) whose WPA3 hold didn't take: joined as PSK this boot */
static uint32_t s_link = 1;      /* each link up, and each trial begun (under s_mtx): what a Muse answer came over */
static mgw_trial_rt_t s_trt, s_trt_prev;   /* a re-setup's trial at run time (mgw_trial_rt_*: the task's) */
static bool s_trial_paused;                /* the trial's link awaits a readable setup state before timing */
static uint32_t s_earned_gen;  /* a keep the trial of this number earned while a setup join ran (a Muse answer over
				* one of its links); applied once no setup join runs (trial_settle) */
static uint32_t s_rec_gen;       /* s_rec's trial, numbered (under s_mtx; 0: none), and s_undo's */
static uint32_t s_undo_gen, s_gen_next;
/* A commit's trial owed its adoption (under s_mtx; 0: none): taken at the next end of a setup join, whatever that
 * end says (a later session's end can replace the commit's own in Link setup's request slot). */
static uint32_t s_adopt_gen;
static net_t s_trial;            /* the setup join being tried, and its token */
static uint8_t s_trial_token;
static bool s_trial_on, s_trial_told;
static uint32_t s_trial_until, s_trial_tries;
static int s_trial_reason;       /* its last attempt's disconnect reason */
static uint32_t s_attempt_until, s_next_at, s_up_at, s_ignore_local_until, s_rssi_at;
static bool s_deferred;          /* a retry is waiting for a voice turn (logged once) */
static int s_scan_token = -2;    /* -2 none */
static uint32_t s_scan_until;
static uint8_t s_mac[6];

static uint32_t now_ms(void)
{
	return rtos_get_time();
}

static bool after(uint32_t t, uint32_t now)
{
	return (int32_t)(now - t) >= 0;
}

static void copy(char *dst, size_t cap, const char *src)
{
	size_t n = src ? strlen(src) : 0;
	if (n >= cap) {
		n = cap - 1;
	}
	memcpy(dst, src ? src : "", n);
	dst[n] = 0;
}

static void wipe(void *p, size_t n)
{
	volatile uint8_t *v = p;
	while (n--) {
		*v++ = 0;
	}
}

static bool post(uint8_t type, int32_t a, uint8_t b)
{
	msg_t m = {.type = type, .a = a, .b = b, .attempt = s_attempt};
	if (!s_q || rtos_push_to_queue(&s_q, &m, 0) != BK_OK) {
		BK_LOGW(TAG, "queue full: event %u dropped\r\n", type);
		return false;
	}
	return true;
}

const char *mg_wifi_state_name(mg_wifi_state_t st)
{
	static const char *const n[] = {"off", "no network", "joining", "waiting", "up"};
	return (unsigned)st < sizeof(n) / sizeof(n[0]) ? n[st] : "?";
}

/* ---- status ---- */

static void set_state(mg_wifi_state_t st)
{
	mg_wifi_status_t copy_st;
	rtos_lock_mutex(&s_mtx);
	bool changed = s_st.state != st;
	if (changed && st != MG_WIFI_UP) {
		mgw_trial_rt_down(&s_trt, now_ms());   /* off the network on trial: its time so far */
		s_trial_paused = false;
	}
	s_st.state = st;
	s_st.trial = s_trial_on;
	s_st.stored = (s_rec.flags & MGW_F_NETWORK) != 0;
	s_st.known = (uint8_t)mgw_known_count(&s_rec);
	s_st.endpoints = s_rec.noise_host[0] || s_rec.api_url_v2[0];
	copy(s_st.ssid, sizeof(s_st.ssid), s_radio.ssid);
	if (st != MG_WIFI_UP) {
		s_st.rssi = 0;
		s_st.ip[0] = s_st.gw[0] = s_st.dns[0] = 0;
	}
	copy_st = s_st;
	rtos_unlock_mutex(&s_mtx);
	if (changed && s_ops->changed) {
		s_ops->changed(&copy_st);
	}
}

static void refresh_link(void)
{
	wifi_link_status_t ls;
	netif_ip4_config_t ip;
	memset(&ls, 0, sizeof(ls));
	memset(&ip, 0, sizeof(ip));
	bool have_ls = bk_wifi_sta_get_link_status(&ls) == BK_OK;
	wipe(ls.password, sizeof(ls.password));
	bool have_ip = bk_netif_get_ip4_config(NETIF_IF_STA, &ip) == BK_OK;
	rtos_lock_mutex(&s_mtx);
	if (have_ls) {
		s_st.rssi = ls.rssi;
		s_st.channel = ls.channel;
	}
	if (have_ip) {
		copy(s_st.ip, sizeof(s_st.ip), ip.ip);
		copy(s_st.gw, sizeof(s_st.gw), ip.gateway);
		copy(s_st.dns, sizeof(s_st.dns), ip.dns);
	}
	rtos_unlock_mutex(&s_mtx);
}

void mg_wifi_status(mg_wifi_status_t *out)
{
	if (!s_mtx) {
		memset(out, 0, sizeof(*out));
		return;
	}
	rtos_lock_mutex(&s_mtx);
	*out = s_st;
	uint32_t now = now_ms();
	out->up_ms = s_st.state == MG_WIFI_UP ? now - s_up_at : 0;
	out->next_ms = s_st.state == MG_WIFI_WAITING && !after(s_next_at, now) ? s_next_at - now : 0;
	rtos_unlock_mutex(&s_mtx);
}

/* The servers the gadget sends its account and VM credentials to: only the ones the Muse app sends, exactly (the
 * ESP32's muse_server_hosts.h, the same as Link setup takes); empty means the default. */
static bool api_allowed(const char *url)
{
	return !url || !url[0] || !strcmp(url, MGW_DEFAULT_API_URL) || !strcmp(url, "https://hatch-api.meta.ai");
}

static bool noise_allowed(const char *host)
{
	return !host || !host[0] || !strcmp(host, MGW_DEFAULT_NOISE_HOST);
}

void mg_wifi_endpoints(char *noise_host, size_t nh_cap, char *api_url_v2, size_t api_cap)
{
	static const mgw_rec_t none;
	const mgw_rec_t *r = s_mtx ? &s_rec : &none;
	if (s_mtx) {
		rtos_lock_mutex(&s_mtx);
	}
	if (noise_host) {
		copy(noise_host, nh_cap, r->noise_host[0] && noise_allowed(r->noise_host) ? r->noise_host : MGW_DEFAULT_NOISE_HOST);
	}
	if (api_url_v2) {
		copy(api_url_v2, api_cap, r->api_url_v2[0] && api_allowed(r->api_url_v2) ? r->api_url_v2 : MGW_DEFAULT_API_URL);
	}
	if (s_mtx) {
		rtos_unlock_mutex(&s_mtx);
	}
}

bool mgw_preferred_vm(char *out, size_t cap)
{
	bool have = false;
	if (s_mtx) {
		rtos_lock_mutex(&s_mtx);
		have = s_rec.preferred_vm[0] != 0;
		copy(out, cap, s_rec.preferred_vm);
		rtos_unlock_mutex(&s_mtx);
	} else {
		copy(out, cap, "");
	}
	return have;
}

bool mg_wifi_setup_node_id(char *out, size_t cap)
{
	bool have = false;
	if (s_mtx) {
		rtos_lock_mutex(&s_mtx);
		have = s_rec.node_id[0] != 0;
		copy(out, cap, s_rec.node_id);
		rtos_unlock_mutex(&s_mtx);
	} else {
		copy(out, cap, "");
	}
	return have;
}

bool mg_wifi_started(void)
{
	return s_started;
}

const mg_wifi_ops_t *mgw_ops(void)
{
	return s_ops;
}

/* ---- the radio ---- */

static bk_err_t on_wifi_event(void *arg, event_module_t m, int id, void *data);

/* Every SDK event posted before this call has reached on_wifi_event/on_netif_event (and so the queue, under the
 * attempt number it ran under) when it returns true. At the pinned SDK, bk_event_register_cb is a synchronous message
 * through the event task's own queue (bk_event/event.c: the task takes messages in order and signals the caller once
 * it took this one); the callback is registered already, so it changes nothing and the task answers
 * BK_ERR_EVENT_CB_EXIST. Any other error came before the message reached the task (no memory for it or its
 * semaphore, the queue refused it): false, nothing is known about the earlier events. */
static bool events_drain(void)
{
	bk_err_t rc = bk_event_register_cb(EVENT_MOD_WIFI, EVENT_ID_ALL, on_wifi_event, NULL);
	return rc == BK_OK || rc == BK_ERR_EVENT_CB_EXIST;
}

/* The station stops; its attempt's events are all in before the number moves. The CP confirms the stop on the same
 * mailbox channel, after the events it sent before, and the Wi-Fi driver task posts those to the event task before
 * it takes the confirmation (bk_wifi_driver/wdrv_main.c, wdrv_rx.c), so when the CP's stop went through, a delayed
 * connect, drop or DHCP timeout of this attempt isn't counted as the next one's. The SDK's bk_wifi_sta_stop reports
 * success even when the CP's stop failed or timed out; then only link_is_ours and the local-disconnect window catch
 * a late event. A barrier that doesn't reach the event task (tried a few
 * times) leaves the number where it is, owed to the next stop: false, and no attempt starts on it. */
static bool radio_stop(void)
{
	if (s_sta_on) {
		s_ignore_local_until = now_ms() + IGNORE_LOCAL_MS;
		if (wifi_sta_is_started()) {
			bk_wifi_sta_stop();          /* removes the station's netif ... */
			host_wlan_add_netif(s_mac);  /* ... which only bk_wifi_init() would add back */
		}
		s_sta_on = false;
		s_drain_owed = true;
	}
	for (int i = 0; s_drain_owed && i < 3; i++) {
		if (events_drain()) {
			s_drain_owed = false;
			s_attempt++;
		} else {
			rtos_delay_milliseconds(10);
		}
	}
	if (s_drain_owed) {
		BK_LOGW(TAG, "the stopped station's events aren't known to be in: no new attempt yet\r\n");
	}
	return !s_drain_owed;
}

static void schedule_retry(void);

/* A PSK network's join held to WPA3 instead: the scans heard its name only as WPA3, and no such hold of it failed this
 * boot. */
static bool rise_ok(const char *ssid)
{
	rtos_lock_mutex(&s_mtx);
	uint8_t heard = mgw_heard_kinds(&s_heard, ssid);
	rtos_unlock_mutex(&s_mtx);
	return mgw_rise_to_sae(MGW_AUTH_PSK, heard) && (mgw_crc32(ssid, strlen(ssid)) | 1u) != s_rise_skip;
}

static void radio_join(const net_t *n)
{
	wifi_sta_config_t c;
	if (!radio_stop()) {
		schedule_retry();   /* a later round stops again first */
		return;
	}
	memset(&c, 0, sizeof(c));
	copy(c.ssid, sizeof(c.ssid), n->ssid);
	copy(c.password, sizeof(c.password), n->pass);
	/* The join held to the network's kind (tools/sdk_wifi_sae_only.patch): SAE alone with protected management
	 * frames required, never WPA2-PSK, for SAE; WPA2-Personal or better (WPA2 or WPA3, never WPA, WEP or open) for
	 * PSK, a password with no kind included. An open network's stays unset. The kind is checked again on the link
	 * (link_kind_ok). */
	int kind = mgw_auth_floor(n->auth, n->pass);
	s_rising = kind == MGW_AUTH_PSK && !s_trial_on && rise_ok(n->ssid);
	if (kind == MGW_AUTH_SAE || s_rising) {
		c.security = WIFI_SECURITY_WPA3_SAE;
	} else if (kind == MGW_AUTH_PSK) {
		c.security = WIFI_SECURITY_WPA3_WPA2_MIXED;
	}
	c.is_not_support_auto_fci = 1;   /* fast-connect info in RAM only (never easyflash) */
	c.auto_reconnect_count = 2;      /* a couple of tries per attempt, then the outcome is reported */
	c.disable_auto_reconnect_after_disconnect = true;   /* a drop comes back to us (backoff) */
	bool node = s_node_lock && !strcmp(s_node_ssid, n->ssid);
	if (node) {
		memcpy(c.bssid, s_node_bssid, sizeof(c.bssid));
		c.channel = s_node_chan;
	} else {
		s_node_lock = false;
	}
	if (&s_radio != n) {
		s_radio = *n;
	}
	s_attempt++;   /* events from before this start are an earlier attempt's */
	if (node) {
		BK_LOGI(TAG, "joining \"%s\"%s at its access point %02x:%02x:%02x:%02x:%02x:%02x (ch %u)\r\n", n->ssid,
			n->pass[0] ? "" : " (open)", s_node_bssid[0], s_node_bssid[1], s_node_bssid[2], s_node_bssid[3],
			s_node_bssid[4], s_node_bssid[5], (unsigned)s_node_chan);
	} else {
		BK_LOGI(TAG, "joining \"%s\"%s\r\n", n->ssid, n->pass[0] ? (s_rising ? " (held to WPA3: heard only so)" : "") : " (open)");
	}
	bk_err_t rc = bk_wifi_sta_set_config(&c);
	if (rc == BK_OK) {
		rc = bk_wifi_sta_start();
	}
	wipe(&c, sizeof(c));
	s_sta_on = true;   /* started or not, the next restart stops it first */
	s_attempt_until = now_ms() + ATTEMPT_MS;
	if (rc != BK_OK) {
		BK_LOGW(TAG, "the station didn't start (%d)\r\n", (int)rc);
		s_attempt_until = now_ms();   /* fails at the next round */
	}
	set_state(MG_WIFI_JOINING);
}

/* Whether an access point's security is what a network of this kind may join (the ESP32 wifi_mgr's threshold):
 * WPA2-Personal or better for PSK (a password with no kind too: mgw_auth_floor); WPA3 for SAE (its transition mode
 * too: the supplicant takes SAE over PSK there); OWE for OWE. Open takes any. */
static bool kind_ok(int auth, const char *pass, wifi_security_t sec)
{
	switch (mgw_auth_floor(auth, pass)) {
	case MGW_AUTH_PSK:
		return sec == WIFI_SECURITY_WPA2_TKIP || sec == WIFI_SECURITY_WPA2_AES || sec == WIFI_SECURITY_WPA2_MIXED ||
		       sec == WIFI_SECURITY_WPA3_SAE || sec == WIFI_SECURITY_WPA3_WPA2_MIXED;
	case MGW_AUTH_SAE:
		return sec == WIFI_SECURITY_WPA3_SAE || sec == WIFI_SECURITY_WPA3_WPA2_MIXED;
	case MGW_AUTH_OWE:
		return sec == WIFI_SECURITY_OWE;
	default:
		return true;
	}
}

/* An unpair is under way (mg_wifi_hold): no network is joined, saved or a setup's, whatever the record holds. Under
 * s_mtx. */
static bool s_held;

/* What the radio should be on: the setup's trial network, else the saved network being joined (the first unless
 * the join moved on to another). */
static bool target(net_t *out)
{
	bool have = false;
	rtos_lock_mutex(&s_mtx);
	bool held = s_held;
	rtos_unlock_mutex(&s_mtx);
	if (held) {
		return false;   /* an unpair is under way: no network, saved or a setup's */
	}
	if (s_trial_on) {
		*out = s_trial;
		return true;
	}
	mgw_net_t n;
	rtos_lock_mutex(&s_mtx);
	if (!mgw_known_get(&s_rec, s_cand, &n)) {
		s_cand = 0;
	}
	if (mgw_known_get(&s_rec, s_cand, &n)) {
		copy(out->ssid, sizeof(out->ssid), n.ssid);
		copy(out->pass, sizeof(out->pass), n.pass);
		out->auth = mgw_known_auth(&s_rec, s_cand);
		have = true;
	}
	wipe(&n, sizeof(n));
	rtos_unlock_mutex(&s_mtx);
	return have;
}

/* Whether the last scan (if recent) showed a name: 1 it did, 0 it didn't (a hidden network), -1 no recent scan. */
static int seen(const char *ssid)
{
	if (!s_seen_at || now_ms() - s_seen_at > SEEN_FRESH_MS) {
		return -1;
	}
	uint32_t h = mgw_crc32(ssid, strlen(ssid));
	for (int i = 0; i < s_seen_n; i++) {
		if (s_seen[i] == h) {
			return 1;
		}
	}
	return 0;
}

static bool same(const net_t *a, const net_t *b)
{
	return !strcmp(a->ssid, b->ssid) && !strcmp(a->pass, b->pass) && a->auth == b->auth;
}

/* Join the target now, or go quiet when there is none. */
static void retarget(void)
{
	net_t n;
	if (!target(&n)) {
		radio_stop();
		memset(&s_radio, 0, sizeof(s_radio));
		set_state(MG_WIFI_NO_NETWORK);
		return;
	}
	rtos_lock_mutex(&s_mtx);
	s_st.failures = 0;
	rtos_unlock_mutex(&s_mtx);
	memset(s_tried, 0, sizeof(s_tried));
	if (s_scan_token == SCAN_JOIN) {
		s_scan_token = SCAN_STALE;
	}
	radio_join(&n);
	wipe(&n, sizeof(n));
}

/* The join moves on to saved network k (this round). */
static void join_known(int k, const char *how)
{
	net_t n;
	rtos_lock_mutex(&s_mtx);
	s_cand = (int8_t)k;
	rtos_unlock_mutex(&s_mtx);
	if (!target(&n)) {
		schedule_retry();
		return;
	}
	BK_LOGI(TAG, "saved network %d of %u: \"%s\" (%s)\r\n", k + 1, (unsigned)s_st.known, n.ssid, how);
	radio_join(&n);
	wipe(&n, sizeof(n));
}

/* The round is over (every saved network the scan showed, and the hidden ones, tried): back to the first, after
 * the backoff. */
static void round_over(void)
{
	memset(s_tried, 0, sizeof(s_tried));
	rtos_lock_mutex(&s_mtx);
	s_cand = 0;
	rtos_unlock_mutex(&s_mtx);
	schedule_retry();
}

/* After a scan for the join: the strongest saved network it shows not yet tried, else a hidden one by name. */
static void join_pick(const mgw_ap_t *aps, int n)
{
	rtos_lock_mutex(&s_mtx);
	int k = mgw_known_best(&s_rec, aps, n, s_tried);
	bool by_name = false;
	if (k < 0) {
		k = mgw_known_next_hidden(&s_rec, s_tried);
		by_name = k >= 0;
	}
	rtos_unlock_mutex(&s_mtx);
	if (k < 0) {
		BK_LOGI(TAG, "no other saved network in range\r\n");
		round_over();
		return;
	}
	s_tried[k] = true;
	join_known(k, by_name ? "hidden: joined by name" : "the strongest saved network in range");
}

/* The join couldn't reach saved network s_cand: with others saved, scan for the strongest of them (or, if no
 * scan runs, the next in order); with one, the backoff. */
static void scan_start(int token);
static void join_next(void)
{
	int count = s_st.known, cand = s_cand;
	if (count <= 1) {
		schedule_retry();
		return;
	}
	s_tried[cand] = true;
	if (s_scan_token == -2) {
		scan_start(SCAN_JOIN);
		if (s_scan_token == SCAN_JOIN) {
			s_next_at = now_ms() + SCAN_MS + 2000;   /* the scan's end decides; this is only its bound */
			set_state(MG_WIFI_WAITING);
			return;
		}
	}
	for (int k = 0; k < count; k++) {
		if (!s_tried[k]) {
			s_tried[k] = true;
			join_known(k, "next in order (no scan)");
			return;
		}
	}
	round_over();
}

static void schedule_retry(void)
{
	rtos_lock_mutex(&s_mtx);
	uint32_t f = ++s_st.failures;
	rtos_unlock_mutex(&s_mtx);
	uint32_t wait = mgw_backoff_ms(f);
	s_next_at = now_ms() + wait;
	BK_LOGI(TAG, "next try in %u s\r\n", (unsigned)(wait / 1000));
	set_state(MG_WIFI_WAITING);
}

static bool wrong_password(int reason)
{
	return reason == WIFI_REASON_WRONG_PASSWORD || reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
	       reason == WIFI_REASON_IEEE_802_1X_AUTH_FAILED;
}

/* Why a setup join failed, for Link setup's wifi_failed, from the last attempt's reason (wifi_err_reason_t). */
static int setup_reason(int reason, bool out_of_time)
{
	switch (reason) {
	case WIFI_REASON_NO_AP_FOUND:
		return MG_WIFI_SETUP_NOT_FOUND;
	case WIFI_REASON_WRONG_PASSWORD:
	case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
	case WIFI_REASON_IEEE_802_1X_AUTH_FAILED:
		return MG_WIFI_SETUP_WRONG_PASSWORD;
	case WIFI_REASON_GROUP_CIPHER_NOT_VALID:
	case WIFI_REASON_PAIRWISE_CIPHER_NOT_VALID:
	case WIFI_REASON_AKMP_NOT_VALID:
	case WIFI_REASON_UNSUPPORTED_RSN_IE_VERSION:
	case WIFI_REASON_INVALID_RSN_IE_CAPAB:
	case WIFI_REASON_CIPHER_SUITE_REJECTED:
	case WIFI_REASON_BAD_CIPHER_OR_AKM:
		return MG_WIFI_SETUP_UNSUPPORTED_SECURITY;
	case WIFI_REASON_DHCP_TIMEOUT:
		return MG_WIFI_SETUP_NO_IP;
	case WIFI_REASON_TIMEOUT:
		return MG_WIFI_SETUP_TIMEOUT;
	default:
		return out_of_time ? MG_WIFI_SETUP_TIMEOUT : MG_WIFI_SETUP_FAILED;
	}
}

static void trial_settle(void);

static void trial_failed(int result)
{
	uint8_t tok = s_trial_token;
	s_trial_on = false;
	wipe(&s_trial, sizeof(s_trial));
	BK_LOGI(TAG, "setup network: couldn't join (result %d)\r\n", result);
	if (s_ops->setup_result) {
		s_ops->setup_result(tok, result);
	}
	trial_settle();
	retarget();   /* back to the stored network, if any */
}

static void attempt_failed(int reason);

/* The link coming up is on an access point the network's kind allows; else it is left, as a failed attempt (an
 * unreadable link status counts as not allowed). */
static bool link_kind_ok(void)
{
	int kind = mgw_auth_floor(s_radio.auth, s_radio.pass);
	if (kind != MGW_AUTH_PSK && kind != MGW_AUTH_SAE && kind != MGW_AUTH_OWE) {
		return true;
	}
	wifi_link_status_t ls;
	memset(&ls, 0, sizeof(ls));
	bool have = bk_wifi_sta_get_link_status(&ls) == BK_OK;
	wipe(ls.password, sizeof(ls.password));
	if (have && kind_ok(s_radio.auth, s_radio.pass, ls.security)) {
		return true;
	}
	BK_LOGW(TAG, "\"%s\": the access point's security (%d) is below the network's saved kind: left\r\n", s_radio.ssid,
		have ? (int)ls.security : -1);
	radio_stop();
	rtos_lock_mutex(&s_mtx);
	s_st.last_reason = WIFI_REASON_AKMP_NOT_VALID;
	rtos_unlock_mutex(&s_mtx);
	attempt_failed(WIFI_REASON_AKMP_NOT_VALID);
	return false;
}

/* The SDK's events reach this task late, through its own event task (radio_stop drains them before the attempt
 * number moves). A link or an address counts only when the radio, asked now, is connected on the network this
 * attempt configured (and the station has an address); a drop, or a DHCP timeout once the station has its address,
 * is stale while the radio is still up on it. */
static bool link_is_ours(bool need_ip)
{
	wifi_link_status_t ls;
	memset(&ls, 0, sizeof(ls));
	bool up = bk_wifi_sta_get_link_status(&ls) == BK_OK &&
		  (ls.state == WIFI_LINKSTATE_STA_CONNECTED || ls.state == WIFI_LINKSTATE_STA_GOT_IP) &&
		  !strcmp(ls.ssid, s_radio.ssid);
	wipe(ls.password, sizeof(ls.password));
	if (up && need_ip) {
		netif_ip4_config_t ip;
		memset(&ip, 0, sizeof(ip));
		up = bk_netif_get_ip4_config(NETIF_IF_STA, &ip) == BK_OK && ip.ip[0] && strcmp(ip.ip, "0.0.0.0") != 0;
	}
	return up;
}

/* An attempt ended without a link, or the link dropped. */
static void attempt_failed(int reason)
{
	if (s_rising) {
		s_rising = false;
		s_rise_skip = mgw_crc32(s_radio.ssid, strlen(s_radio.ssid)) | 1u;
		BK_LOGI(TAG, "\"%s\": held to WPA3, it didn't join: as psk from now on\r\n", s_radio.ssid);
	}
	if (s_node_lock) {
		BK_LOGI(TAG, "the chosen access point didn't take: by name again\r\n");
		s_node_lock = false;
	}
	s_node_check_at = 0;
	if (s_trial_on) {
		s_trial_tries++;
		s_trial_reason = reason;
		bool out_of_time = after(s_trial_until, now_ms());
		if (!s_trial_told && (wrong_password(reason) || s_trial_tries >= TRIAL_TRIES || out_of_time)) {
			trial_failed(setup_reason(reason, out_of_time));
			return;
		}
		schedule_retry();
		return;
	}
	if (s_st.state == MG_WIFI_UP) {
		memset(s_tried, 0, sizeof(s_tried));   /* a drop: the same network again first (a new round) */
		schedule_retry();
		return;
	}
	join_next();
}

/* The setup join's whole budget (TRIAL_MS) is over without an outcome: one timeout, then the stored network. */
static bool trial_out_of_time(void)
{
	if (!s_trial_on || s_trial_told || !after(s_trial_until, now_ms())) {
		return false;
	}
	BK_LOGW(TAG, "setup network: no link within %u s\r\n", (unsigned)(TRIAL_MS / 1000));
	trial_failed(setup_reason(s_trial_reason, true));
	return true;
}

/* ---- a re-setup's trial ---- */

/* A decision of the trial's (mgw_trial_rt_decide) applied to the record: kept, or the networks saved before it back.
 * A save that fails is tried again a minute later. Called under owner_lock (nests outside s_mtx); returns true when a
 * revert stored and the caller should retarget once owner_lock is released. */
static bool trial_apply_locked(int d, uint32_t gen, const char *why)
{
	char ssid[MGW_SSID_MAX + 1];
	static mgw_rec_t r MG_PSRAM_BSS;
	if (d == MGW_TRIAL_NONE) {
		return false;
	}
	bool keep = d == MGW_TRIAL_KEEP;
	rtos_lock_mutex(&s_mtx);
	r = s_rec;
	bool on = r.trial && s_rec_gen == gen;   /* only the trial it was decided for, checked through the save */
	copy(ssid, sizeof(ssid), r.trial_ssid);
	int rc = 1;
	if (on && keep) {
		mgw_trial_keep(&r);
		rc = mgw_store_save(&s_store, &r);
	} else if (on) {
		/* the revert owed in flash first: a power cut before the networks are back reverts at the next boot,
		 * before any answer can keep it; the networks back clear it in the same save */
		rc = 0;
		if (!r.trial_owed) {
			r.trial_owed = 1;
			rc = mgw_store_save(&s_store, &r);
			if (rc == 0) {
				s_rec = r;
			}
		}
		if (rc == 0) {
			mgw_trial_revert(&r);
			rc = mgw_store_save(&s_store, &r);
		}
	}
	if (on && rc == 0) {
		s_rec = r;
		s_rec_gen = 0;
		s_cand = 0;
	}
	wipe(&r, sizeof(r));
	rtos_unlock_mutex(&s_mtx);
	if (!on) {
		return false;   /* its trial replaced meanwhile: its run-time state left as it is (taken back intact) */
	}
	mgw_trial_rt_done(&s_trt, d, rc == 0, now_ms());
	if (rc) {
		BK_LOGW(TAG, "setup network \"%s\": %s, but the record didn't store: again in a minute\r\n", ssid, why);
		return false;
	}
	BK_LOGI(TAG, "setup network \"%s\": %s: %s\r\n", ssid, why, keep ? "kept" : "the networks saved before it are back");
	return !keep;
}

/* The run-time state onto the record's trial (mgw_trial_rt_sync): its number (0: none), its joins and whether its
 * revert is owed. */
static uint32_t trial_sync(uint8_t *joins, bool *owed)
{
	rtos_lock_mutex(&s_mtx);
	uint32_t gen = s_rec.trial ? s_rec_gen : 0;
	if (joins) {
		*joins = s_rec.trial_joins;
		*owed = s_rec.trial_owed;
	}
	rtos_unlock_mutex(&s_mtx);
	mgw_trial_rt_sync(&s_trt, &s_trt_prev, gen, now_ms());
	return gen;
}

static void owner_lock(void)
{
	if (s_ops && s_ops->owner_lock && s_ops->owner_unlock) {
		s_ops->owner_lock();
	}
}

static void owner_unlock(void)
{
	if (s_ops && s_ops->owner_lock && s_ops->owner_unlock) {
		s_ops->owner_unlock();
	}
}

static bool setup_unknown(void)
{
	return s_ops && s_ops->setup_unknown && s_ops->setup_unknown();
}

/* Under owner_lock: apply a keep latched while a setup join ran, once none runs and setup state is readable. Returns
 * true when an owed revert stored and the caller must retarget after owner_unlock(). */
static bool trial_settle_locked(void)
{
	if (!s_earned_gen || s_trial_on || setup_unknown()) {
		return false;
	}
	uint32_t earned = s_earned_gen;
	s_earned_gen = 0;
	uint8_t joins;
	bool owed;
	uint32_t gen = trial_sync(&joins, &owed);
	if (gen && gen == earned) {
		return trial_apply_locked(mgw_trial_rt_earned(&s_trt, now_ms(), owed), gen,
					  owed ? "its revert was owed" : "Muse answered over it during a setup's join");
	}
	return false;
}

/* A keep latched while a setup join ran, once none runs: for its trial if the record holds it still (or again, a
 * re-setup taken back), as an answer over its link would (an owed revert, or a decision pending, comes first); dropped
 * if another trial committed. Called wherever a setup join stops or is replaced, before the stored network's joins
 * count, and at every trial check. */
static void trial_settle(void)
{
	if (!s_earned_gen || s_trial_on) {
		return;
	}
	owner_lock();
	bool move = trial_settle_locked();
	owner_unlock();
	if (move) {
		retarget();
	}
}

/* What the trial calls for now (answer: the link a Muse answer came over; 0: a tick or a join). Nothing while a
 * setup's own join runs (an answer over the trial's link is latched for it, trial_settle), or while the setup state
 * can't be read (neither kept nor reverted, and unreadable time doesn't count against the 2 minutes). The setup owner
 * lock is held from the fresh unknown check through any record save, and released before retargeting. */
static void trial_check(uint32_t answer)
{
	owner_lock();
	if (setup_unknown()) {
		if (s_trt.up) {
			mgw_trial_rt_down(&s_trt, now_ms());
			s_trial_paused = true;
		}
		owner_unlock();
		return;
	}
	if (s_trial_on) {
		/* an answer over one of the tracked trial's links latches its keep; any other answer changes nothing */
		if (s_trt.gen && mgw_trial_rt_has_link(&s_trt, answer)) {
			s_earned_gen = s_trt.gen;
		}
		owner_unlock();
		return;
	}
	if (s_trial_paused) {
		s_trial_paused = false;
		if (s_st.state == MG_WIFI_UP) {
			rtos_lock_mutex(&s_mtx);
			bool on_trial = s_rec.trial && !strcmp(s_radio.ssid, s_rec.trial_ssid);
			uint32_t link = s_link;
			rtos_unlock_mutex(&s_mtx);
			if (on_trial) {
				(void)trial_sync(NULL, NULL);
				mgw_trial_rt_link(&s_trt, link, true, now_ms());
			}
		}
	}
	bool move = trial_settle_locked();
	uint8_t joins;
	bool owed;
	uint32_t gen = trial_sync(&joins, &owed);
	if (gen) {
		bool retry = s_trt.pending;
		int d = mgw_trial_rt_decide(&s_trt, now_ms(), joins, owed, answer);
		move = trial_apply_locked(d, gen, retry ? "tried again"
					      : owed ? "its revert was owed"
					      : d == MGW_TRIAL_KEEP ? "Muse answered over it"
					      : joins > MGW_TRIAL_JOINS ? "more than 5 joins without a Muse answer"
									: "2 minutes on it without a Muse answer") ||
		       move;
	}
	owner_unlock();
	if (move) {
		retarget();
	}
}

/* Whether the link coming up was held to WPA3 (a rising PSK network's: the link's own security says so). */
static bool link_is_wpa3(void)
{
	wifi_link_status_t ls;
	memset(&ls, 0, sizeof(ls));
	bool have = bk_wifi_sta_get_link_status(&ls) == BK_OK;
	wipe(ls.password, sizeof(ls.password));
	return have && kind_ok(MGW_AUTH_SAE, s_radio.pass, ls.security);
}

static void on_up(void)
{
	bool fresh = s_st.state != MG_WIFI_UP;   /* a new link, not a renewed address */
	if (trial_out_of_time()) {
		return;   /* too late for the setup: back to the stored network */
	}
	if (fresh && !link_kind_ok()) {
		return;
	}
	if (fresh) {
		rtos_lock_mutex(&s_mtx);
		s_link++;   /* every new link its own number, a setup join's too: an answer counts for its link */
		rtos_unlock_mutex(&s_mtx);
	}
	s_up_at = now_ms();
	s_node_check_at = (!s_node_lock && !s_trial_on) ? (s_up_at + NODE_CHECK_MS) | 1u : 0;
	s_rssi_at = s_up_at + RSSI_EVERY_MS;
	rtos_lock_mutex(&s_mtx);
	s_st.failures = 0;
	s_st.last_reason = 0;
	rtos_unlock_mutex(&s_mtx);
	refresh_link();
	set_state(MG_WIFI_UP);
	mg_wifi_status_t st;
	mg_wifi_status(&st);
	BK_LOGI(TAG, "up on \"%s\": %s, gw %s, %d dBm, ch %u\r\n", st.ssid, st.ip, st.gw, st.rssi, st.channel);
	if (s_ops->changed) {
		s_ops->changed(&st);   /* the address and RSSI are news even if the state was already up */
	}
	if (s_trial_on && !s_trial_told) {
		s_trial_told = true;
		BK_LOGI(TAG, "setup network joined\r\n");
		if (s_ops->setup_result) {
			s_ops->setup_result(s_trial_token, MG_WIFI_SETUP_JOINED);
		}
	}
	if (!s_trial_on) {
		net_t t;
		bool ours = target(&t) && same(&t, &s_radio);
		wipe(&t, sizeof(t));
		if (!ours) {
			/* up on a network that isn't the one to be on (a setup join replaced meanwhile): back to it */
			BK_LOGI(TAG, "up on \"%s\", which isn't the network to be on: back to the stored one\r\n",
				s_radio.ssid);
			retarget();
			return;
		}
		/* joined saved network k: first from now on (tried first next time), "hidden" as the last scan saw it,
		 * "sae" once a rising PSK network's WPA3 hold is up, and a join of a re-setup's network on trial counted */
		/* saved as sae only while the scans still hear it WPA3 alone (rise_ok), on a link held to WPA3 */
		bool rise = s_rising && fresh && link_is_wpa3() && rise_ok(s_radio.ssid), risen = false;
		s_rising = false;
		owner_lock();
		bool unk = setup_unknown();
		rtos_lock_mutex(&s_mtx);
		int k = s_cand;
		mgw_net_t n;
		bool have = mgw_known_get(&s_rec, k, &n);
		int vis = have ? seen(n.ssid) : -1;
		int hidden = vis < 0 ? -1 : !vis;
		bool on_trial = have && s_rec.trial && !strcmp(n.ssid, s_rec.trial_ssid);
		bool count_trial = fresh && on_trial && !unk;
		uint32_t link = s_link;
		if (have && (k > 0 || (hidden >= 0 && hidden != n.hidden) || rise || count_trial)) {
			static mgw_rec_t r MG_PSRAM_BSS;
			r = s_rec;
			if (mgw_known_remember(&r, n.ssid, n.pass, hidden, rise ? MGW_AUTH_SAE : -1)) {
				if (count_trial && r.trial_joins < UINT8_MAX) {
					r.trial_joins++;
				}
				if (mgw_store_save(&s_store, &r) == 0) {
					s_rec = r;
					s_cand = 0;
					risen = rise;
					if (k > 0) {
						BK_LOGI(TAG, "\"%s\" is the first saved network now\r\n", n.ssid);
					} else if (hidden >= 0 && hidden != n.hidden) {
						BK_LOGI(TAG, "\"%s\": %s\r\n", n.ssid, hidden ? "hidden (not in the last scan)" : "not hidden");
					}
				}
			}
			wipe(&r, sizeof(r));
		}
		uint8_t joins = s_rec.trial_joins;
		wipe(&n, sizeof(n));
		rtos_unlock_mutex(&s_mtx);
		if (fresh) {
			(void)trial_sync(NULL, NULL);   /* the link is the record's trial's */
			if (unk) {
				s_trial_paused = on_trial;
			} else {
				s_trial_paused = false;
				mgw_trial_rt_link(&s_trt, link, on_trial, now_ms());
				if (on_trial) {
					BK_LOGI(TAG, "setup network \"%s\" on trial: join %u, %u s on it without a Muse answer\r\n",
						s_radio.ssid, (unsigned)joins,
						(unsigned)(mgw_trial_rt_on_ms(&s_trt, now_ms()) / 1000));
				}
			}
		}
		owner_unlock();
		if (risen) {
			s_radio.auth = MGW_AUTH_SAE;
			BK_LOGI(TAG, "\"%s\": heard only as WPA3 and joined held to it: saved as sae\r\n", s_radio.ssid);
		}
		memset(s_tried, 0, sizeof(s_tried));
		set_state(MG_WIFI_UP);
		trial_check(0);
		if (s_st.state != MG_WIFI_UP) {
			return;   /* reverted: off to the networks saved before it */
		}
		mg_wifi_muse_auto();
	}
}

/* ---- scans ---- */

/* What an access point of this security asks of a join, as the scans keep it (MGW_HEARD_*). */
static uint8_t heard_kind(wifi_security_t sec)
{
	switch (sec) {
	case WIFI_SECURITY_NONE:
		return MGW_HEARD_OPEN;
	case WIFI_SECURITY_OWE:
		return MGW_HEARD_OWE;
	case WIFI_SECURITY_WPA3_SAE:
		return MGW_HEARD_SAE;
	default:
		return MGW_HEARD_PSK;   /* asks for a password, and not with WPA3 alone (WPA2/WPA3, WPA2, WPA, WEP, EAP ...) */
	}
}

static bool heard_get(void *ctx, int i, const char **ssid, uint8_t *kind)
{
	const wifi_scan_result_t *r = ctx;
	if (i < 0 || i >= r->ap_num) {
		return false;
	}
	*ssid = r->aps[i].ssid;
	*kind = heard_kind(r->aps[i].security);
	return true;
}

/* A whole scan into what the scans heard (every access point, not only the listed ones), the setup's network and the
 * saved ones kept whole; then the listed names' secure flags from all of it (aps, n: the tidied list). */
static void heard_scan(const wifi_scan_result_t *r, mgw_ap_t *aps, int n)
{
	static char names[MGW_HEARD_KEEP][MGW_SSID_MAX + 1];
	const char *keep[MGW_HEARD_KEEP];
	int nk = 0;
	mgw_net_t net;
	rtos_lock_mutex(&s_mtx);
	if (s_kind_on) {
		copy(names[nk], sizeof(names[nk]), s_kind_net.ssid);
		keep[nk] = names[nk];
		nk++;
	}
	for (int k = 0; k < mgw_known_count(&s_rec) && nk < MGW_HEARD_KEEP; k++) {
		if (mgw_known_get(&s_rec, k, &net)) {
			copy(names[nk], sizeof(names[nk]), net.ssid);
			keep[nk] = names[nk];
			nk++;
		}
	}
	wipe(&net, sizeof(net));
	mgw_heard_scan(&s_heard, heard_get, (void *)r, r->ap_num, keep, nk);
	mgw_scan_secure(aps, n, &s_heard, heard_get, (void *)r, r->ap_num);
	rtos_unlock_mutex(&s_mtx);
}

static void trial_join(const net_t *n, uint8_t token);

/* A setup join without a kind, after its scan: the kind from the saved network or what the scans heard under its
 * name (mgw_kind_for), else wifi_failed. */
static void kind_found(void)
{
	net_t n = s_kind_net;
	uint8_t token = s_kind_token;
	s_kind_on = false;
	wipe(&s_kind_net, sizeof(s_kind_net));
	rtos_lock_mutex(&s_mtx);
	int saved = mgw_known_kind(&s_rec, n.ssid);   /* a saved password with no kind: PSK */
	uint8_t heard = mgw_heard_kinds(&s_heard, n.ssid);
	rtos_unlock_mutex(&s_mtx);
	int kind = mgw_kind_for(saved, n.pass, heard);
	if (kind < 0) {
		BK_LOGW(TAG, "setup network \"%s\" without a kind: %s\r\n", n.ssid,
			kind == MGW_KIND_NOT_HEARD ? "no access point under its name"
						   : "saved as secured, or an access point under its name isn't open");
		if (s_ops->setup_result) {
			s_ops->setup_result(token, kind == MGW_KIND_NOT_HEARD ? MG_WIFI_SETUP_NOT_FOUND
									   : MG_WIFI_SETUP_UNSUPPORTED_SECURITY);
		}
		net_t t;
		if (!target(&t) || !same(&t, &s_radio)) {
			retarget();   /* off an earlier setup join it replaced: back to the stored network */
		}
		wipe(&t, sizeof(t));
	} else {
		static const char *const names[] = {"", "open", "owe", "psk", "sae"};
		BK_LOGI(TAG, "setup network \"%s\" without a kind: %s (%s)\r\n", n.ssid, names[kind],
			saved == kind ? "as saved" : "from its password and the scans");
		n.auth = kind;
		trial_join(&n, token);
	}
	wipe(&n, sizeof(n));
}

/* After a join by name: the strongest access point of the network we're on; >= NODE_MARGIN_DB above ours, join it. */
static void node_pick(const wifi_scan_result_t *r)
{
	wifi_link_status_t ls;
	memset(&ls, 0, sizeof(ls));
	if (s_st.state != MG_WIFI_UP || bk_wifi_sta_get_link_status(&ls) != BK_OK) {
		return;
	}
	wipe(ls.password, sizeof(ls.password));
	int best = -1;
	for (int i = 0; i < r->ap_num; i++) {
		if (!strcmp(r->aps[i].ssid, s_radio.ssid) && kind_ok(s_radio.auth, s_radio.pass, r->aps[i].security) &&
		    (best < 0 || r->aps[i].rssi > r->aps[best].rssi)) {
			best = i;
		}
	}
	if (best < 0) {
		return;
	}
	const wifi_scan_ap_info_t *b = &r->aps[best];
	bool same = !memcmp(b->bssid, ls.bssid, sizeof(ls.bssid));
	BK_LOGI(TAG, "access points of \"%s\": on %02x:..:%02x:%02x at %d dBm; the strongest %02x:..:%02x:%02x at %d dBm (ch %u)\r\n",
		s_radio.ssid, ls.bssid[0], ls.bssid[4], ls.bssid[5], ls.rssi, b->bssid[0], b->bssid[4], b->bssid[5], b->rssi,
		(unsigned)b->channel);
	if (same || b->rssi < ls.rssi + NODE_MARGIN_DB) {
		return;
	}
	memcpy(s_node_bssid, b->bssid, sizeof(s_node_bssid));
	s_node_chan = b->channel;
	copy(s_node_ssid, sizeof(s_node_ssid), s_radio.ssid);
	s_node_lock = true;
	BK_LOGI(TAG, "moving to the stronger access point (%d dB better)\r\n", b->rssi - ls.rssi);
	net_t n = s_radio;
	radio_join(&n);
	wipe(&n, sizeof(n));
}

static void scan_start(int token)
{
	if (s_scan_token != -2) {
		if (token >= 0 && s_ops->scan_result) {
			s_ops->scan_result((uint8_t)token, NULL, 0);   /* one at a time */
		}
		return;
	}
	if (bk_wifi_scan_start(NULL) != BK_OK) {
		BK_LOGW(TAG, "scan didn't start\r\n");
		if (token >= 0 && s_ops->scan_result) {
			s_ops->scan_result((uint8_t)token, NULL, 0);
		}
		return;
	}
	s_scan_token = token;
	s_scan_until = now_ms() + SCAN_MS;
}

static void scan_finish(bool done)
{
	static mgw_ap_t aps[SCAN_MAX_APS] MG_PSRAM_BSS;
	int n = 0;
	int token = s_scan_token;
	if (token == -2) {
		return;
	}
	s_scan_token = -2;
	if (done) {
		wifi_scan_result_t r;
		memset(&r, 0, sizeof(r));
		if (bk_wifi_scan_get_result(&r) == BK_OK) {
			for (int i = 0; i < r.ap_num && n < SCAN_MAX_APS; i++) {
				copy(aps[n].ssid, sizeof(aps[n].ssid), r.aps[i].ssid);
				aps[n].rssi = (int8_t)(r.aps[i].rssi < -127 ? -127 : r.aps[i].rssi > 0 ? 0 : r.aps[i].rssi);
				aps[n].secure = r.aps[i].security != WIFI_SECURITY_NONE && r.aps[i].security != WIFI_SECURITY_OWE;
				n++;
			}
			n = mgw_scan_tidy(aps, n);
			heard_scan(&r, aps, n);   /* this scan's evidence in first: a move it picks is decided on it */
			if (token == SCAN_NODE) {
				node_pick(&r);
			}
			bk_wifi_scan_free_result(&r);
		}
	}
	if (done) {
		s_seen_n = n;
		for (int i = 0; i < n; i++) {
			s_seen[i] = mgw_crc32(aps[i].ssid, strlen(aps[i].ssid));
		}
		s_seen_at = now_ms() ? now_ms() : 1;
	}
	if (s_kind_on) {
		if (token == SCAN_JOIN) {
			token = SCAN_STALE;   /* the setup's join goes ahead of the saved networks' */
		}
		kind_found();   /* the setup join waiting for a scan: this one, or the one that was running */
	}
	if (token == SCAN_STALE || token == SCAN_NODE || token == SCAN_KIND) {
		return;
	}
	if (token == SCAN_JOIN) {
		BK_LOGI(TAG, "scan for the saved networks%s: %d networks in range\r\n", done ? "" : " (timed out)", n);
		join_pick(aps, n);
		return;
	}
	if (token >= 0) {
		BK_LOGI(TAG, "setup scan: %d networks\r\n", n);
		if (s_ops->scan_result) {
			s_ops->scan_result((uint8_t)token, aps, n);
		}
		return;
	}
	BK_LOGI(TAG, "@wifi scan%s: %d networks\r\n", done ? "" : " timed out", n);
	for (int i = 0; i < n && i < 20; i++) {
		BK_LOGI(TAG, "@wifi scan %4d dBm %s \"%s\"\r\n", aps[i].rssi, aps[i].secure ? "secure" : "open  ", aps[i].ssid);
	}
}

/* ---- events from the SDK (its event task: post and return) ---- */

static bk_err_t on_wifi_event(void *arg, event_module_t m, int id, void *data)
{
	(void)arg;
	(void)m;
	switch (id) {
	case EVENT_WIFI_STA_CONNECTED:
		post(M_CONNECTED, 0, 0);
		break;
	case EVENT_WIFI_STA_DISCONNECTED: {
		const wifi_event_sta_disconnected_t *d = data;
		post(M_DISCONNECTED, d ? d->disconnect_reason : 0, d ? d->local_generated : 0);
		break;
	}
	case EVENT_WIFI_SCAN_DONE:
		post(M_SCAN_DONE, 0, 0);
		break;
	default:
		break;
	}
	return BK_OK;
}

static bk_err_t on_netif_event(void *arg, event_module_t m, int id, void *data)
{
	(void)arg;
	(void)m;
	const netif_event_got_ip4_t *e = data;
	if (id != EVENT_NETIF_GOT_IP4 && id != EVENT_NETIF_DHCP_TIMEOUT) {
		return BK_OK;
	}
	if (e && e->netif_if != NETIF_IF_STA) {
		return BK_OK;
	}
	post(id == EVENT_NETIF_GOT_IP4 ? M_GOT_IP : M_DHCP_TIMEOUT, 0, 0);
	return BK_OK;
}

/* ---- the task ---- */

/* A setup join: its network on trial now (the stored ones stay stored). One without a kind takes one after a scan
 * (kind_found): the one running, else its own (none starting: from the scans so far). */
static void trial_start(const net_t *n, uint8_t token)
{
	if (n->auth != MGW_AUTH_UNKNOWN) {
		trial_join(n, token);
		return;
	}
	if (s_trial_on) {
		/* an earlier setup join: replaced, the radio off it (back to the stored network) */
		s_trial_on = false;
		wipe(&s_trial, sizeof(s_trial));
		trial_settle();
		retarget();
	}
	s_kind_net = *n;
	s_kind_token = token;
	s_kind_on = true;
	if (s_scan_token == -2) {
		scan_start(SCAN_KIND);
		if (s_scan_token == -2) {
			kind_found();
		}
	}
}

static void trial_join(const net_t *n, uint8_t token)
{
	mg_wifi_state_t st = s_st.state;
	s_kind_on = false;   /* a setup join without a kind still waiting for its scan: replaced by this one */
	wipe(&s_kind_net, sizeof(s_kind_net));
	rtos_lock_mutex(&s_mtx);
	s_setup_net = *n;   /* the kind its commit saves when the app named none */
	rtos_unlock_mutex(&s_mtx);
	s_trial = *n;
	s_trial_token = token;
	s_trial_on = true;
	s_trial_told = false;
	s_trial_tries = 0;
	s_trial_reason = 0;
	s_trial_until = now_ms() + TRIAL_MS;
	if (st == MG_WIFI_UP && same(n, &s_radio)) {
		on_up();   /* already on it: joined now */
	} else {
		retarget();
	}
}

static void trial_end_join(bool adopt);

/* The setup session ended: adopt (its commit stored the network: stay on it) or back to the stored ones. */
static void trial_end(bool adopt)
{
	bool was = s_trial_on;
	s_trial_on = false;
	wipe(&s_trial, sizeof(s_trial));
	s_kind_on = false;   /* a setup join still waiting for its kind ends with it */
	wipe(&s_kind_net, sizeof(s_kind_net));
	if (was) {
		trial_end_join(adopt);
	}
	trial_settle();
}

/* The end of trial_end once a setup join was on (adopt: its commit stored the network). */
static void trial_end_join(bool adopt)
{
	mg_wifi_state_t st = s_st.state;
	/* a committed trial's adoption owed: its own end may have been replaced in the request slot by a later one */
	rtos_lock_mutex(&s_mtx);
	if (s_adopt_gen && s_adopt_gen == s_rec_gen && s_rec.trial) {
		adopt = true;
	}
	s_adopt_gen = 0;
	rtos_unlock_mutex(&s_mtx);
	net_t n;
	bool have = target(&n);
	if (adopt && have && same(&n, &s_radio)) {
		BK_LOGI(TAG, "setup network stored\r\n");
		rtos_lock_mutex(&s_mtx);
		bool on_trial = s_rec.trial && !strcmp(s_rec.trial_ssid, s_radio.ssid);
		uint32_t link = ++s_link;   /* answers from before the setup don't count for its trial */
		rtos_unlock_mutex(&s_mtx);
		(void)trial_sync(NULL, NULL);   /* the trial its commit saved */
		mgw_trial_rt_link(&s_trt, link, on_trial && st == MG_WIFI_UP, now_ms());
		if (on_trial) {
			BK_LOGI(TAG, "setup network on trial: kept once Muse answers over it\r\n");
		}
		set_state(st);   /* refresh the stored flag */
		if (st == MG_WIFI_UP) {
			mg_wifi_muse_auto();   /* the new device token, over this network */
		}
	} else if (!have || !same(&n, &s_radio) || st != MG_WIFI_UP) {
		BK_LOGI(TAG, "setup ended without storing its network: back to the stored one\r\n");
		retarget();
	} else {
		/* it tried the network the gadget is on: stay on it, the trial flag cleared so the VM session runs again */
		BK_LOGI(TAG, "setup ended without storing its network: still on the stored one\r\n");
		set_state(st);
		mg_wifi_muse_auto();
	}
	wipe(&n, sizeof(n));
}

/* The saved networks changed: the task retargets at its next round (the wake-up only hurries it). */
static void stored_changed(void)
{
	rtos_lock_mutex(&s_mtx);
	s_stored = true;
	rtos_unlock_mutex(&s_mtx);
	(void)post(M_WAKE, 0, 0);
}

/* A change to the saved networks, and Link setup's latest request, if any (every round of the task). */
static void take_request(void)
{
	net_t n;
	rtos_lock_mutex(&s_mtx);
	uint8_t req = s_req, token = s_req_token;
	bool adopt = s_req_adopt, stored = s_stored, count = s_count_owed;
	n = s_req_net;
	s_req = REQ_NONE;
	s_stored = false;
	s_count_owed = false;
	wipe(&s_req_net, sizeof(s_req_net));
	rtos_unlock_mutex(&s_mtx);
	if (stored) {
		retarget();
	} else if (count) {
		set_state(s_st.state);   /* the count */
	}
	if (req == REQ_JOIN) {
		trial_start(&n, token);
	} else if (req == REQ_END) {
		trial_end(adopt);
	}
	wipe(&n, sizeof(n));
}

static void handle(const msg_t *m)
{
	mg_wifi_state_t st = s_st.state;
	uint32_t now = now_ms();
	if ((m->type == M_CONNECTED || m->type == M_DISCONNECTED || m->type == M_GOT_IP || m->type == M_DHCP_TIMEOUT) &&
	    m->attempt != s_attempt) {
		return;   /* an earlier attempt's: never this one's outcome */
	}
	switch (m->type) {
	case M_SCAN:
		scan_start(m->a);
		break;
	case M_CONNECTED:
		if (st == MG_WIFI_JOINING && link_is_ours(false) && link_kind_ok()) {
			BK_LOGI(TAG, "associated, waiting for an address\r\n");
			s_attempt_until = now + ATTEMPT_MS;
		}
		break;
	case M_GOT_IP:
		if ((st == MG_WIFI_JOINING || st == MG_WIFI_UP) && link_is_ours(true)) {
			on_up();
		} else if (st == MG_WIFI_JOINING || st == MG_WIFI_UP) {
			BK_LOGW(TAG, "an address for a link that isn't this attempt's: not taken\r\n");
		}
		break;
	case M_DHCP_TIMEOUT:
		if (st == MG_WIFI_JOINING && link_is_ours(true)) {
			BK_LOGW(TAG, "a DHCP timeout while the station has its address on \"%s\": an earlier attempt's, not taken\r\n",
				s_radio.ssid);
		} else if (st == MG_WIFI_JOINING) {
			BK_LOGW(TAG, "no address (DHCP timeout)\r\n");
			rtos_lock_mutex(&s_mtx);
			s_st.last_reason = WIFI_REASON_DHCP_TIMEOUT;
			rtos_unlock_mutex(&s_mtx);
			attempt_failed(WIFI_REASON_DHCP_TIMEOUT);
		}
		break;
	case M_DISCONNECTED:
		if (m->b && !after(s_ignore_local_until, now)) {
			break;   /* our own restart */
		}
		if (st != MG_WIFI_JOINING && st != MG_WIFI_UP) {
			break;
		}
		if (link_is_ours(false)) {
			BK_LOGW(TAG, "a drop (reason %d) while the radio is up on \"%s\": an earlier attempt's, not taken\r\n",
				(int)m->a, s_radio.ssid);
			break;
		}
		rtos_lock_mutex(&s_mtx);
		s_st.last_reason = m->a;
		if (st == MG_WIFI_UP) {
			s_st.drops++;
		}
		rtos_unlock_mutex(&s_mtx);
		BK_LOGW(TAG, "%s \"%s\" (reason %d%s)\r\n", st == MG_WIFI_UP ? "lost" : "couldn't join", s_radio.ssid,
			(int)m->a, m->b ? ", local" : "");
		attempt_failed((int)m->a);
		break;
	case M_SCAN_DONE:
		scan_finish(true);
		break;
	case M_ANSWER:
		trial_check((uint32_t)m->a);   /* over a link to it, whatever came since */
		break;
	default:
		break;
	}
}

static void tick(void)
{
	if (trial_out_of_time()) {
		return;
	}
	uint32_t now = now_ms();
	mg_wifi_state_t st = s_st.state;
	trial_check(0);
	if (s_st.state != st) {
		return;   /* reverted: the radio moved on */
	}
	if (st == MG_WIFI_JOINING && after(s_attempt_until, now)) {
		BK_LOGW(TAG, "no link to \"%s\" after %u s\r\n", s_radio.ssid, (unsigned)(ATTEMPT_MS / 1000));
		rtos_lock_mutex(&s_mtx);
		s_st.last_reason = WIFI_REASON_TIMEOUT;
		rtos_unlock_mutex(&s_mtx);
		attempt_failed(WIFI_REASON_TIMEOUT);
	} else if (st == MG_WIFI_WAITING && s_scan_token != SCAN_JOIN && after(s_next_at, now)) {
		if (!s_trial_on && s_ops->busy && s_ops->busy()) {
			s_next_at = now + BUSY_DEFER_MS;   /* a voice turn streams: its audio first */
			if (!s_deferred) {
				s_deferred = true;
				BK_LOGI(TAG, "a voice turn streams: the next try waits for it\r\n");
			}
		} else {
			s_deferred = false;
			net_t n;
			if (target(&n)) {
				radio_join(&n);
			} else {
				retarget();
			}
			wipe(&n, sizeof(n));
		}
	} else if (st == MG_WIFI_UP && s_node_check_at && after(s_node_check_at, now) && s_scan_token == -2) {
		if (s_ops->busy && s_ops->busy()) {
			s_node_check_at = (now + BUSY_DEFER_MS) | 1u;   /* a voice turn streams: no scan under it */
		} else {
			s_node_check_at = 0;
			scan_start(SCAN_NODE);
		}
	} else if (st == MG_WIFI_UP && after(s_rssi_at, now)) {
		s_rssi_at = now + RSSI_EVERY_MS;
		refresh_link();
	}
	if (s_scan_token != -2 && after(s_scan_until, now)) {
		scan_finish(false);
	}
}

static uint32_t wait_ms(void)
{
	uint32_t now = now_ms(), w = 1000;
	uint32_t t = s_st.state == MG_WIFI_JOINING ? s_attempt_until : s_st.state == MG_WIFI_WAITING ? s_next_at : 0;
	if (t) {
		w = after(t, now) ? 0 : t - now;
	}
	return w > 1000 ? 1000 : w;
}

static void task(void *arg)
{
	(void)arg;
	trial_check(0);   /* a revert owed before a restart comes first, before anything joins */
	retarget();
	for (;;) {
		msg_t m;
		if (rtos_pop_from_queue(&s_q, &m, wait_ms()) == BK_OK) {
			handle(&m);
		}
		take_request();
		tick();
	}
}

/* ---- the record ---- */

uint32_t mgw_link_now(void)
{
	if (!s_mtx) {
		return 0;
	}
	rtos_lock_mutex(&s_mtx);
	uint32_t l = s_st.state == MG_WIFI_UP ? s_link : 0;   /* no station link up: none an answer could come over */
	rtos_unlock_mutex(&s_mtx);
	return l;
}

void mgw_muse_answered(uint32_t link)
{
	if (s_started && link) {
		(void)post(M_ANSWER, (int32_t)link, 0);
	}
}

int mg_wifi_save(const mg_wifi_save_t *s)
{
	if (!s_mtx) {
		return -1;
	}
	if (!api_allowed(s->api_url_v2) || !noise_allowed(s->noise_host)) {
		BK_LOGE(TAG, "save: a Muse endpoint the Muse app doesn't send: refused\r\n");
		return -3;
	}
	if ((s->ssid &&
	     (!mgw_ssid_ok(s->ssid) || !mgw_pass_ok_for(s->auth, s->pass) || !mgw_auth_fits(s->auth, s->pass))) ||
	    (s->api_url_v2 && strlen(s->api_url_v2) > MGW_URL_MAX) ||
	    (s->noise_host && strlen(s->noise_host) > MGW_URL_MAX) ||
	    (s->preferred_vm_id && strlen(s->preferred_vm_id) > MGW_VM_ID_MAX)) {
		BK_LOGE(TAG, "save: a field is too long for the record\r\n");
		return -2;
	}
	int vis = s->ssid ? seen(s->ssid) : -1;
	rtos_lock_mutex(&s_mtx);
	static mgw_rec_t r MG_PSRAM_BSS;
	r = s_rec;
	bool began = false;
	if (s->ssid) {
		/* A setup that named no kind: the one its join took (kind_found), else from the saved network and the
		 * scans, as that join would have (a password: never below PSK). */
		int auth = s->auth;
		if (auth == MGW_AUTH_UNKNOWN) {
			if (!strcmp(s_setup_net.ssid, s->ssid) && !strcmp(s_setup_net.pass, s->pass ? s->pass : "")) {
				auth = s_setup_net.auth;
			} else {
				auth = mgw_kind_for(mgw_known_kind(&s_rec, s->ssid), s->pass,
						    mgw_heard_kinds(&s_heard, s->ssid));
				auth = auth >= 0 ? auth : mgw_auth_floor(MGW_AUTH_UNKNOWN, s->pass);
			}
		}
		/* first among the saved networks, alongside the others (remember_joined_wifi); hidden when the last
		 * scan didn't show it; an owed revert first; a re-setup's on trial against the networks saved before
		 * it, a first setup's kept (no earlier trial goes on) */
		(void)mgw_setup_networks(&r, s->ssid, s->pass, vis < 0 ? -1 : !vis, auth, s->trial, &began);
	}
	/* its trial's number: a new one for a trial begun here, none when it holds none */
	uint32_t gen = !r.trial ? 0 : !began ? s_rec_gen : ++s_gen_next ? s_gen_next : ++s_gen_next;
	/* the account's username and the v1 API URL aren't kept: nothing reads them */
	memset(r.username, 0, sizeof(r.username));
	memset(r.api_url, 0, sizeof(r.api_url));
	copy(r.api_url_v2, sizeof(r.api_url_v2), s->api_url_v2);
	copy(r.noise_host, sizeof(r.noise_host), s->noise_host);
	copy(r.preferred_vm, sizeof(r.preferred_vm), s->preferred_vm_id);
	/* the node id the committed set names: the device_id its tokens are refreshed with (one that doesn't fit is
	 * saved as none, never cut) */
	bool id_fits = !s->node_id || strlen(s->node_id) < sizeof(r.node_id);
	copy(r.node_id, sizeof(r.node_id), id_fits ? s->node_id : NULL);
	if (!id_fits) {
		BK_LOGW(TAG, "the setup's node id is longer than the record keeps: saved as none\r\n");
	}
	s_undo_seq = 0;
	wipe(&s_undo, sizeof(s_undo));   /* the record an earlier save replaced: nothing takes it back any more */
	int rc = mgw_store_save(&s_store, &r);
	if (rc == 0) {
		s_undo = s_rec;
		s_undo_gen = s_rec_gen;
		s_undo_seq = s_store.seq;
		s_rec = r;
		s_rec_gen = gen;
		s_cand = 0;
		if (began) {
			s_adopt_gen = gen;   /* its adoption owed until the setup join's end (trial_end) */
		}
	}
	int known = mgw_known_count(&s_rec);
	wipe(&r, sizeof(r));
	rtos_unlock_mutex(&s_mtx);
	BK_LOGI(TAG, "record %s (network %s, %d saved, endpoints %s)\r\n", rc ? "NOT stored" : "stored",
		s->ssid ? "first" : "kept", known, s->noise_host && s->noise_host[0] ? "yes" : "none");
	return rc;
}

static int save_rec(const mgw_rec_t *r);
/* A forget whose save didn't take: the record in RAM holds none, the one on flash may (the next save writes it).
 * Under s_mtx. */
static bool s_forget_owed;

void mg_wifi_hold(bool on)
{
	if (!s_mtx) {
		s_held = on;   /* before the task: nothing to tell */
		return;
	}
	rtos_lock_mutex(&s_mtx);
	bool was = s_held;
	s_held = on;
	rtos_unlock_mutex(&s_mtx);
	if (was == on || !s_started) {
		return;
	}
	BK_LOGI(TAG, "%s\r\n", on ? "held: an unpair is under way, no network is joined" : "released: the unpair is done");
	if (on) {
		mg_wifi_setup_end(false);   /* a setup join ends at the task's next round */
	}
	stored_changed();   /* the task leaves the network it is on (target() finds none), or looks again */
}

/* Only the setup's own save: while it is still the newest copy, clear it, read back (the copy before it is current
 * again); after another save (a join reordering the networks, the console), write the record it replaced. Either way
 * the flash decides: taken back only when a fresh read of both copies picks a record identical to the one replaced
 * (none, when there was none), so a save in between (on_up's, a trial's decision) that failed but stayed on flash isn't
 * taken for it. Otherwise not taken back: the record replaced is kept, and the record in RAM is what the flash holds,
 * its trial numbered afresh as a load numbers it. */
int mg_wifi_save_undo(void)
{
	static mgw_rec_t back MG_PSRAM_BSS;
	if (!s_mtx) {
		return -1;
	}
	rtos_lock_mutex(&s_mtx);
	int rc = -1;
	if (s_undo_seq && s_store.seq == s_undo_seq) {
		rc = mgw_store_undo(&s_store);
	} else if (s_undo_seq) {
		rc = save_rec(&s_undo);
	}
	if (rc == 0) {
		mgw_store_t probe;
		int lr = mgw_store_load(&probe, s_store.f, &back);
		/* the whole decoded record (byte fields only: no padding to differ) */
		bool same = lr >= 0 && !probe.partial && probe.cur == s_store.cur && probe.seq == s_store.seq &&
			    !memcmp(&back, &s_undo, sizeof(back));
		s_store = probe;
		s_rec = back;
		s_cand = 0;
		s_adopt_gen = 0;   /* the commit failed: nothing of it to adopt */
		if (same) {
			s_rec_gen = s_undo_gen;   /* the earlier trial back, with its run-time state (mgw_trial_rt_sync) */
			s_undo_seq = 0;
			wipe(&s_undo, sizeof(s_undo));
		} else {
			rc = -1;
			s_rec_gen = !s_rec.trial ? 0 : ++s_gen_next ? s_gen_next : ++s_gen_next;
		}
		wipe(&back, sizeof(back));
	}
	rtos_unlock_mutex(&s_mtx);
	BK_LOGI(TAG, "record: the setup's save %s\r\n", rc ? "NOT taken back" : "taken back");
	return rc;
}

static int save_rec(const mgw_rec_t *r)
{
	int rc;
	if (!(r->flags & MGW_F_NETWORK) && !r->username[0] && !r->api_url[0] && !r->api_url_v2[0] && !r->noise_host[0] &&
	    !r->node_id[0] && !r->preferred_vm[0]) {
		rc = mgw_store_erase(&s_store);
	} else {
		rc = mgw_store_save(&s_store, r);
	}
	if (rc == 0) {
		s_rec = *r;
		s_cand = 0;
		s_forget_owed = false;
	}
	return rc;
}

int mg_wifi_set_network(const char *ssid, const char *pass)
{
	if (!s_started) {
		return -1;
	}
	if (!mgw_ssid_ok(ssid) || !mgw_pass_ok(pass ? pass : "")) {
		return -2;
	}
	int vis = seen(ssid);
	rtos_lock_mutex(&s_mtx);
	static mgw_rec_t r MG_PSRAM_BSS;
	r = s_rec;
	(void)mgw_known_remember(&r, ssid, pass ? pass : "", vis < 0 ? -1 : !vis, MGW_AUTH_UNKNOWN);
	int rc = save_rec(&r);
	wipe(&r, sizeof(r));
	rtos_unlock_mutex(&s_mtx);
	if (rc == 0) {
		stored_changed();
	}
	return rc;
}

int mg_wifi_forget(void)
{
	if (!s_mtx) {
		return -1;
	}
	rtos_lock_mutex(&s_mtx);
	if (!s_forget_owed && !(s_rec.flags & MGW_F_NETWORK) && !s_rec.trial && !s_rec.trial_owed && !s_rec.before_n) {
		rtos_unlock_mutex(&s_mtx);
		return 0;   /* none saved, nor on trial: nothing written */
	}
	static mgw_rec_t r MG_PSRAM_BSS;
	r = s_rec;
	mgw_known_forget_all(&r);
	int rc = save_rec(&r);
	if (rc != 0) {
		s_rec = r;   /* not stored: none of them is joined all the same (the caller saves again; a boot keeps Wi-Fi off) */
		s_cand = 0;
		s_forget_owed = true;
	}
	wipe(&r, sizeof(r));
	rtos_unlock_mutex(&s_mtx);
	if (s_started) {
		stored_changed();   /* off the network it was on, none joined */
	}
	return rc;
}

int mg_wifi_forget_network(const char *ssid)
{
	if (!s_mtx) {
		return -1;
	}
	rtos_lock_mutex(&s_mtx);
	static mgw_rec_t r MG_PSRAM_BSS;
	r = s_rec;
	bool was_first = mgw_known_find(&r, ssid) == 0;
	int rc = mgw_known_forget(&r, ssid) ? save_rec(&r) : 1;
	wipe(&r, sizeof(r));
	rtos_unlock_mutex(&s_mtx);
	if (rc == 0 && s_started && (was_first || !strcmp(s_radio.ssid, ssid))) {
		stored_changed();   /* the network it was on (or would join first) is gone */
	} else if (rc == 0 && s_started) {
		rtos_lock_mutex(&s_mtx);
		s_count_owed = true;   /* the count: the task refreshes the status (set_state is the task's) */
		rtos_unlock_mutex(&s_mtx);
		(void)post(M_WAKE, 0, 0);
	}
	return rc;
}

int mg_wifi_known_count(void)
{
	if (!s_mtx) {
		return -1;
	}
	rtos_lock_mutex(&s_mtx);
	int n = mgw_known_count(&s_rec);
	rtos_unlock_mutex(&s_mtx);
	return n;
}

int mg_wifi_known(char (*names)[MGW_SSID_MAX + 1], bool *hidden, int max)
{
	int n = 0;
	if (!s_mtx) {
		return 0;
	}
	rtos_lock_mutex(&s_mtx);
	mgw_net_t net;
	for (int i = 0; i < max && mgw_known_get(&s_rec, i, &net); i++, n++) {
		copy(names[i], MGW_SSID_MAX + 1, net.ssid);
		if (hidden) {
			hidden[i] = net.hidden;
		}
	}
	wipe(&net, sizeof(net));
	rtos_unlock_mutex(&s_mtx);
	return n;
}

int mg_wifi_forget_endpoints(void)
{
	if (!s_mtx) {
		return -1;
	}
	rtos_lock_mutex(&s_mtx);
	static mgw_rec_t r MG_PSRAM_BSS;
	r = s_rec;
	int rc = 0;
	if (r.username[0] || r.api_url[0] || r.api_url_v2[0] || r.noise_host[0] || r.node_id[0] || r.preferred_vm[0]) {
		memset(r.username, 0, sizeof(r.username));
		memset(r.api_url, 0, sizeof(r.api_url));
		memset(r.api_url_v2, 0, sizeof(r.api_url_v2));
		memset(r.noise_host, 0, sizeof(r.noise_host));
		memset(r.node_id, 0, sizeof(r.node_id));
		memset(r.preferred_vm, 0, sizeof(r.preferred_vm));
		rc = save_rec(&r);
	}
	wipe(&r, sizeof(r));
	s_st.endpoints = false;
	rtos_unlock_mutex(&s_mtx);
	return rc;
}

int mg_wifi_clear_record(void)
{
	if (!s_mtx) {
		return -1;
	}
	rtos_lock_mutex(&s_mtx);
	int rc = mgw_store_erase(&s_store);
	wipe(&s_rec, sizeof(s_rec));   /* nothing of it joined or used, whatever the flash took */
	wipe(&s_undo, sizeof(s_undo));   /* nor the record a setup's save replaced (its passwords) */
	s_undo_seq = 0;
	s_cand = 0;
	s_forget_owed = rc != 0;       /* the next forget writes again */
	s_st.endpoints = false;
	rtos_unlock_mutex(&s_mtx);
	BK_LOGI(TAG, "record: cleared%s\r\n", rc ? " (NOT read back clean: again later)" : "");
	if (s_started) {
		stored_changed();
	}
	return rc;
}

/* ---- Link setup ---- */

int mg_wifi_setup_join(uint8_t token, const char *ssid, const char *pass, int auth)
{
	if (!s_started || !mgw_ssid_ok(ssid) || !mgw_pass_ok_for(auth, pass) || !mgw_auth_fits(auth, pass)) {
		return -1;
	}
	rtos_lock_mutex(&s_mtx);
	copy(s_req_net.ssid, sizeof(s_req_net.ssid), ssid);
	copy(s_req_net.pass, sizeof(s_req_net.pass), pass);
	s_req_net.auth = auth;
	s_req_token = token;
	s_req = REQ_JOIN;
	rtos_unlock_mutex(&s_mtx);
	(void)post(M_WAKE, 0, 0);   /* else the task takes it within a second */
	return 0;
}

void mg_wifi_setup_end(bool adopt)
{
	if (!s_started) {
		return;
	}
	rtos_lock_mutex(&s_mtx);
	wipe(&s_req_net, sizeof(s_req_net));
	s_req_adopt = adopt;
	s_req = REQ_END;
	rtos_unlock_mutex(&s_mtx);
	(void)post(M_WAKE, 0, 0);
}

int mg_wifi_scan(int token)
{
	if (!s_started) {
		return -1;
	}
	return post(M_SCAN, token, 0) ? 0 : -1;
}

/* ---- start ---- */

int mg_wifi_load(const mg_wifi_ops_t *ops)
{
	beken_mutex_t m = NULL;
	if (s_mtx) {
		return 0;
	}
	/* Unreadable isn't empty or older: a copy that couldn't be read may hold the newest record, which a save numbered
	 * from the other copy would overwrite. Not loaded then, and the next call reads again. */
	int rc = mgw_store_load(&s_store, &ops->flash, &s_rec);
	if (rc < 0 || s_store.partial) {
		wipe(&s_rec, sizeof(s_rec));
		BK_LOGE(TAG, "record: unreadable (not loaded)\r\n");
		return -2;
	}
	if (rtos_init_mutex(&m) != BK_OK) {
		BK_LOGE(TAG, "no memory\r\n");
		return -1;
	}
	s_ops = ops;
	s_rec_gen = s_rec.trial ? ++s_gen_next : 0;
	BK_LOGI(TAG, "record: %s, %d saved network%s%s\r\n", rc == 0 ? "found" : "none", mgw_known_count(&s_rec),
		mgw_known_count(&s_rec) == 1 ? "" : "s", s_rec.noise_host[0] ? ", Muse endpoints" : "");
	__atomic_store_n(&s_mtx, m, __ATOMIC_RELEASE);   /* the record's calls work from here */
	return 0;
}

int mg_wifi_start(const mg_wifi_ops_t *ops)
{
	if (s_started) {
		return 0;
	}
	if (mg_wifi_load(ops) != 0 || rtos_init_queue(&s_q, "mg_wifi", sizeof(msg_t), QUEUE_LEN) != BK_OK ||
	    mg_wifi_muse_init() != 0) {
		BK_LOGE(TAG, "no memory\r\n");
		return -1;
	}
	bk_wifi_sta_get_mac(s_mac);
	BK_LOG_ON_ERR(bk_event_register_cb(EVENT_MOD_WIFI, EVENT_ID_ALL, on_wifi_event, NULL));
	BK_LOG_ON_ERR(bk_event_register_cb(EVENT_MOD_NETIF, EVENT_ID_ALL, on_netif_event, NULL));
	s_st.state = MG_WIFI_NO_NETWORK;
	s_started = true;
	if (mg_wifi_link_start() != 0) {
		BK_LOGE(TAG, "the VM session task didn't start\r\n");
	}
	if (rtos_create_thread(&s_task, BEKEN_APPLICATION_PRIORITY, "mg_wifi", task, TASK_STACK, NULL) != BK_OK) {
		BK_LOGE(TAG, "no memory for the task\r\n");
		s_started = false;
		return -2;
	}
	return 0;
}
