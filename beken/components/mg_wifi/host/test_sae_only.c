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
 * The patched SDK's station config for a network held to its security (tools/sdk_wifi_sae_only.patch), taken from the
 * SDK by sdk_sae_only.py: the CP's network setting (wlan_sta_set(), wifi_sta_hold(), wlan_sta_set_hold(),
 * wifi_sta_set_network()), the end of bk_wifi_sta_start() and bk_wifi_sta_set_config() that use it, and the
 * supplicant's per-BSS rewrites, on one supplicant network block. The control interface below applies their fields as
 * ctrl_iface.c's set_network does, and can fail a request. An SAE-only network must stay SAE with protected management
 * frames required against every BSS of its name, a WPA2-or-better one PSK, PSK-SHA256 and SAE on RSN only (an open or
 * WEP lookalike never makes it open or WEP), a setting that doesn't take must leave nothing connecting, and a network
 * not held keeps what the SDK did.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BIT(x) (1U << (x))
#include "defs.h"

/* the CP build's supplicant options (build_config.h with CONFIG_WPA3 and CONFIG_PMF) */
#define CONFIG_SAE 1
#define CONFIG_IEEE80211W 1

typedef uint8_t u8;
typedef int bk_err_t;
#define BK_OK 0
#define BK_FAIL (-1)
#define BK_ERR_PARAM (-2)
#define BK_ERR_WIFI_NOT_INIT (-3)
#define BK_RETURN_ON_ERR(x)                                                                                            \
	do {                                                                                                           \
		int _e = (x);                                                                                          \
		if (_e) {                                                                                              \
			return _e;                                                                                     \
		}                                                                                                      \
	} while (0)
#define BK_LOG_ON_ERR(x) (void)(x)
#define WPA_LOGW(...) ((void)0)
#define WPA_LOGV(...) ((void)0)
#define WIFI_LOGV(...) ((void)0)
#define WIFI_LOGE(...) ((void)0)
#define MSG_ERROR 0
#define wpa_printf(...) ((void)0)
#define os_memset memset
#define os_memcpy memcpy
#define os_strlen strlen
static size_t os_strlcpy(char *d, const char *s, size_t n)
{
	snprintf(d, n, "%s", s);
	return strlen(s);
}
static bool bk_feature_bssid_connect_enable(void) { return false; }

typedef enum { WPA_CTRL_CMD_STA_SET = 1 } wpa_ctrl_cmd_t;
int wpa_ctrl_request(wpa_ctrl_cmd_t cmd, void *data);

/* the station config, the fields the station's code reads with this build's options */
typedef enum {
	WIFI_SECURITY_NONE = 0,
	WIFI_SECURITY_WPA2_TKIP = 5,
	WIFI_SECURITY_WPA2_AES = 6,
	WIFI_SECURITY_WPA2_MIXED = 7,
	WIFI_SECURITY_WPA3_SAE = 8,
	WIFI_SECURITY_WPA3_WPA2_MIXED = 9,
} wifi_security_t;
typedef struct {
	char ssid[33];
	char password[65];
	wifi_security_t security;
} wifi_sta_config_t;

/* the network block and the BSS, the fields the rewrites read and write */
struct wpa_ssid {
	int key_mgmt, ieee80211w, proto, pairwise_cipher, group_cipher, auth_alg, wep_tx_keyidx, scan_ssid;
	int psk_set, mem_only_psk;
	u8 psk[32];
	u8 wep_key[4][16];
	size_t wep_key_len[4];
	char *passphrase;
	u8 ssid[32];
	size_t ssid_len;
};
struct wpa_bss {
	const u8 *ies;
	size_t ie_len;
	int caps;
};
static struct {
	char key[80];
	size_t key_len;
	int cipher_suite;
	struct {
		u8 array[32];
		size_t length;
	} ssid;
	int fast_connect_set;
	struct {
		int chann;
	} fast_connect;
} g_sta;
#define g_sta_param_ptr (&g_sta)
enum { BK_SECURITY_TYPE_NONE = 1, BK_SECURITY_TYPE_WEP, BK_SECURITY_TYPE_WPA, BK_SECURITY_TYPE_WPA3 };
typedef struct {
	int state, reason_code;
} wifi_linkstate_reason_t;
typedef struct {
	int disconnect_reason;
	bool local_generated;
} wifi_event_sta_disconnected_t;
#define WIFI_LINKSTATE_STA_DISCONNECTED 1
#define WIFI_REASON_WRONG_PASSWORD 2
#define EVENT_MOD_WIFI 0
#define EVENT_WIFI_STA_DISCONNECTED 0
#define BEKEN_NEVER_TIMEOUT 0
static int EVENTS;
static void mhdr_set_station_status(wifi_linkstate_reason_t info) { (void)info; }
static int bk_event_post(int mod, int id, void *data, size_t len, int timeout)
{
	(void)mod, (void)id, (void)data, (void)len, (void)timeout;
	EVENTS++;
	return 0;
}
static int hexstr2bin(const char *hex, u8 *buf, size_t len) { (void)hex, (void)buf, (void)len; return 0; }
static int get_security_type_from_ie(const u8 *ies, size_t len, int caps)
{
	(void)ies, (void)len;
	return caps & 0x1000 ? BK_SECURITY_TYPE_WPA3 : BK_SECURITY_TYPE_WPA;   /* the BSS's kind, from meet() */
}
static int wpa_config_update_psk(struct wpa_ssid *ssid) { (void)ssid; return 0; }

/* the station around the network's setting: what bk_wifi_sta_start() has before its end, and its state */
#define WIFI_STA_STARTED_BIT 0x1
#define WIFI_STA_CONFIGURED_BIT 0x2
static unsigned s_wifi_state_bits;
static wifi_sta_config_t sta_config;
static u8 *psk;
static size_t psk_len;
static int CONNECTS, EXITS, DISCONNECTS;
static bool STARTED, CONNECTED;
static void wpa_psk_request(u8 *s, size_t n, char *pass, u8 *k, size_t klen) { (void)s, (void)n, (void)pass, (void)k, (void)klen; }
static void wifi_set_state_bit(unsigned bit) { s_wifi_state_bits |= bit; }
static bk_err_t bk_wifi_sta_connect(void)
{
	CONNECTS++;
	return BK_OK;
}
static void _wifi_sta_exit(void) { EXITS++; }
static int wlan_sta_disconnect(void)
{
	DISCONNECTS++;
	return 0;
}
static bool wifi_is_inited(void) { return true; }
static int wifi_sta_validate_config(const wifi_sta_config_t *c) { (void)c; return BK_OK; }
static bool wifi_sta_is_connected(void) { return CONNECTED; }
static bool wifi_sta_is_started(void) { return STARTED; }
static bk_err_t bk_wifi_sta_disconnect(void)
{
	CONNECTED = false;
	return BK_OK;
}
static int wifi_sta_set_bssid_wpa_config(const wifi_sta_config_t *c) { (void)c; return BK_OK; }
static int wifi_sta_set_global_config(const wifi_sta_config_t *config);

#include "sdk_sae_only.c"

/* the patched wifi_sta_set_global_config()'s part here: the password and the security */
static int wifi_sta_set_global_config(const wifi_sta_config_t *config)
{
	g_sta.key_len = strlen(config->password);
	snprintf(g_sta.key, sizeof(g_sta.key), "%s", config->password);
	s_sta_security = config->security;
	return BK_OK;
}

static struct wpa_ssid NET;
static char PASS[65];
static int FAIL_FIELD = -1, FAIL_AT, SEEN;   /* the FAIL_AT-th request for FAIL_FIELD fails */

int wpa_ctrl_request(wpa_ctrl_cmd_t cmd, void *data)
{
	const wlan_sta_config_t *c = data;
	if (cmd != WPA_CTRL_CMD_STA_SET) {
		return -1;
	}
	if ((int)c->field == FAIL_FIELD && ++SEEN == FAIL_AT) {
		return -1;   /* as a full command queue or no semaphore answers (ctrl_iface.c) */
	}
	switch (c->field) {
	case WLAN_STA_FIELD_SSID:
		memcpy(NET.ssid, c->u.ssid.ssid, c->u.ssid.ssid_len);
		NET.ssid_len = c->u.ssid.ssid_len;
		break;
	case WLAN_STA_FIELD_PSK:
		snprintf(PASS, sizeof(PASS), "%s", c->u.psk);
		NET.passphrase = PASS;
		break;
	case WLAN_STA_FIELD_KEY_MGMT:
		NET.key_mgmt = c->u.key_mgmt;
		break;
	case WLAN_STA_FIELD_PAIRWISE_CIPHER:
		NET.pairwise_cipher = c->u.pairwise_cipher;
		break;
	case WLAN_STA_FIELD_GROUP_CIPHER:
		NET.group_cipher = c->u.group_cipher;
		break;
	case WLAN_STA_FIELD_PROTO:
		NET.proto = c->u.proto;
		break;
	case WLAN_STA_FIELD_SCAN_SSID:
		NET.scan_ssid = c->u.scan_ssid;
		break;
	case WLAN_STA_FIELD_MFP:
		NET.ieee80211w = c->u.ieee80211w;
		break;
	default:
		return -1;
	}
	return 0;
}

static int FAILS;
static void check(bool ok, const char *what)
{
	printf("%-62s %s\n", what, ok ? "ok" : "FAILED");
	FAILS += !ok;
}

/* a station config, as the board sends it before the station starts */
static void config(wifi_security_t security, const char *pass)
{
	memset(&sta_config, 0, sizeof(sta_config));
	snprintf(sta_config.ssid, sizeof(sta_config.ssid), "home");
	snprintf(sta_config.password, sizeof(sta_config.password), "%s", pass);
	sta_config.security = security;
	wifi_sta_set_global_config(&sta_config);
	NET.psk_set = 0;
}

/* the station starts on it (bk_wifi_sta_start()'s end), with request number `at` of `field` failing */
static int start(int field, int at)
{
	FAIL_FIELD = field;
	FAIL_AT = at;
	SEEN = CONNECTS = EXITS = DISCONNECTS = 0;
	s_wifi_state_bits = 0;
	int rc = sta_start_tail();
	FAIL_FIELD = -1;
	return rc;
}

/* a BSS of the network's name: the rewrites run (the RSN IE's, else the open or WEP ones), then the AKM it would
 * select by, as events.c's ssid/BSS match takes it */
static int meet(int akm, int caps, bool rsn, bool privacy)
{
	struct wpa_ie_data ie;
	struct wpa_bss bss = {NULL, 0, (privacy ? 0x10 : 0) | (akm & WPA_KEY_MGMT_SAE ? 0x1000 : 0)};
	memset(&ie, 0, sizeof(ie));
	ie.proto = WPA_PROTO_RSN;
	ie.pairwise_cipher = ie.group_cipher = WPA_CIPHER_CCMP;
	ie.key_mgmt = akm;
	ie.capabilities = caps;
	if (rsn) {
		wpa_config_set_wpa(&bss, &NET, &ie);
		return NET.key_mgmt & ie.key_mgmt;
	}
	if (privacy) {
		wpa_config_set_wep(&NET);
	} else {
		wpa_config_set_none(&NET);
	}
	return NET.key_mgmt;
}

typedef struct {
	int field, at;
	const char *what;
} fail_t;

/* a setting that doesn't take: the station stops again and never connects; then the same while it runs
 * (bk_wifi_sta_set_config(), connected): no reconnect, the supplicant told to stop connecting */
static void failures(wifi_security_t security, const fail_t *fails, size_t n, size_t running_from)
{
	for (size_t i = 0; i < n; i++) {
		config(security, "password1");
		int rc = start(fails[i].field, fails[i].at);
		check(rc != BK_OK && CONNECTS == 0 && EXITS == 1 && !(s_wifi_state_bits & WIFI_STA_STARTED_BIT) &&
			      s_sta_hold_unset,
		      fails[i].what);
	}
	config(security, "password1");
	check(start(-1, 0) == BK_OK && CONNECTS == 1 && !s_sta_hold_unset, "  the next start sets it and connects");
	for (size_t i = running_from; i < n; i++) {
		STARTED = CONNECTED = true;
		CONNECTS = DISCONNECTS = SEEN = 0;
		FAIL_FIELD = fails[i].field;
		FAIL_AT = fails[i].at;
		bk_err_t rc = bk_wifi_sta_set_config(&sta_config);
		FAIL_FIELD = -1;
		char what[96];
		snprintf(what, sizeof(what), "  running, %s", fails[i].what);
		check(rc != BK_OK && CONNECTS == 0 && DISCONNECTS == 1 && !CONNECTED && s_sta_hold_unset, what);
	}
	CONNECTED = true;
	CONNECTS = DISCONNECTS = 0;
	check(bk_wifi_sta_set_config(&sta_config) == BK_OK && CONNECTS == 1 && DISCONNECTS == 0 && !s_sta_hold_unset &&
		      NET.proto == WPA_PROTO_RSN,
	      "  running: set again, it reconnects held");
	STARTED = CONNECTED = false;
}

int main(void)
{
	const int mfpc = 0x80, mfpr = 0x40;   /* WPA_CAPABILITY_MFPC, WPA_CAPABILITY_MFPR */
	const int any = WPA_KEY_MGMT_PSK | WPA_KEY_MGMT_PSK_SHA256 | WPA_KEY_MGMT_SAE;

	/* not held (no security asked): WPA2-PSK beside SAE, as the SDK did */
	config(WIFI_SECURITY_NONE, "password1");
	check(start(-1, 0) == BK_OK && CONNECTS == 1 && NET.key_mgmt == any &&
		      NET.ieee80211w == MGMT_FRAME_PROTECTION_OPTIONAL,
	      "not held: PSK, PSK-SHA256 and SAE, protection optional");
	check(meet(WPA_KEY_MGMT_PSK | WPA_KEY_MGMT_SAE, mfpc, true, true) == (WPA_KEY_MGMT_PSK | WPA_KEY_MGMT_SAE),
	      "not held: a WPA2/WPA3 access point offers both");
	check(meet(WPA_KEY_MGMT_PSK, 0, true, true) == WPA_KEY_MGMT_PSK, "not held: a WPA2 access point joins with PSK");
	check(meet(0, 0, false, false) == WPA_KEY_MGMT_NONE, "not held: an open lookalike makes it open (the SDK's way)");

	/* WPA2-Personal or better (the board's PSK kind): RSN only, PSK, PSK-SHA256 and SAE, against every BSS */
	config(WIFI_SECURITY_WPA3_WPA2_MIXED, "password1");
	int events = EVENTS;
	check(start(-1, 0) == BK_OK && CONNECTS == 1 && NET.key_mgmt == any && NET.proto == WPA_PROTO_RSN &&
		      NET.ieee80211w == MGMT_FRAME_PROTECTION_OPTIONAL,
	      "WPA2 or better: PSK, PSK-SHA256, SAE on RSN only, then the connect");
	check(meet(0, 0, false, false) == any && NET.proto == WPA_PROTO_RSN,
	      "WPA2 or better: an open lookalike leaves it held (never open)");
	check(meet(0, 0, false, true) == any && NET.proto == WPA_PROTO_RSN && EVENTS == events,
	      "WPA2 or better: a WEP lookalike leaves it held, no event");
	check(meet(WPA_KEY_MGMT_PSK, 0, true, true) == WPA_KEY_MGMT_PSK && NET.key_mgmt == any &&
		      NET.proto == WPA_PROTO_RSN && EVENTS == events,
	      "WPA2 or better: a WPA2 access point joins with PSK");
	check(meet(0, 0, false, false) == any && NET.proto == WPA_PROTO_RSN,
	      "WPA2 or better: an open lookalike after it, still held");
	check(meet(WPA_KEY_MGMT_PSK | WPA_KEY_MGMT_SAE, mfpc, true, true) == (WPA_KEY_MGMT_PSK | WPA_KEY_MGMT_SAE),
	      "WPA2 or better: a WPA2/WPA3 access point offers both");
	check(meet(WPA_KEY_MGMT_SAE, mfpc | mfpr, true, true) == WPA_KEY_MGMT_SAE && NET.proto == WPA_PROTO_RSN,
	      "WPA2 or better: a WPA3 access point joins with SAE");
	config(WIFI_SECURITY_WPA2_AES, "password1");
	check(start(-1, 0) == BK_OK && NET.key_mgmt == any && NET.proto == WPA_PROTO_RSN &&
		      meet(0, 0, false, false) == any,
	      "WPA2 AES: held the same way");
	config(WIFI_SECURITY_WPA3_WPA2_MIXED, "");
	check(start(-1, 0) == BK_OK && NET.key_mgmt == WPA_KEY_MGMT_NONE && !s_sta_hold_unset,
	      "no password: not held (open, as the SDK does)");

	/* SAE only: SAE alone, protection required, against every BSS of its name */
	config(WIFI_SECURITY_WPA3_SAE, "password1");
	check(start(-1, 0) == BK_OK && CONNECTS == 1 && (s_wifi_state_bits & WIFI_STA_STARTED_BIT) &&
		      NET.key_mgmt == WPA_KEY_MGMT_SAE && NET.proto == WPA_PROTO_RSN &&
		      NET.ieee80211w == MGMT_FRAME_PROTECTION_REQUIRED,
	      "SAE only: SAE alone, protection required, then the connect");
	events = EVENTS;
	check(meet(WPA_KEY_MGMT_PSK, 0, true, true) == 0 && NET.key_mgmt == WPA_KEY_MGMT_SAE,
	      "SAE only: a WPA2-only lookalike shares no AKM (not selected)");
	check(meet(0, 0, false, false) == WPA_KEY_MGMT_SAE && NET.ieee80211w == MGMT_FRAME_PROTECTION_REQUIRED,
	      "SAE only: an open lookalike leaves it SAE, protection required");
	check(meet(0, 0, false, true) == WPA_KEY_MGMT_SAE && EVENTS == events,
	      "SAE only: a WEP lookalike leaves it SAE, no wrong-password event");
	check(meet(WPA_KEY_MGMT_PSK, 0, true, true) == 0, "SAE only: the WPA2-only lookalike again, after them");
	check(meet(WPA_KEY_MGMT_PSK | WPA_KEY_MGMT_SAE, mfpc, true, true) == WPA_KEY_MGMT_SAE &&
		      NET.ieee80211w == MGMT_FRAME_PROTECTION_REQUIRED && g_sta.cipher_suite == BK_SECURITY_TYPE_WPA3,
	      "SAE only: a WPA2/WPA3 access point joins with SAE alone");
	check(meet(WPA_KEY_MGMT_SAE, mfpc | mfpr, true, true) == WPA_KEY_MGMT_SAE, "SAE only: a WPA3 access point joins");
	check(meet(WPA_KEY_MGMT_PSK, 0, true, true) == 0 && g_sta.cipher_suite == BK_SECURITY_TYPE_WPA3,
	      "SAE only: a lookalike after it leaves the link's security as WPA3");

	/* a WPA3 password under 8 characters: a WPA2-only lookalike posts no wrong password (the setup goes on), and
	 * the WPA2/WPA3 and WPA3 access points still join */
	config(WIFI_SECURITY_WPA3_SAE, "pass123");
	events = EVENTS;
	check(start(-1, 0) == BK_OK && meet(WPA_KEY_MGMT_PSK, 0, true, true) == 0 && EVENTS == events,
	      "SAE only, 7 characters: a WPA2-only lookalike, no wrong password");
	check(meet(WPA_KEY_MGMT_PSK | WPA_KEY_MGMT_SAE, mfpc, true, true) == WPA_KEY_MGMT_SAE &&
		      meet(WPA_KEY_MGMT_SAE, mfpc | mfpr, true, true) == WPA_KEY_MGMT_SAE && EVENTS == events,
	      "SAE only, 7 characters: WPA2/WPA3 and WPA3 access points join");

	/* settings that don't take (wlan_sta_set()'s own requests, then the hold's key management, RSN-only proto and
	 * protection): nothing connects */
	static const fail_t sae[] = {
		{WLAN_STA_FIELD_PSK, 1, "SAE only: the passphrase fails: stopped, no connect"},
		{WLAN_STA_FIELD_KEY_MGMT, 1, "SAE only: wlan_sta_set's AKM fails: stopped, no connect"},
		{WLAN_STA_FIELD_KEY_MGMT, 2, "SAE only: the SAE-only AKM fails: stopped, no connect"},
		{WLAN_STA_FIELD_PROTO, 2, "SAE only: RSN only fails: stopped, no connect"},
		{WLAN_STA_FIELD_MFP, 1, "SAE only: protection required fails: stopped, no connect"},
	};
	failures(WIFI_SECURITY_WPA3_SAE, sae, sizeof(sae) / sizeof(sae[0]), 2);
	static const fail_t floor[] = {
		{WLAN_STA_FIELD_KEY_MGMT, 2, "WPA2 or better: the held AKMs fail: stopped, no connect"},
		{WLAN_STA_FIELD_PROTO, 2, "WPA2 or better: RSN only fails: stopped, no connect"},
		{WLAN_STA_FIELD_MFP, 1, "WPA2 or better: protection fails: stopped, no connect"},
	};
	failures(WIFI_SECURITY_WPA3_WPA2_MIXED, floor, sizeof(floor) / sizeof(floor[0]), 0);

	/* the next network, not held: back to both, protection optional; its failures are ignored, as before */
	config(WIFI_SECURITY_NONE, "password1");
	check(start(-1, 0) == BK_OK && NET.key_mgmt == any && NET.proto == (WPA_PROTO_WPA | WPA_PROTO_RSN) &&
		      NET.ieee80211w == MGMT_FRAME_PROTECTION_OPTIONAL,
	      "after them, a network not held: the SDK's settings again");
	check(start(WLAN_STA_FIELD_MFP, 1) == BK_OK && CONNECTS == 1 && !s_sta_hold_unset,
	      "a network not held: its failure ignored, as the SDK did");

	printf(FAILS ? "FAIL %d\n" : "PASS the SDK's held station config\n", FAILS);
	return FAILS != 0;
}
