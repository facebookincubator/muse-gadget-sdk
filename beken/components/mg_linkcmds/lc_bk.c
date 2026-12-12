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
 * The Home Link commands on the AI Toy (docs/linkcmds.md): what the open-source ESP32 Home Link does on the
 * network, offered to Muse through the gadget's command table (mg_bk_cmd_register), over BLE and over the Wi-Fi VM
 * session (components/mg_wifi):
 *   ble.*            the BLE central (lc_ble_bk.c)
 *   device.discover  LAN discovery (lc_net_bk.c)
 *   display.*        pictures on the eyes (lc_eyes_bk.c, lc_fetch_bk.c)
 *   voice.configure  the speaker volume (here)
 * and the console words: lc? (all of it), ble? / disc? / dsp? (each part), dsp url|file|clear, blec scan|name.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "aitoy_ui.h"
#include "bk_private/bk_cli.h"
#include "lc_bk.h"
#include "lc_ble.h"
#include "lc_cmds.h"
#include "mg_bk.h"
#include "mgc_core.h"

#define TAG "mg.lc"
#define MUSE_GONE_MS 30000
#define WATCH_MS 1000   /* the command task looks for Muse this often between jobs */

static int s_registered, s_refused;

/* ---- answers ---- */

cJSON *lc_error(const char *code, const char *message)
{
	cJSON *r = cJSON_CreateObject();
	cJSON_AddBoolToObject(r, "ok", false);
	cJSON *e = cJSON_AddObjectToObject(r, "error");
	cJSON_AddStringToObject(e, "code", code);
	cJSON_AddStringToObject(e, "message", message);
	return r;
}

void lc_answer(uint32_t call, const char *name, cJSON *result, uint32_t ms)
{
	if (!result) {
		if (call) {
			mg_bk_cmd_error(call, "out of memory");
		}
		return;
	}
	bool ok = cJSON_IsTrue(cJSON_GetObjectItem(result, "ok"));
	if (!ok) {
		const cJSON *e = cJSON_GetObjectItem(result, "error");
		const char *code = cJSON_GetStringValue(cJSON_GetObjectItem(e, "code"));
		const char *msg = cJSON_GetStringValue(cJSON_GetObjectItem(e, "message"));
		BK_LOGI(TAG, "%s: %s (%s) in %u ms\r\n", name, msg ? msg : "failed", code ? code : "error", (unsigned)ms);
		if (call) {
			mg_bk_cmd_error(call, msg ? msg : "failed");
		}
		cJSON_Delete(result);
		return;
	}
	const cJSON *payload = cJSON_GetObjectItem(result, "payload");
	char *s = payload ? cJSON_PrintUnformatted(payload) : NULL;
	if (payload && !s) {   /* never an empty success in its place: Muse would read "nothing found" */
		BK_LOGW(TAG, "%s: no memory to print its result\r\n", name);
		if (call) {
			mg_bk_cmd_error(call, "out of memory");
		}
		cJSON_Delete(result);
		return;
	}
	size_t n = s ? strlen(s) : 2;
	BK_LOGI(TAG, "%s: ok in %u ms (%u bytes)\r\n", name, (unsigned)ms, (unsigned)n);
	if (call) {
		char *buf = mg_bk_cmd_alloc(n + 1);
		if (!buf) {
			mg_bk_cmd_error(call, "out of memory");
		} else {
			memcpy(buf, s ? s : "{}", n + 1);
			mg_bk_cmd_ok(call, buf);
		}
	} else if (s) {
		char head[120];
		snprintf(head, sizeof(head), "%.116s", s);
		BK_LOGI("mg.con", "@%s %s%s\r\n", name, head, n > 116 ? "..." : "");
	}
	if (s) {
		cJSON_free(s);
	}
	cJSON_Delete(result);
}

int lc_register(const mg_bk_cmd_t *cmd)
{
	int rc = mg_bk_cmd_register(cmd);
	if (rc) {
		s_refused++;
		BK_LOGE(TAG, "%s not registered (%d): the command table is full or the name taken\r\n", cmd->name, rc);
	} else {
		s_registered++;
	}
	return rc;
}

char *lc_params_copy(const cJSON *params, bool *oom)
{
	*oom = false;
	if (!params) {
		return NULL;
	}
	char *s = cJSON_PrintUnformatted(params);
	char *copy = s ? os_malloc(strlen(s) + 1) : NULL;
	if (copy) {
		strcpy(copy, s);
	}
	if (s) {
		cJSON_free(s);
	}
	*oom = copy == NULL;
	return copy;
}

/* ---- the command task ---- */

typedef struct {
	uint32_t call;
	uint32_t until;   /* a call's: past this, Muse has stopped waiting */
	uint32_t owner;   /* the setup's owner when it came (mg_bk_setup_owner_gen) */
	bool bound;       /* Muse's call or a Nordic UART line's (its cmd or blec word): it ends with its owner */
	lc_job_fn fn;
	char *params;
	char name[24];
} job_t;

static beken_queue_t s_jobs;
static beken_thread_t s_task;
static job_t s_run;   /* the job running (the command task's own) */

static void watch_muse(void);

/* The running job's owner check and its write in one hold of the owner lock (every owner change takes it): true while
 * the job isn't bound to an owner or its owner still holds; the caller writes, then calls lc_job_owner_release. */
static bool lc_job_owner_hold(void)
{
	mg_bk_setup_owner_lock();
	return !s_run.bound || s_run.owner == mg_bk_setup_owner_gen();
}

static void lc_job_owner_release(void)
{
	mg_bk_setup_owner_unlock();
}

/* Why a call can't run (or go on) now: its owner changed, or its time is up. */
static const char *job_over(const job_t *j)
{
	if (j->bound && j->owner != mg_bk_setup_owner_gen()) {
		return "the gadget's owner changed";
	}
	if (j->call && (int32_t)(rtos_get_time() - j->until) >= 0) {
		return "timed out waiting for the commands before it";
	}
	return NULL;
}

uint32_t lc_job_left_ms(void)
{
	if (job_over(&s_run)) {
		return 0;
	}
	return s_run.call ? s_run.until - rtos_get_time() : UINT32_MAX;
}

static void job_task(beken_thread_arg_t arg)
{
	(void)arg;
	for (;;) {
		job_t job;
		bool got = rtos_pop_from_queue(&s_jobs, &job, WATCH_MS) == BK_OK;
		watch_muse();
		if (!got) {
			continue;
		}
		uint32_t t0 = rtos_get_time();
		const char *why = job_over(&job);
		if (why) {
			/* nothing done, so a retry can't do it twice */
			char msg[80];
			snprintf(msg, sizeof(msg), "%s; not run", why);
			BK_LOGW(TAG, "%s: %s\r\n", job.name, msg);
			mg_bk_cmd_error(job.call, msg);
			os_free(job.params);
			continue;
		}
		cJSON *params = job.params ? cJSON_Parse(job.params) : NULL;
		s_run = job;
		cJSON *result = job.fn(job.name, params);
		memset(&s_run, 0, sizeof(s_run));
		cJSON_Delete(params);
		os_free(job.params);
		if (job.call || result) {
			lc_answer(job.call, job.name, result, rtos_get_time() - t0);
		}
	}
}

bool lc_job_submit(uint32_t call, const char *name, const cJSON *params, lc_job_fn fn)
{
	if (!s_task) {
		if (call) {
			mg_bk_cmd_error(call, "the command task isn't running");
		}
		return false;
	}
	/* The owner read before the line's check: a change after the check leaves the job's stale, and it doesn't run.
	 * This runs inside the call's handler or the line's dispatch, so the Nordic UART origin is the line's own. */
	job_t job = {.call = call, .fn = fn, .owner = mg_bk_setup_owner_gen()};
	job.bound = (call && !mg_bk_cmd_local(call)) || mg_bk_console_from_nus();
	if (job.bound && !mg_bk_console_owner_ok()) {
		if (call) {
			mg_bk_cmd_error(call, "the gadget's owner changed; not run");
		} else {
			BK_LOGI("mg.con", "@%s: the gadget's owner changed since this line came: refused\r\n", name);
		}
		return false;
	}
	job.until = rtos_get_time() + (call ? mg_bk_cmd_left_ms(call) : 0);   /* the invoke's own time, as Muse waits */
	snprintf(job.name, sizeof(job.name), "%s", name);
	bool oom;
	job.params = lc_params_copy(params, &oom);
	if (oom) {
		if (call) {
			mg_bk_cmd_error(call, "out of memory");
		}
		return false;
	}
	/* the ESP32 Home Link queues 4 */
	if (rtos_push_to_queue(&s_jobs, &job, 0) != BK_OK) {
		os_free(job.params);
		if (call) {
			mg_bk_cmd_error(call, "busy: too many commands queued; try again");
		}
		return false;
	}
	return true;
}

/* ---- voice.configure (the ESP32 Home Link's voice_configure_command) ---- */

static cJSON *voice_run(const char *name, const cJSON *params)
{
	(void)name;
	int v;
	const char *why = NULL;
	if (!lc_voice_parse(params, &v, &why)) {
		return lc_error("invalid_params", why);
	}
	/* only for the job's owner, even when the owner changes while it waits in the queue or runs: the level read, and a
	 * change from outside (Muse) stored, reported to the app and shown, in one hold of the owner lock */
	bool ok = lc_job_owner_hold();
	bool changed = ok && v >= 0 && v != mg_bk_speaker_volume();
	if (changed) {
		mg_bk_volume_changed((uint8_t)v);
	}
	uint8_t level = mg_bk_speaker_volume();
	lc_job_owner_release();
	if (!ok) {
		return lc_error("owner_changed", "the gadget's owner changed; not run");
	}
	if (changed) {
		char cap[24];
		snprintf(cap, sizeof(cap), v ? "Volume %d" : "Muted", v);
		aitoy_ui_caption(cap, 0);
		BK_LOGI(TAG, "voice.configure: volume %d\r\n", v);
	}
	cJSON *r = cJSON_CreateObject();
	cJSON_AddBoolToObject(r, "ok", true);
	cJSON_AddNumberToObject(cJSON_AddObjectToObject(r, "payload"), "volume", level);
	return r;
}

static void voice_cmd(uint32_t call, const cJSON *params, void *arg)
{
	(void)arg;
	/* the volume's flash write: not on the mg worker */
	lc_job_submit(call, "voice.configure", params, voice_run);
}

static mg_bk_cmd_t s_voice;

/* ---- Muse gone, or another owner: the BLE connections Muse opened close ---- */

static uint32_t s_owner, s_gone_at;
static bool s_away;
static bool s_cleaned = true;

/* Between jobs, on the command task (the proof's state is read under mg_lock: never from a timer). Muse is here
 * while a central that passed the token proof is connected or the Wi-Fi VM session is up; its connections close
 * once it has been gone a while, and at once when the setup's owner changes (a re-setup, a Forget, an unpair). */
static void watch_muse(void)
{
	uint32_t owner = mg_bk_setup_owner_gen();
	if (owner != s_owner) {
		s_owner = owner;
		lc_ble_bk_close("the gadget's owner changed");
	}
	if (mg_bk_cmd_central_ok() || mgc_wifi_up()) {
		s_away = false;
		s_cleaned = false;
		return;
	}
	uint32_t now = rtos_get_time();
	if (!s_away) {
		s_away = true;
		s_gone_at = now;
	}
	if (!s_cleaned && now - s_gone_at >= MUSE_GONE_MS) {
		s_cleaned = true;
		lc_ble_bk_close("Muse has been gone a while");
	}
}

/* ---- console ---- */

static bool console(const char *l)
{
	if (!strcmp(l, "lc?") || !strcmp(l, "lc")) {
		char s[400];
		BK_LOGI("mg.con", "@lc %d commands registered here, %d refused\r\n", s_registered, s_refused);
		lc_ble_bk_status(s, sizeof(s));
		BK_LOGI("mg.con", "@lc ble %s\r\n", s);
		lc_net_bk_status(s, sizeof(s));
		BK_LOGI("mg.con", "@lc net %s\r\n", s);
		lc_eyes_bk_status(s, sizeof(s));
		BK_LOGI("mg.con", "@lc dsp %s\r\n", s);
		if (lc_eyes_bk_last()[0]) {
			BK_LOGI("mg.con", "@lc dsp last: %s\r\n", lc_eyes_bk_last());
		}
		BK_LOGI("mg.con", "@lc volume %u\r\n", mg_bk_speaker_volume());
		return true;
	}
	if (!strcmp(l, "ble?") || !strcmp(l, "blec?")) {
		char s[400];
		lc_ble_bk_status(s, sizeof(s));
		BK_LOGI("mg.con", "@ble %s\r\n", s);
		return true;
	}
	return lc_ble_console(l) || lc_net_console(l) || lc_eyes_console(l);
}

static void cli_word(char *buf, int len, int argc, char **argv)
{
	(void)buf;
	(void)len;
	char l[200];
	size_t n = 0;
	l[0] = 0;
	for (int i = 0; i < argc && n < sizeof(l) - 1; i++) {
		n += (size_t)snprintf(l + n, sizeof(l) - n, "%s%s", i ? " " : "", argv[i]);
	}
	if (!console(l)) {
		BK_LOGI("mg.con", "@? %s\r\n", l);
	}
}

static const struct cli_command s_words[] = {
	{"lc?", "the Home Link commands: ble.*, device.discover, display.*, voice.configure", cli_word},
	{"ble?", "the BLE central: its connections, scans, advertising", cli_word},
	{"blec", "blec scan [ms] [name] | blec name <address>: the BLE central from the console", cli_word},
	{"disc?", "device.discover: the network, the last run", cli_word},
	{"dsp", "dsp url <url> [row] | dsp file <path> [ms] | dsp clear: pictures on the eyes", cli_word},
	{"dsp?", "the picture on the eyes, the last download", cli_word},
};

void mg_linkcmds_start(void)
{
	s_owner = mg_bk_setup_owner_gen();
	if (rtos_init_queue(&s_jobs, "lc_cmd", sizeof(job_t), 4) != BK_OK ||
	    rtos_create_thread(&s_task, BEKEN_APPLICATION_PRIORITY, "lc_cmd", job_task, 6144, NULL) != BK_OK) {
		s_task = NULL;
		BK_LOGE(TAG, "no command task: ble.* and voice.configure won't answer\r\n");
	}
	lc_ble_bk_start();
	lc_net_bk_start();
	lc_eyes_bk_start();
	s_voice = (mg_bk_cmd_t){
		.name = lc_cmd_voice.name,
		.description = lc_cmd_voice.description,
		.params = lc_cmd_voice.params,
		.timeout_ms = lc_cmd_voice.timeout_ms,
		.fn = voice_cmd,
	};
	lc_register(&s_voice);
	cli_register_commands(s_words, sizeof(s_words) / sizeof(s_words[0]));
	mg_bk_console_set_ext(console);
	BK_LOGI(TAG, "Home Link commands: %d registered%s\r\n", s_registered, s_refused ? " (some refused: lc?)" : "");
}
