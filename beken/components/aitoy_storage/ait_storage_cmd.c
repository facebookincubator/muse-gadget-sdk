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
 * The storage component's console words and Muse commands, and its start.
 *
 * Console (the UART shell as "ap_cmd <word>", the Nordic UART line console, the USB console);
 * * marks the words that need the token proof over the Nordic UART in a release build:
 *   sd? | sd                 card state, filesystem, size, free
 *   sd ls [dir]              a directory (40 entries at most) *
 *   sd format yes            a new FAT filesystem (everything on the card is lost) *
 *   sd mount | sd umount     *
 *   eyes? (the file's name *) | eyes play <file> [once] * | eyes stop
 *   nfc? (the last card's UID *) | nfc scan * | nfc poll <ms>|off | nfc probe | nfc eyes 0|1
 *   usb? | usb disk on * | usb disk off | usb echo 0|1
 * Replies are log lines that start with "@sd", "@eyes", "@nfc", "@usb". A Nordic UART line runs on the command task
 * below, so the BLE worker never waits on the card, a USB loan or an animation's stop.
 *
 * Muse commands (storage.info, storage.list, eyes.play, eyes.stop, nfc.last) through the device
 * session's registry (mg_bk_cmd_register), run on this component's own command task.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "bk_private/bk_cli.h"
#include "mg_bk.h"
#include "mg_bk_cmd.h"

#include "aitoy_storage.h"
#include "ait_storage_priv.h"
#include "ait_text.h"

#define TAG "ait.st"

/* The command task (set by itself), whether it runs a job now (a Muse call or a Nordic UART line) with the owner
 * generation the job came under, and whether that job is a Nordic UART line (only it reads them). */
static beken_thread_t *volatile s_cmd_self;
static volatile bool s_job, s_nus_job;
static uint32_t s_job_gen;

static bool on_job(void)
{
	return s_job && rtos_get_current_thread() == s_cmd_self;
}

static bool on_nus_job(void)
{
	return s_nus_job && on_job();
}

/* The line being handled came over the Nordic UART: on the BLE worker, or on the command task for it. */
static bool line_from_nus(void)
{
	return mg_bk_console_from_nus() || on_nus_job();
}

/* Under mg_bk_setup_owner_lock, where a word or a command starts a change or hands it to another task: the work's
 * owner is still the gadget's (on the command task the generation its job came under, a Nordic UART line's or a Muse
 * call's; on the BLE worker the console's check); the wired consoles' lines always. */
bool ait_job_owner_ok(void)
{
	return on_job() ? s_job_gen == mg_bk_setup_owner_gen() : mg_bk_console_owner_ok();
}

bool ait_job_owner_bound(void)
{
	return on_job() || mg_bk_console_from_nus();
}

/* An SD task request (wait 0) only while the line's owner is still the gadget's; -20 when it isn't. The SD task
 * checks the owner again as it starts the request, and refuses it then once the owner changed. */
static int sd_request_owned(const char *what)
{
	int r = ait_sd_request_owned(what, 0);
	if (r == -20) {
		BK_LOGI(TAG, "@sd %s: the gadget's owner changed since this line came: refused\r\n", what);
	}
	return r;
}

/* ---- the owner's data ----
 * The card's files and the NFC cards' contents are the owner's. In a release build a console line from the
 * Nordic UART (any Bluetooth central) reads or changes them only on a connection that passed the token proof
 * (so never on a gadget that isn't set up: it has no proof to pass), and a Muse command only from a proven
 * central or the gadget's own Wi-Fi session. Console replies and the console's `cmd` results are log lines,
 * and the Nordic UART's log mirror reaches any central on a gadget that isn't set up and holds no saved Wi-Fi
 * network: on a gadget that isn't set up the wired consoles (UART, USB) see them only while no central is
 * connected. Bench builds (CONFIG_MG_AUTOMATION) open them to every caller. */
bool ait_owner_log_ok(void)
{
#if CONFIG_MG_AUTOMATION
	return true;
#else
	return mg_bk_set_up() || !mg_bk_connected();
#endif
}

static bool owner_line_allowed(void)
{
#if CONFIG_MG_AUTOMATION
	return true;
#else
	if (!line_from_nus()) {
		return ait_owner_log_ok();
	}
	return mg_bk_cmd_central_ok();   /* the reply goes to the central itself: its proof, never the Wi-Fi session's */
#endif
}

/* The same, answering a refused word. */
static bool owner_line_ok(const char *word)
{
	if (owner_line_allowed()) {
		return true;
	}
	if (line_from_nus()) {
		BK_LOGI(TAG, "@%s needs this connection's token proof (or the UART or USB console)\r\n", word);
	} else {
		BK_LOGI(TAG, "@%s: not while a Bluetooth central is connected to a gadget that isn't set up (it sees the log)\r\n",
			word);
	}
	return false;
}

static bool owner_call_ok(uint32_t call)
{
#if CONFIG_MG_AUTOMATION
	(void)call;
	return true;
#else
	return mg_bk_cmd_local(call) ? ait_owner_log_ok() : mg_bk_cmd_output_ok();
#endif
}

/* ---- console ---- */
static int split(char *s, char **argv, int max)
{
	int n = 0;
	while (*s && n < max) {
		while (*s == ' ') {
			*s++ = 0;
		}
		if (!*s) {
			break;
		}
		argv[n++] = s;
		while (*s && *s != ' ') {
			s++;
		}
	}
	return n;
}

static void sd_status(void)
{
	aitoy_sd_info_t i;
	aitoy_sd_info(&i);
	if (i.state == AITOY_SD_MOUNTED) {
		BK_LOGI(TAG, "@sd mounted %s at %s: %u MB, %u MB free; card %u MB (%s); %d user%s\r\n",
			aitoy_sd_fs_name(i.fs_type), AITOY_SD_ROOT, (unsigned)(i.total_bytes >> 20),
			(unsigned)(i.free_bytes >> 20), (unsigned)(i.card_blocks / 2048), i.card_type ? "SDHC" : "SDSC",
			i.users, i.users == 1 ? "" : "s");
	} else {
		BK_LOGI(TAG, "@sd %s%s\r\n", aitoy_sd_state_name(i.state),
			i.state == AITOY_SD_NO_FS ? ": \"sd format yes\" makes a FAT filesystem" : "");
	}
}

/* arg: true once the names stop. The check runs at every line: a central that may not see them and connects
 * meanwhile gets no more. */
static void ls_entry(const char *name, uint64_t size, bool dir, void *arg)
{
	bool *cut = arg;
	if (*cut) {
		return;
	}
	if (!owner_line_allowed()) {
		*cut = true;
		BK_LOGI(TAG, "@sd   (the rest stays off the log now)\r\n");
		return;
	}
	if (dir) {
		BK_LOGI(TAG, "@sd   %s/\r\n", name);
	} else {
		BK_LOGI(TAG, "@sd   %s %u\r\n", name, (unsigned)size);
	}
}

static void word_sd(int argc, char **argv)
{
	if (argc < 2 || !strcmp(argv[1], "?")) {
		sd_status();
	} else if (!strcmp(argv[1], "ls")) {
		char full[96];
		if (!owner_line_ok("sd ls")) {
			return;
		}
		const char *dir = argc > 2 ? argv[2] : "";
		if (!aitoy_sd_path(dir, full, sizeof(full))) {
			BK_LOGI(TAG, "@sd ls: bad path\r\n");
			return;
		}
		bool cut = false;
		int n = ait_sd_list(dir, ls_entry, &cut, 40);
		if (cut || !owner_line_allowed()) {
			full[0] = 0;   /* the path is the owner's too: once the names stopped, the summary goes without it */
		}
		const char *sp = full[0] ? " " : "";
		if (n < 0) {
			BK_LOGI(TAG, "@sd ls%s%s: %s\r\n", sp, full, n == -1 ? "the card isn't mounted" : "no such directory");
		} else {
			BK_LOGI(TAG, "@sd ls%s%s: %d entr%s%s\r\n", sp, full, n, n == 1 ? "y" : "ies", n > 40 ? " (40 shown)" : "");
		}
	} else if (!strcmp(argv[1], "format")) {
		if (argc < 3 || strcmp(argv[2], "yes")) {
			BK_LOGI(TAG, "@sd format erases the card: \"sd format yes\"\r\n");
			return;
		}
		if (!owner_line_ok("sd format")) {
			return;
		}
		int r = sd_request_owned("format");
		if (r != -20) {
			BK_LOGI(TAG, "@sd format %s\r\n", r ? "busy, try again" : "started");
		}
	} else if (!strcmp(argv[1], "mount") || !strcmp(argv[1], "umount")) {
		if (!owner_line_ok(argv[1][0] == 'm' ? "sd mount" : "sd umount")) {
			return;
		}
		int r = sd_request_owned(argv[1]);
		if (r && r != -20) {
			BK_LOGI(TAG, "@sd %s: busy, try again\r\n", argv[1]);
		}
	} else {
		BK_LOGI(TAG, "@sd? | sd ls [dir] | sd format yes | sd mount | sd umount\r\n");
	}
}

static void word_eyes(int argc, char **argv)
{
	char s[160];
	if (argc < 2 || !strcmp(argv[1], "?")) {
		bool playing = aitoy_eyes_status(s, sizeof(s));
		if (playing && !owner_line_allowed()) {
			snprintf(s, sizeof(s), "showing a file from the card (its name needs the token proof)");
		}
		BK_LOGI(TAG, "@eyes %s\r\n", s);
	} else if (!strcmp(argv[1], "play") && argc >= 3) {
		if (!owner_line_ok("eyes play")) {
			return;
		}
		bool once = argc >= 4 && !strcmp(argv[3], "once");
		int r = aitoy_eyes_play(argv[2], !once);
		if (r == -20) {
			BK_LOGI(TAG, "@eyes play: the gadget's owner changed since this line came: refused\r\n");
		} else if (r) {
			/* the file's name only while the log may still carry it, as sd ls's */
			BK_LOGI(TAG, "@eyes play %s failed (%d)\r\n", owner_line_allowed() ? argv[2] : "(the file)", r);
		}
	} else if (!strcmp(argv[1], "stop")) {
		if (!aitoy_eyes_stop()) {
			BK_LOGI(TAG, "@eyes stop: the animation hasn't stopped yet (it ends by itself)\r\n");
		}
	} else {
		BK_LOGI(TAG, "@eyes? | eyes play <file> [once] | eyes stop\r\n");
	}
}

static void word_nfc(int argc, char **argv)
{
	if (argc < 2 || !strcmp(argv[1], "?")) {
		aitoy_nfc_info_t i;
		aitoy_nfc_info(&i);
		char last[64] = "none yet";
		ait_nfc_tag_t t;
		if (aitoy_nfc_last(&t)) {
			char uid[24];
			if (owner_line_allowed()) {
				ait_uid_hex(&t.card, uid);
			} else {
				snprintf(uid, sizeof(uid), "(UID needs the token proof)");
			}
			snprintf(last, sizeof(last), "%s (%s) %u s ago%s", uid, ait_tag_type_name(t.type),
				 (unsigned)((rtos_get_time() - i.last_ms) / 1000), i.present ? ", on the reader" : "");
		}
		if (i.state == AITOY_NFC_READY || i.state == AITOY_NFC_OFF) {
			BK_LOGI(TAG, "@nfc %s (0x%02X), UART1 %u baud, %s; %u polls, %u reads, %u errors; %u cards, last %s\r\n",
				ait_rc522_version_name(i.version), i.version, (unsigned)i.baud,
				i.state == AITOY_NFC_OFF ? "polling off" : "polling", (unsigned)i.polls, (unsigned)i.reads,
				(unsigned)i.errors, (unsigned)i.seq, last);
		} else {
			BK_LOGI(TAG, "@nfc %s%s\r\n", aitoy_nfc_state_name(i.state),
				i.state == AITOY_NFC_ABSENT ? ": no MFRC522 answer on UART1 (P0/P1)" : "");
		}
	} else if (!strcmp(argv[1], "scan")) {
		if (!owner_line_ok("nfc scan")) {
			return;
		}
		ait_nfc_scan();
	} else if (!strcmp(argv[1], "probe")) {
		ait_nfc_probe();
	} else if (!strcmp(argv[1], "poll") && argc >= 3) {
		uint32_t ms = !strcmp(argv[2], "off") ? 0 : (uint32_t)atoi(argv[2]);
		if (ms && ms < 100) {
			ms = 100;
		}
		ait_nfc_set_poll(ms);
		BK_LOGI(TAG, "@nfc poll %s%u%s\r\n", ms ? "every " : "", (unsigned)ms, ms ? " ms" : " (off)");
	} else if (!strcmp(argv[1], "eyes") && argc >= 3) {
		aitoy_nfc_set_eyes(atoi(argv[2]) != 0);
		BK_LOGI(TAG, "@nfc eyes %s\r\n", atoi(argv[2]) ? "on" : "off");
	} else {
		BK_LOGI(TAG, "@nfc? | nfc scan | nfc poll <ms>|off | nfc probe | nfc eyes 0|1\r\n");
	}
}

static void word_usb(int argc, char **argv)
{
	if (argc < 2 || !strcmp(argv[1], "?")) {
		aitoy_usb_info_t i;
		aitoy_usb_info(&i);
		BK_LOGI(TAG, "@usb power %s, %s, host %s, port %s; rx %u tx %u dropped %u; disk %s (%u blocks read, %u written)\r\n",
			i.vbus ? "yes" : "no", i.open ? "up" : "not up yet", i.configured ? "configured" : "none",
			i.dtr ? "open" : "closed", (unsigned)i.rx_bytes, (unsigned)i.tx_bytes, (unsigned)i.dropped,
			i.disk ? "on" : "off", (unsigned)i.disk_reads, (unsigned)i.disk_writes);
	} else if (!strcmp(argv[1], "disk") && argc == 3 && (!strcmp(argv[2], "on") || !strcmp(argv[2], "off"))) {
		char why[80];
		bool on = !strcmp(argv[2], "on");
		if (on && !owner_line_ok("usb disk on")) {
			return;
		}
		int r = aitoy_usb_disk(on, why, sizeof(why));
		if (r) {
			BK_LOGI(TAG, "@usb disk on refused: %s\r\n", why);
		}
	} else if (!strcmp(argv[1], "echo") && argc >= 3) {
		ait_usb_set_echo(atoi(argv[2]) != 0);
		BK_LOGI(TAG, "@usb echo %s\r\n", atoi(argv[2]) ? "on" : "off");
	} else {
		BK_LOGI(TAG, "@usb? | usb disk on|off | usb echo 0|1\r\n");
	}
}

/* ---- the command task's queue: Muse calls (idx >= 0) and Nordic UART lines (idx -1, params the line) ---- */
typedef struct {
	uint32_t call;
	int idx;
	char *params;           /* cJSON_PrintUnformatted's, or NULL; a line: os_malloc'd */
	uint32_t gen;           /* the setup it came under (a line's: the one its central's proof was read under) */
} cmd_job_t;

static beken_queue_t s_jobs;

static void queue_line(const char *line, const char *word)
{
	uint32_t gen = mg_bk_setup_owner_gen();   /* read before the check: a change after it leaves the job's stale */
	if (!mg_bk_console_owner_ok()) {
		BK_LOGI(TAG, "@%s: the gadget's owner changed since this line came: refused\r\n", word);
		return;
	}
	size_t n = strlen(line) + 1;
	cmd_job_t job = { 0, -1, os_malloc(n), gen };
	if (job.params) {
		memcpy(job.params, line, n);
		if (rtos_push_to_queue(&s_jobs, &job, 0) == BK_OK) {
			return;
		}
		os_free(job.params);
	}
	BK_LOGI(TAG, "@%s: busy, try again\r\n", word);
}

bool aitoy_storage_console_line(const char *line)
{
	char buf[AIT_LINE_MAX + 1];
	char *argv[6];
	snprintf(buf, sizeof(buf), "%s", line);
	int argc = split(buf, argv, 6);
	if (!argc) {
		return false;
	}
	char *w = argv[0];
	size_t n = strlen(w);
	bool q = n > 1 && w[n - 1] == '?';
	if (q) {
		w[n - 1] = 0;   /* "sd?" == "sd ?" */
		if (argc == 1) {
			argv[argc++] = "?";
		}
	}
	if (strcmp(w, "sd") && strcmp(w, "eyes") && strcmp(w, "nfc") && strcmp(w, "usb")) {
		return false;
	}
	if (mg_bk_console_from_nus() && s_cmd_self) {
		queue_line(line, w);
		return true;
	}
	if (!strcmp(w, "sd")) {
		word_sd(argc, argv);
	} else if (!strcmp(w, "eyes")) {
		word_eyes(argc, argv);
	} else if (!strcmp(w, "nfc")) {
		word_nfc(argc, argv);
	} else {
		word_usb(argc, argv);
	}
	return true;
}

static void cli_word(char *pbuf, int len, int argc, char **argv)
{
	(void)pbuf;
	(void)len;
	char line[AIT_LINE_MAX + 1];
	size_t n = 0;
	line[0] = 0;
	for (int i = 0; i < argc && n < sizeof(line) - 1; i++) {
		n += (size_t)snprintf(line + n, sizeof(line) - n, "%s%s", i ? " " : "", argv[i]);
	}
	aitoy_storage_console_line(line);
}

static const struct cli_command s_words[] = {
	{ "sd", "sd ? | ls [dir] | format yes | mount | umount", cli_word },
	{ "sd?", "SD card status", cli_word },
	{ "eyes", "eyes ? | play <file> [once] | stop: faces from the SD card", cli_word },
	{ "eyes?", "card face status", cli_word },
	{ "nfc", "nfc ? | scan | poll <ms>|off | probe | eyes 0|1", cli_word },
	{ "nfc?", "NFC reader status", cli_word },
	{ "usb", "usb ? | disk on|off | echo 0|1", cli_word },
	{ "usb?", "USB console and disk status", cli_word },
};

static void words_init(void)
{
	static bool done;
	if (done) {
		return;
	}
	done = true;
	ait_eyes_init();
	cli_register_commands(s_words, sizeof(s_words) / sizeof(s_words[0]));
	mg_bk_console_set_ext(aitoy_storage_console_line);
}

/* ---- Muse commands ---- */
static void ok_open(ait_json_t *j, char *out, size_t cap)
{
	ait_json_init(j, out, cap);
	ait_json_obj(j);
	ait_json_key(j, "ok");
	ait_json_bool(j, true);
	ait_json_key(j, "payload");
	ait_json_obj(j);
}

static size_t ok_close(ait_json_t *j)
{
	ait_json_end_obj(j);
	ait_json_end_obj(j);
	return ait_json_done(j);
}

static size_t cmd_storage_info(const char *params, char *out, size_t cap)
{
	(void)params;
	aitoy_sd_info_t i;
	aitoy_usb_info_t u;
	aitoy_sd_info(&i);
	aitoy_usb_info(&u);
	ait_json_t j;
	ok_open(&j, out, cap);
	ait_json_key(&j, "state");
	ait_json_str(&j, aitoy_sd_state_name(i.state));
	ait_json_key(&j, "mounted");
	ait_json_bool(&j, i.state == AITOY_SD_MOUNTED);
	if (i.state == AITOY_SD_MOUNTED) {
		ait_json_key(&j, "fs");
		ait_json_str(&j, aitoy_sd_fs_name(i.fs_type));
		ait_json_key(&j, "total_bytes");
		ait_json_int(&j, (long long)i.total_bytes);
		ait_json_key(&j, "free_bytes");
		ait_json_int(&j, (long long)i.free_bytes);
	}
	ait_json_key(&j, "card_bytes");
	ait_json_int(&j, (long long)i.card_blocks * 512);
	ait_json_key(&j, "usb_disk");
	ait_json_bool(&j, u.disk);
	return ok_close(&j);
}

/* The listing stops at the first entry that won't fit with room left for the end (count, truncated). */
#define LIST_TAIL 64

typedef struct {
	ait_json_t *j;
	size_t limit;
	int shown;
	bool full;
} list_ctx_t;

static void list_entry(const char *name, uint64_t size, bool dir, void *arg)
{
	list_ctx_t *c = arg;
	ait_json_t *j = c->j;
	if (c->full) {
		return;
	}
	ait_json_mark_t m = ait_json_mark(j);
	ait_json_obj(j);
	ait_json_key(j, "name");
	ait_json_str(j, name);
	ait_json_key(j, "dir");
	ait_json_bool(j, dir);
	if (!dir) {
		ait_json_key(j, "size");
		ait_json_int(j, (long long)size);
	}
	ait_json_end_obj(j);
	if (j->overflow || j->len > c->limit) {
		ait_json_rewind(j, m);
		c->full = true;
		return;
	}
	c->shown++;
}

static size_t cmd_storage_list(const char *params, char *out, size_t cap)
{
	char path[80], full[96];
	ait_jv_t t = ait_json_get(params, "path", path, sizeof(path), NULL, NULL);
	if (t == AIT_JV_NONE || t == AIT_JV_NULL) {
		path[0] = 0;
	} else if (t == AIT_JV_LONG) {
		return ait_json_error(out, cap, "invalid_params", "parameter path is too long");
	} else if (t != AIT_JV_STRING) {
		return ait_json_error(out, cap, "invalid_params", "parameter path must be a string");
	}
	if (!aitoy_sd_path(path, full, sizeof(full))) {
		return ait_json_error(out, cap, "invalid_params", "path must stay on the card (no ..)");
	}
	if (!aitoy_sd_mounted()) {
		return ait_json_error(out, cap, "unsupported", "the SD card isn't mounted");
	}
	const int max = 40;
	ait_json_t j;
	list_ctx_t c = { &j, cap > LIST_TAIL ? cap - LIST_TAIL : 0, 0, false };
	ok_open(&j, out, cap);
	ait_json_key(&j, "path");
	ait_json_str(&j, full);
	ait_json_key(&j, "entries");
	ait_json_arr(&j);
	int n = ait_sd_list(path, list_entry, &c, max);
	ait_json_end_arr(&j);
	if (n < 0) {
		return ait_json_error(out, cap, "failed", "no such directory");
	}
	ait_json_key(&j, "count");
	ait_json_int(&j, n);
	ait_json_key(&j, "truncated");
	ait_json_bool(&j, n > c.shown);
	return ok_close(&j);
}

static size_t cmd_eyes_play(const char *params, char *out, size_t cap)
{
	char file[80], full[96];
	bool loop = true;
	ait_jv_t t = ait_json_get(params, "file", file, sizeof(file), NULL, NULL);
	if (t == AIT_JV_NONE) {
		return ait_json_error(out, cap, "invalid_params", "missing parameter file");
	}
	if (t == AIT_JV_LONG) {
		return ait_json_error(out, cap, "invalid_params", "parameter file is too long");
	}
	if (t != AIT_JV_STRING) {
		return ait_json_error(out, cap, "invalid_params", "parameter file must be a string");
	}
	t = ait_json_get(params, "loop", NULL, 0, NULL, &loop);
	if (t != AIT_JV_NONE && t != AIT_JV_BOOL) {
		return ait_json_error(out, cap, "invalid_params", "parameter loop must be a boolean");
	}
	if (!aitoy_sd_path(file, full, sizeof(full))) {
		return ait_json_error(out, cap, "invalid_params", "file must be a path on the card");
	}
	uint64_t size = 0;
	bool dir = false;
	if (!aitoy_sd_mounted()) {
		return ait_json_error(out, cap, "unsupported", "the SD card isn't mounted");
	}
	if (ait_sd_stat(full, &size, &dir) || dir) {
		return ait_json_error(out, cap, "failed", "no such file on the card");
	}
	int r = aitoy_eyes_play(full, loop);
	if (r == -9) {
		return ait_json_error(out, cap, "busy", "the last animation is still stopping");
	}
	if (r == -20) {
		return ait_json_error(out, cap, "failed", "the gadget's owner changed");
	}
	if (r) {
		return ait_json_error(out, cap, "failed", r == -3 ? "unsupported picture size (160x160 or 320x160)" :
					     "the file didn't open as a face (AVI MJPEG or raw RGB565)");
	}
	ait_json_t j;
	ok_open(&j, out, cap);
	ait_json_key(&j, "status");
	ait_json_str(&j, "started");
	ait_json_key(&j, "file");
	ait_json_str(&j, full);
	ait_json_key(&j, "loop");
	ait_json_bool(&j, loop);
	return ok_close(&j);
}

static size_t cmd_eyes_stop(const char *params, char *out, size_t cap)
{
	(void)params;
	if (!aitoy_eyes_stop()) {
		return ait_json_error(out, cap, "busy", "the animation is still stopping");
	}
	ait_json_t j;
	ok_open(&j, out, cap);
	ait_json_key(&j, "status");
	ait_json_str(&j, "stopped");
	return ok_close(&j);
}

static const char *ndef_status(int ndef)
{
	switch (ndef) {
	case 0:
		return "ok";
	case 1:
		return "not_read";
	case AIT_NDEF_NONE:
		return "none";
	case AIT_NDEF_SHORT:
		return "too_large";
	case AIT_NDEF_BAD:
		return "malformed";
	default:
		return "read_error";
	}
}

static size_t cmd_nfc_last(const char *params, char *out, size_t cap)
{
	(void)params;
	aitoy_nfc_info_t i;
	aitoy_nfc_info(&i);
	ait_nfc_tag_t *t = os_malloc(sizeof(*t));
	if (!t) {
		return ait_json_error(out, cap, "busy", "no memory");
	}
	bool have = aitoy_nfc_last(t);
	ait_json_t j;
	ok_open(&j, out, cap);
	ait_json_key(&j, "reader");
	ait_json_str(&j, aitoy_nfc_state_name(i.state));
	ait_json_key(&j, "present");
	ait_json_bool(&j, have && i.present);
	ait_json_key(&j, "seq");
	ait_json_int(&j, i.seq);
	ait_json_key(&j, "card");
	if (!have) {
		ait_json_null(&j);
	} else {
		char uid[24], hx[8];
		ait_uid_hex(&t->card, uid);
		ait_json_obj(&j);
		ait_json_key(&j, "uid");
		ait_json_str(&j, uid);
		ait_json_key(&j, "type");
		ait_json_str(&j, ait_tag_type_name(t->type));
		snprintf(hx, sizeof(hx), "%02X%02X", t->card.atqa[0], t->card.atqa[1]);
		ait_json_key(&j, "atqa");
		ait_json_str(&j, hx);
		snprintf(hx, sizeof(hx), "%02X", t->card.sak);
		ait_json_key(&j, "sak");
		ait_json_str(&j, hx);
		ait_json_key(&j, "age_ms");
		ait_json_int(&j, (long long)(rtos_get_time() - i.last_ms));
		ait_json_key(&j, "ndef");
		ait_json_str(&j, ndef_status(t->ndef));
		ait_json_key(&j, "records");
		ait_json_arr(&j);
		for (int k = 0; t->ndef == 0 && k < t->nrec && k < AIT_NFC_MAX_REC; k++) {
			const ait_ndef_record_t *r = &t->rec[k];
			ait_json_obj(&j);
			ait_json_key(&j, "kind");
			ait_json_str(&j, ait_ndef_kind_name(r->kind));
			ait_json_key(&j, "type");
			ait_json_str(&j, r->type);
			if (r->lang[0]) {
				ait_json_key(&j, "lang");
				ait_json_str(&j, r->lang);
			}
			ait_json_key(&j, r->hex ? "hex" : "value");
			ait_json_str(&j, r->value);
			ait_json_key(&j, "truncated");
			ait_json_bool(&j, r->truncated);
			ait_json_end_obj(&j);
		}
		ait_json_end_arr(&j);
		if (t->nrec > AIT_NFC_MAX_REC) {
			ait_json_key(&j, "more_records");
			ait_json_int(&j, t->nrec - AIT_NFC_MAX_REC);
		}
		ait_json_end_obj(&j);
	}
	os_free(t);
	return ok_close(&j);
}

const aitoy_cmd_t aitoy_storage_cmds[] = {
	{ "storage.info", "The toy's SD card: whether it's mounted, its filesystem, size and free space, and whether a "
			  "computer has it as a USB disk.",
	  NULL, 5000, cmd_storage_info },
	{ "storage.list", "Lists a directory on the toy's SD card: names, sizes, subdirectories (40 at most).",
	  "{\"optional\":{\"path\":{\"type\":\"string\",\"description\":\"Directory on the card, e.g. faces (default: the top)\"}}}",
	  5000, cmd_storage_list, true },
	{ "eyes.play", "Shows a face or eye animation from the toy's SD card on its two eyes while it rests: an AVI "
		       "(MJPEG, 320x160 for both eyes or 160x160) or a raw RGB565 picture. Talking and prompts still show "
		       "the normal eyes.",
	  "{\"required\":{\"file\":{\"type\":\"string\",\"description\":\"File on the card, e.g. faces/fox.avi\"}},"
	  "\"optional\":{\"loop\":{\"type\":\"boolean\",\"description\":\"Repeat the animation (default true)\"}}}",
	  5000, cmd_eyes_play, true },
	{ "eyes.stop", "Puts the toy's own drawn eyes back.", NULL, 5000, cmd_eyes_stop },
	{ "nfc.last", "The last NFC card or tag tapped on the toy: UID, type and NDEF records (text, URL), and whether "
		      "it's still on the reader. seq counts the taps since the toy started.",
	  NULL, 5000, cmd_nfc_last, true },
};
const int aitoy_storage_cmd_count = sizeof(aitoy_storage_cmds) / sizeof(aitoy_storage_cmds[0]);

/* ---- the device session's registry (components/mg_cmd): handlers queue the call for the command task ---- */
#define CMD_OUT 3072

static mg_bk_cmd_t s_reg[sizeof(aitoy_storage_cmds) / sizeof(aitoy_storage_cmds[0])];

/* Answers a call with run's result: the payload object, or the error's message. */
static void answer(uint32_t call, const char *res, size_t n)
{
	static const char ok[] = "{\"ok\":true,\"payload\":";
	if (n > sizeof(ok) && !strncmp(res, ok, sizeof(ok) - 1)) {
		size_t pl = n - (sizeof(ok) - 1) - 1;
		char *p = mg_bk_cmd_alloc(pl + 1);
		if (!p) {
			mg_bk_cmd_error(call, "out of memory");
			return;
		}
		memcpy(p, res + sizeof(ok) - 1, pl);
		p[pl] = 0;
		mg_bk_cmd_ok(call, p);
		return;
	}
	char msg[96] = "failed";
	const char *m = n ? strstr(res, "\"message\":\"") : NULL;
	if (m) {
		m += 11;
		size_t k = 0;
		while (m[k] && m[k] != '"' && k < sizeof(msg) - 1) {
			k++;
		}
		memcpy(msg, m, k);
		msg[k] = 0;
	}
	mg_bk_cmd_error(call, msg);
}

static void cmd_task(beken_thread_arg_t arg)
{
	(void)arg;
	s_cmd_self = rtos_get_current_thread();
	for (;;) {
		cmd_job_t job;
		if (rtos_pop_from_queue(&s_jobs, &job, BEKEN_WAIT_FOREVER) != BK_OK) {
			continue;
		}
		if (job.idx < 0) {
			if (job.gen != mg_bk_setup_owner_gen()) {
				/* the owner changed while it waited: it doesn't run for the next one */
				const char *w = job.params;
				while (*w == ' ' || *w == '>') {
					w++;
				}
				BK_LOGI(TAG, "@%.*s: the gadget's owner changed since this line came: refused\r\n",
					(int)strcspn(w, " "), w);
			} else {
				s_job_gen = job.gen;
				s_job = s_nus_job = true;
				aitoy_storage_console_line(job.params);
				s_job = s_nus_job = false;
			}
			os_free(job.params);
			continue;
		}
		char *out = NULL;
		if (job.gen != mg_bk_setup_owner_gen()) {
			/* the owner changed since the call came: it doesn't run for the next one */
			mg_bk_cmd_error(job.call, "the gadget's owner changed");
		} else if (aitoy_storage_cmds[job.idx].owner && !owner_call_ok(job.call)) {
			mg_bk_cmd_error(job.call, "the card's files and NFC cards need this connection's token proof");
		} else if (!(out = os_malloc(CMD_OUT))) {
			mg_bk_cmd_error(job.call, "out of memory");
		} else {
			s_job_gen = job.gen;
			s_job = true;
			size_t n = aitoy_storage_cmds[job.idx].run(job.params, out, CMD_OUT);
			s_job = false;
			answer(job.call, out, n);
			os_free(out);
		}
		if (job.params) {
			cJSON_free(job.params);
		}
	}
}

/* On the mg worker, under its lock: no waiting here. */
static void on_invoke(uint32_t call, const cJSON *params, void *arg)
{
	cmd_job_t job = { call, (int)(intptr_t)arg, params ? cJSON_PrintUnformatted(params) : NULL, mg_bk_setup_owner_gen() };
	if (params && !job.params) {
		mg_bk_cmd_error(call, "out of memory");
		return;
	}
	if (!s_jobs || rtos_push_to_queue(&s_jobs, &job, 0) != BK_OK) {
		if (job.params) {
			cJSON_free(job.params);
		}
		mg_bk_cmd_error(call, "busy");
	}
}

static void cmds_init(void)
{
	static beken_thread_t task;
	if (task) {
		return;
	}
	if (rtos_init_queue(&s_jobs, "ait_cmd", sizeof(cmd_job_t), 4) != BK_OK ||
	    rtos_create_thread(&task, AIT_PRIO_SD, "ait_cmd", cmd_task, 4096, NULL) != BK_OK) {
		BK_LOGE(TAG, "no command task: the storage commands stay unregistered\r\n");
		return;
	}
	for (int i = 0; i < aitoy_storage_cmd_count; i++) {
		s_reg[i].name = aitoy_storage_cmds[i].name;
		s_reg[i].description = aitoy_storage_cmds[i].description;
		s_reg[i].params = aitoy_storage_cmds[i].params;
		s_reg[i].timeout_ms = aitoy_storage_cmds[i].timeout_ms;
		s_reg[i].fn = on_invoke;
		s_reg[i].arg = (void *)(intptr_t)i;
		int r = mg_bk_cmd_register(&s_reg[i]);
		if (r) {
			BK_LOGW(TAG, "%s not registered (%d)\r\n", s_reg[i].name, r);
		}
	}
}

/* ---- start ---- */
void aitoy_storage_start(void)
{
	words_init();
	ait_sd_start();
	ait_nfc_start();
	cmds_init();
}

void ait_storage_words_init(void)
{
	words_init();
}
