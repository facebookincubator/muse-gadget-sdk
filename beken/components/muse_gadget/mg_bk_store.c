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
 * The gadget's records in the usr_config partition (60 KiB, 4 KiB sectors):
 *   sector 0, 1  the Link setup set (mgls_store.h: two slots, atomic replace)
 *   sector 2, 3  settings (protocol settings, speaker level, clock offset; v2: the
 *                motion component's vibration switch, bench wake time and axis map),
 *                two copies, the newer valid one wins
 *   sector 4     the Muse Gadgets SDK token
 *   sector 5     the boot guard's count
 *   sector 6     the firmware update record (mg_bk_ota.c)
 *   sector 7, 8  the Wi-Fi networks and Muse endpoints (mg_bk_wifi.c, components/mg_wifi), two copies
 *   sector 9, 10 the refreshed device token pair's expiry (components/mg_cmd), two copies
 *   sector 11-13 a Link setup commit's journal: copies of sectors 7 and 8, its header (mg_bk_setup.c); while an
 *                unpair is under way (no journal then), 11 and 12 hold its mark instead
 *   sector 14    whose set the card's files belong to (mg_bk_setup.c; the settings record carries its own owner)
 * Records carry a magic, a sequence number and a CRC-32; a torn write leaves
 * the previous copy.
 */
#include <stddef.h>
#include <string.h>

#include <components/log.h>
#include <driver/flash.h>
#include <os/mem.h>
#include <os/os.h>

#include "partitions_gen.h"

#include "mg_bk.h"
#include "mg_bk_priv.h"

#define TAG "mg.store"

#define SECTOR 4096u
#define BASE CONFIG_USR_CONFIG_PARTITION_OFFSET
#define SIZE CONFIG_USR_CONFIG_PARTITION_SIZE
#define SET_SECTOR(i) (BASE + (2u + (unsigned)(i)) * SECTOR)
#define TOKEN_SECTOR (BASE + 4u * SECTOR)
#define BOOT_SECTOR (BASE + 5u * SECTOR)

_Static_assert(SIZE >= 15 * SECTOR, "usr_config holds the gadget's sectors 0-14");

#define MG_SDK_TOKEN_MAX 96   /* MGLS_SDK_TOKEN_MAX */

#define SET_MAGIC 0x3153474Du   /* "MGS1" */
#define TOK_MAGIC 0x4B54474Du   /* "MGTK" */

typedef struct {
	uint32_t magic;
	uint32_t seq;
	uint16_t len;      /* bytes of body */
	uint16_t version;
	mg_settings_t mg;
	uint8_t speaker_volume;
	uint8_t clock_flags;
	int16_t clock_offset_min;
	/* v2, carved from v1's zeroed reserved bytes (same size, so a v1 record reads as v2 with defaults: 0 = on,
	 * the build's wake time, the default axis map) */
	uint8_t haptics_off;
	uint8_t reserved2;
	uint16_t power_wake_s;
	uint16_t motion_map;
	mg_owner_t owner;   /* whose settings these are; from the reserved bytes, so an older record is MG_OWNER_UNKNOWN */
	uint8_t reserved[1];
	uint32_t crc;      /* over everything above */
} settings_rec_t;

_Static_assert(offsetof(settings_rec_t, crc) == offsetof(settings_rec_t, clock_offset_min) + 2 + 16,
	       "v2 keeps v1's layout: the 16 bytes after clock_offset_min, then the crc");

typedef struct {
	uint32_t magic;
	uint16_t len;
	uint16_t reserved;
	char tok[MG_SDK_TOKEN_MAX];
	uint32_t crc;
} token_rec_t;

static beken_mutex_t s_flash_lock;
/* The settings record: changed and written from the key task, the console, the worker and the motion component. */
static beken_mutex_t s_set_lock;
static settings_rec_t s_set;
static int s_set_slot = -1;
/* The level the speaker plays at: s_set's (the stored one, or the last a save set), or one a call without save set
 * (a central on an unset gadget), which nothing stores. */
static uint8_t s_live_volume;
static token_rec_t s_tok;
static bool s_tok_ok;

uint32_t mg_bk_crc32(const void *data, size_t len)
{
	const uint8_t *p = data;
	uint32_t c = 0xFFFFFFFFu;
	while (len--) {
		c ^= *p++;
		for (int k = 0; k < 8; k++) {
			c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
		}
	}
	return ~c;
}

static bool in_range(uint32_t addr, uint32_t len)
{
	return addr >= BASE && len <= SIZE && addr - BASE <= SIZE - len;
}

/* The AP's flash client lifts the write protection itself (bk_flash_set_protect_type is a no-op there). */
int mg_bk_flash_erase(uint32_t addr, uint32_t len)
{
	if (!in_range(addr, len) || (addr % SECTOR) || (len % SECTOR)) {
		return -1;
	}
	rtos_lock_mutex(&s_flash_lock);
	int rc = 0;
	for (uint32_t a = addr; a < addr + len; a += SECTOR) {
		if (bk_flash_erase_sector(a) != BK_OK) {
			rc = -2;
			break;
		}
	}
	rtos_unlock_mutex(&s_flash_lock);
	return rc;
}

int mg_bk_flash_write(uint32_t addr, const void *data, uint32_t len)
{
	if (!in_range(addr, len)) {
		return -1;
	}
	rtos_lock_mutex(&s_flash_lock);
	int rc = bk_flash_write_bytes(addr, data, len) == BK_OK ? 0 : -2;
	rtos_unlock_mutex(&s_flash_lock);
	return rc;
}

int mg_bk_flash_ota(uint32_t addr, const void *data, uint32_t len)
{
	const uint32_t o = CONFIG_OTA_PARTITION_OFFSET, os_ = CONFIG_OTA_PARTITION_SIZE, u = BASE + 6u * SECTOR;
	bool ota = addr >= o && len <= os_ && addr - o <= os_ - len;
	bool rec = addr >= u && len <= SECTOR && addr - u <= SECTOR - len;   /* sector 6 only (7-8: Wi-Fi) */
	if (!len || (!ota && !rec) || (!data && (addr % SECTOR || len != SECTOR))) {
		return -1;
	}
	rtos_lock_mutex(&s_flash_lock);
	int rc = (data ? bk_flash_write_bytes(addr, data, len) : bk_flash_erase_sector(addr)) == BK_OK ? 0 : -2;
	rtos_unlock_mutex(&s_flash_lock);
	return rc;
}

int mg_bk_flash_read(uint32_t addr, void *data, uint32_t len)
{
	if (!in_range(addr, len)) {
		return -1;
	}
	return bk_flash_read_bytes(addr, data, len) == BK_OK ? 0 : -2;
}

uint32_t mg_bk_store_setup_slot(int i)
{
	return BASE + (uint32_t)i * SECTOR;
}

static bool set_valid(const settings_rec_t *r)
{
	return r->magic == SET_MAGIC && r->len == sizeof(*r) &&
	       r->crc == mg_bk_crc32(r, offsetof(settings_rec_t, crc));
}

static void settings_defaults(settings_rec_t *r)
{
	memset(r, 0, sizeof(*r));
	mg_settings_defaults(&r->mg);
	r->speaker_volume = 60;
	r->len = sizeof(*r);
	r->version = 2;
}

static void set_lock(void)
{
	if (s_set_lock) {
		rtos_lock_mutex(&s_set_lock);
	}
}

static void set_unlock(void)
{
	if (s_set_lock) {
		rtos_unlock_mutex(&s_set_lock);
	}
}

/* A copy's read failed at the load: nothing known, nothing written until a reload reads both. */
static bool s_set_unread;

static const char *set_from(void)
{
	if (s_set_unread) {
		return "unknown (a copy couldn't be read)";
	}
	return s_set_slot < 0 ? "defaults" : s_set_slot ? "copy 1" : "copy 0";
}

/* Under set_lock, with the change already in s_set. 0 once the record reads back from flash as written (its sequence
 * and contents: a write or an erase that reported success without taking leaves the copy there before), or < 0 (the
 * copy written before stays the one a boot loads; refused while the settings are unknown). */
static int settings_write(void)
{
	if (s_set_unread) {
		BK_LOGW(TAG, "settings: a copy couldn't be read: not stored until both read\r\n");
		return -1;   /* never erase a copy that may be the newest */
	}
	int slot = s_set_slot < 0 ? 0 : !s_set_slot;
	s_set.magic = SET_MAGIC;
	s_set.len = sizeof(s_set);
	s_set.version = 2;
	s_set.seq++;
	s_set.crc = mg_bk_crc32(&s_set, offsetof(settings_rec_t, crc));
	if (mg_bk_flash_erase(SET_SECTOR(slot), SECTOR) || mg_bk_flash_write(SET_SECTOR(slot), &s_set, sizeof(s_set))) {
		BK_LOGE(TAG, "settings: write to copy %d failed\r\n", slot);
		return -1;
	}
	settings_rec_t back;
	if (mg_bk_flash_read(SET_SECTOR(slot), &back, sizeof(back)) || memcmp(&back, &s_set, sizeof(back))) {
		BK_LOGE(TAG, "settings: copy %d didn't read back\r\n", slot);
		return -1;
	}
	s_set_slot = slot;
	return 0;
}

static bool s_loaded;

/* The owner's settings changed and not yet stored (the level, the protocol's settings, the clock): stored from the mg
 * worker's round (mg_bk_store_poll) once SET_STORE_MS have passed since the first round that saw the change, at most
 * one store a round, so a burst of changes (keys held, a write packed with settings) is one erase; at once by
 * mg_bk_store_flush (a planned restart or power-off). A change to the value already there marks nothing. Any write of
 * the record (an owner's, the motion settings') stores them too. Under set_lock. */
#define SET_STORE_MS 3000u
static bool s_set_dirty, s_set_seen;
static uint32_t s_set_seen_ms;

static void set_stored(int rc)
{
	if (rc == 0) {
		s_set_dirty = s_set_seen = false;
	}
}

void mg_bk_store_poll(uint32_t now_ms)
{
	set_lock();
	if (s_set_dirty && !s_set_seen) {
		s_set_seen = true;
		s_set_seen_ms = now_ms;
	} else if (s_set_dirty && now_ms - s_set_seen_ms >= SET_STORE_MS) {
		int rc = settings_write();
		set_stored(rc);
		s_set_seen_ms = now_ms;   /* not stored (unknown copies, a fault): again a window later */
	}
	set_unlock();
}

void mg_bk_store_flush(void)
{
	set_lock();
	if (s_set_dirty) {
		set_stored(settings_write());
	}
	set_unlock();
}

/* Both copies: true with *out the newer valid one (or the defaults when neither is valid) and *slot its copy (-1);
 * false when a read failed, nothing given (the other copy may be older than the one that failed). */
static bool settings_read(settings_rec_t *out, int *slot)
{
	settings_rec_t a, b;
	bool ra = !mg_bk_flash_read(SET_SECTOR(0), &a, sizeof(a)), rb = !mg_bk_flash_read(SET_SECTOR(1), &b, sizeof(b));
	if (!ra || !rb) {
		return false;
	}
	bool va = set_valid(&a), vb = set_valid(&b);
	if (va && (!vb || (int32_t)(a.seq - b.seq) >= 0)) {
		*out = a;
		*slot = 0;
	} else if (vb) {
		*out = b;
		*slot = 1;
	} else {
		settings_defaults(out);
		*slot = -1;
	}
	if (out->speaker_volume > 100) {
		out->speaker_volume = 60;
	}
	return true;
}

int mg_bk_store_reload(void)
{
	settings_rec_t r;
	int slot;
	set_lock();
	bool was = s_set_unread, got = was && settings_read(&r, &slot);
	if (got) {
		/* the snapshot replaced only by a whole load; a retry that still can't read keeps the RAM as it is (what was
		 * set meanwhile, applied live, keeps stepping from there) */
		s_set = r;
		s_set_slot = slot;
		s_set_unread = false;
		s_set_dirty = s_set_seen = false;   /* what was set meanwhile is undone with the RAM */
		s_live_volume = s_set.speaker_volume;
	}
	uint8_t v = s_set.speaker_volume;
	set_unlock();
	if (got) {
		BK_LOGI(TAG, "settings %s (seq %u) read again\r\n", set_from(), (unsigned)s_set.seq);
		mg_bk_audio_set_volume(v);
		mg_bk_motion_reloaded();   /* the axis map the motion component keeps */
	}
	return s_set_unread ? -1 : 0;
}

int mg_bk_store_init(void)
{
	if ((!s_flash_lock && rtos_init_mutex(&s_flash_lock) != BK_OK) ||
	    (!s_set_lock && rtos_init_mutex(&s_set_lock) != BK_OK)) {
		return -1;
	}
	s_loaded = true;
	/* at init, before anything else runs: a copy that can't be read makes the settings unknown, the defaults in RAM
	 * owned by nobody known, nothing written until a reload reads both (settings_write) */
	s_set_unread = !settings_read(&s_set, &s_set_slot);
	if (s_set_unread) {
		settings_defaults(&s_set);
		s_set.owner.kind = MG_OWNER_UNREADABLE;
		s_set_slot = -1;
	}
	s_live_volume = s_set.speaker_volume;
	s_tok_ok = !mg_bk_flash_read(TOKEN_SECTOR, &s_tok, sizeof(s_tok)) && s_tok.magic == TOK_MAGIC &&
		   s_tok.len > 0 && s_tok.len <= MG_SDK_TOKEN_MAX &&
		   s_tok.crc == mg_bk_crc32(&s_tok, offsetof(token_rec_t, crc));
	if (!s_tok_ok) {
		memset(&s_tok, 0, sizeof(s_tok));
	}
	BK_LOGI(TAG, "settings %s (seq %u), speaker %u, sdk token %s\r\n",
		set_from(), (unsigned)s_set.seq,
		s_set.speaker_volume, s_tok_ok ? "present" : "absent");
	return 0;
}

void mg_bk_store_settings(mg_settings_t *out)
{
	*out = s_set.mg;
}

void mg_bk_store_save_settings(const mg_settings_t *s)
{
	set_lock();
	if (memcmp(&s_set.mg, s, sizeof(*s)) || s_set_slot < 0) {
		s_set.mg = *s;
		s_set_dirty = true;
	}
	set_unlock();
}

void mg_bk_store_clock(int16_t *offset_min, uint8_t *flags)
{
	*offset_min = s_set.clock_offset_min;
	*flags = s_set.clock_flags;
}

void mg_bk_store_save_clock(int16_t offset_min, uint8_t flags)
{
	set_lock();
	if (s_set.clock_offset_min != offset_min || s_set.clock_flags != flags || s_set_slot < 0) {
		s_set.clock_offset_min = offset_min;
		s_set.clock_flags = flags;
		s_set_dirty = true;
	}
	set_unlock();
}

void mg_bk_store_owner(mg_owner_t *out)
{
	set_lock();
	*out = s_set.owner;
	set_unlock();
}

int mg_bk_store_mark_owner(const mg_owner_t *owner)
{
	set_lock();
	int rc = -1;
	if (!s_set_unread) {
		s_set.owner = *owner;
		rc = settings_write();
		set_stored(rc);
	}
	set_unlock();
	return rc;
}

int mg_bk_store_forget_owner(const mg_owner_t *owner)
{
	settings_rec_t d;
	settings_defaults(&d);
	set_lock();
	if (s_set_unread) {
		set_unlock();
		return -1;   /* unknown: never reset (mg_bk_setup.c holds until a reload reads both copies) */
	}
	s_set.mg = d.mg;
	s_set.speaker_volume = d.speaker_volume;
	s_set.clock_offset_min = 0;
	s_set.clock_flags = 0;
	s_set.haptics_off = 0;
	s_set.owner = *owner;
	int rc = settings_write();
	set_stored(rc);
	uint8_t v = s_live_volume = s_set.speaker_volume;
	set_unlock();
	mg_bk_audio_set_volume(v);
	return rc;
}

uint8_t mg_bk_speaker_volume(void)
{
	return s_live_volume;
}

void mg_bk_set_speaker_volume(uint8_t volume, bool save)
{
	if (volume > 100) {
		volume = 100;
	}
	set_lock();
	if (save && (s_set.speaker_volume != volume || s_set_slot < 0)) {
		s_set_dirty = true;   /* stored from the worker's round (mg_bk_store_poll) */
	}
	if (save) {
		s_set.speaker_volume = volume;   /* without save the live level only: a later store keeps the saved one */
	}
	s_live_volume = volume;
	set_unlock();
	mg_bk_audio_set_volume(volume);
}

void mg_bk_motion_settings(mg_bk_motion_settings_t *out)
{
	if (!s_loaded) {
		mg_bk_store_init();   /* the power-off boot reads the wake time before anything else runs */
	}
	out->haptics_on = !s_set.haptics_off;
	out->power_wake_s = s_set.power_wake_s;
	out->motion_map = s_set.motion_map;
}

void mg_bk_set_motion_settings(const mg_bk_motion_settings_t *m)
{
	uint8_t off = m->haptics_on ? 0 : 1;
	set_lock();
	if (s_set.haptics_off != off || s_set.power_wake_s != m->power_wake_s || s_set.motion_map != m->motion_map ||
	    s_set_slot < 0) {
		s_set.haptics_off = off;
		s_set.power_wake_s = m->power_wake_s;
		s_set.motion_map = m->motion_map;
		set_stored(settings_write());   /* at once: the power-off writes the wake time right before it sleeps */
	}
	set_unlock();
}

const char *mg_bk_store_sdk_token(size_t *len)
{
	if (!s_tok_ok) {
		*len = 0;
		return NULL;
	}
	*len = s_tok.len;
	return s_tok.tok;
}

int mg_bk_store_set_sdk_token(const char *tok, size_t len)
{
	if (len == 0 || len > MG_SDK_TOKEN_MAX) {
		return -1;
	}
	token_rec_t r;
	memset(&r, 0, sizeof(r));
	r.magic = TOK_MAGIC;
	r.len = (uint16_t)len;
	memcpy(r.tok, tok, len);
	r.crc = mg_bk_crc32(&r, offsetof(token_rec_t, crc));
	if (mg_bk_flash_erase(TOKEN_SECTOR, SECTOR) || mg_bk_flash_write(TOKEN_SECTOR, &r, sizeof(r))) {
		return -2;
	}
	token_rec_t back;
	if (mg_bk_flash_read(TOKEN_SECTOR, &back, sizeof(back)) || memcmp(&back, &r, sizeof(r))) {
		return -3;
	}
	s_tok = r;
	s_tok_ok = true;
	memset(&r, 0, sizeof(r));
	memset(&back, 0, sizeof(back));
	return 0;
}

/* The boot guard's count: one byte programmed per boot that hasn't proven itself,
 * the sector erased once it has. With mark, programs one byte for this boot;
 * returns the boots before this one that never did. */
static int boot_count(bool mark)
{
	uint8_t b[64];
	int n = 0;
	for (uint32_t off = 0; off < sizeof(b) * 4; off += sizeof(b)) {
		if (mg_bk_flash_read(BOOT_SECTOR + off, b, sizeof(b))) {
			return 0;
		}
		for (size_t i = 0; i < sizeof(b); i++, n++) {
			if (b[i] == 0xFF) {
				if (mark) {
					uint8_t z = 0;
					mg_bk_flash_write(BOOT_SECTOR + (uint32_t)n, &z, 1);
				}
				return n;
			}
		}
	}
	if (mark) {
		mg_bk_flash_erase(BOOT_SECTOR, SECTOR);
	}
	return n;
}

int mg_bk_store_boot_mark(void)
{
	return boot_count(true);
}

int mg_bk_store_boot_count(void)
{
	return boot_count(false);
}

void mg_bk_store_boot_ok(void)
{
	uint8_t b0;
	if (!mg_bk_flash_read(BOOT_SECTOR, &b0, 1) && b0 != 0xFF) {
		mg_bk_flash_erase(BOOT_SECTOR, SECTOR);
	}
}
