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

/* Host check for core/mgo_env.c: envelopes from the shared SMP core's packer (pack.py), fed in odd pieces. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mgo_env.h"

void mg_smp_sha256_init(void *ctx);
void mg_smp_sha256_update(void *ctx, const uint8_t *p, uint32_t n);
void mg_smp_sha256_final(void *ctx, uint8_t out[32]);

static int fails;
#define CHECK(c)                                                              \
	do {                                                                  \
		if (!(c)) {                                                   \
			printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);   \
			fails++;                                              \
		}                                                             \
	} while (0)

static uint8_t *load(const char *path, size_t *n)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	*n = (size_t)ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *b = malloc(*n);
	if (fread(b, 1, *n, f) != *n) {
		*n = 0;
	}
	fclose(f);
	return b;
}

static uint8_t *g_pay;
static size_t g_pay_len, g_pay_got;
static mg_smp_version_t g_v;
static uint32_t g_img;
static int g_header_rc;
static int h_header(void *ctx, const mg_smp_version_t *v, uint32_t img)
{
	(void)ctx;
	g_v = *v;
	g_img = img;
	return g_header_rc;
}
static int h_payload(void *ctx, uint32_t off, const uint8_t *p, uint32_t n)
{
	(void)ctx;
	if (off != g_pay_got || off + n > g_pay_len) {
		return 3;
	}
	memcpy(g_pay + off, p, n);
	g_pay_got += n;
	return 0;
}

static int feed_all(const uint8_t *f, size_t n, uint32_t *build, mg_smp_version_t *v)
{
	mgo_env_ops_t ops = {NULL, h_header, h_payload, mg_smp_sha256_init, mg_smp_sha256_update, mg_smp_sha256_final};
	static mgo_env_t e;
	mgo_env_init(&e, &ops, n);
	g_pay_got = 0;
	size_t at = 0, step = 1;
	while (at < n) {
		size_t k = step < n - at ? step : n - at;
		int rc = mgo_env_feed(&e, f + at, k);
		if (rc) {
			return rc;
		}
		at += k;
		step = step * 3 + 7;   /* 1, 10, 37, 118 ... bytes: every boundary somewhere */
		if (step > 5000) {
			step = 13;
		}
	}
	int rc = mgo_env_end(&e);
	*build = e.id.build_id;
	*v = e.id.version;
	return rc;
}

int main(int argc, char **argv)
{
	if (argc < 4) {
		return 2;
	}
	size_t pn, en, an;
	uint8_t *pay = load(argv[1], &pn), *env = load(argv[2], &en), *env2 = load(argv[3], &an);
	CHECK(pay && env && env2);
	g_pay = malloc(pn);
	g_pay_len = pn;
	uint32_t build;
	mg_smp_version_t v;
	CHECK(feed_all(env, en, &build, &v) == 0);
	CHECK(g_pay_got == pn && !memcmp(g_pay, pay, pn) && g_img == pn);
	CHECK(v.major == 1 && v.minor == 2 && v.revision == 3 && v.build == 4 && build == 0x1234abcd);
	CHECK(g_v.major == 1 && g_v.build == 4);
	/* without a build id TLV */
	CHECK(feed_all(env2, an, &build, &v) == 0 && build == 0 && v.revision == 7);
	/* a flipped payload byte: the SHA-256 doesn't match */
	env[200] ^= 1;
	CHECK(feed_all(env, en, &build, &v) == MG_SMP_ECORRUPT);
	env[200] ^= 1;
	/* not an envelope, a short file, a header the hook refuses */
	uint8_t junk[64] = {0};
	mgo_env_ops_t ops = {NULL, h_header, h_payload, mg_smp_sha256_init, mg_smp_sha256_update, mg_smp_sha256_final};
	static mgo_env_t e;
	mgo_env_init(&e, &ops, sizeof(junk));
	CHECK(mgo_env_feed(&e, junk, sizeof(junk)) == MG_SMP_EINVAL);
	mgo_env_init(&e, &ops, en - 100);   /* the length says less than the header needs */
	CHECK(mgo_env_feed(&e, env, 32) == MG_SMP_EINVAL);
	g_header_rc = 6;
	CHECK(feed_all(env, en, &build, &v) == 6);
	g_header_rc = 0;
	mgo_env_init(&e, &ops, en);
	CHECK(mgo_env_feed(&e, env, en - 1) == 0 && mgo_env_end(&e) == MG_SMP_EINVAL);   /* cut short */
	/* the gate */
	mg_smp_version_t a = {1, 2, 3, 4}, b = {1, 2, 3, 4}, c = {1, 2, 4, 0}, d = {1, 2, 3, 5};
	CHECK(mgo_gate(&c, 0, false, &a, 9, false) == MGO_GATE_INSTALL);
	CHECK(mgo_gate(&d, 0, false, &a, 9, false) == MGO_GATE_INSTALL);   /* +5 after +4 */
	CHECK(mgo_gate(&a, 0, false, &c, 9, false) == MGO_GATE_OLDER);
	CHECK(mgo_gate(&a, 0, false, &c, 9, true) == MGO_GATE_INSTALL);
	CHECK(mgo_gate(&b, 0, false, &a, 9, false) == MGO_GATE_PROBE);
	CHECK(mgo_gate(&b, 9, true, &a, 9, false) == MGO_GATE_SAME);
	CHECK(mgo_gate(&b, 8, true, &a, 9, false) == MGO_GATE_CLASH);
	if (fails) {
		printf("%d checks failed\n", fails);
		return 1;
	}
	printf("update file envelope (pack.py's, fed in pieces: payload, version, build id, SHA-256; a flipped byte, junk, "
	       "short, a refused header, cut short) and the version gate: ok\nPASS update by URL core\n");
	return 0;
}
