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

// Compile the actual firmware source with real host Mbed TLS and cJSON.
// Only board/time/locking and the opaque hardware key handle are replaced.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS
#include "psa/crypto.h"
#define CONFIG_HOMEHUB_PAIRING_AUTH_EPOCH 1
#if TEST_PAIRING_EFUSE_AUTH
#define CONFIG_HOMEHUB_PAIRING_EFUSE_AUTH 1
#define CONFIG_HOMEHUB_PAIRING_ECDSA_EFUSE_BLOCK 6
#endif
int test_fuse_state, test_efuse_reads;
int64_t test_now = 1;
static int test_fail_import, test_fail_sign, test_nondeterministic;
static int test_imports, test_signs;
static psa_status_t test_import_key(const psa_key_attributes_t *, const uint8_t *, size_t, psa_key_id_t *);
static psa_status_t test_sign_hash(psa_key_id_t, psa_algorithm_t, const uint8_t *, size_t, uint8_t *, size_t, size_t *);
#define psa_import_key test_import_key
#define psa_sign_hash test_sign_hash
#include "link_pairing.c"
#undef psa_import_key
#undef psa_sign_hash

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
    // A throwaway local scalar substitutes ONLY for the inaccessible eFuse key.
    uint8_t private_key[32] = {0}; private_key[31] = 1;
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
static void reboot(int fuse_state) {
    test_fuse_state = fuse_state;
    test_efuse_reads = test_imports = test_signs = 0;
    test_fail_import = test_fail_sign = test_nondeterministic = 0;
    test_now = 1;
    s_signer = PAIRING_SIGNER_UNRESOLVED;
    link_pairing_init("node-test", "device-test", "00:11:22:33:44:55", "0.2.1", NULL);
}
static cJSON *hello(double version, const char *auth) {
    // A valid public point generated independently of the responder key.
    mbedtls_mpi mobile_priv;
    mbedtls_ecp_point mobile_pub;
    mbedtls_mpi_init(&mobile_priv);
    mbedtls_ecp_point_init(&mobile_pub);
    assert(mbedtls_ecp_gen_keypair(&s_group, &mobile_priv, &mobile_pub, rng_cb, NULL) == 0);
    uint8_t pub[65], nonce[16]; size_t n;
    assert(mbedtls_ecp_point_write_binary(&s_group, &mobile_pub, MBEDTLS_ECP_PF_UNCOMPRESSED, &n, pub, sizeof(pub)) == 0);
    char pub_b64[96], nonce_b64[32];
    esp_fill_random(nonce, sizeof(nonce));
    assert(base64url_encode(pub, sizeof(pub), pub_b64, sizeof(pub_b64)));
    assert(base64url_encode(nonce, sizeof(nonce), nonce_b64, sizeof(nonce_b64)));
    mbedtls_mpi_free(&mobile_priv); mbedtls_ecp_point_free(&mobile_pub);
    cJSON *j=cJSON_CreateObject();
    cJSON_AddNumberToObject(j,"version",version);
    cJSON_AddStringToObject(j,"mobile_pub",pub_b64);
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
    reject(hello(5, NULL), "error_pairing_invalid_hello");
    reject(hello(5, ""), "error_pairing_invalid_hello");
    reject(hello(5, "unrecognized_auth"), "error_pairing_invalid_hello");
    reject(hello(5, community ? PAIRING_AUTH : PAIRING_COMMUNITY_AUTH),
           "error_pairing_invalid_hello");
    const char *wrong_types[] = {"null", "true", "5", "[]", "{}"};
    for (size_t i = 0; i < sizeof(wrong_types) / sizeof(wrong_types[0]); i++) {
        cJSON *j = hello(5, auth);
        cJSON_ReplaceItemInObject(j, "pairing_auth", cJSON_Parse(wrong_types[i]));
        reject(j, "error_pairing_invalid_hello");
        j = hello(5, auth);
        cJSON_ReplaceItemInObject(j, "pairing_policy", cJSON_Parse(wrong_types[i]));
        reject(j, "error_pairing_invalid_hello");
    }
    cJSON *missing_policy = hello(5, auth);
    cJSON_DeleteItemFromObject(missing_policy, "pairing_policy");
    reject(missing_policy, "error_pairing_invalid_hello");
    const char *bad_policies[] = {"", "unknown_policy",
        PAIRING_POLICY_APP};
    for (size_t i = 0; i < sizeof(bad_policies) / sizeof(bad_policies[0]); i++) {
        cJSON *j = hello(5, auth);
        cJSON_ReplaceItemInObject(j, "pairing_policy", cJSON_CreateString(bad_policies[i]));
        reject(j, "error_pairing_invalid_hello");
    }
    reject(hello(4, auth), "error_pairing_invalid_hello");
    reject(hello(5.1, auth), "error_pairing_invalid_hello");
    cJSON *j = hello(5, auth);
    cJSON_ReplaceItemInObject(j, "version", cJSON_CreateString("5"));
    reject(j, "error_pairing_invalid_hello");
    assert(test_imports == 0 && test_signs == 0 && s_state == PAIRING_IDLE);
}
static void check_device_info(bool community, int epoch) {
    cJSON *info = cJSON_CreateObject();
    link_pairing_add_device_info(info);
    assert(cJSON_GetObjectItem(info, "pairing_protocol")->valueint == 5);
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
        assert(cJSON_GetObjectItem(info, "pairing_protocol")->valueint == 5);
        cJSON_Delete(info);
    }
    link_pairing_set_gadget(LINK_WIFI_REQUIRED, false);
    cJSON *info = cJSON_CreateObject();
    link_pairing_add_device_info(info);
    assert(!cJSON_GetObjectItem(info, "wifi") && !cJSON_GetObjectItem(info, "mgcommands"));
    assert(cJSON_IsArray(cJSON_GetObjectItem(info, "wifi_auth")));   // Wi-Fi required: the kinds too
    cJSON_Delete(info);
}
static void verify_official_proof(cJSON *ready) {
    uint8_t proof[PAIRING_SIG_BYTES], public_key[P256_POINT_BYTES];
    size_t proof_len, public_key_len;
    assert(base64url_decode(cJSON_GetObjectItem(ready, "device_proof")->valuestring,
                           proof, sizeof(proof), &proof_len));
    assert(proof_len == sizeof(proof));
    // The test hardware key is scalar 1, whose public key is the group generator.
    assert(mbedtls_ecp_point_write_binary(&s_group, &s_group.G,
        MBEDTLS_ECP_PF_UNCOMPRESSED, &public_key_len, public_key, sizeof(public_key)) == 0);
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_HASH);
    psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
    psa_key_id_t key;
    assert(psa_import_key(&attr, public_key, public_key_len, &key) == PSA_SUCCESS);
    assert(psa_verify_hash(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), s_transcript_hash,
                          HASH_BYTES, proof, sizeof(proof)) == PSA_SUCCESS);
    uint8_t altered_hash[HASH_BYTES];
    memcpy(altered_hash, s_transcript_hash, sizeof(altered_hash)); altered_hash[0] ^= 1;
    assert(psa_verify_hash(key, PSA_ALG_ECDSA(PSA_ALG_SHA_256), altered_hash,
                          HASH_BYTES, proof, sizeof(proof)) != PSA_SUCCESS);
    assert(psa_destroy_key(key) == PSA_SUCCESS);
}
static void accept(bool community) {
    check_device_info(community, community ? 0 : 1);
    cJSON *j = hello(5, community ? PAIRING_COMMUNITY_AUTH : PAIRING_AUTH);
    char *reply = NULL;
    const char *err = link_pairing_handle_client_hello(j, &reply);
    if (err) fprintf(stderr, "unexpected hello error: %s (imports=%d signs=%d)\n", err, test_imports, test_signs);
    assert(!err && reply);
    cJSON *r = cJSON_Parse(reply); assert(r);
    assert(cJSON_GetObjectItem(r, "version")->valueint == 5);
    assert(cJSON_GetObjectItem(r, "transcript_version") == NULL);
    assert(cJSON_GetObjectItem(r, "selected_cipher_suite") == NULL);
    assert(strcmp(cJSON_GetObjectItem(r, "pairing_policy")->valuestring,
                  TEST_POLICY) == 0);
    assert(cJSON_GetObjectItem(r, "confirm_timeout_seconds") == NULL);
    assert(cJSON_GetObjectItem(r, "pairing_auth_epoch")->valueint == (community ? 0 : 1));
    assert(strcmp(cJSON_GetObjectItem(r, "pairing_auth")->valuestring,
                  community ? PAIRING_COMMUNITY_AUTH : PAIRING_AUTH) == 0);
    assert((cJSON_GetObjectItem(r, "device_proof") != NULL) == !community);
    if (!community) verify_official_proof(r);
    assert(s_state == PAIRING_WAIT_CLIENT_FINISHED);
    assert(!link_pairing_session_confirmed() && !link_pairing_confirmation_required());
    assert(!link_pairing_confirm_active_session(link_pairing_confirm_seq()));
    link_pairing_mark_provisioning_active();
    assert(!link_pairing_provisioning_session_valid(0) && s_state == PAIRING_WAIT_CLIENT_FINISHED);
    cJSON_Delete(j); cJSON_Delete(r); free(reply);
}
// The hello's ephemeral key, device nonce and ECDH blinding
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
        cJSON *j = hello(5, auth);   // the phone's side, drawn with the radio on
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
            // Refused after the key's first draw (its later draws, the nonce, the ECDH).
            if (left > 0) refused_after_key = true;
        } else {
            assert(reply && s_state == PAIRING_WAIT_CLIENT_FINISHED);
            free(reply);
            accepted_from = left;
        }
        cJSON_Delete(j);
    }
    assert(accepted_from > 1 && refused_after_key);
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
    // The prompt is not emitted yet: nothing confirms, even a press seen up under this count.
    assert(!link_pairing_confirm_active_session(link_pairing_confirm_seq()));
    test_now += 1000;
    assert(link_pairing_arm_confirmation(link_pairing_session_generation()));
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // A Muse Gadget: the prompt has no timer (an hour on it's still up).
    test_now += 3600LL * 1000000LL;
#endif
    // On every build, a press whose control was last seen up before the prompt was armed doesn't confirm it; one
    // seen up after does.
    assert(!link_pairing_confirm_active_session(link_pairing_confirm_seq() - 1));
    assert(link_pairing_confirmation_required() && !link_pairing_session_confirmed());
    assert(link_pairing_confirm_active_session(link_pairing_confirm_seq()));
    assert(link_pairing_session_confirmed());
    // A duplicate record resets the session instead of accepting nonce reuse.
    assert(strcmp(link_pairing_decrypt_command(j,&plain),"error_pairing_decrypt")==0 && !plain);
    assert(!link_pairing_session_confirmed() && s_state==PAIRING_IDLE);
    cJSON_Delete(j);
}
// A status display that shows the prompt only after its refresh (link_pairing_set_late_prompt): no press confirms it
// until the display reports it on its panel, nor one seen up only before that; one seen up after does. The arming and
// that report each read the button at once (the arm hook). A report the display checked before something hid the
// prompt (its epoch passed) arms nothing. A hook that couldn't read the button leaves the arming waiting: no press
// confirms it until the button task's next read under it, and the first one after does.
static int arm_hooks, hook_confirms;
static bool hook_reads = true;
// The arm hook reads the button before the arming takes a press: a press tried from inside it confirms nothing.
static bool count_arm(void) {
    arm_hooks++;
    hook_confirms += link_pairing_confirm_active_session(link_pairing_confirm_seq()) != 0;
    return hook_reads;
}
static void late_prompt_confirms_once_presented(void) {
    link_pairing_set_late_prompt();
    link_pairing_set_arm_hook(count_arm);
    cJSON *j=encrypted_finished(); char *plain=NULL;
    assert(!link_pairing_decrypt_command(j,&plain)); free(plain); cJSON_Delete(j);
    assert(link_pairing_handle_client_finished());
    assert(link_pairing_arm_confirmation(link_pairing_session_generation()) && arm_hooks==1);
    uint32_t drawing=link_pairing_confirm_seq();
    assert(!link_pairing_confirm_active_session(drawing));   // its refresh still runs
    link_pairing_prompt_presented();
    assert(arm_hooks==2 && link_pairing_confirmation_required());
    assert(!link_pairing_confirm_active_session(drawing));   // seen up only while it drew
    link_pairing_prompt_presented();                         // reported again: nothing new
    assert(arm_hooks==2);
    uint32_t seen=link_pairing_prompt_epoch();
    link_pairing_prompt_hidden();                            // an image over it: no press counts
    assert(!link_pairing_confirm_active_session(link_pairing_confirm_seq()));
    link_pairing_prompt_presented_at(seen);                  // checked on show before the image hid it: stale
    assert(arm_hooks==2 && !link_pairing_confirm_active_session(link_pairing_confirm_seq()));
    hook_reads=false;                                        // the button's read is under way elsewhere
    link_pairing_prompt_presented();                         // back on the panel: a new arming
    uint32_t armed=link_pairing_confirm_seq();
    assert(arm_hooks==3 && !link_pairing_confirm_active_session(armed));   // not read under it yet
    link_pairing_button_read(armed - 1);                     // a read from before it: still waiting
    assert(!link_pairing_confirm_active_session(armed));
    link_pairing_button_read(armed);                         // the button task's read under it
    assert(!hook_confirms);
    assert(link_pairing_confirm_active_session(armed));
    assert(link_pairing_session_confirmed());
    s_late_prompt=false; s_arm_hook=NULL; hook_reads=true;
}
// While another task holds the lock (a hello's crypto), the displays' and the button's reads never wait for it: the
// prompt reads as armed as last seen, the epoch reads, and the button's read under an arming ends its wait; the press
// is still decided under the lock once it's free.
static void reads_never_wait_on_the_lock(void) {
    cJSON *j=encrypted_finished(); char *plain=NULL;
    assert(!link_pairing_decrypt_command(j,&plain)); free(plain); cJSON_Delete(j);
    assert(link_pairing_handle_client_finished());
    hook_reads=false;                                        // the arming waits for the button task's read
    link_pairing_set_arm_hook(count_arm);
    assert(link_pairing_arm_confirmation(link_pairing_session_generation()));
    assert(link_pairing_confirmation_armed());
    uint32_t armed=link_pairing_confirm_seq(), epoch=link_pairing_prompt_epoch();
    fake_lock_elsewhere=1;
    assert(link_pairing_confirmation_armed());
    assert(link_pairing_prompt_epoch()==epoch);
    link_pairing_button_read(armed);
    fake_lock_elsewhere=0;
    assert(link_pairing_confirm_active_session(armed));
    s_arm_hook=NULL; hook_reads=true;
}
// The armed state a display reads while another task holds the lock is the one stored at its last change, through
// every path (arm, disarm, confirm, a reset's clear, a new session's client_finished), never primed by a read.
static bool armed_while_held(void) {
    fake_lock_elsewhere=1;
    bool armed=link_pairing_confirmation_armed();
    fake_lock_elsewhere=0;
    return armed;
}
static void armed_seen_follows_every_change(void) {
    cJSON *j=encrypted_finished(); char *plain=NULL;
    assert(!link_pairing_decrypt_command(j,&plain)); free(plain); cJSON_Delete(j);
    assert(link_pairing_handle_client_finished());
    assert(!armed_while_held());                             // prompt required, not armed yet
    uint32_t generation=link_pairing_session_generation();
    assert(link_pairing_arm_confirmation(generation));
    assert(armed_while_held());                              // armed: the confirm screen stays up
    link_pairing_disarm_confirmation(generation);
    assert(!armed_while_held());
    assert(link_pairing_arm_confirmation(generation));
    assert(armed_while_held());
    assert(link_pairing_confirm_active_session(link_pairing_confirm_seq()));
    assert(!armed_while_held());                             // confirmed: not armed any more
    accept(true);
    j=encrypted_finished(); plain=NULL;
    assert(!link_pairing_decrypt_command(j,&plain)); free(plain); cJSON_Delete(j);
    assert(link_pairing_handle_client_finished());
    assert(link_pairing_arm_confirmation(link_pairing_session_generation()));
    assert(armed_while_held());
    link_pairing_reset();                                    // a reset's clear_session
    assert(!armed_while_held());
}
static void stale_confirmation_work_cannot_affect_replacement(void) {
    accept(true);
    cJSON *finished = encrypted_finished();
    char *plain = NULL;
    assert(!link_pairing_decrypt_command(finished, &plain));
    free(plain); cJSON_Delete(finished);
    uint32_t prompt_generation = link_pairing_handle_client_finished();
    assert(prompt_generation != 0 && link_pairing_session_is_current(prompt_generation));
    assert(!link_pairing_confirm_active_session(link_pairing_confirm_seq())); // Early press before the prompt.
    uint32_t record_generation = 0;
    char *status = link_pairing_encrypt_status("confirm_required", NULL, prompt_generation,
                                              &record_generation);
    assert(status); free(status);
    assert(link_pairing_arm_confirmation(prompt_generation));
    uint32_t old_generation = link_pairing_confirm_active_session(link_pairing_confirm_seq());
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
static void bad_takeover_hello_changes_nothing(void) {
    uint32_t prompt = armed_prompt();
    uint8_t rx[KEY_BYTES];
    memcpy(rx, s_rx_key, sizeof(rx));
    uint8_t off_curve[P256_POINT_BYTES] = {4}, short_nonce[4] = {1};
    char b64[96];
    cJSON *j = hello(5, PAIRING_COMMUNITY_AUTH);
    assert(base64url_encode(off_curve, sizeof(off_curve), b64, sizeof(b64)));
    cJSON_ReplaceItemInObject(j, "mobile_pub", cJSON_CreateString(b64));
    reject_takeover(j, "error_pairing_invalid_hello");
    j = hello(5, PAIRING_COMMUNITY_AUTH);
    cJSON_ReplaceItemInObject(j, "mobile_pub", cJSON_CreateString("AAAA"));
    reject_takeover(j, "error_pairing_invalid_hello");
    j = hello(5, PAIRING_COMMUNITY_AUTH);
    assert(base64url_encode(short_nonce, sizeof(short_nonce), b64, sizeof(b64)));
    cJSON_ReplaceItemInObject(j, "mobile_nonce", cJSON_CreateString(b64));
    reject_takeover(j, "error_pairing_invalid_hello");
    assert(link_pairing_session_is_current(prompt) && link_pairing_session_generation() == prompt);
    assert(link_pairing_confirmation_required() && s_confirmation_armed && memcmp(rx, s_rx_key, sizeof(rx)) == 0);
    char *status = link_pairing_encrypt_status("error_pairing_invalid_hello", NULL, 0, NULL);
    assert(status); free(status);
    // Fails after the wipe: no radio at its first security draw.
    j = hello(5, PAIRING_COMMUNITY_AUTH);
    test_bt_on_left = 0;
    reject_takeover(j, "error_pairing_unavailable");
    test_bt_on_left = -1;
    assert(!link_pairing_session_is_current(prompt) && link_pairing_session_generation() == 0);
    assert(!link_pairing_confirmation_required() && !link_pairing_confirm_active_session(link_pairing_confirm_seq()));
    // A press whose control was seen up under an earlier arming confirms no prompt armed after it.
    uint32_t up_seq = link_pairing_confirm_seq();
    prompt = armed_prompt();
    assert(!link_pairing_confirm_active_session(up_seq) && link_pairing_confirmation_required());
    assert(link_pairing_reset_session(prompt));
    // A dismissed prompt: still waiting (its status and the link's end follow), but no press confirms it.
    prompt = armed_prompt();
    link_pairing_disarm_confirmation(prompt);
    assert(link_pairing_confirmation_required() && !link_pairing_confirm_active_session(link_pairing_confirm_seq()));
    assert(link_pairing_reset_session(prompt));
}

// Hello B takes the armed prompt over and never finishes; while nothing is armed a dismiss takes a press seen up
// since the last arming, never one from before it. Hello C, 50 s after B, keeps B's deadline: at B's 60 s C's session
// is gone (its client_finished refused), however soon C came, so hellos never hold the prompt unarmed past it.
static void takeovers_keep_the_first_deadline(void) {
    uint32_t prompt = armed_prompt();
    uint32_t seen = link_pairing_confirm_seq(), before = seen - 1;
    accept(true);                                            // B
    assert(!link_pairing_session_is_current(prompt) && s_state == PAIRING_WAIT_CLIENT_FINISHED);
    assert(!link_pairing_dismiss_session(before));
    assert(link_pairing_dismiss_session(seen) == link_pairing_session_generation());
    test_now += PAIRING_CLIENT_FINISHED_TIMEOUT_US - 10LL * 1000000LL;
    accept(true);                                            // C, 50 s on
    test_now += 10LL * 1000000LL + 1;                        // past B's 60 s; C's own would be 50 s off
    cJSON *finished = encrypted_finished();
    char *plain = NULL;
    assert(link_pairing_decrypt_command(finished, &plain) && !plain);
    cJSON_Delete(finished);
    assert(s_state == PAIRING_IDLE && !link_pairing_handle_client_finished());
    // B's session runs out with the prompt still up (nothing ends it but its link, a dismiss or the next message):
    // a hello after that gets a session already over.
    link_pairing_reset();
    prompt = armed_prompt();
    accept(true);                                            // B
    test_now += PAIRING_CLIENT_FINISHED_TIMEOUT_US + 1;
    cJSON *d = hello(5, PAIRING_COMMUNITY_AUTH);             // D, past B's 60 s: answered, its session over
    char *reply = NULL;
    assert(!link_pairing_handle_client_hello(d, &reply) && reply);
    cJSON_Delete(d); free(reply);
    finished = encrypted_finished();
    assert(link_pairing_decrypt_command(finished, &plain) && !plain);
    cJSON_Delete(finished);
    // A reset (the link's end, a dismiss, a refused message) ends the takeover: once a new prompt is armed, a
    // takeover of it has its own 60 s.
    prompt = armed_prompt();
    accept(true);
    test_now += PAIRING_CLIENT_FINISHED_TIMEOUT_US - 1;
    finished = encrypted_finished();
    assert(!link_pairing_decrypt_command(finished, &plain) && plain);
    free(plain); cJSON_Delete(finished);
    assert(link_pairing_handle_client_finished());
    link_pairing_reset();
}

// A press seen up under the prompt, read once a takeover's hello holds it (nothing armed): it dismisses that session
// while its link is up, also once it has run out, but never after the link's end (ble_server.c resets the session at
// the disconnect), when the idle generation left is the next phone's, whose link a dismiss would drop.
static void a_dismiss_after_the_links_end_takes_nothing(void) {
    (void)armed_prompt();
    uint32_t seen = link_pairing_confirm_seq();
    accept(true);                                            // B takes the prompt over
    link_pairing_reset();                                    // the link ends
    assert(s_state == PAIRING_IDLE && !link_pairing_dismiss_session(seen));
    (void)armed_prompt();
    seen = link_pairing_confirm_seq();
    accept(true);                                            // B again, and its 60 s run out with the link up
    test_now += PAIRING_CLIENT_FINISHED_TIMEOUT_US + 1;
    uint32_t ran_out = s_generation;
    assert(link_pairing_dismiss_session(seen) == ran_out && s_state == PAIRING_IDLE);
    assert(link_pairing_reset_session(ran_out));
    assert(!link_pairing_dismiss_session(seen));             // ended: nothing left to dismiss
}

// The session a takeover's hello started runs out with its link up (its client_finished never came): from then
// link_pairing_ran_out_session() names it (app.c's prompt is gone with it, and the press that finds it drops its link
// with that session left as it is), also while another task holds the lock, until a reset (the drop's disconnect) or
// the next hello, whose session keeps the takeover's deadline and so is over at once. A live session, armed or held by
// a takeover's hello, is never named; a dismiss before a takeover's prompt is armed runs that session out the same way.
static uint32_t ran_out_while_held(void) {
    fake_lock_elsewhere = 1;
    uint32_t ran_out = link_pairing_ran_out_session();
    fake_lock_elsewhere = 0;
    return ran_out;
}
static void a_takeover_that_runs_out_is_named(void) {
    (void)armed_prompt();
    assert(!link_pairing_ran_out_session() && !ran_out_while_held());
    accept(true);                                            // B takes the prompt over
    assert(!link_pairing_ran_out_session() && !ran_out_while_held());
    test_now += PAIRING_CLIENT_FINISHED_TIMEOUT_US + 1;      // B's 60 s pass, nothing asked since
    uint32_t b = s_generation;
    assert(link_pairing_ran_out_session() == b && s_state == PAIRING_IDLE && ran_out_while_held() == b);
    assert(link_pairing_session_is_current(b) && link_pairing_ran_out_session() == b);   // the drop's check keeps it
    link_pairing_reset();                                    // the drop's disconnect
    assert(!link_pairing_ran_out_session() && !ran_out_while_held());
    (void)armed_prompt();
    accept(true);                                            // B
    test_now += PAIRING_CLIENT_FINISHED_TIMEOUT_US + 1;
    assert(link_pairing_ran_out_session());
    cJSON *d = hello(5, PAIRING_COMMUNITY_AUTH);             // D, past B's 60 s: answered, its session over at once
    char *reply = NULL;
    assert(!link_pairing_handle_client_hello(d, &reply) && reply);
    cJSON_Delete(d); free(reply);
    assert(s_state == PAIRING_WAIT_CLIENT_FINISHED && ran_out_while_held() == 0);   // as stored by the hello
    assert(link_pairing_ran_out_session() == s_generation && ran_out_while_held() == s_generation);
    link_pairing_reset();
    (void)armed_prompt();
    accept(true);                                            // B, and its client_finished
    cJSON *finished = encrypted_finished();
    char *plain = NULL;
    assert(!link_pairing_decrypt_command(finished, &plain));
    free(plain); cJSON_Delete(finished);
    b = link_pairing_handle_client_finished();
    assert(b && !link_pairing_ran_out_session());           // its confirm_required going out: live
    assert(link_pairing_dismiss_unarmed(b) && link_pairing_ran_out_session() == b && ran_out_while_held() == b);
    link_pairing_reset();
    assert(!link_pairing_ran_out_session() && !ran_out_while_held());
}

// A takeover's client_finished whose confirm_required never went out (its send failed, so app.c never armed it)
// keeps the takeover's 60 s: the session ends at them. Armed in time, the prompt has its own window from then.
static void a_takeovers_deadline_stays_until_its_prompt_is_armed(void) {
    for (int armed = 0; armed < 2; armed++) {
        (void)armed_prompt();
        accept(true);                                        // B takes it over
        test_now += 10LL * 1000000LL;
        cJSON *finished = encrypted_finished();
        char *plain = NULL;
        assert(!link_pairing_decrypt_command(finished, &plain));
        free(plain); cJSON_Delete(finished);
        uint32_t b = link_pairing_handle_client_finished();
        assert(b && link_pairing_confirmation_required());
        test_now += PAIRING_CLIENT_FINISHED_TIMEOUT_US - 10LL * 1000000LL - 1000000LL;
        if (armed) assert(link_pairing_arm_confirmation(b));   // 1 s before B's 60 s run out
        test_now += 1000000LL + 1;                           // past them
        assert(link_pairing_confirmation_required() == (armed != 0));
        if (!armed) assert(!link_pairing_arm_confirmation(b));
        link_pairing_reset();
    }
}

// B takes the armed prompt over and finishes: while its confirm_required goes out (app.c arms it only once the send
// returns) nothing is armed, and a dismiss takes a press seen up since the last arming, as during B's hello, never one
// from before it. A first setup's confirm_required going out has no prompt up yet: none.
static void phone_opens(const char *envelope, const uint8_t key[KEY_BYTES], const char *session_id,
                        uint64_t counter, const char *want);

static void a_takeovers_prompt_is_dismissed_while_its_confirm_required_goes_out(void) {
    (void)armed_prompt();
    uint32_t seen = link_pairing_confirm_seq(), before = seen - 1;
    accept(true);                                            // B
    cJSON *finished = encrypted_finished();
    char *plain = NULL;
    assert(!link_pairing_decrypt_command(finished, &plain));
    free(plain); cJSON_Delete(finished);
    uint32_t b = link_pairing_handle_client_finished();
    assert(b && link_pairing_confirmation_required() && !link_pairing_confirmation_armed());
    assert(!link_pairing_dismiss_session(before));
    assert(link_pairing_dismiss_session(seen) == b);
    // That dismiss, as B's confirm_required goes out: the session runs out, so the arm after the send finds nothing,
    // and its pairing_confirm_timeout, sealed at the counter after the confirm_required's, still goes to B.
    uint32_t record_generation = 0;
    char *required = link_pairing_encrypt_status("confirm_required", NULL, b, &record_generation);
    assert(required); free(required);
    uint64_t next = s_tx_counter;
    uint8_t tx[KEY_BYTES];
    char session_id[sizeof(s_session_id_b64)];
    memcpy(tx, s_tx_key, sizeof(tx));
    strcpy(session_id, s_session_id_b64);
    assert(link_pairing_dismiss_unarmed(b) && !link_pairing_dismiss_unarmed(b));
    assert(!link_pairing_arm_confirmation(b) && link_pairing_session_is_current(b) && !link_pairing_confirmation_armed());
    char *timeout = link_pairing_encrypt_status("pairing_confirm_timeout", NULL, b, &record_generation);
    assert(timeout);
    phone_opens(timeout, tx, session_id, next, "{\"type\":\"status\",\"status\":\"pairing_confirm_timeout\"}");
    free(timeout);
    link_pairing_reset();
    accept(true);                                            // a first setup
    finished = encrypted_finished();
    assert(!link_pairing_decrypt_command(finished, &plain));
    free(plain); cJSON_Delete(finished);
    uint32_t first = link_pairing_handle_client_finished();
    assert(first && !link_pairing_dismiss_session(link_pairing_confirm_seq()));
    assert(link_pairing_arm_confirmation(first) && !link_pairing_dismiss_unarmed(first));   // armed: not that step
    link_pairing_reset();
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
    uint32_t confirmed = link_pairing_confirm_active_session(link_pairing_confirm_seq());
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
    confirmed = link_pairing_confirm_active_session(link_pairing_confirm_seq());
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

    // Expiry seen first by a display frame (link_pairing_confirmation_armed(), asked on every frame): sealed then
    // too, and handed to the timeout's send.
    prompt = armed_prompt();
    confirmed = link_pairing_confirm_active_session(link_pairing_confirm_seq());
    memcpy(tx, s_tx_key, sizeof(tx));
    strcpy(session_id, s_session_id_b64);
    next = s_tx_counter;
    test_now += PAIRING_TIMEOUT_US + 1;
    assert(!link_pairing_confirmation_armed() && s_state == PAIRING_IDLE && s_timeout_record);
    timeout_record = 0;
    status = link_pairing_encrypt_status("pairing_confirm_timeout", NULL, confirmed, &timeout_record);
    assert(status && link_pairing_record_session_is_current(timeout_record));
    phone_opens(status, tx, session_id, next, timeout);
    free(status);
    assert(link_pairing_reset_session(confirmed));

    // A failed Wi-Fi join keeps the session for a retry (app.c extends the provisioning deadline); no retry in
    // time ends it the same way.
    prompt = armed_prompt();
    confirmed = link_pairing_confirm_active_session(link_pairing_confirm_seq());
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
    confirmed = link_pairing_confirm_active_session(link_pairing_confirm_seq());
    test_now += PAIRING_TIMEOUT_US + 1;
    assert(!link_pairing_session_confirmed() && s_timeout_record);
    link_pairing_reset();
    assert(!s_timeout_record && !link_pairing_encrypt_status("pairing_confirm_timeout", NULL, confirmed, NULL));
    prompt = armed_prompt();
    confirmed = link_pairing_confirm_active_session(link_pairing_confirm_seq());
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
    assert(!link_pairing_confirm_active_session(link_pairing_confirm_seq()) && s_state == PAIRING_IDLE);
    status = link_pairing_encrypt_status("pairing_confirm_timeout", NULL, prompt, NULL);
    assert(status);
    phone_opens(status, tx, session_id, next, timeout);
    free(status);
    assert(link_pairing_reset_session(prompt));
    // The same when the light's frame looks first.
    prompt = armed_prompt();
    memcpy(tx, s_tx_key, sizeof(tx));
    strcpy(session_id, s_session_id_b64);
    next = s_tx_counter;
    test_now += PAIRING_CONFIRM_TIMEOUT_US + 1;
    assert(!link_pairing_confirmation_armed() && s_state == PAIRING_IDLE && s_timeout_record);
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
    assert(link_pairing_confirm_active_session(link_pairing_confirm_seq()));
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
    uint32_t confirmed = link_pairing_confirm_active_session(link_pairing_confirm_seq());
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
    assert(prompt && link_pairing_arm_confirmation(prompt) && link_pairing_confirm_active_session(link_pairing_confirm_seq()));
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
    assert(prompt && link_pairing_arm_confirmation(prompt) && link_pairing_confirm_active_session(link_pairing_confirm_seq()));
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

int main(int argc, char **argv) {
    assert(psa_crypto_init()==PSA_SUCCESS);
    if (argc > 1) {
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
            {"dismiss-after-link-end", a_dismiss_after_the_links_end_takes_nothing},
            {"takeover-runs-out", a_takeover_that_runs_out_is_named},
        };
        for (size_t i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
            if (strcmp(argv[1], scenarios[i].name) == 0) {
                reboot(0);
                scenarios[i].run();
                printf("ok %s\n", scenarios[i].name);
                return 0;
            }
        }
        fprintf(stderr, "unknown scenario %s\n", argv[1]);
        return 2;
    }
    token_fingerprints_show_no_characters();
    reboot(0);
    reject_auth_selection(true);
    cJSON *invalid = hello(5, PAIRING_COMMUNITY_AUTH);
    uint8_t invalid_point[65]={4};char invalid_b64[96];
    assert(base64url_encode(invalid_point,sizeof(invalid_point),invalid_b64,sizeof(invalid_b64)));
    cJSON_ReplaceItemInObject(invalid,"mobile_pub",cJSON_CreateString(invalid_b64));
    reject(invalid,"error_pairing_invalid_hello");
    assert(link_pairing_plaintext_setup_blocked());
    no_radio_refuses_hello(true);
    accept(true); assert(test_imports==0 && test_signs==0);
    char previous_pub[sizeof(s_device_pub_b64)];strcpy(previous_pub,s_device_pub_b64);
    finished_confirm_and_replay();
    accept(true);assert(strcmp(previous_pub,s_device_pub_b64)!=0);
    cJSON *j=encrypted_finished();char *plain=NULL;
    assert(!link_pairing_decrypt_command(j,&plain));free(plain);cJSON_Delete(j);
    uint32_t shown=link_pairing_handle_client_finished();
    assert(shown && link_pairing_arm_confirmation(shown));   // confirm_required went out (app.c)
    test_now += PAIRING_CONFIRM_TIMEOUT_US+1;
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // No timer on a gadget's prompt: past Home Link's window the session still waits for its press.
    assert(link_pairing_confirmation_required() && s_state==PAIRING_CONFIRM_REQUIRED);
    assert(link_pairing_reset_session(link_pairing_session_generation()) && s_state==PAIRING_IDLE);
#else
    assert(!link_pairing_confirm_active_session(link_pairing_confirm_seq()) && s_state==PAIRING_IDLE);
#endif
    accept(true);
    late_prompt_confirms_once_presented();
    accept(true);
    reads_never_wait_on_the_lock();
    accept(true);
    armed_seen_follows_every_change();
    accept(true);
    test_now += PAIRING_CLIENT_FINISHED_TIMEOUT_US+1;
    assert(!link_pairing_handle_client_finished() && s_state==PAIRING_IDLE);
#if TEST_PAIRING_EFUSE_AUTH
    reboot(1);
    reject_auth_selection(false);
    accept(false); assert(test_imports==1 && test_signs==2); finished_confirm_and_replay();
    for(int mode=0;mode<3;mode++) {
        reboot(1); test_fail_import=mode==0;test_fail_sign=mode==1;test_nondeterministic=mode==2;
        reject(hello(5, PAIRING_AUTH),"error_pairing_unavailable");
        assert(s_signer==PAIRING_SIGNER_EFUSE && PAIRING_VERSION==5 && s_state==PAIRING_IDLE);
        reject(hello(5, PAIRING_COMMUNITY_AUTH),"error_pairing_invalid_hello");
    }
    reboot(2); check_device_info(false, 0);
    reject(hello(5, PAIRING_AUTH),"error_pairing_unavailable");
    reject(hello(5, PAIRING_COMMUNITY_AUTH),"error_pairing_invalid_hello");
    assert(test_imports==0 && test_signs==0);
#else
    reboot(1); // Attestation-off build must not read/use even a populated key.
    accept(true); assert(test_efuse_reads==0 && test_imports==0 && test_signs==0);
#endif
    reboot(0);
    bad_takeover_hello_changes_nothing();
    takeovers_keep_the_first_deadline();
    a_takeovers_deadline_stays_until_its_prompt_is_armed();
    a_takeovers_prompt_is_dismissed_while_its_confirm_required_goes_out();
    timeout_status_outlives_the_keys();
    stale_confirmation_work_cannot_affect_replacement();
    provisioning_and_scan_work_cannot_cross_sessions();
    pairing_confirmed_carries_sdk_token();
    check_gadget_device_info();
    printf("PASS actual pairing: eFuse=%d, explicit auth/policy agreement, encrypted finished/confirmation/replay/timeouts, gadget device_info\n",
           TEST_PAIRING_EFUSE_AUTH);
    return 0;
}
