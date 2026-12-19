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
 * The server's chain against the gadget's roots (mg_wifi_ca.h). mbedTLS checks the chain itself, with no CA list
 * configured (so no connection holds every root parsed): every link's signature, the host name, key usage. It
 * calls this for each certificate of the chain, the topmost first, down to the server's own at depth 0. The chain is
 * trusted when one of its certificates is signed by a root of ours (its issuer's name, then its signature checked
 * with that root's key; one root parsed at a time, into SRAM): the top itself, or one further down when the server
 * sends a cross-signature from a root we don't carry above it (GlobalSign R1 over GTS, DigiCert G1 over G2).
 * The top's "not trusted" is lifted while that is open and put back on the server's certificate if no root of ours
 * turned up. The peer's certificates aren't kept after the handshake in this SDK's configuration (no
 * MBEDTLS_SSL_KEEP_PEER_CERTIFICATE), so this runs inside it.
 */
#define MBEDTLS_ALLOW_PRIVATE_ACCESS   /* the certificate's signature fields (sig, sig_md, sig_pk, sig_opts) */
#include <stdbool.h>
#include <string.h>

#include "mbedtls/md.h"
#include "mbedtls/pk.h"

#include "mg_wifi_ca.h"
#include "lc_trust.h"

/* A root of ours signed crt: its name, else NULL. */
static const char *anchor(const mbedtls_x509_crt *crt)
{
	const mbedtls_md_info_t *md = mbedtls_md_info_from_type(crt->sig_md);
	unsigned char hash[MBEDTLS_MD_MAX_SIZE];
	if (!md || mbedtls_md(md, crt->tbs.p, crt->tbs.len, hash) != 0) {
		return NULL;   /* an algorithm this build lacks */
	}
	for (size_t i = 0; i < mgw_ca_count; i++) {
		mbedtls_x509_crt root;
		mbedtls_x509_crt_init(&root);
		bool ok = mbedtls_x509_crt_parse_der(&root, mgw_ca_roots[i].der, mgw_ca_roots[i].len) == 0 &&
			  root.subject_raw.len == crt->issuer_raw.len &&
			  !memcmp(root.subject_raw.p, crt->issuer_raw.p, crt->issuer_raw.len) &&
			  mbedtls_pk_verify_ext(crt->sig_pk, crt->sig_opts, &root.pk, crt->sig_md, hash,
						mbedtls_md_get_size(md), crt->sig.p, crt->sig.len) == 0;
		mbedtls_x509_crt_free(&root);
		if (ok) {
			return mgw_ca_roots[i].name;
		}
	}
	return NULL;
}

int lc_trust_vrfy(void *ctx, mbedtls_x509_crt *crt, int depth, uint32_t *flags)
{
	lc_trust_t *t = ctx;
	if (t->calls++ == 0 && (*flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED)) {
		*flags &= ~(uint32_t)MBEDTLS_X509_BADCERT_NOT_TRUSTED;
		t->pending = true;
	}
	if (t->pending && !t->root) {
		t->root = anchor(crt);
	}
	if (depth == 0 && t->pending && !t->root) {
		*flags |= MBEDTLS_X509_BADCERT_NOT_TRUSTED;
	}
	return 0;
}
