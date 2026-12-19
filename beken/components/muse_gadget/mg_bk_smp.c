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
 * Firmware updates over Bluetooth: the MCUmgr SMP service the Muse apps and
 * mcumgr speak, on the SMP core shared with the ESP32 SDK, over the BK7258
 * update engine (mg_bk_ota.c). This file is the platform under the core (GATT
 * send, memory, reset, media stop, who may change the image), the engine's
 * port onto Armino's flash driver, and the image's id. The GATT
 * characteristic itself is in mg_bk_ble.c's table; its writes, the disconnect
 * and the rounds reach the core here, all on the mg worker. docs/ota.md.
 */
#include <stdio.h>
#include <string.h>

#include <components/log.h>
#include <components/system.h>
#include <driver/flash.h>
#include <os/mem.h>
#include <os/os.h>

#include "mg_play.h"
#include "mg_proto.h"
#include "mg_smp.h"

#include "mg_bk.h"
#include "mg_bk_ota.h"
#include "mg_bk_priv.h"

#if defined(__has_include)
#if __has_include("mg_bk_build_id.h")
#include "mg_bk_build_id.h"   /* written by tools/build.sh: a hash of the sources and the variant */
#endif
#endif
#ifndef MG_BK_BUILD_ID
#define MG_BK_BUILD_ID 0u
#endif

#define TAG "mg.smp"

/* What this image is: its version and build id as tools/package_ota.py reads them from the built image and
 * stamps them into the envelope; the verify finds the same 40 bytes in an uploaded image. */
__attribute__((used, section(".rodata.mg_build_id"))) const mg_bk_image_id_t mg_bk_image_id = {
	.magic = MG_BK_IMAGE_ID_MAGIC,
	.model = MG_BK_MODEL,
	.version = MG_BK_FW_VERSION,
	.build_id = MG_BK_BUILD_ID,
};

mg_play_t *mg_play_get(void);   /* mg_bk_ble.c */

/* The audio path (aitoy_audio): stopped for an update, back if it ends without a commit. */
bool aitoy_audio_running(void);
void aitoy_audio_stop(void);
int aitoy_audio_path_start(void);
/* The storage component's USB (ait_usb.c): a host's 1200-baud restart never cuts an update; false: it is decided. */
bool aitoy_restart_hold(void);
void aitoy_restart_release(void);

#define RESET_TX_MS 300        /* the OS reset's response leaves before the disconnect */
#define RESET_DISCONNECT_MS 300
#define FAST_IDLE_MS 5000      /* the short connection interval ends this long after the core went idle */
#define UI_REFRESH_MS 1000

static uint32_t s_reset_at, s_reboot_at;
static bool s_audio_stopped, s_fast;
static uint32_t s_idle_since;

/* One update at a time: who holds the engine (0 none, 1 the SMP core, 2 ota.url over Wi-Fi), the only writers of the
 * ota partition (the SDK's own HTTP update words are off in both images, CONFIG_OTA_HTTP). Only the holder touches the
 * engine: the SMP core from the mg worker, ota.url from its own task. */
enum { OWNER_SMP = 1, OWNER_WIFI = 2 };
static volatile uint8_t s_owner;
/* The setup the holder took the engine under (mg_bk_setup_owner_gen): once the owner changes (a re-setup, Forget,
 * unpair or a revoked refresh token) the holder writes nothing more to flash, so a former owner's update, over
 * Bluetooth or Wi-Fi, never stores or commits another byte (port_write). A package marked before the change still
 * installs at the next restart. */
static volatile uint32_t s_claim_gen;
static volatile bool s_stale_said;
/* The owner the SMP core's transfer was last checked against (worker only). */
static uint32_t s_smp_gen;

static bool claim_stale(void)
{
	if (!mg_bk_ota_claim_stale(s_owner != 0, s_claim_gen, mg_bk_setup_owner_gen())) {
		return false;
	}
	if (!s_stale_said) {
		s_stale_said = true;
		BK_LOGW(TAG, "the owner changed: the update under way stores nothing more\r\n");
	}
	return true;
}

/* ---- the engine's port ---- */
int mg_bk_ota_port_read(uint32_t addr, void *buf, uint32_t n)
{
	return bk_flash_read_bytes(addr, buf, n) == BK_OK ? 0 : -1;
}

/* Every erase and program: the claim's check and the write in one hold of mg_lock, which every owner change holds
 * too, so an owner change that completed first always stops the write, the commit's magic (written last) included.
 * mg_lock before the flash lock, as everywhere. */
static int port_write(uint32_t addr, const void *buf, uint32_t n)
{
	mg_lock();
	int rc = claim_stale() ? -1 : mg_bk_flash_ota(addr, buf, n);
	mg_unlock();
	return rc;
}

int mg_bk_ota_port_erase(uint32_t addr)
{
	return port_write(addr, NULL, MG_BK_OTA_SECTOR);
}

int mg_bk_ota_port_program(uint32_t addr, const void *buf, uint32_t n)
{
	return port_write(addr, buf, n);
}

void *mg_bk_ota_port_alloc(uint32_t n, bool dma)
{
	return dma ? os_malloc(n) : psram_malloc(n);   /* the flash driver's CP side reads only internal RAM safely */
}

void mg_bk_ota_port_free(void *p)
{
	os_free(p);
}

void mg_bk_ota_port_log(const char *line)
{
	BK_LOGI(TAG, "%s\r\n", line);
}

void mg_bk_ota_port_pause(uint32_t ms)
{
	rtos_delay_milliseconds(ms);   /* outside mg_lock: port_write holds it only around each erase and program */
}

const mg_bk_image_id_t *mg_bk_ota_port_self(void)
{
	return &mg_bk_image_id;
}

/* ---- the platform ---- */
static int pf_send(void *ctx, const uint8_t *buf, uint16_t n)
{
	(void)ctx;
	int rc = mg_bk_ble_smp_notify(buf, n);
	return rc == 0 ? 0 : rc > 0 ? MG_SMP_EAGAIN : -1;
}

static uint16_t pf_mtu(void *ctx)
{
	(void)ctx;
	uint16_t m = mg_bk_ble_mtu();
	return m < 23 ? 23 : m > 515 ? 515 : m;
}

static void pf_reset(void *ctx)
{
	(void)ctx;
	if (!s_reset_at && !s_reboot_at) {
		s_reset_at = mg_now_ms() + RESET_TX_MS;
		if (!s_reset_at) {
			s_reset_at = 1;
		}
		BK_LOGI(TAG, "reset asked: disconnect, then restart\r\n");
	}
}

/* Takes the engine for `who` when nobody holds it; gives it back only when `who` holds it, so a late release never
 * ends another front end's claim. The claim holds off a host's 1200-baud restart (ait_usb.c) until it is given back
 * (a committed package keeps it until its restart), and fails once that restart is decided. */
static bool owner_swap(uint8_t who, bool claim)
{
	if (claim && !aitoy_restart_hold()) {
		return false;
	}
	uint32_t f = rtos_enter_critical();
	bool ok = s_owner == (claim ? 0 : who);
	if (ok) {
		s_owner = claim ? who : 0;
	}
	rtos_exit_critical(f);
	if (claim != ok) {
		aitoy_restart_release();   /* the engine given back, or a claim that failed */
	}
	return ok;
}

/* The holder, before it gives the engine back: the audio path again after an update that ended without a commit. */
static void media_restart(void)
{
	if (s_audio_stopped) {
		s_audio_stopped = false;
		aitoy_audio_path_start();
	}
}

static bool pf_claim(void *ctx, bool claim)
{
	(void)ctx;
	if (!claim) {
		if (s_owner == OWNER_SMP) {
			media_restart();
			owner_swap(OWNER_SMP, false);
		}
		return true;
	}
	if (!owner_swap(OWNER_SMP, true)) {
		BK_LOGW(TAG, "an ota.url download over Wi-Fi owns the update engine, or the gadget is restarting: refused\r\n");
		return false;
	}
	s_claim_gen = s_smp_gen;   /* the owner this request was checked under (owner_sync) */
	s_stale_said = false;
	return true;
}

static void pf_media_stop(void *ctx);

bool mg_bk_ota_claim_wifi(bool claim)
{
	if (!claim) {
		if (s_owner == OWNER_WIFI) {
			media_restart();   /* as after an SMP abort */
			owner_swap(OWNER_WIFI, false);
		}
		return true;
	}
	/* The SMP core holds the claim from an upload's first chunk until it fails or the restart (receiving, held for
	 * its resume, staged, committed): its state is the worker's alone, never read here. */
	if (!owner_swap(OWNER_WIFI, true)) {
		return false;
	}
	/* a package already waiting for its restart */
	mg_bk_ota_status_t st;
	mg_bk_ota_status(&st);
	if (st.phase != MG_BK_OTA_IDLE) {
		owner_swap(OWNER_WIFI, false);
		return false;
	}
	s_claim_gen = mg_bk_setup_owner_gen();
	s_stale_said = false;
	pf_media_stop(NULL);
	return true;
}

void mg_bk_smp_restart(void)
{
	pf_reset(NULL);
}

static void pf_media_stop(void *ctx)
{
	(void)ctx;
	mg_proto_t *p = mg_proto_get();
	mg_play_t *pl = mg_play_get();
	mg_lock();
	if (mg_play_active(pl)) {
		mg_play_stop(pl, false);
		pl->state = MG_PLAY_DONE;
		mg_proto_stream_finished(p);
	}
	mg_proto_video_stop(p);
	mg_capture_req()->requested = false;
	mg_unlock();
	mg_bk_audio_capture_request(false);
	if (aitoy_audio_running()) {
		aitoy_audio_stop();
		s_audio_stopped = true;
	}
	BK_LOGI(TAG, "media stopped for the update\r\n");
}

static void *pf_mem_get(void *ctx, uint8_t kind, uint32_t size)
{
	(void)ctx;
	(void)kind;
	void *b = os_malloc(size);
	if (b && ((uintptr_t)b & 7)) {
		os_free(b);
		b = NULL;
	}
	return b;
}

static void pf_mem_put(void *ctx, uint8_t kind, void *block)
{
	(void)ctx;
	(void)kind;
	os_free(block);
}

static void pf_wake(void *ctx)
{
	(void)ctx;
	mg_ble_kick();
}

static uint32_t pf_now(void *ctx)
{
	(void)ctx;
	return mg_now_ms();
}

static void pf_log(void *ctx, const char *line)
{
	(void)ctx;
	BK_LOGI(TAG, "%s\r\n", line);
}

/* Who may change the image: bench builds anyone; a release build a central that passed this connection's token
 * proof (the Muse app), in SAFE too (the token proof runs there, so the app can replace an image that keeps
 * failing). This board has no confirm-press prompt for updates, so any other client is refused (rc 11): it updates
 * a release unit over the UART download. Reads stay open. */
static bool pf_may_change(void *ctx, uint8_t op)
{
	(void)ctx;
	(void)op;
	if (!MG_BK_RELEASE) {
		return true;
	}
	mg_lock();
	bool proven = mg_proto_proof_matched(mg_proto_get());
	mg_unlock();
	return proven;
}

/* Inline, one slot: each request is handled on the worker as its last write arrives; the worker's queue holds the
 * client's window meanwhile (up to 3 requests; max_writes keeps them inside the queue at any MTU). */
static const mg_smp_config_t s_cfg = {
	.slot_size = MG_BK_SMP_SLOT,
	.buf_size = MG_BK_SMP_BUF,
	.rx_slots = 1,
	.buf_count = MG_BK_SMP_BUF_COUNT,
	.max_writes = MG_BK_SMP_MAX_WRITES,
	.inline_rx = 1,
	.resume_hold_s = MG_BK_SMP_RESUME_S,
};

static const mg_smp_platform_t s_pf = {
	.send = pf_send,
	.mtu = pf_mtu,
	.record_get = mg_bk_ota_record_get,
	.record_put = mg_bk_ota_record_put,
	.running_id = mg_bk_ota_running_id,
	.reset = pf_reset,
	.ota_claim = pf_claim,
	.media_stop = pf_media_stop,
	.mem_get = pf_mem_get,
	.mem_put = pf_mem_put,
	.wake = pf_wake,
	.now_ms = pf_now,
	.log = pf_log,
	.may_change = pf_may_change,
};

static const mg_smp_env_t s_env = {&s_cfg, &s_pf, &mg_bk_ota_backend};

/* ---- the worker's side (mg_bk_ble.c) ---- */
/* Before the core handles anything: an owner change since the last call ends the transfer the former owner was
 * allowed (mg_bk_smp_owner_changed); the link stays, and a new owner proves and starts again. */
static void owner_sync(void)
{
	uint32_t g = mg_bk_setup_owner_gen();
	if (g != s_smp_gen) {
		s_smp_gen = g;
		if (mg_smp_upload_active()) {
			BK_LOGW(TAG, "the owner changed: the update under way ends\r\n");
		}
		mg_bk_smp_owner_changed(&s_env);
	}
}

void mg_bk_smp_rx(const uint8_t *data, uint16_t len)
{
	s_idle_since = 0;
	owner_sync();
	mg_smp_rx(&s_env, data, len);
	if (!s_fast && mg_smp_upload_active()) {
		s_fast = true;   /* an image upload runs on this link (not just a read): a short connection interval meanwhile */
		mg_bk_ble_fast_link(true);
	}
}

void mg_bk_smp_disconnected(void)
{
	s_fast = false;
	mg_smp_disconnect(&s_env);
}

/* The update's phase for the eyes, when it changes and every second meanwhile. */
static void ui_progress(uint32_t now)
{
	static uint8_t shown, pct_shown;
	static uint32_t at;
	mg_bk_ota_status_t st;
	uint8_t ui = 0, pct = 0;
	mg_bk_ota_status(&st);
	if (st.phase == MG_BK_OTA_RECEIVING) {
		if (!mg_bk_connected() && s_owner != OWNER_WIFI) {
			return;   /* the link is gone: the upload waits for its resume, the caption runs out */
		}
		ui = MG_BK_UPDATE_RECEIVING;
		pct = st.total ? (uint8_t)((uint64_t)st.done * 100 / st.total) : 0;
	} else if (st.phase == MG_BK_OTA_VERIFYING || st.phase == MG_BK_OTA_STAGED) {
		ui = MG_BK_UPDATE_INSTALLING;
	} else if (st.phase == MG_BK_OTA_COMMITTED) {
		if (!s_reset_at && !s_reboot_at) {
			return;   /* marked, no restart asked yet: the caption runs out */
		}
		ui = MG_BK_UPDATE_RESTARTING;
	} else if (shown == MG_BK_UPDATE_RECEIVING || shown == MG_BK_UPDATE_INSTALLING) {
		ui = MG_BK_UPDATE_STOPPED;   /* ended without an install (a refused file, a lost link's hold ran out) */
	}
	if (ui != shown || pct != pct_shown || (ui && ui != MG_BK_UPDATE_STOPPED && now - at >= UI_REFRESH_MS)) {
		if (ui) {
			mg_bk_ui_update(ui, pct);
		}
		shown = ui == MG_BK_UPDATE_STOPPED ? 0 : ui;
		pct_shown = pct;
		at = now;
	}
}

void mg_bk_smp_service(void)
{
	owner_sync();
	if (s_owner == OWNER_SMP) {
		mg_bk_ota_service();   /* a verify step, while one runs (ota.url runs its own on its task) */
	}
	mg_smp_poll(&s_env);
	uint32_t now = mg_now_ms();
	ui_progress(now);
	if (s_fast && mg_smp_idle() && !mg_smp_upload_active()) {
		if (!s_idle_since) {
			s_idle_since = now ? now : 1;
		} else if (now - s_idle_since >= FAST_IDLE_MS) {
			s_fast = false;
			s_idle_since = 0;
			mg_bk_ble_fast_link(false);
		}
	} else {
		s_idle_since = 0;
	}
	if (s_reset_at && (int32_t)(now - s_reset_at) >= 0) {
		s_reset_at = 0;
		s_reboot_at = now + RESET_DISCONNECT_MS;
		mg_bk_ble_disconnect();
	}
	if (s_reboot_at && (int32_t)(now - s_reboot_at) >= 0) {
		BK_LOGI(TAG, "restarting for the update\r\n");
		mg_bk_store_flush();
		rtos_delay_milliseconds(20);
		bk_reboot_ex(RESET_SOURCE_OTA_REBOOT);   /* a planned restart: the boot guard doesn't count it */
	}
}

uint32_t mg_bk_smp_wait_ms(void)
{
	mg_bk_ota_status_t st;
	mg_bk_ota_status(&st);
	if ((st.phase == MG_BK_OTA_VERIFYING && s_owner == OWNER_SMP) || s_reset_at || s_reboot_at) {
		return 5;
	}
	return mg_smp_idle() && !s_fast ? 500 : 50;
}

int mg_bk_smp_status(char *out, size_t cap)
{
	mg_bk_ota_status_t st;
	mg_smp_image_id_t id;
	uint32_t capacity;
	static const char *phase[] = {"idle", "receiving", "verifying", "verified", "committed (installs at the restart)"};
	int lr = mg_bk_ota_layout(&capacity);
	mg_bk_ota_status(&st);
	mg_bk_ota_running_id(NULL, &id);
	return snprintf(out, cap, "running %s %u.%u.%u+%u build %08x, %s %u/%u, bootloader table %s (app region %u), core %s",
			MG_BK_MODEL, id.version.major, id.version.minor, id.version.revision, (unsigned)id.version.build,
			(unsigned)id.build_id, st.phase < 5 ? phase[st.phase] : "?", (unsigned)st.done, (unsigned)st.total,
			lr ? "MISMATCH: updates off" : "ok", (unsigned)capacity, mg_smp_idle() ? "idle" : "busy");
}

int mg_bk_smp_check(void)
{
	return mg_smp_check(&s_env);
}
