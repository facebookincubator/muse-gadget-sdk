/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once

/*
 * Which certificates a TLS connection to a server trusts, chosen by the
 * server's name (docs/server-certificates.md).
 *
 * Muse's own servers (muse.ai, metaaivm.com, meta.ai and every name under
 * them) are pinned: a chain must end at one of the root CAs in
 * pinned_roots.pem, the roots Meta's own apps pin for its domains. Any other
 * server, such as a development host CONFIG_HOMEHUB_CUSTOM_SERVER_HOSTS lets
 * setup name, is checked against ESP-IDF's CA bundle.
 *
 * The choosers return a function for esp_tls_cfg_t's or
 * esp_http_client_config_t's crt_bundle_attach. A connection that carries
 * Muse's credentials (the device and VM tokens, the SDK token) picks its
 * check with one of them.
 */

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Matches crt_bundle_attach: it is handed the connection's mbedtls_ssl_config. */
typedef esp_err_t (*muse_server_trust_attach_t)(void *ssl_conf);

/* Is host one of Muse's own servers? A bare hostname: no scheme, port or
 * brackets; case and one trailing dot don't matter. */
bool muse_server_trust_is_pinned(const char *host);

/* The check for a connection to host. A missing or empty host gets the pinned
 * check, which no other server passes. */
muse_server_trust_attach_t muse_server_trust_for_host(const char *host);

/* The check for an http(s) URL's host ("https://api.muse.ai/fetch_vms"). A URL
 * whose host can't be read gets the pinned check. */
muse_server_trust_attach_t muse_server_trust_for_url(const char *url);

/* Trusts only the pinned roots on this mbedtls_ssl_config. Anything else
 * fails the handshake. */
esp_err_t muse_server_trust_attach_pinned(void *ssl_conf);

#ifdef __cplusplus
}
#endif
