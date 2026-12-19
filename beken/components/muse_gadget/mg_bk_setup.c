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
 * Muse Link setup v5 through the shared core (xplat/mg_link_setup), with its
 * Wi-Fi step: Wi-Fi is "optional" (none in SAFE), so the app may hand over a
 * network with the tokens or skip it. The set lives in the core's two-slot
 * flash store, the network and the Muse endpoints in the Wi-Fi record
 * (components/mg_wifi), both stored in the same commit, which a journal makes
 * whole across a reset (ls_commit). Every core call holds
 * mg_lock (the core asks for one at a time): GATT writes and polls on the mg
 * worker, the keys' presses and the S1 hold's reset on the key task, mg.clear on the
 * console's, a revoked refresh token on the Muse request's, the Wi-Fi task's
 * results through mg_bk_setup_wifi_result() and mg_bk_setup_wifi_scan_result().
 */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <components/log.h>
#include <os/os.h>

#include "mg_link_setup.h"
#include "mgls_crypto.h"
#include "mg_wifi.h"
#include "mg_wifi_core.h"
#include "mgls_store.h"

#if !MGLS_ENABLE_WIFI
#error "components/mg_setup builds the core with MGLS_ENABLE_WIFI=1"
#endif

#include "mg_bk.h"
#include "mg_bk_priv.h"

#define TAG "mg.setup"

static mgls_t s_ls;
static mglss_t s_store;
static mglss_flash_t s_flash;
static mgls_config_t s_cfg;
static uint8_t s_bd[6];
static bool s_ws_lent;
/* The workspace (about 4.4 KB) lives for good, in PSRAM: the SRAM heap is what Wi-Fi sends from. */
static uint32_t s_ws[(sizeof(mgls_workspace_t) + 3) / 4] __attribute__((section(".psram.bss")));
static bool s_prompt;
/* The running session's prompt was confirmed (a press on the gadget, MGLS_EV_CONFIRMED): from then on its phone may
 * hold a new pair and have revoked the old one (it mints one only with pairing_confirmed's sdk_token). Under mg_lock. */
static bool s_confirmed;
/* The Wi-Fi step's operations: the core's token for each, and the Wi-Fi task's own small one (a new operation
 * makes any late result for the old one miss). A scan's list waits here while the core's TX buffer is busy
 * (mgls_wifi_scan_result() said MGLS_AGAIN). */
static uint32_t s_join_core, s_scan_core;
static uint8_t s_join_tok, s_scan_tok, s_next_tok;
static mgw_ap_t s_scan_aps[24];
static int s_scan_n;
static bool s_scan_pending;
/* The setup the gadget holds (mg_bk_setup_owner_gen, the Wi-Fi VM session's binding): bumped under mg_lock by a
 * setup commit that stored its set (or may have) and by every clear or unpair; a token refresh leaves it. */
static uint32_t s_owner_gen;
/* The set the store holds proves nothing (no token proof, no tokens for the Wi-Fi session or its refresh): a set an
 * unpair's erase left standing (the unpair stays recorded until it goes: closed()), and a commit whose set and Wi-Fi
 * record may not agree, until a boot settles its journal (a boot that can't keeps it). Under mg_lock. */
static bool s_quarantine;
/* An unpair's mark (the unpair's record, below): none, one under way, or one that can't be read; s_mark_reset, the one
 * under way is a reset's (the card and the settings go whether or not a set stands); s_kind_known, whether that's
 * known: a copy that can't be read, beside a whole one that isn't a reset's, leaves it unknown. */
enum { M_CLEAR, M_PENDING, M_UNREADABLE };
static int s_mark;
static bool s_mark_reset, s_kind_known;
/* An unpair finished without the flash it couldn't rewrite (its mark's second copy, or a reset's settings or the
 * card's record), or a setup commit's journal couldn't write a copy or its header: no setup commits for this boot (the
 * eyes and `mg` say so; docs/storage.md has the cable recovery). */
static bool s_storage_fault;

/* The set proves nothing: quarantined, or an unpair under way or not known not to be. Under mg_lock. */
static bool closed(void)
{
	return s_quarantine || s_mark != M_CLEAR;
}

/* The setup state read three ways: verifiably unset, set up, or unknown (a slot of the setup store or a copy of the
 * unpair mark couldn't be read). Unknown fails closed as set up for advertising, the protocol core and the log mirror
 * (mg_bk_set_up), and holds the setup: no BLE hello admitted, no setup committed, no pairing press confirms, no Wi-Fi
 * trial decided and no revocation or server unpair runs; the owner's own S1 reset still runs while a store slot is
 * unreadable, while an unreadable unpair mark refuses unpair and reset until it reads (before_erase). Under mg_lock. */
enum { SETUP_UNSET = 0, SETUP_DONE, SETUP_UNKNOWN };

static int setup_state(void)
{
	if (s_store.cur == -2 || s_mark == M_UNREADABLE) {
		return SETUP_UNKNOWN;
	}
	return mglss_set_up(&s_store) ? SETUP_DONE : SETUP_UNSET;
}

static bool setup_unknown(void)
{
	return setup_state() == SETUP_UNKNOWN;
}
/* A setup commit's journal isn't settled (mg_bk_setup_journal_open): the boot's recovery couldn't (Wi-Fi then stays
 * off), or a commit left it for the next boot. No setup commits or refreshed pairs until a boot settles it. */
static bool s_journal_open;

static void owner_changed(void)
{
	__atomic_fetch_add(&s_owner_gen, 1, __ATOMIC_ACQ_REL);
	mg_wifi_owner_changed();   /* a tunnel batch being handed over finishes first; none of the former owner's after */
}

/* The set the store holds proves nothing from now on, and the connected central's proof and device session end, once:
 * a set already closed (quarantined, or an unpair under way) proved nothing since, so nothing is reset again. An unpair
 * ends them where it starts (forget(), ls_erase(); the protocol core's clear ends its own once its answer is out), and
 * its retries never touch the session. */
static void quarantine(void)
{
	bool was = closed();
	owner_changed();
	s_quarantine = true;
	if (!was) {
		mg_proto_proof_reset(mg_proto_get());
	}
}

static uint8_t next_tok(void)
{
	if (++s_next_tok == 0) {
		s_next_tok = 1;
	}
	return s_next_tok;
}

static int fl_erase(void *ctx, uint32_t addr, uint32_t len)
{
	(void)ctx;
	return mg_bk_flash_erase(addr, len);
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

static void *ls_borrow(void *ctx, size_t need)
{
	(void)ctx;
	if (need > sizeof(s_ws) || s_ws_lent) {
		return NULL;
	}
	s_ws_lent = true;
	return s_ws;
}

static void ls_release(void *ctx, void *ws)
{
	(void)ctx;
	(void)ws;
	s_ws_lent = false;
}

static int ls_notify(void *ctx, const uint8_t *data, size_t len)
{
	(void)ctx;
	return mg_bk_ble_setup_notify(data, len);
}

static void ls_disconnect(void *ctx)
{
	(void)ctx;
	mg_bk_ble_disconnect();
}

static int ls_random(void *ctx, uint8_t *out, size_t len)
{
	(void)ctx;
	return mg_bk_random(out, len) ? 0 : -1;
}

static int mgw_auth(uint8_t a)
{
	switch (a) {
	case MGLS_WIFI_AUTH_OPEN:
		return MGW_AUTH_OPEN;
	case MGLS_WIFI_AUTH_OWE:
		return MGW_AUTH_OWE;
	case MGLS_WIFI_AUTH_PSK:
		return MGW_AUTH_PSK;
	case MGLS_WIFI_AUTH_SAE:
		return MGW_AUTH_SAE;
	default:
		return MGW_AUTH_UNKNOWN;
	}
}

/* ---- the commit's journal ----
 * A setup commit writes two records: the Wi-Fi record (usr_config 7-8), then the token set. Before the first, the
 * Wi-Fi record's two sectors are copied to 11-12 and a header naming the new set (a hash of the whole set: K, both
 * tokens and the flags) goes to 13; once both records are known to agree, the header is erased, and only once it reads
 * back gone the copies. A boot that finds the header beside a set that isn't the new one (a reset between the two
 * writes, or a commit that failed and whose undo didn't, or whose outcome couldn't be read) copies 11-12 back over 7-8
 * before Wi-Fi starts, so the old set keeps its own network and endpoints and a new set never runs with the old ones.
 * A boot that can't settle it keeps Wi-Fi off. A journal left open is never written over: no setup commits until a
 * boot settles it, and what the Wi-Fi record takes meanwhile (a forgotten network, a reordering after a join) the
 * boot's copy-back undoes. Nor does the set change under it: no refreshed pair is stored meanwhile, so a boot finds
 * the set the header names where the commit stored it. */
#define J_COPY 11
#define J_HEAD 13
#define J_SECTOR 4096u
#define J_MAGIC 0x324A474Du   /* "MGJ2": the header names the whole set (set_hash) */
#define J_MAGIC_K 0x314A474Du /* "MGJ1", an earlier image's: it names the set's K alone */

typedef struct {
	uint32_t magic;
	uint8_t khash[8];   /* the set the commit stores: set_hash (J_MAGIC), or SHA-256(K)'s first bytes (J_MAGIC_K) */
	uint32_t crc;
} jhead_t;

static void k_hash(const uint8_t *k, uint8_t out[8])
{
	uint8_t h[MGLSC_HASH_LEN];
	mglsc_sha256(k, 32, h);
	memcpy(out, h, 8);
	mglsc_wipe(h, sizeof(h));
}

/* usr_config sector from over sector to, every chunk read back, a blank one too (the erase's result isn't taken: one
 * that didn't take leaves what was there). 0, or < 0. */
static int sector_copy(int from, int to)
{
	uint8_t a[256], b[256];
	uint32_t src = mg_bk_store_setup_slot(from), dst = mg_bk_store_setup_slot(to);
	int rc = 0;
	(void)mg_bk_flash_erase(dst, J_SECTOR);
	for (uint32_t off = 0; rc == 0 && off < J_SECTOR; off += sizeof(a)) {
		bool blank = true;
		if (mg_bk_flash_read(src + off, a, sizeof(a))) {
			rc = -1;
			break;
		}
		for (size_t i = 0; i < sizeof(a) && blank; i++) {
			blank = a[i] == 0xFF;
		}
		if ((!blank && mg_bk_flash_write(dst + off, a, sizeof(a))) || mg_bk_flash_read(dst + off, b, sizeof(b)) ||
		    memcmp(a, b, sizeof(a))) {
			rc = -2;
		}
	}
	mglsc_wipe(a, sizeof(a));
	mglsc_wipe(b, sizeof(b));
	return rc;
}

/* The header in sector 13: 1 a valid one (a commit that may not have finished), 0 none, < 0 unreadable. */
static int journal_head(jhead_t *h)
{
	if (mg_bk_flash_read(mg_bk_store_setup_slot(J_HEAD), h, sizeof(*h))) {
		return -1;
	}
	return (h->magic == J_MAGIC || h->magic == J_MAGIC_K) && h->crc == mg_bk_crc32(h, offsetof(jhead_t, crc));
}

/* A region of usr_config holds nothing: every byte read, and all erased or all zeros (region_zero). 1, 0, or < 0 when
 * it can't be read. */
static int region_clean(uint32_t addr, uint32_t len)
{
	uint8_t b[256];
	bool ff = true, zero = true;
	for (uint32_t off = 0; off < len && (ff || zero); off += sizeof(b)) {
		if (mg_bk_flash_read(addr + off, b, sizeof(b))) {
			mglsc_wipe(b, sizeof(b));
			return -1;
		}
		for (size_t i = 0; i < sizeof(b); i++) {
			ff = ff && b[i] == 0xFF;
			zero = zero && b[i] == 0;
		}
	}
	mglsc_wipe(b, sizeof(b));
	return ff || zero;
}

/* Programs a region to zeros, which needs no erase (a write only clears bits): what it held is gone, under an erase
 * that didn't take too. */
static void region_zero(uint32_t addr, uint32_t len)
{
	static const uint8_t z[256];
	for (uint32_t off = 0; off < len; off += sizeof(z)) {
		(void)mg_bk_flash_write(addr + off, z, sizeof(z));
	}
}

/* A copy sector cleared: erased, and the erase read back, never taken from its result (the pinned SDK's erase reports
 * success without checking); one that still holds anything is programmed to zeros, read back too. One already clean
 * isn't touched. 0, or < 0. */
static int copy_erase(int sector)
{
	uint32_t a = mg_bk_store_setup_slot(sector);
	if (region_clean(a, J_SECTOR) == 1) {
		return 0;
	}
	(void)mg_bk_flash_erase(a, J_SECTOR);
	if (region_clean(a, J_SECTOR) == 1) {
		return 0;
	}
	region_zero(a, J_SECTOR);
	return region_clean(a, J_SECTOR) == 1 ? 0 : -1;
}

/* The header first, read back gone (programmed to zeros, which no header reads as, when its erase didn't take), then
 * the copies (they hold the saved networks' passwords and mean nothing without it), each cleared and read back
 * (copy_erase). A header that stays keeps them for the next boot. 0 once the header is gone, or < 0. */
static int journal_end(void)
{
	jhead_t h;
	uint32_t hd = mg_bk_store_setup_slot(J_HEAD);
	(void)mg_bk_flash_erase(hd, J_SECTOR);
	if (journal_head(&h) != 0) {
		region_zero(hd, 256);   /* the header's chunk */
	}
	if (journal_head(&h) != 0) {
		BK_LOGE(TAG, "the setup commit's journal didn't close: its copies stay for the next boot\r\n");
		return -1;
	}
	int a = copy_erase(J_COPY), b = copy_erase(J_COPY + 1);
	if (a || b) {
		BK_LOGE(TAG, "the setup commit's journal closed, but its copies didn't clear (an unpair clears them)\r\n");
	}
	return 0;
}

/* The Wi-Fi record's sectors still read as the journal's copies of them: nothing was written over them. */
static bool wifi_as_copied(void)
{
	uint8_t a[256], b[256];
	bool same = true;
	for (int i = 0; i < 2 && same; i++) {
		uint32_t w = mg_bk_store_setup_slot(MG_BK_WIFI_SECTOR + i), c = mg_bk_store_setup_slot(J_COPY + i);
		for (uint32_t off = 0; same && off < J_SECTOR; off += sizeof(a)) {
			same = !mg_bk_flash_read(w + off, a, sizeof(a)) && !mg_bk_flash_read(c + off, b, sizeof(b)) &&
			       !memcmp(a, b, sizeof(a));
		}
	}
	mglsc_wipe(a, sizeof(a));
	mglsc_wipe(b, sizeof(b));
	return same;
}

static void set_hash(const uint8_t *k, const char *at, size_t al, const char *rt, size_t rl, uint8_t flags,
		     uint8_t out[8]);

static int journal_begin(const mgls_credentials_t *cred)
{
	jhead_t h = {.magic = J_MAGIC}, back;
	uint32_t a = mg_bk_store_setup_slot(J_HEAD);
	if (s_journal_open || journal_head(&back) != 0) {
		return -1;   /* an earlier commit's journal: its copies are the only ones of the record it keeps */
	}
	set_hash(cred->k, cred->access_token, cred->access_len, cred->refresh_token, cred->refresh_len, cred->flags,
		 h.khash);
	h.crc = mg_bk_crc32(&h, offsetof(jhead_t, crc));
	for (int tries = 0; tries < 2; tries++) {
		int c0 = 0, c1 = 0;
		if (!mg_bk_flash_erase(a, J_SECTOR) && (c0 = sector_copy(MG_BK_WIFI_SECTOR, J_COPY)) == 0 &&
		    (c1 = sector_copy(MG_BK_WIFI_SECTOR + 1, J_COPY + 1)) == 0 && !mg_bk_flash_write(a, &h, sizeof(h)) &&
		    !mg_bk_flash_read(a, &back, sizeof(back)) && !memcmp(&h, &back, sizeof(h))) {
			return 0;
		}
		(void)journal_end();
		if (c0 == -1 || c1 == -1) {
			return -1;   /* source read error: never a storage fault, not retried */
		}
	}
	s_storage_fault = true;
	BK_LOGE(TAG, "storage fault: the setup commit's journal didn't write (docs/storage.md: cable recovery)\r\n");
	mg_bk_ui_link_changed();
	return -1;
}

/* The first bytes of SHA-256 over a whole set: K, both tokens (each after its length) and the flags. Two sets that
 * differ in any of them (a same-node re-setup that brings only a new refresh token too) differ here. */
static void set_hash(const uint8_t *k, const char *at, size_t al, const char *rt, size_t rl, uint8_t flags,
		     uint8_t out[8])
{
	mglsc_sha256_ctx_t c;
	uint8_t h[MGLSC_HASH_LEN];
	uint32_t n;
	(void)mglsc_sha256_init(&c);
	(void)mglsc_sha256_update(&c, k, 32);
	n = (uint32_t)al;
	(void)mglsc_sha256_update(&c, (const uint8_t *)&n, sizeof(n));
	(void)mglsc_sha256_update(&c, (const uint8_t *)at, al);
	n = (uint32_t)rl;
	(void)mglsc_sha256_update(&c, (const uint8_t *)&n, sizeof(n));
	(void)mglsc_sha256_update(&c, (const uint8_t *)rt, rl);
	(void)mglsc_sha256_update(&c, &flags, 1);
	(void)mglsc_sha256_final(&c, h);
	memcpy(out, h, 8);
	mglsc_wipe(h, sizeof(h));
	mglsc_wipe(&c, sizeof(c));
}

/* Whether the flash holds the whole set that hashes to sh (set_hash; with k_only, an earlier image's journal, its K
 * alone: k_hash), as the next boot will find it: the store loads again from both slots (the newest valid one wins and
 * what else they hold goes, as at a boot), never trusting the slot it had in RAM. 1 it does, 0 another set or none,
 * < 0 it can't be read. Under mg_lock. */
static int holds_set(const uint8_t sh[8], bool k_only)
{
	static char at[MGLS_ACCESS_TOKEN_MAX + 1], rt[MGLS_REFRESH_TOKEN_MAX + 1];
	uint8_t k[32], h[8];
	size_t al = 0, rl = 0;
	int rc = -1;
	(void)mglss_load(&s_store, &s_flash);
	int kr = mglss_get_k(&s_store, k);
	if (kr > 0) {
		rc = 0;   /* no set */
	} else if (kr == 0) {
		if (k_only) {
			k_hash(k, h);
			rc = !memcmp(h, sh, sizeof(h));
		} else if (!mglss_read_token(&s_store, false, at, sizeof(at), &al) &&
			   !mglss_read_token(&s_store, true, rt, sizeof(rt), &rl)) {
			set_hash(k, at, al, rt, rl, mglss_flags(&s_store), h);
			rc = !memcmp(h, sh, sizeof(h));
		}
	}
	mglsc_wipe(k, sizeof(k));
	mglsc_wipe(at, sizeof(at));
	mglsc_wipe(rt, sizeof(rt));
	return rc;
}

/* ---- whose data the card and the settings hold ----
 * A record names the set the owner's files on the card belong to (usr_config sector 14), and the settings record
 * carries the set its settings belong to (mg_bk_store.c, written with them): a hash of its K, or no one, or a reset
 * (the S1 reset's and the app's clear's, recorded before the set goes: it matches no set and no one). owner_sync()
 * compares both with the set that stands, at boot and after every change of the set (a setup, the first one included,
 * a re-setup, an unpair, a reset, the app's clear), as the ESP32 wipes the owner's data at every owner change:
 * settings of another owner go back to their defaults at once, recorded as the set's; a card of another owner is the
 * storage component's to format before anyone uses it, which asks first whether the wipe is still due
 * (mg_bk_setup_card_due) and records the owner once it has formatted (mg_bk_setup_card_formatted).
 *
 * The timing is the ESP32's (#674's sweep before auth_ok): a commit's new owner is known from the commit itself, so
 * its settings are reset and the storage holds the card before ls_commit returns, before the core sends auth_ok, and
 * whatever the new owner's phone writes from then on stays: a settings write is stored with its owner, and nobody
 * writes the card until its check is done. No later run wipes them: their owner is the set that stands. A first
 * setup wipes only at its commit, so one that fails keeps what was set by hand.
 *
 * Every change of the set tells the storage first, before anything here can fail, and the storage settles a check
 * only for the set's generation it read (ait_sd.c), so nobody uses a former owner's card whatever happens next. It
 * decides from what stands, so a restart anywhere just runs it again; a blank record, or one holding anything but a
 * whole record, names no one, so whatever it held goes. While the set or the record can't be read nothing more is
 * decided or written: the storage holds the card meanwhile, and owner_sync runs again every OWNER_RETRY_MS
 * (mg_bk_setup_poll), the set loaded again when the boot couldn't read it, until it decides. */
#define O_SECTOR 14
#define O_MAGIC 0x324F474Du   /* "MGO2" */
#define OWNER_RETRY_MS 1000

typedef mg_owner_t owner_t;
enum { O_UNKNOWN = MG_OWNER_UNKNOWN, O_NONE = MG_OWNER_NONE, O_SET = MG_OWNER_SET, O_RESET = MG_OWNER_RESET };

typedef struct {
	uint32_t magic;
	owner_t card;
	uint8_t pad[3];
	uint32_t crc;
} orec_t;

int aitoy_storage_forget_owner(void);   /* aitoy_storage.h */

/* owner_sync couldn't decide (the set or the record can't be read): tried again from mg_bk_setup_poll (mg_lock). */
static bool s_owner_pending;
static bool s_owner_retry_armed;
static uint32_t s_owner_retry_ms;
/* An unpair under way, or a mark that can't be read: tried again from mg_bk_setup_poll at s_unpair_retry_ms, the wait
 * doubling from OWNER_RETRY_MS up to UNPAIR_RETRY_MAX_MS while nothing goes forward; s_steps, its steps already done
 * this boot (U_*). Under mg_lock. */
#define UNPAIR_RETRY_MAX_MS 60000
static uint32_t s_unpair_retry_ms, s_unpair_wait_ms;
static uint8_t s_steps;

static void owner_of(const uint8_t *k, owner_t *o)
{
	memset(o, 0, sizeof(*o));
	o->kind = O_SET;
	k_hash(k, o->khash);
}

/* The set that stands: false when it can't be read. */
static bool owner_now(owner_t *o)
{
	uint8_t k[32];
	int kr = mglss_get_k(&s_store, k);
	memset(o, 0, sizeof(*o));
	o->kind = O_NONE;
	if (kr < 0) {
		return false;
	}
	if (kr == 0) {
		owner_of(k, o);
		mglsc_wipe(k, sizeof(k));
	}
	return true;
}

static bool same_owner(const owner_t *a, const owner_t *b)
{
	return (a->kind == O_NONE || a->kind == O_SET) && a->kind == b->kind &&
	       (a->kind == O_NONE || !memcmp(a->khash, b->khash, 8));
}

/* The record: 0 (a blank one, or one that isn't whole, names no one: O_UNKNOWN), or < 0 when it can't be read
 * (nothing known: never taken as no one). */
static int orec_read(orec_t *r)
{
	if (mg_bk_flash_read(mg_bk_store_setup_slot(O_SECTOR), r, sizeof(*r))) {
		return -1;
	}
	if (r->magic != O_MAGIC || r->crc != mg_bk_crc32(r, offsetof(orec_t, crc))) {
		memset(r, 0, sizeof(*r));
		r->card.kind = O_UNKNOWN;
	}
	return 0;
}

/* Erased, written, read back. 0, or < 0. */
static int orec_write(orec_t *r)
{
	orec_t back;
	uint32_t a = mg_bk_store_setup_slot(O_SECTOR);
	r->magic = O_MAGIC;
	r->crc = mg_bk_crc32(r, offsetof(orec_t, crc));
	if (mg_bk_flash_erase(a, J_SECTOR) || mg_bk_flash_write(a, r, sizeof(*r)) || orec_read(&back) != 0) {
		return -1;
	}
	return memcmp(&back, r, sizeof(back)) ? -1 : 0;
}

/* Under mg_lock: settings of another owner than now go back to their defaults, recorded as now's (stored and live).
 * A write that doesn't take leaves the RAM now's, so this boot doesn't reset them again and the new owner's next
 * write stores them with their owner; a boot before that loads the former owner's copy and resets it. Settings a copy
 * of which couldn't be read are read again first; still unknown, nothing is decided, reset or written: false (held,
 * owner_sync tries again). */
static bool settings_follow(const owner_t *now)
{
	owner_t was;
	mg_bk_store_owner(&was);
	if (was.kind == MG_OWNER_UNREADABLE) {
		if (mg_bk_store_reload() != 0) {
			return false;
		}
		mg_bk_ble_forget_owner();   /* the live copies follow what was read */
		mg_bk_store_owner(&was);
	}
	if (same_owner(&was, now)) {
		return true;
	}
	int rc = mg_bk_store_forget_owner(now);   /* the speaker level, the clock, the protocol settings, vibration */
	mg_bk_ble_forget_owner();
	if (rc != 0) {
		BK_LOGE(TAG, "the settings' defaults weren't stored: the new owner's next write stores them, else the next "
			     "boot resets them again\r\n");
	}
	return true;
}

/* Under mg_lock: the owner's settings follow the set that stands, and a card of another owner is the storage's to
 * format. changed: the set may have just changed (a commit, a reset, an unpair, the app's clear): the storage is told
 * first, whatever an earlier spell left pending. Undecided (the set or the record can't be read): the storage holds
 * the card, tried again. */
static void owner_sync(bool changed)
{
	owner_t now;
	orec_t r;
	int told = changed ? aitoy_storage_forget_owner() : 1;   /* it holds the card until its own check */
	bool known = owner_now(&now);
	bool settled = known && settings_follow(&now);
	if (!settled || orec_read(&r) != 0) {
		if (!s_owner_pending) {
			BK_LOGW(TAG, "whose set, settings or card it is can't be read: the card stays unused, tried again\r\n");
			if (!changed) {
				(void)aitoy_storage_forget_owner();   /* nobody uses the card until it's decided (card_due -1) */
			}
		}
		s_owner_pending = true;
		return;
	}
	s_owner_pending = false;
	if (s_store.cur != -2) {
		s_owner_retry_armed = false;
	}
	if (!same_owner(&r.card, &now) && (changed ? told : aitoy_storage_forget_owner()) != 0) {
		BK_LOGW(TAG, "the card's files go once the storage starts\r\n");
	}
}

/* While an unpair is under way (or its mark can't be read) whose card it is isn't decided: the storage holds it, and
 * the owner record isn't written, until the unpair is done (its owner_sync tells the storage again). */
int mg_bk_setup_card_due(void)
{
	owner_t now;
	orec_t r;
	mg_lock();
	bool known = s_mark == M_CLEAR && owner_now(&now) && orec_read(&r) == 0;
	mg_unlock();
	return !known ? -1 : !same_owner(&r.card, &now);
}

int mg_bk_setup_card_formatted(void)
{
	owner_t now;
	orec_t r;
	mg_lock();
	int rc = -1;
	if (s_mark == M_CLEAR && owner_now(&now) && orec_read(&r) == 0) {
		r.card = now;   /* nobody used the card since the wipe was due: it's this owner's, empty */
		rc = orec_write(&r);
	}
	mg_unlock();
	return rc;
}

/* At boot, before Wi-Fi starts and before any central can prove: a commit the journal says didn't finish. One this
 * boot can't settle leaves the set proving nothing (its records may not agree), as the failed commit did. */
static void journal_recover(void)
{
	jhead_t h;
	int jr = journal_head(&h);
	if (jr == 0) {
		return;   /* none (a torn header came before the Wi-Fi record was touched) */
	}
	int stored = jr < 0 ? -1 : holds_set(h.khash, h.magic == J_MAGIC_K);
	if (stored < 0) {
		s_journal_open = s_quarantine = true;
		BK_LOGW(TAG, "an unfinished setup commit: %s can't be read, so it waits for the next boot\r\n",
			jr < 0 ? "its journal" : "the set");
		return;
	}
	if (!stored && (sector_copy(J_COPY, MG_BK_WIFI_SECTOR) || sector_copy(J_COPY + 1, MG_BK_WIFI_SECTOR + 1))) {
		s_journal_open = s_quarantine = true;
		BK_LOGE(TAG, "an unfinished setup commit: the Wi-Fi record didn't go back (again at the next boot)\r\n");
		return;
	}
	BK_LOGW(TAG, "an unfinished setup commit: %s\r\n",
		stored ? "the new set and its Wi-Fi record were both stored" : "the Wi-Fi record went back with the old set");
	if (journal_end() != 0) {
		s_journal_open = true;   /* its header stays: the next boot settles it again, against the set it names */
	}
}

bool mg_bk_setup_journal_open(void)
{
	return s_journal_open;
}

/* The Wi-Fi record first (the setup's network, or the saved ones kept, and the endpoints), then the token set, under
 * the journal. Then what the flash holds decides, never a return code alone: the new set stored (or one whose failed
 * commit still left it standing) keeps its record; the old set gets its record back; a set that can't be read keeps
 * the journal, which the next boot settles. The journal closes only once both records agree; until then no other
 * commit runs, and while the set and the record in use may not agree the set proves nothing. */
static int ls_commit(void *ctx, const mgls_credentials_t *cred)
{
	(void)ctx;
	bool net = !(cred->flags & MGLS_CRED_WIFI_SKIPPED) && cred->ssid;
	if (s_journal_open) {
		BK_LOGE(TAG, "commit refused: an earlier commit's Wi-Fi record isn't settled (a restart settles it)\r\n");
		return -5;
	}
	if (s_mark != M_CLEAR) {
		BK_LOGE(TAG, "commit refused: %s\r\n", s_mark == M_PENDING ? "an unpair isn't done yet"
									: "whether an unpair is under way can't be read yet");
		return -5;
	}
	if (s_store.cur == -2) {
		BK_LOGE(TAG, "commit refused: the setup store can't be read yet\r\n");
		return -5;
	}
	if (s_storage_fault) {
		BK_LOGE(TAG, "commit refused: storage fault (docs/storage.md: cable recovery)\r\n");
		return -5;
	}
	if (!mg_bk_wifi_record()) {
		mg_bk_wifi_load();   /* one that didn't load at boot: never a set without its record */
	}
	if (!mg_bk_wifi_record()) {
		BK_LOGE(TAG, "commit refused: the Wi-Fi record didn't load\r\n");
		return -5;
	}
	char node[MGLS_ID_MAX + 1];
	mg_wifi_save_t w = {
		.node_id = mgls_stored_node_id(&s_cfg, cred->flags, node) > 0 ? node : NULL,   /* the id this set names */
		.ssid = net ? cred->ssid : NULL,
		.pass = net ? cred->password : NULL,
		.auth = net ? mgw_auth(cred->auth) : MGW_AUTH_UNKNOWN,
		.trial = net && setup_state() == SETUP_DONE,   /* a re-setup: its network on trial (a first setup keeps it) */
		.username = cred->username,
		.api_url = cred->api_url,
		.api_url_v2 = cred->api_url_v2,
		.noise_host = cred->noise_host,
		.preferred_vm_id = cred->preferred_vm_id,   /* the VM the app was on during setup (NULL: none) */
	};
	bool journal = journal_begin(cred) == 0, settled = true, mixed = false;
	int wrc = journal ? mg_wifi_save(&w) : -4;
	int rc = wrc ? wrc : mglss_commit(&s_store, cred);
	if (rc && !wrc) {
		uint8_t sh[8];
		set_hash(cred->k, cred->access_token, cred->access_len, cred->refresh_token, cred->refresh_len, cred->flags,
			 sh);
		int held = holds_set(sh, false);   /* the whole set: a same-node re-setup may differ in its refresh token alone */
		if (held > 0) {
			BK_LOGW(TAG, "commit: the store's take-back failed: the new set stands\r\n");
			rc = 0;
		} else if (held < 0) {
			settled = false;
			mixed = true;   /* whose set it is isn't known */
		} else {
			settled = mg_wifi_save_undo() == 0;
			mixed = !settled;   /* the old set with the new record */
		}
	} else if (wrc && journal) {
		/* a failed save leaves the record in use as it was, but may have written: the next boot puts the copies back */
		settled = wifi_as_copied();
	}
	if (!rc) {
		owner_changed();
		s_quarantine = false;
		owner_t nw;
		owner_of(cred->k, &nw);
		/* the new owner's, known from the commit itself: before auth_ok, never after it (settings that can't be read
		 * are held: owner_sync below keeps trying) */
		(void)settings_follow(&nw);
	}
	if (journal && settled) {
		settled = journal_end() == 0;
	}
	if (journal && !settled) {
		s_journal_open = true;
	}
	if (mixed) {
		quarantine();
	}
	owner_sync(true);   /* a set that stands now, the first one too, owns the settings and the card */
	BK_LOGI(TAG, "commit: %s (access %u B, refresh %u B, %s)%s\r\n", rc ? "FAILED" : "ok", (unsigned)cred->access_len,
		(unsigned)cred->refresh_len, net ? "with Wi-Fi" : "Wi-Fi skipped",
		!journal || settled ? "" : ": the next boot settles the Wi-Fi record");
	if (!rc && net) {
		mg_wifi_setup_end(true);
	}
	return rc;
}

static int ls_wifi_join(void *ctx, uint32_t token, const mgls_credentials_t *req)
{
	(void)ctx;
	if (s_mark != M_CLEAR || setup_unknown()) {
		return -1;   /* an unpair is under way or the setup can't be read: no join, wifi_failed at once */
	}
	s_join_core = token;
	s_join_tok = next_tok();
	return mg_wifi_setup_join(s_join_tok, req->ssid, req->password, mgw_auth(req->auth));
}

static int ls_wifi_scan(void *ctx, uint32_t token)
{
	(void)ctx;
	s_scan_core = token;
	s_scan_tok = next_tok();
	s_scan_pending = false;
	return mg_wifi_scan(s_scan_tok);
}

/* A Link setup join's outcome (the Wi-Fi task). Joined is enough: the gadget doesn't check its tokens with Muse
 * before auth_ok; its Muse session starts once the set is stored. */
void mg_bk_setup_wifi_result(uint8_t token, int result)
{
	mg_lock();
	if (token != s_join_tok) {
		mg_unlock();
		return;   /* an earlier join's */
	}
	uint32_t t = s_join_core;
	switch (result) {
	case MG_WIFI_SETUP_JOINED:
		mgls_wifi_progress(&s_ls, t, MGLS_WIFI_CONNECTED);
		mgls_wifi_progress(&s_ls, t, MGLS_WIFI_READY);
		break;
	case MG_WIFI_SETUP_NOT_FOUND:
		mgls_wifi_failed(&s_ls, t, MGLS_WIFI_NOT_FOUND);
		break;
	case MG_WIFI_SETUP_WRONG_PASSWORD:
		mgls_wifi_failed(&s_ls, t, MGLS_WIFI_WRONG_PASSWORD);
		break;
	case MG_WIFI_SETUP_NO_IP:
		mgls_wifi_failed(&s_ls, t, MGLS_WIFI_NO_IP);
		break;
	case MG_WIFI_SETUP_TIMEOUT:
		mgls_wifi_failed(&s_ls, t, MGLS_WIFI_TIMEOUT);
		break;
	case MG_WIFI_SETUP_UNSUPPORTED_SECURITY:
		mgls_wifi_failed(&s_ls, t, MGLS_WIFI_UNSUPPORTED_SECURITY);
		break;
	default:
		mgls_wifi_failed(&s_ls, t, MGLS_WIFI_REASON_NONE);
		break;
	}
	mg_unlock();
	mg_ble_kick();
}

static void scan_flush(void)
{
	mgls_wifi_ap_t aps[sizeof(s_scan_aps) / sizeof(s_scan_aps[0])];
	if (!s_scan_pending) {
		return;
	}
	for (int i = 0; i < s_scan_n; i++) {
		aps[i] = (mgls_wifi_ap_t){
			.ssid = s_scan_aps[i].ssid,
			.ssid_len = (uint8_t)strlen(s_scan_aps[i].ssid),
			.rssi = s_scan_aps[i].rssi,
			.secure = s_scan_aps[i].secure,
		};
	}
	if (mgls_wifi_scan_result(&s_ls, s_scan_core, aps, (size_t)s_scan_n) != MGLS_AGAIN) {
		s_scan_pending = false;
	}
}

/* A Link setup scan's list, strongest first (the Wi-Fi task): the core writes the networks array that fits, now
 * or from the next polls while a notification is still going out. */
void mg_bk_setup_wifi_scan_result(uint8_t token, const mgw_ap_t *aps, int n)
{
	mg_lock();
	if (token == s_scan_tok) {
		s_scan_n = aps && n > 0 ? n : 0;
		if (s_scan_n > (int)(sizeof(s_scan_aps) / sizeof(s_scan_aps[0]))) {
			s_scan_n = (int)(sizeof(s_scan_aps) / sizeof(s_scan_aps[0]));
		}
		if (s_scan_n) {
			memcpy(s_scan_aps, aps, (size_t)s_scan_n * sizeof(s_scan_aps[0]));
		}
		s_scan_pending = true;
		scan_flush();
	}
	mg_unlock();
	mg_ble_kick();
}

/* The prompt is up (MGLS_EV_CONFIRM_ARMED) or over; the eyes follow. Under mg_lock. */
static void prompt_set(bool on)
{
	s_prompt = on;
	mg_bk_ui_prompt(on);
}

/* The showing a press can confirm (mgls_prompt_seq()) to the eyes, which give it to the keys as the board's shown while
 * the prompt is on them: after each mgls_poll() and each mgls_dismiss(). Under mg_lock. */
static void prompt_seq_sync(void)
{
	mg_bk_ui_prompt_seq(mgls_prompt_seq(&s_ls));
}

/* A new re-setup prompt at most every MGLS_RESETUP_PROMPT_MS after one was dismissed on this connection. */
static bool ls_may_prompt(void *ctx, uint32_t since_ms)
{
	(void)ctx;
	return since_ms >= MGLS_RESETUP_PROMPT_MS;
}

/* A commit's journal left open ends before the set goes: there'll be no set for its copies of the Wi-Fi record to agree
 * with, and a boot would put them back over the record in use (the forgotten networks). Its header read back gone,
 * then the copies (the unpair's own steps make sure they're gone: unpair_wipe). 0, or < 0: it stays, and so must the
 * set. */
static int journal_close(void)
{
	jhead_t h;
	if (s_journal_open || journal_head(&h) != 0) {
		if (journal_end() != 0) {
			return -1;
		}
		s_journal_open = false;
	}
	return 0;
}

/* Every saved network goes, with a trial's records (every unpair and reset); a record that didn't load is cleared in
 * place, both copies read back (copy_erase). A forget whose save doesn't take (a copy that won't erase, where the save
 * lands every time) falls back to clearing the whole record, which zeroes what won't erase (the endpoints go with
 * it). 0, or < 0. */
static int forget_networks(void)
{
	if (mg_bk_wifi_record()) {
		return mg_wifi_forget() == 0 || mg_wifi_clear_record() == 0 ? 0 : -1;
	}
	int a = copy_erase(MG_BK_WIFI_SECTOR), b = copy_erase(MG_BK_WIFI_SECTOR + 1);
	return a || b ? -1 : 0;
}

/* ---- an unpair's record ----
 * Every unpair and reset is recorded before anything of the owner's goes, with a mark in each of usr_config sectors 11
 * and 12: the commit journal's copy sectors, which the unpair has just closed, and which nothing else writes while it
 * is under way (no setup commits meanwhile, and the journal is never closed again over it). A whole mark in either
 * copy means an unpair is under way; neither, with both read, means none is; a copy that can't be read, beside no
 * whole mark, leaves it unknown, and the set stays closed until it reads. A reset's mark says so (its reset word
 * programmed, which needs no erase: a whole copy stays whole); a reset is known once a whole copy says so, and a plain
 * unpair once both copies read and neither does (a copy that can't be read beside a plain one leaves the kind unknown:
 * the unpair's credentials go, but its owners and its clear wait for the read, and neither copy is written meanwhile).
 * The mark is written once per unpair (never again for a repeated one; a reset over a plain unpair only programs its
 * reset word): the first copy is the record, durable once it reads back, so the credentials go from then on whatever
 * the second does; the second takes the place of the journal's copy there too (the copies held the saved networks'
 * names and passwords), tried each round. The reset's owners (the card's and the settings') are recorded before the
 * mark is cleared: a cut between the mark and them finishes the whole reset at the next boot. Once the credentials
 * read back clean the unpair finishes even when the second copy or a reset's owners can't be written: the clear zeroes
 * the second copy, and a storage fault is shown (s_storage_fault). Once every step is done the mark is cleared by
 * erasing the second copy, then the first, each read back clean: a cut at any point leaves either a whole copy (the
 * first at least, until the second is gone), so the next boot finishes the unpair, or the wipe done. */
#define U_MAGIC 0x3155474Du   /* "MGU1" */
#define U_COPY_A J_COPY
#define U_COPY_B (J_COPY + 1)
#define U_RESET 0u            /* the reset word programmed: a reset's (0xFFFFFFFF, erased: an unpair's) */

typedef struct {
	uint32_t magic;
	uint32_t crc;     /* of the magic */
	uint32_t reset;   /* U_RESET, or erased; any bit cleared (a cut program) reads as a reset, as was asked */
} umark_t;

/* An unpair's steps (s_steps), each done once: the second copy, the networks, the set, the endpoints, a reset's
 * settings and card owners. */
enum { U_COPY = 1, U_NETWORKS = 2, U_SET = 4, U_ENDPOINTS = 8, U_SETTINGS = 16, U_CARD = 32 };

static umark_t umark(bool reset)
{
	umark_t m = {.magic = U_MAGIC, .reset = reset ? U_RESET : 0xFFFFFFFFu};
	m.crc = mg_bk_crc32(&m, offsetof(umark_t, crc));
	return m;
}

/* The sector holds exactly the mark (head non-NULL) or nothing at all (NULL), every byte read: 1 it does, 0 it doesn't,
 * < 0 it can't be read. */
static int sector_holds(int sector, const umark_t *head)
{
	uint8_t b[256];
	uint32_t a = mg_bk_store_setup_slot(sector);
	int rc = 1;
	for (uint32_t off = 0; rc > 0 && off < J_SECTOR; off += sizeof(b)) {
		if (mg_bk_flash_read(a + off, b, sizeof(b))) {
			rc = -1;
			break;
		}
		for (size_t i = 0; i < sizeof(b) && rc > 0; i++) {
			size_t at = off + i;
			uint8_t want = head && at < sizeof(*head) ? ((const uint8_t *)head)[at] : 0xFF;
			rc = b[i] == want;
		}
	}
	mglsc_wipe(b, sizeof(b));
	return rc;
}

/* A copy: 1 a whole mark (*reset: a reset's), 0 none, < 0 it can't be read (*reset false unless a whole copy says
 * so). */
static int mark_copy(int sector, bool *reset)
{
	umark_t m;
	*reset = false;
	if (mg_bk_flash_read(mg_bk_store_setup_slot(sector), &m, sizeof(m))) {
		return -1;
	}
	bool whole = m.magic == U_MAGIC && m.crc == mg_bk_crc32(&m, offsetof(umark_t, crc));
	*reset = whole && m.reset != 0xFFFFFFFFu;
	return whole;
}

/* Both copies read: whether an unpair is under way (*a, *b: mark_copy's), and its kind: a reset's once a whole copy
 * says so; a plain unpair's only once both copies read and neither does; else unknown. A kind once known stays (a later
 * read never makes a reset plain). */
static void kind_read(int *a, int *b)
{
	bool ra, rb;
	*a = mark_copy(U_COPY_A, &ra);
	*b = mark_copy(U_COPY_B, &rb);
	if (s_kind_known && s_mark == M_PENDING) {
		return;
	}
	s_mark_reset = (*a > 0 && ra) || (*b > 0 && rb);
	s_kind_known = s_mark_reset || (*a >= 0 && *b >= 0);
}

static void mark_read(void)
{
	int a, b;
	s_kind_known = false;
	kind_read(&a, &b);
	s_mark = a > 0 || b > 0 ? M_PENDING : a < 0 || b < 0 ? M_UNREADABLE : M_CLEAR;
}

/* The mark (a reset's or not) in a copy sector, the rest of it blank, read back. 0, or < 0. */
static int mark_write(int sector, bool reset)
{
	umark_t m = umark(reset);
	if (mg_bk_flash_erase(mg_bk_store_setup_slot(sector), J_SECTOR) ||
	    mg_bk_flash_write(mg_bk_store_setup_slot(sector), &m, sizeof(m))) {
		return -1;
	}
	return sector_holds(sector, &m) == 1 ? 0 : -1;
}

/* A whole unpair's mark made a reset's in place: its reset word programmed (no erase), read back. 0, or < 0. */
static int mark_set_reset(int sector)
{
	umark_t m = umark(true);
	if (mg_bk_flash_write(mg_bk_store_setup_slot(sector) + offsetof(umark_t, reset), &m.reset, sizeof(m.reset))) {
		return -1;
	}
	return sector_holds(sector, &m) == 1 ? 0 : -1;
}

/* The mark's copies as the kind is, so either alone carries it, never erasing the copy that carries the unpair or its
 * reset before another one does: a reset's first copy made a reset's in place first (no erase); then the second, in
 * place when it's a whole mark (a plain one, or a reset word a cut left partly programmed, takes the rest: writes only
 * clear bits), and rewritten (erased first) only when it holds no whole mark or the first copy reads back exactly as
 * the mark. A copy that can't be read is left as it is, and read again with the backoff. 0 once the second copy holds
 * exactly the mark and a whole first one carries a reset's kind; < 0 not yet. */
static int mark_copies(void)
{
	umark_t m = umark(s_mark_reset);
	bool ra = false, rb = false;
	int a = mark_copy(U_COPY_A, &ra);
	if (s_mark_reset && a == 1 && sector_holds(U_COPY_A, &m) != 1) {
		(void)mark_set_reset(U_COPY_A);
		a = mark_copy(U_COPY_A, &ra);
	}
	if (s_mark_reset && a == 1 && !ra) {
		return -1;   /* the first copy isn't a reset's yet: the second, which may be the only one, is left */
	}
	int b = mark_copy(U_COPY_B, &rb);
	if (b < 0) {
		return -1;
	}
	if (b == 1 && s_mark_reset && sector_holds(U_COPY_B, &m) != 1) {
		(void)mark_set_reset(U_COPY_B);
	}
	if (sector_holds(U_COPY_B, &m) == 1) {
		return 0;
	}
	return b == 0 || sector_holds(U_COPY_A, &m) == 1 ? mark_write(U_COPY_B, s_mark_reset) : -1;
}

/* A reset's owners recorded as a reset, the settings' and the card's, each once, each tried whatever the other did: the
 * card and the settings go once the unpair is done, whether or not a set stood (owner_sync). 0, or < 0 one didn't
 * take. */
static int owners_reset(void)
{
	const owner_t reset = {.kind = O_RESET};
	int rc = 0;
	if (!(s_steps & U_SETTINGS)) {
		if (mg_bk_store_mark_owner(&reset) == 0) {
			s_steps |= U_SETTINGS;
		} else {
			rc = -1;   /* a settings copy that can't be read or written */
		}
	}
	if (!(s_steps & U_CARD)) {
		orec_t r;
		r = orec_read(&r) == 0 ? r : (orec_t){0};
		r.card = reset;
		if (orec_write(&r) == 0) {
			s_steps |= U_CARD;
		} else {
			rc = -1;
		}
	}
	return rc;
}

/* Before an unpair or a reset erases anything: the journal closed, then the unpair recorded (its mark's first copy, a
 * reset's for the S1 reset and the app's clear, as the ESP32's reset and token proof clear; unpair_wipe owes the rest,
 * a reset's owners before the mark is cleared, so the card and the settings go whether or not a set stands; for an
 * unpair, a Forget or Link
 * setup's, the owner's files and settings follow the set: owner_sync). From the record on, nobody uses the card and
 * the live station joins nothing until the unpair is done. With reset, settings a copy of which can't be read refuse it
 * first. A reset while an unpair is under way makes it a reset's (as main's ESP32, where a queued factory reset covers
 * a pending unpair): its reset word programmed in each whole copy. Under mg_lock. 0 recorded (or made a reset's); 1 one
 * already under way that covers it (nothing written: it finishes on its own); -2 refused, everything as it was: an
 * earlier commit's journal didn't close, the record didn't take, or whether an unpair is under way can't be read. A
 * first copy whose write failed is cleared again (copy_erase); one that took on flash all the same and won't clear is
 * found by the next boot, which finishes the unpair (fail-closed). */
static int before_erase(bool reset)
{
	if (s_mark == M_UNREADABLE) {
		BK_LOGE(TAG, "the setup stays: whether an unpair is under way can't be read yet\r\n");
		return -2;
	}
	if (s_mark == M_PENDING && (!reset || s_mark_reset)) {
		return 1;
	}
	owner_t settings;
	mg_bk_store_owner(&settings);
	if (reset && settings.kind == MG_OWNER_UNREADABLE) {
		/* the reset's owners can't be recorded over settings a copy of which couldn't be read (the other may be
		 * older): refused before anything changes, the journal included; owner_sync reads them again every second */
		BK_LOGE(TAG, "the setup stays: a settings copy can't be read, so the reset can't be recorded (tried again "
			     "every second)\r\n");
		return -2;
	}
	if (s_mark == M_PENDING) {
		bool r, any = false;
		for (int sector = U_COPY_A; sector <= U_COPY_B; sector++) {
			if (mark_copy(sector, &r) == 1) {
				any = (r || mark_set_reset(sector) == 0) || any;
			}
		}
		if (!any) {
			BK_LOGE(TAG, "the reset wasn't recorded: the unpair under way goes on\r\n");
			return -2;
		}
		BK_LOGI(TAG, "the unpair under way is a reset now: the card and the settings go too\r\n");
		s_mark_reset = s_kind_known = true;
		s_steps &= (uint8_t)~(U_COPY | U_SETTINGS | U_CARD);
		return 0;
	}
	if (journal_close() != 0) {
		BK_LOGE(TAG, "the setup stays: an earlier commit's journal didn't close\r\n");
		return -2;
	}
	if (mark_write(U_COPY_A, reset) != 0) {
		(void)copy_erase(U_COPY_A);
		BK_LOGE(TAG, "the setup stays: the unpair wasn't recorded\r\n");
		return -2;
	}
	s_mark = M_PENDING;
	s_mark_reset = reset;
	s_kind_known = true;
	s_steps = 0;
	s_unpair_wait_ms = OWNER_RETRY_MS;
	mg_wifi_hold(true);   /* the live station joins nothing from here on, whatever the later steps do */
	(void)aitoy_storage_forget_owner();   /* it holds the card until the unpair is done (mg_bk_setup_card_due) */
	return 0;
}

/* Both store slots hold nothing of a set (region_clean): a slot a cut erase left torn (its header gone, its tokens
 * still there) holds no set the store would load, but isn't clean. */
static bool slots_clean(void)
{
	return region_clean(s_flash.slot_addr[0], s_flash.slot_size) == 1 &&
	       region_clean(s_flash.slot_addr[1], s_flash.slot_size) == 1;
}

/* The set goes (an unpair's step): 0 once both slots read back clean (slots_clean), < 0 not yet. When the erase failed,
 * or reported success and left a slot as it was (the pinned SDK's erase doesn't check), both slots are programmed to
 * zeros (an older set a failed commit left in the other slot would come forward otherwise, and a torn slot would keep
 * its tokens; zeros over an erased slot change nothing). A set still standing after that proves nothing: the unpair
 * stays recorded and tries again, and a boot finishes it. */
static int store_erase(void)
{
	owner_changed();
	int rc = mglss_erase(&s_store);
	if (rc != 0 || !slots_clean()) {
		region_zero(s_flash.slot_addr[0], s_flash.slot_size);
		region_zero(s_flash.slot_addr[1], s_flash.slot_size);
		(void)mglss_load(&s_store, &s_flash);
	}
	if (s_store.cur == -2) {
		mgls_abort(&s_ls);
		prompt_set(false);
	}
	if (!mglss_set_up(&s_store) && slots_clean()) {
		s_quarantine = false;
		return 0;
	}
	quarantine();
	return rc ? rc : -1;
}

/* What an unpair's record owes, so a power cut never leaves a network without its pairing: the mark's second copy (the
 * journal's copies of the saved networks gone; mark_copies), and, whatever that did (the first copy is durable), every
 * saved network and a trial's records (forget_networks: the live connection drops, and nothing is joined again even
 * when the flash doesn't take), the set (store_erase), the endpoints and the node id (mg_wifi_clear_record: both of
 * the record's copies read back clean, whatever the load found, a torn copy too), in that order; then a reset's owners
 * (owners_reset: after the credentials, so a fault there never keeps them), the mark cleared (the second copy zeroed
 * if it couldn't be written; with that or a reset's owners still not taking on a second try, a storage fault:
 * s_storage_fault), and the
 * owner's files and settings follow the set (owner_sync: the storage decides about the card now). While the kind can't
 * be read (kind_read) the second copy isn't written, and the owners and the clear wait for the read; the credentials
 * go all the same. A step is done once: one that took this boot isn't redone, and one whose target is already blank
 * writes nothing (a boot's resume). One that doesn't take is tried again from mg_bk_setup_poll, after a wait that
 * doubles from a second up to a minute while nothing goes forward, and first thing at a boot (Wi-Fi stays off for that
 * boot); meanwhile the set proves nothing and no setup commits. Under mg_lock. 0 once done, -1 not yet (never -2: it's
 * recorded, and finishes on its own). */
static int unpair_wipe(void)
{
	uint8_t was = s_steps;
	int rc = 0;
	if (!s_kind_known) {
		int a, b;
		kind_read(&a, &b);   /* read again: nothing written to either copy until it's known */
	}
	if (s_kind_known && !(s_steps & U_COPY)) {
		s_steps |= mark_copies() ? 0 : U_COPY;   /* the credentials go whatever it did: the first copy is durable */
	}
	if (!(s_steps & U_NETWORKS)) {
		rc = forget_networks();
		s_steps |= rc ? 0 : U_NETWORKS;
	}
	if (!rc && !(s_steps & U_SET)) {
		rc = !mglss_set_up(&s_store) && slots_clean() ? 0 : store_erase();   /* both slots already clean: no erase */
		s_steps |= rc ? 0 : U_SET;
	}
	if (!rc && !(s_steps & U_ENDPOINTS)) {
		rc = mg_bk_wifi_record() ? mg_wifi_clear_record() : 0;   /* both copies, whatever the load found */
		s_steps |= rc ? 0 : U_ENDPOINTS;
	}
	if (!rc && !s_kind_known) {
		rc = -1;   /* the kind can't be read yet: no owners, no clear */
	}
	bool fault = false;
	if (!rc) {
		if (!(s_steps & U_COPY) && mark_copies() == 0) {
			s_steps |= U_COPY;
		}
		fault = !(s_steps & U_COPY);   /* the second copy can't be written: the clear zeroes it */
		if (s_mark_reset && owners_reset() != 0 && owners_reset() != 0) {
			fault = true;   /* a reset's settings or card record */
		}
		rc = copy_erase(U_COPY_B) ? -1 : copy_erase(U_COPY_A);
	}
	if (rc != 0) {
		uint32_t now = mg_now_ms();
		if (s_steps != was) {
			s_unpair_wait_ms = OWNER_RETRY_MS;   /* a step went forward: soon again */
		}
		BK_LOGE(TAG, "the unpair isn't done: the set proves nothing until it is (tried again in %u s)\r\n",
			(unsigned)(s_unpair_wait_ms / 1000));
		s_unpair_retry_ms = now + s_unpair_wait_ms;
		s_unpair_wait_ms = s_unpair_wait_ms * 2 > UNPAIR_RETRY_MAX_MS ? UNPAIR_RETRY_MAX_MS : s_unpair_wait_ms * 2;
		if (!s_quarantine) {
			quarantine();
		}
		return -1;
	}
	s_mark = M_CLEAR;
	s_mark_reset = false;
	s_kind_known = true;
	s_steps = 0;
	BK_LOGI(TAG, "the unpair is done: no set, no saved network\r\n");
	if (fault) {
		s_storage_fault = true;
		BK_LOGE(TAG, "storage fault: the flash didn't take the unpair's mark or a reset's owners; the credentials are "
			     "gone, but the gadget can't be set up (docs/storage.md: cable recovery)\r\n");
	}
	mg_wifi_hold(false);
	owner_sync(true);
	mg_bk_ui_link_changed();
	return 0;
}

bool mg_bk_setup_unpair_pending(void)
{
	return s_mark != M_CLEAR;
}

bool mg_bk_setup_storage_fault(void)
{
	return s_storage_fault;
}

/* The mark read (at boot, and again while it can't be read): an unpair a restart cut short is finished now, before
 * Wi-Fi starts or any central can prove; one that can't be read keeps the set closed, Wi-Fi off for that boot and no
 * setup committing, and is read again later. Under mg_lock. */
static void unpair_settle(void)
{
	int was = s_mark;
	mark_read();
	mg_wifi_hold(s_mark != M_CLEAR);
	if (s_mark == M_PENDING) {
		if (was != M_PENDING) {
			BK_LOGW(TAG, "an unpair a restart cut short: finishing it%s\r\n",
				s_kind_known ? "" : " (whether it's a reset can't be read yet: its owners and its clear wait)");
			s_steps = 0;
			s_unpair_wait_ms = OWNER_RETRY_MS;
		}
		(void)unpair_wipe();
	} else if (s_mark == M_UNREADABLE) {
		if (was != M_UNREADABLE) {
			BK_LOGE(TAG, "whether an unpair is under way can't be read: the set proves nothing until it reads\r\n");
			s_unpair_wait_ms = OWNER_RETRY_MS;
		}
		s_unpair_retry_ms = mg_now_ms() + s_unpair_wait_ms;
		s_unpair_wait_ms = s_unpair_wait_ms * 2 > UNPAIR_RETRY_MAX_MS ? UNPAIR_RETRY_MAX_MS : s_unpair_wait_ms * 2;
	} else if (was == M_UNREADABLE) {
		BK_LOGI(TAG, "no unpair is under way: the set proves again\r\n");
		owner_sync(true);   /* the storage decides about the card now */
	}
}

/* Link setup's unpair (the app's, on a confirmed session): every saved network too, and the connected central's proof
 * and device session end, as a Forget's. */
static int ls_erase(void *ctx)
{
	(void)ctx;
	if (setup_unknown()) {
		return -2;
	}
	int b = before_erase(false);
	if (b < 0) {
		return -2;
	}
	int rc = b > 0 ? -1 : unpair_wipe();
	mg_proto_proof_reset(mg_proto_get());
	return rc;
}

static const char *ls_sdk_token(void *ctx, size_t *len)
{
	(void)ctx;
	return mg_bk_store_sdk_token(len);
}

static bool ls_set_up(void *ctx)
{
	(void)ctx;
	return setup_state() != SETUP_UNSET;
}

/* Beken sets cfg.setup_mode to refuse every BLE pairing_client_hello in plaintext with error_pairing_unavailable while
 * its setup can't be read (ls_set_up() is true, so the core checks setup_mode() before admitting the hello), which the
 * hook's one-key-board description doesn't cover. Live transitions to cur == -2 (mg_bk_setup_store_pair, store_erase)
 * also abort s_ls so an armed prompt can't bypass it on a takeover hello. */
static bool ls_setup_mode(void *ctx)
{
	(void)ctx;
	return !setup_unknown();
}

static void ls_event(void *ctx, enum mgls_event ev)
{
	(void)ctx;
	switch (ev) {
	case MGLS_EV_SESSION_STARTED:
		s_confirmed = false;
		BK_LOGI(TAG, "pairing: a phone started setup\r\n");
		break;
	case MGLS_EV_CONFIRM_ARMED:
		prompt_set(true);
		BK_LOGI(TAG, "pairing: press a button to pair\r\n");
		BK_LOGI(TAG, "@pair.pending\r\n");
		break;
	case MGLS_EV_CONFIRMED:
		s_confirmed = true;
		prompt_set(false);
		BK_LOGI(TAG, "pairing: confirmed\r\n");
		break;
	case MGLS_EV_NO_SDK_TOKEN:
		BK_LOGW(TAG, "pairing: this gadget holds no SDK token (sdktoken <token> on the console)\r\n");
		break;
	case MGLS_EV_CONFIRM_TIMEOUT:
		prompt_set(false);
		break;
	case MGLS_EV_SESSION_ENDED:
		prompt_set(false);
		s_scan_pending = false;
		if (mg_wifi_started()) {
			mg_wifi_setup_end(false);   /* a network on trial goes back to the saved ones */
		}
		break;
	case MGLS_EV_PROVISIONED:
		BK_LOGI(TAG, "setup done: set up\r\n");
		mg_proto_proof_reset(mg_proto_get());
		mg_bk_ble_adv_refresh();
		break;
	case MGLS_EV_STORAGE_FAILED:
		BK_LOGE(TAG, "setup: storing the set failed (old set kept)\r\n");
		break;
	case MGLS_EV_UNPAIRED:
		BK_LOGI(TAG, "setup: unpaired, not set up\r\n");
		mg_wifi_forget_endpoints();
		mg_proto_proof_reset(mg_proto_get());
		mg_bk_ble_adv_refresh();
		break;
	}
	mg_bk_ui_setup_event((int)ev);
	mg_bk_ui_link_changed();
}

static void ls_log(void *ctx, const char *fmt, long a, long b)
{
	(void)ctx;
	char line[160];
	snprintf(line, sizeof(line), fmt, a, b);
	BK_LOGI(TAG, "%s\r\n", line);
}

void mg_bk_setup_init(const uint8_t bd_addr_msb[6])
{
	memcpy(s_bd, bd_addr_msb, 6);
	s_flash = (mglss_flash_t){
		.slot_addr = {mg_bk_store_setup_slot(0), mg_bk_store_setup_slot(1)},
		.slot_size = 4096,
		.erase = fl_erase,
		.write = fl_write,
		.read = fl_read,
	};
	int rc = mglss_load(&s_store, &s_flash);
	journal_recover();
	if (!s_journal_open) {
		mg_bk_wifi_load();   /* SAFE mode too: a commit and a clear keep the Wi-Fi record with the set */
	}
	s_mark = M_CLEAR;
	s_mark_reset = false;
	s_kind_known = true;
	s_steps = 0;
	s_storage_fault = false;   /* for this boot: a setup's commit tries the flash again */
	s_owner_pending = false;
	s_owner_retry_armed = false;
	s_owner_retry_ms = 0;
	unpair_settle();     /* an unpair a restart cut short, before anything else decides about the owner */
	owner_sync(false);   /* the settings and the card follow the set that stands (a change a restart cut short too) */
	s_cfg = (mgls_config_t){
		.bd_addr = s_bd,
		.firmware_version = MG_BK_FW_VERSION,
		.mgcommands = 1,
		.borrow = ls_borrow,
		.release = ls_release,
		.notify = ls_notify,
		.disconnect = ls_disconnect,
		.random = ls_random,
		.commit = ls_commit,
		.erase = ls_erase,
		.sdk_token = ls_sdk_token,
		.event = ls_event,
		.log = ls_log,
		.set_up = ls_set_up,
		.may_prompt = ls_may_prompt,
		.setup_mode = ls_setup_mode,
		/* no radio then, or no record to keep a network in */
		.wifi = mg_bk_safe_mode() || s_journal_open || s_mark != M_CLEAR || !mg_bk_wifi_record() ? MGLS_WIFI_NONE
													   : MGLS_WIFI_OPTIONAL,
		/* what the CP's supplicant joins (CONFIG_WPA3: SAE; no OWE) */
		.wifi_auth = MGLS_WIFI_AUTH_BIT(MGLS_WIFI_AUTH_OPEN) | MGLS_WIFI_AUTH_BIT(MGLS_WIFI_AUTH_PSK) |
			     MGLS_WIFI_AUTH_BIT(MGLS_WIFI_AUTH_SAE),
		.wifi_join = ls_wifi_join,
		.wifi_scan = ls_wifi_scan,
	};
	int irc = mgls_init(&s_ls, &s_cfg);
	BK_LOGI(TAG, "Link setup: %s%s%s, Wi-Fi %s\r\n",
		setup_unknown() ? "unknown (held)" : mglss_set_up(&s_store) ? "set up" : "not set up",
		rc ? " (store read error)" : "", irc ? " (config refused)" : "",
		s_cfg.wifi == MGLS_WIFI_OPTIONAL ? "optional" : "none");
}

void mg_bk_setup_connected(uint32_t now_ms)
{
	mgls_connected(&s_ls, now_ms);
}

void mg_bk_setup_disconnected(void)
{
	mgls_disconnected(&s_ls);
	prompt_set(false);
}

void mg_bk_setup_mtu(uint16_t mtu)
{
	mgls_mtu_changed(&s_ls, mtu);
}

void mg_bk_setup_rx(const uint8_t *data, size_t len)
{
	mgls_rx(&s_ls, data, len);
}

void mg_bk_setup_poll(uint32_t now_ms)
{
	mgls_poll(&s_ls, now_ms);
	prompt_seq_sync();
	scan_flush();
	if (s_mark != M_CLEAR && (int32_t)(now_ms - s_unpair_retry_ms) >= 0) {
		bool was_set_up = mg_bk_set_up();
		int was = s_mark;
		if (s_mark == M_UNREADABLE) {
			unpair_settle();
		} else {
			(void)unpair_wipe();
		}
		if (mg_bk_set_up() != was_set_up || s_mark != was) {
			mg_bk_ble_adv_refresh();
			mg_bk_ui_link_changed();
		}
	}
	if (!(s_owner_pending || s_store.cur == -2)) {
		s_owner_retry_armed = false;
	} else if (!s_owner_retry_armed || (int32_t)(now_ms - s_owner_retry_ms) >= 0) {
		bool was_set_up = mg_bk_set_up();
		if (s_store.cur == -2) {
			/* a store latched unreadable (a load, the boot's or one inside a commit or an erase, couldn't read a slot)
			 * stays so until loaded again: the slots read as a boot reads them; the journal and the quarantine stay
			 * as they are. A loaded set whose K read failed is left as it is: owner_sync reads it again. */
			(void)mglss_load(&s_store, &s_flash);
		}
		owner_sync(false);
		if (mg_bk_set_up() != was_set_up) {
			mg_bk_ble_adv_refresh();   /* the load found no set: the advert and the eyes say so */
			mg_bk_ui_link_changed();
		}
		if (s_owner_pending || s_store.cur == -2) {
			s_owner_retry_armed = true;
			s_owner_retry_ms = mg_now_ms() + OWNER_RETRY_MS;   /* from the attempt's end: slow failing reads leave gaps */
		} else {
			s_owner_retry_armed = false;
		}
	}
}

bool mg_bk_setup_idle(void)
{
	return mgls_idle(&s_ls);
}

size_t mg_bk_setup_read_status(char *out, size_t cap)
{
	return mgls_read_status(&s_ls, out, cap);
}

size_t mg_bk_setup_adv(uint8_t *out, size_t cap)
{
	return mgls_adv_build(out, cap, mg_bk_set_up());
}

bool mg_bk_set_up(void)
{
	mg_lock();
	bool set_up = setup_state() != SETUP_UNSET;
	mg_unlock();
	return set_up;
}

bool mg_bk_setup_unknown(void)
{
	mg_lock();
	bool u = setup_unknown();
	mg_unlock();
	return u;
}

/* The node id the stored set names (its flags, mgls_stored_node_id: "gadget-" and the last three address bytes for
 * the sets this core commits), the one its tokens were issued for and K was derived with. Its length; -2 for a set
 * that was read, stands and names none (from a version before the flags); -1 for no set, one that couldn't be read
 * (its flags aren't known) or proves nothing, or a buffer the id doesn't fit. Nothing registers, hands over
 * credentials or refreshes under a guessed id. */
int mg_bk_setup_stored_node_id(char *out, size_t cap)
{
	char id[MGLS_ID_MAX + 1];
	int n = -1;
	mg_lock();
	if (s_cfg.bd_addr && mglss_set_up(&s_store) && s_store.cur >= 0 && !closed()) {
		n = mgls_stored_node_id(&s_cfg, mglss_flags(&s_store), id);
		if (n < 0) {
			n = -2;   /* a set that stands and names none */
		}
	}
	mg_unlock();
	if (n < 0 || (size_t)n >= cap) {
		if (cap) {
			out[0] = 0;
		}
		return n < 0 ? n : -1;
	}
	memcpy(out, id, (size_t)n + 1);
	return n;
}

/* The stored device access token, NUL-terminated (the Wi-Fi Muse client, mg_bk_wifi.c): its length, or < 0. */
/* The stored set names a node id (mgls_stored_node_id): only then is its pair used over Wi-Fi (fetch_vms, the
 * refresh, a revocation), whatever id a Wi-Fi record kept from an earlier image. Under mg_lock. */
static bool names_node_locked(void)
{
	char id[MGLS_ID_MAX + 1];
	return s_cfg.bd_addr && mgls_stored_node_id(&s_cfg, mglss_flags(&s_store), id) > 0;
}

int mg_bk_setup_access_token(char *out, size_t cap)
{
	size_t len = 0;
	if (cap < 2) {
		return -1;
	}
	mg_lock();
	int rc = closed() || !names_node_locked() ? -1 : mglss_read_token(&s_store, false, out, cap - 1, &len);
	mg_unlock();
	if (rc != 0 || len >= cap) {
		out[0] = 0;
		return -1;
	}
	out[len] = 0;
	return (int)len;
}

bool mg_bk_setup_proof_key(uint8_t k[32])
{
	return !closed() && mglss_get_k(&s_store, k) == 0;
}

int mg_bk_setup_read_token(bool refresh, char *out, size_t cap, size_t *len)
{
	return closed() ? -1 : mglss_read_token(&s_store, refresh, out, cap, len);
}

uint32_t mg_bk_setup_seq(void)
{
	return s_store.seq;
}

uint32_t mg_bk_setup_owner_gen(void)
{
	return __atomic_load_n(&s_owner_gen, __ATOMIC_ACQUIRE);
}

/* Every owner change runs under mg_lock (owner_changed's callers). */
void mg_bk_setup_owner_lock(void)
{
	mg_lock();
}

void mg_bk_setup_owner_unlock(void)
{
	mg_unlock();
}

/* Both tokens, NUL-terminated, under the lock (the Wi-Fi token refresh). 0, or < 0. */
int mg_bk_setup_read_pair(char *access, size_t acap, char *refresh, size_t rcap)
{
	size_t al = 0, rl = 0;
	if (acap < 2 || rcap < 2) {
		return -1;
	}
	mg_lock();
	int rc = closed() || !names_node_locked() ? -1 : mglss_read_token(&s_store, false, access, acap - 1, &al);
	if (rc == 0) {
		rc = mglss_read_token(&s_store, true, refresh, rcap - 1, &rl);
	}
	mg_unlock();
	if (rc != 0 || al >= acap || rl >= rcap) {
		memset(access, 0, acap);
		memset(refresh, 0, rcap);
		return -1;
	}
	access[al] = 0;
	refresh[rl] = 0;
	return 0;
}

/* A refreshed pair in one commit, K and the flags kept, only into the set whose sequence is still expect_seq: 0
 * stored, 1 the set changed since (forgotten, set up again or refreshed: nothing stored), < 0 failed. The check and
 * the commit run under mg_lock, which a Forget and a new setup's commit hold too. Refused while a commit's journal is
 * open: its header names the set the commit stored, and a boot that found another set there (a refreshed pair is one)
 * would put the Wi-Fi record from before that commit back under it. */
int mg_bk_setup_store_pair(const char *access, const char *refresh, uint32_t expect_seq)
{
	uint8_t k[32];
	mgls_credentials_t c;
	memset(&c, 0, sizeof(c));
	c.access_token = access;
	c.access_len = strlen(access);
	c.refresh_token = refresh;
	c.refresh_len = strlen(refresh);
	if (c.access_len > MGLS_ACCESS_TOKEN_MAX || c.refresh_len > MGLS_REFRESH_TOKEN_MAX) {
		return -2;
	}
	mg_lock();
	int rc;
	if (setup_unknown()) {
		rc = -1;
	} else if (!mglss_set_up(&s_store) || s_store.seq != expect_seq) {
		rc = 1;
	} else if (closed() || s_journal_open || mglss_get_k(&s_store, k) != 0) {
		rc = -1;
	} else {
		c.k = k;
		c.flags = s_store.flags;
		rc = mglss_commit(&s_store, &c);
		if (s_store.cur == -2) {
			s_owner_pending = true;
			mgls_abort(&s_ls);
			prompt_set(false);
		}
	}
	mg_unlock();
	memset(k, 0, sizeof(k));
	return rc;
}

/* The record stored (recorded: before_erase's 0, or 1 for one already under way): its wipe (unpair_wipe), the session
 * ended first. */
static int clear_set(int recorded)
{
	mgls_abort(&s_ls);   /* an active session ends with MGLS_EV_SESSION_ENDED: the prompt, a Wi-Fi trial */
	prompt_set(false);
	int rc = recorded ? -1 : unpair_wipe();
	if (rc) {
		BK_LOGE(TAG, "setup NOT cleared yet: it's recorded and proves nothing, and it finishes on its own\r\n");
	} else {
		BK_LOGI(TAG, "setup cleared: not set up, no saved network\r\n");
	}
	mg_bk_ble_adv_refresh();
	mg_bk_ui_link_changed();
	return rc;
}

int mg_bk_setup_clear(void)
{
	if (!s_store.f) {
		return -2;   /* Link setup never started this boot (the BLE glue failed first): nothing changed */
	}
	int b = before_erase(true);   /* the core ends its own proof and session, the sealed clear's once its answer is out */
	return b < 0 ? -2 : clear_set(b);
}

/* A Forget on the gadget itself: every saved network, the set, and the connected central's token proof and device
 * session with it, at once even when the wipe isn't done, as an unpair's do (the core's own clear ends them itself);
 * with reset, the card and the settings whether or not a set stands, else the owner's files and settings following the
 * set (owner_sync). A journal that didn't close, or a record that wasn't stored, stop it with everything as it was
 * (-2). Under mg_lock. 0 once done; -1 recorded and not done yet, or one already under way (it finishes on its own). */
static int forget(bool reset)
{
	if (!s_store.f) {
		return -2;
	}
	int b = before_erase(reset);
	if (b < 0) {
		return -2;
	}
	int rc = clear_set(b);
	mg_proto_proof_reset(mg_proto_get());
	return rc;
}

/* Muse's unpair, a revoked refresh token, mg.clear: every saved network too. */
int mg_bk_setup_forget(void)
{
	return forget(false);
}

/* A confirmed session, until it commits, ends or times out (mg_bk_priv.h): a re-setup's app revokes the old pair once it
 * has the new one, and an unpair would end the session the phone's next try needs. Only once a press on the gadget
 * confirmed it: a nearby phone's unconfirmed hello holds nothing up. Under mg_lock. */
static bool open_locked(void)
{
	return s_confirmed && mgls_session_active(&s_ls);
}

bool mg_bk_setup_open(void)
{
	mg_lock();
	bool open = open_locked();
	mg_unlock();
	return open;
}

/* The stored refresh token, for the compare (under mg_lock, wiped after it). */
static char s_cur[MGLS_REFRESH_TOKEN_MAX + 1] __attribute__((section(".psram.bss")));

int mg_bk_setup_revoke(const char *refresh)
{
	size_t n = 0;
	int rc = 1;
	mg_lock();
	int st = setup_state();
	if (st == SETUP_UNKNOWN) {
		rc = -1;
	} else if (st == SETUP_DONE) {
		rc = mg_bk_setup_read_token(true, s_cur, sizeof(s_cur) - 1, &n) == 0 ? 0 : -1;
		if (rc == 0) {
			s_cur[n] = 0;
			rc = strcmp(s_cur, refresh) || !names_node_locked() ? 1 : open_locked() ? 2 : mg_bk_setup_forget();
			rc = rc == -1 ? 0 : rc;   /* recorded: it finishes on its own */
		}
		mglsc_wipe(s_cur, sizeof(s_cur));
	}
	mg_unlock();
	return rc;
}

int mg_bk_setup_unpaired(uint32_t gen)
{
	int rc = 1;
	mg_lock();
	int st = setup_state();
	if (gen == mg_bk_setup_owner_gen() && st != SETUP_UNSET) {
		rc = st == SETUP_UNKNOWN ? -2 : open_locked() ? 2 : mg_bk_setup_forget();
	}
	mg_unlock();
	return rc;
}

/* The S1 hold's reset, as the ESP32's button reset: the card and the settings whether or not a set stands. */
int mg_bk_setup_reset(void)
{
	return forget(true);
}

/* A key's press on a prompt counts only once the prompt is on the lit eyes, and only a press that began after it got
 * there: up_seq is the board's shown at the key's last up evidence (the keys' baseline when the showing reached them,
 * or a later sample that read the key up), never a value taken at the press, and the core takes it only if it is the
 * showing armed now. Hidden after it showed, while the setup state is unknown, or on a re-setup from a key the prompt
 * doesn't name (S1; the talk key's the core's), the press dismisses it; before it shows, or held or pressed before
 * that, it's swallowed. */
bool mg_bk_setup_press(int key, uint32_t up_seq)
{
	enum mgls_key k = key == MG_BK_KEY_TALK ? MGLS_KEY_TALK : MGLS_KEY_OTHER;
	enum mgls_press r;
	mg_lock();
	int shown = mgls_confirm_armed(&s_ls) ? mg_bk_ui_prompt_shown() : 2;
	if (shown == 2) {
		r = mgls_press_key(&s_ls, k, up_seq);   /* no prompt: nothing, or one whose confirm_required is still going out */
	} else if (shown < 0 || setup_unknown() || (shown > 0 && key == MG_BK_KEY_OTHER && mglss_set_up(&s_store))) {
		r = mgls_dismiss(&s_ls) ? MGLS_PRESS_DISMISSED : MGLS_PRESS_IGNORED;
	} else if (shown == 0) {
		r = MGLS_PRESS_IGNORED;
	} else {
		r = mgls_press_key(&s_ls, k, up_seq);
	}
	prompt_seq_sync();   /* a dismiss: no showing from now */
	mg_unlock();
	if (r != MGLS_PRESS_NONE) {
		BK_LOGI(TAG, "press: %s\r\n", r == MGLS_PRESS_CONFIRMING ? "confirms the pairing"
					      : r == MGLS_PRESS_DISMISSED ? "dismissed the prompt"
									  : "ignored (press again once the prompt shows)");
		mg_ble_kick();
	}
	return r != MGLS_PRESS_NONE;
}

bool mg_bk_setup_prompt(void)
{
	return s_prompt;
}

#if CONFIG_MG_AUTOMATION
/* The console's pair.confirm (bench builds only): a press of a key that isn't the talk key. */
bool mg_bk_setup_simulated_press(void)
{
	mg_lock();
	bool armed = mgls_confirm_armed(&s_ls);
	enum mgls_press r = !armed ? MGLS_PRESS_NONE
			    : setup_unknown() ? (mgls_dismiss(&s_ls) ? MGLS_PRESS_DISMISSED : MGLS_PRESS_IGNORED)
					      : mgls_simulated_press(&s_ls);
	prompt_seq_sync();
	mg_unlock();
	mg_ble_kick();
	return r == MGLS_PRESS_CONFIRMING;
}
#endif
