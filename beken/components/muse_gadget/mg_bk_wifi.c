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
 * The gadget's Wi-Fi wired into the Muse Gadget layer (docs/wifi.md): the record's two usr_config sectors, the eyes'
 * link slot, and the console words (on a release build the Nordic UART takes them only from a central that proved it
 * holds the gadget's key, but for wifi? as the state alone: mg_bk_console.c):
 *   wifi?                    state, network, address, RSSI, the record, the VM session, the tunnel
 *   wifi join <ssid> [pass]  automation builds (CONFIG_MG_AUTOMATION): save a network first among the saved ones
 *                            and join it (quote a name with spaces: "my net"); the password is never echoed or logged
 *   wifi known               the saved networks, most recently joined first (names only)
 *   wifi forget [ssid]       forget one saved network, or all of them (the Muse endpoints stay)
 *   wifi scan                list the networks around
 *   wifi vm                  ask Muse for the account's VMs over this Wi-Fi with the device token
 *   wifi refresh             refresh the device token pair now (at most once a minute)
 *   wifi link [on|off]       the VM session's state; on (the default) or off for this boot
 * Link setup's Wi-Fi step (mg_bk_setup.c) uses components/mg_wifi directly (mg_wifi_setup_join, mg_wifi_scan
 * with its token, mg_wifi_save in its commit); the results go back to it through s_ops.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <components/log.h>
#include <os/os.h>
#include <modules/wifi.h>

#include "mg_wifi.h"

#include "mg_bk.h"
#include "mg_bk_priv.h"

#define TAG "mg.wifi"

static int fl_erase(void *ctx, uint32_t addr)
{
	(void)ctx;
	return mg_bk_flash_erase(addr, 4096);
}

static int fl_write(void *ctx, uint32_t addr, const void *data, uint32_t len)
{
	(void)ctx;
	return mg_bk_flash_write(addr, data, len);
}

static int fl_read(void *ctx, uint32_t addr, void *data, uint32_t len)
{
	(void)ctx;
	return mg_bk_flash_read(addr, data, len);
}

static void on_changed(const mg_wifi_status_t *st)
{
	mg_bk_ui_wifi(st->state == MG_WIFI_UP ? 2 : st->state == MG_WIFI_JOINING ? 1 : 0, st->rssi);
}

/* A voice turn streams (the mic is open, or Muse answers): a background reconnect waits. */
static bool busy(void)
{
	return mg_bk_turn_streaming();
}

static int access_token(char *out, size_t cap)
{
	return mg_bk_setup_access_token(out, cap);
}

static int random_bytes(uint8_t *out, size_t n)
{
	return mg_bk_random(out, n) ? 0 : -1;
}

/* The setup set's sequence when the token refresh read its pair (the refresh's own task reads and stores). */
static uint32_t s_pair_seq;

static int read_pair(char *access, size_t acap, char *refresh, size_t rcap)
{
	mg_lock();
	int rc = mg_bk_setup_read_pair(access, acap, refresh, rcap);
	s_pair_seq = mg_bk_setup_seq();
	mg_unlock();
	return rc;
}

/* The refreshed pair: one commit into the Link setup store (K and the flags kept) and its access_expires_at
 * into the command path's record (usr_config 9-10), under the lock, only into the set it was read from and in
 * place of the pair it was asked for (1: the set changed meanwhile, nothing stored). */
static int store_pair(const char *access, const char *refresh, uint64_t expires_at, const char *replaces)
{
	mg_lock();
	int rc = mg_bk_setup_seq() != s_pair_seq ? 1 : mg_cmd_store_pair(access, refresh, expires_at, replaces);
	mg_unlock();
	return rc;
}

static uint64_t unix_now(void)
{
	return mg_unix_ms_now() / 1000;
}

static int sdk_token(char *out, size_t cap)
{
	size_t n = 0;
	mg_lock();
	const char *t = mg_bk_store_sdk_token(&n);
	if (!t || n == 0 || n >= cap) {
		n = 0;
	} else {
		memcpy(out, t, n);
	}
	out[n] = 0;
	mg_unlock();
	return (int)n;
}

static mg_wifi_ops_t s_ops = {
	.flash = {.erase = fl_erase, .write = fl_write, .read = fl_read},
	.changed = on_changed,
	.setup_result = mg_bk_setup_wifi_result,
	.scan_result = mg_bk_setup_wifi_scan_result,
	.busy = busy,
	.set_up = mg_bk_set_up,
	.setup_gen = mg_bk_setup_owner_gen,
	.access_token = access_token,
	.random = random_bytes,
	.node_id = mg_bk_setup_stored_node_id,
	.read_pair = read_pair,
	.store_pair = store_pair,
	.sdk_token = sdk_token,
	.revoke_pair = mg_bk_setup_revoke,   /* the Forget, while the store holds that pair and no setup session is open */
	.setup_open = mg_bk_setup_open,
	.setup_unknown = mg_bk_setup_unknown,
	.owner_lock = mg_bk_setup_owner_lock,
	.owner_unlock = mg_bk_setup_owner_unlock,
	.unix_now = unix_now,
	.kick = mg_ble_kick,
	.safe = mg_bk_safe_mode,
};

static bool s_record;   /* the Wi-Fi record is loaded (mg_bk_wifi_load) */

/* Once the setup's journal settled at boot (mg_bk_setup_init), SAFE mode included: the Wi-Fi record without the radio,
 * so a setup's commit and a clear keep it with the set. A journal the boot couldn't settle leaves it alone. A record
 * that didn't load stays unloaded (never taken as empty): Link setup then offers no Wi-Fi step and loads it again at
 * its commit, which it refuses without it. */
void mg_bk_wifi_load(void)
{
	s_ops.flash.addr[0] = mg_bk_store_setup_slot(MG_BK_WIFI_SECTOR);
	s_ops.flash.addr[1] = mg_bk_store_setup_slot(MG_BK_WIFI_SECTOR + 1);
	int rc = mg_wifi_load(&s_ops);
	s_record = rc == 0;
	if (!s_record) {
		BK_LOGE(TAG, "the Wi-Fi record didn't load: %s\r\n", rc == -1 ? "no memory" : "its copies couldn't be read");
	}
}

bool mg_bk_wifi_record(void)
{
	return s_record;
}

void mg_bk_wifi_start(void)
{
	if (mg_bk_setup_journal_open() || mg_bk_setup_unpair_pending() || !s_record) {
		BK_LOGE(TAG, "Wi-Fi stays off this boot: %s\r\n", !s_record ? "its record isn't loaded"
							   : mg_bk_setup_journal_open() ? "a setup commit's Wi-Fi record isn't settled"
											: "an unpair is under way, or whether one is can't be read");
		return;
	}
	if (mg_wifi_start(&s_ops) != 0) {
		BK_LOGE(TAG, "Wi-Fi didn't start\r\n");
	}
}

static void say(void (*out)(const char *, void *), void *ctx, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

static void say(void (*out)(const char *, void *), void *ctx, const char *fmt, ...)
{
	char line[240];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line) - 2, fmt, ap);
	va_end(ap);
	strcat(line, "\r\n");
	out(line, ctx);
}

/* The next word of s (a "quoted" one may hold spaces) into w; returns what follows, or NULL with none. */
static const char *word(const char *s, char *w, size_t cap)
{
	size_t n = 0;
	while (*s == ' ') {
		s++;
	}
	if (!*s) {
		return NULL;
	}
	char end = ' ';
	if (*s == '"') {
		end = '"';
		s++;
	}
	while (*s && *s != end) {
		if (n + 1 < cap) {
			w[n++] = *s;
		}
		s++;
	}
	if (*s == '"') {
		s++;
	}
	w[n] = 0;
	return s;
}

static void status_line(void (*out)(const char *, void *), void *ctx)
{
	mg_wifi_status_t st;
	char nh[64];
	mg_wifi_status(&st);
	mg_wifi_endpoints(nh, sizeof(nh), NULL, 0);
	if (st.state == MG_WIFI_UP) {
		say(out, ctx, "@wifi up \"%s\" ip %s gw %s dns %s rssi %d ch %u up %u s, drops %u%s", st.ssid, st.ip, st.gw,
		    st.dns, st.rssi, st.channel, (unsigned)(st.up_ms / 1000), (unsigned)st.drops,
		    st.trial ? ", setup network (not stored yet)" : "");
	} else if (st.state == MG_WIFI_JOINING) {
		say(out, ctx, "@wifi joining \"%s\"%s, failures %u, last reason %d", st.ssid,
		    st.trial ? " (setup network)" : "", (unsigned)st.failures, st.last_reason);
	} else if (st.state == MG_WIFI_WAITING) {
		say(out, ctx, "@wifi waiting: \"%s\" next try in %u s, failures %u, last reason %d, drops %u", st.ssid,
		    (unsigned)((st.next_ms + 999) / 1000), (unsigned)st.failures, st.last_reason, (unsigned)st.drops);
	} else {
		say(out, ctx, "@wifi %s", mg_wifi_state_name(st.state));
	}
	say(out, ctx, "@wifi record: network %s (%u saved), Muse endpoints %s, Noise host %s", st.stored ? "stored" : "none",
	    (unsigned)st.known, st.endpoints ? "stored" : "default", nh);
	mg_wifi_link_t l;
	mg_wifi_link_status(&l);
	static const char *const phases[] = {"idle", "upgrading", "handshaking", "up"};
	if (!l.enabled) {
		say(out, ctx, "@wifi link: off (wifi link on)");
	} else if (l.phase == 3) {
		say(out, ctx, "@wifi link: up on %s (VM \"%s\") %u s: the VM session runs over Wi-Fi (vm? for its "
			      "registration); messages %u in, %u out, pings %u/%u",
		    l.host, l.vm_name, (unsigned)(l.up_ms / 1000), (unsigned)l.msgs_in, (unsigned)l.msgs_out, (unsigned)l.pings,
		    (unsigned)l.pongs);
	} else if (l.phase > 0 && l.phase < 3) {
		say(out, ctx, "@wifi link: %s with %s (try %u)", phases[l.phase], l.host, (unsigned)l.attempts);
	} else {
		say(out, ctx, "@wifi link: idle, tries %u, sessions %u%s%s%s", (unsigned)l.attempts, (unsigned)l.sessions,
		    l.why[0] ? ", last: " : "", l.why, l.next_ms ? " (next try soon)" : "");
	}
#if CONFIG_MG_HOME_TUNNEL
	mg_wifi_tunnel_t tn;
	mg_wifi_tunnel_status(&tn);
	if (!tn.started) {
		say(out, ctx, "@wifi tunnel: not started (it starts with the first VM session; never in SAFE mode)");
	} else {
		say(out, ctx, "@wifi tunnel: %s, opens %u, downs %u (keepalive timeouts %u); packets in %u (%u B), out %u (%u B), "
			      "dropped out %u, in %u; batches %u in, %u out; keepalives %u/%u",
		    tn.connected ? "up" : "down", (unsigned)tn.opens, (unsigned)tn.downs, (unsigned)tn.timeouts,
		    (unsigned)tn.rx_pkts, (unsigned)tn.rx_bytes, (unsigned)tn.tx_pkts, (unsigned)tn.tx_bytes,
		    (unsigned)tn.tx_dropped, (unsigned)tn.rx_dropped, (unsigned)tn.batches_in, (unsigned)tn.batches_out,
		    (unsigned)tn.pings, (unsigned)tn.pongs);
	}
#else
	say(out, ctx, "@wifi tunnel: not in this build (CONFIG_MG_HOME_TUNNEL)");
#endif
	mg_wifi_muse_t m;
	mg_wifi_muse_status(&m);
	if (m.state == MG_MUSE_OK) {
		say(out, ctx, "@wifi muse: reached %u s ago: %d VM%s, picked \"%s\" id %s",
		    (unsigned)((rtos_get_time() - m.at_ms) / 1000), m.vms, m.vms == 1 ? "" : "s", m.vm_name,
		    m.vm_id[0] ? m.vm_id : "-");
	} else {
		say(out, ctx, "@wifi muse: %s%s%s (HTTP %d)", mg_wifi_muse_state_name(m.state), m.note[0] ? ": " : "", m.note,
		    m.http);
	}
	if (m.refresh_last >= 0) {
		say(out, ctx, "@wifi token: last refresh %u s ago: %s; refreshed %u, refused %u, failed %u",
		    (unsigned)(m.refresh_ago_ms / 1000), mg_wifi_refresh_result_name(m.refresh_last), (unsigned)m.refreshes,
		    (unsigned)m.refresh_refused, (unsigned)m.refresh_failed);
	} else {
		say(out, ctx, "@wifi token: no refresh since the boot");
	}
}

/* The Wi-Fi record saves a network, or isn't known to save none (not loaded yet, or not this boot). Takes the Wi-Fi
 * component's lock, which nests inside mg_lock (a setup's commit saves the record under it). */
bool mg_bk_wifi_saved(void)
{
	return !s_record || mg_wifi_known_count() != 0;
}

/* wifi? for a central that hasn't passed its token proof: the state alone, no network, address or VM. */
void mg_bk_wifi_brief(void (*out)(const char *s, void *ctx), void *ctx)
{
	mg_wifi_status_t st;
	mg_wifi_status(&st);
	say(out, ctx, "@wifi %s", mg_wifi_state_name(st.state));
}

/* A word that changes Wi-Fi runs under mg_lock, so a Forget that lands meanwhile comes whole before or after it, and
 * not at all once the line's owner is gone (mg_bk_console_owner_ok). True: refused (said). */
static bool owner_gone(const char *verb, void (*out)(const char *, void *), void *ctx)
{
	if (mg_bk_console_owner_ok()) {
		return false;
	}
	say(out, ctx, "@wifi %s: the gadget's owner changed since this line came: refused", verb);
	return true;
}

bool mg_bk_wifi_console(const char *line, void (*out)(const char *s, void *ctx), void *ctx)
{
	if (strncmp(line, "wifi", 4) != 0 || (line[4] && line[4] != ' ' && line[4] != '?')) {
		return false;
	}
	const char *p = line + 4;
	char verb[12];
	if (*p == '?' || !(p = word(p, verb, sizeof(verb)))) {
		status_line(out, ctx);
		return true;
	}
	if (!strcmp(verb, "join")) {
#if CONFIG_MG_AUTOMATION
		char ssid[MGW_SSID_MAX + 2], pass[MGW_PASS_MAX + 2];
		pass[0] = 0;
		p = word(p, ssid, sizeof(ssid));
		if (p) {
			(void)word(p, pass, sizeof(pass));
		}
		if (!p) {
			say(out, ctx, "@wifi join <ssid> [password]");
		} else if (!mgw_ssid_ok(ssid) || !mgw_pass_ok(pass)) {
			say(out, ctx, "@wifi join refused: the name takes 1-32 bytes, the password 8-63 chars (or none)");
		} else {
			mg_lock();
			if (!owner_gone(verb, out, ctx)) {
				int rc = mg_wifi_set_network(ssid, pass);
				say(out, ctx, "@wifi join \"%s\" %s (password %s)", ssid, rc ? "FAILED to store" : "stored, joining",
				    pass[0] ? "set" : "none");
			}
			mg_unlock();
		}
		memset(pass, 0, sizeof(pass));
#else
		say(out, ctx, "@wifi join: automation builds only (set the network up in the Muse app)");
#endif
	} else if (!strcmp(verb, "forget")) {
		char ssid[MGW_SSID_MAX + 2] = "";
		if (p) {
			(void)word(p, ssid, sizeof(ssid));
		}
		mg_lock();
		if (!owner_gone(verb, out, ctx)) {
			if (!ssid[0]) {
				say(out, ctx, "@wifi forget %s", mg_wifi_forget() ? "FAILED" : "done: every saved network");
			} else {
				int rc = mg_wifi_forget_network(ssid);
				say(out, ctx, "@wifi forget \"%s\" %s", ssid, rc < 0 ? "FAILED" : rc ? "not saved" : "done");
			}
		}
		mg_unlock();
	} else if (!strcmp(verb, "known")) {
		static char names[MGW_KNOWN_MAX][MGW_SSID_MAX + 1];
		bool hidden[MGW_KNOWN_MAX];
		int n = mg_wifi_known(names, hidden, MGW_KNOWN_MAX);
		say(out, ctx, "@wifi known: %d saved (most recently joined first)", n);
		for (int i = 0; i < n; i++) {
			say(out, ctx, "@wifi known %d \"%s\"%s", i + 1, names[i], hidden[i] ? " hidden" : "");
		}
	} else if (!strcmp(verb, "link")) {
		char arg[8] = "";
		if (p) {
			(void)word(p, arg, sizeof(arg));
		}
		if (!strcmp(arg, "on") || !strcmp(arg, "off")) {
			mg_lock();
			if (!owner_gone(verb, out, ctx)) {
				mg_wifi_link_enable(arg[1] == 'n');
				say(out, ctx, "@wifi link %s", arg);
			}
			mg_unlock();
		} else {
			status_line(out, ctx);
		}
	} else if (!strcmp(verb, "refresh")) {
		mg_lock();
		if (!owner_gone(verb, out, ctx)) {
			say(out, ctx, mg_wifi_muse_refresh() == 0 ? "@wifi refresh: asking (the result follows in the log)"
								  : "@wifi refresh: couldn't start");
		}
		mg_unlock();
	} else if (!strcmp(verb, "vm")) {
		say(out, ctx, "@wifi vm %s", mg_wifi_muse_check() ? "unavailable" : "asking Muse (fetch_vms)");
	} else if (!strcmp(verb, "scan")) {
		say(out, ctx, "@wifi scan %s", mg_wifi_scan(-1) ? "unavailable (Wi-Fi off)" : "started");
	} else {
		say(out, ctx, "@wifi? | wifi join <ssid> [password] | wifi known | wifi forget [ssid] | wifi scan | wifi vm | "
			      "wifi refresh | wifi link [on|off]");
	}
	return true;
}
