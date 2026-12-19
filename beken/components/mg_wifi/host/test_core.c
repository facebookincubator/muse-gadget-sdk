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
 * Host checks for components/mg_wifi/core: the two-copy record store under power cuts at every write and unreadable
 * copies, its undo, older record versions, the backoff, the network name, password and kind checks, and the saved
 * networks.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_wifi_core.h"

#define SECTOR 4096
static uint8_t flash[2][SECTOR];
static long budget = -1;   /* bytes the next writes may program before the "power cut" (-1: no limit) */
static int fail_erase;
static int silent_erase;   /* a bit per copy whose erase reports success and erases nothing */
static int fail_write;     /* a bit per copy whose writes fail */
static int fail_read;      /* a bit per copy whose reads fail */
static int fail_nth;       /* the read (1-based, counted in reads) that fails; 0: none */
static int reads;

static int slot(uint32_t addr)
{
	return addr == 0x1000 ? 0 : 1;
}

static int f_erase(void *ctx, uint32_t addr)
{
	(void)ctx;
	if (fail_erase) {
		return -1;
	}
	if (budget == 0) {
		return -1;
	}
	if (!(silent_erase & (1 << slot(addr)))) {
		memset(flash[slot(addr)], 0xFF, SECTOR);
	}
	return 0;
}

static int f_write(void *ctx, uint32_t addr, const void *data, uint32_t len)
{
	(void)ctx;
	const uint8_t *d = data;
	if (fail_write & (1 << slot(addr))) {
		return -1;
	}
	for (uint32_t i = 0; i < len; i++) {
		if (budget == 0) {
			return -1;
		}
		flash[slot(addr)][i] &= d[i];   /* NOR: bits only go to 0 */
		if (budget > 0) {
			budget--;
		}
	}
	return 0;
}

static int f_read(void *ctx, uint32_t addr, void *data, uint32_t len)
{
	(void)ctx;
	if ((fail_read & (1 << slot(addr))) || (fail_nth && ++reads == fail_nth)) {
		return -1;
	}
	memcpy(data, flash[slot(addr)], len);
	return 0;
}

static const mgw_flash_ops_t ops = {.addr = {0x1000, 0x2000}, .erase = f_erase, .write = f_write, .read = f_read};

static mgw_rec_t rec(const char *ssid, const char *host)
{
	mgw_rec_t r;
	memset(&r, 0, sizeof(r));
	if (ssid) {
		r.flags = MGW_F_NETWORK;
		snprintf(r.ssid, sizeof(r.ssid), "%s", ssid);
		snprintf(r.pass, sizeof(r.pass), "pass-of-%s", ssid);
	}
	snprintf(r.noise_host, sizeof(r.noise_host), "%s", host);
	return r;
}

static int failures;
#define CHECK(c)                                                                                                   \
	do {                                                                                                       \
		if (!(c)) {                                                                                        \
			fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                                \
			failures++;                                                                                \
		}                                                                                                  \
	} while (0)

static void erased(void)
{
	memset(flash, 0xFF, sizeof(flash));
}

static void test_store(void)
{
	mgw_store_t st;
	mgw_rec_t out, a = rec("home", "a.example"), b = rec("office", "b.example");

	erased();
	CHECK(mgw_store_load(&st, &ops, &out) == 1 && out.flags == 0 && st.cur == -1);
	CHECK(mgw_store_save(&st, &a) == 0);
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "home"));
	CHECK(mgw_store_save(&st, &b) == 0);
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "office") &&
	      !strcmp(out.noise_host, "b.example"));
	/* undo right after a save: the copy before it is back, on a reload too */
	CHECK(mgw_store_save(&st, &a) == 0 && mgw_store_undo(&st) == 0);
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "office"));
	/* undo of the very first save: nothing stored */
	erased();
	(void)mgw_store_load(&st, &ops, &out);
	CHECK(mgw_store_save(&st, &a) == 0 && mgw_store_undo(&st) == 0);
	CHECK(mgw_store_load(&st, &ops, &out) == 1);
	/* erase both */
	CHECK(mgw_store_save(&st, &a) == 0 && mgw_store_save(&st, &b) == 0 && mgw_store_erase(&st) == 0);
	CHECK(mgw_store_load(&st, &ops, &out) == 1);
	/* a failed erase reports and keeps the old record */
	CHECK(mgw_store_save(&st, &a) == 0);
	fail_erase = 1;
	CHECK(mgw_store_save(&st, &b) != 0);
	fail_erase = 0;
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "home"));
	/* a take-back over a copy whose erase reports success and does nothing: zeroed, the earlier record current; with
	 * the zeros failing too, it fails and the saved record stays current */
	erased();
	(void)mgw_store_load(&st, &ops, &out);
	CHECK(mgw_store_save(&st, &a) == 0 && mgw_store_save(&st, &b) == 0 && st.cur == 1);
	silent_erase = 1 << 1;
	CHECK(mgw_store_undo(&st) == 0 && st.cur == 0 && flash[1][0] == 0);
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "home"));
	silent_erase = 0;
	CHECK(mgw_store_save(&st, &b) == 0 && st.cur == 1);
	silent_erase = fail_write = 1 << 1;
	CHECK(mgw_store_undo(&st) != 0 && st.cur == 1);
	silent_erase = fail_write = 0;
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "office"));
	/* an erase that fails with the newer copy left: the store keeps its order, so the next save, with no load between,
	 * numbers above it and a fresh load picks that save */
	erased();
	(void)mgw_store_load(&st, &ops, &out);
	mgw_rec_t c = rec("attic", "c.example");
	CHECK(mgw_store_save(&st, &a) == 0 && mgw_store_save(&st, &b) == 0 && st.cur == 1);
	silent_erase = fail_write = 1 << 1;
	CHECK(mgw_store_erase(&st) != 0 && st.cur == 1);
	silent_erase = fail_write = 0;
	CHECK(mgw_store_save(&st, &c) == 0 && mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "attic"));
	/* one whose left copy can't be read: no save until both read, then it numbers above what's there */
	erased();
	(void)mgw_store_load(&st, &ops, &out);
	CHECK(mgw_store_save(&st, &a) == 0 && mgw_store_save(&st, &b) == 0);
	silent_erase = fail_write = fail_read = 1 << 1;
	CHECK(mgw_store_erase(&st) != 0 && st.partial);
	silent_erase = fail_write = 0;
	CHECK(mgw_store_save(&st, &c) != 0);
	fail_read = 0;
	CHECK(mgw_store_save(&st, &c) == 0 && mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "attic"));
}

/* A copy that can't be read isn't an empty one: a load that found no valid copy and couldn't read one is an error (the
 * board then doesn't take the record as loaded), never "none". One unreadable beside a valid copy loads that copy but
 * marks the load partial (the board doesn't take it either: the unreadable copy may be newer); a save then reads both
 * copies again first and is refused while one still can't be read, and once both read it numbers above the newest. */
static void test_unreadable(void)
{
	mgw_store_t st;
	mgw_rec_t out, a = rec("home", "a.example"), b = rec("office", "b.example"), c = rec("new", "c.example");

	erased();
	(void)mgw_store_load(&st, &ops, &out);
	CHECK(mgw_store_save(&st, &a) == 0 && mgw_store_save(&st, &b) == 0);   /* a: copy 0, b: copy 1 (newer) */
	fail_read = 3;
	CHECK(mgw_store_load(&st, &ops, &out) < 0 && st.cur == -1 && out.flags == 0);
	fail_read = 2;
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "home") &&
	      st.partial);   /* the newer copy unknown */
	fail_read = 0;
	CHECK(mgw_store_save(&st, &c) == 0 && mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "new"));
	/* the record's only copy unreadable, the other empty: an error, not "none" */
	erased();
	(void)mgw_store_load(&st, &ops, &out);
	CHECK(mgw_store_save(&st, &a) == 0);
	fail_read = 1;
	CHECK(mgw_store_load(&st, &ops, &out) < 0);
	fail_read = 0;
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "home"));
	/* both copies probe valid, then the chosen one doesn't read back: an error, not "none" */
	CHECK(mgw_store_save(&st, &b) == 0);
	reads = 0;
	fail_nth = 3;
	CHECK(mgw_store_load(&st, &ops, &out) < 0 && st.cur == -1 && out.flags == 0);
	fail_nth = 0;
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "office"));
}

/* A power cut at every byte of a save: the next boot finds the old record or the new one, nothing else. */
static void test_power_cuts(void)
{
	mgw_store_t st;
	mgw_rec_t out, a = rec("home", "a.example"), b = rec("office", "b.example");
	int olds = 0, news = 0;
	for (long cut = 0; cut <= (long)sizeof(mgw_flash_t) + 1; cut++) {
		erased();
		(void)mgw_store_load(&st, &ops, &out);
		(void)mgw_store_save(&st, &a);
		(void)mgw_store_save(&st, &a);   /* both copies used once: the cut lands on an older copy */
		budget = cut;
		(void)mgw_store_save(&st, &b);
		budget = -1;
		int rc = mgw_store_load(&st, &ops, &out);
		CHECK(rc == 0);
		if (!strcmp(out.ssid, "office")) {
			CHECK(!strcmp(out.noise_host, "b.example") && !strcmp(out.pass, "pass-of-office"));
			news++;
		} else {
			CHECK(!strcmp(out.ssid, "home") && !strcmp(out.pass, "pass-of-home"));
			olds++;
		}
	}
	CHECK(news >= 1 && olds >= (long)sizeof(mgw_flash_t) - 8);
	printf("power cuts: %d at every byte of a save: %d old, %d new, none torn\n", olds + news, olds, news);
}

/* Sequence numbers compare with serial arithmetic: 0 is newer than 0xFFFFFFFF. */
static void test_seq_wrap(void)
{
	mgw_store_t st;
	mgw_rec_t out, a = rec("old", "x"), b = rec("new", "y");
	erased();
	(void)mgw_store_load(&st, &ops, &out);
	st.seq = 0xFFFFFFFEu;
	CHECK(mgw_store_save(&st, &a) == 0);   /* seq 0xFFFFFFFF */
	CHECK(mgw_store_save(&st, &b) == 0);   /* seq 0 */
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "new") && st.seq == 0);
}

/* A version 1 copy (one network) still loads, and the next save writes the current version. */
typedef struct {
	uint8_t flags;
	char ssid[MGW_SSID_MAX + 1];
	char pass[MGW_PASS_MAX + 1];
	char username[MGW_USER_MAX + 1];
	char api_url[MGW_URL_MAX + 1];
	char api_url_v2[MGW_URL_MAX + 1];
	char noise_host[MGW_URL_MAX + 1];
	uint8_t bssid[6];
	uint8_t channel;
} v1_rec_t;
typedef struct {
	uint32_t magic, seq;
	uint16_t len, version;
	v1_rec_t rec;
	uint32_t crc;
} v1_flash_t;

static void test_v1(void)
{
	mgw_store_t st;
	mgw_rec_t out;
	v1_flash_t o;
	erased();
	memset(&o, 0, sizeof(o));
	o.magic = MGW_MAGIC;
	o.seq = 7;
	o.len = sizeof(o);
	o.version = 1;
	o.rec.flags = MGW_F_NETWORK;
	strcpy(o.rec.ssid, "home");
	strcpy(o.rec.pass, "pass-of-home");
	strcpy(o.rec.noise_host, "vm.example");
	o.rec.channel = 6;
	o.crc = mgw_crc32(&o, offsetof(v1_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "home") && !strcmp(out.pass, "pass-of-home") &&
	      !strcmp(out.noise_host, "vm.example") && out.channel == 6 && out.others_n == 0 && out.hidden == 0 &&
	      mgw_known_count(&out) == 1);
	/* a torn version 1 copy doesn't load */
	flash[0][20] ^= 1;
	CHECK(mgw_store_load(&st, &ops, &out) == 1);
	flash[0][20] ^= 1;
	(void)mgw_store_load(&st, &ops, &out);
	CHECK(mgw_known_remember(&out, "office", "pass-of-office", 0, -1));
	CHECK(mgw_store_save(&st, &out) == 0 && mgw_store_load(&st, &ops, &out) == 0 && mgw_known_count(&out) == 2 &&
	      !strcmp(out.ssid, "office") && !strcmp(out.others[0].ssid, "home") && st.seq == 8);
	/* undo goes back to the version 1 copy */
	CHECK(mgw_store_undo(&st) == 0 && mgw_store_load(&st, &ops, &out) == 0 && mgw_known_count(&out) == 1 &&
	      !strcmp(out.ssid, "home"));
	printf("record version 1 (one network) loads, saves as version 8, undo back to it: ok\n");
}

/* A version 2 copy (eight networks, no kinds) loads with every kind unknown, and the next save writes version 8. */
typedef struct {
	v1_rec_t v1;
	uint8_t hidden, others_n;
	mgw_net_t others[MGW_KNOWN_MAX - 1];
} v2_rec_t;
typedef struct {
	uint32_t magic, seq;
	uint16_t len, version;
	v2_rec_t rec;
	uint32_t crc;
} v2_flash_t;

static void test_v2(void)
{
	mgw_store_t st;
	mgw_rec_t out;
	static v2_flash_t o;
	erased();
	memset(&o, 0, sizeof(o));
	o.magic = MGW_MAGIC;
	o.seq = 3;
	o.len = sizeof(o);
	o.version = 2;
	o.rec.v1.flags = MGW_F_NETWORK;
	strcpy(o.rec.v1.ssid, "home");
	strcpy(o.rec.v1.pass, "pass-of-home");
	o.rec.others_n = 1;
	strcpy(o.rec.others[0].ssid, "attic");
	o.rec.others[0].hidden = 1;
	o.crc = mgw_crc32(&o, offsetof(v2_flash_t, crc));
	memcpy(flash[1], &o, sizeof(o));
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && mgw_known_count(&out) == 2 &&
	      !strcmp(out.others[0].ssid, "attic") &&
	      out.others[0].hidden == 1 && mgw_known_auth(&out, 0) == MGW_AUTH_UNKNOWN &&
	      mgw_known_auth(&out, 1) == MGW_AUTH_UNKNOWN && st.cur == 1);
	/* its password with no kind asks for WPA2 or better: a passwordless setup without a kind isn't open for it, the
	 * hidden open network beside it is */
	CHECK(mgw_known_kind(&out, "home") == MGW_AUTH_PSK && mgw_known_kind(&out, "attic") == MGW_AUTH_UNKNOWN &&
	      mgw_kind_for(mgw_known_kind(&out, "home"), "", MGW_HEARD_OPEN) == MGW_KIND_SECURED &&
	      mgw_kind_for(mgw_known_kind(&out, "attic"), "", MGW_HEARD_OPEN) == MGW_AUTH_OPEN);
	flash[1][30] ^= 1;   /* torn */
	CHECK(mgw_store_load(&st, &ops, &out) == 1);
	flash[1][30] ^= 1;
	(void)mgw_store_load(&st, &ops, &out);
	CHECK(mgw_known_remember(&out, "office", "pass-of-office", 0, MGW_AUTH_SAE));
	CHECK(mgw_store_save(&st, &out) == 0 && mgw_store_load(&st, &ops, &out) == 0 && mgw_known_count(&out) == 3 &&
	      mgw_known_auth(&out, 0) == MGW_AUTH_SAE && !strcmp(out.others[1].ssid, "attic") && st.seq == 4);
	printf("record version 2 (no kinds) loads (a saved password asks for WPA2 or better), saves as version 8: "
	       "ok\n");
}

/* A version 3 copy (kinds, no node id) loads with no node id recorded; the next save keeps one. */
typedef struct {
	v2_rec_t v2;
	uint8_t auth[MGW_KNOWN_MAX];
} v3_rec_t;
typedef struct {
	uint32_t magic, seq;
	uint16_t len, version;
	v3_rec_t rec;
	uint32_t crc;
} v3_flash_t;

static void test_v3(void)
{
	mgw_store_t st;
	mgw_rec_t out;
	static v3_flash_t o;
	erased();
	memset(&o, 0, sizeof(o));
	o.magic = MGW_MAGIC;
	o.seq = 9;
	o.len = sizeof(o);
	o.version = 3;
	o.rec.v2.v1.flags = MGW_F_NETWORK;
	strcpy(o.rec.v2.v1.ssid, "home");
	strcpy(o.rec.v2.v1.pass, "pass-of-home");
	strcpy(o.rec.v2.v1.api_url_v2, "https://api.muse.ai");
	o.rec.auth[0] = MGW_AUTH_PSK;
	o.crc = mgw_crc32(&o, offsetof(v3_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	memset(flash[0] + sizeof(o), 'x', 64);   /* whatever follows a shorter copy isn't read as its node id */
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && mgw_known_auth(&out, 0) == MGW_AUTH_PSK && !out.node_id[0] &&
	      !strcmp(out.api_url_v2, "https://api.muse.ai"));
	o.rec.auth[1] = MGW_AUTH_UNSUPPORTED;   /* a kind no version saves */
	o.crc = mgw_crc32(&o, offsetof(v3_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	CHECK(mgw_store_load(&st, &ops, &out) == 1);
	o.rec.auth[1] = 0;
	o.crc = mgw_crc32(&o, offsetof(v3_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	(void)mgw_store_load(&st, &ops, &out);
	strcpy(out.node_id, "gadget-9f5383");
	CHECK(mgw_store_save(&st, &out) == 0 && mgw_store_load(&st, &ops, &out) == 0 &&
	      !strcmp(out.node_id, "gadget-9f5383") &&
	      mgw_known_auth(&out, 0) == MGW_AUTH_PSK && st.seq == 10);
	/* a copy of the current version whose node id isn't terminated doesn't load */
	mgw_flash_t v6;
	memcpy(&v6, flash[st.cur], sizeof(v6));
	memset(v6.rec.node_id, 'g', sizeof(v6.rec.node_id));
	v6.crc = mgw_crc32(&v6, offsetof(mgw_flash_t, crc));
	memcpy(flash[st.cur], &v6, sizeof(v6));
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && st.seq == 9 && !out.node_id[0]);   /* the version 3 copy again */
	printf("record version 3 (no node id) loads, saves as version 8 with one: ok\n");
}

/* A version 4 copy (a node id, no preferred VM) loads with none preferred; the next save keeps one. */
typedef struct {
	v3_rec_t v3;
	char node_id[32];   /* versions 4 and 5: up to 31 bytes */
} v4_rec_t;
typedef struct {
	uint32_t magic, seq;
	uint16_t len, version;
	v4_rec_t rec;
	uint32_t crc;
} v4_flash_t;

static void test_v4(void)
{
	mgw_store_t st;
	mgw_rec_t out;
	static v4_flash_t o;
	erased();
	memset(&o, 0, sizeof(o));
	o.magic = MGW_MAGIC;
	o.seq = 21;
	o.len = sizeof(o);
	o.version = 4;
	o.rec.v3.v2.v1.flags = MGW_F_NETWORK;
	strcpy(o.rec.v3.v2.v1.ssid, "home");
	strcpy(o.rec.v3.v2.v1.pass, "pass-of-home");
	o.rec.v3.auth[0] = MGW_AUTH_PSK;
	strcpy(o.rec.node_id, "gadget-9f5383");
	o.crc = mgw_crc32(&o, offsetof(v4_flash_t, crc));
	memcpy(flash[1], &o, sizeof(o));
	memset(flash[1] + sizeof(o), 'x', 80);   /* whatever follows a shorter copy isn't read as its preferred VM */
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.node_id, "gadget-9f5383") && !out.preferred_vm[0] &&
	      mgw_known_auth(&out, 0) == MGW_AUTH_PSK && st.cur == 1);
	memset(o.rec.node_id, 'g', sizeof(o.rec.node_id));   /* a node id that isn't terminated */
	o.crc = mgw_crc32(&o, offsetof(v4_flash_t, crc));
	memcpy(flash[1], &o, sizeof(o));
	CHECK(mgw_store_load(&st, &ops, &out) == 1);
	strcpy(o.rec.node_id, "gadget-9f5383");
	o.crc = mgw_crc32(&o, offsetof(v4_flash_t, crc));
	memcpy(flash[1], &o, sizeof(o));
	(void)mgw_store_load(&st, &ops, &out);
	strcpy(out.preferred_vm, "vm-abc_123");
	CHECK(mgw_store_save(&st, &out) == 0 && mgw_store_load(&st, &ops, &out) == 0 &&
	      !strcmp(out.preferred_vm, "vm-abc_123") &&
	      !strcmp(out.node_id, "gadget-9f5383") && st.seq == 22);
	/* a copy of the current version whose preferred VM isn't terminated doesn't load */
	mgw_flash_t v6;
	memcpy(&v6, flash[st.cur], sizeof(v6));
	memset(v6.rec.preferred_vm, 'v', sizeof(v6.rec.preferred_vm));
	v6.crc = mgw_crc32(&v6, offsetof(mgw_flash_t, crc));
	memcpy(flash[st.cur], &v6, sizeof(v6));
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && st.seq == 21 &&
	      !out.preferred_vm[0]);   /* the version 4 copy again */
	printf("record version 4 (no preferred VM) loads, saves as version 8 with one: ok\n");
}

/* A version 5 copy (a node id of up to 31 bytes, then the preferred VM) loads with both; versions 6 and later keep a
 * node id of 32 bytes, the longest a set names. */
typedef struct {
	v4_rec_t v4;
	char preferred_vm[MGW_VM_ID_MAX + 1];
} v5_rec_t;
typedef struct {
	uint32_t magic, seq;
	uint16_t len, version;
	v5_rec_t rec;
	uint32_t crc;
} v5_flash_t;

static void test_v5(void)
{
	mgw_store_t st;
	mgw_rec_t out;
	static v5_flash_t o;
	erased();
	memset(&o, 0, sizeof(o));
	o.magic = MGW_MAGIC;
	o.seq = 31;
	o.len = sizeof(o);
	o.version = 5;
	o.rec.v4.v3.v2.v1.flags = MGW_F_NETWORK;
	strcpy(o.rec.v4.v3.v2.v1.ssid, "home");
	strcpy(o.rec.v4.v3.v2.v1.pass, "pass-of-home");
	o.rec.v4.v3.auth[0] = MGW_AUTH_PSK;
	memset(o.rec.v4.node_id, 'n', 31);   /* the longest version 5 kept */
	strcpy(o.rec.preferred_vm, "vm-abc_123");
	o.crc = mgw_crc32(&o, offsetof(v5_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	memset(flash[0] + sizeof(o), 'x', 80);   /* whatever follows a shorter copy isn't read */
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && strlen(out.node_id) == 31 && out.node_id[0] == 'n' &&
	      !strcmp(out.preferred_vm, "vm-abc_123") && mgw_known_auth(&out, 0) == MGW_AUTH_PSK);
	memset(o.rec.preferred_vm, 'v', sizeof(o.rec.preferred_vm));   /* a preferred VM that isn't terminated */
	o.crc = mgw_crc32(&o, offsetof(v5_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	CHECK(mgw_store_load(&st, &ops, &out) == 1);
	strcpy(o.rec.preferred_vm, "vm-abc_123");
	o.crc = mgw_crc32(&o, offsetof(v5_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	(void)mgw_store_load(&st, &ops, &out);
	memset(out.node_id, 'm', MGW_NODE_MAX);   /* a 32-byte id: kept whole */
	out.node_id[MGW_NODE_MAX] = 0;
	CHECK(mgw_store_save(&st, &out) == 0 && mgw_store_load(&st, &ops, &out) == 0 && strlen(out.node_id) == 32 &&
	      !strcmp(out.preferred_vm, "vm-abc_123") && st.seq == 32);
	printf("record version 5 loads, saves as version 8 with a 32-byte node id: ok\n");
}

/* Version 6: version 8's record up to trial. */
typedef struct {
	uint32_t magic;
	uint32_t seq;
	uint16_t len;
	uint16_t version;
	uint8_t rec[offsetof(mgw_rec_t, trial)];
	uint32_t crc;
} v6_flash_t;

static void test_v6(void)
{
	mgw_store_t st;
	mgw_rec_t out, r = rec("home", "h");
	static v6_flash_t o;
	erased();
	memset(&o, 0, sizeof(o));
	o.magic = MGW_MAGIC;
	o.seq = 41;
	o.len = sizeof(o);
	o.version = 6;
	r.auth[0] = MGW_AUTH_SAE;
	snprintf(r.node_id, sizeof(r.node_id), "gadget-9f5383");
	memcpy(o.rec, &r, sizeof(o.rec));
	o.crc = mgw_crc32(&o, offsetof(v6_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	memset(flash[0] + sizeof(o), 'x', 200);   /* whatever follows a shorter copy isn't read: no trial */
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && !strcmp(out.ssid, "home") &&
	      mgw_known_auth(&out, 0) == MGW_AUTH_SAE &&
	      !strcmp(out.node_id, "gadget-9f5383") && !out.trial && !out.trial_ssid[0] && !out.before_n);
	CHECK(mgw_store_save(&st, &out) == 0 && mgw_store_load(&st, &ops, &out) == 0 && st.seq == 42 && !out.trial);
	printf("record version 6 loads (no trial), saves as version 8: ok\n");
}

/* Version 7: version 8's record up to trial_owed. */
typedef struct {
	uint32_t magic;
	uint32_t seq;
	uint16_t len;
	uint16_t version;
	uint8_t rec[offsetof(mgw_rec_t, trial_owed)];
	uint32_t crc;
} v7_flash_t;

static void test_v7(void)
{
	mgw_store_t st;
	mgw_rec_t out, r = rec("home", "h"), old = rec(NULL, "h");
	static v7_flash_t o;
	CHECK(mgw_known_remember(&old, "office", "pass-of-office", 0, MGW_AUTH_PSK));
	CHECK(mgw_known_remember(&r, "office", "pass-of-office", 0, MGW_AUTH_PSK) &&
	      mgw_known_remember(&r, "new", "pass-of-new", 0, MGW_AUTH_PSK) && mgw_trial_begin(&r, &old));
	erased();
	memset(&o, 0, sizeof(o));
	o.magic = MGW_MAGIC;
	o.seq = 51;
	o.len = sizeof(o);
	o.version = 7;
	memcpy(o.rec, &r, sizeof(o.rec));
	o.crc = mgw_crc32(&o, offsetof(v7_flash_t, crc));
	memcpy(flash[0], &o, sizeof(o));
	memset(flash[0] + sizeof(o), 'x', 40);   /* past a shorter copy: not read, nothing owed */
	CHECK(mgw_store_load(&st, &ops, &out) == 0 && out.trial && !strcmp(out.trial_ssid, "new") &&
	      out.before_n == 1 &&
	      !out.trial_owed);
	CHECK(mgw_store_save(&st, &out) == 0 && mgw_store_load(&st, &ops, &out) == 0 && st.seq == 52 && out.trial);
	printf("record version 7 loads (a trial, nothing owed), saves as version 8: ok\n");
}

/* A re-setup's network on trial (protocols/README.md): kept once Muse answers, else what was saved before comes back
 * (2 minutes on it, or more than 5 joins); a first setup has nothing to go back to. */
static void test_trial(void)
{
	mgw_store_t st;
	mgw_rec_t old = rec(NULL, "h"), r, out;
	/* nothing saved before: no trial */
	r = old;
	CHECK(mgw_known_remember(&r, "new", "pass-of-new", 0, MGW_AUTH_PSK) && !mgw_trial_begin(&r, &old) && !r.trial);
	/* two networks saved before: the new one goes on trial against them */
	CHECK(mgw_known_remember(&old, "office", "pass-of-office", 1, MGW_AUTH_SAE) &&
	      mgw_known_remember(&old, "home", "pass-of-home", 0, MGW_AUTH_PSK));
	r = old;
	CHECK(mgw_known_remember(&r, "new", "pass-of-new", 0, MGW_AUTH_PSK) && mgw_trial_begin(&r, &old) && r.trial &&
	      r.trial_joins == 1 && !strcmp(r.trial_ssid, "new") && r.before_n == 2 &&
	      !strcmp(r.before[0].ssid, "home") &&
	      r.before_auth[1] == MGW_AUTH_SAE && r.before[1].hidden == 1);
	/* saved and loaded with it */
	erased();
	mgw_store_load(&st, &ops, &out);
	r.trial_joins = 4;
	CHECK(mgw_store_save(&st, &r) == 0 && mgw_store_load(&st, &ops, &out) == 0 && out.trial &&
	      out.trial_joins == 4 &&
	      !strcmp(out.trial_ssid, "new") && out.before_n == 2);
	/* due: 2 minutes on it, or the 6th join */
	CHECK(!mgw_trial_due(MGW_TRIAL_MS - 1, MGW_TRIAL_JOINS) && mgw_trial_due(MGW_TRIAL_MS, 1) &&
	      mgw_trial_due(0, 6));
	/* going back: the networks as they were, the endpoints the new setup's */
	mgw_rec_t back = r;
	snprintf(back.noise_host, sizeof(back.noise_host), "new-host");
	mgw_trial_revert(&back);
	CHECK(!back.trial && !back.before_n && mgw_known_count(&back) == 2 && !strcmp(back.ssid, "home") &&
	      !strcmp(back.pass, "pass-of-home") && mgw_known_auth(&back, 0) == MGW_AUTH_PSK &&
	      !strcmp(back.others[0].ssid, "office") && back.others[0].hidden == 1 &&
	      mgw_known_auth(&back, 1) == MGW_AUTH_SAE &&
	      mgw_known_find(&back, "new") < 0 && !strcmp(back.noise_host, "new-host"));
	/* another saved network forgotten during the trial: gone from what a revert puts back too */
	mgw_rec_t fg = r;
	CHECK(mgw_known_forget(&fg, "home") && fg.trial && fg.before_n == 1 && !strcmp(fg.before[0].ssid, "office") &&
	      fg.before_auth[0] == MGW_AUTH_SAE);
	mgw_trial_revert(&fg);
	CHECK(mgw_known_count(&fg) == 1 && !strcmp(fg.ssid, "office") && mgw_known_find(&fg, "home") < 0);
	/* kept: the trial over, its networks stay */
	mgw_rec_t kept = r;
	mgw_trial_keep(&kept);
	CHECK(!kept.trial && !kept.before_n && !kept.trial_ssid[0] && mgw_known_count(&kept) == 3 &&
	      !strcmp(kept.ssid, "new"));
	/* a second re-setup before the first was kept: what comes back is still what came before the first */
	mgw_rec_t again = r;
	CHECK(mgw_known_remember(&again, "newer", "pass-of-newer", 0, MGW_AUTH_PSK) && mgw_trial_begin(&again, &r) &&
	      !strcmp(again.trial_ssid, "newer") && again.trial_joins == 1 && again.before_n == 2 &&
	      !strcmp(again.before[0].ssid, "home"));
	mgw_trial_revert(&again);
	CHECK(mgw_known_count(&again) == 2 && !strcmp(again.ssid, "home") && mgw_known_find(&again, "new") < 0);
	/* the same network again: no new trial (the one on stays as it was) */
	mgw_rec_t same = kept;
	CHECK(mgw_known_remember(&same, "new", "pass-of-new", 0, MGW_AUTH_PSK) && !mgw_trial_begin(&same, &kept) &&
	      !same.trial);
	/* forgetting the network on trial ends it, nothing comes back; forgetting them all too */
	mgw_rec_t f = r;
	CHECK(mgw_known_forget(&f, "new") && !f.trial && mgw_known_count(&f) == 2);
	f = r;
	CHECK(mgw_known_forget(&f, "office") && f.trial);
	mgw_known_forget_all(&f);
	CHECK(!f.trial && !f.before_n && mgw_known_count(&f) == 0);
	/* an owed revert: saved and loaded with the trial; owed with no trial doesn't load */
	mgw_rec_t owed = r;
	owed.trial_owed = 1;
	CHECK(mgw_store_save(&st, &owed) == 0 && mgw_store_load(&st, &ops, &out) == 0 && out.trial && out.trial_owed);
	/* forgetting the network on trial doesn't end it while its revert is owed: that still comes */
	CHECK(mgw_known_forget(&out, "new") && out.trial && out.trial_owed);
	mgw_trial_revert(&out);
	CHECK(!out.trial && !out.trial_owed && mgw_known_count(&out) == 2 && !strcmp(out.ssid, "home"));
	owed.trial = 0;
	CHECK(mgw_store_save(&st, &owed) == 0 && mgw_store_load(&st, &ops, &out) == 0 && out.trial && out.trial_owed);
	/* a damaged trial in flash doesn't load: the copy before it does */
	r.before_n = MGW_KNOWN_MAX + 1;
	CHECK(mgw_store_save(&st, &r) == 0 && mgw_store_load(&st, &ops, &out) == 0 && st.seq == 2 && out.trial_owed);
	/* a setup's commit (mgw_setup_networks): a first setup over an earlier re-setup's undecided trial keeps its
	 * network, no trial left to drop it, nothing owed */
	bool began;
	mgw_rec_t s1 = r;
	s1.before_n = 2;
	CHECK(mgw_setup_networks(&s1, "fresh", "pass-of-fresh", 0, MGW_AUTH_PSK, false, &began) && !began &&
	      !s1.trial &&
	      !s1.trial_owed && !s1.before_n && !strcmp(s1.ssid, "fresh") && mgw_known_find(&s1, "new") == 1);
	/* ... and over an owed one: the revert first ("new" gone), then its network kept */
	s1 = r;
	s1.before_n = 2;
	s1.trial_owed = 1;
	CHECK(mgw_setup_networks(&s1, "fresh", "pass-of-fresh", 0, MGW_AUTH_PSK, false, &began) && !began &&
	      !s1.trial &&
	      !s1.trial_owed && !strcmp(s1.ssid, "fresh") && mgw_known_find(&s1, "new") < 0 &&
	      mgw_known_find(&s1, "home") == 1);
	/* a re-setup over an owed trial: the revert first, then on trial against the networks it brought back */
	s1 = r;
	s1.before_n = 2;
	s1.trial_owed = 1;
	CHECK(mgw_setup_networks(&s1, "fresh", "pass-of-fresh", 0, MGW_AUTH_PSK, true, &began) && began && s1.trial &&
	      !s1.trial_owed && !strcmp(s1.trial_ssid, "fresh") && s1.trial_joins == 1 && s1.before_n == 2 &&
	      mgw_known_find(&s1, "new") < 0);
	/* a re-setup over an undecided trial: against what came before the earlier one */
	s1 = r;
	s1.before_n = 2;
	CHECK(mgw_setup_networks(&s1, "fresh", "pass-of-fresh", 0, MGW_AUTH_PSK, true, &began) && began &&
	      !strcmp(s1.trial_ssid, "fresh") && s1.before_n == 2 && !strcmp(s1.before[0].ssid, "home") &&
	      mgw_known_find(&s1, "new") == 1);
	printf("a re-setup's trial (begins against what was saved, kept, back after 2 minutes or 6 joins, a second "
	       "setup, forgets, an owed revert, a first setup over a trial): ok\n");
}

/* Each network's kind: saved with it, kept through reordering, checked against its password. */
static void test_auth(void)
{
	mgw_rec_t r = rec(NULL, "h");
	CHECK(mgw_auth_from_name("open") == MGW_AUTH_OPEN && mgw_auth_from_name("owe") == MGW_AUTH_OWE &&
	      mgw_auth_from_name("psk") == MGW_AUTH_PSK && mgw_auth_from_name("sae") == MGW_AUTH_SAE &&
	      mgw_auth_from_name(NULL) == MGW_AUTH_UNKNOWN && mgw_auth_from_name("wep") == MGW_AUTH_UNSUPPORTED);
	CHECK(mgw_auth_fits(MGW_AUTH_OPEN, "") && !mgw_auth_fits(MGW_AUTH_OPEN, "password1") &&
	      mgw_auth_fits(MGW_AUTH_OWE, NULL) && mgw_auth_fits(MGW_AUTH_PSK, "password1") &&
	      !mgw_auth_fits(MGW_AUTH_SAE, "") &&
	      mgw_auth_fits(MGW_AUTH_UNKNOWN, "") && mgw_auth_fits(MGW_AUTH_UNKNOWN, "password1") &&
	      !mgw_auth_fits(MGW_AUTH_UNSUPPORTED, ""));
	/* a missing password never makes a secured network open */
	CHECK(!mgw_known_remember(&r, "home", "", 0, MGW_AUTH_PSK) && mgw_known_count(&r) == 0);
	CHECK(!mgw_known_remember(&r, "cafe", "password1", 0, MGW_AUTH_OWE) &&
	      !mgw_known_remember(&r, "x", "", 0, MGW_AUTH_UNSUPPORTED));
	CHECK(mgw_known_remember(&r, "home", "pass-of-home", 0, MGW_AUTH_SAE) &&
	      mgw_known_remember(&r, "cafe", "", 0, MGW_AUTH_OWE) &&
	      mgw_known_remember(&r, "office", "pass-of-office", 0, -1));
	CHECK(mgw_known_auth(&r, 0) == MGW_AUTH_UNKNOWN && mgw_known_auth(&r, 1) == MGW_AUTH_OWE &&
	      mgw_known_auth(&r, 2) == MGW_AUTH_SAE && mgw_known_auth(&r, 3) == MGW_AUTH_UNKNOWN);
	/* moved up with -1: its kind kept; a new password must still fit it */
	CHECK(mgw_known_remember(&r, "home", "new-pass-1", 0, -1) && mgw_known_auth(&r, 0) == MGW_AUTH_SAE &&
	      mgw_known_auth(&r, 2) == MGW_AUTH_OWE);
	CHECK(!mgw_known_remember(&r, "home", "", 0, -1) && mgw_known_auth(&r, 0) == MGW_AUTH_SAE);
	CHECK(mgw_known_forget(&r, "office") && mgw_known_auth(&r, 0) == MGW_AUTH_SAE &&
	      mgw_known_auth(&r, 1) == MGW_AUTH_OWE &&
	      mgw_known_count(&r) == 2);
	/* a password under 8 characters (or 64 that aren't hex): SAE takes it, up to 64; PSK and no kind don't */
	mgw_rec_t s = rec(NULL, "h");
	char p64[65];
	memset(p64, 'z', 64);
	p64[64] = 0;
	CHECK(mgw_pass_ok_for(MGW_AUTH_SAE, "abc123") && mgw_pass_ok_for(MGW_AUTH_SAE, p64) &&
	      !mgw_pass_ok_for(MGW_AUTH_SAE, "") && !mgw_pass_ok_for(MGW_AUTH_PSK, "abc123") &&
	      !mgw_pass_ok_for(MGW_AUTH_PSK, p64) && !mgw_pass_ok_for(MGW_AUTH_UNKNOWN, "abc123"));
	CHECK(mgw_known_remember(&s, "wpa3", "abc123", 0, MGW_AUTH_SAE) && mgw_known_auth(&s, 0) == MGW_AUTH_SAE &&
	      mgw_known_remember(&s, "wpa3", "xyz789", 0, -1) &&
	      !mgw_known_remember(&s, "wpa2", "abc123", 0, MGW_AUTH_PSK) && mgw_known_count(&s) == 1);
	printf("network kinds (names, the password fits, kept through moves and forgets): ok\n");
}

/* A scan for mgw_heard_scan(): names and kinds. */
typedef struct {
	char ssid[MGW_SSID_MAX + 1];
	uint8_t kind;
} scan_ap_t;
static scan_ap_t s_scan[80];

static bool scan_get(void *ctx, int i, const char **ssid, uint8_t *kind)
{
	(void)ctx;
	*ssid = s_scan[i].ssid;
	*kind = s_scan[i].kind;
	return true;
}

/* One scan of more names than the table holds, the target's access points first and last with 40 other names
 * between: what the scan heard of the target stays whole, so a WPA2 one heard first still counts. */
static void test_heard_scan(void)
{
	static mgw_heard_t h;
	const char *keep[] = {"home"};
	int n = 0;
	for (int last = 0; last < 2; last++) {
		memset(&h, 0, sizeof(h));
		n = 0;
		snprintf(s_scan[n].ssid, sizeof(s_scan[n].ssid), "home");
		s_scan[n++].kind = MGW_HEARD_PSK;
		for (int i = 0; i < 40; i++) {
			snprintf(s_scan[n].ssid, sizeof(s_scan[n].ssid), "n%d", i);
			s_scan[n++].kind = MGW_HEARD_OPEN;
		}
		snprintf(s_scan[n].ssid, sizeof(s_scan[n].ssid), "home");
		s_scan[n++].kind = last ? MGW_HEARD_SAE : MGW_HEARD_OPEN;   /* an open, or a WPA3, last */
		mgw_heard_scan(&h, scan_get, NULL, n, keep, 1);
		uint8_t k = mgw_heard_kinds(&h, "home");
		CHECK(k == (MGW_HEARD_PSK | (last ? MGW_HEARD_SAE : MGW_HEARD_OPEN)));
		/* so a passwordless, kindless setup is refused, a password is psk, and psk doesn't rise */
		CHECK(mgw_kind_for(MGW_AUTH_UNKNOWN, "", k) == MGW_KIND_SECURED &&
		      mgw_kind_for(MGW_AUTH_UNKNOWN, "password1", k) == MGW_AUTH_PSK &&
		      !mgw_rise_to_sae(MGW_AUTH_PSK, k));
	}
	/* the table holds the last names; a name not kept has its whole scan's kinds too */
	CHECK(mgw_heard_kinds(&h, "n39") == MGW_HEARD_OPEN && mgw_heard_kinds(&h, "n0") == 0);
	/* what was heard of a kept name before stays with it, even when this scan evicts its old entry first */
	memset(&h, 0, sizeof(h));
	mgw_heard_add(&h, "home", MGW_HEARD_PSK);
	n = 0;
	for (int i = 0; i < 40; i++) {
		snprintf(s_scan[n].ssid, sizeof(s_scan[n].ssid), "m%d", i);
		s_scan[n++].kind = MGW_HEARD_OPEN;
	}
	snprintf(s_scan[n].ssid, sizeof(s_scan[n].ssid), "home");
	s_scan[n++].kind = MGW_HEARD_OPEN;
	mgw_heard_scan(&h, scan_get, NULL, n, keep, 1);
	CHECK(mgw_heard_kinds(&h, "home") == (MGW_HEARD_PSK | MGW_HEARD_OPEN));
	/* without keeping it (the old way, one access point at a time), the earlier WPA2 evidence is gone */
	memset(&h, 0, sizeof(h));
	mgw_heard_add(&h, "home", MGW_HEARD_PSK);
	for (int i = 0; i < n; i++) {
		mgw_heard_add(&h, s_scan[i].ssid, s_scan[i].kind);
	}
	CHECK(mgw_heard_kinds(&h, "home") == MGW_HEARD_OPEN);
	/* the setup list: a listed name is secure when any of the scan's access points under it asks for a password,
	 * also one past the list's copy (the 70th), or the history says so */
	memset(&h, 0, sizeof(h));
	n = 0;
	snprintf(s_scan[n].ssid, sizeof(s_scan[n].ssid), "cafe");
	s_scan[n++].kind = MGW_HEARD_OPEN;
	for (int i = 0; i < 68; i++) {
		snprintf(s_scan[n].ssid, sizeof(s_scan[n].ssid), "x%d", i);
		s_scan[n++].kind = MGW_HEARD_OPEN;
	}
	snprintf(s_scan[n].ssid, sizeof(s_scan[n].ssid), "cafe");
	s_scan[n++].kind = MGW_HEARD_PSK;
	mgw_heard_add(&h, "owe", MGW_HEARD_OWE);
	mgw_heard_add(&h, "old", MGW_HEARD_SAE);
	mgw_ap_t listed[3] = {{"cafe", -40, false}, {"owe", -50, false}, {"old", -60, false}};
	mgw_scan_secure(listed, 3, &h, scan_get, NULL, n);
	CHECK(listed[0].secure && !listed[1].secure && listed[2].secure);
	printf("one scan of more names than the table holds keeps a kept name's evidence whole; the setup list's "
	       "secure "
	       "flags from the whole scan and the history: ok\n");
}

/* A network with no kind (protocols/README.md): a password means WPA2 or better, never open, whatever open lookalike
 * is in range; WPA3 only on the scans' word; a passwordless join only where the scans heard nothing but open. */
static void test_kind(void)
{
	static mgw_heard_t h;
	char name[16];
	/* the join's floor: a password with no kind is PSK, none stays open */
	CHECK(mgw_auth_floor(MGW_AUTH_UNKNOWN, "password1") == MGW_AUTH_PSK && mgw_auth_floor(MGW_AUTH_UNKNOWN, "") ==
	      MGW_AUTH_UNKNOWN && mgw_auth_floor(MGW_AUTH_UNKNOWN, NULL) == MGW_AUTH_UNKNOWN &&
	      mgw_auth_floor(MGW_AUTH_SAE, "password1") == MGW_AUTH_SAE &&
	      mgw_auth_floor(MGW_AUTH_OPEN, "") == MGW_AUTH_OPEN);
	/* what scans heard, merged by name across scans; hidden names left out */
	memset(&h, 0, sizeof(h));
	mgw_heard_add(&h, "home", MGW_HEARD_PSK);
	mgw_heard_add(&h, "home", MGW_HEARD_OPEN);   /* an open lookalike under the same name */
	mgw_heard_add(&h, "wpa3", MGW_HEARD_SAE);
	mgw_heard_add(&h, "cafe", MGW_HEARD_OPEN);
	mgw_heard_add(&h, "", MGW_HEARD_OPEN);
	CHECK(mgw_heard_kinds(&h, "home") == (MGW_HEARD_PSK | MGW_HEARD_OPEN) &&
	      mgw_heard_kinds(&h, "wpa3") == MGW_HEARD_SAE &&
	      mgw_heard_kinds(&h, "nope") == 0 && mgw_heard_kinds(&h, "") == 0);
	CHECK(mgw_heard_sae_only(MGW_HEARD_SAE) && mgw_heard_sae_only(MGW_HEARD_SAE | MGW_HEARD_OPEN) &&
	      !mgw_heard_sae_only(MGW_HEARD_SAE | MGW_HEARD_PSK) && !mgw_heard_sae_only(MGW_HEARD_OPEN) &&
	      !mgw_heard_sae_only(0));
	/* a password and no kind: PSK beside an open lookalike, PSK with only the lookalike heard, PSK unheard */
	CHECK(mgw_kind_for(MGW_AUTH_UNKNOWN, "password1", mgw_heard_kinds(&h, "home")) == MGW_AUTH_PSK);
	CHECK(mgw_kind_for(MGW_AUTH_UNKNOWN, "password1", MGW_HEARD_OPEN) == MGW_AUTH_PSK);
	CHECK(mgw_kind_for(MGW_AUTH_UNKNOWN, "password1", 0) == MGW_AUTH_PSK);
	/* SAE where every access point asking for a password speaks WPA3 alone (an open one beside it changes nothing),
	 * not where a WPA2 one was heard too */
	CHECK(mgw_kind_for(MGW_AUTH_UNKNOWN, "password1", MGW_HEARD_SAE) == MGW_AUTH_SAE &&
	      mgw_kind_for(MGW_AUTH_UNKNOWN, "password1", MGW_HEARD_SAE | MGW_HEARD_OPEN) == MGW_AUTH_SAE &&
	      mgw_kind_for(MGW_AUTH_UNKNOWN, "password1", MGW_HEARD_SAE | MGW_HEARD_PSK) == MGW_AUTH_PSK);
	/* the saved kind stays: SAE whatever the scans heard, PSK even when they heard WPA3 alone; one saved open or
	 * OWE given a password is secured now */
	CHECK(mgw_kind_for(MGW_AUTH_SAE, "password1", MGW_HEARD_PSK | MGW_HEARD_OPEN) == MGW_AUTH_SAE &&
	      mgw_kind_for(MGW_AUTH_PSK, "password1", MGW_HEARD_SAE) == MGW_AUTH_PSK &&
	      mgw_kind_for(MGW_AUTH_OPEN, "password1", MGW_HEARD_OPEN) == MGW_AUTH_PSK);
	/* no password: open only where nothing but open was heard and it isn't saved as secured; OWE stays OWE */
	CHECK(mgw_kind_for(MGW_AUTH_UNKNOWN, "", MGW_HEARD_OPEN) == MGW_AUTH_OPEN &&
	      mgw_kind_for(MGW_AUTH_OPEN, "", MGW_HEARD_OPEN) == MGW_AUTH_OPEN);
	CHECK(mgw_kind_for(MGW_AUTH_UNKNOWN, "", MGW_HEARD_OPEN | MGW_HEARD_PSK) == MGW_KIND_SECURED &&
	      mgw_kind_for(MGW_AUTH_UNKNOWN, "", MGW_HEARD_SAE) == MGW_KIND_SECURED &&
	      mgw_kind_for(MGW_AUTH_UNKNOWN, "", MGW_HEARD_OWE) == MGW_KIND_SECURED &&
	      mgw_kind_for(MGW_AUTH_OPEN, "", MGW_HEARD_PSK) == MGW_KIND_SECURED);
	CHECK(mgw_kind_for(MGW_AUTH_PSK, "", MGW_HEARD_OPEN) == MGW_KIND_SECURED &&
	      mgw_kind_for(MGW_AUTH_SAE, NULL, MGW_HEARD_OPEN) == MGW_KIND_SECURED);
	CHECK(mgw_kind_for(MGW_AUTH_UNKNOWN, "", 0) == MGW_KIND_NOT_HEARD &&
	      mgw_kind_for(MGW_AUTH_OWE, "", MGW_HEARD_OPEN) ==
	      MGW_AUTH_OWE);
	/* a network saved without a kind (a version 1 record, a console join): its password asks for WPA2 or better, so
	 * a
	 * passwordless, kindless setup for it isn't open, even with an open lookalike heard; one saved without a
	 * password
	 * may be; one not saved asks nothing */
	mgw_rec_t old = rec("home", "h");
	CHECK(mgw_known_auth(&old, 0) == MGW_AUTH_UNKNOWN && mgw_known_kind(&old, "home") == MGW_AUTH_PSK &&
	      mgw_kind_for(mgw_known_kind(&old, "home"), "", MGW_HEARD_OPEN) == MGW_KIND_SECURED &&
	      mgw_kind_for(mgw_known_kind(&old, "home"), "password1", MGW_HEARD_SAE) == MGW_AUTH_PSK);
	CHECK(mgw_known_remember(&old, "cafe", "", 0, -1) && mgw_known_kind(&old, "cafe") == MGW_AUTH_UNKNOWN &&
	      mgw_kind_for(mgw_known_kind(&old, "cafe"), "", MGW_HEARD_OPEN) == MGW_AUTH_OPEN &&
	      mgw_known_kind(&old, "nope") == MGW_AUTH_UNKNOWN);
	/* the table keeps the most recent names: "home", used again, outlasts the rest */
	for (int i = 0; i < MGW_HEARD_MAX; i++) {
		snprintf(name, sizeof(name), "n%d", i);
		mgw_heard_add(&h, name, MGW_HEARD_OPEN);
		if (i == MGW_HEARD_MAX / 2) {
			mgw_heard_add(&h, "home", MGW_HEARD_PSK);
		}
	}
	CHECK(mgw_heard_kinds(&h, "home") == (MGW_HEARD_PSK | MGW_HEARD_OPEN) && mgw_heard_kinds(&h, "wpa3") == 0 &&
	      mgw_heard_kinds(&h, "n0") == 0 && mgw_heard_kinds(&h, "n31") == MGW_HEARD_OPEN);
	/* psk rises to sae only on the scans' word that every access point asking for a password speaks WPA3 alone */
	CHECK(mgw_rise_to_sae(MGW_AUTH_PSK, MGW_HEARD_SAE) &&
	      mgw_rise_to_sae(MGW_AUTH_PSK, MGW_HEARD_SAE | MGW_HEARD_OPEN) &&
	      !mgw_rise_to_sae(MGW_AUTH_PSK, MGW_HEARD_SAE | MGW_HEARD_PSK) && !mgw_rise_to_sae(MGW_AUTH_PSK, 0) &&
	      !mgw_rise_to_sae(MGW_AUTH_SAE, MGW_HEARD_SAE) && !mgw_rise_to_sae(MGW_AUTH_OPEN, MGW_HEARD_SAE) &&
	      mgw_rise_to_sae(mgw_auth_floor(MGW_AUTH_UNKNOWN, "password1"), MGW_HEARD_SAE));
	/* the setup's list: a name is secure when any access point under it asks for a password, open lookalike or not
	 * */
	mgw_ap_t aps[4] = {{"home", -40, false}, {"home", -70, true}, {"cafe", -60, false}, {"", -20, true}};
	CHECK(mgw_scan_tidy(aps, 4) == 2 && !strcmp(aps[0].ssid, "home") && aps[0].rssi == -40 && aps[0].secure &&
	      !strcmp(aps[1].ssid, "cafe") && !aps[1].secure);
	printf("network kinds without one (a password is WPA2 or better beside an open lookalike, WPA3 on the scans' "
	       "word, "
	       "open only as heard, saved kinds kept, listed secure as heard): ok\n");
}

/* The saved networks: most recently joined first, eight at most, the best RSSI join's choice. */
static void test_known(void)
{
	mgw_rec_t r = rec(NULL, "h");
	mgw_net_t net;
	char name[16];
	CHECK(mgw_known_count(&r) == 0 && mgw_known_best(&r, NULL, 0, NULL) == -1);
	CHECK(mgw_known_remember(&r, "home", "pass-of-home", 0, -1) && mgw_known_count(&r) == 1 &&
	      !strcmp(r.ssid, "home"));
	r.channel = 6;
	r.bssid[0] = 0xAA;
	CHECK(mgw_known_remember(&r, "home", "new-pass-1", -1, -1) && mgw_known_count(&r) == 1 &&
	      !strcmp(r.pass, "new-pass-1") &&
	      r.channel == 6);   /* the same first: the hint stays */
	CHECK(mgw_known_remember(&r, "office", "pass-of-office", 1, -1) && mgw_known_count(&r) == 2 &&
	      !strcmp(r.ssid, "office") &&
	      r.hidden == 1 && r.channel == 0 && r.bssid[0] == 0 && !strcmp(r.others[0].ssid, "home") &&
	      !strcmp(r.others[0].pass, "new-pass-1"));
	CHECK(mgw_known_remember(&r, "home", "new-pass-1", -1, -1) && !strcmp(r.ssid, "home") && r.hidden == 0 &&
	      !strcmp(r.others[0].ssid, "office") && r.others[0].hidden == 1);   /* moved up, hidden kept */
	CHECK(!mgw_known_remember(&r, "", "x", 0, -1) && !mgw_known_remember(&r, "bad", "short", 0, -1) &&
	      mgw_known_count(&r) == 2);
	for (int i = 0; i < 9; i++) {
		snprintf(name, sizeof(name), "net%d", i);
		CHECK(mgw_known_remember(&r, name, "", 0, -1));
	}
	CHECK(mgw_known_count(&r) == MGW_KNOWN_MAX && !strcmp(r.ssid, "net8") && mgw_known_find(&r, "home") < 0 &&
	      mgw_known_find(&r, "net1") == 7 && mgw_known_find(&r, "net0") < 0);   /* the oldest dropped */
	CHECK(mgw_known_forget(&r, "net8") && !strcmp(r.ssid, "net7") && mgw_known_count(&r) == 7);
	CHECK(mgw_known_forget(&r, "net4") && mgw_known_count(&r) == 6 && mgw_known_find(&r, "net3") == 3);
	CHECK(!mgw_known_forget(&r, "nope"));
	CHECK(mgw_known_get(&r, 5, &net) && !strcmp(net.ssid, "net1") && !mgw_known_get(&r, 6, &net));
	/* the join's choice: the strongest saved network the scan shows, not yet tried */
	mgw_ap_t aps[4] = {{"stranger", -30, true}, {"net2", -70, true}, {"net6", -50, true}, {"net1", -60, true}};
	bool tried[MGW_KNOWN_MAX] = {0};
	int k = mgw_known_best(&r, aps, 4, tried);
	CHECK(k == mgw_known_find(&r, "net6"));
	tried[k] = true;
	k = mgw_known_best(&r, aps, 4, tried);
	CHECK(k == mgw_known_find(&r, "net1"));
	tried[k] = true;
	tried[mgw_known_find(&r, "net2")] = true;
	CHECK(mgw_known_best(&r, aps, 4, tried) == -1);
	/* hidden ones by name */
	CHECK(mgw_known_next_hidden(&r, tried) == -1);
	CHECK(mgw_known_remember(&r, "attic", "pass-of-attic", 1, -1) && mgw_known_remember(&r, "net7", "", -1, -1));
	memset(tried, 0, sizeof(tried));
	CHECK(mgw_known_next_hidden(&r, tried) == mgw_known_find(&r, "attic"));
	mgw_known_forget_all(&r);
	CHECK(mgw_known_count(&r) == 0 && !(r.flags & MGW_F_NETWORK) && !strcmp(r.noise_host, "h") && !r.ssid[0]);
	printf("saved networks (first = most recent, 8 at most, forget, the best RSSI choice, hidden by name): ok\n");
}

/* A re-setup's trial at run time (mgw_trial_rt_*): what the Wi-Fi task calls at each link, drop, tick and answer. */
static void test_trial_rt(void)
{
	mgw_trial_rt_t t;
	/* a link up at an even tick, and at 0, decided in the same tick: nothing yet (the start is never in the future)
	 * */
	const uint32_t starts[] = {1000, 1001, 0, UINT32_MAX - 5};
	for (int s = 0; s < 4; s++) {
		uint32_t at = starts[s];
		memset(&t, 0, sizeof(t));
		mgw_trial_rt_link(&t, 7, true, at);
		CHECK(t.up && mgw_trial_rt_on_ms(&t, at) == 0 &&
		      mgw_trial_rt_decide(&t, at, 1, false, 0) == MGW_TRIAL_NONE);
		CHECK(mgw_trial_rt_decide(&t, at + MGW_TRIAL_MS - 1, 1, false, 0) == MGW_TRIAL_NONE &&
		      mgw_trial_rt_decide(&t, at + MGW_TRIAL_MS, 1, false, 0) == MGW_TRIAL_REVERT);
	}
	/* time adds up over links and only while on it */
	memset(&t, 0, sizeof(t));
	mgw_trial_rt_link(&t, 1, true, 10000);
	mgw_trial_rt_down(&t, 70000);              /* 60 s on it */
	mgw_trial_rt_link(&t, 2, false, 80000);    /* another network */
	mgw_trial_rt_link(&t, 3, true, 500000);    /* back on it */
	CHECK(mgw_trial_rt_on_ms(&t, 559999) == 119999 &&
	      mgw_trial_rt_decide(&t, 559999, 2, false, 0) == MGW_TRIAL_NONE &&
	      mgw_trial_rt_decide(&t, 560000, 2, false, 0) == MGW_TRIAL_REVERT);
	/* the 6th join, at once; an answer over a link to it keeps it, also one from before a drop; another link's not
	 * */
	memset(&t, 0, sizeof(t));
	mgw_trial_rt_link(&t, 4, true, 1000);
	CHECK(mgw_trial_rt_decide(&t, 1000, 6, false, 0) == MGW_TRIAL_REVERT &&
	      mgw_trial_rt_decide(&t, 1000, 5, false, 0) == MGW_TRIAL_NONE);
	mgw_trial_rt_link(&t, 5, false, 2000);
	CHECK(mgw_trial_rt_decide(&t, 3000, 1, false, 9) == MGW_TRIAL_NONE &&
	      mgw_trial_rt_decide(&t, 3000, 1, false, 5) == MGW_TRIAL_NONE &&
	      mgw_trial_rt_decide(&t, 3000, 1, false, 4) == MGW_TRIAL_KEEP);
	/* a keep whose save failed at 1:59 stays a keep: no expiry reverts it at 2:00, it is tried again at 2:59 */
	memset(&t, 0, sizeof(t));
	mgw_trial_rt_link(&t, 8, true, 0);
	CHECK(mgw_trial_rt_decide(&t, 119000, 1, false, 8) == MGW_TRIAL_KEEP);
	mgw_trial_rt_done(&t, MGW_TRIAL_KEEP, false, 119000);
	CHECK(t.pending && mgw_trial_rt_decide(&t, 120000, 1, false, 0) == MGW_TRIAL_NONE &&
	      mgw_trial_rt_decide(&t, 178999, 9, false, 0) == MGW_TRIAL_NONE &&
	      mgw_trial_rt_decide(&t, 179000, 1, false, 0) == MGW_TRIAL_KEEP);
	/* a revert whose save failed: tried again once a minute, not every round, and no answer keeps it */
	memset(&t, 0, sizeof(t));
	mgw_trial_rt_link(&t, 9, true, 0);
	CHECK(mgw_trial_rt_decide(&t, 120000, 1, false, 0) == MGW_TRIAL_REVERT);
	mgw_trial_rt_done(&t, MGW_TRIAL_REVERT, false, 120000);
	int tries = 0;
	for (uint32_t now = 120000; now < 120000 + 3 * MGW_TRIAL_RETRY_MS; now += 1000) {
		int d = mgw_trial_rt_decide(&t, now, 1, false, 9);
		CHECK(d != MGW_TRIAL_KEEP);
		if (d == MGW_TRIAL_REVERT) {
			tries++;
			mgw_trial_rt_done(&t, d, false, now);
		}
	}
	CHECK(tries == 2);
	/* trials apart: a re-setup saves trial 2 while trial 1's answer is still on its way: that answer, and trial 1's
	 * pending decision, never decide trial 2 */
	mgw_trial_rt_t prev;
	memset(&t, 0, sizeof(t));
	memset(&prev, 0, sizeof(prev));
	mgw_trial_rt_sync(&t, &prev, 1, 0);
	mgw_trial_rt_link(&t, 11, true, 0);
	CHECK(mgw_trial_rt_decide(&t, 100000, 1, false, 0) == MGW_TRIAL_NONE);   /* 100 s used of trial 1's budget */
	mgw_trial_rt_done(&t, MGW_TRIAL_KEEP, false, 100000);            /* and a keep pending */
	mgw_trial_rt_sync(&t, &prev, 2, 100000);                          /* trial 2 saved */
	CHECK(t.gen == 2 && !t.pending && mgw_trial_rt_decide(&t, 100000, 1, false, 11) == MGW_TRIAL_NONE &&
	      mgw_trial_rt_decide(&t, 200000, 1, false, 0) == MGW_TRIAL_NONE);
	mgw_trial_rt_link(&t, 12, true, 200000);
	/* that re-setup taken back: trial 1 again, with its own budget and pending keep, not trial 2's link */
	mgw_trial_rt_sync(&t, &prev, 1, 210000);
	CHECK(t.gen == 1 && t.pending && t.pending_keep && mgw_trial_rt_on_ms(&t, 210000) == 100000 &&
	      mgw_trial_rt_decide(&t, 160000, 1, false, 12) == MGW_TRIAL_KEEP);
	mgw_trial_rt_done(&t, MGW_TRIAL_KEEP, false, 160000);
	/* pending again: trial 2's link counts nothing */
	CHECK(mgw_trial_rt_decide(&t, 170000, 1, false, 12) == MGW_TRIAL_NONE);
	/* a trial over (the record holds none): reset */
	mgw_trial_rt_sync(&t, &prev, 0, 300000);
	CHECK(t.gen == 0 && !t.pending && !t.links[0]);
	/* an owed revert: at once, and no answer over its link keeps it; a pending keep turns to the revert */
	memset(&t, 0, sizeof(t));
	mgw_trial_rt_link(&t, 13, true, 0);
	CHECK(mgw_trial_rt_decide(&t, 0, 1, true, 13) == MGW_TRIAL_REVERT);
	mgw_trial_rt_done(&t, MGW_TRIAL_KEEP, false, 0);
	CHECK(mgw_trial_rt_decide(&t, 1000, 1, true, 13) == MGW_TRIAL_NONE &&
	      mgw_trial_rt_decide(&t, MGW_TRIAL_RETRY_MS, 1, true, 13) == MGW_TRIAL_REVERT);
	/* a power cut mid-revert: the owed mark is in flash, the networks aren't back yet; after the boot, a Muse
	 * answer
	 * over the trial network's first link doesn't keep it: the revert comes first */
	{
		mgw_store_t st;
		mgw_rec_t r = rec("home", "h"), old = rec("home", "h"), out;
		erased();
		(void)mgw_store_load(&st, &ops, &out);
		CHECK(mgw_known_remember(&r, "new", "pass-of-new", 0, MGW_AUTH_PSK) && mgw_trial_begin(&r, &old) &&
		      mgw_store_save(&st, &r) == 0);
		r.trial_owed = 1;   /* the revert's first save; its second, the networks back, cut off */
		CHECK(mgw_store_save(&st, &r) == 0);
		mgw_trial_rt_t boot, bprev;
		memset(&boot, 0, sizeof(boot));
		memset(&bprev, 0, sizeof(bprev));
		CHECK(mgw_store_load(&st, &ops, &out) == 0 && out.trial && out.trial_owed);
		mgw_trial_rt_sync(&boot, &bprev, 1, 500);
		mgw_trial_rt_link(&boot, 2, true, 500);
		CHECK(mgw_trial_rt_decide(&boot, 600, out.trial_joins, out.trial_owed, 2) == MGW_TRIAL_REVERT);
		mgw_trial_revert(&out);
		CHECK(mgw_store_save(&st, &out) == 0 && mgw_store_load(&st, &ops, &out) == 0 && !out.trial &&
		      !out.trial_owed && !strcmp(out.ssid, "home") && mgw_known_find(&out, "new") < 0);
	}
	/* a decision saved: everything reset */
	mgw_trial_rt_done(&t, MGW_TRIAL_KEEP, true, 3000);
	CHECK(!t.up && !t.on_ms && !t.links[0] && !t.pending);
	/* a keep earned while a setup join ran: its links matched; applied as a keep, unless its revert is owed or a
	 * decision is pending (a revert stands; a keep comes at its deadline) */
	mgw_trial_rt_link(&t, 7, true, 4000);
	CHECK(mgw_trial_rt_has_link(&t, 7) && !mgw_trial_rt_has_link(&t, 8) && !mgw_trial_rt_has_link(&t, 0));
	CHECK(mgw_trial_rt_earned(&t, 5000, false) == MGW_TRIAL_KEEP &&
	      mgw_trial_rt_earned(&t, 5000, true) == MGW_TRIAL_REVERT);
	mgw_trial_rt_done(&t, MGW_TRIAL_REVERT, false, 5000);   /* a revert pending until 65000 */
	CHECK(mgw_trial_rt_earned(&t, 6000, false) == MGW_TRIAL_NONE &&
	      mgw_trial_rt_earned(&t, 65000, false) == MGW_TRIAL_REVERT);
	mgw_trial_rt_done(&t, MGW_TRIAL_REVERT, true, 65000);
	printf("a trial at run time (a start at an even tick or 0 never in the future, time summed over links, 6th "
	       "join, answers over its links, a keep earned during a setup join, a failed decision held until its "
	       "deadline, trials kept apart, an owed revert across a power cut): ok\n");
}

int main(void)
{
	test_store();
	test_unreadable();
	test_power_cuts();
	test_seq_wrap();
	test_v1();
	test_v2();
	test_v3();
	test_v4();
	test_v5();
	test_v6();
	test_v7();
	test_auth();
	test_kind();
	test_heard_scan();
	test_known();
	test_trial();
	test_trial_rt();
	if (failures) {
		fprintf(stderr, "%d checks failed\n", failures);
		return 1;
	}
	printf("record store, saved networks: ok\n");
	return 0;
}
