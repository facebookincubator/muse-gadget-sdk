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

/* Host check: mg_bk_token_proof.c (on the Link setup core's crypto) against
 * protocols/test-vectors/mg-token-proof-v1.json. Reads lines
 * "access node_id client_nonce_hex device_nonce_hex" and prints K, device MAC, client MAC. */
#include <stdio.h>
#include <string.h>
#include "mg_token_proof.h"

static void hex(const char *s, uint8_t *out, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		unsigned v;
		sscanf(s + 2 * i, "%2x", &v);
		out[i] = (uint8_t)v;
	}
}

static void put(const uint8_t *b, size_t n)
{
	for (size_t i = 0; i < n; i++) printf("%02x", b[i]);
}

int main(void)
{
	char tok[2048], node[64], cn_h[64], dn_h[64];
	while (scanf("%2047s %63s %63s %63s", tok, node, cn_h, dn_h) == 4) {
		uint8_t k[32], cn[16], dn[16], dm[32], cm[32];
		hex(cn_h, cn, 16);
		hex(dn_h, dn, 16);
		if (!mg_token_proof_key(tok, node, k) || !mg_token_proof_mac(k, true, cn, dn, dm) ||
		    !mg_token_proof_mac(k, false, cn, dn, cm)) {
			printf("FAIL\n");
			continue;
		}
		put(k, 32); printf(" "); put(dm, 32); printf(" "); put(cm, 32); printf("\n");
	}
	return 0;
}
