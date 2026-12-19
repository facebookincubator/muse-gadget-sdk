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

/*
 * The pinned check: mbedTLS's own chain verification, whose only trusted
 * roots are the pinned ones. It asks for a child certificate's possible
 * issuers through a trusted-CA callback, which parses just the pinned roots
 * named as that issuer, in place from flash, so a handshake holds one root
 * at a time (about 1 KB) and none between handshakes. ESP-IDF's bundle check
 * works the same way, over its whole bundle.
 */
#include "muse_server_trust.h"

#include <string.h>

#include "mbedtls/platform.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "muse_pinned_roots.h"

#if !defined(MBEDTLS_X509_TRUSTED_CERTIFICATE_CALLBACK)
#error "muse_server_trust needs CONFIG_MBEDTLS_X509_TRUSTED_CERT_CALLBACK (its Kconfig selects it)"
#endif

static bool names_root(const mbedtls_x509_crt *child, const muse_pinned_root_t *root) {
    return child->issuer_raw.len == root->subject_len
        && memcmp(child->issuer_raw.p, root->der + root->subject_off, root->subject_len) == 0;
}

/* mbedtls_x509_crt_ca_cb_t: the pinned roots whose name is child's issuer,
 * or none. mbedTLS still checks each one's signature over child, and frees
 * the list. */
static int pinned_issuers(void *ctx, const mbedtls_x509_crt *child,
                          mbedtls_x509_crt **candidates) {
    (void)ctx;
    *candidates = NULL;
    mbedtls_x509_crt *list = NULL;
    for (size_t i = 0; i < muse_pinned_root_count; i++) {
        const muse_pinned_root_t *root = &muse_pinned_roots[i];
        if (!names_root(child, root)) continue;
        if (!list) {
            list = mbedtls_calloc(1, sizeof(*list));
            if (!list) return MBEDTLS_ERR_X509_ALLOC_FAILED;
            mbedtls_x509_crt_init(list);
        }
        int ret = mbedtls_x509_crt_parse_der_nocopy(list, root->der, root->der_len);
        if (ret != 0) {
            mbedtls_x509_crt_free(list);
            mbedtls_free(list);
            return ret;   /* mbedTLS fails the handshake */
        }
    }
    *candidates = list;
    return 0;
}

/* A pinned root a server sends along with its chain is checked like any
 * other certificate it sends, its own signature's hash included, and the
 * oldest roots sign themselves with SHA-1. Its key is what's trusted, so that
 * hash is no reason to refuse an exact copy of one: ESP-IDF's bundle check
 * makes the same allowance. Nothing else is changed. */
static bool is_pinned_root(const mbedtls_x509_crt *crt) {
    for (size_t i = 0; i < muse_pinned_root_count; i++) {
        const muse_pinned_root_t *root = &muse_pinned_roots[i];
        if (crt->raw.len == root->der_len && memcmp(crt->raw.p, root->der, root->der_len) == 0) {
            return true;
        }
    }
    return false;
}

static int pinned_root_hash_allowance(void *ctx, mbedtls_x509_crt *crt, int depth,
                                      uint32_t *flags) {
    (void)ctx;
    (void)depth;
    if ((*flags & MBEDTLS_X509_BADCERT_BAD_MD) && is_pinned_root(crt)) {
        *flags &= ~(uint32_t)MBEDTLS_X509_BADCERT_BAD_MD;
    }
    return 0;
}

esp_err_t muse_server_trust_attach_pinned(void *ssl_conf) {
    if (!ssl_conf) return ESP_ERR_INVALID_ARG;
    mbedtls_ssl_config *conf = ssl_conf;
    mbedtls_ssl_conf_authmode(conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    /* In place of any other verify callback (ESP-IDF's bundle one would
     * accept its own roots). */
    mbedtls_ssl_conf_verify(conf, pinned_root_hash_allowance, NULL);
    /* Also drops any CA chain the config had: the two are exclusive. */
    mbedtls_ssl_conf_ca_cb(conf, pinned_issuers, NULL);
    return ESP_OK;
}
