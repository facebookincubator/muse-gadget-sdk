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
 * test_store: mg_bk_store.c's settings record on a host flash whose erases and writes can report success without
 * taking. The record carries its owner, written with it: an older record has none known, an owner change's defaults
 * are stored with the new owner, and the new owner's next write keeps them theirs. They count as stored only when what
 * reads back is what was written: an older valid copy left where they went isn't, and a boot then loads the former
 * owner's settings and owner, so the owner change is still owed (mg_bk_setup.c resets them again). A copy that can't
 * be read makes the settings unknown: the other copy is never taken for them, nothing is written or reset until a
 * reload reads both. The file under test is included whole (its records are static).
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../mg_bk_store.c"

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

/* ---- usr_config on the host, NOR flash; a sector's erases and writes do nothing while its bit is in silent ---- */
static uint8_t flash[15 * SECTOR];
static uint32_t silent, read_fail;   /* a sector's reads fail while its bit is in read_fail */

static int sector_of(uint32_t addr)
{
	return (int)((addr - BASE) / SECTOR);
}

bk_err_t bk_flash_erase_sector(uint32_t addr)
{
	if (!(silent & (1u << sector_of(addr)))) {
		memset(flash + (addr - BASE), 0xFF, SECTOR);
	}
	return BK_OK;
}

bk_err_t bk_flash_write_bytes(uint32_t addr, const uint8_t *data, uint32_t len)
{
	if (!(silent & (1u << sector_of(addr)))) {
		for (uint32_t i = 0; i < len; i++) {
			flash[addr - BASE + i] &= data[i];
		}
	}
	return BK_OK;
}

bk_err_t bk_flash_read_bytes(uint32_t addr, uint8_t *data, uint32_t len)
{
	if (read_fail & (1u << sector_of(addr))) {
		return -1;
	}
	memcpy(data, flash + (addr - BASE), len);
	return BK_OK;
}

/* ---- the rest of the board ---- */
void mg_settings_defaults(mg_settings_t *s)
{
	memset(s, 0, sizeof(*s));
}

void mg_bk_audio_set_volume(uint8_t volume)
{
	(void)volume;
}

static int motion_reloads;
void mg_bk_motion_reloaded(void)
{
	motion_reloads++;
}

/* What a boot starts from: these records, nothing in RAM. */
static void boot(void)
{
	memset(&s_set, 0, sizeof(s_set));
	s_set_slot = -1;
	mg_bk_store_init();
}

static bool owner_is(const mg_owner_t *want)
{
	mg_owner_t o;
	mg_bk_store_owner(&o);
	return !memcmp(&o, want, sizeof(o));
}

int main(void)
{
	const mg_owner_t a = {.kind = MG_OWNER_SET, .khash = {1, 2, 3}}, b = {.kind = MG_OWNER_SET, .khash = {4, 5, 6}};
	const mg_owner_t unknown = {.kind = MG_OWNER_UNKNOWN};
	memset(flash, 0xFF, sizeof(flash));
	boot();
	mg_bk_set_speaker_volume(30, true);   /* copy 0 */
	mg_bk_set_speaker_volume(35, true);   /* copy 1: the next write goes to copy 0 */
	boot();
	CHECK(mg_bk_speaker_volume() == 35 && owner_is(&unknown), "the level stored, no owner known (an older record)");
	CHECK(mg_bk_store_mark_owner(&a) == 0, "recorded as A's");
	boot();
	CHECK(mg_bk_speaker_volume() == 35 && owner_is(&a), "a boot loads A's level, A's");

	silent = 1u << (2 + !s_set_slot);   /* the copy it writes next: its erase and write report success, nothing taken */
	CHECK(mg_bk_store_forget_owner(&b) < 0,
	      "defaults that didn't take: not stored, though an older copy reads back valid");
	CHECK(mg_bk_speaker_volume() == 60 && owner_is(&b), "the RAM is B's defaults");
	silent = 0;
	boot();
	CHECK(mg_bk_speaker_volume() == 35 && owner_is(&a),
	      "and a boot loads A's level and owner: the owner change is still owed");

	CHECK(mg_bk_store_forget_owner(&b) == 0, "defaults that take: stored as B's");
	mg_bk_set_speaker_volume(45, true);   /* B's phone, right after */
	boot();
	CHECK(mg_bk_speaker_volume() == 45 && owner_is(&b), "a boot loads B's own level, B's");

	/* A's settings, B's defaults not taking, B's first write taking, then a boot that can't read B's copy: unknown, the
	 * other copy (A's) never taken, nothing written; read again once it reads: B's level */
	CHECK(mg_bk_store_mark_owner(&a) == 0 && mg_bk_store_forget_owner(&a) == 0, "A's again");
	mg_bk_set_speaker_volume(30, true);
	silent = 1u << (2 + !s_set_slot);
	CHECK(mg_bk_store_forget_owner(&b) < 0, "B's defaults not taking");
	silent = 0;
	mg_bk_set_speaker_volume(45, true);   /* B's first write */
	int b_copy = s_set_slot;
	static uint8_t before[2 * SECTOR];
	memcpy(before, flash + 2 * SECTOR, sizeof(before));
	read_fail = 1u << (2 + b_copy);
	boot();
	const mg_owner_t unread = {.kind = MG_OWNER_UNREADABLE};
	CHECK(owner_is(&unread) && mg_bk_speaker_volume() == 60, "a copy that can't be read: unknown, defaults in RAM");
	CHECK(mg_bk_store_forget_owner(&b) < 0 && mg_bk_store_mark_owner(&b) < 0 && owner_is(&unread),
	      "nothing resets or records an owner while unknown");
	mg_bk_set_speaker_volume(10, true);   /* a level set meanwhile: applied live, not stored */
	CHECK(mg_bk_store_reload() < 0 && !memcmp(before, flash + 2 * SECTOR, sizeof(before)) && motion_reloads == 0,
	      "nothing written over either copy while it can't be read, a reload still failing");
	CHECK(mg_bk_speaker_volume() == 10 && owner_is(&unread),
	      "a failed reload keeps the RAM as it was: the level set meanwhile stays");
	mg_bk_set_speaker_volume((uint8_t)(mg_bk_speaker_volume() + 10), true);   /* S3's step */
	CHECK(mg_bk_speaker_volume() == 20 && !memcmp(before, flash + 2 * SECTOR, sizeof(before)),
	      "and S3 steps from it, still not stored");
	read_fail = 0;
	CHECK(mg_bk_store_reload() == 0 && mg_bk_speaker_volume() == 45 && owner_is(&b) && motion_reloads == 1,
	      "both read: B's own level, B's, and the motion component told");

	printf("%s settings store: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails ? 1 : 0;
}
