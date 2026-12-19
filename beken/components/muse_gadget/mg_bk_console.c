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
 * Console words, on the UART shell (`ap_cmd <word>` through the CP's shell)
 * and the Nordic UART, one line each:
 *   mg                 status
 *   sdktoken <token>   store the Muse Gadgets SDK token (never echoed; the wired console only)
 *   sdktoken?          whether one is stored: its length and a SHA-256 prefix
 *   mg.clear           forget the Link setup set (back to not set up)
 *   vol [0-100]        the speaker level
 *   ota?               firmware updates: the running image, progress
 *   wifi ...           Wi-Fi (mg_bk_wifi.c)
 *   mg.reboot          restart
 * Bench builds (CONFIG_MG_AUTOMATION) add:
 *   pair.confirm       confirm a waiting pairing prompt, as a key press would
 *   ble pause [secs|0] hold the phone off (600 s default) so a bench tool can connect
 * Over the Nordic UART a release build takes only the status words (mg, ota?, and wifi? as the state alone) from
 * a central that hasn't passed this connection's token proof, set up or not: nothing that changes state, and no
 * network, VM or token details, before the proof.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <components/log.h>
#include <components/system.h>
#include <os/mem.h>
#include <os/os.h>

#include "bk_private/bk_cli.h"

#include "mg_bk.h"
#include "mg_bk_priv.h"
#include "mg_smp_backend.h"

static void say(void (*out)(const char *, void *), void *ctx, const char *fmt, ...)
	__attribute__((format(printf, 3, 4)));

static void say(void (*out)(const char *, void *), void *ctx, const char *fmt, ...)
{
	char line[256];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line) - 2, fmt, ap);
	va_end(ap);
	strcat(line, "\r\n");
	out(line, ctx);
}

#define EXT_MAX 8
static bool (*s_ext[EXT_MAX])(const char *line);
/* The task running a Nordic UART line (the BLE worker), while it runs: a wired line handled meanwhile on the shell's
 * task never reads as the Nordic UART's, nor the other way round. And the setup its central's proof was read under. */
static beken_thread_t *volatile s_nus_task;
static uint32_t s_nus_gen;

/* Each component adds its own words (tried in the order added). */
void mg_bk_console_set_ext(bool (*line)(const char *line))
{
	for (int i = 0; i < EXT_MAX; i++) {
		if (!s_ext[i] || s_ext[i] == line) {
			s_ext[i] = line;
			return;
		}
	}
}

static bool ext_line(const char *line)
{
	for (int i = 0; i < EXT_MAX && s_ext[i]; i++) {
		if (s_ext[i](line)) {
			return true;
		}
	}
	return false;
}

bool mg_bk_console_from_nus(void)
{
	beken_thread_t *t = s_nus_task;
	return t && t == rtos_get_current_thread();
}

bool mg_bk_console_owner_ok(void)
{
	return !mg_bk_console_from_nus() || mg_bk_setup_owner_gen() == s_nus_gen;
}

/* "<n> chars, sha256 1a2b3c4d": tells tokens apart without showing any of one. */
static void token_id(const char *t, size_t n, char *out, size_t cap)
{
	uint64_t ctx[(MG_SMP_SHA256_CTX_SIZE + 7) / 8];
	uint8_t h[32];
	mg_smp_sha256_init(ctx);
	mg_smp_sha256_update(ctx, (const uint8_t *)t, (uint32_t)n);
	mg_smp_sha256_final(ctx, h);
	snprintf(out, cap, "%u chars, sha256 %02x%02x%02x%02x", (unsigned)n, h[0], h[1], h[2], h[3]);
}

static bool status_word(const char *line)
{
	return !strcmp(line, "mg") || !strcmp(line, "mg?") || !strcmp(line, "ota?") || !strcmp(line, "wifi?");
}

static void console_line(const char *line, bool nus, void (*out)(const char *s, void *ctx), void *ctx)
{
	while (*line == ' ' || *line == '>') {
		line++;
	}
	if (!strcmp(line, "mg") || !strcmp(line, "mg?")) {
		char s[200];
		mg_bk_ble_status(s, sizeof(s));
		say(out, ctx, "@mg %s, fw %s, speaker %u%s", s, MG_BK_FW_VERSION, mg_bk_speaker_volume(),
		    mg_bk_setup_storage_fault() ? ", storage fault: can't be set up (docs/storage.md)" : "");
	} else if (!strncmp(line, "sdktoken ", 9) && nus) {
		say(out, ctx, "@sdktoken: the wired console only");
	} else if (!strncmp(line, "sdktoken ", 9)) {
		const char *t = line + 9;
		size_t n = strlen(t);
		char id[48];
		int rc = mg_bk_store_set_sdk_token(t, n);
		token_id(t, n, id, sizeof(id));
		say(out, ctx, "@sdktoken %s (%s)", rc ? "FAILED" : "stored", id);
	} else if (!strcmp(line, "sdktoken?")) {
		size_t n;
		char id[48];
		const char *t = mg_bk_store_sdk_token(&n);
		if (t) {
			token_id(t, n, id, sizeof(id));
			say(out, ctx, "@sdktoken present (%s)", id);
		} else {
			say(out, ctx, "@sdktoken absent");
		}
#if CONFIG_MG_AUTOMATION
	} else if (!strcmp(line, "pair.confirm")) {
		say(out, ctx, "@pair.confirm %s", mg_bk_setup_simulated_press() ? "confirmed" : "none");
#endif
	} else if (!strcmp(line, "mg.clear")) {
		mg_lock();
		int rc = mg_bk_console_owner_ok() ? mg_bk_setup_forget() : 1;
		mg_unlock();
		say(out, ctx, rc > 0 ? "@mg.clear: the gadget's owner changed since this line came: refused"
			      : rc == -1 ? "@mg.clear under way: the set proves nothing, and it finishes on its own"
			      : rc ? "@mg.clear FAILED: the set and the networks are still stored" : "@mg.clear done");
	} else if (!strncmp(line, "vol", 3) && (line[3] == 0 || line[3] == ' ')) {
		bool ok = true;
		if (line[3] == ' ') {
			int v = atoi(line + 4);
			mg_lock();   /* the level is stored as the owner's: never a former owner's line's, after the change */
			ok = mg_bk_console_owner_ok();
			if (ok) {
				mg_bk_set_speaker_volume((uint8_t)(v < 0 ? 0 : v > 100 ? 100 : v), true);
				mg_proto_report_setting(mg_proto_get(), mg_setting_parameter_speaker_volume);
			}
			mg_unlock();
		}
		if (ok) {
			say(out, ctx, "@vol %u", mg_bk_speaker_volume());
		} else {
			say(out, ctx, "@vol: the gadget's owner changed since this line came: refused");
		}
	} else if (!strcmp(line, "ota?")) {
		char s[220];
		mg_bk_smp_status(s, sizeof(s));
		say(out, ctx, "@ota %s", s);
#if CONFIG_MG_AUTOMATION
	} else if ((!strncmp(line, "mg.ble pause", 12) && (line += 3)) || (!strncmp(line, "ble pause", 9) && (line[9] == 0 || line[9] == ' '))) {
		int secs = line[9] == ' ' ? atoi(line + 10) : 600;
		secs = secs < 0 ? 0 : secs > 1800 ? 1800 : secs;
		mg_bk_ble_pause((uint32_t)secs);
		if (secs && mg_bk_ble_pause_waiting()) {
			say(out, ctx, "@ble pause %d s: no phone since the boot: the first one that proves is held off", secs);
		} else if (secs) {
			say(out, ctx, "@ble pause %d s: the phone is held off", secs);
		} else {
			say(out, ctx, "@ble pause off");
		}
#endif
	} else if (!strcmp(line, "mg.reboot")) {
		say(out, ctx, "@mg.reboot");
		mg_bk_store_flush();
		rtos_delay_milliseconds(100);
		bk_reboot();
	} else if (!mg_bk_wifi_console(line, out, ctx) && !ext_line(line)) {
		say(out, ctx, "@? %s", line);
	}
}

void mg_bk_console_line(const char *line, void (*out)(const char *s, void *ctx), void *ctx)
{
	console_line(line, false, out, ctx);
}

void mg_bk_console_nus_line(const char *line, bool owner, uint32_t gen, void (*out)(const char *s, void *ctx), void *ctx)
{
	const char *w = line;
	while (*w == ' ' || *w == '>') {
		w++;
	}
	if (!owner && !strcmp(w, "wifi?")) {
		mg_bk_wifi_brief(out, ctx);
		return;
	}
	if (!owner && !status_word(w)) {
		size_t n = strcspn(w, " ");   /* the word alone: never the rest of a refused line */
		say(out, ctx, "@? %.*s: proof required", (int)(n < 32 ? n : 32), w);
		return;
	}
	s_nus_gen = gen;
	s_nus_task = rtos_get_current_thread();
	console_line(line, true, out, ctx);
	s_nus_task = NULL;
}

/* The AP's console replies go out through its logger (the CP prints them on UART0). */
static void uart_out(const char *s, void *ctx)
{
	(void)ctx;
	BK_LOGI("mg.con", "%s", s);
}

/* The shell's words, and every word that shares their first letters before a dot (the SDK looks a dotted word up by
 * what comes before its dot: "ota.url" reaches "ota?"): the line again, never shortened (a URL), its quoted words
 * quoted again (mg_bk_line_join), on the heap. */
static void cli_word(char *buf, int len, int argc, char **argv)
{
	(void)buf;
	(void)len;
	size_t cap = 1;
	for (int i = 0; i < argc; i++) {
		cap += strlen(argv[i]) + 3;
	}
	char *line = os_malloc(cap);
	if (!line) {
		uart_out("@? no memory for the line\r\n", NULL);
		return;
	}
	if (mg_bk_line_join(line, cap, argc, argv) || !argc) {
		mg_bk_console_line(line, uart_out, NULL);
	} else {
		uart_out("@? the line doesn't fit\r\n", NULL);
	}
	os_free(line);
}

static const struct cli_command s_words[] = {
	{"mg", "musegadgets status", cli_word},
	{"mg?", "musegadgets status", cli_word},
	{"sdktoken", "sdktoken <token>: store the Muse Gadgets SDK token", cli_word},
	{"sdktoken?", "is an SDK token stored", cli_word},
#if CONFIG_MG_AUTOMATION
	{"pair.confirm", "bench: confirm a waiting pairing", cli_word},
	{"mg.ble", "mg.ble pause [secs|0]: bench: hold the phone off so a bench tool can connect", cli_word},
#endif
	{"mg.clear", "forget the Link setup set", cli_word},
	{"vol", "vol [0-100]: speaker level", cli_word},
	{"ota?", "firmware update status", cli_word},
	{"mg.reboot", "restart", cli_word},
	{"wifi", "wifi join <ssid> [pass] | wifi known | wifi forget [ssid] | wifi scan", cli_word},
	{"wifi?", "Wi-Fi status", cli_word},
};

void mg_bk_console_init(void)
{
	cli_register_commands(s_words, sizeof(s_words) / sizeof(s_words[0]));
}
