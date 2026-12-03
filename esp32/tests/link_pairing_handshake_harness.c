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

// Compile the actual firmware source with real host Mbed TLS, mlkem-native and
// cJSON. Only board/time/locking and the opaque hardware key handle are
// replaced; the known-answer vectors also script the device's random bytes.
// argv[1] is tests/vectors/link_pairing_v6.json.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include "psa/crypto.h"
#include "esp_random.h"
#include "mlkem1024_encaps.h"
#define CONFIG_HOMEHUB_PAIRING_AUTH_EPOCH 1
#if TEST_PAIRING_EFUSE_AUTH
#define CONFIG_HOMEHUB_PAIRING_EFUSE_AUTH 1
#define CONFIG_HOMEHUB_PAIRING_ECDSA_EFUSE_BLOCK 6
#endif
int test_fuse_state, test_efuse_reads;
int64_t test_now = 1;
const unsigned char *test_random_script[TEST_RANDOM_SCRIPT_MAX];
size_t test_random_script_len[TEST_RANDOM_SCRIPT_MAX];
int test_random_script_used, test_random_script_count;
static int test_fail_import, test_fail_sign, test_nondeterministic;
static int test_imports, test_signs;
static psa_status_t test_import_key(const psa_key_attributes_t *, const uint8_t *, size_t, psa_key_id_t *);
static psa_status_t test_sign_hash(psa_key_id_t, psa_algorithm_t, const uint8_t *, size_t, uint8_t *, size_t, size_t *);
// Nonzero: the encapsulation reports this error instead of running.
static int test_kem_error;
static int test_mlkem1024_encaps(uint8_t *ct, uint8_t *secret, const uint8_t *pk, const uint8_t *coins) {
    return test_kem_error ? test_kem_error : mlkem1024_encaps(ct, secret, pk, coins);
}
// Nonzero: allocations of exactly this many bytes fail.
static size_t test_fail_malloc;
static void *test_malloc(size_t size) {
    return test_fail_malloc && size == test_fail_malloc ? NULL : malloc(size);
}
#define psa_import_key test_import_key
#define psa_sign_hash test_sign_hash
#define mlkem1024_encaps test_mlkem1024_encaps
#define malloc test_malloc
#include "link_pairing.c"
#undef psa_import_key
#undef psa_sign_hash
#undef mlkem1024_encaps
#undef malloc

// secure_random() (components/secure_random, compiled in): the BT controller
// "enabled" unless a test turns it off, after test_bt_on_left more queries.
#include "esp_bt.h"
#include "esp_random.h"   // the phone side's nonce in hello()
int test_rng_draws;
static int test_bt_on_left = -1;   // -1: on for good; 0: off; N: N more queries on
esp_bt_controller_status_t esp_bt_controller_get_status(void) {
    if (test_bt_on_left < 0) return ESP_BT_CONTROLLER_STATUS_ENABLED;
    if (test_bt_on_left == 0) return ESP_BT_CONTROLLER_STATUS_INITED;
    test_bt_on_left--;
    return ESP_BT_CONTROLLER_STATUS_ENABLED;
}

#define TEST_POLICY PAIRING_POLICY_BUTTON

static psa_status_t test_import_key(const psa_key_attributes_t *a, const uint8_t *data, size_t n, psa_key_id_t *id) {
    (void)a; (void)data; (void)n;
    test_imports++;
    if (test_fail_import) return PSA_ERROR_GENERIC_ERROR;
    // A throwaway local scalar substitutes ONLY for the inaccessible eFuse key:
    // 3, the fixtures' test manufacturer key.
    uint8_t private_key[32] = {0}; private_key[31] = 3;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH);
    psa_set_key_algorithm(&attr, PSA_ALG_DETERMINISTIC_ECDSA(PSA_ALG_SHA_256));
    return psa_import_key(&attr, private_key, sizeof(private_key), id);
}
static psa_status_t test_sign_hash(psa_key_id_t id, psa_algorithm_t alg, const uint8_t *hash, size_t hash_len, uint8_t *sig, size_t size, size_t *length) {
    test_signs++;
    if (test_fail_sign) return PSA_ERROR_GENERIC_ERROR;
    psa_status_t rc = psa_sign_hash(id, alg, hash, hash_len, sig, size, length);
    if (rc == PSA_SUCCESS && test_nondeterministic && (test_signs % 2) == 0) sig[0] ^= 1;
    return rc;
}
static cJSON *test_fixtures;
static const cJSON *vector(const char *name) {
    const cJSON *v;
    cJSON_ArrayForEach(v, cJSON_GetObjectItem(test_fixtures, "vectors")) {
        if (strcmp(cJSON_GetObjectItem(v, "name")->valuestring, name) == 0) return v;
    }
    assert(!"vector not found");
    return NULL;
}
static const char *str(const cJSON *object, const char *key) {
    const cJSON *item = cJSON_GetObjectItem(object, key);
    assert(cJSON_IsString(item));
    return item->valuestring;
}
static void unhex(const char *hex, uint8_t *out, size_t len) {
    assert(strlen(hex) == len * 2);
    for (size_t i = 0; i < len; i++) {
        unsigned byte;
        assert(sscanf(hex + i * 2, "%2x", &byte) == 1);
        out[i] = (uint8_t)byte;
    }
}
static void reboot_as(int fuse_state, const char *node_id, const char *device_id,
                      const char *mac, const char *firmware_version) {
    test_fuse_state = fuse_state;
    test_efuse_reads = test_imports = test_signs = 0;
    test_fail_import = test_fail_sign = test_nondeterministic = 0;
    test_kem_error = 0; test_fail_malloc = 0;
    test_random_script_used = test_random_script_count = 0;
    test_now = 1;
    s_signer = PAIRING_SIGNER_UNRESOLVED;
    link_pairing_init(node_id, device_id, mac, firmware_version, NULL);
}
static void reboot(int fuse_state) {
    reboot_as(fuse_state, "node-test", "device-test", "00:11:22:33:44:55", "0.2.1");
}
static cJSON *hello(double version, const char *auth) {
    // A valid public point generated independently of the responder key.
    mbedtls_mpi mobile_priv;
    mbedtls_ecp_point mobile_pub;
    mbedtls_mpi_init(&mobile_priv);
    mbedtls_ecp_point_init(&mobile_pub);
    assert(mbedtls_ecp_gen_keypair(&s_group, &mobile_priv, &mobile_pub, rng_cb, NULL) == 0);
    uint8_t pub[P384_POINT_BYTES], nonce[16]; size_t n;
    assert(mbedtls_ecp_point_write_binary(&s_group, &mobile_pub, MBEDTLS_ECP_PF_UNCOMPRESSED, &n, pub, sizeof(pub)) == 0);
    char pub_b64[136], nonce_b64[32];
    esp_fill_random(nonce, sizeof(nonce));
    assert(base64url_encode(pub, sizeof(pub), pub_b64, sizeof(pub_b64)));
    assert(base64url_encode(nonce, sizeof(nonce), nonce_b64, sizeof(nonce_b64)));
    mbedtls_mpi_free(&mobile_priv); mbedtls_ecp_point_free(&mobile_pub);
    cJSON *j=cJSON_CreateObject();
    cJSON_AddNumberToObject(j,"version",version);
    cJSON_AddStringToObject(j,"mobile_pub",pub_b64);
    // The fixtures' ML-KEM-1024 key: the firmware's mlkem-native only encapsulates.
    cJSON_AddStringToObject(j,"mobile_kem_pub",str(vector("community_v6"),"mobile_kem_pub"));
    cJSON_AddStringToObject(j,"mobile_nonce",nonce_b64);
    if(auth)cJSON_AddStringToObject(j,"pairing_auth",auth);
    cJSON_AddStringToObject(j,"pairing_policy",TEST_POLICY);
    return j;
}
static void reject(cJSON *j, const char *want) {
    char *reply=(char *)1;
    const char *err=link_pairing_handle_client_hello(j,&reply);
    assert(err && strcmp(err,want)==0 && !reply);
    assert(!link_pairing_session_confirmed());
    cJSON_Delete(j);
}
static void reject_auth_selection(bool community) {
    const char *auth = community ? PAIRING_COMMUNITY_AUTH : PAIRING_AUTH;
    reject(hello(6, NULL), "error_pairing_invalid_hello");
    reject(hello(6, ""), "error_pairing_invalid_hello");
    reject(hello(6, "unrecognized_auth"), "error_pairing_invalid_hello");
    reject(hello(6, community ? PAIRING_AUTH : PAIRING_COMMUNITY_AUTH),
           "error_pairing_invalid_hello");
    const char *wrong_types[] = {"null", "true", "6", "[]", "{}"};
    for (size_t i = 0; i < sizeof(wrong_types) / sizeof(wrong_types[0]); i++) {
        cJSON *j = hello(6, auth);
        cJSON_ReplaceItemInObject(j, "pairing_auth", cJSON_Parse(wrong_types[i]));
        reject(j, "error_pairing_invalid_hello");
        j = hello(6, auth);
        cJSON_ReplaceItemInObject(j, "pairing_policy", cJSON_Parse(wrong_types[i]));
        reject(j, "error_pairing_invalid_hello");
    }
    cJSON *missing_policy = hello(6, auth);
    cJSON_DeleteItemFromObject(missing_policy, "pairing_policy");
    reject(missing_policy, "error_pairing_invalid_hello");
    const char *bad_policies[] = {"", "unknown_policy",
        PAIRING_POLICY_APP};
    for (size_t i = 0; i < sizeof(bad_policies) / sizeof(bad_policies[0]); i++) {
        cJSON *j = hello(6, auth);
        cJSON_ReplaceItemInObject(j, "pairing_policy", cJSON_CreateString(bad_policies[i]));
        reject(j, "error_pairing_invalid_hello");
    }
    reject(hello(4, auth), "error_pairing_invalid_hello");
    reject(hello(5, auth), "error_pairing_invalid_hello");
    reject(hello(6.1, auth), "error_pairing_invalid_hello");
    cJSON *j = hello(6, auth);
    cJSON_ReplaceItemInObject(j, "version", cJSON_CreateString("6"));
    reject(j, "error_pairing_invalid_hello");
    assert(test_imports == 0 && test_signs == 0 && s_state == PAIRING_IDLE);
}
static void check_device_info(bool community, int epoch) {
    cJSON *info = cJSON_CreateObject();
    link_pairing_add_device_info(info);
    assert(cJSON_GetObjectItem(info, "pairing_protocol")->valueint == 6);
    assert(cJSON_GetObjectItem(info, "pairing_transcript_version") == NULL);
    assert(cJSON_GetObjectItem(info, "pairing_required") == NULL);
    assert(cJSON_GetObjectItem(info, "cipher_suites") == NULL);
    assert(cJSON_GetObjectItem(info, "confirm_timeout_seconds") == NULL);
    {
        assert(strcmp(cJSON_GetObjectItem(info, "pairing_policy")->valuestring,
                      TEST_POLICY) == 0);
    }
    assert(cJSON_GetObjectItem(info, "pairing_auth_epoch")->valueint == epoch);
    assert(strcmp(cJSON_GetObjectItem(info, "pairing_auth")->valuestring,
                  community ? PAIRING_COMMUNITY_AUTH : PAIRING_AUTH) == 0);
    // Without gadget support both fields stay absent ("wifi" absent = required).
    assert(link_pairing_wifi_mode() != LINK_WIFI_REQUIRED
           || (cJSON_GetObjectItem(info, "wifi") == NULL
               && cJSON_GetObjectItem(info, "mgcommands") == NULL));
    cJSON_Delete(info);
}
static void check_gadget_device_info(void) {
    static const struct { link_wifi_mode_t mode; const char *wifi; } cases[] = {
        { LINK_WIFI_OPTIONAL, "optional" }, { LINK_WIFI_NONE, "none" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        link_pairing_set_gadget(cases[i].mode, true);
        assert(link_pairing_wifi_mode() == cases[i].mode && link_pairing_mgcommands());
        cJSON *info = cJSON_CreateObject();
        link_pairing_add_device_info(info);
        assert(strcmp(cJSON_GetObjectItem(info, "wifi")->valuestring, cases[i].wifi) == 0);
        assert(cJSON_GetObjectItem(info, "mgcommands")->valueint == 1);
        // The Wi-Fi kinds provision_v2's "auth" takes, where there's Wi-Fi.
        const cJSON *kinds = cJSON_GetObjectItem(info, "wifi_auth");
        if (cases[i].mode == LINK_WIFI_NONE) {
            assert(!kinds);
        } else {
            assert(cJSON_IsArray(kinds) && cJSON_GetArraySize(kinds) >= 3);
            assert(!strcmp(cJSON_GetArrayItem(kinds, 0)->valuestring, "open"));
        }
        assert(cJSON_GetObjectItem(info, "pairing_protocol")->valueint == 6);
        cJSON_Delete(info);
    }
    link_pairing_set_gadget(LINK_WIFI_REQUIRED, false);
    cJSON *info = cJSON_CreateObject();
    link_pairing_add_device_info(info);
    assert(!cJSON_GetObjectItem(info, "wifi") && !cJSON_GetObjectItem(info, "mgcommands"));
    assert(cJSON_IsArray(cJSON_GetObjectItem(info, "wifi_auth")));   // Wi-Fi required: the kinds too
    cJSON_Delete(info);
}
// What a phone does with pairing_ready: build the transcript from the hello it
// sent and the reply, and compare its SHA-384 with transcript_hash.
static char *phone_transcript(cJSON *sent, cJSON *ready) {
    const pairing_transcript_fields_t fields = {
        .device_id = str(ready, "device_id"), .node_id = str(ready, "node_id"),
        .mac = str(ready, "mac"), .firmware_version = str(ready, "firmware_version"),
        .mobile_pub = str(sent, "mobile_pub"), .device_pub = str(ready, "device_pub"),
        .mobile_kem_pub = str(sent, "mobile_kem_pub"),
        .kem_ciphertext = str(ready, "kem_ciphertext"),
        .mobile_nonce = str(sent, "mobile_nonce"), .device_nonce = str(ready, "device_nonce"),
    };
    char *transcript = pairing_transcript_build(
        strcmp(str(ready, "pairing_auth"), PAIRING_COMMUNITY_AUTH) == 0,
        cJSON_GetObjectItem(ready, "pairing_auth_epoch")->valueint,
        str(ready, "pairing_policy"), &fields);
    assert(transcript);
    uint8_t hash[SHA384_BYTES], sent_hash[SHA384_BYTES], decoded[MLKEM1024_CIPHERTEXT_BYTES];
    size_t n;
    assert(sha384_bytes((const uint8_t *)transcript, strlen(transcript), hash));
    assert(base64url_decode(str(ready, "transcript_hash"), sent_hash, sizeof(sent_hash), &n));
    assert(n == sizeof(sent_hash) && memcmp(hash, sent_hash, sizeof(hash)) == 0);
    assert(base64url_decode(str(ready, "device_pub"), decoded, sizeof(decoded), &n));
    assert(n == P384_POINT_BYTES && decoded[0] == 0x04);
    assert(base64url_decode(str(ready, "kem_ciphertext"), decoded, sizeof(decoded), &n));
    assert(n == MLKEM1024_CIPHERTEXT_BYTES);
    return transcript;
}
// The proof is ECDSA-P256 over SHA-256 of the transcript, under the test key.
static void verify_official_proof(cJSON *ready, const char *transcript) {
    uint8_t proof[PAIRING_SIG_BYTES], public_key[65], digest[SHA256_BYTES];
    size_t proof_len, public_key_len;
    assert(base64url_decode(cJSON_GetObjectItem(ready, "device_proof")->valuestring,
                           proof, sizeof(proof), &proof_len));
    assert(proof_len == sizeof(proof));
    assert(base64url_decode(str(vector("official_v6"), "auth_public_key"),
                           public_key, sizeof(public_key), &public_key_len));
    assert(public_key_len == sizeof(public_key));
    assert(sha256_bytes((const uint8_t *)transcript, strlen(transcript), digest));
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_HASH);
    psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
    psa_key_id_t key;
    assert(psa_import_key(&attr, public_key, public_key_len, &key) == PSA_SUCCESS);
    assert(psa_verify_hash(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), digest,
                          sizeof(digest), proof, sizeof(proof)) == PSA_SUCCESS);
    uint8_t altered_hash[SHA256_BYTES];
    memcpy(altered_hash, digest, sizeof(altered_hash)); altered_hash[0] ^= 1;
    assert(psa_verify_hash(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), altered_hash,
                          sizeof(altered_hash), proof, sizeof(proof)) != PSA_SUCCESS);
    // The SHA-384 transcript hash is not what is signed.
    assert(psa_verify_hash(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), s_transcript_hash,
                          SHA256_BYTES, proof, sizeof(proof)) != PSA_SUCCESS);
    assert(psa_destroy_key(key) == PSA_SUCCESS);
}
static void accept(bool community) {
    check_device_info(community, community ? 0 : 1);
    cJSON *j = hello(6, community ? PAIRING_COMMUNITY_AUTH : PAIRING_AUTH);
    char *reply = NULL;
    const char *err = link_pairing_handle_client_hello(j, &reply);
    if (err) fprintf(stderr, "unexpected hello error: %s (imports=%d signs=%d)\n", err, test_imports, test_signs);
    assert(!err && reply);
    cJSON *r = cJSON_Parse(reply); assert(r);
    assert(cJSON_GetObjectItem(r, "version")->valueint == 6);
    assert(cJSON_GetObjectItem(r, "transcript_version") == NULL);
    assert(cJSON_GetObjectItem(r, "selected_cipher_suite") == NULL);
    assert(strcmp(cJSON_GetObjectItem(r, "pairing_policy")->valuestring,
                  TEST_POLICY) == 0);
    assert(cJSON_GetObjectItem(r, "confirm_timeout_seconds") == NULL);
    assert(cJSON_GetObjectItem(r, "pairing_auth_epoch")->valueint == (community ? 0 : 1));
    assert(strcmp(cJSON_GetObjectItem(r, "pairing_auth")->valuestring,
                  community ? PAIRING_COMMUNITY_AUTH : PAIRING_AUTH) == 0);
    assert((cJSON_GetObjectItem(r, "device_proof") != NULL) == !community);
    char *transcript = phone_transcript(j, r);
    if (!community) verify_official_proof(r, transcript);
    free(transcript);
    assert(s_state == PAIRING_WAIT_CLIENT_FINISHED);
    assert(!link_pairing_session_confirmed() && !link_pairing_confirmation_required());
    assert(!link_pairing_confirm_active_session(test_now));
    link_pairing_mark_provisioning_active();
    assert(!link_pairing_provisioning_session_valid(0) && s_state == PAIRING_WAIT_CLIENT_FINISHED);
    cJSON_Delete(j); cJSON_Delete(r); free(reply);
}
// The hello's encapsulation bytes, ephemeral key, device nonce and ECDH blinding
// are security draws. With no radio on at any one of them the hello is
// refused as error_pairing_unavailable, with nothing drawn from then on and no
// session left; with the radio on throughout it's accepted as before.
static void no_radio_refuses_hello(bool community) {
    const char *auth = community ? PAIRING_COMMUNITY_AUTH : PAIRING_AUTH;
    unsigned char b[8] = {1};
    test_bt_on_left = 0;
    int before = test_rng_draws;
    assert(rng_cb(NULL, b, sizeof(b)) == MBEDTLS_ERR_ECP_RANDOM_FAILED);
    assert(test_rng_draws == before && b[0] == 0);
    test_bt_on_left = -1;
    bool refused_after_key = false;
    int accepted_from = -1;
    for (int left = 0; left < 64 && accepted_from < 0; left++) {
        cJSON *j = hello(6, auth);   // the phone's side, drawn with the radio on
        static const uint8_t zero[NONCE_BYTES];
        test_bt_on_left = left;
        int draws = test_rng_draws;
        char *reply = (char *)1;
        const char *err = link_pairing_handle_client_hello(j, &reply);
        int drawn = test_rng_draws - draws;
        test_bt_on_left = -1;
        if (err) {
            if (strcmp(err, "error_pairing_unavailable") != 0) fprintf(stderr, "no radio: %s\n", err);
            assert(strcmp(err, "error_pairing_unavailable") == 0 && !reply);
            assert(drawn == left);   // every query that passed drew once; the refused one none
            assert(s_state == PAIRING_IDLE && !link_pairing_session_confirmed());
            assert(memcmp(s_device_nonce, zero, sizeof(zero)) == 0 && s_device_pub_b64[0] == 0);
            // Refused after the encapsulation's draw and the key's first (its later draws, the nonce, the ECDH).
            if (left > 1) refused_after_key = true;
        } else {
            assert(reply && s_state == PAIRING_WAIT_CLIENT_FINISHED);
            free(reply);
            accepted_from = left;
        }
        cJSON_Delete(j);
    }
    assert(accepted_from > 2 && refused_after_key);
    printf("no radio: hello refused at each of its %d security draws\n", accepted_from);
    accept(community);   // the radio on: as before
}
static cJSON *encrypted_finished(void) {
    const char *plain="{\"action\":\"pairing_client_finished\"}";
    uint8_t cipher[128], tag[16];
    assert(aes_gcm_encrypt(s_rx_key,(const uint8_t *)plain,strlen(plain),0,0,cipher,tag));
    char *envelope=make_envelope("action",0,cipher,strlen(plain),tag); assert(envelope);
    cJSON *j=cJSON_Parse(envelope); free(envelope); assert(j); return j;
}
static void finished_confirm_and_replay(void) {
    assert(!link_pairing_handle_client_finished());
    cJSON *j=encrypted_finished(); char *plain=NULL;
    assert(!link_pairing_decrypt_command(j,&plain));
    assert(plain && strcmp(plain,"{\"action\":\"pairing_client_finished\"}")==0); free(plain);
    assert(link_pairing_handle_client_finished());
    assert(link_pairing_confirmation_required() && !link_pairing_session_confirmed());
    assert(!link_pairing_confirm_active_session(test_now)); // The prompt is not emitted yet.
    test_now += 1000;
    assert(link_pairing_arm_confirmation(link_pairing_session_generation()));
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // A Muse Gadget: the prompt has no timer (an hour on it's still up), and one press confirms it, whenever it
    // began.
    test_now += 3600LL * 1000000LL;
    assert(link_pairing_confirmation_required() && !link_pairing_session_confirmed());
    assert(link_pairing_confirm_active_session(0));
#else
    // A press that began before the prompt was armed doesn't confirm it.
    assert(!link_pairing_confirm_active_session(test_now - 1));
    assert(link_pairing_confirmation_required() && !link_pairing_session_confirmed());
    assert(link_pairing_confirm_active_session(test_now));
#endif
    assert(link_pairing_session_confirmed());
    // A duplicate record resets the session instead of accepting nonce reuse.
    assert(strcmp(link_pairing_decrypt_command(j,&plain),"error_pairing_decrypt")==0 && !plain);
    assert(!link_pairing_session_confirmed() && s_state==PAIRING_IDLE);
    cJSON_Delete(j);
}
static void stale_confirmation_work_cannot_affect_replacement(void) {
    accept(true);
    cJSON *finished = encrypted_finished();
    char *plain = NULL;
    assert(!link_pairing_decrypt_command(finished, &plain));
    free(plain); cJSON_Delete(finished);
    uint32_t prompt_generation = link_pairing_handle_client_finished();
    assert(prompt_generation != 0 && link_pairing_session_is_current(prompt_generation));
    assert(!link_pairing_confirm_active_session(test_now)); // Early press before the prompt.
    uint32_t record_generation = 0;
    char *status = link_pairing_encrypt_status("confirm_required", NULL, prompt_generation,
                                              &record_generation);
    assert(status); free(status);
    assert(link_pairing_arm_confirmation(prompt_generation));
    uint32_t old_generation = link_pairing_confirm_active_session(test_now);
    assert(old_generation != 0 && old_generation != prompt_generation);
    assert(!link_pairing_reset_session(prompt_generation));
    assert(!link_pairing_arm_confirmation(prompt_generation));
    assert(!link_pairing_encrypt_status("confirm_required", NULL, prompt_generation, NULL));
    assert(s_tx_counter == 1); // Rejected late prompt must not consume a nonce.
    assert(link_pairing_record_session_is_current(record_generation));
    status = link_pairing_encrypt_status("pairing_confirmed", NULL, old_generation, NULL);
    assert(status); free(status);
    assert(s_tx_counter == 2);

    // An idle timer from READY must not cancel provisioning on the same keys.
    link_pairing_mark_provisioning_active();
    assert(link_pairing_provisioning_session_valid(0));
    assert(!link_pairing_reset_session(old_generation));
    assert(!link_pairing_encrypt_status("pairing_confirm_timeout", NULL, old_generation, NULL));
    assert(link_pairing_record_session_is_current(record_generation));
    old_generation = link_pairing_session_generation();

    // A second hello on the same connection invalidates all deferred old work.
    accept(true);
    uint32_t current_generation = link_pairing_session_generation();
    assert(current_generation != 0 && current_generation != old_generation);
    assert(!link_pairing_session_is_current(old_generation));
    assert(!link_pairing_record_session_is_current(record_generation));
    assert(!link_pairing_encrypt_status("pairing_confirmed", NULL, old_generation, NULL));
    assert(s_tx_counter == 0);
    assert(!link_pairing_reset_session(old_generation));
    assert(!link_pairing_arm_confirmation(prompt_generation));
    assert(s_state == PAIRING_WAIT_CLIENT_FINISHED);

    // Explicit reset/disconnect invalidates the token before another hello.
    link_pairing_reset();
    assert(!link_pairing_session_is_current(current_generation));
    assert(!link_pairing_encrypt_status("pairing_confirmed", NULL, current_generation, NULL));
    assert(!link_pairing_reset_session(current_generation));

    // Expiry clears keys, but its own timeout can still close that connection.
    accept(true);
    current_generation = link_pairing_session_generation();
    test_now += PAIRING_CLIENT_FINISHED_TIMEOUT_US + 1;
    assert(!link_pairing_encrypt_status("pairing_confirmed", NULL, current_generation, NULL));
    assert(s_state == PAIRING_IDLE);
    assert(link_pairing_reset_session(current_generation));
    assert(!link_pairing_reset_session(current_generation));
}

// A takeover hello refused on its own key or nonce wipes nothing (the portable core's #524 finding): the session
// is as it was, armed, with its keys and token, so its error can go under those keys (ble_server.c answers it
// there, then ends the session and the link). One that fails after the wipe (a security draw refused) has ended
// that session already: its token is no longer current. A dismissed prompt takes no press.
static void reject_takeover(cJSON *j, const char *want) {
    char *reply = (char *)1;
    const char *err = link_pairing_handle_client_hello(j, &reply);
    assert(err && strcmp(err, want) == 0 && !reply);
    cJSON_Delete(j);
}
static uint32_t armed_prompt(void) {
    accept(true);
    cJSON *finished = encrypted_finished();
    char *plain = NULL;
    assert(!link_pairing_decrypt_command(finished, &plain));
    free(plain); cJSON_Delete(finished);
    uint32_t prompt = link_pairing_handle_client_finished();
    assert(prompt && link_pairing_arm_confirmation(prompt));
    return prompt;
}
static cJSON *hello_with_kem_bytes(const char *auth, size_t len);
static void bad_takeover_hello_changes_nothing(void) {
    uint32_t prompt = armed_prompt();
    uint8_t rx[KEY_BYTES];
    memcpy(rx, s_rx_key, sizeof(rx));
    uint8_t off_curve[P384_POINT_BYTES] = {4}, short_nonce[4] = {1};
    char b64[136];
    cJSON *j = hello(6, PAIRING_COMMUNITY_AUTH);
    assert(base64url_encode(off_curve, sizeof(off_curve), b64, sizeof(b64)));
    cJSON_ReplaceItemInObject(j, "mobile_pub", cJSON_CreateString(b64));
    reject_takeover(j, "error_pairing_invalid_hello");
    j = hello(6, PAIRING_COMMUNITY_AUTH);
    cJSON_ReplaceItemInObject(j, "mobile_pub", cJSON_CreateString("AAAA"));
    reject_takeover(j, "error_pairing_invalid_hello");
    j = hello(6, PAIRING_COMMUNITY_AUTH);
    assert(base64url_encode(short_nonce, sizeof(short_nonce), b64, sizeof(b64)));
    cJSON_ReplaceItemInObject(j, "mobile_nonce", cJSON_CreateString(b64));
    reject_takeover(j, "error_pairing_invalid_hello");
    // Its ML-KEM key too: the wrong length, or a coefficient out of range.
    reject_takeover(hello_with_kem_bytes(PAIRING_COMMUNITY_AUTH, MLKEM1024_PUBLIC_KEY_BYTES - 1),
                    "error_pairing_invalid_hello");
    j = hello(6, PAIRING_COMMUNITY_AUTH);
    cJSON_ReplaceItemInObject(j, "mobile_kem_pub", cJSON_CreateString(str(
        cJSON_GetObjectItem(test_fixtures, "invalid"), "mobile_kem_pub_coefficient_out_of_range")));
    reject_takeover(j, "error_pairing_invalid_hello");
    // And an encapsulation that cannot run: no memory for it, or no radio at
    // its draw, the hello's first.
    test_fail_malloc = sizeof(kem_exchange_t);
    reject_takeover(hello(6, PAIRING_COMMUNITY_AUTH), "error_pairing_unavailable");
    test_fail_malloc = 0;
    j = hello(6, PAIRING_COMMUNITY_AUTH);
    test_bt_on_left = 0;
    reject_takeover(j, "error_pairing_unavailable");
    test_bt_on_left = -1;
    assert(link_pairing_session_is_current(prompt) && link_pairing_session_generation() == prompt);
    assert(link_pairing_confirmation_required() && s_confirmation_armed && memcmp(rx, s_rx_key, sizeof(rx)) == 0);
    char *status = link_pairing_encrypt_status("error_pairing_invalid_hello", NULL, 0, NULL);
    assert(status); free(status);
    // Fails after the wipe: no radio at its next security draw, the ephemeral key's.
    j = hello(6, PAIRING_COMMUNITY_AUTH);
    test_bt_on_left = 1;
    reject_takeover(j, "error_pairing_unavailable");
    test_bt_on_left = -1;
    assert(!link_pairing_session_is_current(prompt) && link_pairing_session_generation() == 0);
    assert(!link_pairing_confirmation_required() && !link_pairing_confirm_active_session(test_now));
    // A dismissed prompt: still waiting (its status and the link's end follow), but no press confirms it.
    prompt = armed_prompt();
    link_pairing_disarm_confirmation(prompt);
    assert(link_pairing_confirmation_required() && !link_pairing_confirm_active_session(test_now));
    assert(link_pairing_reset_session(prompt));
}

// What the phone does with a record the device sealed under key: the session id it names, its counter and the
// plaintext it opens to. The session's own id is put back for the open (the AAD names it) and cleared again.
static void phone_opens(const char *envelope, const uint8_t key[KEY_BYTES], const char *session_id,
                        uint64_t counter, const char *want) {
    cJSON *j = cJSON_Parse(envelope); assert(j);
    assert(strcmp(cJSON_GetObjectItem(j, "type")->valuestring, "pairing_encrypted") == 0);
    assert(strcmp(cJSON_GetObjectItem(j, "session_id")->valuestring, session_id) == 0);
    assert(strtoull(cJSON_GetObjectItem(j, "counter")->valuestring, NULL, 10) == counter);
    uint8_t cipher[256], tag[GCM_TAG_BYTES], plain[257];
    size_t n = 0, tag_len = 0;
    assert(base64url_decode(cJSON_GetObjectItem(j, "ciphertext")->valuestring, cipher, sizeof(cipher), &n));
    assert(base64url_decode(cJSON_GetObjectItem(j, "tag")->valuestring, tag, sizeof(tag), &tag_len));
    assert(tag_len == GCM_TAG_BYTES);
    char kept[sizeof(s_session_id_b64)];
    memcpy(kept, s_session_id_b64, sizeof(kept));
    strcpy(s_session_id_b64, session_id);
    assert(aes_gcm_decrypt(key, cipher, n, tag, 1, counter, plain));
    memcpy(s_session_id_b64, kept, sizeof(kept));
    plain[n] = 0;
    assert(strcmp((const char *)plain, want) == 0);
    cJSON_Delete(j);
}

// A session that runs out of time can still say so: its keys go at the deadline, but pairing_confirm_timeout is
// sealed under them first (at the counter the phone expects) and handed to the timeout's send once, for that
// session only. A reset or a new hello drops it, and a handshake that never finished seals none.
static void timeout_status_outlives_the_keys(void) {
    static const char *timeout = "{\"type\":\"status\",\"status\":\"pairing_confirm_timeout\"}";
    uint8_t tx[KEY_BYTES];
    char session_id[sizeof(s_session_id_b64)];

    // Confirmed, then no provision_v2 within PAIRING_TIMEOUT_US (2 minutes after the press).
    uint32_t prompt = armed_prompt();
    uint32_t confirmed = link_pairing_confirm_active_session(test_now);
    assert(confirmed && confirmed != prompt);
    uint32_t record_generation = 0;
    char *status = link_pairing_encrypt_status("pairing_confirmed", NULL, confirmed, &record_generation);
    assert(status); free(status);
    memcpy(tx, s_tx_key, sizeof(tx));
    strcpy(session_id, s_session_id_b64);
    uint64_t next = s_tx_counter;
    test_now += PAIRING_TIMEOUT_US + 1;
    assert(!link_pairing_session_confirmed());   // the first look past the deadline clears the keys
    static const uint8_t zero[KEY_BYTES];
    assert(s_state == PAIRING_IDLE && memcmp(s_tx_key, zero, sizeof(zero)) == 0);
    assert(link_pairing_session_is_current(confirmed));
    assert(!link_pairing_encrypt_status("pairing_confirmed", NULL, confirmed, NULL));   // nothing else can be sealed
    assert(!link_pairing_encrypt_status("pairing_confirm_timeout", NULL, prompt, NULL));   // another session's token
    assert(!link_pairing_encrypt_status("pairing_confirm_timeout", NULL, 0, NULL));
    uint32_t timeout_record = 0;
    status = link_pairing_encrypt_status("pairing_confirm_timeout", NULL, confirmed, &timeout_record);
    assert(status && timeout_record == record_generation);
    assert(link_pairing_record_session_is_current(timeout_record));   // the BLE sender's check passes
    phone_opens(status, tx, session_id, next, timeout);
    free(status);
    assert(!link_pairing_encrypt_status("pairing_confirm_timeout", NULL, confirmed, NULL));   // once
    assert(link_pairing_reset_session(confirmed));

    // Expiry seen first by the timeout's own send (Home Link's press timer does this): sealed then, still under
    // the keys, and the BLE sender's check passes.
    prompt = armed_prompt();
    confirmed = link_pairing_confirm_active_session(test_now);
    memcpy(tx, s_tx_key, sizeof(tx));
    strcpy(session_id, s_session_id_b64);
    next = s_tx_counter;
    test_now += PAIRING_TIMEOUT_US + 1;
    timeout_record = 0;
    status = link_pairing_encrypt_status("pairing_confirm_timeout", NULL, confirmed, &timeout_record);
    assert(status && s_state == PAIRING_IDLE && link_pairing_record_session_is_current(timeout_record));
    phone_opens(status, tx, session_id, next, timeout);
    free(status);
    assert(link_pairing_reset_session(confirmed));

    // A failed Wi-Fi join keeps the session for a retry (app.c extends the provisioning deadline); no retry in
    // time ends it the same way.
    prompt = armed_prompt();
    confirmed = link_pairing_confirm_active_session(test_now);
    uint32_t provisioning = link_pairing_mark_provisioning_active();
    assert(provisioning && link_pairing_extend_provisioning_deadline(provisioning));
    memcpy(tx, s_tx_key, sizeof(tx));
    strcpy(session_id, s_session_id_b64);
    next = s_tx_counter;
    test_now += PAIRING_PROVISIONING_TIMEOUT_US + 1;
    assert(!link_pairing_provisioning_session_valid(0));   // app.c's idle timer looks here first
    timeout_record = 0;
    status = link_pairing_encrypt_status("pairing_confirm_timeout", NULL, provisioning, &timeout_record);
    assert(status && link_pairing_record_session_is_current(timeout_record));
    phone_opens(status, tx, session_id, next, timeout);
    free(status);
    assert(link_pairing_reset_session(provisioning));

    // A reset before the send drops it, and so does a new hello.
    prompt = armed_prompt();
    confirmed = link_pairing_confirm_active_session(test_now);
    test_now += PAIRING_TIMEOUT_US + 1;
    assert(!link_pairing_session_confirmed() && s_timeout_record);
    link_pairing_reset();
    assert(!s_timeout_record && !link_pairing_encrypt_status("pairing_confirm_timeout", NULL, confirmed, NULL));
    prompt = armed_prompt();
    confirmed = link_pairing_confirm_active_session(test_now);
    test_now += PAIRING_TIMEOUT_US + 1;
    assert(!link_pairing_session_confirmed() && s_timeout_record);
    accept(true);
    assert(!s_timeout_record && !link_pairing_encrypt_status("pairing_confirm_timeout", NULL, confirmed, NULL));

    // A handshake that never finished has no timeout status to send.
    uint32_t unfinished = link_pairing_session_generation();
    test_now += PAIRING_CLIENT_FINISHED_TIMEOUT_US + 1;
    assert(!link_pairing_encrypt_status("pairing_confirm_timeout", NULL, unfinished, NULL));
    assert(s_state == PAIRING_IDLE && !s_timeout_record);
    assert(link_pairing_reset_session(unfinished));

#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // A gadget's prompt has no timer: past Home Link's window it still waits, and nothing is sealed.
    prompt = armed_prompt();
    test_now += PAIRING_CONFIRM_TIMEOUT_US + 1;
    assert(link_pairing_confirmation_required() && s_state == PAIRING_CONFIRM_REQUIRED && !s_timeout_record);
    assert(link_pairing_reset_session(prompt));
#else
    // Home Link's press window: no press in time ends the same way.
    prompt = armed_prompt();
    memcpy(tx, s_tx_key, sizeof(tx));
    strcpy(session_id, s_session_id_b64);
    next = s_tx_counter;
    test_now += PAIRING_CONFIRM_TIMEOUT_US + 1;
    assert(!link_pairing_confirm_active_session(test_now) && s_state == PAIRING_IDLE);
    status = link_pairing_encrypt_status("pairing_confirm_timeout", NULL, prompt, NULL);
    assert(status);
    phone_opens(status, tx, session_id, next, timeout);
    free(status);
    assert(link_pairing_reset_session(prompt));
#endif
}

static int test_commits;
static bool test_commit_result;
static bool commit_setup_marker(void) {
    test_commits++;
    return test_commit_result;
}

static uint32_t begin_provisioning(void) {
    accept(true);
    cJSON *finished = encrypted_finished();
    char *plain = NULL;
    assert(!link_pairing_decrypt_command(finished, &plain));
    free(plain); cJSON_Delete(finished);
    uint32_t generation = link_pairing_handle_client_finished();
    assert(link_pairing_arm_confirmation(generation));
    assert(link_pairing_confirm_active_session(test_now));
    generation = link_pairing_mark_provisioning_active();
    assert(generation && link_pairing_provisioning_session_valid(generation));
    return generation;
}

static void provisioning_and_scan_work_cannot_cross_sessions(void) {
    test_commits = 0;
    test_commit_result = true;
    uint32_t old_generation = begin_provisioning();
    assert(link_pairing_extend_provisioning_deadline(old_generation));
    // Wi-Fi retries stay in the same confirmed session.
    assert(link_pairing_mark_provisioning_active() == old_generation);

    accept(true); // Replacement hello has not finished or been button-confirmed.
    int64_t deadline = s_deadline_us;
    assert(!link_pairing_provisioning_session_valid(old_generation));
    assert(!link_pairing_extend_provisioning_deadline(old_generation));
    assert(s_deadline_us == deadline);
    assert(!link_pairing_commit_provisioning(old_generation, commit_setup_marker));
    assert(!link_pairing_encrypt_json("{\"type\":\"wifi_scan_result\"}",
                                      old_generation, NULL));
    assert(test_commits == 0 && s_tx_counter == 0);

    // Reproduce the confused-state case: the new request has also reached
    // PROVISIONING while the old worker is still returning from network I/O.
    uint32_t current_generation = begin_provisioning();
    assert(current_generation != old_generation);
    assert(!link_pairing_provisioning_session_valid(old_generation));
    assert(!link_pairing_commit_provisioning(old_generation, commit_setup_marker));
    assert(!link_pairing_reset_session(old_generation));
    assert(link_pairing_provisioning_session_valid(current_generation));
    assert(!link_pairing_commit_provisioning(0, commit_setup_marker));
    assert(test_commits == 0);
    test_commit_result = false;
    assert(!link_pairing_commit_provisioning(current_generation, commit_setup_marker));
    assert(test_commits == 1);
    test_commit_result = true;
    assert(link_pairing_commit_provisioning(current_generation, commit_setup_marker));
    assert(test_commits == 2);

    test_now += PAIRING_PROVISIONING_TIMEOUT_US + 1;
    assert(!link_pairing_commit_provisioning(current_generation, commit_setup_marker));
    assert(test_commits == 2);
    link_pairing_reset();
    assert(!link_pairing_commit_provisioning(current_generation, commit_setup_marker));
    assert(test_commits == 2);
}

static void pairing_confirmed_carries_sdk_token(void) {
    static const char token[] = "mgst_AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA";
    char *plain = status_plain_json("pairing_confirmed", NULL);
    assert(plain && !strstr(plain, "sdk_token"));
    free(plain);

    link_pairing_init("node-test", "device-test", "00:11:22:33:44:55", "0.2.1", token);
    plain = status_plain_json("pairing_confirmed", NULL);
    cJSON *json = cJSON_Parse(plain);
    assert(json);
    assert(strcmp(cJSON_GetObjectItem(json, "type")->valuestring, "status") == 0);
    assert(strcmp(cJSON_GetObjectItem(json, "status")->valuestring, "pairing_confirmed") == 0);
    assert(strcmp(cJSON_GetObjectItem(json, "sdk_token")->valuestring, token) == 0);
    cJSON_Delete(json);
    free(plain);
    plain = status_plain_json("confirm_required", NULL);
    assert(plain && !strstr(plain, "sdk_token"));
    free(plain);
    plain = status_plain_json("auth_ok", NULL);
    assert(plain && !strstr(plain, "sdk_token"));
    free(plain);
    // wifi_failed's reason rides in the same record; none, no field.
    plain = status_plain_json("wifi_failed", "wrong_password");
    json = cJSON_Parse(plain);
    assert(json);
    assert(strcmp(cJSON_GetObjectItem(json, "type")->valuestring, "status") == 0);
    assert(strcmp(cJSON_GetObjectItem(json, "status")->valuestring, "wifi_failed") == 0);
    assert(strcmp(cJSON_GetObjectItem(json, "reason")->valuestring, "wrong_password") == 0);
    assert(!cJSON_GetObjectItem(json, "sdk_token"));
    cJSON_Delete(json);
    free(plain);
    plain = status_plain_json("wifi_failed", "");
    assert(plain && !strstr(plain, "reason"));
    free(plain);
    reboot(0);
}

/* What logs may say about a token: none, or its length and a SHA-256 prefix,
 * never any of its characters (token_fp.h). The Python side checks the hash. */
#define FAKE_SDK_TOKEN "mgst_FAKEfakeFAKEfake0123456789abcdefghijklmnopq"
static void token_fingerprints_show_no_characters(void) {
    char fp[TOKEN_FP_TEXT_LEN];
    assert(strcmp(token_fp_text(NULL, fp), "none") == 0);
    assert(strcmp(token_fp_text("", fp), "none") == 0);
    assert(strcmp(token_fp_text("abc", fp), "3 chars, sha256 ba7816bf") == 0);
    token_fp_text(FAKE_SDK_TOKEN, fp);
    assert(strncmp(fp, "48 chars, sha256 ", 17) == 0 && strlen(fp) == 25 && !strstr(fp, "mgst"));
    printf("FP %s\n", fp);
    unsigned len = 99;
    char hex[TOKEN_FP_HEX_LEN] = "x";
    assert(!token_fp_parts(NULL, &len, hex) && len == 0 && hex[0] == 0);
    assert(!token_fp_parts("", &len, hex) && len == 0 && hex[0] == 0);
    assert(token_fp_parts("abc", &len, hex) && len == 3 && strcmp(hex, "ba7816bf") == 0);
    assert(token_fp_parts(FAKE_SDK_TOKEN, &len, hex) && len == 48 && strstr(fp, hex));   /* what Settings shows */
}

/* The record counter. The phone's records are built here as it builds them: sealed under the session's receive key
 * at the counter the gadget expects next, then given another "counter" label, so the label alone can be wrong. */
static cJSON *record_at(uint64_t sealed_at, cJSON *label) {
    const char *plain = "{\"action\":\"pairing_client_finished\"}";
    uint8_t cipher[128], tag[16];
    assert(aes_gcm_encrypt(s_rx_key, (const uint8_t *)plain, strlen(plain), 0, sealed_at, cipher, tag));
    char *envelope = make_envelope("action", sealed_at, cipher, strlen(plain), tag);
    assert(envelope);
    cJSON *j = cJSON_Parse(envelope);
    free(envelope);
    assert(j);
    if (label) assert(cJSON_ReplaceItemInObject(j, "counter", label));
    return j;
}
static bool record_accepted(cJSON *j) {
    char *plain = (char *)1;
    const char *err = link_pairing_decrypt_command(j, &plain);
    cJSON_Delete(j);
    if (err) {
        assert(strcmp(err, "error_pairing_decrypt") == 0 && !plain);
        return false;
    }
    assert(plain);
    free(plain);
    return true;
}
/* A new session whose records up to `next` were accepted. */
static void session_expecting(uint64_t next) {
    accept(true);
    for (uint64_t i = 0; i < next; i++) assert(record_accepted(record_at(i, NULL)));
}
/* The record sealed at `next` is accepted with its own label and refused with `label`. */
static void refused_label(uint64_t next, cJSON *label) {
    char *shown = cJSON_PrintUnformatted(label);
    assert(shown);
    session_expecting(next + 1);
    session_expecting(next);
    bool accepted = record_accepted(record_at(next, label));
    if (accepted) fprintf(stderr, "counter %s accepted with %" PRIu64 " next\n", shown, next);
    free(shown);
    assert(!accepted);
}
static cJSON *text_label(const char *format, uint64_t next) {
    char digits[24], text[64];
    snprintf(digits, sizeof(digits), "%" PRIu64, next);
    snprintf(text, sizeof(text), format, digits);
    return cJSON_CreateString(text);
}
/* k * 2^64 + next in decimal (next < 4): what a wrapping parser reads as `next`. */
static cJSON *wrapped_label(const char *k_times_2_64, uint64_t next) {
    char text[32];
    snprintf(text, sizeof(text), "%s", k_times_2_64);
    text[strlen(text) - 1] += (char)next;
    return cJSON_CreateString(text);
}
static const char *const NOT_DECIMAL[] = {"", "+%s", "-%s", " %s", "%s ", "%s.0", "%se0", "0x%s"};
static const char *const PAST_UINT64[] = {"18446744073709551616", "36893488147419103232", "184467440737095516160"};

static void counter_not_decimal(void) {
    for (uint64_t next = 0; next < 2; next++) {
        refused_label(next, cJSON_CreateNumber((double)next));
        for (size_t i = 0; i < sizeof(NOT_DECIMAL) / sizeof(NOT_DECIMAL[0]); i++) {
            refused_label(next, text_label(NOT_DECIMAL[i], next));
        }
    }
}
static void counter_past_uint64(void) {
    for (uint64_t next = 0; next < 2; next++) {
        for (size_t i = 0; i < sizeof(PAST_UINT64) / sizeof(PAST_UINT64[0]); i++) {
            refused_label(next, wrapped_label(PAST_UINT64[i], next));
        }
    }
}
static void counter_not_next(void) {
    for (uint64_t next = 0; next < 3; next++) {
        if (next) refused_label(next, text_label("%s", next - 1));   // one already taken
        refused_label(next, text_label("%s", next + 1));             // one ahead
        refused_label(next, cJSON_CreateString("18446744073709551615"));
    }
}
/* A refused record ends the session: the record after it is refused too, and a session whose first record was
 * refused never counts as finished. */
static void refused_ends_session(void) {
    for (uint64_t next = 0; next < 2; next++) {
        cJSON *labels[] = {cJSON_CreateNumber((double)next), text_label("+%s", next),
                           wrapped_label(PAST_UINT64[0], next), text_label("%s", next + 1)};
        for (size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); i++) {
            char *shown = cJSON_PrintUnformatted(labels[i]);
            assert(shown);
            fprintf(stderr, "refusing counter %s with %" PRIu64 " next\n", shown, next);
            free(shown);
            session_expecting(next);
            assert(!record_accepted(record_at(next, labels[i])));
            if (next == 0) assert(!link_pairing_handle_client_finished());
            assert(!record_accepted(record_at(next + 1, NULL)));
        }
    }
}

#ifdef TEST_APP_CONFIRM_SOURCE
#include TEST_APP_CONFIRM_SOURCE   // app.c's setup confirmation timers (test_link_pairing_handshake.py)

static void fire_confirm_timer(void) {
    assert(test_timer_armed);
    if (test_now < test_timer_due + 1000) test_now = test_timer_due + 1000;   // at its time or just after, never earlier
    test_timer_armed = false;
    test_timer_cb(NULL);
}

// A confirmed session (with app.c's idle limit from the press) whose provision_v2 failed its Wi-Fi join
// (setup_fail_for_session(): wifi_failed, the session kept for a retry).
static uint32_t failed_join_session(void) {
    accept(true);
    cJSON *finished = encrypted_finished();
    char *plain = NULL;
    assert(!link_pairing_decrypt_command(finished, &plain));
    free(plain); cJSON_Delete(finished);
    uint32_t prompt = link_pairing_handle_client_finished();
    assert(prompt && link_pairing_arm_confirmation(prompt));
    uint32_t confirmed = link_pairing_confirm_active_session(test_now);
    assert(confirmed);
    uint32_t generation = advance_confirm_generation_locked();
    assert(start_confirm_timeout(CONFIRM_TO_IDLE, generation, confirmed) == pdPASS);
    test_now += 10 * 1000000LL;
    uint32_t provisioning = link_pairing_mark_provisioning_active();   // provision_v2 accepted (ble_server.c)
    assert(provisioning);
    test_now += 20 * 1000000LL;
    test_failed_join(provisioning);
    assert(test_timer_armed && test_timer_due == test_now + 120 * 1000000LL);
    test_sent = test_warned = NULL;
    test_sealed = false;
    test_disconnects = 0;
    return provisioning;
}

// After a failed Wi-Fi join, a retry accepted 3 s before the 2 minutes run out (what the bench did) runs to its end:
// the timer that fires then sends nothing and leaves the session, and the retry has 2 minutes of its own.
static void setup_retry_before_timeout(void) {
    uint32_t provisioning = failed_join_session();
    int64_t accepted = test_timer_due - 3 * 1000000LL;
    test_now = accepted;
    assert(link_pairing_mark_provisioning_active() == provisioning);   // the retry, in the same session (ble_server.c)
    assert(test_provision_starts(provisioning, NULL));                 // and its worker (app.c on_provision())
    fire_confirm_timer();
    assert(!test_sent && test_disconnects == 0 && link_pairing_provisioning_session_valid(provisioning));
    test_now = accepted + PAIRING_PROVISIONING_TIMEOUT_US - 1000000LL;
    assert(link_pairing_provisioning_session_valid(provisioning));
    test_commits = 0;
    test_commit_result = true;
    assert(link_pairing_commit_provisioning(provisioning, commit_setup_marker) && test_commits == 1);
    assert(link_pairing_reset_session(provisioning));
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // A set-up gadget's retry whose journal copy (written once it starts) runs past the failure's deadline: it
    // started before the copy, so it still has its whole window.
    provisioning = failed_join_session();
    test_now = test_timer_due - 1000;
    assert(link_pairing_mark_provisioning_active() == provisioning);
    test_set_up = true;
    test_journal_us = 2 * 1000000LL;
    assert(test_provision_starts(provisioning, NULL));
    test_set_up = false;
    test_journal_us = 0;
    assert(link_pairing_provisioning_session_valid(provisioning));
    fire_confirm_timer();
    assert(!test_sent && test_disconnects == 0 && link_pairing_provisioning_session_valid(provisioning));
    assert(link_pairing_reset_session(provisioning));
#endif
}

// A retry that starts but outlasts its own window (a slow join, then VM checks that go unanswered): the old idle
// limit passed it by, so its failure ends the session with the sealed pairing_confirm_timeout and a disconnect.
static void setup_retry_outlasts_its_window(void) {
    uint32_t provisioning = failed_join_session();
    int64_t accepted = test_timer_due - 3 * 1000000LL;
    test_now = accepted;
    assert(link_pairing_mark_provisioning_active() == provisioning);
    assert(test_provision_starts(provisioning, NULL));
    fire_confirm_timer();
    assert(!test_sent && test_disconnects == 0);
    test_now = accepted + PAIRING_PROVISIONING_TIMEOUT_US + 1000000LL;
    test_failed_join(provisioning);
    assert(test_sent && strcmp(test_sent, "pairing_confirm_timeout") == 0 && test_sealed && test_disconnects == 1);
    assert(!test_timer_armed);
}

// A retry refused before it starts (on_provision(): another operation holds the gate, or a VM key this build can't
// check) renews nothing: when the 2 minutes run out the session ends as if none had come.
static void setup_retry_refused_at_gate(void) {
    static const struct { bool busy; const char *refusal; } refused[] = {
        {true, "error_operation_in_progress"}, {false, "error_attestation_unsupported"},
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        uint32_t provisioning = failed_join_session();
        test_now = test_timer_due - 3 * 1000000LL;
        assert(link_pairing_mark_provisioning_active() == provisioning);
        device_key_binding_t attested = {.vm_kind = DEVICE_VM_KIND_ATTESTED, .vm_kind_name = "tdx"};
        test_gate_busy = refused[i].busy;
        test_attestation = false;
        assert(!test_provision_starts(provisioning, refused[i].busy ? NULL : &attested));
        test_gate_busy = false;
        assert(test_sent && strcmp(test_sent, refused[i].refusal) == 0);
        test_sent = NULL;
        fire_confirm_timer();
        assert(test_sent && strcmp(test_sent, "pairing_confirm_timeout") == 0 && test_sealed);
        assert(test_disconnects == 1);
    }
}

#if !CONFIG_MUSE_GADGET_BLE_AUDIO
// A Link whose BLE stays up after setup (CONFIG_HOMEHUB_BLE_PERSISTENT) keeps the session that set it up: another
// provision_v2 on it after the commit isn't a retry, and keeps what's left of the window (no new 2 minutes).
static void setup_duplicate_after_commit(void) {
    accept(true);
    cJSON *finished = encrypted_finished();
    char *plain = NULL;
    assert(!link_pairing_decrypt_command(finished, &plain));
    free(plain); cJSON_Delete(finished);
    uint32_t prompt = link_pairing_handle_client_finished();
    assert(prompt && link_pairing_arm_confirmation(prompt) && link_pairing_confirm_active_session(test_now));
    int64_t queued = test_now;
    uint32_t provisioning = link_pairing_mark_provisioning_active();
    assert(provisioning && test_provision_starts(provisioning, NULL));
    test_commits = 0;
    test_commit_result = true;
    assert(link_pairing_commit_provisioning(provisioning, commit_setup_marker) && test_commits == 1);
    test_now = queued + PAIRING_PROVISIONING_TIMEOUT_US - 20 * 1000000LL;
    assert(link_pairing_mark_provisioning_active() == provisioning);
    assert(test_provision_starts(provisioning, NULL));
    test_now = queued + PAIRING_PROVISIONING_TIMEOUT_US + 1000000LL;
    assert(!link_pairing_provisioning_session_valid(provisioning));
    assert(link_pairing_reset_session(provisioning));

    // Nor after such a request's failed join: the request after it isn't a retry of a setup in progress.
    accept(true);
    finished = encrypted_finished();
    plain = NULL;
    assert(!link_pairing_decrypt_command(finished, &plain));
    free(plain); cJSON_Delete(finished);
    prompt = link_pairing_handle_client_finished();
    assert(prompt && link_pairing_arm_confirmation(prompt) && link_pairing_confirm_active_session(test_now));
    provisioning = link_pairing_mark_provisioning_active();
    assert(provisioning && test_provision_starts(provisioning, NULL));
    assert(link_pairing_commit_provisioning(provisioning, commit_setup_marker));
    test_now += 10 * 1000000LL;
    assert(link_pairing_mark_provisioning_active() == provisioning && test_provision_starts(provisioning, NULL));
    int64_t failed = test_now;
    test_failed_join(provisioning);
    test_now = test_timer_due - 3 * 1000000LL;
    assert(link_pairing_mark_provisioning_active() == provisioning && test_provision_starts(provisioning, NULL));
    test_now = failed + PAIRING_PROVISIONING_TIMEOUT_US + 1000000LL;
    assert(!link_pairing_provisioning_session_valid(provisioning));
    assert(link_pairing_reset_session(provisioning));
}
#endif

// The other order: no retry in the 2 minutes after a failed Wi-Fi join ends the session with
// pairing_confirm_timeout, the log saying no retry came, and a retry after it finds no session.
static void setup_timeout_without_retry(void) {
    failed_join_session();
    fire_confirm_timer();
    assert(test_sent && strcmp(test_sent, "pairing_confirm_timeout") == 0 && test_sealed && test_disconnects == 1);
    assert(!link_pairing_mark_provisioning_active());
    assert(test_warned && strstr(test_warned, "retry") && !strstr(test_warned, "before provisioning"));
}
#endif

// The firmware, given a fixture's hello and the fixture's device randomness,
// must produce that fixture's pairing_ready, keys and first records.
static void known_answer(const char *name) {
    const cJSON *v = vector(name);
    bool community = cJSON_IsTrue(cJSON_GetObjectItem(v, "community"));
    reboot_as(community ? 0 : 1, str(v, "node_id"), str(v, "device_id"), str(v, "mac"),
              str(v, "firmware_version"));
    // In the order the firmware draws them: the 32 bytes of the encapsulation,
    // the P-384 scalar and the nonce.
    uint8_t scalar[ECDH_BYTES], nonce[NONCE_BYTES], coins[MLKEM1024_COINS_BYTES];
    size_t n;
    unhex(str(v, "device_private_scalar_hex"), scalar, sizeof(scalar));
    assert(base64url_decode(str(v, "device_nonce"), nonce, sizeof(nonce), &n) && n == sizeof(nonce));
    unhex(str(v, "device_kem_coins_hex"), coins, sizeof(coins));
    test_random_script[0] = coins; test_random_script_len[0] = sizeof(coins);
    test_random_script[1] = scalar; test_random_script_len[1] = sizeof(scalar);
    test_random_script[2] = nonce; test_random_script_len[2] = sizeof(nonce);
    test_random_script_used = 0; test_random_script_count = 3;

    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "action", "pairing_client_hello");
    cJSON_AddNumberToObject(j, "version", cJSON_GetObjectItem(v, "version")->valueint);
    const char *sent[] = {"pairing_auth", "pairing_policy", "mobile_pub", "mobile_kem_pub", "mobile_nonce"};
    for (size_t i = 0; i < sizeof(sent) / sizeof(sent[0]); i++) {
        cJSON_AddStringToObject(j, sent[i], str(v, sent[i]));
    }
    char *reply = NULL;
    const char *err = link_pairing_handle_client_hello(j, &reply);
    if (err) fprintf(stderr, "%s: unexpected hello error: %s\n", name, err);
    assert(!err && reply && test_random_script_used == 3);
    cJSON *r = cJSON_Parse(reply); assert(r);
    assert(strcmp(str(r, "type"), "pairing_ready") == 0);
    assert(cJSON_GetObjectItem(r, "version")->valueint == 6);
    assert(cJSON_GetObjectItem(r, "pairing_auth_epoch")->valueint
           == cJSON_GetObjectItem(v, "pairing_auth_epoch")->valueint);
    const char *same[] = {"device_id", "node_id", "mac", "model", "firmware_version",
                          "pairing_auth", "pairing_policy", "device_pub", "kem_ciphertext",
                          "device_nonce", "transcript_hash", "session_id"};
    for (size_t i = 0; i < sizeof(same) / sizeof(same[0]); i++) {
        if (strcmp(str(r, same[i]), str(v, same[i])) != 0) fprintf(stderr, "%s: %s differs\n", name, same[i]);
        assert(strcmp(str(r, same[i]), str(v, same[i])) == 0);
    }
    if (community) {
        assert(cJSON_GetObjectItem(r, "device_proof") == NULL && test_signs == 0);
    } else {
        // Deterministic ECDSA: the proof is the fixture's, byte for byte.
        assert(strcmp(str(r, "device_proof"), str(v, "device_proof")) == 0);
        assert(test_imports == 1 && test_signs == 2);
    }
    char *transcript = phone_transcript(j, r);
    assert(strcmp(transcript, str(v, "transcript")) == 0);
    free(transcript);
    uint8_t key[KEY_BYTES];
    unhex(str(v, "mobile_tx_key_hex"), key, sizeof(key));
    assert(memcmp(key, s_rx_key, sizeof(key)) == 0);
    unhex(str(v, "mobile_rx_key_hex"), key, sizeof(key));
    assert(memcmp(key, s_tx_key, sizeof(key)) == 0);

    // The phone's first record decrypts; the device's first record is the fixture's.
    cJSON *finished = cJSON_CreateObject();
    cJSON_AddStringToObject(finished, "action", "pairing_encrypted");
    cJSON_AddStringToObject(finished, "session_id", str(v, "session_id"));
    cJSON_AddStringToObject(finished, "counter", "0");
    cJSON_AddStringToObject(finished, "ciphertext", str(v, "client_finished_ciphertext"));
    cJSON_AddStringToObject(finished, "tag", str(v, "client_finished_tag"));
    char *plain = NULL;
    assert(!link_pairing_decrypt_command(finished, &plain));
    assert(plain && strcmp(plain, str(v, "client_finished_plaintext")) == 0);
    free(plain);
    uint32_t generation = link_pairing_handle_client_finished();
    assert(generation != 0);
    assert(strcmp(str(v, "device_status_plaintext"),
                  "{\"type\":\"status\",\"status\":\"confirm_required\"}") == 0);
    char *status = link_pairing_encrypt_status("confirm_required", NULL, generation, NULL);
    assert(status);
    cJSON *record = cJSON_Parse(status); assert(record);
    assert(strcmp(str(record, "type"), "pairing_encrypted") == 0);
    assert(strcmp(str(record, "session_id"), str(v, "session_id")) == 0);
    assert(strcmp(str(record, "counter"), "0") == 0);
    assert(strcmp(str(record, "ciphertext"), str(v, "device_status_ciphertext")) == 0);
    assert(strcmp(str(record, "tag"), str(v, "device_status_tag")) == 0);
    cJSON_Delete(record); free(status);
    cJSON_Delete(finished); cJSON_Delete(r); cJSON_Delete(j); free(reply);
    link_pairing_reset();
}

// Re-encodes `len` bytes of the fixtures' ML-KEM key as a hello's mobile_kem_pub.
static cJSON *hello_with_kem_bytes(const char *auth, size_t len) {
    uint8_t raw[MLKEM1024_PUBLIC_KEY_BYTES + 1] = {0};
    char encoded[KEM_B64_BYTES + 4];
    size_t n;
    assert(base64url_decode(str(vector("community_v6"), "mobile_kem_pub"), raw, sizeof(raw), &n));
    assert(n == MLKEM1024_PUBLIC_KEY_BYTES && len <= sizeof(raw));
    assert(base64url_encode(raw, len, encoded, sizeof(encoded)));
    cJSON *j = hello(6, auth);
    cJSON_ReplaceItemInObject(j, "mobile_kem_pub", cJSON_CreateString(encoded));
    return j;
}

static void reject_bad_keys(const char *auth) {
    // Not a point on P-384, and a P-256 point.
    cJSON *j = hello(6, auth);
    uint8_t invalid_point[P384_POINT_BYTES] = {4}; char invalid_b64[136];
    assert(base64url_encode(invalid_point, sizeof(invalid_point), invalid_b64, sizeof(invalid_b64)));
    cJSON_ReplaceItemInObject(j, "mobile_pub", cJSON_CreateString(invalid_b64));
    reject(j, "error_pairing_invalid_hello");
    j = hello(6, auth);
    cJSON_ReplaceItemInObject(j, "mobile_pub", cJSON_CreateString(
        "BGsX0fLhLEJH-Lzm5WOkQPJ3A32BLeszoPShOUXYmMKWT-NC4v4af5uO5-tKfA-eFivOM1drMV7Oy7ZAaDe_UfU"));
    reject(j, "error_pairing_invalid_hello");
    // 96 bytes: the P-384 point 105*G without its last byte, which is zero.
    // The firmware's buffer starts zeroed, so only the length check refuses it.
    j = hello(6, auth);
    cJSON_ReplaceItemInObject(j, "mobile_pub", cJSON_CreateString(
        "BBssIl1jfSHg0DzWibljUBZfmO2npxKXnURAVzN8daugNgbPk_Sh_0mYr0lgdwwkA-YDfl-EnqUmFc2sagq_K61gFuJFnqGYpCUK1-RFe_fW5uC6u5YDB_68i8aJnwbP"));
    reject(j, "error_pairing_invalid_hello");

    // The ML-KEM-1024 key: present, a string, 1568 bytes, every coefficient in range.
    j = hello(6, auth);
    cJSON_DeleteItemFromObject(j, "mobile_kem_pub");
    reject(j, "error_pairing_invalid_hello");
    const char *not_keys[] = {"null", "1568", "[]", "\"\"", "\"not base64url!\""};
    for (size_t i = 0; i < sizeof(not_keys) / sizeof(not_keys[0]); i++) {
        j = hello(6, auth);
        cJSON_ReplaceItemInObject(j, "mobile_kem_pub", cJSON_Parse(not_keys[i]));
        reject(j, "error_pairing_invalid_hello");
    }
    reject(hello_with_kem_bytes(auth, MLKEM1024_PUBLIC_KEY_BYTES - 1), "error_pairing_invalid_hello");
    reject(hello_with_kem_bytes(auth, MLKEM1024_PUBLIC_KEY_BYTES + 1), "error_pairing_invalid_hello");
    j = hello(6, auth);
    cJSON_ReplaceItemInObject(j, "mobile_kem_pub", cJSON_CreateString(str(
        cJSON_GetObjectItem(test_fixtures, "invalid"), "mobile_kem_pub_coefficient_out_of_range")));
    reject(j, "error_pairing_invalid_hello");

    // No memory for the exchange, or an encapsulation that cannot run: the
    // hello is fine and the device is unavailable.
    test_fail_malloc = sizeof(kem_exchange_t);
    reject(hello(6, auth), "error_pairing_unavailable");
    test_fail_malloc = 0;
    const int kem_errors[] = {MLKEM1024_ERR_NO_MEMORY, MLKEM1024_ERR_FAILED};
    for (size_t i = 0; i < sizeof(kem_errors) / sizeof(kem_errors[0]); i++) {
        test_kem_error = kem_errors[i];
        reject(hello(6, auth), "error_pairing_unavailable");
    }
    test_kem_error = MLKEM1024_ERR_INVALID_PUBLIC_KEY;
    reject(hello(6, auth), "error_pairing_invalid_hello");
    test_kem_error = 0;
    assert(s_state == PAIRING_IDLE && test_signs == 0);
}

int main(int argc, char **argv) {
    assert(argc == 2 || argc == 3);
    FILE *file = fopen(argv[1], "rb"); assert(file);
    static char json[1 << 17];
    size_t json_len = fread(json, 1, sizeof(json) - 1, file); fclose(file);
    assert(json_len > 0 && json_len < sizeof(json) - 1);
    json[json_len] = '\0';
    test_fixtures = cJSON_Parse(json); assert(test_fixtures);
    assert(psa_crypto_init()==PSA_SUCCESS);
    if (argc > 2) {
        static const struct { const char *name; void (*run)(void); } scenarios[] = {
            {"counter-not-decimal", counter_not_decimal}, {"counter-past-uint64", counter_past_uint64},
            {"counter-not-next", counter_not_next}, {"refused-ends-session", refused_ends_session},
#ifdef TEST_APP_CONFIRM_SOURCE
            {"setup-retry-before-timeout", setup_retry_before_timeout},
            {"setup-retry-refused-at-gate", setup_retry_refused_at_gate},
            {"setup-retry-outlasts-its-window", setup_retry_outlasts_its_window},
            {"setup-timeout-without-retry", setup_timeout_without_retry},
#if !CONFIG_MUSE_GADGET_BLE_AUDIO
            {"setup-duplicate-after-commit", setup_duplicate_after_commit},
#endif
#endif
        };
        for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
            if (strcmp(argv[2], scenarios[i].name) == 0) {
                reboot(0);
                scenarios[i].run();
                cJSON_Delete(test_fixtures);
                printf("ok %s\n", scenarios[i].name);
                return 0;
            }
        }
        cJSON_Delete(test_fixtures);
        fprintf(stderr, "unknown scenario %s\n", argv[2]);
        return 2;
    }
    token_fingerprints_show_no_characters();
    reboot(0);
    reject_auth_selection(true);
    reject_bad_keys(PAIRING_COMMUNITY_AUTH);
    assert(link_pairing_plaintext_setup_blocked());
    no_radio_refuses_hello(true);
    accept(true); assert(test_imports==0 && test_signs==0);
    char previous_pub[sizeof(s_device_pub_b64)];strcpy(previous_pub,s_device_pub_b64);
    finished_confirm_and_replay();
    accept(true);assert(strcmp(previous_pub,s_device_pub_b64)!=0);
    cJSON *j=encrypted_finished();char *plain=NULL;
    assert(!link_pairing_decrypt_command(j,&plain));free(plain);cJSON_Delete(j);
    assert(link_pairing_handle_client_finished());
    test_now += PAIRING_CONFIRM_TIMEOUT_US+1;
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // No timer on a gadget's prompt: past Home Link's window the session still waits for its press.
    assert(link_pairing_confirmation_required() && s_state==PAIRING_CONFIRM_REQUIRED);
    assert(link_pairing_reset_session(link_pairing_session_generation()) && s_state==PAIRING_IDLE);
#else
    assert(!link_pairing_confirm_active_session(test_now) && s_state==PAIRING_IDLE);
#endif
    accept(true);
    test_now += PAIRING_CLIENT_FINISHED_TIMEOUT_US+1;
    assert(!link_pairing_handle_client_finished() && s_state==PAIRING_IDLE);
    known_answer("community_v6");
#if TEST_PAIRING_EFUSE_AUTH
    known_answer("official_v6");
    reboot(1);
    reject_auth_selection(false);
    reject_bad_keys(PAIRING_AUTH);
    accept(false); assert(test_imports==1 && test_signs==2); finished_confirm_and_replay();
    for(int mode=0;mode<3;mode++) {
        reboot(1); test_fail_import=mode==0;test_fail_sign=mode==1;test_nondeterministic=mode==2;
        reject(hello(6, PAIRING_AUTH),"error_pairing_unavailable");
        assert(s_signer==PAIRING_SIGNER_EFUSE && PAIRING_VERSION==6 && s_state==PAIRING_IDLE);
        reject(hello(6, PAIRING_COMMUNITY_AUTH),"error_pairing_invalid_hello");
    }
    reboot(2); check_device_info(false, 0);
    reject(hello(6, PAIRING_AUTH),"error_pairing_unavailable");
    reject(hello(6, PAIRING_COMMUNITY_AUTH),"error_pairing_invalid_hello");
    assert(test_imports==0 && test_signs==0);
#else
    reboot(1); // Attestation-off build must not read/use even a populated key.
    accept(true); assert(test_efuse_reads==0 && test_imports==0 && test_signs==0);
#endif
    reboot(0);
    bad_takeover_hello_changes_nothing();
    timeout_status_outlives_the_keys();
    stale_confirmation_work_cannot_affect_replacement();
    provisioning_and_scan_work_cannot_cross_sessions();
    pairing_confirmed_carries_sdk_token();
    check_gadget_device_info();
    cJSON_Delete(test_fixtures);
    printf("PASS actual pairing: eFuse=%d, v6 known answers, explicit auth/policy agreement, encrypted finished/confirmation/replay/timeouts, gadget device_info\n",
           TEST_PAIRING_EFUSE_AUTH);
    return 0;
}
