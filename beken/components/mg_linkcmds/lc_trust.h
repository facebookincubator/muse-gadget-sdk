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

/* display.draw_url's certificate check against the gadget's roots (mg_wifi_ca.h), inside mbedTLS's own chain check
 * (lc_trust.c). */
#ifndef LC_TRUST_H
#define LC_TRUST_H

#include <stdbool.h>
#include <stdint.h>

#include "mbedtls/x509_crt.h"

typedef struct {
	const char *root;   /* the root of ours that vouched for the chain, or NULL */
	int calls;
	bool pending;       /* the top had no trusted parent: one of ours must vouch further down */
} lc_trust_t;

/* mbedtls_ssl_conf_verify's callback; ctx an lc_trust_t, zeroed before each handshake. */
int lc_trust_vrfy(void *ctx, mbedtls_x509_crt *crt, int depth, uint32_t *flags);

#endif
