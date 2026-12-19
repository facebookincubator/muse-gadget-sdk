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
 * test_engine.c: the BK7258 update engine (mg_bk_ota.c) on the host flash
 * (sim.c), called in the shared core's order (begin, writes, finish and its
 * verify steps, the record, commit), with a model of the bootloader at every
 * reset. Power cuts at every erase and program, torn the worst way.
 *
 *     test_engine PKG_DIR [ALL_APP_BIN]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zlib.h>

#include "mg_smp.h"
#include "sim.h"

/* ---- the two core calls the engine makes ---- */
static mg_smp_image_id_t g_env;
static bool g_env_ok = true;
static int g_done = 1000;

bool mg_smp_staged(mg_smp_image_id_t *id, uint8_t hash[32])
{
	if (!g_env_ok) {
		return false;
	}
	if (id) {
		*id = g_env;
	}
	if (hash) {
		memset(hash, 0x5A, 32);
	}
	return true;
}

void mg_smp_backend_done(int rc)
{
	g_done = rc;
}

/* ---- checks ---- */
static int fails, checks;
#define CHECK(c, ...)                                               \
	do {                                                        \
		checks++;                                           \
		if (!(c)) {                                         \
			fails++;                                    \
			printf("FAIL %s:%d: ", __FILE__, __LINE__); \
			printf(__VA_ARGS__);                        \
			printf("\n");                               \
		}                                                   \
	} while (0)

typedef struct {
	uint8_t *p;
	uint32_t n;
} blob_t;

static const char *g_dir;

static blob_t load(const char *name)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/%s", g_dir, name);
	FILE *f = fopen(path, "rb");
	blob_t b = {0};
	if (!f) {
		printf("missing %s\n", path);
		exit(2);
	}
	fseek(f, 0, SEEK_END);
	b.n = (uint32_t)ftell(f);
	fseek(f, 0, SEEK_SET);
	b.p = malloc(b.n ? b.n : 1);
	if (fread(b.p, 1, b.n, f) != b.n) {
		exit(2);
	}
	fclose(f);
	return b;
}

static blob_t g_factory;
static const mg_smp_backend_t *be = &mg_bk_ota_backend;

static void boot_factory(void)
{
	sim_power_on();
	sim_free_all();
	sim_flash_erase_all();
	sim_bootloader_synthetic(CONFIG_OTA_PARTITION_OFFSET, false);
	sim_install(g_factory.p, g_factory.n);
	sim_clear_counters();
}

/* A power cut or reset: RAM is gone, the bootloader runs (again after a cut of its own). */
static int reboot(long bl_cut)
{
	sim_power_on();
	sim_free_all();
	int r = sim_bootloader(bl_cut);
	while (r == BL_CUT) {
		r = sim_bootloader(-1);
	}
	return r;
}

static bool installed(const blob_t *raw)
{
	return sim_app_len == raw->n && !memcmp(sim_app, raw->p, raw->n);
}

/* What the envelope says: the image's own id, unless a test lies. */
static void env_from(const blob_t *raw)
{
	const uint8_t *m = NULL;
	for (uint32_t i = 0; i + 40 <= raw->n; i++) {
		if (!memcmp(raw->p + i, MG_BK_IMAGE_ID_MAGIC, 8)) {
			m = raw->p + i;
			break;
		}
	}
	memset(&g_env, 0, sizeof(g_env));
	if (m) {
		char v[17] = {0};
		memcpy(v, m + 16, 16);
		mg_bk_ota_parse_version(v, &g_env.version);
		memcpy(&g_env.build_id, m + 32, 4);
	}
}

enum { ST_BEGIN = 1, ST_WRITE, ST_FINISH, ST_RECORD, ST_COMMIT, ST_DONE };
static const char *stage_name[] = {"", "begin", "write", "finish", "record", "commit", "done"};

typedef struct {
	int rc, stage;
	long ops_begin, ops_record, ops_commit, ops_end;
} run_t;

static uint8_t g_rec[MG_SMP_REC_SIZE];

/* One update in the core's order; on a failure, what the core does (abort, unless begin failed). */
static run_t update(const blob_t *pkg, unsigned seed)
{
	run_t r = {0};
	uint32_t resume = 0, off = 0, x = seed * 2654435761u + 1;
	r.ops_begin = sim_ops();
	r.stage = ST_BEGIN;
	if ((r.rc = be->begin(NULL, pkg->n, &resume)) != MG_SMP_EOK) {
		return r;
	}
	r.stage = ST_WRITE;
	while (off < pkg->n) {
		x = x * 1103515245u + 12345u;
		uint32_t k = 1 + (x >> 16) % 700;
		if (seed == 0) {
			k = 4096;   /* whole sectors at once */
		}
		if (k > pkg->n - off) {
			k = pkg->n - off;
		}
		if ((r.rc = be->write(NULL, off, pkg->p + off, k)) != MG_SMP_EOK) {
			be->abort(NULL);
			return r;
		}
		off += k;
	}
	r.stage = ST_FINISH;
	g_done = 1000;
	r.rc = be->finish(NULL);
	if (r.rc == MG_SMP_PENDING) {
		while (mg_bk_ota_service()) {
		}
		r.rc = g_done;
	}
	if (r.rc != MG_SMP_EOK) {
		be->abort(NULL);
		return r;
	}
	r.stage = ST_RECORD;
	r.ops_record = sim_ops();
	memset(g_rec, 0, sizeof(g_rec));
	memcpy(g_rec, "MGS1", 4);
	g_rec[4] = 1;
	memcpy(g_rec + 8, &seed, sizeof(seed));
	memcpy(g_rec + 40, &g_env, sizeof(g_env));
	if ((r.rc = mg_bk_ota_record_put(NULL, 0, g_rec, sizeof(g_rec))) != MG_SMP_EOK) {
		be->abort(NULL);
		return r;
	}
	r.stage = ST_COMMIT;
	r.ops_commit = sim_ops();
	if ((r.rc = be->commit(NULL, true)) != MG_SMP_EOK) {
		be->abort(NULL);
		return r;
	}
	r.stage = ST_DONE;
	r.ops_end = sim_ops();
	return r;
}

/* The record reads as absent, as the one before, or as exactly what was written: never torn. */
static uint8_t g_old_rec[MG_SMP_REC_SIZE];
static bool g_have_old_rec;

static bool record_sane(unsigned seed)
{
	uint8_t b[MG_SMP_REC_SIZE];
	uint16_t n = 0;
	int rc = mg_bk_ota_record_get(NULL, 0, b, sizeof(b), &n);
	if (rc == MG_SMP_ENOENT) {
		return true;
	}
	if (rc == MG_SMP_EOK && g_have_old_rec && !memcmp(b, g_old_rec, sizeof(b))) {
		return true;
	}
	uint8_t want[MG_SMP_REC_SIZE];
	memset(want, 0, sizeof(want));
	memcpy(want, "MGS1", 4);
	want[4] = 1;
	memcpy(want + 8, &seed, sizeof(seed));
	memcpy(want + 40, &g_env, sizeof(g_env));
	return rc == MG_SMP_EOK && n == sizeof(b) && !memcmp(b, want, sizeof(b));
}

/* ---- tests ---- */
static void test_versions(void)
{
	mg_smp_version_t v;
	CHECK(mg_bk_ota_parse_version("0.1.0", &v) && v.major == 0 && v.minor == 1 && !v.revision && !v.build, "0.1.0");
	CHECK(mg_bk_ota_parse_version("1.2.65535+4294967295", &v) && v.revision == 65535 && v.build == 4294967295u,
	      "max");
	CHECK(!mg_bk_ota_parse_version("256.0.0", &v), "major over 255");
	CHECK(!mg_bk_ota_parse_version("1.2", &v), "short");
	CHECK(!mg_bk_ota_parse_version("1.2.3-dev", &v), "suffix");
	CHECK(!mg_bk_ota_parse_version("1.2.3+", &v), "empty build");
}

static void test_layout(const char *all_app)
{
	uint32_t cap;
	boot_factory();
	CHECK(mg_bk_ota_layout(&cap) == 0 && cap == (0x495000 - 0x11000) / 34 * 32, "synthetic table: cap %u", cap);
	sim_bootloader_synthetic(0x496000, false);
	CHECK(mg_bk_ota_layout(&cap) == -4, "download elsewhere");
	sim_bootloader_synthetic(CONFIG_OTA_PARTITION_OFFSET, true);
	CHECK(mg_bk_ota_layout(&cap) == -5, "download on the CRC mapping");
	memset(sim_flash, 0xFF, CONFIG_BOOTLOADER_PARTITION_SIZE);
	CHECK(mg_bk_ota_layout(&cap) == -2, "no table");
	uint32_t resume = 0;
	CHECK(be->begin(NULL, 50000, &resume) == MG_SMP_ENOTSUP, "begin refuses without the table");
	CHECK(sim_held() == 0, "nothing held");
	if (all_app) {
		FILE *f = fopen(all_app, "rb");
		static uint8_t region[0x11000];
		if (f && fread(region, 1, sizeof(region), f) == sizeof(region)) {
			sim_bootloader_region(region, sizeof(region));
			int lr = mg_bk_ota_layout(&cap);
			CHECK(lr == 0 && cap == (0x495000 - 0x11000) / 34 * 32, "the build's own bootloader table: %d", lr);
			printf("  real bootloader region (%s): layout %d, capacity %u\n", all_app, lr, cap);
		} else {
			CHECK(0, "can't read %s", all_app);
		}
		if (f) {
			fclose(f);
		}
	}
	boot_factory();
}

static void test_guard(void)
{
	static const uint32_t bad[] = {0x0, 0x10000, 0x11000, 0x176000, 0x494000, 0x7b4000, 0x7b9000, 0x7bb000,
				       0x7c3000, 0x7fa000, 0x7fc000, 0x7fe000, 0x7ff000, 0x800000, 0xFFFFF000};
	uint8_t z[16] = {0};
	boot_factory();
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		CHECK(mg_bk_ota_test_guard(bad[i], NULL, 0, true) != 0, "erase at 0x%x refused", bad[i]);
		CHECK(mg_bk_ota_test_guard(bad[i], z, sizeof(z), false) != 0, "write at 0x%x refused", bad[i]);
	}
	/* straddling the edges */
	CHECK(mg_bk_ota_test_guard(0x495000 - 8, z, 16, false) != 0, "write across the ota start");
	CHECK(mg_bk_ota_test_guard(0x7b4000 - 8, z, 16, false) != 0, "write across the ota end");
	CHECK(mg_bk_ota_test_guard(MG_BK_OTA_REC_ADDR - 8, z, 16, false) != 0, "write across the record start");
	CHECK(mg_bk_ota_test_guard(MG_BK_OTA_REC_ADDR + 4096 - 8, z, 16, false) != 0, "write across the record end");
	CHECK(mg_bk_ota_test_guard(MG_BK_OTA_REC_ADDR + 4096, NULL, 0, true) != 0, "erase of sector 7");
	CHECK(sim_violations() == 0, "the port saw none of them");
	CHECK(mg_bk_ota_test_guard(0x495000, NULL, 0, true) == 0, "ota start allowed");
	CHECK(mg_bk_ota_test_guard(0x7b3000, NULL, 0, true) == 0, "ota last sector allowed");
	CHECK(mg_bk_ota_test_guard(MG_BK_OTA_REC_ADDR, NULL, 0, true) == 0, "record sector allowed");
}

static void good_update(const char *pkgname, const char *rawname, unsigned seed)
{
	blob_t pkg = load(pkgname), raw = load(rawname);
	boot_factory();
	env_from(&raw);
	run_t r = update(&pkg, seed);
	CHECK(r.stage == ST_DONE && r.rc == 0, "%s: %s rc %d", pkgname, stage_name[r.stage], r.rc);
	CHECK(sim_held() == 0, "%s: %u bytes held after the commit", pkgname, sim_held());
	mg_bk_ota_status_t st;
	mg_bk_ota_status(&st);
	CHECK(st.phase == MG_BK_OTA_COMMITTED, "%s: status committed", pkgname);
	int b = reboot(-1);
	CHECK(b == BL_INSTALLED && installed(&raw), "%s: bootloader %s", pkgname, sim_bl_name(b));
	CHECK(sim_running()->build_id == g_env.build_id, "%s: runs it", pkgname);
	b = reboot(-1);
	CHECK(b == BL_NOTHING && installed(&raw), "%s: the next boot installs nothing (%s)", pkgname, sim_bl_name(b));
	CHECK(record_sane(seed), "%s: record", pkgname);
	CHECK(sim_violations() == 0 && sim_bad_programs() == 0, "%s: %u writes outside, %u bad programs", pkgname,
	      sim_violations(), sim_bad_programs());
	free(pkg.p);
	free(raw.p);
}

static void refused(const char *pkgname, int want_stage, int want_rc)
{
	blob_t pkg = load(pkgname), raw = load("new.bin");
	boot_factory();
	env_from(&raw);
	run_t r = update(&pkg, 7);
	CHECK(r.stage == want_stage && r.rc == want_rc, "%s: refused at %s rc %d (want %s rc %d)", pkgname,
	      stage_name[r.stage], r.rc, stage_name[want_stage], want_rc);
	CHECK(sim_held() == 0, "%s: %u bytes held after the refusal", pkgname, sim_held());
	int b = reboot(-1);
	CHECK(b == BL_NOTHING && installed(&g_factory), "%s: nothing installs (%s)", pkgname, sim_bl_name(b));
	CHECK(sim_violations() == 0 && sim_bad_programs() == 0, "%s: flash", pkgname);
	free(pkg.p);
	free(raw.p);
}

/* A refusal whose log line board runs look for. */
static void refused_logged(const char *pkgname, int want_stage, int want_rc, const char *line)
{
	sim_log_clear();
	refused(pkgname, want_stage, want_rc);
	CHECK(sim_log_count(line) > 0, "%s: logs \"%s\"", pkgname, line);
}

static void test_envelope_id(void)
{
	blob_t pkg = load("new.rbl"), raw = load("new.bin");
	boot_factory();
	env_from(&raw);
	g_env.build_id ^= 1;
	run_t r = update(&pkg, 3);
	CHECK(r.stage == ST_FINISH && r.rc == MG_SMP_EINVAL, "envelope build id not the image's: %s %d",
	      stage_name[r.stage], r.rc);
	env_from(&raw);
	g_env.version.revision++;
	r = update(&pkg, 3);
	CHECK(r.stage == ST_FINISH && r.rc == MG_SMP_EINVAL, "envelope version not the image's");
	CHECK(reboot(-1) == BL_NOTHING && installed(&g_factory), "nothing installs");
	free(pkg.p);
	free(raw.p);
}

static void test_memory(void)
{
	blob_t pkg = load("new.rbl"), raw = load("new.bin");
	uint32_t resume = 0;
	boot_factory();
	env_from(&raw);
	sim_mem_fail(1);
	CHECK(be->begin(NULL, pkg.n, &resume) == MG_SMP_ENOMEM, "begin without memory");
	CHECK(sim_held() == 0, "nothing held after begin");
	/* finish's allocations, each refused alone: its context, zlib's state, zlib's window (at the first step) */
	for (unsigned k = 1; k <= 3; k++) {
		CHECK(be->begin(NULL, pkg.n, &resume) == 0 && be->write(NULL, 0, pkg.p, pkg.n) == 0, "staged");
		unsigned before = sim_allocs();
		g_done = 1000;
		sim_mem_fail(k);
		int rc = be->finish(NULL);
		while (rc == MG_SMP_PENDING && mg_bk_ota_service()) {
		}
		if (rc == MG_SMP_PENDING) {
			rc = g_done;
		}
		CHECK(rc == MG_SMP_ENOMEM, "finish without memory (allocation %u): %d", k, rc);
		CHECK(sim_allocs() - before == k - 1, "allocation %u refused after %u", k, sim_allocs() - before);
		be->abort(NULL);
		sim_mem_fail(0);
		CHECK(sim_held() == 0, "nothing held (%u)", k);
	}
	run_t r = update(&pkg, 5);
	CHECK(r.stage == ST_DONE, "then the update works");
	free(pkg.p);
	free(raw.p);
}

/* Power cuts at every erase and program of an update (and of the record write the core makes before the commit):
 * the bootloader must never install anything but the whole verified package, never loop or brick, the record is
 * never torn, and the next update works. */
static blob_t g_first;   /* dirty sweeps: an update installed before, its data and record left behind */
static bool g_first_torn; /* ... or committed with its magic write torn: a header without its magic in sector 0 */

static void prepare(const blob_t *raw)
{
	boot_factory();
	g_have_old_rec = false;
	if (g_first.n) {
		blob_t fr = load("big.bin");
		env_from(&fr);
		if (g_first_torn) {
			run_t probe = update(&g_first, 99);
			boot_factory();
			sim_cut_at(probe.ops_end - probe.ops_begin - 1);
		}
		update(&g_first, 99);
		reboot(-1);
		free(fr.p);
		uint16_t n;
		g_have_old_rec = mg_bk_ota_record_get(NULL, 0, g_old_rec, sizeof(g_old_rec), &n) == MG_SMP_EOK;
		sim_install(g_factory.p, g_factory.n);   /* back to the factory image, the flash as the update left it */
		sim_clear_counters();
	}
	env_from(raw);
}

static void sweep(const char *pkgname, const char *rawname, unsigned seed)
{
	blob_t pkg = load(pkgname), raw = load(rawname);
	prepare(&raw);
	run_t full = update(&pkg, seed);
	long total = full.ops_end - full.ops_begin;
	CHECK(full.stage == ST_DONE, "%s: the uncut run", pkgname);
	unsigned old_ok = 0, new_ok = 0;
	for (long cut = 0; cut < total; cut++) {
		prepare(&raw);
		sim_cut_at(cut);
		run_t r = update(&pkg, seed);
		CHECK(r.stage != ST_DONE, "%s cut %ld: the cut stopped it", pkgname, cut);
		int b = reboot(-1);
		bool o = installed(&g_factory), n = installed(&raw);
		CHECK(b == BL_NOTHING || b == BL_REJECTED, "%s cut %ld at %s: bootloader %s", pkgname, cut,
		      stage_name[r.stage], sim_bl_name(b));
		CHECK(o, "%s cut %ld at %s: the old image must still run (%s)", pkgname, cut, stage_name[r.stage],
		      n ? "new installed" : "neither");
		old_ok += o;
		CHECK(record_sane(seed), "%s cut %ld at %s: torn record", pkgname, cut, stage_name[r.stage]);
		CHECK(sim_violations() == 0 && sim_bad_programs() == 0, "%s cut %ld: flash (%u outside, %u bad)", pkgname,
		      cut, sim_violations(), sim_bad_programs());
		/* the next update, over whatever the cut left */
		sim_clear_counters();
		run_t again = update(&pkg, seed + 1);
		CHECK(again.stage == ST_DONE, "%s cut %ld: the next update %s rc %d", pkgname, cut,
		      stage_name[again.stage], again.rc);
		b = reboot(-1);
		new_ok += installed(&raw);
		CHECK(b == BL_INSTALLED && installed(&raw), "%s cut %ld: then installs (%s)", pkgname, cut, sim_bl_name(b));
		CHECK(sim_bad_programs() == 0, "%s cut %ld: no program over unerased flash", pkgname, cut);
	}
	printf("  sweep %-12s %-5s %3ld cuts (begin..commit), old image kept %u, next update installed %u\n", pkgname,
	       !g_first.n ? "clean" : g_first_torn ? "torn" : "dirty", total, old_ok, new_ok);
	free(pkg.p);
	free(raw.p);
}

/* Flash that says OK and isn't (the SDK's erase returns OK whatever it did; a busy chip drops a program): every Nth
 * sector erase does nothing, or every Nth program is dropped, over a partition an earlier package left dirty. Every
 * update still installs exactly, and the log says how many sectors needed a second go. */
static void test_flash_faults(void)
{
	static const struct {
		const char *name;
		unsigned skip, drop;
	} f[] = {{"no faults", 0, 0}, {"every 5th erase does nothing", 5, 0}, {"every 7th program dropped", 0, 7}};
	blob_t pkg = load("large.rbl"), raw = load("large.bin");
	for (unsigned i = 0; i < sizeof(f) / sizeof(f[0]); i++) {
		boot_factory();
		memset(sim_flash + CONFIG_OTA_PARTITION_OFFSET + 4096, 0x00, CONFIG_OTA_PARTITION_SIZE - 4096);
		sim_clear_counters();
		sim_log_clear();
		env_from(&raw);
		sim_erase_skip_every = f[i].skip;
		sim_program_drop_every = f[i].drop;
		run_t r = update(&pkg, 60 + i);
		sim_erase_skip_every = sim_program_drop_every = 0;
		int b = reboot(-1);
		CHECK(r.stage == ST_DONE && b == BL_INSTALLED && installed(&raw), "%s: installs (%s rc %d, %s)", f[i].name,
		      stage_name[r.stage], r.rc, sim_bl_name(b));
		CHECK(sim_violations() == 0, "%s: writes outside", f[i].name);
		const char *sum = sim_log_find("written twice");
		CHECK(i == 0 ? !*sum : !!*sum, "%s: the log (%s)", f[i].name, sum);
		printf("  flash %-30s %s; %s\n", f[i].name, b == BL_INSTALLED ? "installed" : "NOT INSTALLED",
		       *sum ? sum + 5 : "no sector written twice");
	}
	free(pkg.p);
	free(raw.p);
}

/* The writer's pacing: each sector it stores is one burst of flash requests (512 bytes each, as the board's flash
 * client sends them) that ends in one pause (SECTOR_PAUSE_MS, 2 ms), so no two sectors' requests run back to back.
 * Into a blank partition the erased check reads the whole sector (8 requests), then the program (8) and the read-back
 * (8); into one an earlier package left dirty the check stops at its first request, then the erase. The package
 * written that way installs. */
static void test_pacing(void)
{
	blob_t pkg = load("large.rbl"), raw = load("large.bin");
	for (int dirty = 0; dirty < 2; dirty++) {
		const char *what = dirty ? "dirty partition" : "blank partition";
		uint32_t resume = 0, sectors = 0, off_pace = 0;
		sim_req_t sum = {0}, first = {0}, full = {0};
		boot_factory();
		if (dirty) {
			memset(sim_flash + CONFIG_OTA_PARTITION_OFFSET + 4096, 0x00, CONFIG_OTA_PARTITION_SIZE - 4096);
		}
		env_from(&raw);
		CHECK(be->begin(NULL, pkg.n, &resume) == MG_SMP_EOK, "%s: begin", what);
		for (uint32_t off = 0; off < pkg.n; off += 4096) {
			uint32_t k = pkg.n - off < 4096 ? pkg.n - off : 4096, req = (k + 511) / 512;
			sim_req_reset();
			CHECK(be->write(NULL, off, pkg.p + off, k) == MG_SMP_EOK, "%s: write at %u", what, off);
			sim_req_t q = sim_req();
			if (!off) {
				first = q;   /* the first sector stays in RAM until the commit */
				continue;
			}
			if (off == 4096) {
				full = q;
			}
			if (q.reads != (dirty ? 1u : 8u) + req || q.programs != req || q.erases != (unsigned)dirty ||
			    q.pauses != 1 || q.pause_ms != 2 || !q.last_pause) {
				if (!off_pace) {
					printf("  %s, sector at %u: %u read, %u program, %u erase requests, %u pauses (%u ms), "
					       "last a pause %d\n", what, off, q.reads, q.programs, q.erases, q.pauses, q.pause_ms,
					       q.last_pause);
				}
				off_pace++;
			}
			sectors++;
			sum.reads += q.reads;
			sum.programs += q.programs;
			sum.erases += q.erases;
			sum.pause_ms += q.pause_ms;
		}
		CHECK(!first.reads && !first.programs && !first.erases && !first.pauses, "%s: the first sector stays in RAM",
		      what);
		CHECK(off_pace == 0, "%s: %u of %u sectors not one burst of %s requests ending in one 2 ms pause", what,
		      off_pace, sectors, dirty ? "1 + 8 read, 1 erase, 8 program" : "8 + 8 read, 8 program");
		printf("  pacing %s: per 4 KiB sector %u read, %u program and %u erase requests, then a %u ms pause; %u "
		       "sectors stored: %u requests, %u ms of pauses over %u bytes\n", what, full.reads, full.programs,
		       full.erases, full.pause_ms, sectors, sum.reads + sum.programs + sum.erases, sum.pause_ms, pkg.n);
		g_done = 1000;
		int rc = be->finish(NULL);
		while (rc == MG_SMP_PENDING && mg_bk_ota_service()) {
		}
		if (rc == MG_SMP_PENDING) {
			rc = g_done;
		}
		memset(g_rec, 0, sizeof(g_rec));
		memcpy(g_rec, "MGS1", 4);
		g_rec[4] = 1;
		CHECK(rc == MG_SMP_EOK && mg_bk_ota_record_put(NULL, 0, g_rec, sizeof(g_rec)) == MG_SMP_EOK &&
			      be->commit(NULL, true) == MG_SMP_EOK,
		      "%s: verified and marked (%d)", what, rc);
		int b = reboot(-1);
		CHECK(b == BL_INSTALLED && installed(&raw) && sim_bad_programs() == 0 && sim_violations() == 0,
		      "%s: installs (%s)", what, sim_bl_name(b));
	}
	free(pkg.p);
	free(raw.p);
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: test_engine PKG_DIR [ALL_APP_BIN]\n");
		return 2;
	}
	g_dir = argv[1];
	sim_quiet(getenv("OTA_VERBOSE") == NULL);
	g_factory = load("factory.bin");
	test_versions();
	test_layout(argc > 2 ? argv[2] : NULL);
	test_guard();
	good_update("new.rbl", "new.bin", 1);
	good_update("new.rbl", "new.bin", 0);
	good_update("tiny.rbl", "tiny.bin", 2);
	good_update("aligned.rbl", "aligned.bin", 3);
	good_update("aligned.rbl", "aligned.bin", 0);
	good_update("big.rbl", "big.bin", 4);
	refused("bad_plain.rbl", ST_WRITE, MG_SMP_EINVAL);
	refused("bad_marker.rbl", ST_WRITE, MG_SMP_EINVAL);
	refused("bad_name.rbl", ST_WRITE, MG_SMP_EINVAL);
	refused("bad_name_app1.rbl", ST_WRITE, MG_SMP_EINVAL);
	refused("bad_algo.rbl", ST_WRITE, MG_SMP_EINVAL);
	refused("bad_hdrcrc.rbl", ST_WRITE, MG_SMP_EINVAL);
	refused("bad_size.rbl", ST_WRITE, MG_SMP_EINVAL);
	refused("bad_toobig.rbl", ST_WRITE, MG_SMP_ENOMEM);
	refused("bad_bodycrc.rbl", ST_FINISH, MG_SMP_ECORRUPT);
	refused("bad_key.rbl", ST_FINISH, MG_SMP_ECORRUPT);
	refused("bad_model.rbl", ST_FINISH, MG_SMP_EINVAL);
	refused("bad_noid.rbl", ST_FINISH, MG_SMP_EINVAL);
	refused("bad_twoid.rbl", ST_FINISH, MG_SMP_EINVAL);
	refused("bad_trailing.rbl", ST_FINISH, MG_SMP_ECORRUPT);
	refused("bad_overrun.rbl", ST_FINISH, MG_SMP_ECORRUPT);
	refused("bad_lie.rbl", ST_FINISH, MG_SMP_ECORRUPT);
	refused_logged("bad_unsigned.rbl", ST_WRITE, MG_SMP_ECORRUPT, "update refused: the package isn't signed");
	refused_logged("bad_otherkey.rbl", ST_FINISH, MG_SMP_ECORRUPT, "update refused: the signature doesn't verify");
	refused_logged("bad_sigflip.rbl", ST_FINISH, MG_SMP_ECORRUPT, "update refused: the signature doesn't verify");
	{
		uint32_t resume = 0;
		boot_factory();
		CHECK(be->begin(NULL, CONFIG_OTA_PARTITION_SIZE + 1, &resume) == MG_SMP_ENOMEM, "larger than the partition");
		CHECK(be->begin(NULL, 100, &resume) == MG_SMP_EINVAL, "smaller than a package");
	}
	test_envelope_id();
	test_memory();
	test_flash_faults();
	test_pacing();
	sweep("new.rbl", "new.bin", 21);
	sweep("tiny.rbl", "tiny.bin", 22);
	sweep("aligned.rbl", "aligned.bin", 0);
	sweep("big.rbl", "big.bin", 23);
	g_first = load("big.rbl");
	sweep("big.rbl", "big.bin", 33);
	sweep("new.rbl", "new.bin", 31);
	sweep("tiny.rbl", "tiny.bin", 32);
	sweep("aligned.rbl", "aligned.bin", 0);
	g_first_torn = true;
	sweep("new.rbl", "new.bin", 41);
	sweep("tiny.rbl", "tiny.bin", 42);
	printf("%s: %d checks, %d failed\n", fails ? "FAIL" : "PASS engine", checks, fails);
	return fails ? 1 : 0;
}
