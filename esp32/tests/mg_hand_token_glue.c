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

/* The settings half of tests/test_mg_hand_token_owner.py: muse_settings.c (over
 * muse_settings_reset_harness.c's NVS) and main/mg_glue.c's set_up_or_unreadable
 * (glue_set_up.inc) and its hand-set token observer (glue_token_observer.inc), both taken
 * from the source by the test, on a gadget Link never set up: no marker. The proof key
 * is mg_hand_token_owner_harness.c's, which runs mg_proto on it. */
#define main muse_settings_reset_main
#include "muse_settings_reset_harness.c"
#undef main

#define MG_TOKEN_PROOF_KEY_LEN 32
static bool config_setup_complete_or_unreadable(void) { return false; }
static atomic_bool s_key_unreadable;
bool harness_proof_key(uint8_t k[MG_TOKEN_PROOF_KEY_LEN]);
static bool proof_key(uint8_t k[MG_TOKEN_PROOF_KEY_LEN]) { return harness_proof_key(k); }
static void mg_token_proof_wipe(void *p, size_t n) { memset(p, 0, n); }
#include "glue_set_up.inc"
/* mg_ble.c's two refreshes, the harness's copies. */
void mg_ble_setup_changed(void);
void mg_ble_set_up_refresh(void);
#include "glue_token_observer.inc"

bool glue_set_up(void) { return set_up_or_unreadable(); }
bool glue_settings_start(void) { return muse_settings_init() == ESP_OK; }
void glue_token_observer(void) { muse_settings_set_token_observer(hand_token_changed); }   /* as mg_glue_start */
bool glue_token_set(const char *token) { return muse_settings_set_device_token(token, false) == ESP_OK; }
bool glue_token_part(const char *part) { return muse_settings_set_device_token(part, true) == ESP_OK; }
/* An owner change: main/owner_data.c erases the hand-set records (muse_owner_keys.h), then the live copies go. */
bool glue_forget_owner(void)
{
    (void)nvs_erase_key(1, MUSE_SETTINGS_KEY_HOST);
    (void)nvs_erase_key(1, MUSE_SETTINGS_KEY_VM);
    (void)nvs_erase_key(1, MUSE_SETTINGS_KEY_TOKEN);
    muse_settings_forget_owner();
    return true;
}
void glue_token_unreadable(bool on) { token_err = on ? ESP_FAIL : 0; }
/* A token in the store before muse_settings_init (a SAFE boot never runs it). */
void glue_token_stored(const char *token) { assert(nvs_set_str(1, "token", token) == ESP_OK); }
