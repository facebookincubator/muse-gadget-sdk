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
 * The passcode's platform on the gadget (muse_passcode.h): the record as one
 * blob in Muse's settings namespace (kept across reboots and updates; the
 * default record is no key at all), SHA-256 from PSA Crypto, and the salt
 * from secure_random() (refused without a radio, never a weaker source).
 * Opens NVS itself, so the pairing's erase works before Muse starts (SAFE
 * mode, a reset from Link).
 */

#include <string.h>

#include "esp_log.h"
#include "muse_chat.h"
#include "muse_owner_keys.h"
#include "muse_passcode.h"
#if CONFIG_MUSE_VIDEO
#include "muse_video.h"
#endif
#include "nvs.h"
#include "psa/crypto.h"
#include "secure_random.h"

#define NS MUSE_SETTINGS_NS            /* muse_settings.c's namespace */
#define KEY MUSE_SETTINGS_KEY_PASSCODE   /* an owner change erases it on every image (main/owner_data.c) */
#define SET_KEY MUSE_SETTINGS_KEY_PASSCODE_SET   /* 1 while the stored record has a passcode on: one NVS dropped still reads as one */

static const char *TAG = "muse_pass";

/* NVS answers a record whose CRC fails as no key at all (and erases it), so the marker is what tells a dropped
 * passcode from none. Set after a record with a passcode on, erased before a record without one is written or the
 * record goes: a power cut between leaves a record the next boot reads (and marks or unmarks), or a marker alone
 * (locked). */
static void mark(bool on)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = on ? nvs_set_u8(h, SET_KEY, 1) : nvs_erase_key(h, SET_KEY);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "marker: %s", esp_err_to_name(err));
    }
}

/* Only the store saying there's no record (no namespace yet, no key and no marker) is "no passcode". Any other
 * error, a marker without its record, or a blob of no known size or format, is a record that couldn't be read: the
 * passcode starts locked, never off because of an error. The pairing's erase (Reset pairing, Forgot passcode's way
 * out) erases the key whatever it holds. */
muse_pass_load_t muse_passcode_platform_load(muse_pass_rec_t *rec)
{
    memset(rec, 0, sizeof(*rec));
    nvs_handle_t h;
    bool marked = false;
    esp_err_t err = nvs_open(NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        size_t n = sizeof(*rec);
        err = nvs_get_blob(h, KEY, rec, &n);
        uint8_t v = 0;
        marked = nvs_get_u8(h, SET_KEY, &v) != ESP_ERR_NVS_NOT_FOUND;
        nvs_close(h);
        /* Format 1 (an earlier layout) is one byte shorter: the core migrates it. */
        bool known = (n == sizeof(*rec) && (rec->format == MUSE_PASS_FORMAT || rec->format == 1)) ||
                     (n == MUSE_PASS_FORMAT_1_SIZE && rec->format == 1);
        if (err == ESP_OK && known) {
            if (rec->on && !marked) mark(true);         /* a passcode stored before the marker */
            else if (!rec->on && marked) mark(false);   /* a marker a cut save left beside an off record */
            return MUSE_PASS_LOAD_OK;
        }
        if (err == ESP_OK) {
            ESP_LOGE(TAG, "load: a record of no known size or format (%u bytes): locked", (unsigned)n);
            memset(rec, 0, sizeof(*rec));
            return MUSE_PASS_LOAD_UNREADABLE;
        }
    }
    memset(rec, 0, sizeof(*rec));
    if (err == ESP_ERR_NVS_NOT_FOUND && !marked) {
        return MUSE_PASS_LOAD_NONE;   /* no namespace yet, or no record: no passcode */
    }
    ESP_LOGE(TAG, "load: %s: locked", err == ESP_ERR_NVS_NOT_FOUND ? "record gone" : esp_err_to_name(err));
    return MUSE_PASS_LOAD_UNREADABLE;
}

static bool is_default(const muse_pass_rec_t *rec)
{
    muse_pass_rec_t d = { .format = MUSE_PASS_FORMAT, .lock = MUSE_PASS_LOCK_SCREEN_OFF };
    return memcmp(rec, &d, sizeof(d)) == 0;
}

bool muse_passcode_platform_save(const muse_pass_rec_t *rec)
{
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err;
    if (is_default(rec)) {
        err = nvs_erase_key(h, SET_KEY);   /* off and nothing counted: no record (the marker first) */
        if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) err = nvs_erase_key(h, KEY);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    } else {
        err = ESP_OK;
        if (!rec->on) {
            err = nvs_erase_key(h, SET_KEY);   /* off, only the Lock choice kept: the marker before the record */
            if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
        }
        if (err == ESP_OK) err = nvs_set_blob(h, KEY, rec, sizeof(*rec));
        if (err == ESP_OK && rec->on) {
            err = nvs_set_u8(h, SET_KEY, 1);   /* after the record */
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "store: %s", esp_err_to_name(err));
    }
    return err == ESP_OK;
}

bool muse_passcode_platform_sha256(const uint8_t *data, size_t len, uint8_t out[32])
{
    size_t got = 0;
    if (psa_crypto_init() != PSA_SUCCESS ||
        psa_hash_compute(PSA_ALG_SHA_256, data, len, out, 32, &got) != PSA_SUCCESS || got != 32) {
        ESP_LOGE(TAG, "SHA-256 failed");   /* nothing is set, and no code is right */
        return false;
    }
    return true;
}

bool muse_passcode_platform_salt(uint8_t salt[MUSE_PASS_SALT_LEN])
{
    return secure_random(salt, MUSE_PASS_SALT_LEN);
}

void muse_passcode_platform_locked(bool locked)
{
    (void)locked;
#if CONFIG_MUSE_VIDEO
    muse_video_set_hold(locked);   /* a UI stream or camera view waits for the unlock */
#endif
#if CONFIG_MUSE_DICTATION_FIELD
    if (locked) {
        muse_dictation_locked();   /* what was dictated is gone, not hidden (muse_chat.h) */
    }
#endif
}
