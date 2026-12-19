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
 * Host check for ota.url's path into the update engine: update files (gen_packages.py's packages in pack.py's
 * envelope, as tools/package_ota.py makes the real one) streamed through core/mgo_update.c into the real engine
 * (muse_gadget/mg_bk_ota.c) on the simulated flash and bootloader (muse_gadget/host/ota/sim.c), then the finish,
 * the verify steps, the commit and the bootloader's install, as the board runs them.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mg_bk_ota.h"
#include "mgo_update.h"
#include "sim.h"

static int fails;
#define CHECK(c, what)                                                         \
	do {                                                                   \
		if (!(c)) {                                                    \
			printf("FAIL %s:%d %s (%s)\n", __FILE__, __LINE__, #c, what); \
			fails++;                                               \
		}                                                              \
	} while (0)

/* the SMP core's two hooks the engine names: unused on this path (the front end's take their place) */
bool mg_smp_staged(mg_smp_image_id_t *id, uint8_t hash[32])
{
	(void)id;
	(void)hash;
	return false;
}
static int g_core_done = 1000;
void mg_smp_backend_done(int rc)
{
	g_core_done = rc;
}

typedef struct {
	uint8_t *p;
	uint32_t n;
} blob_t;

static const char *g_dir;
static blob_t load(const char *name)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/%s", g_dir, name);
	blob_t b = {0, 0};
	FILE *f = fopen(path, "rb");
	if (!f) {
		printf("missing %s\n", path);
		exit(2);
	}
	fseek(f, 0, SEEK_END);
	b.n = (uint32_t)ftell(f);
	fseek(f, 0, SEEK_SET);
	b.p = malloc(b.n);
	if (fread(b.p, 1, b.n, f) != b.n) {
		exit(2);
	}
	fclose(f);
	return b;
}

static blob_t g_factory;
static int g_done_rc;
static bool g_done;
static void on_done(int rc)
{
	g_done_rc = rc;
	g_done = true;
}

static void boot_factory(void)
{
	sim_power_on();
	sim_free_all();
	sim_flash_erase_all();
	sim_bootloader_synthetic(CONFIG_OTA_PARTITION_OFFSET, false);
	sim_install(g_factory.p, g_factory.n);
	sim_clear_counters();
}

typedef struct {
	int kind;
	char why[120];
	long ops;          /* flash ops the engine made */
	int bl;            /* the bootloader at the reboot */
} res_t;

/* One update file the way run_one() handles it: 4 KB pieces as the download hands them on. */
static res_t run(const char *file, mg_smp_version_t running, uint32_t running_build, bool force)
{
	res_t r;
	memset(&r, 0, sizeof(r));
	boot_factory();
	blob_t f = load(file);
	static mgo_update_t u;
	mgo_update_init(&u, &mg_bk_ota_backend, &running, running_build, force, f.n);
	long ops0 = sim_ops();
	int rc = 0;
	for (uint32_t at = 0; at < f.n && !rc; at += 4096) {
		rc = mgo_update_feed(&u, f.p + at, f.n - at < 4096 ? f.n - at : 4096);
	}
	if (rc) {
		r.kind = mgo_update_stopped(&u, rc);
	} else {
		mg_smp_image_id_t id;
		r.kind = mgo_update_end(&u, &id);
		if (r.kind == MGO_APPLY) {
			g_done = false;
			mg_bk_ota_set_front(&id, on_done);
			int fr = mg_bk_ota_backend.finish(NULL);
			if (fr == MG_SMP_PENDING) {
				while (mg_bk_ota_service()) {
				}
				fr = g_done ? g_done_rc : -9;
			}
			mg_bk_ota_set_front(NULL, NULL);
			if (!fr) {
				fr = mg_bk_ota_backend.commit(NULL, true);
			}
			if (fr) {
				r.kind = fr == MG_SMP_EINVAL ? MGO_REFUSED : MGO_FAILED;
				snprintf(u.why, sizeof(u.why), "install check rc %d: %s", fr, sim_log_find("ota:"));
			}
		}
	}
	if (r.kind != MGO_APPLY && u.begun) {
		mg_bk_ota_backend.abort(NULL);
	}
	snprintf(r.why, sizeof(r.why), "%s", u.why);
	r.ops = sim_ops() - ops0;
	sim_power_on();
	sim_free_all();
	r.bl = sim_bootloader(-1);
	free(f.p);
	return r;
}

static bool runs(const char *raw_name)
{
	blob_t raw = load(raw_name);
	bool ok = sim_app_len == raw.n && !memcmp(sim_app, raw.p, raw.n);
	free(raw.p);
	return ok;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		return 2;
	}
	g_dir = argv[1];
	g_factory = load("factory.bin");
	mg_smp_version_t v010 = {0, 1, 0, 0}, v030 = {0, 3, 0, 0};
	res_t r;

	r = run("new.smp.bin", v010, 0x11111111, false);
	CHECK(r.kind == MGO_APPLY && r.bl == BL_INSTALLED && runs("new.bin"), r.why);
	printf("a newer update file: downloaded into the engine, checked, committed, installed by the bootloader: %s\n",
	       r.kind == MGO_APPLY ? "ok" : "FAILED");

	r = run("older.smp.bin", v010, 0x11111111, false);
	CHECK(r.kind == MGO_SKIPPED && r.ops == 0 && r.bl == BL_NOTHING && runs("factory.bin"), r.why);
	r = run("same.smp.bin", v010, 0x11111111, false);
	CHECK(r.kind == MGO_SKIPPED && r.ops == 0 && strstr(r.why, "itself"), r.why);
	r = run("clash.smp.bin", v010, 0x11111111, false);
	CHECK(r.kind == MGO_REFUSED && r.ops == 0 && strstr(r.why, "another build"), r.why);
	printf("the gate: older skipped at the header, the running image skipped, the running version with another build "
	       "refused, no flash touched: %s\n", fails ? "FAILED" : "ok");

	r = run("new.smp.bin", v030, 0x30303030, true);
	CHECK(r.kind == MGO_APPLY && r.bl == BL_INSTALLED && runs("new.bin"), r.why);
	r = run("new.smp.bin", v030, 0x30303030, false);
	CHECK(r.kind == MGO_SKIPPED && r.ops == 0, r.why);
	printf("force installs an older file; without it skipped: %s\n", fails ? "FAILED" : "ok");

	r = run("marker.smp.bin", v010, 0x11111111, false);
	CHECK(r.kind == MGO_REFUSED && r.ops <= 2 && r.bl == BL_NOTHING && runs("factory.bin"), r.why);
	r = run("model.smp.bin", v010, 0x11111111, false);
	CHECK(r.kind == MGO_REFUSED && r.bl == BL_NOTHING && runs("factory.bin"), r.why);
	r = run("liar.smp.bin", v010, 0x11111111, false);
	CHECK(r.kind == MGO_REFUSED && r.bl == BL_NOTHING && runs("factory.bin"), r.why);
	r = run("flipped.smp.bin", v010, 0x11111111, false);
	CHECK(r.kind == MGO_FAILED && strstr(r.why, "SHA-256") && r.bl == BL_NOTHING && runs("factory.bin"), r.why);
	r = run("key.smp.bin", v010, 0x11111111, false);
	CHECK(r.kind == MGO_FAILED && r.bl == BL_NOTHING && runs("factory.bin"), r.why);
	r = run("new.rbl", v010, 0x11111111, false);
	CHECK(r.kind == MGO_FAILED && r.ops == 0 && strstr(r.why, "not an update file"), r.why);
	printf("refused or failed, the running image kept: another board's mark (at byte 96, nothing past the first "
	       "sector), another model inside, an envelope naming another version, a flipped byte (SHA-256), the wrong "
	       "key (the install check), a bare package (no envelope): %s\n", fails ? "FAILED" : "ok");
	CHECK(g_core_done == 1000, "the SMP core's done hook never called on this path");
	CHECK(sim_violations() == 0 && sim_bad_programs() == 0, "no writes outside, no bad programs");
	if (fails) {
		printf("%d checks failed\n", fails);
		return 1;
	}
	printf("PASS update by URL into the engine\n");
	return 0;
}
