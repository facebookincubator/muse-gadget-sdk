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
 * components/muse_server_trust on the host, against ESP-IDF's own Mbed TLS:
 * the pinned check verifies the chains Muse's servers serve, refuses one that
 * ends at another public root, a chain whose signature was changed and a root
 * forged with a pinned root's name, and attaching it leaves a connection
 * nothing else to trust. test_muse_server_trust.py builds and runs it.
 *
 *     server_trust_harness vm_host_chain.pem api_host_chain.pem other_root_chain.pem other_root.pem forged_leaf.pem forged_root.pem
 */
#define MBEDTLS_ALLOW_PRIVATE_ACCESS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The pinned check itself, so its trusted-CA callback can be called here. */
#include "muse_server_trust_pinned.c"

static int s_failures;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            s_failures++;                                                      \
        }                                                                      \
    } while (0)

esp_err_t esp_crt_bundle_attach(void *conf) {
    (void)conf;
    return ESP_OK;
}

/* The device doesn't check validity dates (CONFIG_MBEDTLS_HAVE_TIME_DATE is
 * off), so neither do these checks: the captured chains outlive their leaves. */
static int ignore_dates(void *ctx, mbedtls_x509_crt *crt, int depth, uint32_t *flags) {
    (void)ctx;
    (void)crt;
    (void)depth;
    *flags &= ~(uint32_t)(MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE);
    return 0;
}

/* As a connection the pinned check is attached to verifies: its trusted-CA
 * callback, the default profile, and its verify callback. */
static int pinned_verify_callback(void *ctx, mbedtls_x509_crt *crt, int depth, uint32_t *flags) {
    pinned_root_hash_allowance(ctx, crt, depth, flags);
    return ignore_dates(ctx, crt, depth, flags);
}

static int verify_pinned(mbedtls_x509_crt *chain, const char *cn, uint32_t *flags) {
    *flags = 0;
    return mbedtls_x509_crt_verify_with_ca_cb(chain, pinned_issuers, NULL,
                                              &mbedtls_x509_crt_profile_default, cn, flags,
                                              pinned_verify_callback, NULL);
}

static int verify_with_root(mbedtls_x509_crt *chain, mbedtls_x509_crt *root, const char *cn,
                            uint32_t *flags) {
    *flags = 0;
    return mbedtls_x509_crt_verify(chain, root, NULL, cn, flags, ignore_dates, NULL);
}

static void load(mbedtls_x509_crt *crt, const char *path) {
    mbedtls_x509_crt_init(crt);
    int ret = mbedtls_x509_crt_parse_file(crt, path);
    if (ret != 0) {
        fprintf(stderr, "can't parse %s: -0x%04x\n", path, (unsigned)-ret);
        exit(2);
    }
}

static const muse_pinned_root_t *root_named(const char *cn) {
    for (size_t i = 0; i < muse_pinned_root_count; i++) {
        mbedtls_x509_crt crt;
        mbedtls_x509_crt_init(&crt);
        const muse_pinned_root_t *root = &muse_pinned_roots[i];
        bool match = false;
        if (mbedtls_x509_crt_parse_der_nocopy(&crt, root->der, root->der_len) == 0) {
            char name[256];
            mbedtls_x509_dn_gets(name, sizeof(name), &crt.subject);
            match = strstr(name, cn) != NULL;
        }
        mbedtls_x509_crt_free(&crt);
        if (match) return root;
    }
    return NULL;
}

/* Every pinned root: parses in place, is named where the table says, is a
 * self-signed CA, and passes the pinned check on its own, as when a server
 * sends it with its chain (three sign themselves with SHA-1). */
static void check_table(void) {
    CHECK(muse_pinned_root_count == 17);
    for (size_t i = 0; i < muse_pinned_root_count; i++) {
        const muse_pinned_root_t *root = &muse_pinned_roots[i];
        mbedtls_x509_crt crt;
        mbedtls_x509_crt_init(&crt);
        CHECK(mbedtls_x509_crt_parse_der_nocopy(&crt, root->der, root->der_len) == 0);
        CHECK(crt.raw.p == root->der);   /* in place: nothing copied to RAM */
        CHECK(crt.subject_raw.p == root->der + root->subject_off);
        CHECK(crt.subject_raw.len == root->subject_len);
        CHECK(crt.issuer_raw.len == crt.subject_raw.len
              && memcmp(crt.issuer_raw.p, crt.subject_raw.p, crt.subject_raw.len) == 0);
        CHECK(crt.ca_istrue);
        uint32_t flags;
        CHECK(verify_pinned(&crt, NULL, &flags) == 0 && flags == 0);
        mbedtls_x509_crt_free(&crt);
    }
}

static void check_muse_servers(const char *vm_host_chain, const char *api_host_chain) {
    mbedtls_x509_crt chain;
    uint32_t flags;
    load(&chain, vm_host_chain);
    CHECK(verify_pinned(&chain, "hatch.metaaivm.com", &flags) == 0 && flags == 0);
    /* The right roots, the wrong name: still refused. */
    CHECK(verify_pinned(&chain, "example.com", &flags) != 0
          && (flags & MBEDTLS_X509_BADCERT_CN_MISMATCH));
    mbedtls_x509_crt_free(&chain);

    load(&chain, api_host_chain);
    CHECK(verify_pinned(&chain, "api.muse.ai", &flags) == 0 && flags == 0);
    mbedtls_x509_crt_free(&chain);
}

/* A good chain to a public root that isn't pinned (Amazon's): refused, though
 * it verifies against its own root. */
static void check_other_root(const char *other_chain, const char *other_root) {
    mbedtls_x509_crt chain, root;
    uint32_t flags;
    load(&chain, other_chain);
    load(&root, other_root);
    CHECK(verify_with_root(&chain, &root, "aws.amazon.com", &flags) == 0 && flags == 0);
    CHECK(verify_pinned(&chain, "aws.amazon.com", &flags) != 0
          && (flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED));
    mbedtls_x509_crt_free(&chain);
    mbedtls_x509_crt_free(&root);
}

/* hatch.metaaivm.com's chain with one byte of its intermediate's signature
 * changed: the pinned root's key no longer verifies it. */
static void check_changed_signature(const char *vm_host_chain) {
    mbedtls_x509_crt chain, changed;
    uint32_t flags;
    load(&chain, vm_host_chain);
    CHECK(chain.next != NULL);
    mbedtls_x509_crt_init(&changed);
    CHECK(mbedtls_x509_crt_parse_der(&changed, chain.raw.p, chain.raw.len) == 0);
    unsigned char *der = malloc(chain.next->raw.len);
    memcpy(der, chain.next->raw.p, chain.next->raw.len);
    der[chain.next->raw.len - 1] ^= 0x01;   /* the signature is last */
    CHECK(mbedtls_x509_crt_parse_der(&changed, der, chain.next->raw.len) == 0);
    free(der);
    CHECK(verify_pinned(&changed, "hatch.metaaivm.com", &flags) != 0
          && (flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED));
    mbedtls_x509_crt_free(&changed);
    mbedtls_x509_crt_free(&chain);
}

/* A root made with DigiCert Global Root G2's exact name and another key, and
 * a hatch.metaaivm.com leaf it signed: the name finds the real G2, whose key
 * refuses the leaf. */
static void check_forged_root(const char *forged_leaf, const char *forged_root) {
    mbedtls_x509_crt leaf, root;
    uint32_t flags;
    load(&leaf, forged_leaf);
    load(&root, forged_root);
    const muse_pinned_root_t *g2 = root_named("DigiCert Global Root G2");
    CHECK(g2 != NULL);
    if (g2) {
        CHECK(root.subject_raw.len == g2->subject_len
              && memcmp(root.subject_raw.p, g2->der + g2->subject_off, g2->subject_len) == 0);
    }
    CHECK(verify_with_root(&leaf, &root, "hatch.metaaivm.com", &flags) == 0 && flags == 0);
    CHECK(verify_pinned(&leaf, "hatch.metaaivm.com", &flags) != 0
          && (flags & MBEDTLS_X509_BADCERT_NOT_TRUSTED));
    mbedtls_x509_crt_free(&leaf);
    mbedtls_x509_crt_free(&root);
}

/* The SHA-1 allowance is for exact copies of pinned roots only. */
static void check_hash_allowance(void) {
    const muse_pinned_root_t *old = root_named("DigiCert Global Root CA");
    CHECK(old != NULL);
    if (!old) return;
    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    CHECK(mbedtls_x509_crt_parse_der_nocopy(&crt, old->der, old->der_len) == 0);
    uint32_t flags = MBEDTLS_X509_BADCERT_BAD_MD;
    pinned_root_hash_allowance(NULL, &crt, 0, &flags);
    CHECK(flags == 0);
    mbedtls_x509_crt_free(&crt);

    unsigned char *copy = malloc(old->der_len);
    memcpy(copy, old->der, old->der_len);
    copy[old->der_len - 1] ^= 0x01;   /* no longer the pinned root */
    mbedtls_x509_crt_init(&crt);
    CHECK(mbedtls_x509_crt_parse_der(&crt, copy, old->der_len) == 0);
    free(copy);
    flags = MBEDTLS_X509_BADCERT_BAD_MD | MBEDTLS_X509_BADCERT_NOT_TRUSTED;
    pinned_root_hash_allowance(NULL, &crt, 0, &flags);
    CHECK(flags == (MBEDTLS_X509_BADCERT_BAD_MD | MBEDTLS_X509_BADCERT_NOT_TRUSTED));
    mbedtls_x509_crt_free(&crt);
}

static int someone_elses_verify(void *ctx, mbedtls_x509_crt *crt, int depth, uint32_t *flags) {
    (void)ctx;
    (void)crt;
    (void)depth;
    *flags = 0;
    return 0;
}

/* Attaching replaces whatever the configuration trusted before. */
static void check_attach(void) {
    CHECK(muse_server_trust_attach_pinned(NULL) == ESP_ERR_INVALID_ARG);
    mbedtls_x509_crt other;
    mbedtls_x509_crt_init(&other);
    mbedtls_ssl_config conf;
    mbedtls_ssl_config_init(&conf);
    mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_OPTIONAL);
    mbedtls_ssl_conf_ca_chain(&conf, &other, NULL);
    mbedtls_ssl_conf_verify(&conf, someone_elses_verify, NULL);
    CHECK(muse_server_trust_attach_pinned(&conf) == ESP_OK);
    CHECK(conf.f_ca_cb == pinned_issuers);
    CHECK(conf.ca_chain == NULL);
    CHECK(conf.f_vrfy == pinned_root_hash_allowance);
    CHECK(conf.authmode == MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_config_free(&conf);
    mbedtls_x509_crt_free(&other);
}

static void check_choice(void) {
    static const char *const pinned[] = {
        "hatch.metaaivm.com", "api.muse.ai", "hatch-api.meta.ai", "muse.ai", "META.AI",
        "Api.Muse.AI.", "a.b.metaaivm.com",
    };
    static const char *const bundle[] = {
        "evilmuse.ai", "muse.ai.example.com", "metaaivm.com.evil", "example.com",
        "192.168.1.10", "ai", "muse.ai..",
    };
    for (size_t i = 0; i < sizeof(pinned) / sizeof(pinned[0]); i++) {
        CHECK(muse_server_trust_is_pinned(pinned[i]));
        CHECK(muse_server_trust_for_host(pinned[i]) == muse_server_trust_attach_pinned);
    }
    for (size_t i = 0; i < sizeof(bundle) / sizeof(bundle[0]); i++) {
        CHECK(!muse_server_trust_is_pinned(bundle[i]));
        CHECK(muse_server_trust_for_host(bundle[i]) == esp_crt_bundle_attach);
    }
    /* Nothing to go on: the pinned check, which no other server passes. */
    CHECK(muse_server_trust_for_host(NULL) == muse_server_trust_attach_pinned);
    CHECK(muse_server_trust_for_host("") == muse_server_trust_attach_pinned);
    CHECK(!muse_server_trust_is_pinned(NULL));

    static const char *const pinned_urls[] = {
        "https://api.muse.ai/fetch_vms", "https://hatch-api.meta.ai", "https://api.muse.ai:443/x",
        "wss://hatch.metaaivm.com/v1/noise?vm_id=1", "https://user:pw@api.muse.ai/x",
        "https://api.muse.ai?q=1", "https://api.muse.ai#f",
        "api.muse.ai/fetch_vms", "https:///path", "", NULL,
    };
    static const char *const bundle_urls[] = {
        "https://example.com/x", "https://api.muse.ai@example.com/", "https://example.com:8443",
        "https://[::1]:8443/x", "https://example.com/api.muse.ai", "https://example.com?api.muse.ai",
    };
    for (size_t i = 0; i < sizeof(pinned_urls) / sizeof(pinned_urls[0]); i++) {
        if (muse_server_trust_for_url(pinned_urls[i]) != muse_server_trust_attach_pinned) {
            fprintf(stderr, "not pinned: %s\n", pinned_urls[i] ? pinned_urls[i] : "(null)");
            s_failures++;
        }
    }
    for (size_t i = 0; i < sizeof(bundle_urls) / sizeof(bundle_urls[0]); i++) {
        if (muse_server_trust_for_url(bundle_urls[i]) != esp_crt_bundle_attach) {
            fprintf(stderr, "pinned: %s\n", bundle_urls[i]);
            s_failures++;
        }
    }
    char long_url[400] = "https://";
    memset(long_url + 8, 'a', 300);
    strcpy(long_url + 308, ".example.com/");
    CHECK(muse_server_trust_for_url(long_url) == muse_server_trust_attach_pinned);
}

int main(int argc, char **argv) {
    if (argc != 7) {
        fprintf(stderr, "usage: %s vm_host_chain.pem api_host_chain.pem other_root_chain.pem other_root.pem forged_leaf.pem forged_root.pem\n",
                argv[0]);
        return 2;
    }
    if (psa_crypto_init() != PSA_SUCCESS) {
        fprintf(stderr, "psa_crypto_init failed\n");
        return 2;
    }
    check_table();
    check_muse_servers(argv[1], argv[2]);
    check_other_root(argv[3], argv[4]);
    check_changed_signature(argv[1]);
    check_forged_root(argv[5], argv[6]);
    check_hash_allowance();
    check_attach();
    check_choice();
    mbedtls_psa_crypto_free();
    if (s_failures) {
        fprintf(stderr, "%d check(s) failed\n", s_failures);
        return 1;
    }
    puts("ok");
    return 0;
}
