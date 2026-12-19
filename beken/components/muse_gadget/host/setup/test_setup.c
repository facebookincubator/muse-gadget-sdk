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
 * test_setup: mg_bk_setup.c's flash records on a host flash that fails on demand. A setup commit's Wi-Fi record and
 * token set agree after every failure, at once or from the next boot's journal, which nothing writes over before a
 * boot settles it; a set whose records may not agree proves nothing meanwhile, across a boot that can't settle it; a
 * Forget whose erase fails still forgets (zeros over both slots), or says so and leaves the set proving nothing with its
 * node id kept; the owner's settings and card follow the set that stands (an owner record compared at boot and after
 * every change of the set: a setup, the first one included, a re-setup, an unpair, a reset), whatever step a restart
 * cut; the S1 reset and the app's clear wipe the networks, an open journal's copies and a record that didn't load
 * included, so no boot puts them back; a key press confirms a prompt only while the eyes show it, through the real
 * eyes (aitoy_ui.c, eyes/eyes_host.c) and the keys' debouncer. The file under test is included whole (its
 * records are static); the Link setup core and its store are the real ones. V=1 shows the log.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../mg_bk_setup.c"
#include "aitoy_keys.h"
#include "aitoy_ui.h"
#include "eyes/eyes_host.h"
#include "mgls_util.h"

static int fails, checks;
#define CHECK(c, what)                                                     \
	do {                                                               \
		checks++;                                                  \
		if (!(c)) {                                                \
			fails++;                                           \
			printf("FAIL %s:%d: %s\n", __func__, __LINE__, what); \
		}                                                          \
	} while (0)

void host_log(const char *fmt, ...)
{
	if (getenv("V")) {
		va_list ap;
		va_start(ap, fmt);
		vprintf(fmt, ap);
		va_end(ap);
	}
}

/* ---- usr_config on the host, NOR flash: 15 sectors, an erase of a sector fails after `skip` good ones, `n` times, as
 * do its reads (read_fault); its reads fail while its bit is in read_fail, its writes while it's in write_fail; a write
 * only clears bits ---- */
#define BASE 0x100000u
#define SECTOR 4096u
static uint8_t flash[15 * SECTOR];
static struct {
	int skip, n;
} erase_fault[15], read_fault[15], erase_silent[15], write_fault[15];   /* erase_silent: reports success, erases
									   nothing (the pinned SDK checks nothing) */
static uint32_t read_fail, write_fail;
static int erases[15];                    /* erases asked for, per sector (failed ones too) */
static uint32_t now_ms, failed_read_ms;   /* the clock (mg_now_ms), and what a failing read costs on it */
static int reads;                         /* reads made */

uint32_t mg_now_ms(void)
{
	return now_ms;
}

static int sector_of(uint32_t addr)
{
	return (int)((addr - BASE) / SECTOR);
}

uint32_t mg_bk_store_setup_slot(int i)
{
	return BASE + (uint32_t)i * SECTOR;
}

int mg_bk_flash_erase(uint32_t addr, uint32_t len)
{
	for (uint32_t a = addr; a < addr + len; a += SECTOR) {
		int s = sector_of(a);
		erases[s]++;
		if (erase_silent[s].skip) {
			erase_silent[s].skip--;
		} else if (erase_silent[s].n) {
			erase_silent[s].n--;
			continue;
		}
		if (erase_fault[s].skip) {
			erase_fault[s].skip--;
		} else if (erase_fault[s].n) {
			erase_fault[s].n--;
			return -1;
		}
		memset(flash + (a - BASE), 0xFF, SECTOR);
	}
	return 0;
}

int mg_bk_flash_write(uint32_t addr, const void *data, uint32_t len)
{
	int s = sector_of(addr);
	if (write_fail & (1u << s)) {
		return -1;
	}
	if (write_fault[s].skip) {
		write_fault[s].skip--;
	} else if (write_fault[s].n) {
		write_fault[s].n--;
		return -1;
	}
	for (uint32_t i = 0; i < len; i++) {
		flash[addr - BASE + i] &= ((const uint8_t *)data)[i];
	}
	return 0;
}

int mg_bk_flash_read(uint32_t addr, void *data, uint32_t len)
{
	int s = sector_of(addr);
	reads++;
	if (read_fault[s].skip) {
		read_fault[s].skip--;
	} else if (read_fault[s].n) {
		read_fault[s].n--;
		now_ms += failed_read_ms;
		return -1;
	}
	if (read_fail & (1u << s)) {
		now_ms += failed_read_ms;
		return -1;
	}
	memcpy(data, flash + (addr - BASE), len);
	return 0;
}

uint32_t mg_bk_crc32(const void *data, size_t len)
{
	const uint8_t *p = data;
	uint32_t c = 0xFFFFFFFFu;
	while (len--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++) {
			c = c >> 1 ^ (0xEDB88320u & -(c & 1));
		}
	}
	return ~c;
}

/* ---- the Wi-Fi record (components/mg_wifi): two copies in sectors 7-8, a record a sector filled with one byte (the
 * network's first letter); a save writes the other copy ---- */
enum { SAVE_OK, SAVE_TORN, SAVE_REFUSED };
static int wifi_cur, save_mode, undo_calls, endpoint_forgets, proof_resets;
static bool wifi_record;
static char saved_node[40];   /* the node id the last save stored with the record ("": none) */

static uint8_t at(int sector)
{
	return flash[(uint32_t)sector * SECTOR];
}

static void put(int sector, uint8_t v)
{
	memset(flash + (uint32_t)sector * SECTOR, v, SECTOR);
}

int mg_wifi_save(const mg_wifi_save_t *s)
{
	if (save_mode == SAVE_REFUSED) {
		return -3;   /* refused before anything was written */
	}
	snprintf(saved_node, sizeof(saved_node), "%s", s->node_id ? s->node_id : "");
	int t = MG_BK_WIFI_SECTOR + !wifi_cur;
	if (mg_bk_flash_erase(mg_bk_store_setup_slot(t), SECTOR)) {
		return -1;
	}
	put(t, (uint8_t)(s->ssid ? s->ssid[0] : '-'));
	if (save_mode == SAVE_TORN) {
		return -2;   /* written, but its read-back and the cleanup erase failed */
	}
	wifi_cur = !wifi_cur;
	return 0;
}

/* A record copy reads back as nothing (all erased or all zeros), as the store's copy_clean checks. */
static bool stub_clean(int sector)
{
	uint8_t b[256];
	bool ff = true, zero = true;
	for (uint32_t off = 0; off < SECTOR; off += sizeof(b)) {
		if (mg_bk_flash_read(mg_bk_store_setup_slot(sector) + off, b, sizeof(b))) {
			return false;
		}
		for (size_t i = 0; i < sizeof(b); i++) {
			ff = ff && b[i] == 0xFF;
			zero = zero && b[i] == 0;
		}
	}
	return ff || zero;
}

/* A record copy cleared as the store clears one: erased, read back, zeroed where anything is left. 0, or < 0. */
static int stub_clear(int sector)
{
	static const uint8_t z[256];
	if (stub_clean(sector)) {
		return 0;
	}
	(void)mg_bk_flash_erase(mg_bk_store_setup_slot(sector), SECTOR);
	if (stub_clean(sector)) {
		return 0;
	}
	for (uint32_t off = 0; off < SECTOR; off += sizeof(z)) {
		(void)mg_bk_flash_write(mg_bk_store_setup_slot(sector) + off, z, sizeof(z));
	}
	return stub_clean(sector) ? 0 : -1;
}

/* The take-back clears the copy the save wrote, read back (mgw_store_undo). */
int mg_wifi_save_undo(void)
{
	undo_calls++;
	if (stub_clear(MG_BK_WIFI_SECTOR + wifi_cur)) {
		return -1;
	}
	wifi_cur = !wifi_cur;
	return 0;
}

bool mg_wifi_started(void)
{
	return true;
}

/* The record loads (mg_bk_wifi_load), unless load_fails says how many loads in a row don't (no memory, or neither copy
 * could be read). */
static int load_fails;

void mg_bk_wifi_load(void)
{
	wifi_record = !load_fails;
	if (load_fails) {
		load_fails--;
	}
}

bool mg_bk_wifi_record(void)
{
	return wifi_record;
}

void mg_wifi_setup_end(bool adopt)
{
}

int mg_wifi_setup_join(uint8_t token, const char *ssid, const char *pass, int auth)
{
	return 0;
}

int mg_wifi_scan(int token)
{
	return 0;
}

/* k_read_fails: the set's reads fail from the next owner change on (a commit that stood), until cleared. */
static bool k_read_fails;

void mg_wifi_owner_changed(void)
{
	if (k_read_fails) {
		read_fail |= 1u << 0 | 1u << 1;
	}
}

static int endpoint_fail;   /* the endpoints' save doesn't take */
static bool wifi_held;      /* mg_wifi_hold: the live station joins nothing */
static int wifi_holds;      /* holds asked for (on) */

void mg_wifi_hold(bool on)
{
	wifi_holds += on && !wifi_held;
	wifi_held = on;
}

int mg_wifi_forget_endpoints(void)
{
	if (endpoint_fail) {
		return -1;
	}
	endpoint_forgets++;   /* the node id goes with them */
	return 0;
}

/* An unpair's clear of the whole record: both copies read back clean (mg_wifi_clear_record), the endpoints and the
 * node id gone. It doesn't take with clear_fail, endpoint_fail or network_fail (the record's flash refusing). */
static int clear_fail, clears, network_fail;

int mg_wifi_clear_record(void)
{
	clears++;
	if (endpoint_fail || clear_fail || network_fail) {
		return -1;
	}
	int a = stub_clear(MG_BK_WIFI_SECTOR), b = stub_clear(MG_BK_WIFI_SECTOR + 1);
	if (a || b) {
		return -1;
	}
	endpoint_forgets++;
	return 0;
}

/* An owner change's wipes: every saved network (a record with none, written as a save writes; refused, as the real
 * one, when the record isn't loaded), the settings, and the card: the storage component's check (storage()), run at
 * once when told unless card_fail (the storage didn't start this boot) or card_later (it runs later); each notes
 * whether the set still stood when it ran. */
static int network_forgets, card_wipes, settings_forgets, live_forgets, card_fail, card_later;
static int forget_fail;   /* the networks' forget alone doesn't take (its save lands in a copy that won't erase) */
static int storage_asks;   /* the storage told to check the card (it holds it meanwhile) */
static bool held;          /* the storage holds the card: told, and not settled by its own check since */
static int settings_fail;   /* the settings store's writes don't take */

/* The settings record (mg_bk_store.c's): in RAM and on flash, each a level and its owner, written together. */
static struct {
	mg_owner_t owner;
	int volume;
} set_ram, set_flash;

static bool settings_unreadable;   /* a settings copy's read fails, at a boot's load and a reload */
static int settings_reloads;

static int settings_store(void)
{
	if (settings_fail || set_ram.owner.kind == MG_OWNER_UNREADABLE) {
		return -1;   /* not stored: never over a copy that may be the newest */
	}
	set_flash = set_ram;
	return 0;
}

/* The store's load: the record on flash, or, while a copy can't be read, the defaults owned by nobody known. */
static void settings_load(void)
{
	if (settings_unreadable) {
		memset(&set_ram, 0, sizeof(set_ram));
		set_ram.owner.kind = MG_OWNER_UNREADABLE;
		set_ram.volume = 60;
	} else {
		set_ram = set_flash;
	}
}

/* As the store's: a retry that still can't read leaves the RAM as it is; one that reads loads the record. */
int mg_bk_store_reload(void)
{
	if (set_ram.owner.kind != MG_OWNER_UNREADABLE) {
		return 0;
	}
	settings_reloads++;
	if (settings_unreadable) {
		return -1;
	}
	settings_load();
	return 0;
}

/* The new owner's phone sets the level (mg_bk_set_speaker_volume, saved). */
static void phone_sets_volume(int v)
{
	set_ram.volume = v;
	(void)settings_store();
}
static bool set_up_at_network_forget, set_up_at_card_wipe;

static int network_tries;   /* every forget asked for, the failed ones too */

int mg_wifi_forget(void)
{
	network_tries++;
	set_up_at_network_forget = mglss_set_up(&s_store);
	if (network_fail || forget_fail || !wifi_record) {
		return -1;
	}
	int t = MG_BK_WIFI_SECTOR + !wifi_cur;
	if (mg_bk_flash_erase(mg_bk_store_setup_slot(t), SECTOR)) {
		return -1;
	}
	put(t, '-');
	wifi_cur = !wifi_cur;
	network_forgets++;
	return 0;
}

void mg_bk_store_owner(mg_owner_t *out)
{
	*out = set_ram.owner;
}

int mg_bk_store_forget_owner(const mg_owner_t *owner)
{
	if (set_ram.owner.kind == MG_OWNER_UNREADABLE) {
		return -1;
	}
	settings_forgets++;
	set_ram.owner = *owner;
	set_ram.volume = 60;
	return settings_store();
}

int mg_bk_store_mark_owner(const mg_owner_t *owner)
{
	if (set_ram.owner.kind == MG_OWNER_UNREADABLE) {
		return -1;
	}
	set_ram.owner = *owner;
	return settings_store();
}

void mg_bk_ble_forget_owner(void)
{
	live_forgets++;
}

/* The storage component's check (ait_sd.c's forget_card), its start's too: a card of another owner is formatted and its
 * owner recorded. 1 formatted and recorded, 0 nothing due, < 0 not known, or formatted but not recorded. */
static int storage(void)
{
	int due = mg_bk_setup_card_due();
	if (due <= 0) {
		held = held && due < 0;
		return due;
	}
	set_up_at_card_wipe = mglss_set_up(&s_store);
	card_wipes++;
	int rc = mg_bk_setup_card_formatted() == 0 ? 1 : -2;
	held = held && rc != 1;
	return rc;
}

int aitoy_storage_forget_owner(void)
{
	if (card_fail) {
		return -1;
	}
	storage_asks++;
	held = true;
	if (!card_later) {
		(void)storage();
	}
	return 0;
}

/* ---- the rest of the board ---- */
static const uint8_t bd[6] = {0xC1, 0x02, 0x03, 0x04, 0x05, 0x06};

const uint8_t *mg_bk_bd_addr(void)
{
	return bd;
}

static int ble_notify(const uint8_t *data, size_t len);   /* the phone's side, below */
static int disconnects;   /* the core asked for the link to drop */

int mg_bk_ble_setup_notify(const uint8_t *data, size_t len)
{
	return ble_notify(data, len);
}

void mg_bk_ble_disconnect(void)
{
	disconnects++;
}

static int adv_refreshes, link_changes;

void mg_bk_ble_adv_refresh(void)
{
	adv_refreshes++;
}

bool mg_bk_random(uint8_t *out, size_t n)
{
	while (n--) {
		*out++ = (uint8_t)rand();
	}
	return true;
}

bool mg_bk_safe_mode(void)
{
	return false;
}

const char *mg_bk_store_sdk_token(size_t *len)
{
	*len = 4;
	return "none";
}

/* The eyes as mg_bk_board.c wires them, the eyes on: the real aitoy_ui.c (eyes/eyes_host.c runs its task in
 * eyes_run()), whose prompt tracker gives the keys the board's shown (aitoy_keys_show, below). */
static uint32_t ui_seq;       /* mg_bk_ui_prompt_seq: the showing the eyes were last told */
void mg_bk_ui_prompt(bool on)
{
	if (on) {
		aitoy_ui_set_confirm_key(mg_bk_set_up() ? "S3" : NULL);
	}
	aitoy_ui_set_prompt(on);
}

void mg_bk_ui_prompt_seq(uint32_t seq)
{
	ui_seq = seq;
	aitoy_ui_set_prompt_seq(seq);
}

int mg_bk_ui_prompt_shown(void)
{
	return aitoy_ui_prompt_shown();
}

/* The eyes' task runs: the prompt's frame lands on both lit panels, and they give the keys its showing. */
static bool eyes_show(void)
{
	return eyes_run(0) > 0 && mg_bk_ui_prompt_shown() == 1;
}

void mg_bk_ui_setup_event(int ev)
{
}

void mg_bk_ui_link_changed(void)
{
	link_changes++;
}

void mg_lock(void)
{
}

void mg_unlock(void)
{
}

void mg_ble_kick(void)
{
}

mg_proto_t *mg_proto_get(void)
{
	return NULL;
}

void mg_proto_proof_reset(mg_proto_t *p)
{
	proof_resets++;
}

/* ---- the sets the tests commit ---- */
static const uint8_t K_OLD[32] = {0x11, 0x11, 0x11, 0x11}, K_NEW[32] = {0x22, 0x22, 0x22, 0x22};

static mgls_credentials_t cred(const uint8_t *k, const char *ssid)
{
	mgls_credentials_t c;
	memset(&c, 0, sizeof(c));
	c.access_token = "access";
	c.access_len = 6;
	c.refresh_token = "refresh";
	c.refresh_len = 7;
	c.k = k;
	c.flags = MGLS_CRED_SETUP_COMPLETE;
	c.ssid = ssid;
	c.password = "password";
	c.auth = MGLS_WIFI_AUTH_PSK;
	return c;
}

/* A set as this core commits it: it names the derived node id. */
static mgls_credentials_t cred_named(const uint8_t *k, const char *ssid)
{
	mgls_credentials_t c = cred(k, ssid);
	c.flags |= MGLS_CRED_GADGET_NODE;
	return c;
}

static bool holds(const uint8_t *k)
{
	uint8_t got[32];
	return mglss_get_k(&s_store, got) == 0 && !memcmp(got, k, 32);
}

/* ---- a phone on Link setup v5, run against the real core (as xplat/mg_link_setup/tests/phone.py does): the hello,
 * the press, provision_v2 with a network, the Wi-Fi step's outcome from the board. The keys come from pairing_ready's
 * transcript hash and session id; the core's own suites check those. ---- */
#define RECORD_LABEL "hatch-link ble setup v1"   /* the protocol's record label */
#define PH_MTU 247

static struct {
	uint8_t part[4096];   /* a chunked notification [0xFE, index, count, ...] being put together */
	size_t part_len;
	char msgs[8][2048];   /* whole messages not yet read */
	unsigned head, tail;
	uint8_t nonce[16], tx[32], rx[32];
	char sid[40];
	uint32_t tx_ctr, rx_ctr;
} ph;

static int ble_notify(const uint8_t *data, size_t len)
{
	bool chunk = len >= 3 && data[0] == 0xFE;
	size_t n = chunk ? len - 3 : len;
	if (!chunk || data[1] == 0) {
		ph.part_len = 0;
	}
	if (ph.part_len + n < sizeof(ph.part)) {
		memcpy(ph.part + ph.part_len, chunk ? data + 3 : data, n);
		ph.part_len += n;
	}
	if (!chunk || data[1] + 1 >= data[2]) {
		char *m = ph.msgs[ph.tail++ % 8];
		size_t k = ph.part_len < sizeof(ph.msgs[0]) - 1 ? ph.part_len : sizeof(ph.msgs[0]) - 1;
		memcpy(m, ph.part, k);
		m[k] = 0;
		ph.part_len = 0;
	}
	return MGLS_OK;
}

static void ph_poll(void)
{
	now_ms += 10;
	mg_bk_setup_poll(now_ms);
}

/* A message to the gadget, in chunks of an MTU's writes, then a poll. */
static void ph_send(const char *msg)
{
	size_t len = strlen(msg), room = PH_MTU - 6, parts = (len + room - 1) / room;
	for (size_t i = 0; i < parts; i++) {
		uint8_t c[PH_MTU];
		size_t n = len - i * room < room ? len - i * room : room;
		c[0] = 0xFE;
		c[1] = (uint8_t)i;
		c[2] = (uint8_t)parts;
		memcpy(c + 3, msg + i * room, n);
		mg_bk_setup_rx(c, n + 3);
	}
	ph_poll();
}

static const char *ph_recv(void)
{
	return ph.head == ph.tail ? NULL : ph.msgs[ph.head++ % 8];
}

/* A string member of a message (none of the ones read here holds an escape). */
static bool field(const char *msg, const char *key, char *out, size_t cap)
{
	char pat[48];
	snprintf(pat, sizeof(pat), "\"%s\":\"", key);
	const char *p = msg ? strstr(msg, pat) : NULL;
	const char *e = p ? strchr(p + strlen(pat), '"') : NULL;
	out[0] = 0;
	if (!e || (size_t)(e - p) - strlen(pat) >= cap) {
		return false;
	}
	p += strlen(pat);
	memcpy(out, p, (size_t)(e - p));
	out[e - p] = 0;
	return true;
}

static size_t unb64(const char *s, uint8_t *out, size_t cap)
{
	size_t n = 0;
	return mgls_b64_decode(s, strlen(s), out, cap, &n) == 0 ? n : 0;
}

/* A record's nonce and AAD: direction 0 the phone's, 1 the gadget's. */
static size_t record_ad(uint8_t nonce[12], char *aad, size_t cap, int dir, uint32_t ctr)
{
	memset(nonce, 0, 12);
	nonce[0] = (uint8_t)dir;
	for (int i = 0; i < 4; i++) {
		nonce[11 - i] = (uint8_t)(ctr >> (8 * i));
	}
	return (size_t)snprintf(aad, cap, RECORD_LABEL "|%s|%s|%u", ph.sid, dir ? "d2m" : "m2d", (unsigned)ctr);
}

static void ph_seal(const char *pt)
{
	static uint8_t buf[1024 + 16];
	static char msg[2048], ct[1400];
	char aad[96], tag[32];
	uint8_t nonce[12];
	size_t len = strlen(pt), al = record_ad(nonce, aad, sizeof(aad), 0, ph.tx_ctr);
	memcpy(buf, pt, len);
	CHECK(mglsc_gcm_seal(ph.tx, nonce, (const uint8_t *)aad, al, buf, len) == 0 &&
		      mgls_b64_encode(buf, len, ct, sizeof(ct)) > 0 && mgls_b64_encode(buf + len, 16, tag, sizeof(tag)) > 0,
	      "the phone sealed its record");
	snprintf(msg, sizeof(msg),
		 "{\"action\":\"pairing_encrypted\",\"session_id\":\"%s\",\"counter\":\"%u\",\"ciphertext\":\"%s\",\"tag\":\"%s\"}",
		 ph.sid, (unsigned)ph.tx_ctr++, ct, tag);
	ph_send(msg);
}

/* The next message opened: its plaintext, "" when none came or it doesn't open. */
static const char *ph_status(void)
{
	static char pt[1024], ct[1400];
	static uint8_t buf[1024 + 16];
	char tag[32], ctr[16], aad[96];
	uint8_t nonce[12];
	const char *m = ph_recv();
	pt[0] = 0;
	if (!field(m, "ciphertext", ct, sizeof(ct)) || !field(m, "tag", tag, sizeof(tag)) ||
	    !field(m, "counter", ctr, sizeof(ctr)) || strtoul(ctr, NULL, 10) != ph.rx_ctr) {
		return pt;
	}
	size_t len = unb64(ct, buf, sizeof(buf) - 16), al = record_ad(nonce, aad, sizeof(aad), 1, ph.rx_ctr);
	if (len && len < sizeof(pt) && unb64(tag, buf + len, 16) == 16 &&
	    mglsc_gcm_open(ph.rx, nonce, (const uint8_t *)aad, al, buf, len) == 0) {
		ph.rx_ctr++;
		memcpy(pt, buf, len);
		pt[len] = 0;
	}
	return pt;
}

/* Statuses until one names what, polling a few times. */
static bool ph_until(const char *what)
{
	for (int i = 0; i < 5; i++) {
		ph_poll();
		for (const char *st = ph_status(); st[0]; st = ph_status()) {
			if (strstr(st, what)) {
				return true;
			}
		}
	}
	return false;
}

/* A phone connects, says hello, finishes the handshake, and (press) the press of a key that isn't the talk key
 * confirms (a first setup or a re-setup); without it the prompt stays up. */
static bool ph_hello(bool press)
{
	uint8_t priv[32], pub[65], peer[65], dn[16], th[32], ss[32], salt[32], secret[32];
	char pub64[100], nonce64[32], dpub[100], dnonce[32], th64[64], hello[400];
	mglsc_p256_t key;
	memset(&ph, 0, sizeof(ph));
	memset(priv, 0x11, sizeof(priv));
	memset(ph.nonce, 0x22, sizeof(ph.nonce));
	if (mglsc_p256_import(&key, priv, pub) != 0 || mgls_b64_encode(pub, sizeof(pub), pub64, sizeof(pub64)) < 0 ||
	    mgls_b64_encode(ph.nonce, sizeof(ph.nonce), nonce64, sizeof(nonce64)) < 0) {
		return false;
	}
	now_ms += 10;
	mg_bk_setup_connected(now_ms);
	mg_bk_setup_mtu(PH_MTU);
	snprintf(hello, sizeof(hello),
		 "{\"action\":\"pairing_client_hello\",\"version\":5,\"pairing_auth\":\"none\",\"pairing_policy\":"
		 "\"confirm_press\",\"mobile_pub\":\"%s\",\"mobile_nonce\":\"%s\"}",
		 pub64, nonce64);
	ph_send(hello);
	const char *ready = ph_recv();
	bool ok = field(ready, "device_pub", dpub, sizeof(dpub)) && field(ready, "device_nonce", dnonce, sizeof(dnonce)) &&
		  field(ready, "transcript_hash", th64, sizeof(th64)) && field(ready, "session_id", ph.sid, sizeof(ph.sid)) &&
		  unb64(dpub, peer, sizeof(peer)) == sizeof(peer) && unb64(dnonce, dn, sizeof(dn)) == sizeof(dn) &&
		  unb64(th64, th, sizeof(th)) == sizeof(th) && mglsc_p256_ecdh(&key, peer, ss) == 0;
	mglsc_p256_free(&key);
	if (!ok) {
		return false;
	}
	mglsc_sha256_ctx_t h;
	mglsc_sha256_init(&h);
	mglsc_sha256_update(&h, ph.nonce, sizeof(ph.nonce));
	mglsc_sha256_update(&h, dn, sizeof(dn));
	mglsc_sha256_update(&h, th, sizeof(th));
	mglsc_sha256_final(&h, salt);
	mglsc_hkdf32(salt, sizeof(salt), ss, sizeof(ss), (const uint8_t *)RECORD_LABEL, strlen(RECORD_LABEL), secret);
	mglsc_hkdf_expand32(secret, (const uint8_t *)"mobile->device", 14, ph.tx);
	mglsc_hkdf_expand32(secret, (const uint8_t *)"device->mobile", 14, ph.rx);
	ph_seal("{\"action\":\"pairing_client_finished\"}");
	if (!strstr(ph_status(), "confirm_required")) {
		return false;
	}
	ph_poll();   /* the prompt is up from the next poll */
	if (!press) {
		return mgls_confirm_armed(&s_ls);
	}
	enum mgls_press r = mgls_press_key(&s_ls, MGLS_KEY_OTHER, mgls_prompt_seq(&s_ls));   /* a key seen up since */
	ph_poll();
	return r == MGLS_PRESS_CONFIRMING && strstr(ph_status(), "pairing_confirmed");
}

static bool ph_pair(void)
{
	return ph_hello(true);
}

/* provision_v2 with the tokens access and "r-" access and the network "home net" with this password: the first status
 * it answers (wifi_connecting: the step's join runs). */
static const char *ph_provision(const char *access, const char *pass)
{
	char pt[400];
	snprintf(pt, sizeof(pt),
		 "{\"action\":\"provision_v2\",\"access_token\":\"%s\",\"refresh_token\":\"r-%s\",\"token_type\":\"device\","
		 "\"ssid\":\"home net\",\"password\":\"%s\",\"auth\":\"psk\"}",
		 access, access, pass);
	ph_seal(pt);
	return ph_status();
}

/* The board's report of the step's join: wifi_failed (wrong_password) or the commit's auth_ok. */
static bool ph_joined(int result)
{
	mg_bk_setup_wifi_result(s_join_tok, result);
	return ph_until(result == MG_WIFI_SETUP_JOINED ? "auth_ok" : "wrong_password");
}

/* The stored access token is this one. */
static bool stored_access(const char *want)
{
	char a[64];
	size_t n = 0;
	return mg_bk_setup_read_token(false, a, sizeof(a) - 1, &n) == 0 && n == strlen(want) && !memcmp(a, want, n);
}

/* The TX characteristic's status read is this one (mg_bk_setup_read_status returns raw bytes, not NUL-terminated). */
static bool status_is(const char *want)
{
	char st[48];
	size_t n = mg_bk_setup_read_status(st, sizeof(st));
	return n == strlen(want) && !memcmp(st, want, n);
}

/* What a boot starts from: these records, nothing in RAM. */
static void boot(void)
{
	s_journal_open = false;
	s_quarantine = false;
	s_owner_pending = false;
	s_owner_retry_armed = false;
	s_owner_retry_ms = 0;
	s_unpair_retry_ms = s_unpair_wait_ms = 0;
	s_ws_lent = false;
	s_confirmed = false;
	settings_load();   /* mg_bk_store_init */
	wifi_record = false;
	mg_bk_setup_init(bd);
}

/* A board with the saved network 'A' (sector 7) and an older copy 'B' (sector 8), no set, after its first boot (the
 * card and the settings no one's). */
static void fresh(void)
{
	memset(flash, 0xFF, sizeof(flash));
	memset(erase_fault, 0, sizeof(erase_fault));
	memset(read_fault, 0, sizeof(read_fault));
	memset(erase_silent, 0, sizeof(erase_silent));
	memset(write_fault, 0, sizeof(write_fault));
	read_fail = write_fail = 0;
	put(MG_BK_WIFI_SECTOR, 'A');
	put(MG_BK_WIFI_SECTOR + 1, 'B');
	wifi_cur = 0;
	save_mode = SAVE_OK;
	card_fail = card_later = network_fail = settings_fail = endpoint_fail = 0;
	forget_fail = clear_fail = 0;
	wifi_held = false;
	wifi_holds = 0;
	memset(erases, 0, sizeof(erases));
	settings_unreadable = false;
	memset(&set_flash, 0, sizeof(set_flash));   /* a record from before owners were kept: no one's known */
	set_flash.volume = 50;
	k_read_fails = false;
	held = false;
	now_ms = failed_read_ms = 0;
	aitoy_ui_set_prompt(false);   /* the eyes too start with none up */
	(void)eyes_run(0);
	boot();
	undo_calls = endpoint_forgets = proof_resets = load_fails = 0;
	network_forgets = card_wipes = settings_forgets = live_forgets = storage_asks = 0;
}

/* The set proves nothing: no K for the token proof, no tokens for the Wi-Fi session or its refresh. */
static bool proves_nothing(void)
{
	uint8_t k[32];
	char a[16], r[16];
	size_t n;
	return !mg_bk_setup_proof_key(k) && mg_bk_setup_access_token(a, sizeof(a)) < 0 &&
	       mg_bk_setup_read_pair(a, sizeof(a), r, sizeof(r)) < 0 && mg_bk_setup_read_token(true, r, sizeof(r), &n) < 0 &&
	       mg_bk_setup_store_pair("access2", "refresh2", mg_bk_setup_seq()) < 0;
}

static int journal(void)
{
	jhead_t h;
	return journal_head(&h);
}

/* The journal's header won't go: its erase fails (after skip, n times) and so do the zeros programmed after it (each
 * header write before them, a journal's start, is skipped too). */
static void head_stays(int skip, int n)
{
	erase_fault[J_HEAD].skip = write_fault[J_HEAD].skip = skip;
	erase_fault[J_HEAD].n = write_fault[J_HEAD].n = n;
}

/* A token commit that fails and a journal whose header won't erase: the copies stay, and the next boot puts the
 * saved network back from them. */
static void header_that_stays(void)
{
	fresh();
	mgls_credentials_t c = cred(K_NEW, "new");
	erase_fault[0].n = 1;    /* the new set's slot */
	head_stays(1, 1);   /* the journal's header, at its end */
	CHECK(ls_commit(NULL, &c) != 0, "the commit failed");
	CHECK(undo_calls == 1, "the Wi-Fi save was taken back");
	CHECK(journal() == 1, "the header stayed");
	CHECK(at(J_COPY) == 'A' && at(J_COPY + 1) == 'B', "its copies stayed");
	boot();
	CHECK(at(MG_BK_WIFI_SECTOR) == 'A' && at(MG_BK_WIFI_SECTOR + 1) == 'B', "the saved network is back");
	CHECK(journal() == 0 && !mg_bk_setup_journal_open(), "the boot closed the journal");
	CHECK(!mg_bk_set_up(), "no set");
}

/* A Wi-Fi save that wrote and then failed keeps the journal (the next boot puts the copies back); one refused before
 * writing closes it. */
static void failed_save(void)
{
	fresh();
	mgls_credentials_t c = cred(K_NEW, "new");
	save_mode = SAVE_TORN;
	CHECK(ls_commit(NULL, &c) != 0, "the commit failed");
	CHECK(at(MG_BK_WIFI_SECTOR + 1) == 'n' && journal() == 1, "the torn save kept the journal");
	boot();
	CHECK(at(MG_BK_WIFI_SECTOR) == 'A' && at(MG_BK_WIFI_SECTOR + 1) == 'B', "the boot put the record back");
	CHECK(journal() == 0, "and closed the journal");

	fresh();
	save_mode = SAVE_REFUSED;
	CHECK(ls_commit(NULL, &c) != 0, "the commit failed");
	CHECK(journal() == 0 && at(J_COPY) == 0xFF && at(J_COPY + 1) == 0xFF, "a refused save closed the journal");
	CHECK(at(MG_BK_WIFI_SECTOR) == 'A', "the record is as it was");
}

/* The new set written, the old slot's erase and the store's take-back both failing: the store holds the new set, so
 * the commit stands with its own Wi-Fi record and the owner changes. */
static void take_back_failed(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0 && holds(K_OLD), "the first setup");
	uint32_t gen = mg_bk_setup_owner_gen();
	erase_fault[0].n = 1;     /* the old set's slot */
	erase_fault[1].skip = 1;  /* the new set's slot, at the take-back */
	erase_fault[1].n = 1;
	CHECK(ls_commit(NULL, &c) == 0, "the commit stands");
	CHECK(holds(K_NEW), "the store holds the new set");
	CHECK(undo_calls == 0 && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'n', "its Wi-Fi record stays");
	CHECK(mg_bk_setup_owner_gen() != gen && journal() == 0, "the owner changed, the journal closed");
	boot();
	CHECK(holds(K_NEW) && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'n', "and so they boot");
}

/* The new set written whole, its read-back failing once and the cleanup erase too: the store's commit fails with the old
 * set still in RAM, but the flash holds the new one, newer, which every boot would choose. It stands, with its own
 * Wi-Fi record, at once and after a boot. */
static void read_back_failed(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0 && holds(K_OLD), "the first setup");
	uint32_t gen = mg_bk_setup_owner_gen();
	read_fault[1].n = 1;      /* the new set's slot, at its read-back */
	erase_fault[1].skip = 1;  /* and at the cleanup erase after it */
	erase_fault[1].n = 1;
	CHECK(ls_commit(NULL, &c) == 0, "the commit stands");
	CHECK(holds(K_NEW) && undo_calls == 0 && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'n', "the new set and its record");
	CHECK(mg_bk_setup_owner_gen() != gen && journal() == 0, "the owner changed, the journal closed");
	boot();
	CHECK(holds(K_NEW) && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'n', "and so they boot");
}

/* A failed commit whose Wi-Fi undo fails too leaves the old set beside the new record: the set proves nothing, and a
 * retry in that boot is refused with the journal's header and copies as they were; the next boot puts the old record
 * back, and the old set proves again. */
static void undo_failed(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new"), d = cred(K_NEW, "dup");
	CHECK(ls_commit(NULL, &o) == 0 && wifi_cur == 1, "the first setup");
	erase_fault[1].n = 1;     /* the new set's slot */
	erase_fault[MG_BK_WIFI_SECTOR].skip = 1;   /* the record's other copy, at the undo */
	erase_fault[MG_BK_WIFI_SECTOR].n = 1;
	write_fault[MG_BK_WIFI_SECTOR].n = 1;      /* and the first of the zeros after it */
	int resets = proof_resets;
	uint32_t gen = mg_bk_setup_owner_gen();
	CHECK(ls_commit(NULL, &c) != 0 && undo_calls == 1, "the commit failed, its undo too");
	CHECK(holds(K_OLD) && at(MG_BK_WIFI_SECTOR) == 'n', "the old set, the new record");
	CHECK(proves_nothing() && proof_resets > resets && mg_bk_setup_owner_gen() != gen, "the set proves nothing");
	CHECK(mg_bk_setup_journal_open() && journal() == 1, "the journal stays open");
	CHECK(ls_commit(NULL, &d) != 0 && journal() == 1 && at(J_COPY) == 'A' && at(J_COPY + 1) == 'o',
	      "a retry is refused, the copies kept");
	CHECK(at(MG_BK_WIFI_SECTOR) == 'n', "and touches nothing");
	boot();
	CHECK(holds(K_OLD) && at(MG_BK_WIFI_SECTOR) == 'A' && at(MG_BK_WIFI_SECTOR + 1) == 'o' && journal() == 0,
	      "the boot put the old record back");
	uint8_t k[32];
	CHECK(mg_bk_setup_proof_key(k), "the old set proves again");
}

/* A failed commit's take-back over a copy whose erase reports success and does nothing: the copy is read back, and
 * zeroed, so the old record is current again and the journal closes; with the zeros failing too, the take-back fails,
 * the journal stays open (the set proves nothing), and the next boot puts the old record back. */
static void undo_silent(void)
{
	for (int zeros_fail = 0; zeros_fail < 2; zeros_fail++) {
		fresh();
		mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
		CHECK(ls_commit(NULL, &o) == 0 && wifi_cur == 1, "the first setup");
		erase_fault[1].n = 1;                        /* the new set's slot */
		erase_silent[MG_BK_WIFI_SECTOR].skip = 1;    /* the save's erase takes; the take-back's does nothing */
		erase_silent[MG_BK_WIFI_SECTOR].n = 1;
		write_fault[MG_BK_WIFI_SECTOR].n = zeros_fail;
		CHECK(ls_commit(NULL, &c) != 0 && undo_calls == 1, "the commit failed, its take-back run");
		if (!zeros_fail) {
			CHECK(holds(K_OLD) && at(MG_BK_WIFI_SECTOR) == 0 && wifi_cur == 1 && journal() == 0 &&
				      !mg_bk_setup_journal_open(),
			      "the new copy zeroed: the old record current, the journal closed");
			continue;
		}
		CHECK(holds(K_OLD) && at(MG_BK_WIFI_SECTOR) == 'n' && mg_bk_setup_journal_open() && journal() == 1 &&
			      proves_nothing(),
		      "its zeros fail too: the take-back failed, the journal open, the set proving nothing");
		boot();
		CHECK(holds(K_OLD) && at(MG_BK_WIFI_SECTOR) == 'A' && at(MG_BK_WIFI_SECTOR + 1) == 'o' && journal() == 0,
		      "the boot put the old record back");
	}
}

/* A store that can't be read when a commit fails: whose set stands isn't known, so nothing is undone, the owner
 * changes, the connected central's proof ends, and the journal waits; a boot that still can't read it keeps Wi-Fi off,
 * offers no Wi-Fi step and refuses a setup, the first that can settles it. */
static void unreadable(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	boot();
	read_fail = 1u << 0 | 1u << 1;   /* both slots of the store fail during the commit */
	CHECK(mg_bk_set_up() && !mg_bk_setup_journal_open(), "set up, no journal");
	uint32_t gen = mg_bk_setup_owner_gen();
	int resets = proof_resets;
	CHECK(ls_commit(NULL, &c) != 0, "the commit failed");
	CHECK(undo_calls == 0 && journal() == 1, "nothing undone, the journal kept");
	CHECK(mg_bk_setup_owner_gen() != gen && proof_resets > resets, "the owner changed, the proof ended");
	boot();
	CHECK(mg_bk_setup_journal_open() && s_cfg.wifi == MGLS_WIFI_NONE, "still unreadable: Wi-Fi stays off");
	CHECK(ls_commit(NULL, &c) != 0 && journal() == 1 && at(J_COPY) == 'A' && at(J_COPY + 1) == 'o',
	      "a setup in that boot is refused, the journal kept");
	read_fail = 0;
	boot();
	CHECK(!mg_bk_setup_journal_open() && journal() == 0, "readable: the journal settled");
	CHECK(holds(K_OLD) && at(MG_BK_WIFI_SECTOR) == 'A' && at(MG_BK_WIFI_SECTOR + 1) == 'o',
	      "the old set with its own record");
}

/* A boot that can't settle an open journal beside a readable set (the journal's header can't be read, or the saved Wi-Fi
 * record won't go back): the set proves nothing, as the failed commit left it, until a boot settles the journal. */
static void boot_unsettled(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	uint8_t k[32];
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	erase_fault[1].n = 1;     /* the new set's slot */
	erase_fault[MG_BK_WIFI_SECTOR].skip = 1;   /* the record's other copy, at the undo */
	erase_fault[MG_BK_WIFI_SECTOR].n = 1;
	write_fault[MG_BK_WIFI_SECTOR].n = 1;      /* and the first of the zeros after it */
	CHECK(ls_commit(NULL, &c) != 0 && mg_bk_setup_journal_open(), "a failed commit left its journal open");
	read_fail = 1u << J_HEAD;
	boot();
	CHECK(mg_bk_setup_journal_open() && holds(K_OLD) && proves_nothing(),
	      "a boot that can't read the journal's header: the set proves nothing");
	read_fail = 0;
	erase_fault[MG_BK_WIFI_SECTOR].n = 1;   /* the copy back over the record */
	boot();
	CHECK(mg_bk_setup_journal_open() && holds(K_OLD) && proves_nothing(), "one whose copy back fails: the same");
	boot();
	CHECK(!mg_bk_setup_journal_open() && at(MG_BK_WIFI_SECTOR) == 'A' && mg_bk_setup_proof_key(k),
	      "the boot that settles it: the old set with its own record proves again");
}

/* Two sets on flash (a commit whose old slot's erase and take-back both failed, the old slot's erase failing at every
 * load since) and a Forget whose erases fail: its zeros go into both slots, so the older set doesn't come forward, now
 * or after a restart. */
static void forget_two_sets(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	erase_fault[0].n = 100;   /* the old set's slot, from now on */
	erase_fault[1].skip = 1;  /* the new set's slot: its erase works, the take-back's doesn't */
	erase_fault[1].n = 1;
	CHECK(ls_commit(NULL, &c) == 0 && holds(K_NEW), "the new set stands, the old one beside it");
	erase_fault[1].n = 100;
	int forgets = endpoint_forgets;
	CHECK(mg_bk_setup_forget() == 0 && !mg_bk_set_up() && endpoint_forgets == forgets + 1,
	      "a Forget whose erases fail: zeros in both slots, no set");
	boot();
	CHECK(!mg_bk_set_up(), "and none comes forward after a restart");
	memset(erase_fault, 0, sizeof(erase_fault));
}

/* A Wi-Fi record that didn't load at boot isn't an empty one: Link setup offers no Wi-Fi step, and a commit loads it
 * again and is refused without it, storing no set (a first setup's would have no node id saved, a re-setup's would
 * keep the old record), until a load gets it. */
static void record_unloaded(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, NULL);
	c.flags |= MGLS_CRED_WIFI_SKIPPED;
	load_fails = 2;
	boot();
	CHECK(!wifi_record && s_cfg.wifi == MGLS_WIFI_NONE, "the record didn't load: no Wi-Fi step");
	CHECK(ls_commit(NULL, &c) != 0 && load_fails == 0 && !mg_bk_set_up() && journal() == 0 && at(MG_BK_WIFI_SECTOR) == 'A',
	      "a first setup's commit loads it again, fails, and is refused: no set, the record as it was");
	CHECK(ls_commit(NULL, &c) == 0 && holds(K_NEW) && at(MG_BK_WIFI_SECTOR + wifi_cur) == '-',
	      "the next commit loads it: the set with its record");

	fresh();
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	load_fails = 2;
	boot();
	CHECK(ls_commit(NULL, &c) != 0 && holds(K_OLD) && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'o' && journal() == 0,
	      "a re-setup's commit without the record: refused, the old set with its own record");
}

/* An unpair's mark on flash: 1 under way (a whole copy), 0 none (both copies read, neither whole), -1 unknown. */
static int unpair_marked(void)
{
	bool ra, rb;
	int a = mark_copy(U_COPY_A, &ra), b = mark_copy(U_COPY_B, &rb);
	return a > 0 || b > 0 ? 1 : a < 0 || b < 0 ? -1 : 0;
}

/* A copy sector holds nothing: erased or zeroed (copy_erase), every byte read. */
static bool copy_clean(int sector)
{
	return region_clean(mg_bk_store_setup_slot(sector), SECTOR) == 1;
}

/* The record in use holds no network ('-') and nothing would put one back: the journal closed, its copy sectors clean
 * or holding an unpair's mark, nothing else. */
static bool no_network(void)
{
	uint8_t cur = at(MG_BK_WIFI_SECTOR + wifi_cur);
	umark_t m = umark(false), mr = umark(true);
	bool copies = true;
	for (int i = U_COPY_A; i <= U_COPY_B; i++) {
		copies = copies && (copy_clean(i) || sector_holds(i, &m) == 1 || sector_holds(i, &mr) == 1);
	}
	return (cur == '-' || cur == 0xFF || cur == 0) && journal() == 0 && copies;
}

/* Done: no set, no saved network or copy of one, no mark, Wi-Fi as usual. */
static bool unpaired(void)
{
	return !mg_bk_set_up() && no_network() && unpair_marked() == 0 && !mg_bk_setup_unpair_pending() &&
	       copy_clean(U_COPY_A) && copy_clean(U_COPY_B) && slots_clean();
}

/* The unpair's next try, when it's due. */
static void unpair_retry(void)
{
	now_ms = s_unpair_retry_ms;
	mg_bk_setup_poll(now_ms);
}

/* A Forget whose erase fails programs the set's slot to zeros: no set, now or after a boot. One that can't write
 * either isn't done: the set stands proving nothing, its networks already gone, and keeps its node id until the
 * unpair is (tried again after a backoff; a restart finishes it at boot). */
static void forget_failed(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old");
	uint8_t k[32];
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	erase_fault[0].n = 1;   /* the set's slot, once (the load after the zeros erases it) */
	CHECK(mg_bk_setup_forget() == 0 && !mg_bk_set_up() && endpoint_forgets == 1, "the zeros forgot it");
	boot();
	CHECK(!mg_bk_set_up(), "and so it boots");

	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	erase_fault[0].n = 1;
	write_fail = 1u << 0;
	int forgets = endpoint_forgets;
	CHECK(mg_bk_setup_forget() == -1, "the Forget isn't done");
	CHECK(mg_bk_set_up() && holds(K_OLD) && proves_nothing() && no_network(),
	      "the set stands and proves nothing, its networks gone");
	CHECK(endpoint_forgets == forgets && mg_bk_setup_unpair_pending(), "its node id stays meanwhile");
	write_fail = 0;
	boot();   /* a power cut */
	CHECK(!mg_bk_set_up() && endpoint_forgets == forgets + 1 && !mg_bk_setup_unpair_pending() && unpair_marked() == 0,
	      "the next boot finished it: no set, its node id gone");
	CHECK(ls_commit(NULL, &o) == 0 && mg_bk_setup_proof_key(k), "a new setup proves again");
}


static const uint8_t K_3[32] = {0x33, 0x33, 0x33, 0x33};

/* The card's record (sector 14) names no one when blank (an image that never ran) or holding anything but a whole
 * record: the card goes, once, and the record names the set that stands; a settings record from before owners were
 * kept is no one's known either: the settings go once. One that can't be read decides nothing for the card and is never
 * written: the storage holds the card, and it's tried again until it reads. */
static void owner_record(void)
{
	memset(flash, 0xFF, sizeof(flash));
	memset(&set_flash, 0, sizeof(set_flash));
	set_flash.volume = 50;
	settings_forgets = card_wipes = 0;
	boot();
	CHECK(settings_forgets == 1 && card_wipes == 1 && mg_bk_setup_card_due() == 0 && set_ram.volume == 60 &&
		      set_flash.owner.kind == MG_OWNER_NONE,
	      "a blank card record and an older settings record: the card and the settings go once, no one's now");
	boot();
	CHECK(settings_forgets == 1 && card_wipes == 1, "and only once");
	put(O_SECTOR, 0x5A);
	boot();
	CHECK(settings_forgets == 1 && card_wipes == 2 && mg_bk_setup_card_due() == 0,
	      "a card record that isn't whole names no one either: the card goes, the settings are their own record's");
	uint8_t rec[sizeof(orec_t)];
	memcpy(rec, flash + O_SECTOR * SECTOR, sizeof(rec));
	read_fail = 1u << O_SECTOR;
	int asks = storage_asks;
	boot();
	CHECK(settings_forgets == 1 && card_wipes == 2 && mg_bk_setup_card_due() == -1 && storage_asks == asks + 1 &&
		      !memcmp(rec, flash + O_SECTOR * SECTOR, sizeof(rec)),
	      "one that can't be read: nothing reset or written, the storage holds the card");
	mg_bk_setup_poll(1000);
	CHECK(settings_forgets == 1 && card_wipes == 2, "tried again while it still can't be read: the same");
	read_fail = 0;
	mg_bk_setup_poll(3000);
	CHECK(settings_forgets == 1 && card_wipes == 2 && mg_bk_setup_card_due() == 0,
	      "it reads again: still this owner's, nothing reset");
}

/* A commit that stood whose owner read afterward fails once: its settings go at the commit (its owner known from it),
 * the storage holds the card at once (nobody uses the former owner's files), and it's tried again until the set
 * reads: then the card goes. */
static void late_read_failure(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	int asks = storage_asks, wipes = card_wipes, settings = settings_forgets;
	k_read_fails = true;
	CHECK(ls_commit(NULL, &c) == 0, "a re-setup that stood, its owner read failing after it");
	k_read_fails = false;
	CHECK(storage_asks == asks + 1 && mg_bk_setup_card_due() == -1 && card_wipes == wipes &&
		      settings_forgets == settings + 1,
	      "the settings go with the commit's own owner; the card undecided, held at once, not formatted on a guess");
	uint32_t seq = mg_bk_setup_seq();
	now_ms = 1000;
	failed_read_ms = 3000;   /* a read that fails by timeout */
	mg_bk_setup_poll(now_ms);
	int r = reads;
	mg_bk_setup_poll(now_ms + 500);
	CHECK(reads == r, "the next retry counted from the end of a slow failing one, not its start");
	failed_read_ms = 0;
	read_fail = 0;
	CHECK(seq && mg_bk_setup_seq() == seq && mg_bk_setup_store_pair("access2", "refresh2", seq) == 0,
	      "a retry leaves a loaded set as it is: a token refresh read before it is still saved");
	mg_bk_setup_poll(now_ms + 1000);
	CHECK(holds(K_NEW) && card_wipes == wipes + 1 && settings_forgets == settings + 1 && mg_bk_setup_card_due() == 0,
	      "tried again once it reads: the former owner's card and settings go");

	/* a spell already pending (the record unreadable once), the storage's own check settles it as A's card, then B
	 * commits and its owner read fails: the commit holds the card again */
	fresh();
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	read_fault[O_SECTOR].n = 1;
	boot();
	CHECK(s_owner_pending && !held && mg_bk_setup_card_due() == 0,
	      "a retry pending, the storage's own check found A's card: released");
	k_read_fails = true;
	CHECK(ls_commit(NULL, &c) == 0, "B's re-setup, its owner read failing");
	k_read_fails = false;
	CHECK(held && mg_bk_setup_card_due() == -1, "the card held again, though a retry was already pending");
	read_fail = 0;
	mg_bk_setup_poll(9000);
	CHECK(!held && mg_bk_setup_card_due() == 0 && holds(K_NEW), "decided: B's card");
}

/* #674's timing: a re-setup's settings go back to their defaults before ls_commit returns (the core then sends
 * auth_ok), and what the new owner's phone writes right after stays, through the reconcile and a restart: the commit
 * knows its new owner, and a settings write is stored with its owner. So whatever the owner reads afterward do (fail
 * once, the card record unreadable), and when the defaults' own write didn't take. */
static void early_writes(void)
{
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	for (int v = 0; v < 4; v++) {
		fresh();
		CHECK(ls_commit(NULL, &o) == 0, "the first setup");
		phone_sets_volume(30);   /* the former owner's level */
		int settings = settings_forgets;
		k_read_fails = v == 1;   /* the owner read after the commit fails */
		read_fail = v == 2 ? 1u << O_SECTOR : 0;   /* the card's record can't be read */
		settings_fail = v == 3;   /* the defaults' write doesn't take */
		CHECK(ls_commit(NULL, &c) == 0, "a re-setup: auth_ok goes out");
		k_read_fails = false;
		settings_fail = 0;
		CHECK(settings_forgets == settings + 1 && set_ram.volume == 60, "the former owner's level gone before it");
		phone_sets_volume(45);   /* the new owner's phone, right after auth_ok */
		read_fail = 0;
		now_ms += 5000;
		mg_bk_setup_poll(now_ms);   /* the reconcile (a retry when it couldn't decide) */
		(void)storage();
		CHECK(holds(K_NEW) && set_ram.volume == 45 && settings_forgets == settings + 1 && !s_owner_pending,
		      v == 0 ? "the reconcile keeps the new owner's write"
		      : v == 1 ? "a failed owner read's retry keeps it"
		      : v == 2 ? "an unreadable card record's retry keeps it"
			       : "defaults that didn't take: the new owner's write stores the settings as theirs");
		boot();
		CHECK(set_ram.volume == 45 && settings_forgets == settings + 1 && mg_bk_setup_card_due() == 0,
		      "and a restart keeps it");
	}
}

/* A settings copy that can't be read is unknown, as the owner record is: nothing is decided, reset or written while it
 * lasts, and the retry reads both copies again. The case: a re-setup whose defaults' write doesn't take, the new
 * owner's first write that does, then a boot that can't read that copy. */
static void settings_unreadable_load(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	phone_sets_volume(30);
	settings_fail = 1;
	CHECK(ls_commit(NULL, &c) == 0 && set_ram.volume == 60, "B's re-setup, its defaults' write not taking");
	settings_fail = 0;
	phone_sets_volume(45);   /* B's first write: stored */
	int settings = settings_forgets, reloads = settings_reloads;
	settings_unreadable = true;
	boot();
	CHECK(set_ram.owner.kind == MG_OWNER_UNREADABLE && set_flash.volume == 45 && settings_forgets == settings &&
		      settings_reloads == reloads + 1 && s_owner_pending && mg_bk_setup_card_due() == 0,
	      "a copy that can't be read: unknown, read again once, nothing reset or written, held (the card is its own)");
	phone_sets_volume(50);
	CHECK(set_flash.volume == 45 && set_ram.volume == 50,
	      "a write meanwhile is applied, not stored over a copy that may be the newest");
	CHECK(mg_bk_setup_reset() == -2 && holds(K_NEW), "nor is a reset recorded: refused");
	now_ms += 2000;
	mg_bk_setup_poll(now_ms);
	CHECK(settings_reloads == reloads + 2 && settings_forgets == settings && set_flash.volume == 45 &&
		      set_ram.volume == 50,
	      "tried again while it still can't be read: the same, the level set meanwhile kept");
	settings_unreadable = false;
	now_ms += 2000;
	mg_bk_setup_poll(now_ms);
	CHECK(set_ram.volume == 45 && settings_forgets == settings && !s_owner_pending,
	      "both read: B's own level, nothing reset");

	/* unknown again, a re-setup's journal left open: the S1 reset and the app's clear are refused before anything
	 * changes, the journal included */
	settings_unreadable = true;
	boot();
	head_stays(1, 1);   /* the re-setup's journal end's erase fails once */
	mgls_credentials_t t = cred(K_3, "third");
	CHECK(ls_commit(NULL, &t) == 0 && journal() == 1 && mg_bk_setup_journal_open(), "a re-setup, its journal open");
	CHECK(mg_bk_setup_reset() == -2 && mg_bk_setup_clear() == -2 && holds(K_3) && journal() == 1 &&
		      mg_bk_setup_journal_open() && network_forgets == 0,
	      "the S1 reset and the app's clear refused before anything changes: the journal still open");
	settings_unreadable = false;
}

/* A set the boot couldn't load (a slot's read failed) stays unreadable until loaded again: a retry loads it as a boot
 * does, so once reads recover the owner is found, the card and the settings as they were. */
static void boot_unreadable_set(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	int wipes = card_wipes, settings = settings_forgets;
	char id[40];
	read_fault[0].n = 1;   /* the boot's load of slot 0 */
	boot();
	CHECK(!holds(K_OLD) && mg_bk_setup_card_due() == -1 && held, "the boot couldn't load the set: the card held");
	CHECK(mg_bk_setup_stored_node_id(id, sizeof(id)) == -1, "its flags unknown: no id, not one that names none (-1)");
	mg_bk_setup_poll(1000);
	CHECK(holds(K_OLD) && mg_bk_setup_card_due() == 0 && !s_owner_pending && card_wipes == wipes &&
		      settings_forgets == settings,
	      "a retry loads it: the same owner, nothing reset");
	CHECK(mg_bk_setup_stored_node_id(id, sizeof(id)) == -2, "read: a set that names none (-2)");

	/* not set up, the boot's load failing once: it counts as set up meanwhile; the retry's load finds no set, and the
	 * eyes and the advert are told */
	fresh();
	read_fault[0].n = 1;
	boot();
	CHECK(mg_bk_set_up() && s_owner_pending, "a store the boot couldn't read counts as set up");
	CHECK(mg_bk_setup_stored_node_id(id, sizeof(id)) == -1, "but names no id it could know (-1)");
	int links = link_changes, advs = adv_refreshes;
	mg_bk_setup_poll(1000);
	CHECK(!mg_bk_set_up() && link_changes == links + 1 && adv_refreshes == advs + 1,
	      "the retry's load finds no set: the eyes and the advert say not set up");
	CHECK(mg_bk_setup_stored_node_id(id, sizeof(id)) == -1, "no set: -1");
}

/* The S1 hold's reset: every saved network, then the set and its endpoints, as the ESP32's reset; the owner's settings
 * and card follow the set that stands (none). A journal that won't close, or a reset that can't be recorded, stop it
 * with everything as it was; from its record on it finishes, tried again until it does and finished by the next boot
 * after a power cut. A restart before the card is formatted, or a storage that didn't start, leaves the card another
 * owner's, formatted when the storage starts. A set that can't be read decides nothing. */
static void reset(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	uint32_t gen = mg_bk_setup_owner_gen();
	int networks = network_forgets, wipes = card_wipes, settings = settings_forgets, live = live_forgets;
	CHECK(mg_bk_setup_reset() == 0 && !mg_bk_set_up(), "the reset forgot the set");
	CHECK(network_forgets == networks + 1 && card_wipes == wipes + 1 && settings_forgets == settings + 1 &&
		      live_forgets == live + 1 && endpoint_forgets == 1,
	      "the networks, the card's files, the settings, the endpoints");
	CHECK(set_up_at_network_forget && !set_up_at_card_wipe && mg_bk_setup_card_due() == 0,
	      "the networks while the set stood, the card once it had gone");
	CHECK(mg_bk_setup_owner_gen() != gen && no_network(), "the owner changed, no network left");

	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	card_later = 1;
	wipes = card_wipes;
	CHECK(mg_bk_setup_reset() == 0 && card_wipes == wipes && mg_bk_setup_card_due() == 1,
	      "a reset whose card isn't formatted yet");
	boot();
	CHECK(mg_bk_setup_card_due() == 1, "a restart: still another owner's card");
	CHECK(storage() == 1 && mg_bk_setup_card_due() == 0, "formatted when the storage starts");
	card_later = 0;

	/* networks that don't go once the reset is recorded: not done, the set proves nothing and no setup commits; tried
	 * again until it's done. A restart meanwhile finishes it at boot, Wi-Fi off for that boot if it can't. */
	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	phone_sets_volume(33);   /* the owner's own level */
	network_fail = 1;
	wipes = card_wipes, settings = settings_forgets;
	CHECK(mg_bk_setup_reset() == -1 && holds(K_OLD) && proves_nothing() && mg_bk_setup_unpair_pending() &&
		      unpair_marked() == 1,
	      "networks that don't go: not done, recorded, the set proves nothing");
	CHECK(ls_commit(NULL, &c) == -5 && holds(K_OLD), "no setup commits meanwhile");
	unpair_retry();
	CHECK(mg_bk_setup_unpair_pending() && holds(K_OLD), "tried again while they still don't go: not done");
	network_fail = 0;
	unpair_retry();
	CHECK(!mg_bk_setup_unpair_pending() && !mg_bk_set_up() && no_network() && unpair_marked() == 0 &&
		      card_wipes == wipes + 1 && settings_forgets == settings + 1 && set_ram.volume != 33,
	      "once they go: the networks, the set, the card and the settings, the record cleared");

	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	network_fail = 1;
	CHECK(mg_bk_setup_reset() == -1 && holds(K_OLD), "a reset cut short before its networks went");
	network_fail = 0;
	boot();   /* a power cut */
	CHECK(!mg_bk_set_up() && no_network() && !mg_bk_setup_unpair_pending() && unpair_marked() == 0 &&
		      s_cfg.wifi == MGLS_WIFI_OPTIONAL,
	      "the next boot finished it before Wi-Fi");
	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	network_fail = 1;
	CHECK(mg_bk_setup_reset() == -1, "cut short again");
	boot();
	CHECK(holds(K_OLD) && proves_nothing() && mg_bk_setup_unpair_pending() && s_cfg.wifi == MGLS_WIFI_NONE,
	      "a boot whose wipe doesn't take either: the set proves nothing, no Wi-Fi this boot");
	network_fail = 0;
	now_ms += 1000;
	mg_bk_setup_poll(now_ms);
	CHECK(!mg_bk_set_up() && no_network() && !mg_bk_setup_unpair_pending(), "tried again: done");
	settings = settings_forgets;

	head_stays(1, 2);   /* the re-setup's header erase at its start; its end's and the reset's fail */
	CHECK(ls_commit(NULL, &c) == 0 && journal() == 1, "a re-setup that stood, its journal left open");
	wipes = card_wipes;
	CHECK(mg_bk_setup_reset() == -2 && holds(K_NEW) && card_wipes == wipes,
	      "a journal that won't close: the reset stops, the set stays");
	CHECK(mg_bk_setup_reset() == 0 && !mg_bk_set_up() && journal() == 0 && card_wipes == wipes + 1,
	      "it closes: the reset goes, the card with it");

	/* the reset is recorded first (its mark, a reset's), its owners after the credentials, before the clear: an owner
	 * record that doesn't take (the card's, then the settings') doesn't keep it: done once the credentials are gone,
	 * with the storage fault (no setup this boot); the next boot's owner check resets what's left */
	for (int which = 0; which < 2; which++) {
		CHECK(ls_commit(NULL, &o) == 0, "set up again");
		phone_sets_volume(36);
		if (which == 0) {
			write_fail = 1u << O_SECTOR;
		} else {
			settings_fail = 1;
		}
		networks = network_forgets, wipes = card_wipes;
		CHECK(mg_bk_setup_reset() == 0 && unpaired() && network_forgets == networks + 1 &&
			      mg_bk_setup_storage_fault() && ls_commit(NULL, &o) == -5,
		      which == 0 ? "the card's record doesn't take: done, a storage fault, no setup"
				 : "the settings' don't: the same");
		write_fail = 0;
		settings_fail = 0;
		boot();
		CHECK(unpaired() && !mg_bk_setup_storage_fault() && card_wipes > wipes && set_ram.volume == 60,
		      "the next boot: the settings and the card go, the fault gone");
	}

	/* a power cut right after the mark (its second copy and the networks failing, so nothing else took): the next
	 * boot finishes the whole reset, the settings and the card with it, since the mark says it's a reset's */
	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	phone_sets_volume(36);
	erase_fault[U_COPY_B].n = 1;
	network_fail = 1;   /* the networks fail too, so the set and the endpoints wait */
	networks = network_forgets, wipes = card_wipes;
	CHECK(mg_bk_setup_reset() == -1 && unpair_marked() == 1 && holds(K_OLD) && network_forgets == networks &&
		      set_flash.volume == 36 && set_flash.owner.kind == MG_OWNER_SET && card_wipes == wipes,
	      "a reset cut right after its mark: nothing of the owner's gone yet");
	memset(erase_fault, 0, sizeof(erase_fault));
	network_fail = 0;
	boot();
	CHECK(unpaired() && card_wipes == wipes + 1 && set_ram.volume == 60 && set_flash.owner.kind == MG_OWNER_NONE,
	      "the next boot: the whole reset done, the settings and the card with it");

	/* not set up, the card and the settings no one's: the reset still clears what was put there meanwhile */
	CHECK(mg_bk_setup_reset() == 0 && !mg_bk_set_up(), "reset");
	settings = settings_forgets, wipes = card_wipes;
	CHECK(mg_bk_setup_card_due() == 0, "the card no one's");
	CHECK(mg_bk_setup_reset() == 0 && settings_forgets == settings + 1 && card_wipes == wipes + 1 &&
		      mg_bk_setup_card_due() == 0,
	      "a reset with no set: the settings and the card go all the same");
	card_later = 1;
	wipes = card_wipes;
	CHECK(mg_bk_setup_reset() == 0 && card_wipes == wipes && mg_bk_setup_card_due() == 1, "one not formatted yet");
	boot();
	CHECK(mg_bk_setup_card_due() == 1 && storage() == 1, "a restart: still due, formatted when the storage starts");
	card_later = 0;

	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	read_fail = 1u << 0 | 1u << 1;
	settings = settings_forgets, wipes = card_wipes;
	boot();
	CHECK(mg_bk_setup_card_due() == -1 && settings_forgets == settings && card_wipes == wipes,
	      "a set that can't be read: whose card it is isn't known, nothing is reset");
	read_fail = 0;
	CHECK(mg_bk_setup_reset() == 0 && !mg_bk_set_up() && card_wipes == wipes + 1 && settings_forgets == settings + 1,
	      "a reset once it reads: the card and the settings go");
}

/* A journal a successful commit couldn't close (its header's erase failed) holds the networks from before it: the S1
 * reset and the app's clear end it with the networks, so no boot puts them back. A record that didn't load at boot is
 * erased in place: the reset and the clear still go. */
static void reset_leaves_no_network(void)
{
	for (int clear = 0; clear < 2; clear++) {
		fresh();
		mgls_credentials_t o = cred(K_OLD, "old");
		CHECK(ls_commit(NULL, &o) == 0, "the first setup");
		head_stays(1, 1);   /* the header's erase at the journal's end, once */
		mgls_credentials_t c = cred(K_NEW, "new");
		CHECK(ls_commit(NULL, &c) == 0 && mg_bk_setup_journal_open() && journal() == 1,
		      "a re-setup that stood, its journal left open");
		CHECK((clear ? mg_bk_setup_clear() : mg_bk_setup_reset()) == 0 && !mg_bk_set_up(),
		      clear ? "the app's clear" : "the S1 reset");
		CHECK(no_network() && !mg_bk_setup_journal_open(), "no network, and the journal's copies gone");
		boot();
		CHECK(no_network() && !mg_bk_set_up(), "none comes back at the next boot");
	}
	for (int clear = 0; clear < 2; clear++) {
		fresh();
		mgls_credentials_t o = cred(K_OLD, "old");
		CHECK(ls_commit(NULL, &o) == 0, "the first setup");
		load_fails = 2;
		boot();
		CHECK(!wifi_record && mg_bk_set_up(), "the record didn't load");
		CHECK((clear ? mg_bk_setup_clear() : mg_bk_setup_reset()) == 0 && !mg_bk_set_up(),
		      clear ? "the app's clear still goes" : "the S1 reset still goes");
		CHECK(at(MG_BK_WIFI_SECTOR) == 0xFF && at(MG_BK_WIFI_SECTOR + 1) == 0xFF, "the record erased in place");
	}
}

/* A journal left open names the set its commit stored, whether the commit left it open or a boot's recovery couldn't
 * close it: no refreshed pair is stored meanwhile (the next boot would take the set for another and put the networks
 * from before the commit back under it). The boot that closes it keeps the set with its own network, and a refresh
 * stores again. */
static void refresh_with_journal_open(void)
{
	for (int at_boot = 0; at_boot < 2; at_boot++) {
		fresh();
		mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
		CHECK(ls_commit(NULL, &o) == 0, "the first setup");
		head_stays(1, 1);   /* the header's erase at the journal's end, once */
		CHECK(ls_commit(NULL, &c) == 0 && mg_bk_setup_journal_open() && journal() == 1 &&
			      at(MG_BK_WIFI_SECTOR + wifi_cur) == 'n',
		      "a re-setup that stood, its journal left open");
		if (at_boot) {
			head_stays(0, 1);   /* and at the boot's */
			boot();
			CHECK(mg_bk_setup_journal_open() && journal() == 1 && holds(K_NEW) && s_cfg.wifi == MGLS_WIFI_NONE,
			      "a boot whose journal doesn't close: still open, Wi-Fi off");
		}
		CHECK(mg_bk_setup_store_pair("access2", "refresh2", mg_bk_setup_seq()) == -1, "a token refresh is refused");
		boot();
		CHECK(holds(K_NEW) && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'n' && journal() == 0 && !mg_bk_setup_journal_open(),
		      "the boot that closes it: the new set with its own network");
		CHECK(mg_bk_setup_store_pair("access2", "refresh2", mg_bk_setup_seq()) == 0, "then a refresh stores");
		boot();
		CHECK(holds(K_NEW) && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'n' && journal() == 0, "and the set boots with it");
	}
}

/* Every unpair and reset forgets every saved network and a trial's records before the set, as the ESP32's unpairs:
 * a Forget (Muse's unpair, a revoked refresh, mg.clear), Link setup's unpair, the app's clear (the S1 reset: reset()).
 * Each wipes the card's files and the settings as the reset does, as the ESP32's owner-data wipe: the owner's data
 * follows the set, so it goes once the set has. A journal left open closes first, so no boot puts its old networks
 * back or mistakes the unpair for an undone commit; one that won't close stops the unpair with the set as it was.
 * With no set there's no owner's data to wipe. A power cut part way, before its networks went or after, leaves its
 * record, and the next boot finishes it. */
static void unpairs(void)
{
	uint8_t k[32];
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new"), t = cred(K_3, "third");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	int resets = proof_resets, forgets = endpoint_forgets, wipes = card_wipes, settings = settings_forgets;
	CHECK(mg_bk_setup_forget() == 0 && !mg_bk_set_up() && proof_resets > resets && endpoint_forgets == forgets + 1,
	      "a Forget unpaired it");
	CHECK(card_wipes == wipes + 1 && settings_forgets == settings + 1 && !set_up_at_card_wipe && network_forgets == 1 &&
		      set_up_at_network_forget && no_network() && unpair_marked() == 0,
	      "the networks while the set stood, then the card and the settings once it had gone, the record cleared");

	/* each path: Muse's unpair, a revoked refresh, Link setup's unpair, the app's clear */
	for (int path = 0; path < 4; path++) {
		mgls_credentials_t n = cred_named(K_OLD, "old");
		CHECK(ls_commit(NULL, &n) == 0 && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'o', "set up again, its network saved");
		int networks = network_forgets;
		wipes = card_wipes;
		int rc = path == 0   ? mg_bk_setup_unpaired(mg_bk_setup_owner_gen())
			 : path == 1 ? mg_bk_setup_revoke("refresh")
			 : path == 2 ? ls_erase(NULL)
				     : mg_bk_setup_clear();
		CHECK(rc == 0 && !mg_bk_set_up() && network_forgets == networks + 1 && set_up_at_network_forget &&
			      no_network() && card_wipes == wipes + 1 && unpair_marked() == 0,
		      path == 0   ? "Muse's unpair: the networks, the set, then the card"
		      : path == 1 ? "a revoked refresh: the same"
		      : path == 2 ? "Link setup's unpair: the same"
				  : "the app's clear: the same");
	}

	/* a power cut part way through a Forget: before its networks went, and after them before the set did */
	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	network_fail = 1;
	CHECK(mg_bk_setup_forget() == -1 && holds(K_OLD) && unpair_marked() == 1, "cut short before its networks went");
	network_fail = 0;
	boot();
	CHECK(!mg_bk_set_up() && no_network() && unpair_marked() == 0 && !mg_bk_setup_unpair_pending(),
	      "the next boot finished it");
	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	erase_fault[0].n = erase_fault[1].n = 2;
	write_fail = 1u << 0 | 1u << 1;
	CHECK(mg_bk_setup_forget() == -1 && holds(K_OLD) && no_network() && proves_nothing(),
	      "cut short after its networks, before the set went");
	memset(erase_fault, 0, sizeof(erase_fault));
	write_fail = 0;
	boot();
	CHECK(!mg_bk_set_up() && no_network() && unpair_marked() == 0 && !mg_bk_setup_unpair_pending(),
	      "the next boot finished it");

	wipes = card_wipes, settings = settings_forgets;
	CHECK(mg_bk_setup_forget() == 0 && card_wipes == wipes && settings_forgets == settings,
	      "an unpair with no set has no owner's data to wipe");

	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	head_stays(1, 3);
	CHECK(ls_commit(NULL, &c) == 0 && journal() == 1, "a re-setup that stood, its journal left open");
	CHECK(mg_bk_setup_forget() == -2 && holds(K_NEW) && mg_bk_setup_proof_key(k),
	      "a journal that won't close: the Forget changes nothing, the set still proves");
	CHECK(ls_erase(NULL) != 0 && holds(K_NEW), "nor does Link setup's unpair");
	CHECK(mg_bk_setup_forget() == 0 && journal() == 0 && !mg_bk_set_up(), "it closes: the unpair goes");

	/* the re-setup's card wipe not done yet, an unpair, a restart before the storage formats: the journal is gone, so
	 * no boot takes the unpair for an undone re-setup; the card stays another owner's whoever sets it up next */
	CHECK(ls_commit(NULL, &o) == 0, "set up again");
	head_stays(1, 1);
	card_later = 1;
	CHECK(ls_commit(NULL, &c) == 0 && journal() == 1 && mg_bk_setup_card_due() == 1,
	      "a re-setup that stood, its journal left open, its card not formatted yet");
	CHECK(mg_bk_setup_forget() == 0 && !mg_bk_set_up() && journal() == 0 && !mg_bk_setup_journal_open() &&
		      at(J_COPY) == 0xFF,
	      "an unpair closes the journal first");
	boot();
	CHECK(no_network() && mg_bk_setup_card_due() == 1, "a restart: no network back, the card still another owner's");
	CHECK(ls_commit(NULL, &t) == 0 && mg_bk_setup_card_due() == 1, "set up by someone else");
	CHECK(storage() == 1 && mg_bk_setup_card_due() == 0, "the card formatted for them when the storage starts");
	card_later = 0;
}

/* ---- an unpair's record (sectors 11-12) ---- */

/* The board after a first setup with its network ('o'), the card and the settings its owner's. */
static void set_up_once(void)
{
	fresh();
	mgls_credentials_t o = cred_named(K_OLD, "old");
	CHECK(ls_commit(NULL, &o) == 0 && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'o' && mg_bk_setup_card_due() == 0,
	      "set up, its network saved");
}


/* A write failure, or a power cut right after it, at every step of an unpair: before the first copy of its mark is
 * whole, refused with everything as it was (the set proves, its network stays, a boot finds no unpair); the second copy
 * not taking doesn't keep it (done at once, a storage fault); from then on not done, and the next boot (the fault
 * gone) finishes it. */
static void unpair_cuts(void)
{
	static const struct {
		const char *what;
		int erase_sector, erase_skip, write_sector, slots, networks, endpoints;
	} f[] = {
		/* slots 2: the set's slots won't erase or take zeros, and can't be read after (the store's -2) */
		{"the mark's first copy doesn't erase", J_COPY, 0, -1, 0, 0, 0},
		{"the mark's first copy doesn't write", -1, 0, J_COPY, 0, 0, 0},
		{"the second copy doesn't erase", J_COPY + 1, 0, -1, 0, 0, 0},
		{"the second copy doesn't write", -1, 0, J_COPY + 1, 0, 0, 0},
		{"the networks don't go", -1, 0, -1, 0, 1, 0},
		{"the set doesn't go", -1, 0, -1, 1, 0, 0},
		{"the set doesn't go, its slots unreadable after: -1 all the same", -1, 0, -1, 2, 0, 0},
		{"the endpoints don't go", -1, 0, -1, 0, 0, 1},
		/* the clear's: its erase fails and so do the zeros after it (each sector's first erase and write, the mark's,
		 * take) */
		{"the clear's erase of the second copy fails", J_COPY + 1, 1, -1, 0, 0, 0},
		{"the clear's erase of the first copy fails", J_COPY, 1, -1, 0, 0, 0},
	};
	for (size_t i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
		set_up_once();
		bool refused = i < 2, faulted = i == 2 || i == 3;
		if (f[i].erase_sector >= 0) {
			erase_fault[f[i].erase_sector].skip = f[i].erase_skip;
			erase_fault[f[i].erase_sector].n = faulted ? 2 : 1;
			if (f[i].erase_skip) {
				write_fault[f[i].erase_sector].skip = 1;
				write_fault[f[i].erase_sector].n = 1000;
			}
		}
		if (f[i].write_sector >= 0) {
			write_fail = 1u << f[i].write_sector;
		}
		if (f[i].slots) {
			erase_fault[0].n = erase_fault[1].n = 2;
			write_fail = 1u << 0 | 1u << 1;
			read_fail = f[i].slots > 1 ? 1u << 0 | 1u << 1 : 0;
		}
		network_fail = f[i].networks;
		endpoint_fail = f[i].endpoints;
		int rc = mg_bk_setup_forget();
		CHECK(refused ? rc == -2 && holds(K_OLD) && unpair_marked() == 0 && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'o'
		      : faulted ? rc == 0 && unpaired() && mg_bk_setup_storage_fault()
				: rc == -1 && unpair_marked() == 1 && (proves_nothing() || !mg_bk_set_up()),
		      f[i].what);
		memset(write_fault, 0, sizeof(write_fault));
		memset(erase_fault, 0, sizeof(erase_fault));
		write_fail = read_fail = 0;
		network_fail = endpoint_fail = 0;
		boot();   /* a power cut */
		uint8_t k[32];
		CHECK(refused ? holds(K_OLD) && mg_bk_setup_proof_key(k) && !mg_bk_setup_unpair_pending() &&
					s_cfg.wifi == MGLS_WIFI_OPTIONAL && at(MG_BK_WIFI_SECTOR + wifi_cur) == 'o'
			      : unpaired() && s_cfg.wifi == MGLS_WIFI_OPTIONAL,
		      refused ? "a boot: nothing changed, the set proves" : "a boot: finished");
	}
}

/* A store slot a cut erase left torn (its header gone, its tokens still there) holds no set the store loads, but the
 * unpair isn't done until both slots read back clean: with the slot's erase and the zeros failing, the boot's resume
 * keeps the mark (the set proves nothing); once the erase takes, it's done. One whose zeros take is clean too. */
static void unpair_torn_slot(void)
{
	for (int zeros = 0; zeros < 2; zeros++) {
		set_up_once();
		int slot = s_store.cur;
		CHECK(slot >= 0, "the set in a slot");
		memset(flash + (uint32_t)slot * SECTOR, 0xFF, MGLSS_HDR_LEN);   /* the header gone, the tokens left */
		CHECK(mark_write(U_COPY_A, false) == 0, "an unpair recorded (cut while its set's slot was erased)");
		erase_fault[slot].n = 1000;
		write_fail = zeros ? 0 : 1u << 0 | 1u << 1;
		boot();
		CHECK(!mg_bk_set_up(), "no set the store loads");
		if (zeros) {
			CHECK(unpaired() && flash[(uint32_t)slot * SECTOR + SECTOR - 1] == 0, "the zeros take: clean, done");
			memset(erase_fault, 0, sizeof(erase_fault));
			continue;
		}
		bool tokens = false;
		for (uint32_t i = MGLSS_HDR_LEN; i < SECTOR && !tokens; i++) {
			tokens = flash[(uint32_t)slot * SECTOR + i] != 0xFF;
		}
		CHECK(tokens && unpair_marked() == 1 && mg_bk_setup_unpair_pending(),
		      "its erase and zeros fail: the mark stays, the tokens still on flash");
		unpair_retry();
		CHECK(unpair_marked() == 1, "a retry that still fails: the mark stays");
		memset(erase_fault, 0, sizeof(erase_fault));
		write_fail = 0;
		unpair_retry();
		CHECK(unpaired() && slots_clean(), "the erase takes: done, both slots clean");
	}
}

/* The mark's first copy, read back, is durable: from it on the live station joins nothing (mg_wifi_hold) and the
 * credentials go whatever the second copy does. A storage fault that doesn't let the unpair rewrite its flash (sector
 * 12, its mark's second copy; on a reset the settings too) doesn't keep it: once the networks, the set and the
 * endpoints read back clean it's done (the second copy erased, the first cleared), released, with the storage fault
 * shown and no setup committing for this boot; the next boot tries the flash again. */
static void unpair_holds_radio(void)
{
	for (int reset = 0; reset < 2; reset++) {
		set_up_once();
		phone_sets_volume(36);
		write_fail = 1u << U_COPY_B;   /* sector 12 takes no write: the second copy never does */
		settings_fail = reset;          /* and on a reset, the settings can't be written either */
		int forgets = endpoint_forgets, holds_before = wifi_holds;
		mgls_credentials_t n = cred_named(K_NEW, "new");
		int rc = reset ? mg_bk_setup_reset() : mg_bk_setup_forget();
		CHECK(rc == 0 && unpaired() && !wifi_held && wifi_holds == holds_before + 1 && slots_clean() &&
			      endpoint_forgets == forgets + 1 && mg_bk_setup_storage_fault(),
		      reset ? "a reset whose second copy and settings can't be written: done, the storage fault"
			    : "a Forget whose second copy can't be written: done, released, the storage fault");
		CHECK(ls_commit(NULL, &n) == -5 && !mg_bk_set_up(), "a setup after it, this boot: refused");
		write_fail = 0;
		settings_fail = 0;
		boot();
		CHECK(unpaired() && !mg_bk_setup_storage_fault() && ls_commit(NULL, &n) == 0 && holds(K_NEW),
		      "the next boot, the flash taking writes: a setup commits");
	}
}

/* A power cut at every point of the mark's copies finishes the unpair at the next boot: the first copy alone (nothing
 * else done), and the first with the second partly written (its erase done, its write cut). The credentials gone with
 * no second copy: unpair_holds_radio. */
static void unpair_copy_cuts(void)
{
	for (int cut = 0; cut < 2; cut++) {
		set_up_once();
		int wipes = card_wipes;
		CHECK(mark_write(U_COPY_A, false) == 0, "the first copy written, read back");
		if (cut == 1) {
			umark_t m = umark(false);
			memset(flash + U_COPY_B * SECTOR, 0xFF, SECTOR);
			memcpy(flash + U_COPY_B * SECTOR, &m, sizeof(m.magic));   /* the second copy cut after its magic */
		}
		boot();
		CHECK(unpaired() && card_wipes == wipes + 1,
		      cut == 0 ? "the first copy alone: the next boot finishes it" : "a second copy cut partway: the same");
	}
}

/* While an unpair is under way, whose card it is isn't decided: the storage holds it from the record on, and the
 * owner record (sector 14) isn't written by the card's check, a format that was under way included; once the unpair is
 * done the card goes, once. A repeated unpair meanwhile writes nothing (the mark, sector 14 or the settings) and says
 * it's under way; a reset makes it a reset's (its reset word programmed in both copies, none erased; its owners come
 * after the credentials), and a second reset writes nothing more. */
static void unpair_card_and_repeats(void)
{
	set_up_once();
	uint8_t rec[SECTOR];
	int asks = storage_asks, wipes = card_wipes;
	network_fail = 1;
	CHECK(mg_bk_setup_forget() == -1 && storage_asks == asks + 1 && held && card_wipes == wipes,
	      "recorded: the storage holds the card");
	memcpy(rec, flash + O_SECTOR * SECTOR, SECTOR);
	CHECK(mg_bk_setup_card_due() == -1 && storage() == -1 && card_wipes == wipes, "a check meanwhile: undecided, held");
	CHECK(mg_bk_setup_card_formatted() == -1 && !memcmp(rec, flash + O_SECTOR * SECTOR, SECTOR),
	      "a format that was under way: its owner isn't written");
	int ea = erases[U_COPY_A], eb = erases[U_COPY_B], settings = settings_forgets;
	mg_owner_t sowner = set_flash.owner;
	CHECK(mg_bk_setup_forget() == -1 && ls_erase(NULL) != 0 && mg_bk_setup_unpaired(mg_bk_setup_owner_gen()) == -1,
	      "a repeated unpair: under way");
	CHECK(erases[U_COPY_A] == ea && erases[U_COPY_B] == eb && !memcmp(rec, flash + O_SECTOR * SECTOR, SECTOR) &&
		      settings_forgets == settings && !memcmp(&set_flash.owner, &sowner, sizeof(sowner)) && unpair_marked() == 1,
	      "nothing written: the mark, the card's record and the settings as they were");
	bool ra, rb;
	CHECK(mg_bk_setup_reset() == -1 && erases[U_COPY_A] == ea && erases[U_COPY_B] == eb &&
		      mark_copy(U_COPY_A, &ra) == 1 && ra && mark_copy(U_COPY_B, &rb) == 1 && rb &&
		      !memcmp(&set_flash.owner, &sowner, sizeof(sowner)),
	      "a reset over it: both copies a reset's, none erased, its owners not yet (the networks first)");
	memcpy(rec, flash + O_SECTOR * SECTOR, SECTOR);
	CHECK(mg_bk_setup_reset() == -1 && erases[U_COPY_A] == ea && !memcmp(rec, flash + O_SECTOR * SECTOR, SECTOR),
	      "a second reset: nothing more written");
	network_fail = 0;
	unpair_retry();
	CHECK(unpaired() && card_wipes == wipes + 1 && !held && mg_bk_setup_card_due() == 0,
	      "done: the card goes once, recorded as no one's");
}

/* A reset while an unpair is under way covers it, as main's ESP32 runs a queued factory reset over a pending unpair: an
 * unpair under way on a gadget with no set leaves the settings set by hand and the card as they are; an S1 reset over
 * one makes it a reset's, and they go too. */
static void unpair_reset_over(void)
{
	for (int reset = 0; reset < 2; reset++) {
		fresh();   /* no set; the card and the settings no one's */
		set_ram.volume = 41;   /* set by hand */
		(void)settings_store();
		int wipes = card_wipes;
		network_fail = 1;
		CHECK(mg_bk_setup_forget() == -1 && unpair_marked() == 1, "an unpair with no set, its networks not gone");
		if (reset) {
			bool r;
			CHECK(mg_bk_setup_reset() == -1 && mark_copy(U_COPY_A, &r) == 1 && r, "an S1 reset over it");
		}
		network_fail = 0;
		unpair_retry();
		CHECK(unpaired() && (reset ? set_ram.volume == 60 && card_wipes == wipes + 1
					   : set_ram.volume == 41 && card_wipes == wipes),
		      reset ? "done as a reset: the settings and the card go" : "done as an unpair: they stay");
	}
}

/* The mark's kind (a reset's or not) is settled only from what reads: a whole copy that's a reset's makes it a reset,
 * and a plain unpair needs both copies read with neither a reset's. With a copy unreadable beside a plain one the kind
 * is unknown: the credentials go, but neither copy is written and the owners and the clear wait, read again with the
 * backoff. Each case on a gadget with no set and settings set by hand (a reset's owners would reset them). */
static void hand_set(void)
{
	fresh();
	set_ram.volume = 41;
	(void)settings_store();
}

static void unpair_kind(void)
{
	/* a copy unreadable, the other plain: unknown until it reads, whatever the unreadable one holds (an upgrade can
	 * program one copy and lose power before the other); then a plain unpair keeps the hand-set data, and a reset
	 * found in the copy that read late takes them */
	for (int a_reset = 0; a_reset < 2; a_reset++) {
		hand_set();
		int wipes = card_wipes;
		CHECK(mark_write(U_COPY_A, a_reset) == 0 && mark_write(U_COPY_B, false) == 0,
		      a_reset ? "an unpair made a reset's in A only" : "a plain unpair recorded, both copies");
		read_fail = 1u << U_COPY_A;
		boot();
		int ea = erases[U_COPY_A], eb = erases[U_COPY_B];
		uint8_t net = at(MG_BK_WIFI_SECTOR + wifi_cur);
		CHECK(mg_bk_setup_unpair_pending() && !s_kind_known && (net == '-' || net == 0xFF) &&
			      s_cfg.wifi == MGLS_WIFI_NONE,
		      "A unreadable, B plain: under way, its kind unknown, the networks gone all the same");
		for (int i = 0; i < 3; i++) {
			unpair_retry();
		}
		CHECK(mg_bk_setup_unpair_pending() && !s_kind_known && erases[U_COPY_A] == ea && erases[U_COPY_B] == eb &&
			      set_flash.volume == 41 && set_flash.owner.kind != MG_OWNER_RESET && card_wipes == wipes,
		      "three retries: neither copy written, no owners, still under way");
		read_fail = 0;
		unpair_retry();
		CHECK(unpaired() && (a_reset ? set_ram.volume == 60 && card_wipes == wipes + 1
					     : set_ram.volume == 41 && card_wipes == wipes),
		      a_reset ? "A reads, a reset's: done as a reset, the settings and the card gone"
			      : "A reads, plain: done as an unpair, the hand-set settings and card kept");
	}

	/* a copy unreadable, the other a reset's: a reset, known at once; its owners recorded, its clear waits for the
	 * unreadable copy to read back clean; then done, the settings and the card gone */
	hand_set();
	int wipes = card_wipes;
	CHECK(mark_write(U_COPY_A, false) == 0 && mark_write(U_COPY_B, true) == 0, "an unpair made a reset's in B only");
	read_fail = 1u << U_COPY_A;
	boot();
	CHECK(mg_bk_setup_unpair_pending() && s_kind_known && s_mark_reset && set_ram.volume == 60 &&
		      mg_bk_setup_card_due() == -1 && card_wipes == wipes,
	      "A unreadable, B a reset's: a reset, its owners recorded (the settings follow at once), the card held");
	read_fail = 0;
	unpair_retry();
	CHECK(unpaired() && set_ram.volume == 60 && card_wipes == wipes + 1, "A reads: done as a reset, both gone");

	/* both read, different: a reset; the plain copy made a reset's too (before anything else is done) */
	for (int which = 0; which < 2; which++) {
		hand_set();
		wipes = card_wipes;
		CHECK(mark_write(U_COPY_A, which == 0) == 0 && mark_write(U_COPY_B, which == 1) == 0,
		      which == 0 ? "A a reset's, B plain" : "A plain, B a reset's");
		network_fail = 1;
		boot();
		bool ra, rb;
		CHECK(mg_bk_setup_unpair_pending() && s_kind_known && s_mark_reset && mark_copy(U_COPY_A, &ra) == 1 && ra &&
			      mark_copy(U_COPY_B, &rb) == 1 && rb,
		      "a reset: both copies a reset's now");
		network_fail = 0;
		unpair_retry();
		CHECK(unpaired() && set_ram.volume == 60 && card_wipes == wipes + 1, "done as a reset");
	}
}

/* The pinned SDK's erase reports success without checking: an erase that leaves a sector as it was is found by reading
 * it back, and the sector is programmed to zeros. A set's slot (store_erase), the clear's copy (copy_erase), and the
 * journal's copies at a commit's close (journal_end) each end clean. */
static void silent_erases(void)
{
	set_up_once();
	int slot = s_store.cur;
	erase_silent[slot].n = 1000;
	CHECK(mg_bk_setup_forget() == 0 && unpaired() && flash[(uint32_t)slot * SECTOR + 100] == 0,
	      "the set's slot: its erase did nothing, the zeros took, done");

	set_up_once();
	erase_silent[U_COPY_B].skip = 1;   /* the second copy's write takes; the clear's erase of it does nothing */
	erase_silent[U_COPY_B].n = 1;
	CHECK(mg_bk_setup_forget() == 0 && unpaired() && flash[(uint32_t)U_COPY_B * SECTOR] == 0,
	      "the clear's copy: zeroed, done");

	fresh();
	erase_silent[J_COPY].skip = 1;   /* the journal's copy at the commit's start takes; its close's erase does nothing */
	erase_silent[J_COPY].n = 1;
	mgls_credentials_t o = cred_named(K_OLD, "old");
	CHECK(ls_commit(NULL, &o) == 0 && holds(K_OLD) && journal() == 0 && copy_clean(J_COPY) && copy_clean(J_COPY + 1),
	      "a commit's journal: its copies cleared (zeroed), the set stands");
}

/* A record that didn't load is cleared in place at an unpair, both copies read back: a copy whose erase reports
 * success and does nothing (either one) is zeroed; with its zeros failing too, the networks step and the mark stay
 * until they take. */
static void unloaded_record_silent(void)
{
	for (int c = 0; c < 2; c++) {
		set_up_once();
		load_fails = 1;
		boot();
		int t = MG_BK_WIFI_SECTOR + c;
		CHECK(!mg_bk_wifi_record() && at(t) != 0xFF && at(t) != 0, "a record that didn't load, the copy holding one");
		erase_silent[t].n = 1000;
		write_fault[t].n = 1000;
		CHECK(mg_bk_setup_forget() == -1 && unpair_marked() == 1 && at(t) != 0xFF && at(t) != 0,
		      "its erase does nothing and its zeros fail: not done, the mark kept");
		memset(write_fault, 0, sizeof(write_fault));
		unpair_retry();
		CHECK(unpaired() && copy_clean(MG_BK_WIFI_SECTOR) && copy_clean(MG_BK_WIFI_SECTOR + 1) && at(t) == 0,
		      "the zeros take: done, both copies clean");
		memset(erase_silent, 0, sizeof(erase_silent));
	}
}

/* Making the mark's copies agree never erases the copy that carries the reset before another one does: B a reset's
 * (whole, or its reset word a cut left partly programmed) beside a plain A, with the writes that would carry it
 * failing, or B's read failing right after the kind is known: the boot finishes it as a reset (its owners recorded
 * before the clear), with the storage fault for the copy that didn't take. */
static void unpair_reset_kept(void)
{
	for (int fault = 0; fault < 2; fault++) {
		hand_set();
		int wipes = card_wipes;
		CHECK(mark_write(U_COPY_A, false) == 0 && mark_write(U_COPY_B, fault == 1) == 0, "A plain, B");
		if (fault == 0) {
			flash[U_COPY_B * SECTOR + offsetof(umark_t, reset)] = 0;   /* B's reset word partly programmed */
			write_fault[U_COPY_A].n = write_fault[U_COPY_B].n = 1000;    /* the normalizing writes fail */
		} else {
			read_fault[U_COPY_B].skip = 1;   /* B reads for the kind, then fails both tries */
			read_fault[U_COPY_B].n = 2;
			write_fault[U_COPY_B].n = 1000;   /* a rewrite of B wouldn't take */
		}
		boot();
		CHECK(unpaired() && set_ram.volume == 60 && card_wipes == wipes + 1 && mg_bk_setup_storage_fault(),
		      fault == 0 ? "B's reset partly programmed, the writes failing: done as a reset, the storage fault"
				 : "B's read failing after the kind: the same");
		memset(write_fault, 0, sizeof(write_fault));
		memset(read_fault, 0, sizeof(read_fault));
	}
}

/* The journal's header whose erase does nothing is programmed to zeros (no header reads as one), so the journal
 * closes and a later unpair goes. A copy-back whose erase does nothing has every chunk read back, a blank one too: a
 * record left past the copy's first chunk keeps the journal open (Wi-Fi off) until a boot puts it back. */
static void journal_silent(void)
{
	set_up_once();
	mgls_credentials_t n = cred_named(K_NEW, "new");
	erase_silent[J_HEAD].skip = 1;   /* the re-setup's start erases; every later erase of the header does nothing */
	erase_silent[J_HEAD].n = 1000;
	CHECK(ls_commit(NULL, &n) == 0 && holds(K_NEW) && journal() == 0 && at(J_HEAD) == 0,
	      "a re-setup whose header erase does nothing: zeroed, the journal closed");
	CHECK(mg_bk_setup_forget() == 0 && unpaired(), "an unpair after it goes");
	memset(erase_silent, 0, sizeof(erase_silent));

	set_up_once();
	mgls_credentials_t other = cred_named(K_NEW, "new");
	CHECK(journal_begin(&other) == 0 && journal() == 1, "a commit's journal for another set, the old set stored");
	memset(flash + J_COPY * SECTOR + 256, 0xFF, 256);   /* the copy's record ends in its first chunk */
	CHECK(flash[MG_BK_WIFI_SECTOR * SECTOR + 300] != 0xFF, "the record in use runs past it (the failed commit's)");
	erase_silent[MG_BK_WIFI_SECTOR].n = 1;           /* the boot's copy-back erase does nothing */
	boot();
	CHECK(mg_bk_setup_journal_open() && journal() == 1 && s_cfg.wifi == MGLS_WIFI_NONE,
	      "the copy-back's blank chunk reads back wrong: the journal stays open, Wi-Fi off");
	boot();
	CHECK(!mg_bk_setup_journal_open() && journal() == 0 && flash[MG_BK_WIFI_SECTOR * SECTOR + 300] == 0xFF &&
		      holds(K_OLD),
	      "the next boot puts the record back and closes the journal");
}

/* The record's own clear (mg_wifi_clear_record) is the unpair's last step on it, whatever the forgets did, and the
 * networks step falls back to it when the forget's save doesn't take (a copy that won't erase, where the save lands
 * every time): the unpair finishes all the same, both copies clean. */
static void unpair_forget_stuck(void)
{
	set_up_once();
	forget_fail = 1;
	int c = clears, tries = network_tries;
	CHECK(mg_bk_setup_forget() == 0 && unpaired() && network_tries == tries + 1 && clears == c + 2 &&
		      copy_clean(MG_BK_WIFI_SECTOR) && copy_clean(MG_BK_WIFI_SECTOR + 1),
	      "the forget fails: the record cleared instead (and again as the last step), done");
	forget_fail = 0;
	set_up_once();
	c = clears;
	CHECK(mg_bk_setup_forget() == 0 && unpaired() && clears == c + 1, "a forget that takes: the clear once, last");
}

/* A same-node re-setup that brings only a new refresh token (the same K, the same access token) whose new slot doesn't
 * take: the store still holds the old set, which isn't the one committed (its refresh token differs), so the commit
 * fails and its Wi-Fi save is taken back; never taken as stood because K matches. */
static void resetup_refresh_only(void)
{
	set_up_once();
	mgls_credentials_t c = cred_named(K_OLD, "old");
	c.refresh_token = "refresh2";
	c.refresh_len = 8;
	int undos = undo_calls, slot = !s_store.cur;
	erase_fault[slot].n = 1;   /* the slot the commit writes */
	write_fail = 1u << slot;
	char rt[32];
	size_t rl = 0;
	CHECK(ls_commit(NULL, &c) != 0 && undo_calls == undos + 1 && holds(K_OLD) &&
		      mglss_read_token(&s_store, true, rt, sizeof(rt), &rl) == 0 && rl == 7 && !memcmp(rt, "refresh", 7),
	      "the new slot didn't take: the commit failed, its Wi-Fi save taken back, the old refresh token stands");
	memset(erase_fault, 0, sizeof(erase_fault));
	write_fail = 0;
	CHECK(ls_commit(NULL, &c) == 0 && mglss_read_token(&s_store, true, rt, sizeof(rt), &rl) == 0 && rl == 8 &&
		      !memcmp(rt, "refresh2", 8),
	      "it takes: the same node's re-setup commits as before, the new refresh token stored");
}

/* A mark that can't be read is unknown, never clear: the set proves nothing, no setup commits, Wi-Fi stays off for
 * that boot, the card is held and an unpair is refused, until it reads: then an unpair under way finishes, and with
 * none the set proves again. */
static void unpair_unreadable(void)
{
	mgls_credentials_t c = cred(K_NEW, "new");
	set_up_once();
	network_fail = 1;
	CHECK(mg_bk_setup_forget() == -1, "an unpair cut short before its networks went");
	network_fail = 0;
	read_fail = 1u << U_COPY_A | 1u << U_COPY_B;
	boot();
	CHECK(holds(K_OLD) && proves_nothing() && mg_bk_setup_unpair_pending() && s_cfg.wifi == MGLS_WIFI_NONE &&
		      at(MG_BK_WIFI_SECTOR + wifi_cur) == 'o',
	      "its mark can't be read at boot: the set proves nothing, Wi-Fi off, the networks still there");
	CHECK(ls_commit(NULL, &c) == -5 && holds(K_OLD), "a commit meanwhile: refused");
	CHECK(mg_bk_setup_card_due() == -1 && mg_bk_setup_forget() == -2 && holds(K_OLD),
	      "the card held; an unpair refused, nothing changed");
	unpair_retry();
	CHECK(holds(K_OLD) && mg_bk_setup_unpair_pending(), "read again, still unreadable: still closed");
	read_fail = 0;
	unpair_retry();
	CHECK(unpaired(), "it reads: the unpair under way is finished");

	/* none under way, a copy unreadable: closed until it reads, then the set proves again */
	set_up_once();
	read_fail = 1u << U_COPY_A;
	boot();
	uint8_t k[32];
	CHECK(holds(K_OLD) && proves_nothing() && mg_bk_setup_unpair_pending() && ls_commit(NULL, &c) == -5,
	      "a copy unreadable, none under way: closed all the same");
	read_fail = 0;
	unpair_retry();
	CHECK(!mg_bk_setup_unpair_pending() && mg_bk_setup_proof_key(k) && holds(K_OLD) && mg_bk_setup_card_due() == 0 &&
		      ls_commit(NULL, &c) == 0,
	      "it reads, none under way: the set proves again, a commit goes");
}

/* The journal's copies (sectors 11-12: the saved networks' names and passwords) are gone once an unpair is done,
 * whatever the journal's close did: with its header already gone and the copies still there, and with a close whose
 * copies' erase failed. A copy sector that doesn't take is tried again until it does. */
static void unpair_copies(void)
{
	set_up_once();
	put(J_COPY, 'X');
	put(J_COPY + 1, 'Y');
	CHECK(journal() == 0, "no header, the copies still there");
	CHECK(mg_bk_setup_forget() == 0 && unpaired(), "the unpair: the copies gone");

	set_up_once();
	put(J_COPY, 'X');
	put(J_COPY + 1, 'Y');
	erase_fault[J_COPY + 1].n = 2;
	CHECK(mg_bk_setup_forget() == 0 && unpaired() && mg_bk_setup_storage_fault(),
	      "the second copy sector doesn't take its mark: done all the same (erased at the clear), the storage fault");
	boot();

	set_up_once();
	mgls_credentials_t c = cred_named(K_NEW, "new");
	head_stays(1, 1);   /* the header's erase at the journal's end, once */
	CHECK(ls_commit(NULL, &c) == 0 && journal() == 1 && at(J_COPY) != 0xFF, "a re-setup, its journal left open");
	erase_fault[J_COPY].n = 1;   /* the close's erase of the copies fails (its result unchecked) */
	CHECK(mg_bk_setup_forget() == 0 && unpaired(), "an unpair over it: the header and the copies gone");
}

/* A failing unpair is tried again after a wait that doubles from a second up to a minute while nothing goes forward,
 * and a second again once a step does; a step that took isn't done again (no erase of a healthy sector, the networks
 * not saved again, the second copy not rewritten), only the one that failed. */
static void unpair_backoff(void)
{
	set_up_once();
	network_fail = 1;
	erase_fault[0].n = erase_fault[1].n = 1000;   /* the set's slots won't erase, nor take zeros */
	write_fail = 1u << 0 | 1u << 1;
	uint32_t t0 = now_ms;
	int n0 = network_tries;
	CHECK(mg_bk_setup_forget() == -1 && network_tries == n0 + 1 && s_unpair_retry_ms == t0 + 1000, "the networks fail");
	now_ms = t0 + 999;
	mg_bk_setup_poll(now_ms);
	CHECK(network_tries == n0 + 1, "not before its wait");
	unpair_retry();
	CHECK(network_tries == n0 + 2 && s_unpair_retry_ms == now_ms + 2000, "1 s, then 2 s");
	network_fail = 0;
	unpair_retry();
	CHECK(network_tries == n0 + 3 && network_forgets == 1 && s_unpair_retry_ms == now_ms + 1000,
	      "the networks went, the set didn't: a step went forward, 1 s again");
	int nets = network_tries, w7 = erases[MG_BK_WIFI_SECTOR], w8 = erases[MG_BK_WIFI_SECTOR + 1];
	int eb = erases[U_COPY_B], slots = erases[0];
	static const uint32_t waits[] = {2000, 4000, 8000, 16000, 32000, 60000, 60000, 60000};
	for (size_t i = 0; i < sizeof(waits) / sizeof(waits[0]); i++) {
		unpair_retry();
		CHECK(s_unpair_retry_ms == now_ms + waits[i] && erases[0] == slots + (int)i + 1, "the wait doubles up to 60 s");
	}
	CHECK(network_tries == nets && erases[MG_BK_WIFI_SECTOR] == w7 && erases[MG_BK_WIFI_SECTOR + 1] == w8 &&
		      erases[U_COPY_B] == eb,
	      "only the set's step again: the networks and the second copy not redone");
	memset(erase_fault, 0, sizeof(erase_fault));
	write_fail = 0;
	unpair_retry();
	CHECK(unpaired() && network_tries == nets, "the set goes: done");
}

/* The protocol core's clear (the app's sealed clear) that fails after its record leaves the session alone, the first
 * call and every retry (the set stands, its erase and zeros failing, so each retry quarantines it again): the core
 * reset the proof itself, and its session seals the failure answer before it ends (mg_proto_clear_done), however long
 * that answer waits to go out. A Forget's or Link setup's unpair ends the connected central's proof once, where it
 * starts, never again on a retry. */
static void unpair_core_clear(void)
{
	for (int path = 0; path < 3; path++) {
		set_up_once();
		erase_fault[0].n = erase_fault[1].n = 1000;   /* the set's slots won't erase, nor take zeros */
		write_fail = 1u << 0 | 1u << 1;
		int resets = proof_resets;
		int rc = path == 0 ? mg_bk_setup_clear() : path == 1 ? mg_bk_setup_forget() : ls_erase(NULL);
		CHECK(rc == -1 && holds(K_OLD) && proves_nothing() && unpair_marked() == 1 &&
			      proof_resets == resets + (path == 0 ? 0 : 1),
		      path == 0 ? "a sealed clear whose set doesn't go: recorded, its session left to answer"
				: "a Forget's or Link setup's: the proof ends once");
		for (int i = 0; i < 4; i++) {
			unpair_retry();
		}
		CHECK(holds(K_OLD) && proof_resets == resets + (path == 0 ? 0 : 1),
		      "four retries, each quarantining the set again: no reset of the proof or the session");
		memset(erase_fault, 0, sizeof(erase_fault));
		write_fail = 0;
		unpair_retry();
		CHECK(unpaired() && proof_resets == resets + (path == 0 ? 0 : 1), "then finished, still no reset");
	}
}

/* A first setup clears what was put on the card or set before it, as the ESP32's first setup does: the settings at once
 * and the card once the storage has formatted it, both following the set that stands. A restart before the format
 * leaves the card due; a record that won't take resets the settings again at every boot and leaves the card due; a
 * first setup that fails changes nothing. */
static void first_setup(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old");
	CHECK(!mg_bk_set_up() && mg_bk_setup_card_due() == 0, "not set up: the card no one's, as recorded");
	CHECK(ls_commit(NULL, &o) == 0 && holds(K_OLD), "the first setup");
	CHECK(card_wipes == 1 && settings_forgets == 1 && live_forgets == 1 && set_up_at_card_wipe &&
		      mg_bk_setup_card_due() == 0,
	      "the card's files and the settings go once the set stands");

	fresh();
	card_later = 1;
	CHECK(ls_commit(NULL, &o) == 0 && card_wipes == 0 && mg_bk_setup_card_due() == 1, "its card not formatted yet");
	boot();
	CHECK(mg_bk_setup_card_due() == 1 && settings_forgets == 1, "a restart: still due, the settings not reset again");
	CHECK(storage() == 1 && mg_bk_setup_card_due() == 0, "formatted when the storage starts");
	card_later = 0;

	fresh();
	write_fail = 1u << O_SECTOR;
	CHECK(ls_commit(NULL, &o) == 0 && holds(K_OLD) && settings_forgets == 1 && card_wipes == 1 &&
		      mg_bk_setup_card_due() == 1,
	      "a card record that won't take: the set stands, the settings reset, the card formatted but still due");
	boot();
	CHECK(settings_forgets == 1 && card_wipes == 2, "the next boot formats the card again, the settings stay");
	write_fail = 0;
	boot();
	CHECK(settings_forgets == 1 && card_wipes == 3 && mg_bk_setup_card_due() == 0, "until the record takes");
	boot();
	CHECK(settings_forgets == 1 && card_wipes == 3, "and then no more");

	fresh();
	settings_fail = 1;
	CHECK(ls_commit(NULL, &o) == 0 && settings_forgets == 1 && mg_bk_setup_card_due() == 0,
	      "settings whose defaults don't take: the card goes all the same");
	boot();
	CHECK(settings_forgets == 2, "the record doesn't name the set for them: the next boot resets them again");
	settings_fail = 0;
	boot();
	boot();
	CHECK(settings_forgets == 3, "until they take, then no more");

	fresh();
	erase_fault[0].n = erase_fault[1].n = 1;   /* the set's slots won't erase: the commit fails */
	CHECK(ls_commit(NULL, &o) != 0 && !mg_bk_set_up(), "a first setup that fails");
	memset(erase_fault, 0, sizeof(erase_fault));
	CHECK(card_wipes == 0 && settings_forgets == 0 && mg_bk_setup_card_due() == 0, "keeps the card and the settings");
}

/* A committed re-setup is an owner change too, as on the ESP32: the former owner's settings and card go once the new
 * set stands. One the old set survives changes nothing, wherever it stopped, the header's write included; a restart
 * after the new set stood does the card at the storage's start and the settings only if the record didn't name the new
 * set; one whose outcome can't be read decides nothing until a boot can. A reset after a boot that couldn't tell wipes
 * all the same. */
static void resetup(void)
{
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old"), c = cred(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	int wipes = card_wipes, settings = settings_forgets, live = live_forgets;
	CHECK(ls_commit(NULL, &c) == 0 && holds(K_NEW), "a re-setup");
	CHECK(card_wipes == wipes + 1 && settings_forgets == settings + 1 && live_forgets == live + 1 &&
		      set_up_at_card_wipe && mg_bk_setup_card_due() == 0,
	      "the former owner's card and settings go");

	wipes = card_wipes, settings = settings_forgets;
	erase_fault[0].n = erase_fault[1].n = 1;   /* the new set's slot won't erase: the commit fails, the old set stays */
	CHECK(ls_commit(NULL, &o) != 0 && holds(K_NEW), "a re-setup the old set survives");
	memset(erase_fault, 0, sizeof(erase_fault));
	write_fail = 1u << J_HEAD;   /* its journal's header can't be written: nothing else is */
	CHECK(ls_commit(NULL, &o) != 0 && holds(K_NEW), "one whose journal header didn't take");
	write_fail = 0;
	boot();
	CHECK(card_wipes == wipes && settings_forgets == settings && mg_bk_setup_card_due() == 0,
	      "the owner keeps the card and the settings, at a boot too");

	/* a power cut after the new set stood, before its journal closed and the card was formatted */
	head_stays(1, 1);
	card_later = 1;
	CHECK(ls_commit(NULL, &o) == 0 && journal() == 1 && settings_forgets == settings + 1 &&
		      mg_bk_setup_card_due() == 1,
	      "a re-setup that stood, its journal left open, the settings reset, the card not formatted yet");
	boot();
	CHECK(holds(K_OLD) && journal() == 0 && settings_forgets == settings + 1 && mg_bk_setup_card_due() == 1,
	      "the boot: the new set stood, the settings not reset again, the card still due");
	CHECK(storage() == 1 && mg_bk_setup_card_due() == 0, "formatted when the storage starts");
	card_later = 0;

	/* a power cut before the record named the new set (it couldn't be written) */
	write_fail = 1u << O_SECTOR;
	settings = settings_forgets, wipes = card_wipes;
	CHECK(ls_commit(NULL, &c) == 0 && holds(K_NEW) && mg_bk_setup_card_due() == 1,
	      "a re-setup, its record not written");
	write_fail = 0;
	boot();
	CHECK(settings_forgets == settings + 1 && card_wipes == wipes + 2 && mg_bk_setup_card_due() == 0,
	      "the boot formats the card again, then records the set; the settings went once, with the commit");

	/* a re-setup whose outcome can't be read: nothing decided until a boot can tell; the old set back changes
	 * nothing */
	boot();
	read_fail = 1u << 0 | 1u << 1;
	settings = settings_forgets, wipes = card_wipes;
	CHECK(ls_commit(NULL, &o) != 0 && journal() == 1, "a re-setup whose store can't be read keeps its journal");
	CHECK(mg_bk_setup_card_due() == -1 && settings_forgets == settings && card_wipes == wipes, "nothing is decided");
	boot();
	CHECK(mg_bk_setup_card_due() == -1 && settings_forgets == settings, "a boot that still can't read it: the same");
	read_fail = 0;
	boot();
	CHECK(holds(K_NEW) && journal() == 0 && mg_bk_setup_card_due() == 0 && settings_forgets == settings &&
		      card_wipes == wipes,
	      "the old set back: its owner keeps the card and the settings");

	/* a boot that can't read the set, then a reset once it can: the card goes all the same */
	read_fail = 1u << 0 | 1u << 1;
	boot();
	read_fail = 0;
	CHECK(mg_bk_setup_reset() == 0 && !mg_bk_set_up() && card_wipes == wipes + 1 && mg_bk_setup_card_due() == 0,
	      "a reset after a boot that couldn't tell: the card goes");
}

/* A re-setup whose Wi-Fi step failed (wrong_password) keeps its session open for the phone's next try, and the app has
 * revoked the old pair by then: the old pair's refused refresh and Muse's unpair are held (nothing erased, no card
 * formatted, the session open); the try with the right password commits the new pair, and the old pair's refusal
 * and unpair change nothing after it. */
static void resetup_holds_old_pair(void)
{
	fresh();
	mgls_credentials_t o = cred_named(K_OLD, "old");
	CHECK(ls_commit(NULL, &o) == 0 && stored_access("access"), "the first setup");
	uint32_t gen = mg_bk_setup_owner_gen();
	int wipes = card_wipes, settings = settings_forgets, forgets = endpoint_forgets, drops = disconnects;
	CHECK(ph_pair(), "a re-setup: hello, the press, pairing_confirmed");
	CHECK(strstr(ph_provision("access-new", "wrong-pass"), "wifi_connecting") != NULL, "provision_v2 runs the step");
	CHECK(ph_joined(MG_WIFI_SETUP_WRONG_PASSWORD) && mg_bk_setup_open(), "wifi_failed (wrong_password): still open");
	CHECK(mg_bk_setup_revoke("refresh") == 2 && mg_bk_setup_unpaired(gen) == 2, "the refusal and the unpair are held");
	CHECK(holds(K_OLD) && stored_access("access") && card_wipes == wipes && settings_forgets == settings &&
		      endpoint_forgets == forgets && disconnects == drops && mg_bk_setup_open(),
	      "nothing erased or formatted, the session still open");
	CHECK(strstr(ph_provision("access-new", "right-pass"), "wifi_connecting") != NULL, "the next try on that session");
	CHECK(ph_joined(MG_WIFI_SETUP_JOINED), "joined: committed, auth_ok");
	CHECK(!mg_bk_setup_open() && stored_access("access-new") && !holds(K_OLD) && card_wipes == wipes + 1,
	      "the new pair stored, the card the new owner's");
	CHECK(mg_bk_setup_revoke("refresh") == 1 && mg_bk_setup_unpaired(gen) == 1 && stored_access("access-new"),
	      "the old pair's refusal and Muse's unpair change nothing after the commit");
	mg_bk_setup_disconnected();
}

/* The same session ending without a commit (the phone gone, or no next try in time): the stored pair goes back to the
 * usual rules, so the next refused refresh unpairs (the card's files go), and so does Muse's unpair. */
static void resetup_ends_uncommitted(void)
{
	for (int v = 0; v < 3; v++) {
		fresh();
		mgls_credentials_t o = cred_named(K_OLD, "old");
		CHECK(ls_commit(NULL, &o) == 0, "the first setup");
		uint32_t gen = mg_bk_setup_owner_gen();
		CHECK(ph_pair() && strstr(ph_provision("access-new", "wrong-pass"), "wifi_connecting") &&
			      ph_joined(MG_WIFI_SETUP_WRONG_PASSWORD),
		      "a re-setup's failed try");
		CHECK(mg_bk_setup_revoke("refresh") == 2 && mg_bk_setup_unpaired(gen) == 2 && holds(K_OLD), "held");
		if (v == 2) {
			for (int i = 0; i < 2 && mg_bk_setup_open(); i++) {
				now_ms += MGLS_PROVISIONING_MS;   /* no provision_v2 within the window after wifi_failed */
				ph_poll();
			}
		} else {
			mg_bk_setup_disconnected();
		}
		CHECK(!mg_bk_setup_open() && holds(K_OLD), v == 2 ? "no next try in time: ended" : "the phone left: ended");
		int wipes = card_wipes;
		CHECK((v == 1 ? mg_bk_setup_unpaired(gen) : mg_bk_setup_revoke("refresh")) == 0 && !mg_bk_set_up() &&
			      card_wipes == wipes + 1,
		      v == 1 ? "Muse's unpair goes now" : "the next refused refresh unpairs");
		mg_bk_setup_disconnected();
	}
}

/* A session nobody confirmed (a phone in range said hello; the prompt is up, no press) holds nothing up: the refused
 * refresh unpairs at once, as outside a session, and the session ends with the set. */
static void unconfirmed_holds_nothing(void)
{
	fresh();
	mgls_credentials_t o = cred_named(K_OLD, "old");
	CHECK(ls_commit(NULL, &o) == 0, "the first setup");
	CHECK(ph_hello(false) && mgls_session_active(&s_ls) && !mg_bk_setup_open(), "a hello, the prompt up: not held");
	int wipes = card_wipes;
	CHECK(mg_bk_setup_revoke("refresh") == 0 && !mg_bk_set_up() && card_wipes == wipes + 1 && !mgls_session_active(&s_ls),
	      "the refused refresh unpairs, and the session ends");
	mg_bk_setup_disconnected();
}

/* A key press confirms a first setup's prompt only once the prompt is on the lit eyes, and only with the key's up_seq
 * at the showing armed now (mgls_prompt_seq(), which the eyes are told after each poll): 0 (the key never seen up
 * while it showed: held, or pressed, before it), another showing's, or this one's before the eyes show it, is
 * swallowed (press again). */
static void prompt_press_after_shown(void)
{
	fresh();
	CHECK(ph_hello(false) && mgls_confirm_armed(&s_ls) && ui_seq != 0 && ui_seq == mgls_prompt_seq(&s_ls),
	      "a first setup's prompt is up, its showing told to the eyes");
	uint32_t seq = ui_seq;
	bool took = mg_bk_setup_press(MG_BK_KEY_OTHER, seq);
	ph_poll();
	CHECK(took && mgls_confirm_armed(&s_ls) && !s_confirmed, "its showing before the eyes show it: swallowed");
	CHECK(eyes_show(), "its frame on both lit panels");
	const struct {
		uint32_t up;
		const char *what;
	} swallowed[] = {
		{ 0, "never seen up while it showed" },
		{ seq + 1, "another showing's" },
		{ seq + 0x80000000u, "a showing 2^31 away" },
	};
	for (size_t i = 0; i < sizeof(swallowed) / sizeof(swallowed[0]); i++) {
		took = mg_bk_setup_press(MG_BK_KEY_OTHER, swallowed[i].up);
		ph_poll();
		CHECK(took && mgls_confirm_armed(&s_ls) && !s_confirmed && ui_seq == seq, swallowed[i].what);
	}
	took = mg_bk_setup_press(MG_BK_KEY_OTHER, seq);
	ph_poll();
	CHECK(took && !mgls_confirm_armed(&s_ls) && s_confirmed, "seen up while this showing was on the eyes: confirms");
	CHECK(ui_seq == 0 && mg_bk_ui_prompt_shown() == 0, "the eyes hear the showing end with the prompt");
	mg_bk_setup_disconnected();
}

/* ---- the keys: the real debouncer (ait_keys_core.c) wired as the board wires it. The eyes hand the keys the board's
 * shown (aitoy_ui.c: Link setup's showing while its prompt is on the lit eyes, else 0) before their next sample
 * (aitoy_keys.c), so a new value's first sample is its baseline, and a press goes to mg_bk_setup_press with its
 * up_seq (mg_bk_board.c on_key). Samples every 5 ms. ---- */
enum { KEY_S1 = 1 << AITOY_KEY_S1, KEY_S2 = 1 << AITOY_KEY_S2, KEY_S3 = 1 << AITOY_KEY_S3 };
static int key_took;          /* the last press: 1 Link setup's, 0 the firmware's (talk, volume), -1 none since */
static int key_presses;       /* presses since keys_start */
static bool show_due, show_zero;   /* aitoy_keys.c's hand-over: a value for the next sample, a 0 among them */
static uint32_t show_val;

void aitoy_keys_show(uint32_t shown)
{
	show_val = shown;
	show_zero = show_zero || shown == 0;
	show_due = true;
}

void aitoy_keys_set_log(bool on)
{
	(void)on;
}

static void keys_cb(const aitoy_key_info_t *k, void *arg)
{
	(void)arg;
	if (k->event == AITOY_KEY_DOWN) {
		int role = k->key == AITOY_KEY_S2 ? MG_BK_KEY_TALK : k->key == AITOY_KEY_S3 ? MG_BK_KEY_CONFIRM : MG_BK_KEY_OTHER;
		key_took = mg_bk_setup_press(role, k->up_seq);
		key_presses++;
	}
}

static uint64_t word_until[AITOY_KEY_COUNT];   /* the bench build's `key` word's keys (word(), below) */

static void keys_start(uint64_t *t)
{
	ait_keys_core_init(keys_cb, NULL);
	show_due = true;   /* the eyes' shown now, to the new debouncer */
	show_zero = false;
	key_took = -1;
	key_presses = 0;
	memset(word_until, 0, sizeof(word_until));
	*t = 1000;
}

/* One sample at *t with these keys down, the board's shown handed over first if the eyes gave one (a 0 between two
 * values too, as aitoy_keys.c's take_show); *t moves 5 ms on. */
static void keys_at(uint64_t *t, uint8_t down)
{
	if (show_due) {
		if (show_zero) {
			ait_keys_core_show(0);
		}
		ait_keys_core_show(show_val);
		show_due = show_zero = false;
	}
	ait_keys_core_sample(*t, down);
	*t += 5;
}

static void keys_for(uint64_t *t, uint32_t ms, uint8_t down)
{
	for (uint64_t end = *t + ms; *t < end;) {
		keys_at(t, down);
	}
}

/* A key held from before the prompt confirms nothing, however late its press is reported: neither a hold that began
 * long before (its press was the firmware's, and nothing comes while it stays down through the showing) nor a press
 * whose first down sample came just before the eyes showed the prompt and whose debounce ended after (reported while
 * the prompt shows: swallowed). Released and pressed again, it confirms. */
static void prompt_key_held_before(void)
{
	uint64_t t;

	fresh();
	keys_start(&t);
	keys_for(&t, 100, 0);
	keys_for(&t, 100, KEY_S3);   /* S3 down long before any prompt */
	CHECK(key_took == 0, "a press with no prompt is the firmware's");
	CHECK(ph_hello(false) && mgls_confirm_armed(&s_ls), "a first setup's prompt is up");
	CHECK(eyes_show(), "on the lit eyes: the next sample is the baseline, S3 read down there");
	key_took = -1;
	keys_for(&t, 300, KEY_S3);
	ph_poll();
	CHECK(key_took == -1 && mgls_confirm_armed(&s_ls) && !s_confirmed, "held through the showing: nothing");
	keys_for(&t, 40, 0);   /* released: up evidence from the sample its release settles */
	keys_for(&t, 40, KEY_S3);
	ph_poll();
	CHECK(key_took == 1 && !mgls_confirm_armed(&s_ls) && s_confirmed, "released and pressed again: confirms");
	keys_for(&t, 40, 0);
	mg_bk_setup_disconnected();

	fresh();
	keys_start(&t);
	keys_for(&t, 100, 0);
	CHECK(ph_hello(false) && mgls_confirm_armed(&s_ls), "a first setup's prompt is up, not on the eyes yet");
	keys_at(&t, KEY_S3);   /* S3's first down sample: the press begins before the eyes show the prompt */
	CHECK(eyes_show(), "then on the lit eyes");
	keys_for(&t, 40, KEY_S3);   /* its debounce ends after the baseline: reported while the prompt shows */
	ph_poll();
	CHECK(key_took == 1 && mgls_confirm_armed(&s_ls) && !s_confirmed, "a press begun before the baseline: swallowed");
	keys_for(&t, 500, KEY_S3);
	keys_for(&t, 40, 0);
	key_took = -1;
	keys_for(&t, 40, KEY_S3);
	ph_poll();
	CHECK(key_took == 1 && !mgls_confirm_armed(&s_ls) && s_confirmed && strstr(ph_status(), "pairing_confirmed"),
	      "released and pressed again: confirms");
	keys_for(&t, 40, 0);
	mg_bk_setup_disconnected();
}

/* A press after the prompt shows confirms, once, any key on a first setup. The poller sleeps while every key is settled
 * up; the eyes' showing wakes it for its baseline, which gives every key read up there the showing, so a press from
 * the very next sample confirms, and so does one first sampled seconds after the poller went back to sleep. The next
 * press, with the prompt gone, is the firmware's. */
static void prompt_key_after_shown(void)
{
	uint64_t t;

	for (int late = 0; late < 2; late++) {
		fresh();
		keys_start(&t);
		keys_for(&t, 100, 0);
		CHECK(ait_keys_core_idle(), "the keys idle, every key settled up");
		t += 2000;   /* the poller asleep */
		CHECK(ph_hello(false) && mgls_confirm_armed(&s_ls), "a first setup's prompt is up");
		CHECK(eyes_show(), "on the lit eyes");
		keys_at(&t, 0);   /* the showing's wake: the baseline, every key up */
		if (late) {
			while (!ait_keys_core_idle()) {
				keys_at(&t, 0);
			}
			t += 3000;   /* asleep again until S1's edge */
		}
		keys_for(&t, 40, KEY_S1);
		ph_poll();
		CHECK(key_took == 1 && !mgls_confirm_armed(&s_ls) && s_confirmed && strstr(ph_status(), "pairing_confirmed"),
		      late ? "a press seconds after the prompt showed: confirms" : "a press right after the baseline: confirms");
		keys_for(&t, 40, 0);
		key_took = -1;
		keys_for(&t, 40, KEY_S1);
		CHECK(key_took == 0, "the next press, the prompt gone: the firmware's");
		keys_for(&t, 40, 0);
		mg_bk_setup_disconnected();
	}
}

/* On a re-setup the talk key never confirms: pressed after the prompt showed it dismisses the prompt (no talk turn), as
 * Link setup says, while one held from before is swallowed (no dismiss either); S3 pressed after the prompt shows
 * confirms. */
static void prompt_key_resetup(void)
{
	uint64_t t;

	fresh();
	mgls_credentials_t o = cred_named(K_OLD, "old");
	CHECK(ls_commit(NULL, &o) == 0 && mg_bk_set_up(), "set up");
	keys_start(&t);
	keys_for(&t, 100, 0);
	CHECK(ph_hello(false) && mgls_confirm_armed(&s_ls), "a re-setup's prompt is up, not on the eyes yet");
	keys_at(&t, KEY_S2);   /* the talk key's press begins before the eyes show it */
	CHECK(eyes_show(), "then on the lit eyes");
	keys_for(&t, 40, KEY_S2);
	ph_poll();
	CHECK(key_took == 1 && mgls_confirm_armed(&s_ls) && !s_confirmed, "the talk key held from before: swallowed");
	keys_for(&t, 300, KEY_S2);
	keys_for(&t, 40, 0);
	key_took = -1;
	keys_for(&t, 40, KEY_S2);
	CHECK(key_took == 1 && ui_seq == 0, "the talk key pressed after it showed: the prompt's, its showing over at once");
	ph_poll();
	CHECK(!mgls_confirm_armed(&s_ls) && !s_confirmed && strstr(ph_status(), "pairing_confirm_timeout"),
	      "it dismissed the prompt: pairing_confirm_timeout, no confirm");
	keys_for(&t, 40, 0);
	mg_bk_setup_disconnected();

	now_ms += MGLS_RESETUP_PROMPT_MS;
	keys_start(&t);
	keys_for(&t, 100, 0);
	CHECK(ph_hello(false) && mgls_confirm_armed(&s_ls), "a re-setup's prompt again");
	CHECK(eyes_show(), "on the lit eyes (no frame since the last one went: drawn again over its picture)");
	keys_at(&t, 0);
	keys_for(&t, 40, KEY_S3);
	ph_poll();
	CHECK(key_took == 1 && !mgls_confirm_armed(&s_ls) && s_confirmed && strstr(ph_status(), "pairing_confirmed"),
	      "S3 pressed after it showed: confirms the re-setup");
	keys_for(&t, 40, 0);
	mg_bk_setup_disconnected();
}

/* The prompt hidden after it showed (a warning over it from when it's set, a frame that didn't reach a panel) gives the
 * keys 0, and a press then dismisses it. Once its frame lands on both lit panels again the keys take its showing again
 * with a new baseline (xplat/mg_link_setup/INTEGRATION.md section 5): a press after that confirms, one begun while it
 * was hidden is swallowed, and a key held through it confirms nothing until released and pressed again. A warning gone
 * before its frame (an update stopped as it began installing) draws the prompt again. */
static void prompt_key_hidden(void)
{
	uint64_t t;

	for (int step = 0; step < 4; step++) {
		static const char *const what[] = { "a press under the warning", "a press after the warning",
						    "a press begun under the warning", "a key held through the warning" };
		fresh();
		keys_start(&t);
		keys_for(&t, 100, 0);
		if (step == 3) {
			keys_for(&t, 100, KEY_S3);   /* S3 down from before the prompt */
		}
		CHECK(ph_hello(false) && eyes_show(), "a first setup's prompt on the lit eyes");
		aitoy_ui_warning("Storage fault", 10000);
		CHECK(mg_bk_ui_prompt_shown() == -1 && eyes_run(0) > 0 && mg_bk_ui_prompt_shown() == -1,
		      "a warning over it: hidden from when it's set, and after its frame");
		key_took = -1;
		if (step == 0) {
			keys_for(&t, 40, KEY_S3);
			ph_poll();
			CHECK(key_took == 1 && !mgls_confirm_armed(&s_ls) && !s_confirmed &&
				      strstr(ph_status(), "pairing_confirm_timeout"),
			      "a press under the warning: dismisses the prompt");
			keys_for(&t, 40, 0);
			(void)eyes_run(10000);
			mg_bk_setup_disconnected();
			continue;
		}
		keys_for(&t, 100, step == 3 ? KEY_S3 : 0);
		if (step == 2) {
			keys_at(&t, KEY_S3);   /* S3's first down sample, under the warning */
		}
		CHECK(eyes_run(10000) > 0 && mg_bk_ui_prompt_shown() == 1, "the warning over: the prompt on both panels again");
		keys_at(&t, step == 1 ? 0 : KEY_S3);   /* the showing's wake: the baseline */
		if (step >= 2) {
			keys_for(&t, 300, KEY_S3);
			ph_poll();
			CHECK(mgls_confirm_armed(&s_ls) && !s_confirmed, what[step]);
			keys_for(&t, 40, 0);
			key_took = -1;
		}
		keys_for(&t, 40, KEY_S3);
		ph_poll();
		CHECK(key_took == 1 && !mgls_confirm_armed(&s_ls) && s_confirmed && strstr(ph_status(), "pairing_confirmed"),
		      step == 1 ? "S3 pressed after the prompt came back: confirms" : "released and pressed again: confirms");
		keys_for(&t, 40, 0);
		mg_bk_setup_disconnected();
	}

	/* a warning gone before its frame: the prompt drawn again, and a press after it confirms */
	fresh();
	keys_start(&t);
	keys_for(&t, 100, 0);
	CHECK(ph_hello(false) && eyes_show(), "a first setup's prompt on the lit eyes");
	aitoy_ui_warning("Installing, don't remove", 3000);
	aitoy_ui_warning(NULL, 0);
	CHECK(mg_bk_ui_prompt_shown() == -1, "hidden from when the warning was set");
	CHECK(eyes_run(0) > 0 && mg_bk_ui_prompt_shown() == 1, "the warning gone before its frame: the prompt drawn again");
	keys_at(&t, 0);
	keys_for(&t, 40, KEY_S3);
	ph_poll();
	CHECK(key_took == 1 && !mgls_confirm_armed(&s_ls) && s_confirmed, "S3 pressed after that frame: confirms");
	keys_for(&t, 40, 0);
	mg_bk_setup_disconnected();

	/* the mic dot's frame fails on its panel, and so does its channel's first rebuild: hidden until the channel is
	 * back and the frame lands (500 ms on) */
	fresh();
	keys_start(&t);
	keys_for(&t, 100, 0);
	CHECK(ph_hello(false) && eyes_show(), "a first setup's prompt on the lit eyes");
	eyes_fail(0, 2);   /* panel 0, the dot's */
	aitoy_ui_set_mic(true);
	CHECK(eyes_run(0) > 0 && mg_bk_ui_prompt_shown() == -1, "the dot's frame didn't reach its panel: hidden");
	keys_for(&t, 100, 0);
	CHECK(eyes_run(500) > 0 && mg_bk_ui_prompt_shown() == 1, "its channel back, the frame drawn again: shown again");
	keys_at(&t, 0);
	keys_for(&t, 40, KEY_S3);
	ph_poll();
	CHECK(key_took == 1 && !mgls_confirm_armed(&s_ls) && s_confirmed, "S3 pressed after that frame: confirms");
	keys_for(&t, 40, 0);
	aitoy_ui_set_mic(false);
	mg_bk_setup_disconnected();
}

/* ---- the bench build's `key` word (ait_keys_word.c, built as a bench build's) as aitoy_keys.c applies it: its keys
 * added to what the GPIOs read at each sample from the line's time on, so the Lab presses over the cable ---- */
static void word(uint64_t t, const char *line)
{
	char buf[32], reply[128], *argv[4];
	int argc = 0, k = -1;
	uint64_t until = 0;
	snprintf(buf, sizeof(buf), "%s", line);
	for (char *w = strtok(buf, " "); w && argc < 4; w = strtok(NULL, " ")) {
		argv[argc++] = w;
	}
	int r = ait_keys_word(argc, argv, t, &k, &until, reply, sizeof(reply));
	if (r != 1) {
		printf("  %s: %d: %s\n", line, r, reply);
	}
	CHECK(r == 1 && k >= 0 && k < AITOY_KEY_COUNT, "the key word's line applied");
	if (r == 1) {
		word_until[k] = until;
	}
}

/* Samples every 5 ms for ms with only the word's keys down. */
static void word_for(uint64_t *t, uint32_t ms)
{
	for (uint64_t end = *t + ms; *t < end;) {
		keys_at(t, ait_keys_held(word_until, *t));
	}
}

/* The Lab's rows for a pairing prompt back on the eyes, pressed with the `key` word: a re-setup's prompt covered by a
 * warning (`ui warn`) for its 3 s with no press, then on the lit eyes again, confirms with one `key s3`; S3 held with
 * `key s3 down` from before the prompt, through the warning and the prompt's return, confirms nothing, nor does its
 * release (`key s3 up`), and the next `key s3` confirms; a prompt lights a dark screen (`ui screen 0` before it) and
 * `key s3` confirms it, and `ui screen 0` while it's up doesn't hide it. */
static void prompt_key_word(void)
{
	uint64_t t;

	for (int held = 0; held < 2; held++) {
		fresh();
		mgls_credentials_t o = cred_named(K_OLD, "old");
		CHECK(ls_commit(NULL, &o) == 0 && mg_bk_set_up(), "set up");
		keys_start(&t);
		word_for(&t, 100);
		if (held) {
			word(t, "key s3 down");
			word_for(&t, 100);
			CHECK(key_presses == 1 && key_took == 0, "key s3 down with no prompt: the firmware's press");
		}
		CHECK(ph_hello(false) && eyes_show(), "a re-setup's prompt on the lit eyes");
		word_for(&t, 100);   /* the showing's wake: the baseline, S3 up (or held) there */
		aitoy_ui_warning("Covered", 3000);   /* ui warn Covered */
		CHECK(eyes_run(0) > 0 && mg_bk_ui_prompt_shown() == -1, "covered by the warning: hidden");
		word_for(&t, 2000);
		CHECK(eyes_run(3000) > 0 && mg_bk_ui_prompt_shown() == 1, "the warning over after 3 s: on the eyes again");
		word_for(&t, 100);   /* the showing's wake again: a new baseline */
		int presses = key_presses;
		if (!held) {
			t += 2000;   /* the poller asleep until the next line */
		} else {
			word_for(&t, 2000);   /* S3 still held: the poller looks every 5 ms */
			word(t, "key s3 up");
			word_for(&t, 100);
			ph_poll();
			CHECK(key_presses == presses && mgls_confirm_armed(&s_ls) && !s_confirmed,
			      "held through the warning, then key s3 up: no press, nothing confirmed");
		}
		word(t, "key s3");
		word_for(&t, 300);
		ph_poll();
		CHECK(key_presses == presses + 1 && key_took == 1 && !mgls_confirm_armed(&s_ls) && s_confirmed &&
			      strstr(ph_status(), "pairing_confirmed"),
		      held ? "then key s3: one press, confirms" : "key s3 after the prompt came back: one press, confirms");
		mg_bk_setup_disconnected();
	}

	/* a dark screen: the prompt lights it, and `ui screen 0` while it's up leaves it on the eyes */
	for (int during = 0; during < 2; during++) {
		fresh();
		mgls_credentials_t o = cred_named(K_OLD, "old");
		CHECK(ls_commit(NULL, &o) == 0 && mg_bk_set_up(), "set up");
		keys_start(&t);
		word_for(&t, 100);
		if (!during) {
			aitoy_ui_screen(false);   /* ui screen 0 */
			(void)eyes_run(1000);
			CHECK(!aitoy_ui_screen_is_on(), "ui screen 0: dark");
		}
		CHECK(ph_hello(false) && eyes_show(), during ? "a re-setup's prompt on the lit eyes"
							     : "a re-setup's prompt lights the dark screen");
		if (during) {
			aitoy_ui_screen(false);   /* ui screen 0 */
			(void)eyes_run(1000);
			CHECK(mg_bk_ui_prompt_shown() == 1 && aitoy_ui_screen_is_on(), "ui screen 0 under the prompt: still shown");
		}
		word_for(&t, 100);
		t += 2000;
		word(t, "key s3");
		word_for(&t, 300);
		ph_poll();
		CHECK(key_presses == 1 && key_took == 1 && s_confirmed && strstr(ph_status(), "pairing_confirmed"),
		      during ? "key s3: confirms" : "key s3 on the prompt that lit the screen: confirms");
		mg_bk_setup_disconnected();
		aitoy_ui_screen(true);
		(void)eyes_run(1000);
	}
}

/* The node id the gadget goes by is the one its stored set names (mgls_stored_node_id with the set's flags), never
 * one derived from the address for a set that names none: link.register, the device session's credentials and the
 * token refresh name the gadget by it, and a commit saves it with its Wi-Fi record. */
static void stored_node_id(void)
{
	char id[40];
	fresh();
	CHECK(mg_bk_setup_stored_node_id(id, sizeof(id)) == -1 && !id[0], "not set up: no id (-1)");
	CHECK(ph_pair() && strstr(ph_provision("access-new", "pass"), "wifi_connecting") && ph_joined(MG_WIFI_SETUP_JOINED),
	      "set up by the core (its set names the derived id)");
	CHECK(mg_bk_setup_stored_node_id(id, sizeof(id)) == 13 && !strcmp(id, "gadget-040506") &&
		      !strcmp(saved_node, "gadget-040506"),
	      "the set's id, saved with its record");
	CHECK(mg_bk_setup_stored_node_id(id, 13) < 0, "a buffer it doesn't fit: none, never a cut one");
	mg_bk_setup_disconnected();

	mgls_credentials_t o = cred(K_OLD, "old");   /* a set from before the flags: it names no id */
	CHECK(ls_commit(NULL, &o) == 0 && mg_bk_setup_stored_node_id(id, sizeof(id)) == -2 && !saved_node[0],
	      "a set that names no id: none (-2), never the address's (nothing saved with the record either)");
	o.flags |= MGLS_CRED_OWN_NODE;   /* the board's own id, which this board doesn't configure */
	CHECK(ls_commit(NULL, &o) == 0 && mg_bk_setup_stored_node_id(id, sizeof(id)) < 0, "an own id the board has none of");
	o.flags = MGLS_CRED_SETUP_COMPLETE | MGLS_CRED_GADGET_NODE;
	CHECK(ls_commit(NULL, &o) == 0 && mg_bk_setup_stored_node_id(id, sizeof(id)) == 13, "the derived id's flag");
	erase_fault[0].n = erase_fault[1].n = 1;
	write_fail = 1u << 0 | 1u << 1;
	CHECK(mg_bk_setup_forget() < 0 && mg_bk_set_up() && mg_bk_setup_stored_node_id(id, sizeof(id)) == -1,
	      "a set that proves nothing (its erase failed): no id (-1)");
	write_fail = 0;
	memset(erase_fault, 0, sizeof(erase_fault));
}

/* A set from before the flags beside a Wi-Fi record an earlier image saved with the address's id: its pair is used
 * neither by fetch_vms nor by the refresh, and a refusal of it never unpairs, whatever the record says; the same set
 * with the id flag is used and unpaired as before. */
static void legacy_set_names_no_id(void)
{
	char access[64], refresh[64];
	fresh();
	mgls_credentials_t o = cred(K_OLD, "old");   /* no id flag: a version 1 store's set */
	CHECK(ls_commit(NULL, &o) == 0, "the legacy set");
	snprintf(saved_node, sizeof(saved_node), "gadget-040506");   /* the record kept the id an earlier image offered */
	int wipes = card_wipes;
	CHECK(mg_bk_setup_access_token(access, sizeof(access)) < 0 &&
		      mg_bk_setup_read_pair(access, sizeof(access), refresh, sizeof(refresh)) < 0,
	      "its pair isn't handed to fetch_vms or the refresh");
	CHECK(mg_bk_setup_revoke("refresh") == 1 && mg_bk_set_up() && card_wipes == wipes,
	      "a refusal of it unpairs nothing, checked where the unpair is decided");
	o.flags |= MGLS_CRED_GADGET_NODE;
	CHECK(ls_commit(NULL, &o) == 0 && mg_bk_setup_access_token(access, sizeof(access)) > 0 &&
		      mg_bk_setup_read_pair(access, sizeof(access), refresh, sizeof(refresh)) == 0,
	      "with the id flag: used");
	CHECK(mg_bk_setup_revoke("refresh") == 0 && !mg_bk_set_up(), "and unpaired by its refusal");
}

/* A setup commit whose journal fails to write a copy or its header once retries after cleanup and commits without
 * faulting; one that fails twice sets the storage fault (the eyes are told, and no setup commits until a restart, so a
 * sector still bad after a restart shows "Storage fault" again). Source read errors neither retry nor fault. */
static void journal_write_fault(void)
{
	static const int sectors[] = {J_COPY, J_COPY + 1, J_HEAD};
	for (size_t i = 0; i < sizeof(sectors) / sizeof(sectors[0]); i++) {
		fresh();
		mgls_credentials_t o = cred_named(K_OLD, "old");
		write_fault[sectors[i]].n = 1;
		CHECK(ls_commit(NULL, &o) == 0 && holds(K_OLD) && !mg_bk_setup_storage_fault() && journal() == 0 &&
			      write_fault[sectors[i]].n == 0,
		      "a single transient journal write failure retries once and commits without faulting");

		fresh();
		int links = link_changes;
		write_fault[sectors[i]].n = 2;
		CHECK(ls_commit(NULL, &o) != 0 && !mg_bk_set_up() && mg_bk_setup_storage_fault() &&
			      link_changes > links && write_fault[sectors[i]].n == 0,
		      "a journal write failing twice: commit refused, storage fault shown");
		CHECK(ls_commit(NULL, &o) == -5 && !mg_bk_set_up(), "further commits refused for this boot");
		boot();
		CHECK(!mg_bk_setup_storage_fault() && ls_commit(NULL, &o) == 0 && holds(K_OLD),
		      "after a restart, the fault clears and a setup commits");
	}
	fresh();
	mgls_credentials_t o = cred_named(K_OLD, "old");
	read_fault[MG_BK_WIFI_SECTOR].n = 1;
	CHECK(ls_commit(NULL, &o) != 0 && !mg_bk_set_up() && !mg_bk_setup_storage_fault() &&
		      read_fault[MG_BK_WIFI_SECTOR].n == 0,
	      "a read failure of the Wi-Fi record isn't retried and isn't a journal write fault");
}

/* Three-way setup state (unset / done / unknown): while the setup store or unpair mark can't be read, Link setup
 * advertises as set up (mg_bk_set_up true), BLE hellos get error_pairing_unavailable, commits and joins are refused
 * without touching the journal or Wi-Fi record, revocations and server/Link unpairs erase nothing, and any press on an
 * armed prompt only dismisses; once reads recover, normal setup resumes. */
static void setup_unreadable_held(void)
{
	uint8_t adv[31];
	mgls_credentials_t o = cred_named(K_OLD, "old"), c = cred_named(K_NEW, "new");

	/* set-up device whose setup store can't be read at boot */
	fresh();
	CHECK(ls_commit(NULL, &o) == 0, "set up once");
	read_fail = 1u << 0 | 1u << 1;
	boot();
	uint32_t gen = mg_bk_setup_owner_gen();
	int wipes = card_wipes, settings = settings_forgets, nets = network_forgets;
	size_t an = mg_bk_setup_adv(adv, sizeof(adv));
	CHECK(mg_bk_setup_unknown() && mg_bk_set_up() && an > 0 && (adv[an - 1] & MGLS_ADV_FLAG_SET_UP),
	      "unreadable store: unknown, fails closed as set up in adv");
	CHECK(!ph_hello(false) && status_is("error_pairing_unavailable") &&
		      !mgls_session_active(&s_ls) && !mgls_confirm_armed(&s_ls),
	      "unreadable store: BLE hello refused with error_pairing_unavailable, no prompt");
	mg_bk_setup_disconnected();
	CHECK(ls_commit(NULL, &c) == -5 && journal() == 0 && !mg_bk_setup_journal_open() &&
		      at(MG_BK_WIFI_SECTOR) == 'A' && at(MG_BK_WIFI_SECTOR + 1) == 'o',
	      "unreadable store: commit refused without opening a journal or touching Wi-Fi");
	CHECK(ls_wifi_join(NULL, 1, &c) == -1, "unreadable store: setup Wi-Fi join refused");
	CHECK(mg_bk_setup_unpaired(gen) == -2 && ls_erase(NULL) == -2 && mg_bk_setup_revoke("refresh") == -1 &&
		      mg_bk_setup_store_pair("a2", "r2", 1) == -1 && mg_bk_setup_card_due() == -1 &&
		      card_wipes == wipes && settings_forgets == settings && network_forgets == nets &&
		      unpair_marked() == 0,
	      "unreadable store: server unpair, Link erase, revocation and token refresh refused with nothing wiped");

	/* unset device whose setup store can't be read: no first setup admitted until reads recover */
	fresh();
	read_fail = 1u << 0 | 1u << 1;
	boot();
	CHECK(mg_bk_setup_unknown() && mg_bk_set_up() && !ph_hello(false) &&
		      status_is("error_pairing_unavailable") &&
		      ls_commit(NULL, &o) == -5 && journal() == 0,
	      "unset device with unreadable store: hello and first-setup commit refused");
	mg_bk_setup_disconnected();
	read_fail = 0;
	now_ms += OWNER_RETRY_MS;
	mg_bk_setup_poll(now_ms);
	CHECK(!mg_bk_setup_unknown() && !mg_bk_set_up() && ph_hello(false) && mgls_confirm_armed(&s_ls),
	      "reads recover: unset again, first-setup hello admitted");

	/* an armed prompt when the store turns unreadable: even the confirm key (S3) only dismisses */
	CHECK(eyes_show(), "the prompt on the lit eyes");
	s_store.cur = -2;
	bool took = mg_bk_setup_press(MG_BK_KEY_CONFIRM, ui_seq);
	CHECK(took && ui_seq == 0, "unknown state: the press dismisses, its showing over at once");
	ph_poll();
	CHECK(took && !s_confirmed && !mgls_confirm_armed(&s_ls),
	      "unknown state with an armed prompt: confirm key only dismisses, never confirms");
	mg_bk_setup_disconnected();

	/* unset device whose unpair mark can't be read: hello refused until the mark reads clear */
	fresh();
	read_fail = 1u << U_COPY_A;
	boot();
	CHECK(mg_bk_setup_unknown() && mg_bk_set_up() && !ph_hello(false) &&
		      status_is("error_pairing_unavailable"),
	      "unreadable unpair mark on an unset device: fails closed as set up, hello refused");
	mg_bk_setup_disconnected();
	read_fail = 0;
	unpair_retry();
	CHECK(!mg_bk_setup_unknown() && !mg_bk_set_up() && ph_hello(false) && mgls_confirm_armed(&s_ls),
	      "unpair mark reads clear: unset again, hello admitted");
	mg_bk_setup_disconnected();
}

/* A fault arising after 2^31 ms of uptime (or 2^31 ms after a prior recovery) isn't stalled behind an old
 * s_owner_retry_ms deadline: the retry timer stays disarmed while nothing is pending, so recovery runs within
 * OWNER_RETRY_MS. */
static void owner_retry_past_half_wrap(void)
{
	fresh();
	mgls_credentials_t o = cred_named(K_OLD, "old"), c = cred_named(K_NEW, "new");
	CHECK(ls_commit(NULL, &o) == 0 && !s_owner_pending && !s_owner_retry_armed, "set up cleanly");

	now_ms = 0x80001000u;   /* past 2^31 ms: signed (now_ms - 0) < 0 */
	mg_bk_setup_poll(now_ms);
	erase_fault[1].n = 1;
	read_fail = 1u << 0;
	CHECK(ls_commit(NULL, &c) != 0 && s_store.cur == -2 && s_owner_pending && !s_owner_retry_armed,
	      "fault at uptime past 2^31 ms latches unreadable without an armed timer");
	mg_bk_setup_poll(now_ms);
	CHECK(s_store.cur == -2 && s_owner_retry_armed, "first retry ran immediately and armed the deadline");
	read_fail = 0;
	now_ms += OWNER_RETRY_MS / 2;
	mg_bk_setup_poll(now_ms);
	CHECK(s_store.cur == -2, "armed retry waits for OWNER_RETRY_MS");
	now_ms += OWNER_RETRY_MS - OWNER_RETRY_MS / 2;
	mg_bk_setup_poll(now_ms);
	CHECK(!mg_bk_setup_unknown() && !s_owner_pending && !s_owner_retry_armed && holds(K_OLD),
	      "retried within OWNER_RETRY_MS and recovered, disarming the timer");

	now_ms = s_owner_retry_ms + 0x80001000u;
	read_fail = 1u << O_SECTOR;
	owner_sync(false);
	CHECK(s_owner_pending && !s_owner_retry_armed, "new fault 2^31 ms after recovery");
	read_fail = 0;
	now_ms += OWNER_RETRY_MS;
	mg_bk_setup_poll(now_ms);
	CHECK(!s_owner_pending && !s_owner_retry_armed, "retried within OWNER_RETRY_MS after second half-wrap");
}

int main(void)
{
	eyes_start();
	header_that_stays();
	failed_save();
	take_back_failed();
	read_back_failed();
	undo_failed();
	undo_silent();
	unreadable();
	boot_unsettled();
	record_unloaded();
	forget_failed();
	forget_two_sets();
	owner_record();
	late_read_failure();
	early_writes();
	settings_unreadable_load();
	boot_unreadable_set();
	reset();
	reset_leaves_no_network();
	refresh_with_journal_open();
	unpairs();
	unpair_cuts();
	unpair_torn_slot();
	unpair_holds_radio();
	unpair_copy_cuts();
	unpair_card_and_repeats();
	unpair_reset_over();
	unpair_kind();
	silent_erases();
	unloaded_record_silent();
	unpair_reset_kept();
	journal_silent();
	journal_write_fault();
	unpair_forget_stuck();
	resetup_refresh_only();
	unpair_unreadable();
	unpair_copies();
	unpair_backoff();
	unpair_core_clear();
	first_setup();
	resetup();
	resetup_holds_old_pair();
	resetup_ends_uncommitted();
	unconfirmed_holds_nothing();
	prompt_press_after_shown();
	prompt_key_held_before();
	prompt_key_after_shown();
	prompt_key_resetup();
	prompt_key_hidden();
	prompt_key_word();
	stored_node_id();
	legacy_set_names_no_id();
	setup_unreadable_held();
	owner_retry_past_half_wrap();
	printf("%s setup records: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
