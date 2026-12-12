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
 * A TLS 1.2 client connection on the AP (the SDK's mbedTLS, crypto in the TrustEngine): certificate verification
 * required against the Muse hosts' one root or the whole set (mg_wifi_ca.h), SNI, the connect, the handshake, writes
 * and reads each within a deadline that bounds every receive and send inside it. Each connection owns its contexts, so the Muse API call and the VM session can run
 * at once.
 */
#ifndef MG_WIFI_TLS_H
#define MG_WIFI_TLS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct mgw_tls mgw_tls_t;

/* Which roots verify the server: the Muse hosts' one (MGW_CA_MUSE in mg_wifi_ca.h) or the whole set (downloads from
 * wherever a URL points). MGW_PLAIN: no TLS, plain TCP (http:// downloads, CONFIG_MG_AUTOMATION builds only). */
enum { MGW_TLS_MUSE = 0, MGW_TLS_PUBLIC, MGW_PLAIN };

/* Connects, then completes the handshake (logged with its version, suite and time), the name lookup and the connect
 * within timeout_ms and the whole handshake within timeout_ms, every receive and send inside it included. Each write then takes
 * timeout_ms at most in all, and each read its own timeout. NULL on failure (logged). random: the entropy source for
 * the connection's DRBG (0 on success). until (mgw_tls_open_ca): the connection's own deadline, rtos_get_time() (0
 * none): the name lookup, the connect, the handshake and every write and read end by it, whatever their timeouts. */
mgw_tls_t *mgw_tls_open(const char *host, uint16_t port, uint32_t timeout_ms, int (*random)(uint8_t *, size_t));
mgw_tls_t *mgw_tls_open_ca(const char *host, uint16_t port, uint32_t timeout_ms, uint32_t until,
			   int (*random)(uint8_t *, size_t), int ca);
/* All of len within the timeout, or < 0. */
int mgw_tls_write(mgw_tls_t *t, const uint8_t *buf, size_t len);
/* Up to cap bytes within timeout_ms in all: > 0 bytes, 0 nothing yet, < 0 closed or failed (-1 the peer closed). */
int mgw_tls_read(mgw_tls_t *t, uint8_t *buf, size_t cap, uint32_t timeout_ms);
void mgw_tls_close(mgw_tls_t *t);

#ifdef __cplusplus
}
#endif

#endif
