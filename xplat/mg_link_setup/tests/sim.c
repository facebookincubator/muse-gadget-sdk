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
 * A host gadget for the end-to-end tests: the setup core, the token proof
 * and the two-slot store on a RAM flash, driven line by line on stdin by
 * test_e2e.py (the phone). Commands, one per line:
 *
 *   connect T | disconnect | mtu N | rx HEX | poll T | simpress
 *   press (mgls_press: the talk key) | presskey other|talk | gesture (mgls_confirm_gesture) | dismiss
 *   keydown (the key, or a touch, goes down now: polls see it up again only after its press is reported; a
 *   press, presskey or gesture passes the board's shown from the key's last up evidence)
 *   scan every|baseline|edge (the board samples its key at every poll, the default; only at the baseline and at
 *   "sample", as a slow or event-driven loop; or not at all, an edge-interrupt key passing shown at its down edge)
 *   sample | hide | show (the prompt drawing or covered: the board's shown is 0; visible again)
 *   promptgap MS|off (may_prompt) | setupmode 0|1 (a one-key board: setup_mode() set, answering this)
 *   setuphook off|on (the set_up hook NULL or set)
 *   badconfig (mgls_init() again without set_up: "R init RC"; the core then refuses every hello)
 *   nonce HEX (the next 16-byte random) | eph HEX (the next hello's key)
 *   again N (the next N notifications: no buffer) | notifyfail N
 *   flashfail N (the Nth flash operation from now fails, torn)
 *   deny N (refuse the next N workspace loans) | proof HEX | proofreset
 *   sdk TOKEN | nosdk | state | dump | read | abort | reboot | quit
 *   multiconn (notify_to: connection 0 as above, others print "O CONN HEX") | connect2 T | rx2 HEX | disconnect2
 *   (connection 2 through mgls_conn_*(); the plain commands are connection 0)
 *   Built with MGLS_ENABLE_WIFI (started with --wifi none|optional, --wifi-auth open,owe,psk,sae (or a raw mask such
 *   as 0x20), --wifi-ota):
 *   joinsync R,R.. (the next wifi_join() reports these itself) | wifi connected|failed|auth|ready [TOKEN] (mgls_wifi_progress(), the last join's token by default) |
 *   wififail REASON [TOKEN] (mgls_wifi_failed(), REASON a number) | scanresult [NETS] (mgls_wifi_scan_result(), the
 *   last scan's token: "R scan RC"; NETS "HEX,RSSI,SECURE;..", HEX a name's bytes, or "-" for none) | scantok TOKEN
 *   (the next scanresult's token instead) | scansync NETS (the next wifi_scan() answers itself) | scanfail (the next
 *   wifi_scan() returns nonzero, after any answer of its own)
 *
 * Output: "W join|tok=T|k=v|.." a wifi_join() and "W scan|tok=T" a wifi_scan(), "C|k=v|.." what a Wi-Fi build's
 * commit() got (values with '%', '|' and control bytes as %XX), "N hex" a notification, "E name" an event, "D" a disconnect the
 * core asked for (the sim then delivers it), "P hex" a token proof frame,
 * "S ..." state, "T ..." the stored set, "R status", "L ..." logs,
 * "X problem" a harness check failing (workspace not wiped, notification
 * longer than the MTU allows), "OK" after every command.
 */

/* arc4random_buf: glibc 2.36 and later declare it only with _DEFAULT_SOURCE,
 * which -std=c99 leaves off (older glibc gets the stand-in below). */
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE
#endif
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_link_setup.h"
#include "mg_token_proof.h"
#include "mgls_store.h"

#define SLOT 4096

static struct {
	uint8_t flash[2 * SLOT];
	int flash_fail; /* fail the Nth operation from now (0: off) */
	mglss_t store;
	mgls_t setup;
	mgtp_t proof;
	uint8_t nonce[16];
	bool nonce_set;
	int again, notifyfail, deny;
	bool disc_req;
	char sdk[256];
	bool sdk_set;
	void *ws;
	size_t ws_len;
	uint8_t addr[6];
	uint32_t now; /* the last poll's or connect's time */
#if MGLS_ENABLE_WIFI
	char joinsync[64], scansync[4096];
	uint32_t join_tok, scan_tok;
	int scan_rc;
	mgls_wifi_ap_t aps[64];
	char names[64][256];
#endif
	uint32_t shown;  /* the board's copy: mgls_prompt_seq() while its prompt is visible, else 0 */
	uint32_t up_seq; /* shown at the key's last up evidence */
	bool key_down;   /* keydown: no up sample until its press is reported */
	bool hidden;     /* hide: the prompt is drawing or covered */
	enum { SCAN_EVERY, SCAN_BASELINE, SCAN_EDGE } scan;
	uint32_t edge_seq; /* SCAN_EDGE: shown at the key's down edge */
} g;

static void hexout(const char *tag, const uint8_t *p, size_t n)
{
	printf("%s ", tag);
	for (size_t i = 0; i < n; i++) {
		printf("%02x", p[i]);
	}
	printf("\n");
}

static size_t unhex(const char *h, uint8_t *out, size_t cap)
{
	size_t n = strlen(h) / 2;

	if (n > cap) {
		n = cap;
	}
	for (size_t i = 0; i < n; i++) {
		unsigned int b;

		sscanf(&h[2 * i], "%2x", &b);
		out[i] = (uint8_t)b;
	}
	return n;
}

/* ---- the board's key (INTEGRATION.md section 5) -------------------------- */

/* After each poll, a hide or a show: shown follows mgls_prompt_seq() while the prompt is visible (0 while it is
 * drawing or covered); a new nonzero value is the baseline, the key read then. A scanning board samples it at every
 * poll too. */
static void board_after_poll(void)
{
	bool visible = !g.hidden && mgls_confirm_armed(&g.setup);
	uint32_t now = visible ? mgls_prompt_seq(&g.setup) : 0;
	bool baseline = now != 0 && now != g.shown;

	g.shown = now;
	if (g.shown == 0) {
		g.up_seq = 0; /* nothing kept while shown is 0: no up sample, no captured edge */
		g.edge_seq = 0;
	} else if (!g.key_down && (baseline || g.scan == SCAN_EVERY)) {
		g.up_seq = g.shown;
	}
}

/* A sample of the key now (a slow loop's scan). */
static void board_sample(void)
{
	if (!g.key_down) {
		g.up_seq = g.shown;
	}
}

/* Only the first down edge of a press: a bounce's edges keep its stamp. */
static void key_down(void)
{
	if (!g.key_down) {
		g.edge_seq = g.shown;
	}
	g.key_down = true;
}

/* What a press reported now passes: a scanned key's last up sample; an edge-interrupt key's shown at its down edge
 * (keydown, or now). */
static uint32_t press_up(void)
{
	if (g.scan == SCAN_EDGE) {
		return g.key_down ? g.edge_seq : g.shown;
	}
	return g.up_seq;
}

/* The reported press's key is up again: the next scan sees it up. */
static void released(void)
{
	g.key_down = false;
}

/* ---- flash -------------------------------------------------------------- */

static bool flash_fault(void)
{
	if (g.flash_fail > 0 && --g.flash_fail == 0) {
		printf("L flash fault injected\n");
		return true;
	}
	return false;
}

static int fl_erase(void *ctx, uint32_t addr, uint32_t len)
{
	(void)ctx;
	if (flash_fault()) {
		memset(&g.flash[addr], 0xFF, len / 2);
		return -1;
	}
	memset(&g.flash[addr], 0xFF, len);
	return 0;
}

static int fl_write(void *ctx, uint32_t addr, const void *data, uint32_t len)
{
	const uint8_t *p = data;

	(void)ctx;
	if (flash_fault()) {
		len /= 2;
		for (uint32_t i = 0; i < len; i++) {
			g.flash[addr + i] &= p[i];
		}
		return -1;
	}
	for (uint32_t i = 0; i < len; i++) {
		g.flash[addr + i] &= p[i];
	}
	return 0;
}

static int fl_read(void *ctx, uint32_t addr, void *data, uint32_t len)
{
	(void)ctx;
	memcpy(data, &g.flash[addr], len);
	return 0;
}

static const mglss_flash_t FLASH = {NULL, {0, SLOT}, SLOT, fl_erase, fl_write, fl_read};

/* ---- platform ----------------------------------------------------------- */

#if defined(__GLIBC__) && (__GLIBC__ < 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ < 36)) /* no arc4random_buf before glibc 2.36 */
#include <sys/random.h>
static void arc4random_buf(void *buf, size_t n)
{
	for (uint8_t *p = buf; n;) {
		size_t k = n < 256 ? n : 256;
		if (getentropy(p, k) != 0)
			abort();
		p += k;
		n -= k;
	}
}
#endif

static int sim_random(void *ctx, uint8_t *out, size_t len)
{
	(void)ctx;
	if (len == 16 && g.nonce_set) {
		memcpy(out, g.nonce, 16);
		g.nonce_set = false;
		return 0;
	}
	arc4random_buf(out, len);
	return 0;
}

static void *sim_borrow(void *ctx, size_t need)
{
	(void)ctx;
	if (g.ws != NULL) {
		printf("X borrow while lent\n");
		return NULL;
	}
	if (g.deny > 0) {
		g.deny--;
		printf("E borrow_denied\n");
		return NULL;
	}
	/* Exactly the size asked for, so ASan sees any overrun, filled with
	 * garbage so nothing relies on zeroed memory. */
	g.ws = malloc(need);
	g.ws_len = need;
	memset(g.ws, 0xA5, need);
	printf("E borrow\n");
	return g.ws;
}

static void sim_release(void *ctx, void *ws)
{
	const uint8_t *p = ws;

	(void)ctx;
	if (ws != g.ws) {
		printf("X release of a foreign pointer\n");
		return;
	}
	for (size_t i = 0; i < g.ws_len; i++) {
		if (p[i] != 0) {
			printf("X workspace not wiped at %zu\n", i);
			break;
		}
	}
	free(ws);
	g.ws = NULL;
	printf("E release\n");
}

static int sim_notify(void *ctx, const uint8_t *data, size_t len)
{
	(void)ctx;
	if (g.again > 0) {
		g.again--;
		return MGLS_AGAIN;
	}
	if (g.notifyfail > 0) {
		g.notifyfail--;
		return -1;
	}
	if (len > (size_t)g.setup.mtu - 3) {
		printf("X notification of %zu bytes over MTU %u\n", len, g.setup.mtu);
	}
	hexout("N", data, len);
	return MGLS_OK;
}

/* notify_to ("multiconn"): connection 0 is the phone the tests drive (as notify), another prints "O". */
static int sim_notify_to(void *ctx, uint16_t conn, const uint8_t *data, size_t len)
{
	if (conn == 0) {
		return sim_notify(ctx, data, len);
	}
	printf("O %u ", (unsigned)conn);
	for (size_t i = 0; i < len; i++) {
		printf("%02x", data[i]);
	}
	printf("\n");
	return MGLS_OK;
}

static void sim_disconnect(void *ctx)
{
	(void)ctx;
	printf("D\n");
	g.disc_req = true;
}

#if MGLS_ENABLE_WIFI
/* A field's value: "-" for NULL; '%', '|' and control bytes as %XX, so any value parses. */
static void field_value(const char *v)
{
	if (v == NULL) {
		printf("-");
		return;
	}
	for (; *v != '\0'; v++) {
		unsigned char c = (unsigned char)*v;

		if (c == '%' || c == '|' || c < 0x20 || c == 0x7F) {
			printf("%%%02x", c);
		} else {
			putchar(c);
		}
	}
}

/* What the core passed with the Wi-Fi option: "|k=v" fields (field_value()). */
static void wifi_fields(const char *tag, const mgls_credentials_t *c)
{
	const char *const v[] = {c->ssid, c->password, c->username, c->api_url, c->api_url_v2,
				 c->noise_host, c->preferred_vm_id, c->ota_url};
	const char *const k[] = {"ssid", "password", "username", "api_url", "api_url_v2",
				 "noise_host", "vm", "ota_url"};

	printf("%s|k=%d|flags=%u|access=%zu|refresh=%zu|auth=%u|ota_force=%d", tag, c->k != NULL, c->flags,
	       c->access_len, c->refresh_len, c->auth, c->ota_force);
	for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
		printf("|%s=", k[i]);
		field_value(v[i]);
	}
	printf("\n");
}
#endif

static int sim_commit(void *ctx, const mgls_credentials_t *c)
{
	(void)ctx;
#if MGLS_ENABLE_WIFI
	wifi_fields("C", c);
#endif
	return mglss_commit(&g.store, c);
}

#if MGLS_ENABLE_WIFI
static const char *const WIFI_REPORT[] = {"", "connected", "failed", "auth", "ready"};

static int wifi_report_named(const char *name)
{
	for (int i = 1; i < (int)(sizeof(WIFI_REPORT) / sizeof(WIFI_REPORT[0])); i++) {
		if (strcmp(name, WIFI_REPORT[i]) == 0) {
			return i;
		}
	}
	return 0;
}

static int sim_wifi_join(void *ctx, uint32_t token, const mgls_credentials_t *r)
{
	char tag[32];

	(void)ctx;
	g.join_tok = token;
	snprintf(tag, sizeof(tag), "W join|tok=%lu", (unsigned long)token);
	wifi_fields(tag, r);
	/* A board whose join reports at once, from inside the call. */
	for (char *p = strtok(g.joinsync, ","); p != NULL; p = strtok(NULL, ",")) {
		mgls_wifi_progress(&g.setup, token, (enum mgls_wifi_progress)wifi_report_named(p));
	}
	g.joinsync[0] = '\0';
	return 0;
}

/* A scan's networks, "HEX,RSSI,SECURE;.." (HEX: the name's bytes, maybe none; SECURE 0 or 1), into g.aps; "-" or
 * nothing: none. The count. */
static size_t scan_entries(const char *arg)
{
	size_t n = 0;

	for (const char *p = arg; *p != '\0' && strcmp(p, "-") != 0 && n < sizeof(g.aps) / sizeof(g.aps[0]); n++) {
		const char *comma = strchr(p, ',');
		size_t len = comma != NULL ? (size_t)(comma - p) / 2 : 0;
		int rssi = 0, secure = 0;

		if (comma == NULL || len >= sizeof(g.names[0])) {
			break;
		}
		for (size_t i = 0; i < len; i++) {
			unsigned int b;

			sscanf(&p[2 * i], "%2x", &b);
			g.names[n][i] = (char)b;
		}
		sscanf(comma + 1, "%d,%d", &rssi, &secure);
		g.aps[n].ssid = g.names[n];
		g.aps[n].ssid_len = (uint8_t)len;
		g.aps[n].rssi = (int8_t)rssi;
		g.aps[n].secure = secure != 0;
		p = strchr(comma + 1, ';');
		p = p != NULL ? p + 1 : "";
	}
	return n;
}

static int sim_scan_result(uint32_t token, const char *arg)
{
	size_t n = scan_entries(arg);

	return mgls_wifi_scan_result(&g.setup, token, n ? g.aps : NULL, n);
}

static int sim_wifi_scan(void *ctx, uint32_t token)
{
	(void)ctx;
	g.scan_tok = token;
	printf("W scan|tok=%lu\n", (unsigned long)token);
	if (g.scansync[0] != '\0') {
		printf("R scan %d\n", sim_scan_result(token, g.scansync));
		g.scansync[0] = '\0';
	}
	int rc = g.scan_rc;

	g.scan_rc = 0;
	return rc;
}
#endif

static int sim_erase(void *ctx)
{
	(void)ctx;
	return mglss_erase(&g.store);
}

static const char *sim_sdk_token(void *ctx, size_t *len)
{
	(void)ctx;
	if (!g.sdk_set) {
		*len = 0;
		return NULL;
	}
	*len = strlen(g.sdk);
	return g.sdk;
}

static const char *const EVENTS[] = {
	"",          "session_started", "confirm_armed",  "confirmed", "no_sdk_token",
	"timeout",   "provisioned",     "storage_failed", "unpaired",  "session_ended",
};

/* "setupmode 0|1": a one-key board (setup_mode() set), in setup mode or not. As the board does, setup mode ends at
 * the confirmed re-setup or 5 min after it began. */
#define SIM_SETUP_MODE_MS (5u * 60u * 1000u)
static bool g_setup_mode;
static uint32_t g_setup_mode_at;

static void sim_event(void *ctx, enum mgls_event ev)
{
	(void)ctx;
	printf("E %s\n", (unsigned)ev < sizeof(EVENTS) / sizeof(EVENTS[0]) ? EVENTS[ev] : "?");
	if (ev == MGLS_EV_CONFIRMED && mglss_set_up(&g.store)) {
		g_setup_mode = false; /* setup mode ends at the confirmed re-setup */
	}
	if (ev == MGLS_EV_PROVISIONED) {
		/* Contract 7: proof state on a live connection resets at the commit. */
		mgtp_reset(&g.proof);
	}
}

static bool sim_set_up(void *ctx)
{
	(void)ctx;
	return mglss_set_up(&g.store);
}

/* A release build's rule (MGLS_RESETUP_PROMPT_MS), or the gap the test sets ("promptgap MS"; "promptgap off" is the
 * test build's hands-free default, MGLS_HOOK_TEST_DEFAULT(may_prompt), as at start). */
static uint32_t g_prompt_gap;


static bool sim_setup_mode(void *ctx)
{
	(void)ctx;
	return g_setup_mode && g.now - g_setup_mode_at < SIM_SETUP_MODE_MS;
}

static bool sim_may_prompt(void *ctx, uint32_t since_ms)
{
	bool ok = since_ms >= g_prompt_gap;

	(void)ctx;
	if (since_ms == MGLS_NO_PROMPT) {
		printf("M since=none ok=%d\n", ok);
	} else {
		printf("M since=%lu ok=%d\n", (unsigned long)since_ms, ok);
	}
	return ok;
}

static void sim_log(void *ctx, const char *fmt, long a, long b)
{
	(void)ctx;
	printf("L ");
	printf(fmt, a, b);
	printf("\n");
}

static mgls_config_t cfg = {
	.bd_addr = g.addr,
	.firmware_version = "1.0.0",
	.mgcommands = 1,
	.borrow = sim_borrow,
	.release = sim_release,
	.notify = sim_notify,
	.disconnect = sim_disconnect,
	.random = sim_random,
	.commit = sim_commit,
	.erase = sim_erase,
	.sdk_token = sim_sdk_token,
	.event = sim_event,
	.log = sim_log,
	.set_up = sim_set_up,
	.may_prompt = MGLS_HOOK_TEST_DEFAULT(may_prompt), /* "promptgap MS": the rate as a release build's */
#if MGLS_ENABLE_WIFI
	.wifi_join = sim_wifi_join,
	.wifi_scan = sim_wifi_scan,
#endif
};

/* ---- token proof platform ------------------------------------------------ */

static int tp_get_k(void *ctx, uint8_t k[32])
{
	(void)ctx;
	return mglss_get_k(&g.store, k);
}

static int tp_send(void *ctx, const uint8_t *frame, size_t len)
{
	(void)ctx;
	hexout("P", frame, len);
	return 0;
}

static int tp_clear(void *ctx)
{
	(void)ctx;
	printf("E cleared\n");
	return mglss_erase(&g.store);
}

static const mgtp_platform_t TP = {NULL, tp_get_k, sim_random, tp_send, tp_clear};

/* ---- main ---------------------------------------------------------------- */

static void after_call(void)
{
	if (g.disc_req) {
		g.disc_req = false;
		mgls_disconnected(&g.setup);
		mgtp_reset(&g.proof);
	}
}

static void boot(void)
{
	if (mglss_load(&g.store, &FLASH) != 0) {
		printf("L store load: flash error\n");
	}
	if (mgls_init(&g.setup, &cfg) != MGLS_OK) {
		printf("L mgls_init: MGLS_E_CONFIG\n");
	}
	mgtp_init(&g.proof, &TP);
}

static void usage(void)
{
	fprintf(stderr, "sim [--addr HEX12] [--node S] [--device S] [--mac S] [--fw S] "
			"[--no-mgcommands] [--sdk TOKEN] [--wifi MODE] [--wifi-auth K,K..] [--wifi-ota]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	static char line[16384];

	memcpy(g.addr, "\x02\x00\x00\x00\x00\x01", 6);
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--addr") == 0 && i + 1 < argc) {
			unhex(argv[++i], g.addr, 6);
		} else if (strcmp(argv[i], "--node") == 0 && i + 1 < argc) {
			cfg.node_id = argv[++i];
		} else if (strcmp(argv[i], "--device") == 0 && i + 1 < argc) {
			cfg.device_id = argv[++i];
		} else if (strcmp(argv[i], "--mac") == 0 && i + 1 < argc) {
			cfg.mac = argv[++i];
		} else if (strcmp(argv[i], "--fw") == 0 && i + 1 < argc) {
			cfg.firmware_version = argv[++i];
		} else if (strcmp(argv[i], "--no-mgcommands") == 0) {
			cfg.mgcommands = 0;
#if MGLS_ENABLE_WIFI
		} else if (strcmp(argv[i], "--wifi") == 0 && i + 1 < argc) {
			i++;
			cfg.wifi = strcmp(argv[i], "optional") == 0 ? MGLS_WIFI_OPTIONAL : MGLS_WIFI_NONE;
		} else if (strcmp(argv[i], "--wifi-ota") == 0) {
			cfg.wifi_ota = 1;
		} else if (strcmp(argv[i], "--wifi-auth") == 0 && i + 1 < argc) {
			static const char *const kinds[] = {"", "open", "owe", "psk", "sae"};

			for (char *p = strtok(argv[++i], ","); p != NULL; p = strtok(NULL, ",")) {
				for (unsigned k = 1; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
					if (strcmp(p, kinds[k]) == 0) {
						cfg.wifi_auth = (uint8_t)(cfg.wifi_auth | MGLS_WIFI_AUTH_BIT(k));
					}
				}
				if (p[0] >= '0' && p[0] <= '9') { /* a raw mask, e.g. a bit of no kind */
					cfg.wifi_auth = (uint8_t)(cfg.wifi_auth | strtoul(p, NULL, 0));
				}
			}
#endif
		} else if (strcmp(argv[i], "--sdk") == 0 && i + 1 < argc) {
			snprintf(g.sdk, sizeof(g.sdk), "%s", argv[++i]);
			g.sdk_set = true;
		} else {
			usage();
		}
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	memset(g.flash, 0xFF, sizeof(g.flash));
	boot();

	while (fgets(line, sizeof(line), stdin)) {
		char *arg;
		static uint8_t buf[8192];

		line[strcspn(line, "\r\n")] = '\0';
		arg = strchr(line, ' ');
		if (arg) {
			*arg++ = '\0';
		} else {
			arg = line + strlen(line);
		}
		if (strcmp(line, "connect") == 0) {
			g.now = (uint32_t)strtoul(arg, NULL, 10);
			mgls_connected(&g.setup, g.now);
			mgtp_reset(&g.proof);
		} else if (strcmp(line, "disconnect") == 0) {
			mgls_disconnected(&g.setup);
			mgtp_reset(&g.proof);
		} else if (strcmp(line, "mtu") == 0) {
			mgls_mtu_changed(&g.setup, (uint16_t)atoi(arg));
		} else if (strcmp(line, "rx") == 0) {
			size_t n = unhex(arg, buf, sizeof(buf));

			mgls_rx(&g.setup, buf, n);
		} else if (strcmp(line, "poll") == 0) {
			g.now = (uint32_t)strtoul(arg, NULL, 10);
			mgls_poll(&g.setup, g.now);
			board_after_poll();
		} else if (strcmp(line, "keydown") == 0) {
			key_down();
		} else if (strcmp(line, "scan") == 0) {
			g.scan = strcmp(arg, "baseline") == 0 ? SCAN_BASELINE
				 : strcmp(arg, "edge") == 0   ? SCAN_EDGE
							      : SCAN_EVERY;
		} else if (strcmp(line, "sample") == 0) {
			board_sample();
		} else if (strcmp(line, "hide") == 0) {
			g.hidden = true;
			board_after_poll();
		} else if (strcmp(line, "show") == 0) {
			g.hidden = false;
			board_after_poll();
		} else if (strcmp(line, "presskey") == 0) {
			uint32_t up = press_up();

			printf("R press %d\n", (int)mgls_press_key(&g.setup,
								    strcmp(arg, "talk") == 0 ? MGLS_KEY_TALK : MGLS_KEY_OTHER,
								    up));
			released();
		} else if (strcmp(line, "setupmode") == 0) {
			g_setup_mode = atoi(arg) != 0;
			g_setup_mode_at = g.now;
			cfg.setup_mode = sim_setup_mode;
		} else if (strcmp(line, "multiconn") == 0) {
			cfg.notify_to = sim_notify_to;
		} else if (strcmp(line, "connect2") == 0) {
			mgls_conn_connected(&g.setup, 2, (uint32_t)strtoul(arg, NULL, 10));
		} else if (strcmp(line, "rx2") == 0) {
			size_t n2 = unhex(arg, buf, sizeof(buf));

			mgls_conn_rx(&g.setup, 2, buf, n2);
		} else if (strcmp(line, "disconnect2") == 0) {
			mgls_conn_disconnected(&g.setup, 2);
		} else if (strcmp(line, "press") == 0) {
			uint32_t up = press_up();

			printf("R press %d\n", (int)mgls_press(&g.setup, up));
			released();
		} else if (strcmp(line, "dismiss") == 0) {
			printf("R dismiss %d\n", mgls_dismiss(&g.setup) ? 1 : 0);
		} else if (strcmp(line, "gesture") == 0) {
			uint32_t up = press_up();

			printf("R gesture %d\n", mgls_confirm_gesture(&g.setup, up) ? 1 : 0);
			released();
		} else if (strcmp(line, "simpress") == 0) {
#if defined(MGLS_ENABLE_SIMULATED_PRESS)
			printf("R press %d\n", (int)mgls_simulated_press(&g.setup));
#else
			printf("X simulated press not compiled in\n");
#endif
		} else if (strcmp(line, "nonce") == 0) {
			unhex(arg, g.nonce, 16);
			g.nonce_set = true;
		} else if (strcmp(line, "eph") == 0) {
			uint8_t d[32];

			unhex(arg, d, 32);
			mgls_test_set_ephemeral(d);
		} else if (strcmp(line, "again") == 0) {
			g.again = atoi(arg);
		} else if (strcmp(line, "setuphook") == 0) {
			cfg.set_up = strcmp(arg, "off") == 0 ? NULL : sim_set_up;
		} else if (strcmp(line, "promptgap") == 0) {
			if (strcmp(arg, "off") == 0) {
				cfg.may_prompt = MGLS_HOOK_TEST_DEFAULT(may_prompt);
			} else {
				g_prompt_gap = (uint32_t)strtoul(arg, NULL, 10);
				cfg.may_prompt = sim_may_prompt;
			}
		} else if (strcmp(line, "notifyfail") == 0) {
			g.notifyfail = atoi(arg);
		} else if (strcmp(line, "flashfail") == 0) {
			g.flash_fail = atoi(arg);
		} else if (strcmp(line, "deny") == 0) {
			g.deny = atoi(arg);
		} else if (strcmp(line, "proof") == 0) {
			size_t n = unhex(arg, buf, sizeof(buf));

			mgtp_rx(&g.proof, buf, n);
		} else if (strcmp(line, "proofreset") == 0) {
			mgtp_reset(&g.proof);
		} else if (strcmp(line, "sdk") == 0) {
			snprintf(g.sdk, sizeof(g.sdk), "%s", arg);
			g.sdk_set = true;
		} else if (strcmp(line, "nosdk") == 0) {
			g.sdk_set = false;
		} else if (strcmp(line, "state") == 0) {
			int blank = 1;
			int other = g.store.cur == 0 ? 1 : 0;

			for (int i = 0; i < SLOT; i++) {
				if (g.flash[other * SLOT + i] != 0xFF) {
					blank = 0;
				}
			}
			printf("S armed=%d prompt=%u active=%d idle=%d ws=%d setup=%d seq=%u wifi_skipped=%d "
			       "other_blank=%d matched=%d\n",
			       mgls_confirm_armed(&g.setup), (unsigned)mgls_prompt_seq(&g.setup),
			       mgls_session_active(&g.setup),
			       mgls_idle(&g.setup), g.ws != NULL, mglss_set_up(&g.store),
			       (unsigned)g.store.seq,
			       (g.store.flags & MGLS_CRED_WIFI_SKIPPED) != 0, blank,
			       mgtp_matched(&g.proof));
		} else if (strcmp(line, "node") == 0) {
			char id[MGLS_ID_MAX + 1];

			if (!mglss_set_up(&g.store) || mgls_stored_node_id(&cfg, mglss_flags(&g.store), id) < 0) {
				printf("I none\n");
			} else {
				printf("I %s\n", id);
			}
		} else if (strcmp(line, "dump") == 0) {
			static char tok[4096];
			uint8_t k[32];
			size_t n;

			if (!mglss_set_up(&g.store)) {
				printf("T none\n");
			} else {
				(void)mglss_get_k(&g.store, k);
				hexout("T k", k, 32);
				(void)mglss_read_token(&g.store, false, tok, sizeof(tok), &n);
				hexout("T access", (const uint8_t *)tok, n);
				(void)mglss_read_token(&g.store, true, tok, sizeof(tok), &n);
				hexout("T refresh", (const uint8_t *)tok, n);
			}
		} else if (strcmp(line, "read") == 0) {
			char st[80];
			size_t n = mgls_read_status(&g.setup, st, sizeof(st) - 1);

			st[n] = '\0';
			printf("R %s\n", st);
		} else if (strcmp(line, "abort") == 0) {
			mgls_abort(&g.setup);
		} else if (strcmp(line, "badconfig") == 0) {
			/* A board's glue without set_up(): mgls_init() refuses it and the core fails closed. */
			cfg.set_up = NULL;
			printf("R init %d\n", mgls_init(&g.setup, &cfg));
			cfg.set_up = sim_set_up;
		} else if (strcmp(line, "reboot") == 0) {
			if (g.ws != NULL) {
				mgls_abort(&g.setup);
			}
			boot();
#if MGLS_ENABLE_WIFI
		} else if (strcmp(line, "joinsync") == 0) {
			snprintf(g.joinsync, sizeof(g.joinsync), "%s", arg);
		} else if (strcmp(line, "scansync") == 0) {
			snprintf(g.scansync, sizeof(g.scansync), "%s", arg);
		} else if (strcmp(line, "scanfail") == 0) {
			g.scan_rc = -1;
		} else if (strcmp(line, "wifi") == 0 || strcmp(line, "wififail") == 0) {
			char *tok = strchr(arg, ' ');
			uint32_t t = g.join_tok;

			if (tok != NULL) {
				*tok++ = '\0';
				t = (uint32_t)strtoul(tok, NULL, 10);
			}
			if (line[4] == '\0') {
				mgls_wifi_progress(&g.setup, t, (enum mgls_wifi_progress)wifi_report_named(arg));
			} else {
				mgls_wifi_failed(&g.setup, t, (enum mgls_wifi_reason)atoi(arg));
			}
		} else if (strcmp(line, "scantok") == 0) {
			g.scan_tok = (uint32_t)strtoul(arg, NULL, 10);
		} else if (strcmp(line, "scanresult") == 0) {
			printf("R scan %d\n", sim_scan_result(g.scan_tok, arg));
#endif
		} else if (strcmp(line, "quit") == 0) {
			break;
		} else {
			printf("X unknown command %s\n", line);
		}
		after_call();
		printf("OK\n");
	}
	if (g.ws != NULL) {
		mgls_abort(&g.setup);
	}
	return 0;
}
