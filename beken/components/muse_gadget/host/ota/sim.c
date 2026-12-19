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

/* sim.c: see sim.h. */
#include "sim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zlib.h>

#define SECTOR 4096u
#define OTA_OFF ((uint32_t)CONFIG_OTA_PARTITION_OFFSET)
#define OTA_SIZE ((uint32_t)CONFIG_OTA_PARTITION_SIZE)
#define APP_OFF ((uint32_t)CONFIG_APPLICATION_PARTITION_OFFSET)
#define BL_SIZE ((uint32_t)CONFIG_BOOTLOADER_PARTITION_SIZE)

uint8_t sim_flash[SIM_FLASH_SIZE];
/* Faults the driver can't see (the SDK's erase returns OK whatever it did): every Nth sector erase does nothing, or
 * every Nth program is dropped (a busy chip). 0: none. */
unsigned sim_erase_skip_every, sim_program_drop_every;
static unsigned s_erases, s_programs;
bool sim_claim_held;
uint32_t sim_claim_gen, sim_owner_gen;
uint8_t *sim_app;
uint32_t sim_app_len, sim_app_cap;

static long s_ops, s_cut = -1, s_bl_ops, s_bl_cut = -1;
static bool s_dead, s_quiet;
static unsigned s_viol, s_bad;

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void wr32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

uint32_t sim_fnv(const uint8_t *p, uint32_t n)
{
	uint32_t h = 0x811C9DC5u;
	while (n--) {
		h = (h ^ *p++) * 0x01000193u;
	}
	return h;
}

void sim_quiet(bool q)
{
	s_quiet = q;
}

void sim_flash_erase_all(void)
{
	memset(sim_flash, 0xFF, sizeof(sim_flash));
}

void sim_cut_at(long n)
{
	s_cut = n < 0 ? -1 : s_ops + n;
}

long sim_ops(void)
{
	return s_ops;
}

bool sim_dead(void)
{
	return s_dead;
}

void sim_power_on(void)
{
	s_dead = false;
	s_cut = -1;
}

unsigned sim_violations(void)
{
	return s_viol;
}

unsigned sim_bad_programs(void)
{
	return s_bad;
}

void sim_clear_counters(void)
{
	s_viol = s_bad = 0;
}

/* The engine may write only these (mg_bk_ota.c's guard is under test too). */
static bool engine_range(uint32_t a, uint32_t n)
{
	uint32_t rec = MG_BK_OTA_REC_ADDR;
	return (a >= OTA_OFF && a + n <= OTA_OFF + OTA_SIZE) || (a >= rec && a + n <= rec + SECTOR);
}

/* ---- the engine's port ---- */
/* The requests the board's flash client sends for each call (flash_client.c: every read and program in 512-byte
 * requests), and the writer's pauses. */
static sim_req_t s_req;

static unsigned requests(uint32_t n)
{
	return (n + 511) / 512;
}

void sim_req_reset(void)
{
	memset(&s_req, 0, sizeof(s_req));
}

sim_req_t sim_req(void)
{
	return s_req;
}

void mg_bk_ota_port_pause(uint32_t ms)
{
	s_req.pauses++;
	s_req.pause_ms += ms;
	s_req.last_pause = true;
}

int mg_bk_ota_port_read(uint32_t addr, void *buf, uint32_t n)
{
	s_req.reads += requests(n);
	s_req.last_pause = false;
	if (s_dead || addr >= SIM_FLASH_SIZE || n > SIM_FLASH_SIZE - addr) {
		return -1;
	}
	memcpy(buf, sim_flash + addr, n);
	return 0;
}

static bool torn(long *ops, long cut)
{
	return (*ops)++ == cut;
}

/* A torn operation leaves every bit undecided: an erase sets a random subset of the sector's bits, a program
 * clears a random subset of the bits it was clearing. */
static uint32_t s_rnd = 1;
static uint8_t rnd8(void)
{
	s_rnd = s_rnd * 1103515245u + 12345u;
	return (uint8_t)(s_rnd >> 16);
}

int mg_bk_ota_port_erase(uint32_t addr)
{
	s_req.erases++;
	s_req.last_pause = false;
	if (s_dead || mg_bk_ota_claim_stale(sim_claim_held, sim_claim_gen, sim_owner_gen)) {
		return -1;
	}
	if (addr % SECTOR || !engine_range(addr, SECTOR)) {
		s_viol++;
		return -1;
	}
	if (torn(&s_ops, s_cut)) {
		s_rnd = (uint32_t)s_ops;
		for (uint32_t i = 0; i < SECTOR; i++) {
			sim_flash[addr + i] |= rnd8();
		}
		s_dead = true;
		return -1;
	}
	if (sim_erase_skip_every && ++s_erases % sim_erase_skip_every == 0) {
		return 0;   /* "erased" */
	}
	memset(sim_flash + addr, 0xFF, SECTOR);
	return 0;
}

int mg_bk_ota_port_program(uint32_t addr, const void *buf, uint32_t n)
{
	const uint8_t *p = buf;
	s_req.programs += requests(n);
	s_req.last_pause = false;
	if (s_dead || mg_bk_ota_claim_stale(sim_claim_held, sim_claim_gen, sim_owner_gen)) {
		return -1;
	}
	if (!n || !engine_range(addr, n)) {
		s_viol++;
		return -1;
	}
	bool cut = torn(&s_ops, s_cut);
	if (cut) {
		s_dead = true;
		s_rnd = (uint32_t)s_ops;
	}
	if (!cut && sim_program_drop_every && ++s_programs % sim_program_drop_every == 0) {
		return 0;   /* the chip was busy: nothing written, and the driver can't tell */
	}
	for (uint32_t i = 0; i < n; i++) {
		if ((sim_flash[addr + i] & p[i]) != p[i]) {
			s_bad++;
		}
		sim_flash[addr + i] &= cut ? (uint8_t)(p[i] | rnd8()) : p[i];
	}
	return cut ? -1 : 0;
}

/* ---- allocations ---- */
#define MAXB 64
static struct {
	void *p;
	uint32_t n;
} s_blk[MAXB];
static unsigned s_allocs, s_fail_at;   /* allocations to go to the one that fails (0: none) */

void *mg_bk_ota_port_alloc(uint32_t n, bool dma)
{
	(void)dma;
	if (s_fail_at && --s_fail_at == 0) {
		return NULL;
	}
	for (int i = 0; i < MAXB; i++) {
		if (!s_blk[i].p) {
			s_blk[i].p = malloc(n ? n : 1);
			memset(s_blk[i].p, 0xA5, n);   /* the engine must not rely on zeroed memory */
			s_blk[i].n = n;
			s_allocs++;
			return s_blk[i].p;
		}
	}
	return NULL;
}

void mg_bk_ota_port_free(void *p)
{
	if (!p) {
		return;
	}
	for (int i = 0; i < MAXB; i++) {
		if (s_blk[i].p == p) {
			free(p);
			s_blk[i].p = NULL;
			s_blk[i].n = 0;
			return;
		}
	}
	fprintf(stderr, "BUG: free of a block the engine doesn't hold\n");
	abort();
}

uint32_t sim_held(void)
{
	uint32_t t = 0;
	for (int i = 0; i < MAXB; i++) {
		t += s_blk[i].n;
	}
	return t;
}

unsigned sim_allocs(void)
{
	return s_allocs;
}

void sim_free_all(void)
{
	for (int i = 0; i < MAXB; i++) {
		free(s_blk[i].p);
		s_blk[i].p = NULL;
		s_blk[i].n = 0;
	}
	mg_bk_ota_test_reboot();
}

void sim_mem_fail(unsigned n)
{
	s_fail_at = n;
}

static char s_logs[32][120];
static unsigned s_nlogs;

unsigned sim_log_count(const char *needle)
{
	unsigned n = 0;
	for (unsigned i = 0; i < 32 && i < s_nlogs; i++) {
		n += strstr(s_logs[i], needle) != NULL;
	}
	return n;
}

const char *sim_log_find(const char *needle)
{
	for (unsigned i = 0; i < 32 && i < s_nlogs; i++) {
		if (strstr(s_logs[i], needle)) {
			return s_logs[i];
		}
	}
	return "";
}

void sim_log_clear(void)
{
	s_nlogs = 0;
}

void mg_bk_ota_port_log(const char *line)
{
	snprintf(s_logs[s_nlogs++ % 32], sizeof(s_logs[0]), "%s", line);
	if (!s_quiet) {
		fprintf(stderr, "  [engine] %s\n", line);
	}
}

/* ---- the running image ---- */
static mg_bk_image_id_t s_run;

const mg_bk_image_id_t *sim_running(void)
{
	memset(&s_run, 0, sizeof(s_run));
	memcpy(s_run.magic, MG_BK_IMAGE_ID_MAGIC, 8);
	memcpy(s_run.model, "????", 4);
	for (uint32_t i = 0; sim_app && i + sizeof(s_run) <= sim_app_len; i++) {
		if (sim_app[i] == 'M' && !memcmp(sim_app + i, MG_BK_IMAGE_ID_MAGIC, 8)) {
			memcpy(&s_run, sim_app + i, sizeof(s_run));
			break;
		}
	}
	return &s_run;
}

const mg_bk_image_id_t *mg_bk_ota_port_self(void)
{
	return sim_running();
}

void sim_install(const uint8_t *raw, uint32_t n)
{
	sim_app_cap = (OTA_OFF - APP_OFF) / 34 * 32;
	if (!sim_app) {
		sim_app = malloc(sim_app_cap);
	}
	memset(sim_app, 0xFF, sim_app_cap);
	memcpy(sim_app, raw, n);
	sim_app_len = n;
}

/* ---- the bootloader region ---- */
static uint16_t crc16(const uint8_t *d, int n)
{
	uint32_t crc = 0xFFFF;
	for (int i = 0; i < n; i++) {
		crc ^= (uint32_t)d[i] << 8;
		for (int k = 0; k < 8; k++) {
			crc = (crc & 0x8000) ? (crc << 1) ^ 0x8005 : crc << 1;
			crc &= 0xFFFF;
		}
	}
	return (uint16_t)crc;
}

void sim_bootloader_region(const uint8_t *phys, uint32_t n)
{
	memset(sim_flash, 0xFF, BL_SIZE);
	memcpy(sim_flash, phys, n < BL_SIZE ? n : BL_SIZE);
}

static void pt_put(uint8_t *e, const char *name, const char *flash, uint32_t off, uint32_t len)
{
	memset(e, 0, 64);
	wr32(e, 0x45503130u);
	strncpy((char *)e + 4, name, 24);
	strncpy((char *)e + 28, flash, 24);
	wr32(e + 52, off);
	wr32(e + 56, len);
	wr32(e + 60, (uint32_t)crc32(0, e, 60));
}

/* Like the SDK's bootloader.bin with its table appended (bk_ota_pack.py handle_bootloader_bin). */
void sim_bootloader_synthetic(uint32_t download_off, bool download_crc)
{
	static uint8_t v[52608];
	uint32_t x = 12345;
	for (uint32_t i = 0; i < sizeof(v); i++) {
		x = x * 1103515245u + 12345u;
		v[i] = (uint8_t)(x >> 16);
	}
	wr32(v + 0x3768, 0x45503130u);   /* the magic as a literal in code, as in the real one: no table there */
	pt_put(v + 0xCC80, "bootloader", "beken_onchip_crc", 0, 0x11000);
	pt_put(v + 0xCCC0, "app", "beken_onchip_crc", APP_OFF, 0x165000);
	pt_put(v + 0xCD00, "app1", "beken_onchip_crc", 0x176000, 0x31F000);
	pt_put(v + 0xCD40, "download", download_crc ? "beken_onchip_crc" : "beken_onchip", download_off, OTA_SIZE);
	memset(sim_flash, 0xFF, BL_SIZE);
	for (uint32_t b = 0; b < sizeof(v) / 32; b++) {
		memcpy(sim_flash + b * 34, v + b * 32, 32);
		uint16_t c = crc16(v + b * 32, 32);
		sim_flash[b * 34 + 32] = (uint8_t)(c >> 8);
		sim_flash[b * 34 + 33] = (uint8_t)c;
	}
}

/* ---- the bootloader model ---- */
const char *sim_bl_name(int r)
{
	static const char *n[] = {"nothing", "installed", "rejected", "cut", "LOOP", "BRICK", "OVERRUN"};
	return r >= 0 && r <= BL_OVERRUN ? n[r] : "?";
}

long sim_bl_ops(void)
{
	return s_bl_ops;
}

static bool bl_op(void)
{
	return s_bl_ops++ == s_bl_cut;
}

/* Its partition lookup (fal_partition_find): the entry named `name` in its own table. */
static bool bl_find(const char *name, uint32_t *off)
{
	uint8_t v[34 * 4];
	for (uint32_t b = 0; b + 4 <= BL_SIZE / 34; b++) {
		if (rd32(sim_flash + b * 34) != 0x45503130u) {
			continue;
		}
		for (int k = 0; k < 4; k++) {
			memcpy(v + 32 * k, sim_flash + (b + k) * 34, 32);
		}
		if (rd32(v + 60) != (uint32_t)crc32(0, v, 60)) {
			continue;
		}
		for (int e = 0; e < 8; e++) {
			uint8_t ent[64];
			for (int k = 0; k < 2; k++) {
				memcpy(ent + 32 * k, sim_flash + (b + 2 * e + k) * 34, 32);
			}
			if (rd32(ent) != 0x45503130u || rd32(ent + 60) != (uint32_t)crc32(0, ent, 60)) {
				return false;
			}
			if (!strncmp((char *)ent + 4, name, 24)) {
				*off = rd32(ent + 52);
				return true;
			}
		}
		return false;
	}
	return false;
}

static void bl_erase_head(void)
{
	if (bl_op()) {
		s_rnd = (uint32_t)s_bl_ops;
		for (uint32_t i = 0; i < SECTOR; i++) {   /* torn */
			sim_flash[OTA_OFF + i] |= rnd8();
		}
		return;
	}
	memset(sim_flash + OTA_OFF, 0xFF, SECTOR);
}

int sim_bootloader(long cut)
{
	static const uint8_t key[32] = {'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'A', 'B', 'C', 'D', 'E', 'F',
					'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};
	uint8_t iv[16] = {'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};
	const uint8_t *h = sim_flash + OTA_OFF;
	s_bl_ops = 0;
	s_bl_cut = cut;
	bool blank = true;
	for (int i = 0; i < 32; i++) {
		blank &= h[i] == 0xFF;
	}
	if (blank) {
		return BL_NOTHING;               /* dl part NO_OTA_DATA: boots the app */
	}
	if (!memcmp(h, "bkbl", 4)) {
		return BL_BRICK;                 /* a differential package: never ours */
	}
	if (rd32(h) != 0x004C4252u) {
		return BL_NOTHING;               /* NO_RBL_HEAD: boots the app, erases nothing */
	}
	char name[17] = {0};
	memcpy(name, h + 12, 16);
	uint32_t part;
	if (!bl_find(name, &part)) {
		return BL_BRICK;                 /* it would dereference a missing partition */
	}
	if (rd32(h + 92) != (uint32_t)crc32(0, h, 92)) {
		bl_erase_head();
		return BL_REJECTED;              /* head CRC32 fail: erased, boots the app */
	}
	uint32_t pkg = rd32(h + 88), raw = rd32(h + 84);
	if (pkg > OTA_SIZE - 96 || rd32(h + 76) != (uint32_t)crc32(0, h + 96, pkg)) {
		bl_erase_head();
		return BL_REJECTED;              /* body CRC32 failed */
	}
	if (part < 0x11000) {
		return BL_BRICK;                 /* its erase reboots below 0x11000, the package stays: a loop */
	}
	if (part != APP_OFF) {
		return BL_BRICK;                 /* installs an image where none boots */
	}
	/* dm_erase_dest_partition(app, download - app): 64 KiB at a time */
	for (uint32_t a = 0; a < (OTA_OFF - APP_OFF); a += 0x10000) {
		if (bl_op()) {
			memset(sim_app, 0xFF, sim_app_cap / 2);
			return BL_CUT;
		}
	}
	memset(sim_app, 0xFF, sim_app_cap);
	sim_app_len = 0;
	mg_bk_aes_t *aes = malloc(sizeof(*aes));
	mg_bk_aes_init(aes, key);
	z_stream z;
	memset(&z, 0, sizeof(z));
	inflateInit2(&z, 16 + MAX_WBITS);
	uint8_t in[16384], dec[16384], out[16384];
	uint32_t pos = 0, w = 0;
	int zr = Z_OK, rc = BL_INSTALLED;
	while (pos < pkg && zr != Z_STREAM_END) {
		uint32_t n = pkg - pos < sizeof(in) ? pkg - pos : sizeof(in);
		memcpy(in, h + 96 + pos, n);
		mg_bk_aes_cbc_decrypt(aes, iv, in, dec, n);
		pos += n;
		z.next_in = dec;
		z.avail_in = n;
		do {
			z.next_out = out;
			z.avail_out = sizeof(out);
			zr = inflate(&z, Z_NO_FLUSH);
			uint32_t k = sizeof(out) - z.avail_out;
			if (w + k > sim_app_cap) {
				rc = BL_OVERRUN;         /* it would write on into download and past it */
				goto done;
			}
			if (k && bl_op()) {
				memcpy(sim_app + w, out, k / 2);
				rc = BL_CUT;
				goto done;
			}
			memcpy(sim_app + w, out, k);
			w += k;
		} while (z.avail_out == 0 && zr == Z_OK);
		if (zr != Z_OK && zr != Z_STREAM_END && zr != Z_BUF_ERROR) {
			rc = BL_LOOP;                /* "other situations": reboots, the package stays: a loop */
			goto done;
		}
	}
	if (zr != Z_STREAM_END || sim_fnv(sim_app, raw) != rd32(h + 80)) {
		rc = BL_LOOP;                    /* img hash err: reboots, the package stays: a loop */
		goto done;
	}
	sim_app_len = raw;
	bl_erase_head();
	if (s_bl_ops - 1 == s_bl_cut) {
		rc = BL_CUT;                     /* installed, its last erase torn */
	}
done:
	inflateEnd(&z);
	free(aes);
	return rc;
}
