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
 * The token proof's crypto (mg_token_proof.h) on the Link setup core's
 * builtin backend (mgls_crypto.h), so the proof, the sealed session and
 * Link setup share one SHA-256/HMAC/HKDF.
 */
#include <string.h>

#include "mg_token_proof.h"
#include "mgls_crypto.h"

static const char SALT[] = "mg token proof v1";
static const char LABEL_DEVICE[] = "mg token proof v1 device";
static const char LABEL_CLIENT[] = "mg token proof v1 client";

bool mg_token_proof_key(const char *access_token, const char *node_id, uint8_t k[MG_TOKEN_PROOF_KEY_LEN])
{
	if (!access_token || !*access_token || !node_id) {
		return false;   /* an empty token's K anyone could work out from the node id */
	}
	bool ok = mglsc_hkdf32((const uint8_t *)SALT, sizeof(SALT) - 1, (const uint8_t *)access_token,
			       strlen(access_token), (const uint8_t *)node_id, strlen(node_id), k) == 0;
	if (!ok) {
		mglsc_wipe(k, MG_TOKEN_PROOF_KEY_LEN);
	}
	return ok;
}

bool mg_token_proof_mac(const uint8_t k[MG_TOKEN_PROOF_KEY_LEN], bool device,
			const uint8_t client_nonce[MG_TOKEN_PROOF_NONCE_LEN],
			const uint8_t device_nonce[MG_TOKEN_PROOF_NONCE_LEN], uint8_t mac[MG_TOKEN_PROOF_MAC_LEN])
{
	const char *label = device ? LABEL_DEVICE : LABEL_CLIENT;
	return mg_hmac_sha256_3(k, MG_TOKEN_PROOF_KEY_LEN, label, strlen(label), client_nonce,
				MG_TOKEN_PROOF_NONCE_LEN, device_nonce, MG_TOKEN_PROOF_NONCE_LEN, mac);
}

bool mg_token_proof_equal(const uint8_t *a, const uint8_t *b, size_t n)
{
	return mglsc_ct_equal(a, b, n);
}

void mg_token_proof_wipe(void *p, size_t n)
{
	mglsc_wipe(p, n);
}

bool mg_hmac_sha256_3(const uint8_t *key, size_t klen, const void *a, size_t alen, const void *b, size_t blen,
		      const void *c, size_t clen, uint8_t out[32])
{
	const uint8_t *parts[3] = {a, b, c};
	const size_t lens[3] = {alen, blen, clen};
	return mglsc_hmac_sha256(key, klen, parts, lens, 3, out) == 0;
}

bool mg_hmac_sha256_v(const uint8_t *key, size_t klen, const uint8_t *const parts[], const size_t lens[], int n,
		      uint8_t out[32])
{
	return mglsc_hmac_sha256(key, klen, parts, lens, n, out) == 0;
}
