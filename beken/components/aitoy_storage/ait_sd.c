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
 * The SD NAND (CSNP1GCR01, 1 Gbit, on SDIO: SD_CLK P14, SD_CMD P15, SD_D0 P16, D1-D3 P17-P19).
 * The SDK's driver runs it one bit wide from P14-P16 (the SDK's GPIO table maps them;
 * CONFIG_SDCARD_BUSWIDTH_4LINE is off). Its supply NAND_VDD is LDO_3V3 through R45 (0R), the rail the
 * eyes, NFC and motor share (P52).
 *
 * FatFs volume "1:" (the SDK's "sdcard" device), mounted through the SDK's VFS at /sd0 so every
 * component can open /sd0/... paths. The mount runs on its own task after the boot: a missing or
 * unformatted card is logged and the boot goes on. Formatting only on "sd format yes".
 */
#include <stdio.h>
#include <string.h>

#include <components/log.h>
#include <os/mem.h>
#include <os/os.h>
#include <driver/gpio.h>
#include <driver/pwr_clk.h>
#include <driver/sd_card.h>

#include "bk_partition.h"
#include "ff.h"

/* bk_filesystem.h (its bk_vfs.h DIR clashes with FatFs's) */
int bk_vfs_mount(const char *source, const char *target, const char *fs_type, unsigned long mount_flags,
		 const void *data);
int bk_vfs_umount(const char *target);

#include "aitoy_storage.h"
#include "ait_storage_priv.h"
#include "mg_bk.h"

#define TAG "ait.sd"
#define VOL "1:"
#define MOUNT_DELAY_MS 1500
#define FORGET_RETRY_MS 5000
#define FORGET_TRIES 12   /* a format or a record that keeps failing: tried this often, then the card stays unused */

#ifndef CONFIG_LDO3V3_CTRL_GPIO
#define CONFIG_LDO3V3_CTRL_GPIO GPIO_52
#endif
/* An application vote on LDO_3V3 that is never withdrawn: the SDK's SDIO and NFC code vote it on
 * and off as their own module; when the last vote goes the GPIO drives the rail off, eyes included. */
#define LDO_VOTE_STORAGE (GPIO_CTRL_LDO_MODULE_APP_BASE + 6)

enum { REQ_NONE, REQ_MOUNT, REQ_UMOUNT, REQ_FORMAT, REQ_LEND, REQ_RETURN };
static const char *const REQ_NAME[] = {"", "mount", "umount", "format", "lend", "return"};
#define USERS_MAX 8

/* D.lock covers the holders and every change of the state away from MOUNTED (take()), so a holder never
 * keeps a card that is being unmounted, formatted or lent; the SD task alone changes the state. */
static struct {
	beken_mutex_t lock;
	beken_semaphore_t wake, done;
	beken_thread_t task;
	volatile uint8_t state;
	int req;                        /* the request waiting or running (one at a time), its ticket and result */
	uint32_t ticket, done_ticket;
	int req_rc;
	bool waited;                    /* its caller waits: the slot stays taken until it has read the result */
	bool req_bound;                 /* it runs only while the owner it came under holds (a Nordic UART line's, a */
	uint32_t req_gen;               /* Muse call's): that owner's generation (mg_bk_setup_owner_gen) */
	bool forget;                    /* the card's owner is to be checked (aitoy_storage_forget_owner, or the start's */
	int forget_rc;                  /* own check): until it matches the set, nobody takes or lends the card; the */
	uint32_t forget_seq;            /* last try's result; one more per call (a call mid-try gets a try of its own) */
	bool formatted;                 /* formatted for forget_seq: only recording the owner is left (no format again) */
	uint32_t formatted_seq;
	int tries;                      /* formats or records that failed; FORGET_TRIES of them: no more this boot */
	uint32_t ok_gen;                /* the set's generation (mg_bk_setup_owner_gen) the last check settled for: a */
	                                /* newer one holds the card again until checked */
	bool mount_owed;                /* the check put off the first mount, or ended a loan: mounted once it settles */
	char users[USERS_MAX][16];
	int nusers;
	uint8_t fs_type;
	uint64_t total, free;
	uint32_t card_blocks, card_type;
	bool started;
} D;

static void lock(void)
{
	if (D.lock) {
		rtos_lock_mutex(&D.lock);
	}
}

static void unlock(void)
{
	if (D.lock) {
		rtos_unlock_mutex(&D.lock);
	}
}

const char *aitoy_sd_state_name(uint8_t s)
{
	switch (s) {
	case AITOY_SD_STARTING:
		return "starting";
	case AITOY_SD_MOUNTED:
		return "mounted";
	case AITOY_SD_NO_CARD:
		return "no card";
	case AITOY_SD_NO_FS:
		return "not formatted";
	case AITOY_SD_LENT:
		return "lent to the USB host";
	case AITOY_SD_UNMOUNTED:
		return "unmounted";
	case AITOY_SD_FORMATTING:
		return "formatting";
	default:
		return "?";
	}
}

const char *aitoy_sd_fs_name(uint8_t t)
{
	switch (t) {
	case FS_FAT12:
		return "FAT12";
	case FS_FAT16:
		return "FAT16";
	case FS_FAT32:
		return "FAT32";
	case FS_EXFAT:
		return "exFAT";
	default:
		return "-";
	}
}

static void refresh_free(void)
{
	DWORD nfree = 0;
	FATFS *fs = NULL;
	if (f_getfree(VOL, &nfree, &fs) == FR_OK && fs) {
#if FF_MAX_SS != FF_MIN_SS
		uint32_t ss = fs->ssize;
#else
		uint32_t ss = FF_MIN_SS;
#endif
		uint64_t cl = (uint64_t)fs->csize * ss;
		lock();
		D.fs_type = fs->fs_type;
		D.total = (uint64_t)(fs->n_fatent - 2) * cl;
		D.free = (uint64_t)nfree * cl;
		unlock();
	}
}

static bool card_up(void)
{
	bk_pm_module_vote_ctrl_external_ldo(LDO_VOTE_STORAGE, CONFIG_LDO3V3_CTRL_GPIO, GPIO_OUTPUT_STATE_HIGH);
	if (bk_sd_card_init() != BK_OK) {
		return false;
	}
	sd_card_info_t ci = { 0 };
	bk_sd_card_get_card_info(&ci);
	lock();
	D.card_blocks = bk_sd_card_get_card_size();
	D.card_type = ci.card_type;
	unlock();
	return true;
}

static int do_mount(void)
{
	if (D.state == AITOY_SD_MOUNTED) {
		return 0;
	}
	if (D.state == AITOY_SD_LENT) {
		return -13;
	}
	uint32_t t0 = rtos_get_time();
	if (!card_up()) {
		D.state = AITOY_SD_NO_CARD;
		BK_LOGW(TAG, "@sd no card: the SD NAND didn't answer (%u ms)\r\n", (unsigned)(rtos_get_time() - t0));
		return -1;
	}
	struct bk_fatfs_partition part = { 0 };
	part.part_type = FATFS_DEVICE;
	part.part_dev.device_name = FATFS_DEV_SDCARD;
	part.mount_path = AITOY_SD_ROOT;
	if (bk_vfs_mount("SOURCE_NONE", AITOY_SD_ROOT, "fatfs", 0, &part) != 0) {
		D.state = AITOY_SD_NO_FS;
		BK_LOGW(TAG, "@sd card %u MB, no FAT filesystem: \"sd format yes\" makes one\r\n",
			(unsigned)(D.card_blocks / 2048));
		return -2;
	}
	D.state = AITOY_SD_MOUNTED;
	refresh_free();
	BK_LOGI(TAG, "@sd mounted %s at %s: %u MB, %u MB free (card %u MB, %u ms)\r\n", aitoy_sd_fs_name(D.fs_type),
		AITOY_SD_ROOT, (unsigned)(D.total >> 20), (unsigned)(D.free >> 20), (unsigned)(D.card_blocks / 2048),
		(unsigned)(rtos_get_time() - t0));
	return 0;
}

/* The card leaves the filesystem for an unmount, a format or the USB host: refused while anyone holds it
 * (-3) or the USB host has it (-13). Under the lock acquire takes, the state leaves MOUNTED before the
 * unmount, so nobody acquires it from then on; a failed unmount puts it back (-1). */
static bool held_locked(bool *wake);
static void wake_if(bool wake);

/* A loan is decided in the same hold of D's lock as the card's hold for an owner check (-3 while it's held). */
static int take(uint8_t to)
{
	bool wake = false;
	lock();
	uint8_t was = D.state;
	int rc = was == AITOY_SD_LENT ? -13 : D.nusers ? -3 : to == AITOY_SD_LENT && held_locked(&wake) ? -3 : 0;
	if (!rc) {
		D.state = AITOY_SD_UNMOUNTED;
	}
	unlock();
	wake_if(wake);
	if (rc) {
		return rc;
	}
	if (was == AITOY_SD_MOUNTED) {
		int r = bk_vfs_umount(AITOY_SD_ROOT);
		if (r != 0) {
			D.state = was;
			BK_LOGW(TAG, "@sd umount failed (%d)\r\n", r);
			return -1;
		}
	}
	D.state = to;
	return 0;
}

static int do_format(void)
{
	int rc = take(AITOY_SD_FORMATTING);
	if (rc) {
		return rc;
	}
	if (!card_up()) {
		D.state = AITOY_SD_NO_CARD;
		BK_LOGW(TAG, "@sd format: no card\r\n");
		return -1;
	}
	const UINT work_len = 4096;
	void *work = os_malloc(work_len);
	if (!work) {
		D.state = AITOY_SD_UNMOUNTED;
		return -4;
	}
	uint32_t t0 = rtos_get_time();
	FRESULT fr = f_mkfs(VOL, FM_FAT | FM_FAT32, 0, work, work_len);
	os_free(work);
	if (fr != FR_OK) {
		D.state = AITOY_SD_NO_FS;
		BK_LOGW(TAG, "@sd format failed (FatFs %d)\r\n", (int)fr);
		return -5;
	}
	BK_LOGI(TAG, "@sd format done in %u ms\r\n", (unsigned)(rtos_get_time() - t0));
	D.state = AITOY_SD_UNMOUNTED;
	return do_mount();
}

/* Under D's lock: whether the card is held for its owner's check. A change of the set since the last check settled
 * holds it again (a check of its own, the SD task woken: *wake), whoever else was or wasn't told. */
static bool held_locked(bool *wake)
{
	if (!D.forget && D.ok_gen != mg_bk_setup_owner_gen()) {
		D.forget = true;
		D.forget_rc = 0;
		D.forget_seq++;
		D.tries = 0;
		*wake = true;
	}
	return D.forget;
}

static void wake_if(bool wake)
{
	if (wake && D.wake) {
		rtos_set_semaphore(&D.wake);
	}
}

static bool forget_due(void)
{
	bool wake = false;
	lock();
	bool due = held_locked(&wake);
	unlock();
	wake_if(wake);
	return due;
}

/* A try is due: a check waits, and FORGET_TRIES formats or records haven't failed yet. */
static bool forget_try_due(void)
{
	bool wake = false;
	lock();
	bool due = held_locked(&wake) && D.tries < FORGET_TRIES;
	unlock();
	return due;
}

/* The card's owner checked against the set that stands (mg_bk_setup_card_due), right before anything is done: still
 * the same owner, nothing to do. Otherwise the card's face leaves the eyes and lets go of the card, and a loan to the
 * USB host ends (its block I/O first: a transfer under way finishes, none starts); then another owner's files go (the
 * card is formatted, and the set that stands is recorded as its owner), and while whose card it is can't be read
 * nothing more is done. It settles only for the set's generation it checked: a change meanwhile gets a check of its
 * own. Settled as the same owner, a mount the check put off (the first, or after it ended a loan) is done. Tried again
 * every FORGET_RETRY_MS until done: while the owner isn't known, as long as it takes; while something holds the card,
 * with no card, after a failed format or record (after a format only the record is tried again), FORGET_TRIES times at
 * most, and then the card stays unused until a restart. */
static void forget_card(void)
{
	lock();
	uint32_t seq = D.forget_seq;
	bool formatted = D.formatted && D.formatted_seq == seq;
	unlock();
	uint32_t gen = mg_bk_setup_owner_gen();   /* before the check: a change after it isn't settled by it */
	int due = mg_bk_setup_card_due(), rc = 0;
	if (due != 0 && !formatted) {
		aitoy_eyes_stop();
		if (D.state == AITOY_SD_LENT) {
			ait_usb_disk_drop();
			ait_sd_sync();
			D.state = AITOY_SD_UNMOUNTED;
			D.mount_owed = true;
			BK_LOGI(TAG, "@sd the USB host's loan ended: the card's owner is being settled\r\n");
		}
	}
	if (due < 0) {
		rc = -7;   /* whose card it is isn't known yet */
	} else if (due > 0) {
		if (!formatted) {
			rc = do_format();
			if (!rc) {
				D.mount_owed = false;   /* the format mounts the card */
				lock();
				D.formatted = true;
				D.formatted_seq = seq;
				unlock();
			}
		}
		if (!rc && mg_bk_setup_card_formatted() != 0) {
			rc = -6;
		}
	}
	if (!rc && due == 0 && D.mount_owed) {
		rc = do_mount();   /* the same owner's card: mounted as before the check; one that fails is tried again */
		D.mount_owed = rc != 0;
	}
	lock();
	bool changed = rc != D.forget_rc, gave_up = false, again = false;
	D.forget_rc = rc;
	if (!rc && D.forget_seq == seq && mg_bk_setup_owner_gen() == gen) {
		D.forget = D.formatted = false;
		D.tries = 0;
		D.ok_gen = gen;
	} else if (!rc) {
		again = true;   /* the set changed, or another check came, meanwhile: checked again at once */
	} else if (rc != -7) {
		gave_up = ++D.tries == FORGET_TRIES;
	}
	unlock();
	wake_if(again);
	if (!rc && due > 0) {
		BK_LOGI(TAG, "@sd the former owner's files are gone: the card is formatted\r\n");
	} else if (gave_up) {
		BK_LOGE(TAG, "@sd the card's owner couldn't be settled (%d): the card stays unused until a restart\r\n", rc);
	} else if (changed && rc) {
		BK_LOGW(TAG, "@sd the card's owner isn't settled yet (%d%s): tried again every %u s\r\n", rc,
			rc == -7 ? ": whose card it is can't be read" : rc == -6 ? ": formatted, the owner not recorded" : "",
			(unsigned)(FORGET_RETRY_MS / 1000));
	}
}

/* Taken from the moment ait_sd_start() creates the lock, before its own check: one that lands while the storage starts
 * is found before the first mount. Before that, the start's own check sees the set it follows. */
int aitoy_storage_forget_owner(void)
{
	ait_nfc_forget_owner();
	if (!D.lock) {
		return -1;
	}
	lock();
	D.forget = true;
	D.forget_rc = 0;
	D.forget_seq++;
	D.tries = 0;
	unlock();
	if (D.wake) {
		rtos_set_semaphore(&D.wake);
	}
	return 0;
}

static void refused(const char *what, int rc)
{
	if (rc == -13) {
		BK_LOGW(TAG, "@sd %s refused: the USB host has the card (\"usb disk off\" gives it back)\r\n", what);
	} else if (rc == -3) {
		BK_LOGW(TAG, "@sd %s refused: the card is in use\r\n", what);
	}
}

static int run(int req)
{
	int rc = 0;
	switch (req) {
	case REQ_MOUNT:
		rc = do_mount();
		refused("mount", rc);
		break;
	case REQ_UMOUNT:
		rc = take(AITOY_SD_UNMOUNTED);
		refused("umount", rc);
		if (!rc) {
			D.mount_owed = false;   /* unmounted on purpose: no check mounts it again */
			BK_LOGI(TAG, "@sd unmounted\r\n");
		}
		break;
	case REQ_FORMAT:
		rc = do_format();
		refused("format", rc);
		break;
	case REQ_LEND:
		if (D.state == AITOY_SD_LENT) {
			break;
		}
		rc = take(AITOY_SD_LENT);
		if (!rc && !card_up()) {
			D.state = AITOY_SD_NO_CARD;
			rc = -1;
		}
		break;
	case REQ_RETURN:
		if (D.state == AITOY_SD_LENT) {
			D.state = AITOY_SD_UNMOUNTED;
		}
		rc = do_mount();
		break;
	default:
		break;
	}
	return rc;
}

static void sd_task(beken_thread_arg_t arg)
{
	(void)arg;
	rtos_delay_milliseconds(MOUNT_DELAY_MS);
	if (!forget_due()) {
		do_mount();
	} else {
		D.mount_owed = true;   /* the card's owner is settled first: another's is formatted before anything mounts it */
	}
	for (;;) {
		rtos_get_semaphore(&D.wake, forget_try_due() ? FORGET_RETRY_MS : BEKEN_WAIT_FOREVER);
		if (forget_try_due()) {
			forget_card();
		}
		/* A bound request starts only if its owner still holds, checked as this task takes it, in one hold of the lock
		 * every owner change takes (that lock, then D's): one admitted before an owner change never runs after it,
		 * however long it waited (the boot's mount, an earlier request). */
		mg_bk_setup_owner_lock();
		lock();
		int req = D.req;
		uint32_t ticket = D.ticket;
		bool done = D.done_ticket == ticket;
		bool stale = D.req_bound && D.req_gen != mg_bk_setup_owner_gen(), waited = D.waited;
		unlock();
		mg_bk_setup_owner_unlock();
		if (req == REQ_NONE || done) {
			continue;
		}
		int rc = stale ? -20 : run(req);
		if (stale && !waited) {
			BK_LOGI(TAG, "@sd %s: the gadget's owner changed since this line came: refused\r\n", REQ_NAME[req]);
		}
		lock();
		D.req_rc = rc;
		D.done_ticket = ticket;
		if (!D.waited) {
			D.req = REQ_NONE;
		}
		unlock();
		rtos_set_semaphore(&D.done);
	}
}

/* Runs a request on the SD task, one at a time (-10 while another waits or runs); waits up to wait_ms for
 * its own result (0: doesn't wait; -11: not in time). A waiting caller keeps the slot until it has read its
 * result, so a later request can't replace it; one that stops waiting hands the slot to the SD task, which
 * frees it when the request ends. Owned: taken only while the work in hand's owner holds (ait_job_owner_ok, -20),
 * in one hold of the lock every owner change takes (that lock, then D's), and bound to that owner when the work is
 * (ait_job_owner_bound): the SD task checks it again as it starts the request (-20 then). */
static int request(int req, uint32_t wait_ms, bool owned)
{
	if (owned) {
		mg_bk_setup_owner_lock();
	}
	lock();
	int busy = owned && !ait_job_owner_ok() ? -20 : !D.started || D.req != REQ_NONE ? -10 : 0;
	uint32_t ticket = 0;
	if (!busy) {
		ticket = ++D.ticket;
		D.req = req;
		D.waited = wait_ms != 0;
		D.req_bound = owned && ait_job_owner_bound();
		D.req_gen = mg_bk_setup_owner_gen();
	}
	unlock();
	if (owned) {
		mg_bk_setup_owner_unlock();
	}
	if (busy) {
		return busy;
	}
	rtos_set_semaphore(&D.wake);
	if (!wait_ms) {
		return 0;
	}
	uint32_t t0 = rtos_get_time();
	for (;;) {
		lock();
		bool done = D.done_ticket == ticket;
		int rc = D.req_rc;
		uint32_t el = rtos_get_time() - t0;
		if (done || el >= wait_ms) {
			D.waited = false;
			if (done) {
				D.req = REQ_NONE;
			}
		}
		unlock();
		if (done) {
			return rc;
		}
		if (el >= wait_ms) {
			return -11;
		}
		rtos_get_semaphore(&D.done, wait_ms - el);
	}
}

void ait_sd_start(void)
{
	if (D.started) {
		return;
	}
	if (rtos_init_mutex(&D.lock) != BK_OK || rtos_init_semaphore(&D.wake, 1) != BK_OK ||
	    rtos_init_semaphore(&D.done, 1) != BK_OK) {
		BK_LOGE(TAG, "no semaphores\r\n");
		return;
	}
	uint32_t gen = mg_bk_setup_owner_gen();
	D.ok_gen = gen;
	if (mg_bk_setup_card_due() != 0 || mg_bk_setup_owner_gen() != gen) {
		lock();
		D.forget = true;   /* another owner's card, or one not known yet: nobody takes it until that's settled */
		unlock();
		BK_LOGW(TAG, "@sd the card isn't known to be this owner's: its owner is settled first\r\n");
		rtos_set_semaphore(&D.wake);
	}
	if (rtos_create_thread(&D.task, AIT_PRIO_SD, "ait_sd", sd_task, 4096, NULL) != BK_OK) {
		BK_LOGE(TAG, "no task\r\n");
		return;
	}
	D.started = true;
}

static int sd_request(const char *what, uint32_t wait_ms, bool owned)
{
	for (int req = REQ_MOUNT; req <= REQ_RETURN; req++) {
		if (!strcmp(what, REQ_NAME[req])) {
			return request(req, wait_ms, owned);
		}
	}
	return -12;
}

int ait_sd_request_owned(const char *what, uint32_t wait_ms)
{
	return sd_request(what, wait_ms, true);
}

int ait_sd_request(const char *what, uint32_t wait_ms)
{
	return sd_request(what, wait_ms, false);
}

void aitoy_sd_info(aitoy_sd_info_t *out)
{
	memset(out, 0, sizeof(*out));
	if (aitoy_sd_acquire("info")) {
		refresh_free();
		aitoy_sd_release("info");
	}
	lock();
	out->state = D.state;
	out->fs_type = D.state == AITOY_SD_MOUNTED ? D.fs_type : 0;
	out->card_blocks = D.card_blocks;
	out->card_type = D.card_type;
	out->total_bytes = D.state == AITOY_SD_MOUNTED ? D.total : 0;
	out->free_bytes = D.state == AITOY_SD_MOUNTED ? D.free : 0;
	out->users = D.nusers;
	unlock();
}

bool aitoy_sd_mounted(void)
{
	return D.state == AITOY_SD_MOUNTED;
}

bool aitoy_sd_acquire(const char *who)
{
	bool ok = false, wake = false;
	lock();
	if (D.state == AITOY_SD_MOUNTED && !held_locked(&wake) && D.nusers < USERS_MAX) {
		snprintf(D.users[D.nusers], sizeof(D.users[0]), "%s", who ? who : "?");
		D.nusers++;
		ok = true;
	}
	unlock();
	wake_if(wake);
	return ok;
}

void aitoy_sd_release(const char *who)
{
	lock();
	for (int i = 0; i < D.nusers; i++) {
		if (!strncmp(D.users[i], who ? who : "?", sizeof(D.users[0]) - 1)) {
			memmove(D.users[i], D.users[i + 1], (size_t)(D.nusers - i - 1) * sizeof(D.users[0]));
			D.nusers--;
			break;
		}
	}
	unlock();
}

int ait_sd_users(char *out, size_t cap)
{
	size_t n = 0;
	lock();
	out[0] = 0;
	for (int i = 0; i < D.nusers && n < cap; i++) {
		n += (size_t)snprintf(out + n, cap - n, "%s%s", i ? ", " : "", D.users[i]);
	}
	int k = D.nusers;
	unlock();
	return k;
}

bool aitoy_sd_path(const char *in, char *out, size_t cap)
{
	if (!in) {
		return false;
	}
	while (*in == ' ') {
		in++;
	}
	const char *rel = in;
	if (!strncmp(in, AITOY_SD_ROOT, strlen(AITOY_SD_ROOT)) &&
	    (in[strlen(AITOY_SD_ROOT)] == '/' || in[strlen(AITOY_SD_ROOT)] == 0)) {
		rel = in + strlen(AITOY_SD_ROOT);
	}
	while (*rel == '/') {
		rel++;
	}
	/* no ".." component */
	for (const char *p = rel; *p;) {
		const char *e = strchr(p, '/');
		size_t n = e ? (size_t)(e - p) : strlen(p);
		if (n == 2 && p[0] == '.' && p[1] == '.') {
			return false;
		}
		p += n;
		while (*p == '/') {
			p++;
		}
	}
	int n = snprintf(out, cap, "%s%s%s", AITOY_SD_ROOT, *rel ? "/" : "", rel);
	if (n < 0 || (size_t)n >= cap) {
		return false;
	}
	/* no trailing slash */
	while (n > (int)strlen(AITOY_SD_ROOT) && out[n - 1] == '/') {
		out[--n] = 0;
	}
	return true;
}

/* The FatFs path of a /sd0/... path ("1:/..."). */
static void fat_path(const char *vfs, char *out, size_t cap)
{
	const char *rel = vfs + strlen(AITOY_SD_ROOT);
	snprintf(out, cap, VOL "%s", *rel ? rel : "/");
}

int ait_sd_list(const char *path, ait_sd_entry_fn fn, void *arg, int max)
{
	char vfs[96], fp[100];
	if (!aitoy_sd_path(path ? path : "", vfs, sizeof(vfs))) {
		return -2;
	}
	if (!aitoy_sd_acquire("list")) {
		return -1;
	}
	fat_path(vfs, fp, sizeof(fp));
	DIR dir;
	FILINFO fi;
	int n = -3;
	if (f_opendir(&dir, fp) == FR_OK) {
		n = 0;
		while (f_readdir(&dir, &fi) == FR_OK && fi.fname[0]) {
			if (n < max) {
				fn(fi.fname, (uint64_t)fi.fsize, (fi.fattrib & AM_DIR) != 0, arg);
			}
			n++;
		}
		f_closedir(&dir);
	}
	aitoy_sd_release("list");
	return n;
}

int ait_sd_stat(const char *vfs_path, uint64_t *size, bool *dir)
{
	char fp[100];
	FILINFO fi;
	fat_path(vfs_path, fp, sizeof(fp));
	if (!aitoy_sd_acquire("stat")) {
		return -1;
	}
	int rc = 0;
	if (!strcmp(fp, VOL "/")) {
		*size = 0;
		*dir = true;
	} else if (f_stat(fp, &fi) != FR_OK) {
		rc = -2;
	} else {
		*size = fi.fsize;
		*dir = (fi.fattrib & AM_DIR) != 0;
	}
	aitoy_sd_release("stat");
	return rc;
}

/* ---- the card as a block device (for the USB disk; only while lent) ---- */
bool ait_sd_lent(void)
{
	return D.state == AITOY_SD_LENT;
}

uint32_t ait_sd_blocks(void)
{
	return D.state == AITOY_SD_LENT ? D.card_blocks : 0;
}

int ait_sd_read_blocks(uint32_t lba, uint32_t n, uint8_t *buf)
{
	if (D.state != AITOY_SD_LENT) {
		return -1;
	}
	return bk_sd_card_read_blocks(buf, lba, n) == BK_OK ? 0 : -2;
}

int ait_sd_write_blocks(uint32_t lba, uint32_t n, const uint8_t *buf)
{
	if (D.state != AITOY_SD_LENT) {
		return -1;
	}
	return bk_sd_card_write_blocks(buf, lba, n) == BK_OK ? 0 : -2;
}

int ait_sd_sync(void)
{
	if (D.state != AITOY_SD_LENT) {
		return -1;
	}
	return bk_sd_card_rw_sync() == BK_OK ? 0 : -2;
}
