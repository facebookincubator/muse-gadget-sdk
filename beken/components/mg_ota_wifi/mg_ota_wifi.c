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
 * Updates by URL over Wi-Fi, a bench build word only (`ota.url <url> [force]`, docs/wifi.md): a Muse Gadget updates
 * over Bluetooth (MCUmgr SMP), from a phone that passed the token proof on a release build, and no Muse command
 * reaches this. The gadget downloads the update file (the build's .smp.bin: the MCUmgr envelope around the RBL
 * package, tools/package_ota.py) over its own Wi-Fi and feeds it to the same update engine the Bluetooth updates use
 * (muse_gadget/mg_bk_ota.c), with the same checks: the envelope's SHA-256, the package header (its MuseGadget-AIT1
 * mark: another board's file is refused at byte 96, before anything reaches flash), then the whole install run in
 * RAM (CRC, AES, inflate, the signature with this image's key, FNV, one image id, model AIT1, the envelope's version
 * and build id). The version gate first: an older or the running version is skipped unless force, the running
 * version with another build refused. One update at a time: the engine is claimed from the SMP core. The eyes show
 * the Bluetooth update's captions. Applied: the result is logged, then the restart, and the bootloader installs it.
 * A re-setup or a Forget meanwhile stops it before it commits. Takes https:// and http:// URLs (a file served on the
 * LAN). A release build has none of it: the word answers that it is a bench build word.
 */
#include <stdio.h>
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>

#include "mg_bk.h"

#define TAG "mg.ota"

#if !MG_BK_RELEASE

#define URL_MAX 256   /* past the consoles' longest line (the USB console's 200 characters) */

#include "mg_bk_ota.h"
#include "mg_bk_priv.h"
#include "mg_https_core.h"
#include "mg_wifi.h"
#include "mgo_update.h"

#ifndef MG_PSRAM_BSS
#define MG_PSRAM_BSS   /* the board build places this state in PSRAM (the component's CMakeLists): no DMA reads it */
#endif

#define TASK_STACK (8 * 1024)
#define IO_TIMEOUT_MS 20000
#define VERIFY_STEP_MS 1          /* the install check runs in steps on this task, yielding between them */
#define RESULT_FLUSH_MS 1500      /* the result's log line goes out before the restart */
#define DOWNLOAD_MS (5 * 60 * 1000)   /* the whole download: a slow host can't hold the engine */

enum { R_APPLIED = 0, R_SKIPPED, R_FAILED, R_REFUSED };

static MG_PSRAM_BSS struct {
	beken_thread_t task;
	beken_semaphore_t go;
	volatile bool busy;
	volatile int verify_rc;
	uint32_t owner;      /* the setup's owner generation the word came under (mg_bk_setup_owner_gen) */
	bool force;
	uint32_t until;      /* the download's deadline */
	char url[URL_MAX];
	mgo_update_t u;      /* the running download */
	bool started;        /* the head came: u is set up */
	mgo_version_t running;
	uint32_t running_build;
	char why[120];
	uint32_t runs, applied, skipped, failed;
} O;

static void running_id(void)
{
	mg_smp_image_id_t id;
	mg_bk_ota_running_id(NULL, &id);
	O.running.major = id.version.major;
	O.running.minor = id.version.minor;
	O.running.revision = id.version.revision;
	O.running.build = id.version.build;
	O.running_build = id.build_id;
}

/* ---- the download's hooks ---- */

/* Past the download's deadline: the GET's connects, handshakes and reads end by it (mg_wifi_get_t.deadline), and the
 * hooks stop at once. */
static bool late(void)
{
	if ((int32_t)(rtos_get_time() - O.until) < 0) {
		return false;
	}
	snprintf(O.why, sizeof(O.why), "download failed: not done in %u s", (unsigned)(DOWNLOAD_MS / 1000));
	return true;
}

/* A re-setup or a Forget since the word came: the update stops before it installs. */
static bool owner_moved(void)
{
	if (mg_bk_setup_owner_gen() == O.owner) {
		return false;
	}
	snprintf(O.why, sizeof(O.why), "the gadget's owner changed: not installed");
	return true;
}

static int g_head(void *ctx, int status, long length)
{
	(void)ctx;
	if (late() || owner_moved()) {
		return -2;
	}
	if (status != 200) {
		snprintf(O.why, sizeof(O.why), "download failed: HTTP %d", status);
		return -2;
	}
	if (length < 72 || length > (long)CONFIG_OTA_PARTITION_SIZE + 4096) {
		snprintf(O.why, sizeof(O.why), length < 0 ? "download failed: no length" : "download failed: %ld bytes isn't an update file",
			 length);
		return -2;
	}
	mgo_update_init(&O.u, &mg_bk_ota_backend, &O.running, O.running_build, O.force, (uint64_t)length);
	O.started = true;
	return 0;
}

static int g_body(void *ctx, const uint8_t *data, size_t n)
{
	(void)ctx;
	if (late() || owner_moved()) {
		return -2;
	}
	int rc = mgo_update_feed(&O.u, data, n);
	if (rc == 0) {
		return 0;
	}
	if (rc == MGO_SKIP) {
		char v[24];
		mgo_version_str(&O.u.env.version, v, sizeof(v));
		BK_LOGI(TAG, "update file: version %s: not newer than the running one\r\n", v);
	}
	return rc < 0 ? rc : -3;   /* MGO_SKIP passes through as itself */
}

static void on_verified(int rc)
{
	O.verify_rc = rc;
}

/* ---- the answer ---- */

static void answer(int kind, const char *version, const char *why)
{
	char run[24];
	mgo_version_str(&O.running, run, sizeof(run));
	if (kind == R_APPLIED) {
		BK_LOGI(TAG, "@ota.url applied %s: restarting\r\n", version);
	} else if (kind == R_SKIPPED) {
		BK_LOGI(TAG, "@ota.url skipped: %s isn't newer than the running %s (force installs it)\r\n", version, run);
	} else {
		BK_LOGI(TAG, "@ota.url %s: %s\r\n", kind == R_REFUSED ? "refused" : "failed", why && why[0] ? why : "?");
	}
}

static int kind_of(int mgo)
{
	return mgo == MGO_APPLY ? R_APPLIED : mgo == MGO_SKIPPED ? R_SKIPPED : mgo == MGO_REFUSED ? R_REFUSED : R_FAILED;
}

static void run_one(void)
{
	char log_url[128], ua[48], ver[24] = "", run[24];
	mgh_url_for_log(O.url, log_url, sizeof(log_url));
	O.started = false;
	O.why[0] = 0;
	O.runs++;
	running_id();
	mgo_version_str(&O.running, run, sizeof(run));
	BK_LOGI(TAG, "ota.url: from %s (running %s%s)\r\n", log_url, run, O.force ? ", force" : "");
	mg_wifi_status_t ws;
	mg_wifi_status(&ws);
	if (ws.state != MG_WIFI_UP) {
		answer(R_FAILED, "", "Wi-Fi isn't connected");
		O.failed++;
		return;
	}
	if (!mg_bk_ota_claim_wifi(true)) {
		answer(R_FAILED, "", "busy: another update owns the update engine (Bluetooth, or one waiting for its restart), "
				     "or the gadget is restarting");
		O.failed++;
		return;
	}
	snprintf(ua, sizeof(ua), "MuseGadget-AIT1/%s", run);
	O.until = (rtos_get_time() + DOWNLOAD_MS) | 1u;   /* 0 is "no deadline" to the GET */
	mg_wifi_get_t g = {NULL, ua, IO_TIMEOUT_MS, true, g_head, g_body, O.until, O.until};
	char gw[96] = "";
	int rc = mg_wifi_https_get(O.url, &g, gw, sizeof(gw));
	if (O.started) {
		mgo_version_str(&O.u.env.version, ver, sizeof(ver));
	}
	int kind;
	const char *why = O.why;
	if (rc == 0 && O.started) {
		mg_smp_image_id_t id;
		int end = mgo_update_end(&O.u, &id);
		why = O.u.why;
		kind = kind_of(end);
		if (end == MGO_APPLY) {
			O.verify_rc = MG_SMP_EUNKNOWN;
			mg_bk_ota_set_front(&id, on_verified);
			int fr = mg_bk_ota_backend.finish(NULL);
			if (fr == MG_SMP_PENDING) {
				BK_LOGI(TAG, "%s downloaded, its SHA-256 matched: checking the install\r\n", ver);
				/* only the engine's holder touches it: the check's steps run here, not on the mg worker */
				while (mg_bk_ota_service()) {
					rtos_delay_milliseconds(VERIFY_STEP_MS);
				}
				fr = O.verify_rc;
			}
			mg_bk_ota_set_front(NULL, NULL);
			/* The last check and the commit in one hold of the lock every owner change takes: an owner change that
			 * completed first always stops it (the engine's port refuses the writes too); one that comes after
			 * finds the package marked, and it installs at the restart. */
			mg_lock();
			bool moved = fr == 0 && owner_moved();
			if (fr == 0 && !moved) {
				fr = mg_bk_ota_backend.commit(NULL, true);
			}
			mg_unlock();
			if (fr == 0 && !moved) {
				BK_LOGI(TAG, "ota.url: %s applied: restarting in %u ms, the bootloader installs it\r\n", ver,
					(unsigned)RESULT_FLUSH_MS);
				O.applied++;
				answer(R_APPLIED, ver, NULL);
				rtos_delay_milliseconds(RESULT_FLUSH_MS);
				mg_bk_smp_restart();   /* the claim stays: the restart ends it */
				return;
			}
			if (!moved) {
				snprintf(O.why, sizeof(O.why),
					 fr == MG_SMP_ECORRUPT ? "the install check failed: a damaged package (see the log)"
								: "the install check refused the image (rc %d, see the log)",
					 fr);
			}
			why = O.why;
			kind = !moved && fr == MG_SMP_EINVAL ? R_REFUSED : R_FAILED;
		}
	} else if (O.started) {
		kind = kind_of(mgo_update_stopped(&O.u, rc));
		why = O.u.why[0] ? O.u.why : O.why;
		if (!why[0]) {
			snprintf(O.why, sizeof(O.why), "download failed: %s", gw[0] ? gw : "?");
			why = O.why;
		}
	} else {
		kind = R_FAILED;
		if (!O.why[0]) {
			snprintf(O.why, sizeof(O.why), "download failed: %s", gw[0] ? gw : "?");
		}
	}
	if (O.started && O.u.begun) {
		mg_bk_ota_backend.abort(NULL);
	}
	mg_bk_ota_claim_wifi(false);
	BK_LOGW(TAG, "ota.url: %s%s\r\n", kind == R_SKIPPED ? "skipped: " : kind == R_REFUSED ? "refused: " : "failed: ", why);
	if (kind == R_SKIPPED) {
		O.skipped++;
	} else {
		O.failed++;
	}
	answer(kind, ver, why);
}

static void task(void *arg)
{
	(void)arg;
	for (;;) {
		if (rtos_get_semaphore(&O.go, BEKEN_WAIT_FOREVER) == BK_OK) {
			run_one();
			memset(O.url, 0, sizeof(O.url));   /* a signed URL's token */
			O.busy = false;
		}
	}
}

/* ---- the word (the console's task, or the BLE worker for a Nordic UART line) ---- */

static void start(const char *url, size_t n, bool force)
{
	bool https = n > 8 && !strncmp(url, "https://", 8), http = n > 7 && !strncmp(url, "http://", 7);
	if (!(https || http) || n >= URL_MAX) {
		BK_LOGI(TAG, "@ota.url: the url must be https:// or http://\r\n");
		return;
	}
	if (!O.task) {
		BK_LOGI(TAG, "@ota.url: its task didn't start\r\n");
		return;
	}
	mg_lock();
	bool owner = mg_bk_console_owner_ok(), busy = O.busy;
	if (owner && !busy) {
		O.busy = true;
		O.owner = mg_bk_setup_owner_gen();
		O.force = force;
		memcpy(O.url, url, n);
		O.url[n] = 0;
	}
	mg_unlock();
	if (!owner) {
		BK_LOGI(TAG, "@ota.url: the gadget's owner changed since this line came: refused\r\n");
		return;
	}
	if (busy) {
		BK_LOGI(TAG, "@ota.url: busy: an update is already running\r\n");
		return;
	}
	BK_LOGI(TAG, "@ota.url started (the result follows)\r\n");
	rtos_set_semaphore(&O.go);
}

#endif

/* "ota.url <url> [force]": true when the line is this word. The consoles hand it over whole (mg_bk_console.c: the
 * shell looks "ota.url" up as "ota?", the console's own word; a Nordic UART line is at most 159 characters). */
static bool line(const char *l)
{
	if (strncmp(l, "ota.url", 7) || (l[7] && l[7] != ' ')) {
		return false;
	}
#if MG_BK_RELEASE
	BK_LOGI(TAG, "@ota.url: a bench build word (tools/build.sh --bench)\r\n");
#else
	const char *url = l + 7;
	while (*url == ' ') {
		url++;
	}
	size_t n = strcspn(url, " ");
	const char *rest = url + n;
	while (*rest == ' ') {
		rest++;
	}
	if (!n || (*rest && strcmp(rest, "force"))) {
		BK_LOGI(TAG, "@ota.url <url> [force]: install this board's update file (.smp.bin) from the url\r\n");
	} else {
		start(url, n, *rest != 0);
	}
#endif
	return true;
}

void mg_ota_wifi_start(void)
{
#if !MG_BK_RELEASE
	if (rtos_init_semaphore(&O.go, 1) != BK_OK ||
	    rtos_create_thread(&O.task, BEKEN_APPLICATION_PRIORITY, "mg_ota", task, TASK_STACK, NULL) != BK_OK) {
		O.task = NULL;
		BK_LOGE(TAG, "ota.url didn't start\r\n");
	}
#endif
	mg_bk_console_set_ext(line);
}
