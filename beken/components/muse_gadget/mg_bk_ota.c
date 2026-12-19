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
 * The BK7258 update engine (mg_bk_ota.h). docs/ota.md has the package, its
 * signature, the bootloader's install and the flash map; every flash write
 * goes through the range guard below, which allows only the ota partition and
 * the SMP record's sector.
 */
#include "mg_bk_ota.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <mbedtls/ecdsa.h>
#include <zlib.h>

#include "mg_smp.h"
#include "mg_bk_sign_key.h"   /* written by tools/build.sh from the key the build signs with: MG_BK_OTA_PUBKEY */

#define SECTOR MG_BK_OTA_SECTOR
#define HDR MG_BK_OTA_RBL_HDR
#define OTA_OFF ((uint32_t)CONFIG_OTA_PARTITION_OFFSET)
#define OTA_SIZE ((uint32_t)CONFIG_OTA_PARTITION_SIZE)
#define APP_OFF ((uint32_t)CONFIG_APPLICATION_PARTITION_OFFSET)
#define BL_SIZE ((uint32_t)CONFIG_BOOTLOADER_PARTITION_SIZE)
#define REC_ADDR ((uint32_t)MG_BK_OTA_REC_ADDR)

_Static_assert(CONFIG_USR_CONFIG_PARTITION_SIZE >= 7 * MG_BK_OTA_SECTOR, "usr_config holds the SMP record in sector 6");
_Static_assert(CONFIG_OTA_PARTITION_OFFSET % MG_BK_OTA_SECTOR == 0 && CONFIG_OTA_PARTITION_SIZE % MG_BK_OTA_SECTOR == 0,
	       "the ota partition is whole sectors");
_Static_assert(sizeof(mg_bk_image_id_t) == 40, "the packer reads 40 bytes");

/* The RBL header (the bootloader's struct ota_rbl_head, 96 bytes, little-endian). */
#define RBL_MAGIC 0x004C4252u      /* "RBL\0" */
#define RBL_ALGO 0x00000102u       /* AES-256-CBC over gzip: the only kind this bootloader installs */
#define RBL_NAME 12
#define RBL_SN 52
#define RBL_CRC 76                 /* CRC-32 of the package body */
#define RBL_HASH 80                /* FNV-1a of the inflated image */
#define RBL_RAW 84
#define RBL_PKG 88
#define RBL_INFO 92                /* CRC-32 of bytes 0..91 */
#define MARK_PREFIX "MuseGadget-"  /* sn: "MuseGadget-<model>", written by tools/package_ota.py */

/* The signature block after the package (tools/package_ota.py): this magic, then ECDSA P-256 r || s (32 bytes each,
 * big-endian) over SHA-256(magic || package), with the key this image was built with. */
#define SIG_MAGIC "MGSIG256"
#define SIG_SIZE (8u + 64u)
static const uint8_t SIGN_KEY[65] = MG_BK_OTA_PUBKEY;   /* uncompressed point */

/* The bootloader's fixed package key and IV (its own copy, and the SDK packer's default). */
static const uint8_t PKG_KEY[32] = {'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'A', 'B', 'C', 'D', 'E', 'F',
				    '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};
static const uint8_t PKG_IV[16] = {'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};

/* The bootloader's partition table entry (appended to bootloader.bin, 64 bytes). */
#define PT_MAGIC 0x45503130u
#define PT_ENTRY 64

#define STEP 4096u                 /* package bytes per verify step */
#define STEPS_PER_SERVICE 4
#define CARRY (sizeof(mg_bk_image_id_t) - 1)
/* The writer's pause after each sector it stores, ms. A sector's flash work is a burst of synchronous requests to the
 * CP's flash server: the AP's flash client sends every read and program as 512-byte requests (flash_client.c), each
 * served with the CP's scheduler suspended, and an erase also parks CPU1. The vendor's AP-to-CP IPC heartbeat shares
 * that channel, and the CP asserts after 6 s without one. Bursts back to back for a whole download are the likely
 * cause of the heartbeat timeouts seen on long forced ota.url downloads; the pause leaves the channel and both cores
 * to the heartbeat between sectors, about 1 s over a 2 MB package. */
#define SECTOR_PAUSE_MS 2u

typedef struct {
	z_stream z;
	mg_bk_aes_t aes;
	uint8_t iv[16];
	uint32_t pos;          /* package body bytes checked */
	uint32_t crc, fnv, total, stream_end, ids, carry;
	bool ended;
	uint8_t tail[16];      /* the last decrypted bytes: the PKCS#7 padding */
	mg_bk_image_id_t id;
	uint64_t sha[(MG_SMP_SHA256_CTX_SIZE + 7) / 8];   /* of the signature magic and the package */
	uint8_t raw[STEP], dec[STEP];
	uint8_t out[CARRY + STEP];
} verify_t;

typedef struct {
	uint32_t len, got, capacity;
	uint16_t rewrites;       /* sectors that read back wrong and were erased and written again */
	uint32_t size_raw, size_pkg, crc, hash;
	bool hdr_ok;
	uint8_t phase;
	verify_t *v;
	uint8_t first[SECTOR];   /* the package's first sector: programmed at the commit */
	uint8_t buf[SECTOR];     /* the sector being received */
} eng_t;

static eng_t *s_eng;
static mg_bk_ota_status_t s_st;   /* what mg_bk_ota_status reports to other tasks (console, UI) */
static mg_smp_image_id_t s_front_env;   /* mg_bk_ota_set_front */
static void (*volatile s_front_done)(int rc);
static volatile bool s_front;

static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void logf_(const char *fmt, ...)
{
	char line[120];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	mg_bk_ota_port_log(line);
}

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* ---- the range guard: nothing outside the ota partition and the record's sector is ever erased or programmed ---- */
static bool write_ok(uint32_t a, uint32_t n)
{
	return n && ((a >= OTA_OFF && n <= OTA_SIZE && a - OTA_OFF <= OTA_SIZE - n) ||
		     (a >= REC_ADDR && n <= SECTOR && a - REC_ADDR <= SECTOR - n));
}

static int g_erase(uint32_t a)
{
	if (a % SECTOR || !write_ok(a, SECTOR)) {
		logf_("ota: refused an erase at 0x%x", (unsigned)a);
		return MG_SMP_EUNKNOWN;
	}
	return mg_bk_ota_port_erase(a) ? MG_SMP_EUNKNOWN : MG_SMP_EOK;
}

/* Programs and reads back. */
static int g_program(uint32_t a, const uint8_t *p, uint32_t n)
{
	if (!write_ok(a, n)) {
		logf_("ota: refused a write at 0x%x+%u", (unsigned)a, (unsigned)n);
		return MG_SMP_EUNKNOWN;
	}
	if (mg_bk_ota_port_program(a, p, n)) {
		return MG_SMP_EUNKNOWN;
	}
	uint8_t back[512];   /* the flash client's request size (flash_ipc.h): a longer read goes out in these anyway */
	for (uint32_t i = 0; i < n; i += sizeof(back)) {
		uint32_t k = n - i < sizeof(back) ? n - i : sizeof(back);
		if (mg_bk_ota_port_read(a + i, back, k) || memcmp(back, p + i, k)) {
			logf_("ota: write at 0x%x didn't read back", (unsigned)(a + i));
			return MG_SMP_EUNKNOWN;
		}
	}
	return MG_SMP_EOK;
}

/* Erases a sector unless it already reads erased: one request's worth at a time, so a sector holding data is found
 * at its first one. */
static int g_clean(uint32_t a)
{
	uint8_t b[512];
	for (uint32_t i = 0; i < SECTOR; i += sizeof(b)) {
		if (mg_bk_ota_port_read(a + i, b, sizeof(b))) {
			return MG_SMP_EUNKNOWN;
		}
		for (uint32_t k = 0; k < sizeof(b); k++) {
			if (b[k] != 0xFF) {
				return g_erase(a);
			}
		}
	}
	return MG_SMP_EOK;
}

/* Programs a record-like block whose first 4 bytes say it's valid: the rest first, the 4 bytes last, so a torn
 * write never reads as valid. */
static int g_program_magic_last(uint32_t a, const uint8_t *p, uint32_t n)
{
	int rc = g_clean(a);
	if (!rc && n > 4) {
		rc = g_program(a + 4, p + 4, n - 4);
	}
	return rc ? rc : g_program(a, p, n < 4 ? n : 4);
}

/* ---- versions and ids ---- */
static bool num(const char **s, uint32_t max, uint32_t *out)
{
	uint32_t v = 0;
	const char *p = *s;
	if (*p < '0' || *p > '9') {
		return false;
	}
	while (*p >= '0' && *p <= '9') {
		if (v > (max - (uint32_t)(*p - '0')) / 10) {
			return false;
		}
		v = v * 10 + (uint32_t)(*p++ - '0');
	}
	*s = p;
	*out = v;
	return true;
}

bool mg_bk_ota_parse_version(const char *s, mg_smp_version_t *out)
{
	uint32_t a, b, c, d = 0;
	memset(out, 0, sizeof(*out));
	if (!num(&s, 255, &a) || *s++ != '.' || !num(&s, 255, &b) || *s++ != '.' || !num(&s, 0xFFFF, &c)) {
		return false;
	}
	if (*s == '+' && (s++, !num(&s, 0xFFFFFFFFu, &d))) {
		return false;
	}
	if (*s) {
		return false;
	}
	out->major = (uint8_t)a;
	out->minor = (uint8_t)b;
	out->revision = (uint16_t)c;
	out->build = d;
	return true;
}

static void id_of(const mg_bk_image_id_t *m, mg_smp_image_id_t *out)
{
	char v[sizeof(m->version) + 1];
	memcpy(v, m->version, sizeof(m->version));
	v[sizeof(m->version)] = 0;
	memset(out, 0, sizeof(*out));
	mg_bk_ota_parse_version(v, &out->version);
	out->build_id = m->build_id;
}

void mg_bk_ota_running_id(void *ctx, mg_smp_image_id_t *out)
{
	(void)ctx;
	id_of(mg_bk_ota_port_self(), out);
}

/* ---- the installed bootloader's own partition table ---- */
static int bl_read(uint32_t virt, uint8_t *out, uint32_t n)
{
	/* the bootloader region carries a CRC-16 after every 32 bytes: virtual offset v sits at v / 32 * 34 */
	while (n) {
		uint8_t blk[34];
		uint32_t at = virt % 32, k = 32 - at < n ? 32 - at : n;
		if (virt / 32 * 34 + 34 > BL_SIZE || mg_bk_ota_port_read(virt / 32 * 34, blk, sizeof(blk))) {
			return -1;
		}
		memcpy(out, blk + at, k);
		out += k;
		virt += k;
		n -= k;
	}
	return 0;
}

static bool pt_entry(uint32_t virt, uint8_t e[PT_ENTRY])
{
	return !bl_read(virt, e, PT_ENTRY) && rd32(e) == PT_MAGIC && rd32(e + 60) == (uint32_t)crc32(0, e, 60);
}

static bool name_is(const uint8_t *field, uint32_t cap, const char *s)
{
	size_t n = strlen(s);
	if (n >= cap || memcmp(field, s, n)) {
		return false;
	}
	for (uint32_t i = (uint32_t)n; i < cap; i++) {
		if (field[i]) {
			return false;
		}
	}
	return true;
}

int mg_bk_ota_layout(uint32_t *capacity)
{
	uint8_t chunk[34 * 15], e[PT_ENTRY];
	uint32_t blocks = BL_SIZE / 34, at = 0;
	bool found = false;
	*capacity = 0;
	/* the table: a run of entries at a 32-byte boundary of the bootloader's virtual image, each with its own CRC-32 */
	for (uint32_t b = 0; b < blocks && !found; b += 15) {
		uint32_t nb = blocks - b < 15 ? blocks - b : 15;
		if (mg_bk_ota_port_read(b * 34, chunk, nb * 34)) {
			return -1;
		}
		for (uint32_t i = 0; i < nb && !found; i++) {
			if (rd32(chunk + i * 34) == PT_MAGIC && pt_entry((b + i) * 32, e)) {
				found = true;
				at = (b + i) * 32;
			}
		}
	}
	if (!found) {
		return -2;
	}
	bool have_app = false, have_dl = false;
	uint32_t app = 0, dl = 0, dl_len = 0;
	for (int k = 0; k < 8 && pt_entry(at + (uint32_t)k * PT_ENTRY, e); k++) {
		if (name_is(e + 4, 24, "app")) {
			have_app = true;
			app = rd32(e + 52);
		} else if (name_is(e + 4, 24, "download")) {
			if (!name_is(e + 28, 24, "beken_onchip")) {
				return -5;   /* the bootloader would read the package through the CRC mapping */
			}
			have_dl = true;
			dl = rd32(e + 52);
			dl_len = rd32(e + 56);
		}
	}
	if (!have_app || !have_dl) {
		return -3;
	}
	if (dl != OTA_OFF || dl_len != OTA_SIZE || app != APP_OFF || app >= dl) {
		return -4;
	}
	*capacity = (dl - app) / 34 * 32;   /* it erases [app, download) and writes the image from app on */
	return 0;
}

/* ---- the header (the package's first 96 bytes) ---- */
static int header_check(eng_t *e)
{
	const uint8_t *h = e->first;
	const char *model = mg_bk_ota_port_self()->model;
	char mark[24];
	memset(mark, 0, sizeof(mark));
	snprintf(mark, sizeof(mark), "%s%.8s", MARK_PREFIX, model);
	if (rd32(h) != RBL_MAGIC) {
		logf_("ota: not an RBL package");
		return MG_SMP_EINVAL;
	}
	if (rd32(h + RBL_INFO) != (uint32_t)crc32(0, h, RBL_INFO)) {
		logf_("ota: package header CRC mismatch");
		return MG_SMP_EINVAL;
	}
	if (memcmp(h + RBL_SN, mark, sizeof(mark))) {
		logf_("ota: the package isn't marked for %.8s (tools/package_ota.py marks it)", model);
		return MG_SMP_EINVAL;
	}
	if (!name_is(h + RBL_NAME, 16, "app")) {
		logf_("ota: package targets another partition than the app images");
		return MG_SMP_EINVAL;
	}
	if (rd32(h + 4) != RBL_ALGO) {
		logf_("ota: package algorithm 0x%x, the bootloader installs 0x%x only", (unsigned)rd32(h + 4),
		      (unsigned)RBL_ALGO);
		return MG_SMP_EINVAL;
	}
	e->size_raw = rd32(h + RBL_RAW);
	e->size_pkg = rd32(h + RBL_PKG);
	e->crc = rd32(h + RBL_CRC);
	e->hash = rd32(h + RBL_HASH);
	uint32_t body = e->len - HDR;   /* begin made sure of HDR + 32 */
	if (e->size_pkg >= 32 && e->size_pkg % 16 == 0 && e->size_pkg == body) {
		logf_("ota: update refused: the package isn't signed (tools/package_ota.py signs it)");
		return MG_SMP_ECORRUPT;
	}
	if (e->size_pkg < 32 || e->size_pkg % 16 || body < SIG_SIZE || e->size_pkg != body - SIG_SIZE) {
		logf_("ota: package size %u doesn't match the upload (%u)", (unsigned)e->size_pkg, (unsigned)e->len);
		return MG_SMP_EINVAL;
	}
	if (!e->size_raw || e->size_raw > e->capacity) {
		logf_("ota: image of %u bytes, the app region holds %u", (unsigned)e->size_raw, (unsigned)e->capacity);
		return MG_SMP_ENOMEM;
	}
	e->hdr_ok = true;
	return MG_SMP_EOK;
}

/* ---- the backend ---- */
static void verify_free(eng_t *e)
{
	if (e && e->v) {
		inflateEnd(&e->v->z);
		mg_bk_ota_port_free(e->v);
		e->v = NULL;
	}
}

static void be_abort(void *ctx)
{
	(void)ctx;
	if (s_eng) {
		verify_free(s_eng);
		mg_bk_ota_port_free(s_eng);
		s_eng = NULL;
	}
	if (s_st.phase != MG_BK_OTA_COMMITTED) {
		memset(&s_st, 0, sizeof(s_st));
	}
}

static int be_begin(void *ctx, uint32_t payload_len, uint32_t *resume_off)
{
	(void)ctx;
	(void)resume_off;
	uint32_t cap;
	be_abort(NULL);
	memset(&s_st, 0, sizeof(s_st));
	if (payload_len > OTA_SIZE) {
		logf_("ota: package of %u bytes, the ota partition holds %u", (unsigned)payload_len, (unsigned)OTA_SIZE);
		return MG_SMP_ENOMEM;
	}
	if (payload_len < HDR + 32) {
		return MG_SMP_EINVAL;
	}
	int lr = mg_bk_ota_layout(&cap);
	if (lr) {
		logf_("ota: the bootloader's partition table doesn't match this image's (%d): updates off", lr);
		return MG_SMP_ENOTSUP;
	}
	eng_t *e = mg_bk_ota_port_alloc(sizeof(*e), true);
	if (!e) {
		return MG_SMP_ENOMEM;
	}
	memset(e, 0, offsetof(eng_t, first));
	e->len = payload_len;
	e->capacity = cap;
	/* the bootloader acts on the first sector only: erased, it sees no package until the commit */
	if (g_clean(OTA_OFF)) {
		mg_bk_ota_port_free(e);
		return MG_SMP_EUNKNOWN;
	}
	e->phase = MG_BK_OTA_RECEIVING;
	s_eng = e;
	s_st.total = payload_len;
	s_st.phase = e->phase;
	return MG_SMP_EOK;
}

/* One received sector to flash: erased unless it reads erased, programmed, read back; a mismatch gets one more erase
 * and program (sector erases only: on this flash a 64 KiB block erase can leave sectors unerased). Then the pause
 * (SECTOR_PAUSE_MS), so no two sectors' requests run back to back. */
static int store_sector(eng_t *e, uint32_t a, uint32_t n)
{
	int rc = g_clean(a);
	if (!rc) {
		rc = g_program(a, e->buf, n);
		if (rc) {
			if (e->rewrites++ < 4) {
				logf_("ota: 0x%x read back wrong: erased and written again", (unsigned)a);
			}
			rc = g_erase(a);
			if (!rc) {
				rc = g_program(a, e->buf, n);
			}
		}
	}
	if (!rc && e->got == e->len && e->rewrites) {
		logf_("ota: stored, %u sectors written twice", e->rewrites);
	}
	mg_bk_ota_port_pause(SECTOR_PAUSE_MS);
	return rc;
}

static int be_write(void *ctx, uint32_t off, const uint8_t *p, uint32_t n)
{
	(void)ctx;
	eng_t *e = s_eng;
	if (!e || e->phase != MG_BK_OTA_RECEIVING || off != e->got || n > e->len - e->got) {
		return MG_SMP_EINVAL;
	}
	while (n) {
		uint32_t idx = e->got / SECTOR, pos = e->got % SECTOR, k = SECTOR - pos < n ? SECTOR - pos : n;
		memcpy((idx ? e->buf : e->first) + pos, p, k);
		e->got += k;
		p += k;
		n -= k;
		if (!e->hdr_ok && e->got >= HDR) {
			int rc = header_check(e);
			if (rc) {
				return rc;
			}
		}
		s_st.done = e->got;
		if (idx && (e->got % SECTOR == 0 || e->got == e->len)) {
			int rc = store_sector(e, OTA_OFF + idx * SECTOR, pos + k);
			if (rc) {
				return rc;
			}
		}
	}
	return MG_SMP_EOK;
}

static voidpf z_alloc(voidpf opaque, uInt items, uInt size)
{
	(void)opaque;
	return mg_bk_ota_port_alloc((uint32_t)items * size, false);
}

static void z_free(voidpf opaque, voidpf p)
{
	(void)opaque;
	mg_bk_ota_port_free(p);
}

/* The whole package is in and its SHA-256 matched: check what the bootloader will install, in steps
 * (mg_bk_ota_service). */
static int be_finish(void *ctx)
{
	(void)ctx;
	eng_t *e = s_eng;
	if (!e || e->phase != MG_BK_OTA_RECEIVING || e->got != e->len || !e->hdr_ok) {
		return MG_SMP_EINVAL;
	}
	verify_t *v = mg_bk_ota_port_alloc(sizeof(*v), false);
	if (!v) {
		return MG_SMP_ENOMEM;
	}
	memset(v, 0, offsetof(verify_t, raw));
	v->z.zalloc = z_alloc;
	v->z.zfree = z_free;
	if (inflateInit2(&v->z, 16 + MAX_WBITS) != Z_OK) {   /* gzip only, as the packer makes it */
		mg_bk_ota_port_free(v);
		return MG_SMP_ENOMEM;
	}
	mg_bk_aes_init(&v->aes, PKG_KEY);
	memcpy(v->iv, PKG_IV, sizeof(v->iv));
	v->fnv = 0x811C9DC5u;
	mg_smp_sha256_init(v->sha);
	mg_smp_sha256_update(v->sha, (const uint8_t *)SIG_MAGIC, 8);
	mg_smp_sha256_update(v->sha, e->first, HDR);
	e->v = v;
	e->phase = s_st.phase = MG_BK_OTA_VERIFYING;
	s_st.done = HDR;
	return MG_SMP_PENDING;
}

static void pkg_read(const eng_t *e, uint32_t at, uint8_t *out, uint32_t n, int *rc)
{
	if (at < SECTOR) {
		uint32_t k = SECTOR - at < n ? SECTOR - at : n;
		memcpy(out, e->first + at, k);
		at += k;
		out += k;
		n -= k;
	}
	if (n && mg_bk_ota_port_read(OTA_OFF + at, out, n)) {
		*rc = MG_SMP_EUNKNOWN;
	}
}

/* The inflated image: hash it, count it, and find the image id in it. */
static int take_out(eng_t *e, verify_t *v, uint32_t n)
{
	uint8_t *o = v->out + CARRY;
	for (uint32_t i = 0; i < n; i++) {
		v->fnv = (v->fnv ^ o[i]) * 0x01000193u;
	}
	v->total += n;
	if (v->total > e->size_raw) {
		logf_("ota: the image inflates past its %u bytes", (unsigned)e->size_raw);
		return MG_SMP_ECORRUPT;
	}
	uint8_t *base = v->out + CARRY - v->carry;
	uint32_t len = v->carry + n;
	const char *magic = mg_bk_ota_port_self()->magic;   /* no second copy of the magic in this image */
	for (uint32_t i = 0; i + sizeof(mg_bk_image_id_t) <= len; i++) {
		if (base[i] == (uint8_t)magic[0] && !memcmp(base + i, magic, 8)) {
			if (!v->ids++) {
				memcpy(&v->id, base + i, sizeof(v->id));
			}
		}
	}
	uint32_t keep = len < CARRY ? len : (uint32_t)CARRY;
	memmove(v->out + CARRY - keep, base + len - keep, keep);
	v->carry = keep;
	return MG_SMP_EOK;
}

/* The signature block after the package, checked with this image's key: the first of the checks at the end. */
static int sig_check(const eng_t *e, verify_t *v)
{
	uint8_t blk[SIG_SIZE], hash[32];
	int rc = MG_SMP_EOK;
	pkg_read(e, HDR + e->size_pkg, blk, SIG_SIZE, &rc);
	if (rc) {
		return rc;
	}
	if (memcmp(blk, SIG_MAGIC, 8)) {
		logf_("ota: update refused: no signature block after the package");
		return MG_SMP_ECORRUPT;
	}
	mg_smp_sha256_final(v->sha, hash);
	mbedtls_ecp_group g;
	mbedtls_ecp_point q;
	mbedtls_mpi r, s;
	mbedtls_ecp_group_init(&g);
	mbedtls_ecp_point_init(&q);
	mbedtls_mpi_init(&r);
	mbedtls_mpi_init(&s);
	int er = mbedtls_ecp_group_load(&g, MBEDTLS_ECP_DP_SECP256R1);
	if (!er) {
		er = mbedtls_ecp_point_read_binary(&g, &q, SIGN_KEY, sizeof(SIGN_KEY));
	}
	if (!er) {
		er = mbedtls_mpi_read_binary(&r, blk + 8, 32);
	}
	if (!er) {
		er = mbedtls_mpi_read_binary(&s, blk + 40, 32);
	}
	if (!er) {
		er = mbedtls_ecdsa_verify(&g, hash, sizeof(hash), &q, &r, &s);
	}
	mbedtls_mpi_free(&s);
	mbedtls_mpi_free(&r);
	mbedtls_ecp_point_free(&q);
	mbedtls_ecp_group_free(&g);
	if (er == MBEDTLS_ERR_MPI_ALLOC_FAILED || er == MBEDTLS_ERR_ECP_ALLOC_FAILED) {
		return MG_SMP_ENOMEM;
	}
	if (er) {
		logf_("ota: update refused: the signature doesn't verify with this image's key (-0x%04x)", (unsigned)-er);
		return MG_SMP_ECORRUPT;
	}
	return MG_SMP_EOK;
}

static int verify_end(eng_t *e, verify_t *v)
{
	uint8_t pad = v->tail[15];
	int rc = sig_check(e, v);
	if (rc) {
		return rc;
	}
	if (!v->ended) {
		logf_("ota: the image stream doesn't end in the package");
		return MG_SMP_ECORRUPT;
	}
	if (pad < 1 || pad > 16 || v->stream_end != e->size_pkg - pad) {
		logf_("ota: bytes after the image stream");
		return MG_SMP_ECORRUPT;
	}
	for (int i = 16 - pad; i < 16; i++) {
		if (v->tail[i] != pad) {
			logf_("ota: bad padding");
			return MG_SMP_ECORRUPT;
		}
	}
	if (v->crc != e->crc) {
		logf_("ota: package body CRC mismatch");
		return MG_SMP_ECORRUPT;
	}
	if (v->total != e->size_raw || v->fnv != e->hash) {
		logf_("ota: the image isn't the one the header names (%u bytes, hash %08x)", (unsigned)v->total,
		      (unsigned)v->fnv);
		return MG_SMP_ECORRUPT;
	}
	if (v->ids != 1) {
		logf_("ota: %u image ids in the image (want 1)", (unsigned)v->ids);
		return MG_SMP_EINVAL;
	}
	const mg_bk_image_id_t *self = mg_bk_ota_port_self();
	if (memcmp(v->id.model, self->model, sizeof(self->model))) {
		logf_("ota: image built for %.8s, this is %.8s", v->id.model, self->model);
		return MG_SMP_EINVAL;
	}
	mg_smp_image_id_t own, env;
	id_of(&v->id, &own);
	if (s_front) {
		env = s_front_env;
	} else if (!mg_smp_staged(&env, NULL)) {
		return MG_SMP_EUNKNOWN;
	}
	if (memcmp(&own.version, &env.version, sizeof(own.version)) || own.build_id != env.build_id) {
		logf_("ota: the envelope's version or build id isn't the image's own (%.16s, %08x)", v->id.version,
		      (unsigned)v->id.build_id);
		return MG_SMP_EINVAL;
	}
	return MG_SMP_EOK;
}

static int verify_step(eng_t *e)
{
	verify_t *v = e->v;
	for (int s = 0; s < STEPS_PER_SERVICE; s++) {
		if (v->pos == e->size_pkg) {
			return verify_end(e, v);
		}
		uint32_t n = e->size_pkg - v->pos < STEP ? e->size_pkg - v->pos : STEP;   /* a multiple of 16 */
		int rc = MG_SMP_EOK;
		pkg_read(e, HDR + v->pos, v->raw, n, &rc);
		if (rc) {
			return rc;
		}
		mg_smp_sha256_update(v->sha, v->raw, n);
		v->crc = (uint32_t)crc32(v->crc, v->raw, n);
		mg_bk_aes_cbc_decrypt(&v->aes, v->iv, v->raw, v->dec, n);
		memcpy(v->tail, v->dec + n - 16, 16);
		if (!v->ended) {
			int zr;
			v->z.next_in = v->dec;
			v->z.avail_in = n;
			do {
				v->z.next_out = v->out + CARRY;
				v->z.avail_out = STEP;
				zr = inflate(&v->z, Z_NO_FLUSH);
				if (zr != Z_OK && zr != Z_STREAM_END && zr != Z_BUF_ERROR) {
					uint32_t at = HDR + v->pos + n - v->z.avail_in;   /* where it went wrong, give or take a block */
					logf_("ota: the image doesn't inflate (%d) near package byte %u (flash 0x%x): wrong key or "
					      "a damaged package", zr, (unsigned)at, (unsigned)(OTA_OFF + at));
					return zr == Z_MEM_ERROR ? MG_SMP_ENOMEM : MG_SMP_ECORRUPT;
				}
				rc = take_out(e, v, STEP - v->z.avail_out);
				if (rc) {
					return rc;
				}
			} while (zr != Z_STREAM_END && v->z.avail_out == 0);
			if (zr == Z_STREAM_END) {
				v->ended = true;
				v->stream_end = v->pos + n - v->z.avail_in;
			}
		}
		v->pos += n;
		s_st.done = HDR + v->pos;
	}
	return MG_SMP_PENDING;
}

bool mg_bk_ota_service(void)
{
	eng_t *e = s_eng;
	if (!e || !e->v) {
		return false;
	}
	int rc = verify_step(e);
	if (rc == MG_SMP_PENDING) {
		return true;
	}
	verify_free(e);
	e->phase = s_st.phase = rc ? MG_BK_OTA_RECEIVING : MG_BK_OTA_STAGED;
	if (!rc) {
		logf_("ota: package verified (%u bytes inflate to %u)", (unsigned)e->len, (unsigned)e->size_raw);
	}
	void (*done)(int) = s_front_done;
	if (done) {
		done(rc);
	} else {
		mg_smp_backend_done(rc);
	}
	return false;
}

void mg_bk_ota_set_front(const mg_smp_image_id_t *env, void (*done)(int rc))
{
	if (env) {
		s_front_env = *env;
	}
	s_front_done = done;
	s_front = env != NULL;
}

/* Marks the package for the bootloader: its first sector, magic last. Always permanent: this bootloader
 * overwrites the running image and keeps no copy to go back to. */
static int be_commit(void *ctx, bool permanent)
{
	(void)ctx;
	(void)permanent;
	eng_t *e = s_eng;
	if (!e || e->phase != MG_BK_OTA_STAGED) {
		return MG_SMP_EBADSTATE;
	}
	int rc = g_program_magic_last(OTA_OFF, e->first, e->len < SECTOR ? e->len : SECTOR);
	if (rc) {
		return rc;
	}
	s_st.phase = MG_BK_OTA_COMMITTED;
	be_abort(NULL);
	logf_("ota: package marked: the bootloader installs it at the next boot");
	return MG_SMP_EOK;
}

const mg_smp_backend_t mg_bk_ota_backend = {
	.flags = 0,   /* no revert: see be_commit */
	.max_payload = CONFIG_OTA_PARTITION_SIZE,
	.begin = be_begin,
	.write = be_write,
	.finish = be_finish,
	.commit = be_commit,
	.abort = be_abort,
};

void mg_bk_ota_status(mg_bk_ota_status_t *out)
{
	*out = s_st;
}

/* ---- the record (key 0): usr_config sector 6, the core's 112 bytes and a CRC-32 of them, magic (the first 4
 * bytes) programmed last; a torn erase or write reads as absent ---- */
int mg_bk_ota_record_get(void *ctx, uint8_t key, void *buf, uint16_t cap, uint16_t *len)
{
	(void)ctx;
	uint8_t b[MG_SMP_REC_SIZE + 4];
	if (key || cap < MG_SMP_REC_SIZE) {
		return MG_SMP_ENOENT;
	}
	if (mg_bk_ota_port_read(REC_ADDR, b, sizeof(b))) {
		return MG_SMP_EUNKNOWN;
	}
	if (rd32(b + MG_SMP_REC_SIZE) != (uint32_t)crc32(0, b, MG_SMP_REC_SIZE)) {
		return MG_SMP_ENOENT;
	}
	memcpy(buf, b, MG_SMP_REC_SIZE);
	*len = MG_SMP_REC_SIZE;
	return MG_SMP_EOK;
}

int mg_bk_ota_record_put(void *ctx, uint8_t key, const void *buf, uint16_t len)
{
	(void)ctx;
	uint8_t b[MG_SMP_REC_SIZE + 4];
	uint32_t c;
	if (key || len != MG_SMP_REC_SIZE) {
		return MG_SMP_EINVAL;
	}
	memcpy(b, buf, MG_SMP_REC_SIZE);
	c = (uint32_t)crc32(0, b, MG_SMP_REC_SIZE);
	for (int i = 0; i < 4; i++) {
		b[MG_SMP_REC_SIZE + i] = (uint8_t)(c >> (8 * i));
	}
	return g_program_magic_last(REC_ADDR, b, sizeof(b));
}

#ifdef MG_BK_OTA_TEST_HOOKS
void mg_bk_ota_test_reboot(void)
{
	s_eng = NULL;
	memset(&s_st, 0, sizeof(s_st));
}

int mg_bk_ota_test_guard(uint32_t addr, const uint8_t *p, uint32_t n, bool erase)
{
	return erase ? g_erase(addr) : g_program(addr, p, n);
}
#endif

/* ---- AES-256 decryption (FIPS-197), tables built at init ---- */
static uint8_t xt(uint8_t x)
{
	return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1B : 0));
}

static uint8_t gmul(uint8_t a, uint8_t b)
{
	uint8_t p = 0;
	while (b) {
		if (b & 1) {
			p ^= a;
		}
		a = xt(a);
		b >>= 1;
	}
	return p;
}

#define ROTL8(x, s) ((uint8_t)(((x) << (s)) | ((x) >> (8 - (s)))))

void mg_bk_aes_init(mg_bk_aes_t *a, const uint8_t key[32])
{
	uint8_t p = 1, q = 1;
	do {
		p = (uint8_t)(p ^ (p << 1) ^ ((p & 0x80) ? 0x1B : 0));
		q ^= (uint8_t)(q << 1);
		q ^= (uint8_t)(q << 2);
		q ^= (uint8_t)(q << 4);
		if (q & 0x80) {
			q ^= 0x09;
		}
		a->sbox[p] = (uint8_t)(q ^ ROTL8(q, 1) ^ ROTL8(q, 2) ^ ROTL8(q, 3) ^ ROTL8(q, 4) ^ 0x63);
	} while (p != 1);
	a->sbox[0] = 0x63;
	for (int i = 0; i < 256; i++) {
		a->inv[a->sbox[i]] = (uint8_t)i;
		a->m9[i] = gmul((uint8_t)i, 9);
		a->m11[i] = gmul((uint8_t)i, 11);
		a->m13[i] = gmul((uint8_t)i, 13);
		a->m14[i] = gmul((uint8_t)i, 14);
	}
	memcpy(a->rk, key, 32);
	uint8_t rcon = 1;
	for (int i = 8; i < 60; i++) {
		uint8_t t[4];
		memcpy(t, a->rk + 4 * (i - 1), 4);
		if (i % 8 == 0) {
			uint8_t t0 = t[0];
			t[0] = (uint8_t)(a->sbox[t[1]] ^ rcon);
			t[1] = a->sbox[t[2]];
			t[2] = a->sbox[t[3]];
			t[3] = a->sbox[t0];
			rcon = xt(rcon);
		} else if (i % 8 == 4) {
			for (int j = 0; j < 4; j++) {
				t[j] = a->sbox[t[j]];
			}
		}
		for (int j = 0; j < 4; j++) {
			a->rk[4 * i + j] = (uint8_t)(a->rk[4 * (i - 8) + j] ^ t[j]);
		}
	}
}

static void decrypt_block(const mg_bk_aes_t *a, uint8_t s[16])
{
	for (int i = 0; i < 16; i++) {
		s[i] ^= a->rk[14 * 16 + i];
	}
	for (int round = 13; round >= 0; round--) {
		uint8_t t = s[13];   /* InvShiftRows */
		s[13] = s[9];
		s[9] = s[5];
		s[5] = s[1];
		s[1] = t;
		t = s[2];
		s[2] = s[10];
		s[10] = t;
		t = s[6];
		s[6] = s[14];
		s[14] = t;
		t = s[3];
		s[3] = s[7];
		s[7] = s[11];
		s[11] = s[15];
		s[15] = t;
		for (int i = 0; i < 16; i++) {   /* InvSubBytes, AddRoundKey */
			s[i] = (uint8_t)(a->inv[s[i]] ^ a->rk[round * 16 + i]);
		}
		if (!round) {
			break;
		}
		for (int c = 0; c < 4; c++) {   /* InvMixColumns */
			uint8_t *m = s + 4 * c, a0 = m[0], a1 = m[1], a2 = m[2], a3 = m[3];
			m[0] = (uint8_t)(a->m14[a0] ^ a->m11[a1] ^ a->m13[a2] ^ a->m9[a3]);
			m[1] = (uint8_t)(a->m9[a0] ^ a->m14[a1] ^ a->m11[a2] ^ a->m13[a3]);
			m[2] = (uint8_t)(a->m13[a0] ^ a->m9[a1] ^ a->m14[a2] ^ a->m11[a3]);
			m[3] = (uint8_t)(a->m11[a0] ^ a->m13[a1] ^ a->m9[a2] ^ a->m14[a3]);
		}
	}
}

void mg_bk_aes_cbc_decrypt(const mg_bk_aes_t *a, uint8_t iv[16], const uint8_t *in, uint8_t *out, uint32_t n)
{
	uint8_t ct[16], s[16];
	for (uint32_t off = 0; off + 16 <= n; off += 16) {
		memcpy(ct, in + off, 16);
		memcpy(s, ct, 16);
		decrypt_block(a, s);
		for (int i = 0; i < 16; i++) {
			out[off + i] = (uint8_t)(s[i] ^ iv[i]);
		}
		memcpy(iv, ct, 16);
	}
}
