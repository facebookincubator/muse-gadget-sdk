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
 * Host checks of display.draw_url's certificate check (lc_trust.c, the roots in mg_wifi_ca.c) on the host's Mbed TLS.
 * Offline: our roots parse (the P-384 ones need SHA-384), a root of ours vouches for itself, a root we don't carry
 * and a broken signature stay untrusted. Built with LC_TLS_CHAIN (host/run.sh, its one root of ours made with
 * openssl), whole chains through Mbed TLS's own check as a handshake runs it: a leaf under an intermediate of ours,
 * a forged leaf under that genuine intermediate, a cross-signature from a root we lack above it, and a chain with no
 * root of ours. Real handshakes are the board's (`dsp url`, docs/linkcmds.md).
 */
#define MBEDTLS_ALLOW_PRIVATE_ACCESS   /* the certificate's signature fields (sig, sig_md, sig_pk, sig_opts) */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mbedtls/x509_crt.h"

#include "mg_wifi_ca.h"
#include "lc_trust.h"

static int s_fails;
#define CHECK(c)                                                            \
	do {                                                                \
		if (!(c)) {                                                 \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
			s_fails++;                                          \
		}                                                           \
	} while (0)

#ifndef LC_TLS_CHAIN
static uint32_t trust(const uint8_t *der, size_t len, bool corrupt, const char **root)
{
	mbedtls_x509_crt c;
	mbedtls_x509_crt_init(&c);
	uint8_t *copy = malloc(len);
	memcpy(copy, der, len);
	if (mbedtls_x509_crt_parse_der(&c, copy, len) != 0) {
		free(copy);
		return 0xFFFFFFFF;
	}
	if (corrupt) {
		c.sig.p[c.sig.len / 2] ^= 0x55;
	}
	uint32_t flags = MBEDTLS_X509_BADCERT_NOT_TRUSTED;
	lc_trust_t t = {0};
	lc_trust_vrfy(&t, &c, 0, &flags);   /* a chain of one */
	*root = t.root;
	mbedtls_x509_crt_free(&c);
	free(copy);
	return flags;
}

static void offline(const char *dir)
{
	int parsed = 0;
	for (int i = 0; i < (int)mgw_ca_count; i++) {
		mbedtls_x509_crt c;
		mbedtls_x509_crt_init(&c);
		int rc = mbedtls_x509_crt_parse_der(&c, mgw_ca_roots[i].der, mgw_ca_roots[i].len);
		if (rc) {
			printf("FAIL root %s doesn't parse (-0x%x)\n", mgw_ca_roots[i].name, -rc);
			s_fails++;
		}
		parsed += rc == 0;
		mbedtls_x509_crt_free(&c);
	}
	CHECK(parsed == (int)mgw_ca_count);
	const char *root;
	for (int i = 0; i < (int)mgw_ca_count; i++) {
		if (!strcmp(mgw_ca_roots[i].name, "ISRG Root X2")) {   /* P-384, ecdsa-with-SHA384 */
			CHECK(trust(mgw_ca_roots[i].der, mgw_ca_roots[i].len, false, &root) == 0 && root && !strcmp(root, "ISRG Root X2"));
			CHECK(trust(mgw_ca_roots[i].der, mgw_ca_roots[i].len, true, &root) == MBEDTLS_X509_BADCERT_NOT_TRUSTED);
		}
		if (!strcmp(mgw_ca_roots[i].name, "ISRG Root X1")) {   /* RSA */
			CHECK(trust(mgw_ca_roots[i].der, mgw_ca_roots[i].len, false, &root) == 0);
		}
	}
	char p[512];
	snprintf(p, sizeof(p), "%s/other_root.der", dir);
	FILE *f = fopen(p, "rb");
	if (f) {
		static uint8_t b[4096];
		size_t n = fread(b, 1, sizeof(b), f);
		fclose(f);
		CHECK(trust(b, n, false, &root) == MBEDTLS_X509_BADCERT_NOT_TRUSTED && !root);
	}
}

#endif

#ifdef LC_TLS_CHAIN
/* The chain dir/names[0..n) (the server's own first), as a server sends it, through Mbed TLS's check with no CA list
 * and lc_trust_vrfy, as lc_fetch_bk.c's handshake has it; forge flips a byte of the first one's signature. */
static uint32_t verify(const char *dir, const char *const *names, int n, bool forge, const char **root)
{
	mbedtls_x509_crt chain;
	mbedtls_x509_crt_init(&chain);
	for (int i = 0; i < n; i++) {
		char p[512];
		static uint8_t b[4096];
		snprintf(p, sizeof(p), "%s/%s.der", dir, names[i]);
		FILE *f = fopen(p, "rb");
		size_t len = f ? fread(b, 1, sizeof(b), f) : 0;
		if (f) {
			fclose(f);
		}
		if (!len || mbedtls_x509_crt_parse_der(&chain, b, len) != 0) {
			printf("FAIL: %s doesn't parse\n", p);
			s_fails++;
		}
	}
	if (forge) {
		chain.sig.p[chain.sig.len / 2] ^= 0x55;
	}
	uint32_t flags = 0;
	lc_trust_t t = {0};
	mbedtls_x509_crt_verify_with_profile(&chain, NULL, NULL, &mbedtls_x509_crt_profile_default, "leaf.test", &flags,
					     lc_trust_vrfy, &t);
	*root = t.root;
	mbedtls_x509_crt_free(&chain);
	return flags;
}

static void chains(const char *dir)
{
	const char *root;
	static const char *const ours[] = {"leaf", "inter"};
	CHECK(verify(dir, ours, 2, false, &root) == 0 && root && !strcmp(root, "Test Root A"));
	CHECK(verify(dir, ours, 2, true, &root) & MBEDTLS_X509_BADCERT_NOT_TRUSTED);   /* a forged leaf */
	static const char *const cross[] = {"leaf", "inter", "a_by_b"};   /* our root cross-signed by one we lack */
	CHECK(verify(dir, cross, 3, false, &root) == 0 && root && !strcmp(root, "Test Root A"));
	CHECK(verify(dir, cross, 3, true, &root) & MBEDTLS_X509_BADCERT_NOT_TRUSTED);
	static const char *const theirs[] = {"leaf_b", "inter_b"};   /* nothing of ours in it */
	CHECK((verify(dir, theirs, 2, false, &root) & MBEDTLS_X509_BADCERT_NOT_TRUSTED) && !root);
}

int main(int argc, char **argv)
{
	chains(argc > 1 ? argv[1] : ".");
	printf("test_tls chains: %s\n", s_fails ? "FAILED" : "ok");
	return s_fails ? 1 : 0;
}
#else
int main(int argc, char **argv)
{
	offline(argc > 1 ? argv[1] : ".");
	printf("test_tls: %s\n", s_fails ? "FAILED" : "ok");
	return s_fails ? 1 : 0;
}
#endif
