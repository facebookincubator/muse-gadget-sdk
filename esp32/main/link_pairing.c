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

#include "link_pairing.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include "mbedtls/base64.h"
#include "mbedtls/bignum.h"
#include "mbedtls/ecp.h"
#include "mbedtls/md.h"
#include "mbedtls/private/gcm.h"
#include "mbedtls/platform_util.h"

#include "psa/crypto.h"
#include "psa_crypto_driver_esp_ecdsa.h"
#include "psa_crypto_driver_esp_ecdsa_contexts.h"

#include "esp_efuse.h"
#include "esp_log.h"
#include "secure_random.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#if CONFIG_SPIRAM
#include "esp_heap_caps.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "mlkem1024_encaps.h"
#include "pairing_signer_policy.h"
#include "pairing_transcript.h"
#include "token_fp.h"

static const char *TAG = "link.pairing";

// Pairing's transient buffers (base64, the AES-GCM records: up to ~3 KB each,
// under the always-internal threshold) go to PSRAM where there is some, so
// they don't compete with setup's tasks for internal RAM. Freed with free();
// zeroized by their callers as before.
static void *lp_malloc(size_t n) {
#if CONFIG_SPIRAM
    void *p = heap_caps_malloc(n ? n : 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) return p;
#endif
    return malloc(n);
}

static void *lp_calloc(size_t n) {
    void *p = lp_malloc(n);
    if (p) memset(p, 0, n);
    return p;
}

#define PAIRING_RECORD_LABEL "hatch-link ble setup v1"
#define PAIRING_TIMEOUT_US (120LL * 1000000LL)
#define PAIRING_PROVISIONING_TIMEOUT_US (120LL * 1000000LL)
#define PAIRING_CLIENT_FINISHED_TIMEOUT_US (60LL * 1000000LL)
#define PAIRING_CONFIRM_TIMEOUT_US (PAIRING_CONFIRM_TIMEOUT_SECONDS * 1000000LL)
// What app.c sends when a setup runs out of time (link_pairing_encrypt_status()
// keeps a sealed copy past the deadline: seal_timeout_status_locked()).
#define PAIRING_TIMEOUT_STATUS "pairing_confirm_timeout"
// A Muse Gadget's setup confirm (protocols/README.md, The press) is one press
// or tap while the prompt is up, a first setup and a re-setup alike: no timer
// on the prompt (it stays until the press, a dismiss, or the phone giving up).
// A press that went down before the prompt showed never reaches it (Muse's
// input drops it: muse_link_prompt_seq, an order check). Home Link keeps its
// press window.
#if CONFIG_MUSE_GADGET_BLE_AUDIO
#define CONFIRM_ONE_PRESS 1
#else
#define CONFIRM_ONE_PRESS 0
#endif

#define P384_POINT_BYTES 97
#define ECDH_BYTES 48
#define NONCE_BYTES 16
#define SHA384_BYTES 48
#define SHA256_BYTES 32
#define KEY_BYTES 32
// 1568 bytes as unpadded base64url, with the terminator.
#define KEM_B64_BYTES 2092
#define SESSION_ID_BYTES 16
#define GCM_NONCE_BYTES 12
#define GCM_TAG_BYTES 16
#define PAIRING_SIG_BYTES 64

typedef enum {
    PAIRING_IDLE = 0,
    PAIRING_WAIT_CLIENT_FINISHED,
    PAIRING_CONFIRM_REQUIRED,
    PAIRING_READY,
    PAIRING_PROVISIONING,
} pairing_state_t;

static SemaphoreHandle_t s_lock;
static pairing_state_t s_state = PAIRING_IDLE;
static uint32_t s_generation;
static uint32_t s_crypto_generation;
static uint32_t s_committed_generation;   // the session whose provisioning committed (link_pairing_session_committed())
static bool s_confirmation_armed;
static int64_t s_armed_us;   // when the prompt was armed: only a press after it confirms
static bool s_initialized;
static pairing_signer_t s_signer = PAIRING_SIGNER_UNRESOLVED;

static const char *s_node_id = "";
// Borrowed like the other identity strings: set once before BLE starts and
// pointing at static storage (the CONFIG_GADGET_SDK_TOKEN literal).
static const char *s_sdk_token;
static const char *s_device_id = "";
static const char *s_mac = "";
static const char *s_firmware_version = "";
static link_wifi_mode_t s_wifi_mode = LINK_WIFI_REQUIRED;
static bool s_mgcommands;

static mbedtls_ecp_group s_group;
static mbedtls_mpi s_device_priv;
static mbedtls_ecp_point s_device_pub_point;

static uint8_t s_mobile_pub[P384_POINT_BYTES];
static uint8_t s_device_pub[P384_POINT_BYTES];
static uint8_t s_mobile_nonce[NONCE_BYTES];
static uint8_t s_device_nonce[NONCE_BYTES];
static uint8_t s_transcript_hash[SHA384_BYTES];
static uint8_t s_session_id[SESSION_ID_BYTES];
static uint8_t s_rx_key[KEY_BYTES];
static uint8_t s_tx_key[KEY_BYTES];

static char s_mobile_pub_b64[136];
static char s_device_pub_b64[136];
static char s_mobile_nonce_b64[32];
static char s_device_nonce_b64[32];
static char s_transcript_hash_b64[72];
static char s_session_id_b64[32];
static char s_device_proof_b64[96];

static int64_t s_deadline_us;
static uint64_t s_rx_counter;
static uint64_t s_tx_counter;

// The pairing_confirm_timeout status of a session that ran out of time waiting
// for the press or for the provision, sealed under its keys as they were
// cleared, so the timeout that ends the session can still tell the phone why.
// Sent at most once, for that session only; a reset discards it.
static char *s_timeout_record;
static uint32_t s_timeout_record_session;   // s_generation it was sealed in
static uint32_t s_timeout_record_crypto;    // s_crypto_generation, for the BLE sender's check

// Set when rng_cb() refused a draw (no radio on), so the hello answers
// error_pairing_unavailable rather than blaming the phone's hello.
static bool s_rng_refused;

// mbedTLS's f_rng: the ephemeral key and the ECDH's blinding. A security draw:
// secure_random() or nothing (components/secure_random), never a weaker source.
static int rng_cb(void *ctx, unsigned char *out, size_t len) {
    (void)ctx;
    if (!secure_random(out, len)) {
        s_rng_refused = true;
        return MBEDTLS_ERR_ECP_RANDOM_FAILED;
    }
    return 0;
}

static void lock_take(void) {
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void lock_give(void) {
    if (s_lock) xSemaphoreGive(s_lock);
}

static void clear_session_locked(void) {
    mbedtls_mpi_free(&s_device_priv);
    mbedtls_ecp_point_free(&s_device_pub_point);
    mbedtls_mpi_init(&s_device_priv);
    mbedtls_ecp_point_init(&s_device_pub_point);
    mbedtls_platform_zeroize(s_mobile_pub, sizeof(s_mobile_pub));
    mbedtls_platform_zeroize(s_device_pub, sizeof(s_device_pub));
    mbedtls_platform_zeroize(s_mobile_nonce, sizeof(s_mobile_nonce));
    mbedtls_platform_zeroize(s_device_nonce, sizeof(s_device_nonce));
    mbedtls_platform_zeroize(s_transcript_hash, sizeof(s_transcript_hash));
    mbedtls_platform_zeroize(s_session_id, sizeof(s_session_id));
    mbedtls_platform_zeroize(s_rx_key, sizeof(s_rx_key));
    mbedtls_platform_zeroize(s_tx_key, sizeof(s_tx_key));
    memset(s_mobile_pub_b64, 0, sizeof(s_mobile_pub_b64));
    memset(s_device_pub_b64, 0, sizeof(s_device_pub_b64));
    memset(s_mobile_nonce_b64, 0, sizeof(s_mobile_nonce_b64));
    memset(s_device_nonce_b64, 0, sizeof(s_device_nonce_b64));
    memset(s_transcript_hash_b64, 0, sizeof(s_transcript_hash_b64));
    memset(s_session_id_b64, 0, sizeof(s_session_id_b64));
    memset(s_device_proof_b64, 0, sizeof(s_device_proof_b64));
    s_deadline_us = 0;
    s_rx_counter = 0;
    s_tx_counter = 0;
    s_state = PAIRING_IDLE;
    s_confirmation_armed = false;
    s_armed_us = 0;
}

static void advance_generation_locked(void) {
    // Zero is reserved for callers without a session token.
    if (++s_generation == 0) ++s_generation;
}

static void discard_timeout_record_locked(void) {
    cJSON_free(s_timeout_record);   /* make_envelope's text */
    s_timeout_record = NULL;
    s_timeout_record_session = 0;
    s_timeout_record_crypto = 0;
}

static void reset_locked(void) {
    advance_generation_locked();
    s_crypto_generation = s_generation;
    discard_timeout_record_locked();
    clear_session_locked();
}

uint32_t link_pairing_session_generation(void) {
    lock_take();
    uint32_t generation = s_state != PAIRING_IDLE ? s_generation : 0;
    lock_give();
    return generation;
}

bool link_pairing_session_is_current(uint32_t generation) {
    lock_take();
    bool current = generation != 0 && generation == s_generation;
    lock_give();
    return current;
}

bool link_pairing_record_session_is_current(uint32_t generation) {
    lock_take();
    bool current = generation != 0 && generation == s_crypto_generation;
    lock_give();
    return current;
}

bool link_pairing_reset_session(uint32_t generation) {
    lock_take();
    bool current = generation != 0 && generation == s_generation;
    if (current) reset_locked();
    lock_give();
    return current;
}

void link_pairing_reset(void) {
    lock_take();
    reset_locked();
    lock_give();
}

static void seal_timeout_status_locked(void);

static bool expired_locked(void) {
    if (s_state == PAIRING_IDLE || s_deadline_us == 0) return false;
    if (esp_timer_get_time() <= s_deadline_us) return false;
    ESP_LOGW(TAG, "pairing session timed out");
    // The status that tells the phone, sealed while the keys still exist.
    seal_timeout_status_locked();
    // Clear expired secrets while retaining the token so its timer can close
    // this connection. An explicit reset or another hello invalidates it.
    clear_session_locked();
    return true;
}

static bool session_keys_available_locked(void) {
    return s_state == PAIRING_WAIT_CLIENT_FINISHED
           || s_state == PAIRING_CONFIRM_REQUIRED
           || s_state == PAIRING_READY
           || s_state == PAIRING_PROVISIONING;
}

static bool session_confirmed_locked(void) {
    return s_state == PAIRING_READY || s_state == PAIRING_PROVISIONING;
}

// The manufacturer proof and the factory test sign a SHA-256 digest.
static bool sha256_bytes(const uint8_t *data, size_t len, uint8_t out[SHA256_BYTES]) {
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    return md && mbedtls_md(md, data, len, out) == 0;
}

static const mbedtls_md_info_t *sha384_info(void) {
    return mbedtls_md_info_from_type(MBEDTLS_MD_SHA384);
}

static bool sha384_bytes(const uint8_t *data, size_t len, uint8_t out[SHA384_BYTES]) {
    const mbedtls_md_info_t *md = sha384_info();
    return md && mbedtls_md(md, data, len, out) == 0;
}

static bool hmac_sha384(const uint8_t *key, size_t key_len,
                        const uint8_t *data, size_t data_len,
                        uint8_t out[SHA384_BYTES]) {
    const mbedtls_md_info_t *md = sha384_info();
    return md && mbedtls_md_hmac(md, key, key_len, data, data_len, out) == 0;
}

// HKDF-SHA384 expand step (RFC 5869), for outputs of at most one hash block.
static bool hkdf_expand(const uint8_t prk[SHA384_BYTES],
                        const uint8_t *info, size_t info_len,
                        uint8_t *out, size_t out_len) {
    uint8_t block[128 + 1];
    uint8_t okm[SHA384_BYTES];
    if (info_len > 128 || out_len > sizeof(okm)) return false;
    memcpy(block, info, info_len);
    block[info_len] = 1;
    bool ok = hmac_sha384(prk, SHA384_BYTES, block, info_len + 1, okm);
    if (ok) memcpy(out, okm, out_len);
    mbedtls_platform_zeroize(okm, sizeof(okm));
    mbedtls_platform_zeroize(block, sizeof(block));
    return ok;
}

// HKDF-SHA384 extract and expand, to one hash block.
static bool hkdf(const uint8_t *ikm, size_t ikm_len,
                 const uint8_t *salt, size_t salt_len,
                 const uint8_t *info, size_t info_len,
                 uint8_t out[SHA384_BYTES]) {
    uint8_t prk[SHA384_BYTES];
    bool ok = hmac_sha384(salt, salt_len, ikm, ikm_len, prk)
              && hkdf_expand(prk, info, info_len, out, SHA384_BYTES);
    mbedtls_platform_zeroize(prk, sizeof(prk));
    return ok;
}

static bool base64url_encode(const uint8_t *data, size_t len, char *out, size_t out_cap) {
    size_t need = 0;
    mbedtls_base64_encode(NULL, 0, &need, data, len);
    char *tmp = lp_calloc(need + 1);
    if (!tmp) return false;
    size_t olen = 0;
    int rc = mbedtls_base64_encode((uint8_t *)tmp, need + 1, &olen, data, len);
    if (rc != 0) {
        free(tmp);
        return false;
    }
    while (olen > 0 && tmp[olen - 1] == '=') olen--;
    if (olen + 1 > out_cap) {
        free(tmp);
        return false;
    }
    for (size_t i = 0; i < olen; i++) {
        out[i] = (tmp[i] == '+') ? '-' : (tmp[i] == '/') ? '_' : tmp[i];
    }
    out[olen] = '\0';
    free(tmp);
    return true;
}

static bool base64url_decode(const char *in, uint8_t *out, size_t out_cap, size_t *out_len) {
    if (!in || !out || !out_len) return false;
    size_t n = strlen(in);
    if (n == 0 || n > 4096 || (n % 4) == 1) return false;
    size_t padded = n + ((4 - (n % 4)) % 4);
    char *tmp = lp_malloc(padded + 1);
    if (!tmp) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '-') c = '+';
        else if (c == '_') c = '/';
        else if (!isalnum(c)) {
            free(tmp);
            return false;
        }
        tmp[i] = (char)c;
    }
    for (size_t i = n; i < padded; i++) tmp[i] = '=';
    tmp[padded] = '\0';
    size_t olen = 0;
    int rc = mbedtls_base64_decode(out, out_cap, &olen, (const uint8_t *)tmp, padded);
    free(tmp);
    if (rc != 0) return false;
    *out_len = olen;
    return true;
}

static bool json_string(cJSON *root, const char *key, const char **out) {
    cJSON *item = cJSON_GetObjectItem(root, key);
    if (!cJSON_IsString(item) || !item->valuestring || !*item->valuestring) {
        return false;
    }
    *out = item->valuestring;
    return true;
}

static bool parse_u64_decimal(const char *s, uint64_t *out) {
    if (!s || !*s || !out) return false;
    uint64_t value = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        uint64_t digit = (uint64_t)(*p - '0');
        if (value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    *out = value;
    return true;
}

static pairing_signer_t resolve_pairing_signer(void) {
#if !defined(CONFIG_HOMEHUB_PAIRING_EFUSE_AUTH)
    ESP_LOGI(TAG, "community pairing: no manufacturer attestation");
    return PAIRING_SIGNER_COMMUNITY;
#else
    int configured_block = CONFIG_HOMEHUB_PAIRING_ECDSA_EFUSE_BLOCK;
    if (configured_block < EFUSE_BLK_KEY0
        || configured_block >= EFUSE_BLK_KEY_MAX) {
        ESP_LOGE(TAG, "pairing eFuse block %d is outside the key-block range",
                 configured_block);
        return PAIRING_SIGNER_UNAVAILABLE;
    }

    esp_efuse_block_t block = (esp_efuse_block_t)configured_block;
    bool block_unused = esp_efuse_key_block_unused(block);
    esp_efuse_purpose_t purpose = esp_efuse_get_key_purpose(block);
    bool read_protected = esp_efuse_get_key_dis_read(block);
    bool write_protected = esp_efuse_get_key_dis_write(block);
    bool purpose_locked = esp_efuse_get_keypurpose_dis_write(block);
    pairing_signer_t signer = pairing_signer_classify(
        block_unused, purpose == ESP_EFUSE_KEY_PURPOSE_ECDSA_KEY,
        read_protected, write_protected, purpose_locked);

    if (signer == PAIRING_SIGNER_COMMUNITY) {
        ESP_LOGW(TAG, "pairing eFuse block %d is completely unused; "
                      "community pairing only", configured_block);
    } else if (signer == PAIRING_SIGNER_EFUSE) {
        ESP_LOGI(TAG, "pairing signer: protected eFuse block %d (production epoch %d)",
                 configured_block, CONFIG_HOMEHUB_PAIRING_AUTH_EPOCH);
    } else {
        ESP_LOGE(TAG, "pairing eFuse block %d is neither unused nor a fully protected "
                      "ECDSA key (purpose=%d read=%d write=%d purpose_lock=%d); "
                      "refusing community fallback",
                 configured_block, (int)purpose, read_protected, write_protected,
                 purpose_locked);
    }
    return signer;
#endif
}

static pairing_signer_t pairing_signer(void) {
    if (s_signer == PAIRING_SIGNER_UNRESOLVED) {
        s_signer = resolve_pairing_signer();
    }
    return s_signer;
}

static int pairing_auth_epoch(void) {
    switch (pairing_signer()) {
        case PAIRING_SIGNER_COMMUNITY:
            return 0;
        case PAIRING_SIGNER_EFUSE:
            return CONFIG_HOMEHUB_PAIRING_AUTH_EPOCH;
        case PAIRING_SIGNER_UNRESOLVED:
        case PAIRING_SIGNER_UNAVAILABLE:
        default:
            return 0;
    }
}

static bool pairing_is_community(void) {
    return pairing_signer() == PAIRING_SIGNER_COMMUNITY;
}

static const char *pairing_auth(void) {
    return pairing_is_community() ? PAIRING_COMMUNITY_AUTH : PAIRING_AUTH;
}

// One hello's ML-KEM-1024 exchange. It lives on the heap for the length of
// the hello: it is too large for the BLE host task's stack, and nothing in it
// is needed once pairing_ready is built.
typedef struct {
    uint8_t mobile_pub[MLKEM1024_PUBLIC_KEY_BYTES];
    uint8_t ciphertext[MLKEM1024_CIPHERTEXT_BYTES];
    uint8_t secret[MLKEM1024_SHARED_SECRET_BYTES];
    char mobile_pub_b64[KEM_B64_BYTES];
    char ciphertext_b64[KEM_B64_BYTES];
} kem_exchange_t;

static void kem_exchange_free(kem_exchange_t *kem) {
    if (!kem) return;
    mbedtls_platform_zeroize(kem, sizeof(*kem));
    free(kem);
}

// Encapsulates to the phone's ML-KEM-1024 key with 32 fresh random bytes.
// Returns NULL, or the status that refuses the hello.
static const char *kem_encapsulate(const char *mobile_kem_pub_b64, kem_exchange_t *kem) {
    size_t len = 0;
    if (!base64url_decode(mobile_kem_pub_b64, kem->mobile_pub,
                          sizeof(kem->mobile_pub), &len)
        || len != sizeof(kem->mobile_pub)) {
        return "error_pairing_invalid_hello";
    }
    // A security draw: secure_random() or nothing, as the ephemeral key's.
    uint8_t coins[MLKEM1024_COINS_BYTES];
    if (!secure_random(coins, sizeof(coins))) return "error_pairing_unavailable";
    int rc = mlkem1024_encaps(kem->ciphertext, kem->secret, kem->mobile_pub, coins);
    mbedtls_platform_zeroize(coins, sizeof(coins));
    // The encapsulation refuses a key that fails the FIPS 203 section 7.2 check.
    if (rc == MLKEM1024_ERR_INVALID_PUBLIC_KEY) return "error_pairing_invalid_hello";
    if (rc != MLKEM1024_OK
        || !base64url_encode(kem->mobile_pub, sizeof(kem->mobile_pub),
                             kem->mobile_pub_b64, sizeof(kem->mobile_pub_b64))
        || !base64url_encode(kem->ciphertext, sizeof(kem->ciphertext),
                             kem->ciphertext_b64, sizeof(kem->ciphertext_b64))) {
        return "error_pairing_unavailable";
    }
    return NULL;
}

static char *make_transcript(const kem_exchange_t *kem) {
    const pairing_transcript_fields_t fields = {
        .device_id = s_device_id,
        .node_id = s_node_id,
        .mac = s_mac,
        .firmware_version = s_firmware_version,
        .mobile_pub = s_mobile_pub_b64,
        .device_pub = s_device_pub_b64,
        .mobile_kem_pub = kem->mobile_pub_b64,
        .kem_ciphertext = kem->ciphertext_b64,
        .mobile_nonce = s_mobile_nonce_b64,
        .device_nonce = s_device_nonce_b64,
    };
    return pairing_transcript_build(pairing_is_community(), pairing_auth_epoch(),
                                    PAIRING_POLICY_BUTTON, &fields);
}

#if defined(CONFIG_HOMEHUB_PAIRING_EFUSE_AUTH) && defined(ESP_ECDSA_DRIVER_ENABLED)
// Call only after pairing_signer() selects the fully protected eFuse state.
static bool hardware_sign_hash(const uint8_t hash[SHA256_BYTES],
                               uint8_t out_sig[PAIRING_SIG_BYTES]) {
    if (psa_crypto_init() != PSA_SUCCESS) {
        ESP_LOGE(TAG, "psa_crypto_init failed");
        return false;
    }

    esp_ecdsa_opaque_key_t opaque_key = {0};
    opaque_key.curve = ESP_ECDSA_CURVE_SECP256R1;
    opaque_key.efuse_block = (uint8_t)CONFIG_HOMEHUB_PAIRING_ECDSA_EFUSE_BLOCK;

    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH);
    psa_set_key_algorithm(&attr, PSA_ALG_DETERMINISTIC_ECDSA(PSA_ALG_SHA_256));
    psa_set_key_lifetime(&attr, PSA_KEY_LIFETIME_ESP_ECDSA_VOLATILE);

    psa_key_id_t key_id = 0;
    psa_status_t st = psa_import_key(&attr, (const uint8_t *)&opaque_key,
                                     sizeof(opaque_key), &key_id);
    if (st != PSA_SUCCESS) {
        ESP_LOGE(TAG, "eFuse ECDSA key import failed: %d", (int)st);
        return false;
    }

    // Sign twice and require byte-identical output. The fleet scalar is shared
    // across every unit, so a randomized (non-RFC-6979) nonce would risk
    // exposing it, and a successful sign alone cannot prove determinism. Two
    // identical deterministic signatures over the same hash confirm the
    // peripheral really is in deterministic mode; if they differ (or either
    // sign fails) we fail closed and never emit a proof, rather than risk the
    // shared key. Signatures are public, so a plain memcmp is fine.
    size_t sig_len = 0;
    size_t sig_len2 = 0;
    uint8_t sig2[PAIRING_SIG_BYTES];
    st = psa_sign_hash(key_id, PSA_ALG_DETERMINISTIC_ECDSA(PSA_ALG_SHA_256),
                       hash, SHA256_BYTES,
                       out_sig, PAIRING_SIG_BYTES, &sig_len);
    psa_status_t st2 = psa_sign_hash(key_id,
                                     PSA_ALG_DETERMINISTIC_ECDSA(PSA_ALG_SHA_256),
                                     hash, SHA256_BYTES,
                                     sig2, PAIRING_SIG_BYTES, &sig_len2);
    psa_destroy_key(key_id);
    bool ok = st == PSA_SUCCESS && st2 == PSA_SUCCESS
              && sig_len == PAIRING_SIG_BYTES && sig_len2 == PAIRING_SIG_BYTES
              && memcmp(out_sig, sig2, PAIRING_SIG_BYTES) == 0;
    mbedtls_platform_zeroize(sig2, sizeof(sig2));
    if (!ok) {
        ESP_LOGE(TAG, "eFuse ECDSA sign failed or non-deterministic "
                      "(st=%d st2=%d)", (int)st, (int)st2);
        mbedtls_platform_zeroize(out_sig, PAIRING_SIG_BYTES);
        return false;
    }
    return true;
}
#endif

// Only a protected manufacturer key signs a manufacturer-attested v6 transcript. Signing
// errors never select community authentication; the mode is fixed before hello.
// The proof is ECDSA-P256 over SHA-256 of the transcript; the SHA-384
// transcript hash is not what is signed.
static bool sign_transcript_ecdsa(const uint8_t transcript_sha256[SHA256_BYTES],
                                  uint8_t out_sig[PAIRING_SIG_BYTES]) {
    if (pairing_signer() != PAIRING_SIGNER_EFUSE) return false;
#if defined(CONFIG_HOMEHUB_PAIRING_EFUSE_AUTH) && defined(ESP_ECDSA_DRIVER_ENABLED)
    return hardware_sign_hash(transcript_sha256, out_sig);
#else
    (void)transcript_sha256;
    (void)out_sig;
    ESP_LOGE(TAG, "hardware ECDSA sign not enabled");
    return false;
#endif
}

const char *link_pairing_sign_factory_test(void) {
#if !defined(ESP_ECDSA_DRIVER_ENABLED)
    return "NO FUSE DRIVER";
#elif !defined(CONFIG_HOMEHUB_PAIRING_EFUSE_AUTH)
    return "NO MANUFACTURER ATTESTATION";
#else
    pairing_signer_t signer = pairing_signer();
    if (signer == PAIRING_SIGNER_COMMUNITY) {
        return "EMPTY FUSE";
    }
    if (signer != PAIRING_SIGNER_EFUSE) {
        return "INVALID FUSE";
    }

    uint8_t hash[SHA256_BYTES];
    uint8_t sig[PAIRING_SIG_BYTES];
    if (!sha256_bytes((const uint8_t *)"FACTORY-TEST", 12, hash)
        || !hardware_sign_hash(hash, sig)) {
        mbedtls_platform_zeroize(hash, sizeof(hash));
        mbedtls_platform_zeroize(sig, sizeof(sig));
        return "SIGN FAILED";
    }

    static char hex[PAIRING_SIG_BYTES * 2 + 1];
    for (size_t i = 0; i < PAIRING_SIG_BYTES; i++)
        snprintf(hex + i * 2, 3, "%02x", sig[i]);
    mbedtls_platform_zeroize(hash, sizeof(hash));
    mbedtls_platform_zeroize(sig, sizeof(sig));
    return hex;
#endif
}

static bool build_aad(uint8_t direction, uint64_t counter,
                      char *out, size_t out_cap) {
    const char *dir = direction == 0 ? "m2d" : "d2m";
    int n = snprintf(out, out_cap, "%s|%s|%s|%" PRIu64,
                     PAIRING_RECORD_LABEL, s_session_id_b64, dir, counter);
    return n > 0 && n < (int)out_cap;
}

static void build_nonce(uint8_t direction, uint64_t counter, uint8_t out[GCM_NONCE_BYTES]) {
    memset(out, 0, GCM_NONCE_BYTES);
    out[0] = direction;
    for (int i = 0; i < 8; i++) {
        out[11 - i] = (uint8_t)(counter & 0xff);
        counter >>= 8;
    }
}

static bool aes_gcm_encrypt(const uint8_t *key, const uint8_t *plain, size_t plain_len,
                            uint8_t direction, uint64_t counter,
                            uint8_t *cipher, uint8_t tag[GCM_TAG_BYTES]) {
    uint8_t nonce[GCM_NONCE_BYTES];
    char aad[128];
    build_nonce(direction, counter, nonce);
    if (!build_aad(direction, counter, aad, sizeof(aad))) return false;
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int rc = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, KEY_BYTES * 8);
    if (rc == 0) {
        rc = mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT, plain_len,
                                       nonce, sizeof(nonce),
                                       (const uint8_t *)aad, strlen(aad),
                                       plain, cipher, GCM_TAG_BYTES, tag);
    }
    mbedtls_gcm_free(&gcm);
    return rc == 0;
}

static bool aes_gcm_decrypt(const uint8_t *key, const uint8_t *cipher, size_t cipher_len,
                            const uint8_t tag[GCM_TAG_BYTES],
                            uint8_t direction, uint64_t counter,
                            uint8_t *plain) {
    uint8_t nonce[GCM_NONCE_BYTES];
    char aad[128];
    build_nonce(direction, counter, nonce);
    if (!build_aad(direction, counter, aad, sizeof(aad))) return false;
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    int rc = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, KEY_BYTES * 8);
    if (rc == 0) {
        rc = mbedtls_gcm_auth_decrypt(&gcm, cipher_len, nonce, sizeof(nonce),
                                      (const uint8_t *)aad, strlen(aad),
                                      tag, GCM_TAG_BYTES, cipher, plain);
    }
    mbedtls_gcm_free(&gcm);
    return rc == 0;
}

static char *make_envelope(const char *kind, uint64_t counter,
                           const uint8_t *cipher, size_t cipher_len,
                           const uint8_t tag[GCM_TAG_BYTES]) {
    char *cipher_b64 = lp_malloc(((cipher_len + 2) / 3) * 4 + 1);
    char tag_b64[32];
    if (!cipher_b64) return NULL;
    if (!base64url_encode(cipher, cipher_len, cipher_b64,
                          ((cipher_len + 2) / 3) * 4 + 1)
        || !base64url_encode(tag, GCM_TAG_BYTES, tag_b64, sizeof(tag_b64))) {
        free(cipher_b64);
        return NULL;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        free(cipher_b64);
        return NULL;
    }
    cJSON_AddStringToObject(root, kind, "pairing_encrypted");
    cJSON_AddStringToObject(root, "session_id", s_session_id_b64);
    char counter_str[21];
    snprintf(counter_str, sizeof(counter_str), "%" PRIu64, counter);
    cJSON_AddStringToObject(root, "counter", counter_str);
    cJSON_AddStringToObject(root, "ciphertext", cipher_b64);
    cJSON_AddStringToObject(root, "tag", tag_b64);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    free(cipher_b64);
    return json;
}

// ikm = P-384 ECDH X coordinate || ML-KEM-1024 shared secret.
// Not inlined, so that these buffers are not part of the hello handler's frame
// while the encapsulation runs: that is the deepest the BLE host task's stack
// goes.
static __attribute__((noinline)) bool derive_session_keys(
        const uint8_t kem_secret[MLKEM1024_SHARED_SECRET_BYTES]) {
    mbedtls_ecp_point peer;
    mbedtls_ecp_point shared;
    mbedtls_ecp_point_init(&peer);
    mbedtls_ecp_point_init(&shared);
    int rc = mbedtls_ecp_point_read_binary(&s_group, &peer,
                                           s_mobile_pub, sizeof(s_mobile_pub));
    if (rc == 0) rc = mbedtls_ecp_check_pubkey(&s_group, &peer);
    if (rc == 0) rc = mbedtls_ecp_mul(&s_group, &shared, &s_device_priv,
                                      &peer, rng_cb, NULL);

    uint8_t ikm[ECDH_BYTES + MLKEM1024_SHARED_SECRET_BYTES];
    if (rc == 0) {
        rc = mbedtls_mpi_write_binary(&shared.MBEDTLS_PRIVATE(X),
                                      ikm, ECDH_BYTES);
    }
    mbedtls_ecp_point_free(&peer);
    mbedtls_ecp_point_free(&shared);
    if (rc != 0) {
        mbedtls_platform_zeroize(ikm, sizeof(ikm));
        return false;
    }
    memcpy(ikm + ECDH_BYTES, kem_secret, MLKEM1024_SHARED_SECRET_BYTES);

    uint8_t salt_input[NONCE_BYTES * 2 + SHA384_BYTES];
    memcpy(salt_input, s_mobile_nonce, NONCE_BYTES);
    memcpy(salt_input + NONCE_BYTES, s_device_nonce, NONCE_BYTES);
    memcpy(salt_input + NONCE_BYTES * 2, s_transcript_hash, SHA384_BYTES);
    uint8_t salt[SHA384_BYTES];
    uint8_t session_secret[SHA384_BYTES];
    bool ok = sha384_bytes(salt_input, sizeof(salt_input), salt)
              && hkdf(ikm, sizeof(ikm), salt, sizeof(salt),
                      (const uint8_t *)PAIRING_RECORD_LABEL,
                      strlen(PAIRING_RECORD_LABEL), session_secret)
              && hkdf_expand(session_secret,
                             (const uint8_t *)"mobile->device",
                             strlen("mobile->device"), s_rx_key, KEY_BYTES)
              && hkdf_expand(session_secret,
                             (const uint8_t *)"device->mobile",
                             strlen("device->mobile"), s_tx_key, KEY_BYTES)
              && hkdf_expand(session_secret,
                             (const uint8_t *)"session id",
                             strlen("session id"), s_session_id, SESSION_ID_BYTES)
              && base64url_encode(s_session_id, SESSION_ID_BYTES,
                                  s_session_id_b64, sizeof(s_session_id_b64));

    mbedtls_platform_zeroize(ikm, sizeof(ikm));
    mbedtls_platform_zeroize(salt_input, sizeof(salt_input));
    mbedtls_platform_zeroize(salt, sizeof(salt));
    mbedtls_platform_zeroize(session_secret, sizeof(session_secret));
    return ok;
}

void link_pairing_init(const char *node_id, const char *device_id,
                       const char *mac, const char *firmware_version,
                       const char *sdk_token) {
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    lock_take();
    s_node_id = node_id ? node_id : "";
    s_device_id = device_id ? device_id : "";
    s_mac = mac ? mac : "";
    s_firmware_version = firmware_version ? firmware_version : "unknown";
    s_sdk_token = sdk_token && *sdk_token ? sdk_token : NULL;
    if (!s_initialized) {
        mbedtls_ecp_group_init(&s_group);
        mbedtls_mpi_init(&s_device_priv);
        mbedtls_ecp_point_init(&s_device_pub_point);
        if (mbedtls_ecp_group_load(&s_group, MBEDTLS_ECP_DP_SECP384R1) != 0) {
            ESP_LOGE(TAG, "P-384 group unavailable");
        }
        s_initialized = true;
    }
    (void)pairing_signer();
    reset_locked();
    lock_give();
}

void link_pairing_set_gadget(link_wifi_mode_t wifi, bool mgcommands) {
    s_wifi_mode = wifi;
    s_mgcommands = mgcommands;
}

link_wifi_mode_t link_pairing_wifi_mode(void) {
    return s_wifi_mode;
}

bool link_pairing_mgcommands(void) {
    return s_mgcommands;
}

void link_pairing_add_device_info(cJSON *root) {
    if (!root) return;
    cJSON_AddStringToObject(root, "device_id", s_device_id);
    cJSON_AddStringToObject(root, "mac", s_mac);
    cJSON_AddStringToObject(root, "model", PAIRING_MODEL);
    cJSON_AddNumberToObject(root, "pairing_protocol", PAIRING_VERSION);
    cJSON_AddStringToObject(root, "pairing_auth", pairing_auth());
    cJSON_AddNumberToObject(root, "pairing_auth_epoch",
                            pairing_auth_epoch());
    cJSON_AddStringToObject(root, "pairing_policy", PAIRING_POLICY_BUTTON);
    // The running image's version, as pairing_ready
    // and DIS Firmware Revision report it.
    cJSON_AddStringToObject(root, "firmware_version", s_firmware_version);
    // Absent means "required": firmware without gadget support sends neither.
    if (s_wifi_mode != LINK_WIFI_REQUIRED) {
        cJSON_AddStringToObject(root, "wifi",
                                s_wifi_mode == LINK_WIFI_NONE ? "none" : "optional");
    }
    if (s_mgcommands) cJSON_AddNumberToObject(root, "mgcommands", 1);
    // The Wi-Fi kinds provision_v2's "auth" takes (protocols/README.md);
    // firmware without the field sends none and ignores "auth".
    if (s_wifi_mode != LINK_WIFI_NONE) {
        static const char *const kinds[] = {
            "open",
#if CONFIG_ESP_WIFI_ENABLE_WPA3_OWE_STA
            "owe",
#endif
            "psk", "sae",
        };
        cJSON *list = cJSON_CreateArray();
        for (size_t i = 0; list && i < sizeof(kinds) / sizeof(kinds[0]); i++) {
            cJSON_AddItemToArray(list, cJSON_CreateString(kinds[i]));
        }
        if (list) cJSON_AddItemToObject(root, "wifi_auth", list);
    }
}

bool link_pairing_plaintext_setup_blocked(void) {
    return true;
}

const char *link_pairing_handle_client_hello(cJSON *root, char **response_json) {
    if (response_json) *response_json = NULL;
    const char *mobile_pub_b64 = NULL;
    const char *mobile_kem_pub_b64 = NULL;
    const char *mobile_nonce_b64 = NULL;
    const char *auth = NULL;
    const char *policy = NULL;
    cJSON *version = cJSON_GetObjectItem(root, "version");
    if (!cJSON_IsNumber(version)
        || version->valuedouble != (double)PAIRING_VERSION
        || !json_string(root, "pairing_auth", &auth)
        || strcmp(auth, pairing_auth()) != 0
        || !json_string(root, "pairing_policy", &policy)
        || strcmp(policy, PAIRING_POLICY_BUTTON) != 0
        || !json_string(root, "mobile_pub", &mobile_pub_b64)
        || !json_string(root, "mobile_kem_pub", &mobile_kem_pub_b64)
        || !json_string(root, "mobile_nonce", &mobile_nonce_b64)) {
        return "error_pairing_invalid_hello";
    }

    // Every v6 caller explicitly selects the advertised authentication mode.
    // Missing credentials or a failed proof never negotiate another mode.
    // The signer and the hello's own keys and nonce are checked before anything
    // is wiped: a hello that fails them changes nothing (a prompt that is up
    // stays its session's).
    lock_take();
    if (pairing_signer() == PAIRING_SIGNER_UNAVAILABLE) {
        lock_give();
        return "error_pairing_unavailable";
    }

    uint8_t mobile_pub[P384_POINT_BYTES], mobile_nonce[NONCE_BYTES];
    size_t len = 0;
    int rc = -1;
    if (base64url_decode(mobile_pub_b64, mobile_pub, sizeof(mobile_pub), &len)
        && len == P384_POINT_BYTES && mobile_pub[0] == 0x04
        && base64url_decode(mobile_nonce_b64, mobile_nonce, sizeof(mobile_nonce), &len)
        && len == NONCE_BYTES) {
        mbedtls_ecp_point peer;
        mbedtls_ecp_point_init(&peer);
        rc = mbedtls_ecp_point_read_binary(&s_group, &peer, mobile_pub, sizeof(mobile_pub));
        if (rc == 0) rc = mbedtls_ecp_check_pubkey(&s_group, &peer);
        mbedtls_ecp_point_free(&peer);
    }
    if (rc != 0) {
        lock_give();
        return "error_pairing_invalid_hello";
    }

    // The phone's ML-KEM key is checked by encapsulating to it, so that comes
    // before the wipe too.
    kem_exchange_t *kem = lp_calloc(sizeof(*kem));
    const char *kem_error = kem ? kem_encapsulate(mobile_kem_pub_b64, kem)
                                : "error_pairing_unavailable";
    if (kem_error) {
        kem_exchange_free(kem);
        lock_give();
        return kem_error;
    }

    reset_locked();
    memcpy(s_mobile_pub, mobile_pub, sizeof(s_mobile_pub));
    memcpy(s_mobile_nonce, mobile_nonce, sizeof(s_mobile_nonce));
    // The ephemeral key and the device nonce are security draws: without a
    // radio on (secure_random()) the hello is refused, nothing drawn.
    s_rng_refused = false;
    if (mbedtls_ecp_gen_keypair(&s_group, &s_device_priv,
                                &s_device_pub_point, rng_cb, NULL) != 0) {
        bool refused = s_rng_refused;
        kem_exchange_free(kem);
        reset_locked();
        lock_give();
        return refused ? "error_pairing_unavailable" : "error_pairing_invalid_hello";
    }

    size_t pub_len = 0;
    if (mbedtls_ecp_point_write_binary(&s_group, &s_device_pub_point,
                                       MBEDTLS_ECP_PF_UNCOMPRESSED,
                                       &pub_len, s_device_pub,
                                       sizeof(s_device_pub)) != 0
        || pub_len != P384_POINT_BYTES) {
        kem_exchange_free(kem);
        reset_locked();
        lock_give();
        return "error_pairing_invalid_hello";
    }
    if (!secure_random(s_device_nonce, sizeof(s_device_nonce))) {
        kem_exchange_free(kem);
        reset_locked();
        lock_give();
        return "error_pairing_unavailable";
    }

    if (!base64url_encode(s_mobile_pub, sizeof(s_mobile_pub),
                          s_mobile_pub_b64, sizeof(s_mobile_pub_b64))
        || !base64url_encode(s_device_pub, sizeof(s_device_pub),
                             s_device_pub_b64, sizeof(s_device_pub_b64))
        || !base64url_encode(s_mobile_nonce, sizeof(s_mobile_nonce),
                             s_mobile_nonce_b64, sizeof(s_mobile_nonce_b64))
        || !base64url_encode(s_device_nonce, sizeof(s_device_nonce),
                             s_device_nonce_b64, sizeof(s_device_nonce_b64))) {
        kem_exchange_free(kem);
        reset_locked();
        lock_give();
        return "error_pairing_invalid_hello";
    }

    char *transcript = make_transcript(kem);
    uint8_t transcript_sha256[SHA256_BYTES] = {0};
    uint8_t device_sig[PAIRING_SIG_BYTES];
    if (!transcript
        || !sha384_bytes((const uint8_t *)transcript, strlen(transcript),
                         s_transcript_hash)
        || (!pairing_is_community()
            && !sha256_bytes((const uint8_t *)transcript, strlen(transcript),
                             transcript_sha256))
        || !base64url_encode(s_transcript_hash, sizeof(s_transcript_hash),
                             s_transcript_hash_b64, sizeof(s_transcript_hash_b64))
        || !derive_session_keys(kem->secret)) {
        free(transcript);
        kem_exchange_free(kem);
        mbedtls_platform_zeroize(device_sig, sizeof(device_sig));
        bool refused = s_rng_refused;   // the ECDH's blinding draw (rng_cb)
        reset_locked();
        lock_give();
        return refused ? "error_pairing_unavailable" : "error_pairing_invalid_hello";
    }
    free(transcript);

    if (!pairing_is_community()
        && (!sign_transcript_ecdsa(transcript_sha256, device_sig)
            || !base64url_encode(device_sig, sizeof(device_sig),
                                 s_device_proof_b64, sizeof(s_device_proof_b64)))) {
        kem_exchange_free(kem);
        mbedtls_platform_zeroize(device_sig, sizeof(device_sig));
        reset_locked();
        lock_give();
        return "error_pairing_unavailable";
    }
    mbedtls_platform_zeroize(device_sig, sizeof(device_sig));

    cJSON *reply = cJSON_CreateObject();
    if (!reply) {
        kem_exchange_free(kem);
        reset_locked();
        lock_give();
        return "error_pairing_invalid_hello";
    }
    cJSON_AddStringToObject(reply, "type", "pairing_ready");
    cJSON_AddNumberToObject(reply, "version", PAIRING_VERSION);
    cJSON_AddStringToObject(reply, "device_id", s_device_id);
    cJSON_AddStringToObject(reply, "node_id", s_node_id);
    cJSON_AddStringToObject(reply, "mac", s_mac);
    cJSON_AddStringToObject(reply, "model", PAIRING_MODEL);
    cJSON_AddStringToObject(reply, "firmware_version", s_firmware_version);
    cJSON_AddStringToObject(reply, "pairing_auth", pairing_auth());
    cJSON_AddNumberToObject(reply, "pairing_auth_epoch",
                            pairing_auth_epoch());
    cJSON_AddStringToObject(reply, "pairing_policy", PAIRING_POLICY_BUTTON);
    cJSON_AddStringToObject(reply, "device_pub", s_device_pub_b64);
    // Freeing the exchange can make room for a reply that lacks this field.
    bool kem_added = cJSON_AddStringToObject(reply, "kem_ciphertext",
                                             kem->ciphertext_b64) != NULL;
    kem_exchange_free(kem);
    cJSON_AddStringToObject(reply, "device_nonce", s_device_nonce_b64);
    cJSON_AddStringToObject(reply, "transcript_hash", s_transcript_hash_b64);
    cJSON_AddStringToObject(reply, "session_id", s_session_id_b64);
    if (!pairing_is_community()) {
        cJSON_AddStringToObject(reply, "device_proof", s_device_proof_b64);
    }
    if (kem_added) *response_json = cJSON_PrintUnformatted(reply);
    cJSON_Delete(reply);
    if (!*response_json) {
        reset_locked();
        lock_give();
        return "error_pairing_invalid_hello";
    }
    s_deadline_us = esp_timer_get_time() + PAIRING_CLIENT_FINISHED_TIMEOUT_US;
    s_rx_counter = 0;
    s_tx_counter = 0;
    s_state = PAIRING_WAIT_CLIENT_FINISHED;
    lock_give();
    return NULL;
}

const char *link_pairing_decrypt_command(cJSON *root, char **plaintext_json) {
    if (plaintext_json) *plaintext_json = NULL;
    lock_take();
    if (expired_locked() || !session_keys_available_locked()) {
        reset_locked();
        lock_give();
        return "error_pairing_decrypt";
    }

    const char *session_id = NULL;
    const char *counter_str = NULL;
    const char *cipher_b64 = NULL;
    const char *tag_b64 = NULL;
    uint64_t counter = 0;
    if (!json_string(root, "session_id", &session_id)
        || strcmp(session_id, s_session_id_b64) != 0
        || !json_string(root, "counter", &counter_str)
        || !parse_u64_decimal(counter_str, &counter)
        || counter != s_rx_counter
        || !json_string(root, "ciphertext", &cipher_b64)
        || !json_string(root, "tag", &tag_b64)) {
        reset_locked();
        lock_give();
        return "error_pairing_decrypt";
    }

    // Sized to the message (base64url_decode takes at most 4096 characters,
    // so 3 KB): two fixed 8 KB buffers don't fit beside the UI on boards
    // without PSRAM.
    size_t cipher_cap = strlen(cipher_b64) / 4 * 3 + 3;
    uint8_t *cipher = lp_malloc(cipher_cap);
    uint8_t *plain = lp_malloc(cipher_cap + 1);
    if (!cipher || !plain) {
        ESP_LOGE(TAG, "no memory to decrypt a %u-byte command", (unsigned)cipher_cap);
    }
    uint8_t tag[GCM_TAG_BYTES];
    size_t cipher_len = 0;
    size_t tag_len = 0;
    bool ok = cipher && plain
              && base64url_decode(cipher_b64, cipher, cipher_cap, &cipher_len)
              && base64url_decode(tag_b64, tag, sizeof(tag), &tag_len)
              && tag_len == GCM_TAG_BYTES
              && aes_gcm_decrypt(s_rx_key, cipher, cipher_len, tag,
                                 0, s_rx_counter, plain);
    if (ok) {
        plain[cipher_len] = '\0';
        *plaintext_json = (char *)plain;
        plain = NULL;
        s_rx_counter++;
    } else {
        reset_locked();
    }
    free(cipher);
    if (plain) {
        // A failed tag check leaves unauthenticated plaintext behind.
        mbedtls_platform_zeroize(plain, cipher_cap + 1);
    }
    free(plain);
    lock_give();
    return ok ? NULL : "error_pairing_decrypt";
}

uint32_t link_pairing_handle_client_finished(void) {
    lock_take();
    bool ok = !expired_locked()
              && s_state == PAIRING_WAIT_CLIENT_FINISHED
              && s_rx_counter == 1;
    if (ok) {
        advance_generation_locked();
        s_state = PAIRING_CONFIRM_REQUIRED;
        s_deadline_us = CONFIRM_ONE_PRESS ? 0 : esp_timer_get_time() + PAIRING_CONFIRM_TIMEOUT_US;
    }
    uint32_t generation = ok ? s_generation : 0;
    lock_give();
    return generation;
}

bool link_pairing_confirmation_required(void) {
    lock_take();
    bool required = !expired_locked() && s_state == PAIRING_CONFIRM_REQUIRED;
    lock_give();
    return required;
}

bool link_pairing_arm_confirmation(uint32_t generation) {
    lock_take();
    bool ok = generation != 0 && generation == s_generation && !expired_locked()
              && s_state == PAIRING_CONFIRM_REQUIRED;
    if (ok) {
        s_confirmation_armed = true;
        s_armed_us = esp_timer_get_time();
        s_deadline_us = CONFIRM_ONE_PRESS ? 0 : s_armed_us + PAIRING_CONFIRM_TIMEOUT_US;
    }
    lock_give();
    return ok;
}

void link_pairing_disarm_confirmation(uint32_t generation) {
    lock_take();
    if (generation != 0 && generation == s_generation) s_confirmation_armed = false;
    lock_give();
}

uint32_t link_pairing_confirm_active_session(int64_t pressed_after_us) {
    lock_take();
    bool ok = !expired_locked() && s_state == PAIRING_CONFIRM_REQUIRED
              && s_confirmation_armed && (CONFIRM_ONE_PRESS || pressed_after_us >= s_armed_us);
    if (ok) {
        advance_generation_locked();
        s_state = PAIRING_READY;
        s_deadline_us = esp_timer_get_time() + PAIRING_TIMEOUT_US;
    }
    uint32_t generation = ok ? s_generation : 0;
    lock_give();
    return generation;
}

bool link_pairing_session_confirmed(void) {
    lock_take();
    bool confirmed = !expired_locked() && session_confirmed_locked();
    lock_give();
    return confirmed;
}

uint32_t link_pairing_mark_provisioning_active(void) {
    lock_take();
    if (!expired_locked() && s_state == PAIRING_READY) {
        advance_generation_locked();
        s_state = PAIRING_PROVISIONING;
        s_deadline_us = esp_timer_get_time() + PAIRING_PROVISIONING_TIMEOUT_US;
    }
    uint32_t generation = s_state == PAIRING_PROVISIONING ? s_generation : 0;
    lock_give();
    return generation;
}

bool link_pairing_provisioning_session_valid(uint32_t generation) {
    lock_take();
    bool valid = (generation == 0 || generation == s_generation)
                 && !expired_locked() && s_state == PAIRING_PROVISIONING;
    lock_give();
    return valid;
}

bool link_pairing_extend_provisioning_deadline(uint32_t generation) {
    lock_take();
    bool valid = (generation == 0 || generation == s_generation)
                 && !expired_locked() && s_state == PAIRING_PROVISIONING;
    if (valid) {
        s_deadline_us = esp_timer_get_time() + PAIRING_PROVISIONING_TIMEOUT_US;
    }
    lock_give();
    return valid;
}

bool link_pairing_commit_provisioning(uint32_t generation, bool (*commit)(void)) {
    lock_take();
    bool committed = generation != 0 && generation == s_generation
                     && !expired_locked() && s_state == PAIRING_PROVISIONING
                     && commit && commit();
    if (committed) s_committed_generation = generation;
    lock_give();
    return committed;
}

bool link_pairing_session_committed(uint32_t generation) {
    lock_take();
    bool committed = generation != 0 && generation == s_committed_generation;
    lock_give();
    return committed;
}

// Seals plain_json under the session's tx key at its next counter. The lock is
// held and the keys are present.
static char *seal_locked(const char *plain_json, uint32_t *record_generation) {
    size_t plain_len = strlen(plain_json);
    uint8_t *cipher = lp_malloc(plain_len);
    uint8_t tag[GCM_TAG_BYTES];
    char *envelope = NULL;
    if (cipher && aes_gcm_encrypt(s_tx_key, (const uint8_t *)plain_json,
                                  plain_len, 1, s_tx_counter, cipher, tag)) {
        envelope = make_envelope("type", s_tx_counter, cipher, plain_len, tag);
        if (envelope) {
            s_tx_counter++;
            if (record_generation) *record_generation = s_crypto_generation;
        }
    }
    free(cipher);
    return envelope;
}

static char *encrypt_json_for_session(const char *plain_json, uint32_t generation,
                                      uint32_t *record_generation) {
    if (record_generation) *record_generation = 0;
    if (!plain_json) return NULL;
    lock_take();
    if ((generation != 0 && generation != s_generation)
        || expired_locked() || !session_keys_available_locked()) {
        lock_give();
        return NULL;
    }
    char *envelope = seal_locked(plain_json, record_generation);
    lock_give();
    return envelope;
}

char *link_pairing_encrypt_json(const char *plain_json, uint32_t generation,
                                uint32_t *record_generation) {
    return encrypt_json_for_session(plain_json, generation, record_generation);
}

// Apps read only type and status, so versions that predate sdk_token or reason
// ignore them. reason: why (wifi_failed's), or NULL / "" for none.
static char *status_plain_json(const char *status, const char *reason) {
    cJSON *plain = cJSON_CreateObject();
    if (!plain) return NULL;
    cJSON_AddStringToObject(plain, "type", "status");
    cJSON_AddStringToObject(plain, "status", status);
    // Out of memory for it: the status alone still tells the app.
    if (reason && *reason) cJSON_AddStringToObject(plain, "reason", reason);
    if (s_sdk_token && strcmp(status, "pairing_confirmed") == 0
        && !cJSON_AddStringToObject(plain, "sdk_token", s_sdk_token)) {
        cJSON_Delete(plain);
        return NULL;
    }
    if (s_sdk_token && strcmp(status, "pairing_confirmed") == 0) {
        char fp[TOKEN_FP_TEXT_LEN];
        ESP_LOGI(TAG, "pairing_confirmed carries the SDK token (%s)", token_fp_text(s_sdk_token, fp));
    }
    char *plain_json = cJSON_PrintUnformatted(plain);
    cJSON_Delete(plain);
    return plain_json;
}

// Called by expired_locked() before it clears the keys. Every wait app.c ends
// with pairing_confirm_timeout gets one: the press (a Home Link build's window;
// a gadget's prompt has no timer), the confirmed session's wait for
// provision_v2, and after a failed Wi-Fi join the wait for a retry. A
// handshake that never finished has nothing to tell. In the other expiries of
// a confirmed session the record goes unused, and the next reset drops it.
static void seal_timeout_status_locked(void) {
    discard_timeout_record_locked();
    if (s_state != PAIRING_CONFIRM_REQUIRED && !session_confirmed_locked()) return;
    char *plain_json = status_plain_json(PAIRING_TIMEOUT_STATUS, NULL);
    if (!plain_json) return;
    uint32_t crypto_generation = 0;
    s_timeout_record = seal_locked(plain_json, &crypto_generation);
    cJSON_free(plain_json);
    if (s_timeout_record) {
        s_timeout_record_session = s_generation;
        s_timeout_record_crypto = crypto_generation;
    }
}

// The sealed timeout status, handed over once, for the session it ends. The
// caller has just tried to encrypt, which saw the expiry (and sealed it) if the
// deadline had passed. Only reset_locked() moves the generation on once the
// session is idle, and it drops the record.
static char *take_timeout_record(uint32_t generation, uint32_t *record_generation) {
    lock_take();
    char *record = NULL;
    if (s_timeout_record && generation != 0 && generation == s_timeout_record_session) {
        record = s_timeout_record;
        if (record_generation) *record_generation = s_timeout_record_crypto;
        s_timeout_record = NULL;
        discard_timeout_record_locked();
    }
    lock_give();
    return record;
}

char *link_pairing_encrypt_status(const char *status, const char *reason, uint32_t generation,
                                  uint32_t *record_generation) {
    if (record_generation) *record_generation = 0;
    if (!status) return NULL;
    char *plain_json = status_plain_json(status, reason);
    if (!plain_json) return NULL;

    char *envelope = encrypt_json_for_session(plain_json, generation, record_generation);
    cJSON_free(plain_json);
    // The session ran out of time and its keys are gone: its timeout status
    // was sealed as they went.
    if (!envelope && (!reason || !*reason) && strcmp(status, PAIRING_TIMEOUT_STATUS) == 0) {
        envelope = take_timeout_record(generation, record_generation);
    }
    return envelope;
}
