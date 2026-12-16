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

#include "config_store.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#if defined(ESP_PLATFORM)
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif
#include <string.h>

#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_efuse.h"
#include "esp_efuse_table.h"
#if CONFIG_MUSE_PIXEL_AVATAR
#include "muse_pixel_avatar.h"
static void pixel_owner_changed(const char *key) {
    if(!strcmp(key,"rp_open") || !strcmp(key,"tok_update")) {
        muse_pixel_avatar_journal_changed();return;
    }
    const char *keys[]={"refresh_token","access_token","auth_token","node_id","noise_host","vm_url","setup_complete","avatar_vm"};
    for(unsigned i=0;i<sizeof(keys)/sizeof(keys[0]);i++) {
        if(!strcmp(key,keys[i])) {
            /* Per-key writes inside an open journal are provisional. Fence
             * them without erasing the prior authoritative generation; the
             * backend recognizes a real owner change after marker completion. */
            if(config_key_lookup("rp_open")!=CONFIG_KEY_NOT_FOUND ||
               config_key_lookup("tok_update")!=CONFIG_KEY_NOT_FOUND)
                muse_pixel_avatar_journal_changed();
            else muse_pixel_avatar_invalidate();
            break;
        }
    }
}
#endif

static const char *TAG = "link.config";
static const char *NS = "homehub";
static const char *SETUP_COMPLETE_KEY = "setup_complete";
static const char *SETUP_WIFI_KEY = "setup_wifi";
// A token pair on its way into access_token and refresh_token:
// "<access length>:<access><refresh>" (config_set_token_pair()).
static const char *TOKEN_UPDATE_KEY = "tok_update";
// The longest token pair update, as tokens are stored (app.c's TOKEN_BUF_BYTES).
#define TOKEN_UPDATE_MAX 4000

static void wipe(void *p, size_t n) {
    volatile unsigned char *b = p;
    while (n--) *b++ = 0;
}

// Splits a journal in place: access is *alen bytes, refresh runs to the end.
// False if it can't be read.
static bool split_token_update(char *journal, char **access, size_t *alen, char **refresh) {
    char *rest = NULL;
    unsigned long n = strtoul(journal, &rest, 10);
    size_t left = rest && *rest == ':' ? strlen(rest + 1) : 0;
    if (n == 0 || n >= left) return false;
    *access = rest + 1;
    *alen = n;
    *refresh = rest + 1 + n;
    return true;
}

// Copies a journalled pair into its keys, refresh_token first, then drops the
// journal. True once both keys hold it; the journal stays until they do.
static bool apply_token_update(void) {
    char *journal = calloc(1, TOKEN_UPDATE_MAX);
    if (!journal) return false;
    bool ok = false;
    if (config_get_str(TOKEN_UPDATE_KEY, journal, TOKEN_UPDATE_MAX)) {
        char *access, *refresh;
        size_t alen;
        if (split_token_update(journal, &access, &alen, &refresh)) {
            char saved = *refresh;
            ok = config_set_str("refresh_token", refresh);
            *refresh = '\0';
            ok = ok && config_set_str("access_token", access);
            *refresh = saved;
            // Done only once the journal is gone: one left behind would be applied again later, over a
            // newer pair.
            ok = ok && config_erase_key(TOKEN_UPDATE_KEY);
        } else {
            ESP_LOGW(TAG, "token update journal unreadable; dropping it");
            config_erase_key(TOKEN_UPDATE_KEY);
        }
    }
    wipe(journal, TOKEN_UPDATE_MAX);
    free(journal);
    return ok;
}

// The re-provisioning journal (config_store.h): Link's keys a provisioning
// may overwrite before its commit, each with the key that holds its old
// value meanwhile, and the marker that makes the copies count.
static const char *const REPROVISION_KEYS[][2] = {
    {"access_token", "rp_at"},
    {"refresh_token", "rp_rt"},
    {"auth_token", "rp_auth"},
    {"mg_proof_k", "rp_k"},
    {"setup_wifi", "rp_wifi"},
    {"username", "rp_user"},
    {"api_url", "rp_api"},
    {"api_url_v2", "rp_api2"},
    {"noise_host", "rp_noise"},
    {"pair_sdk_hint", "rp_hint"},
    {"vm_url", "rp_vm"},
    {"setup_vm", "rp_svm"},   // the VM setup named (app.c save_setup_vm())
    {"node_id", "rp_node"},
    {"tok_exp", "rp_exp"},   // the pair's access_expires_at, which goes with it
    // The device key and its VM binding (provision_v2 replaces them): a
    // re-setup that fails puts the old binding back with the old tokens.
    {"dev_key", "rp_dk"},
    {"dev_key_id", "rp_dkid"},
    {"bound_vm_id", "rp_bvm"},
    {"bound_vm_kind", "rp_bvk"},
};
#define REPROVISION_COUNT (sizeof(REPROVISION_KEYS) / sizeof(REPROVISION_KEYS[0]))
static const char *REPROVISION_OPEN_KEY = "rp_open";
// The marks a re-setup's commit writes before its commit point (app.c: the owner change's "owner_wipe", the clips'
// "mg_q_forget"): they count once the journal closes on the commit. A re-setup's rollback clears them, verified,
// before it closes the journal, so no cut or failed erase leaves them for boot to take for a committed owner change.
static const char *const SETUP_COMMIT_MARKS[] = {"owner_wipe", "mg_q_forget"};
// Beside an open journal: it's a token update's (config_set_token_pair()), whose rollback, at once or at boot, leaves
// the marks, owed by an earlier owner change. Written before the journal opens, erased with its copies; without it, a
// re-setup's. One that can't be read leaves the journal open (which marks are whose is unknown).
#define TOKEN_JOURNAL_KEY "rp_token"
// The kind of journal this run opened (reprovision_begin()), known in RAM until its commit or rollback, so a rollback
// this run never reads its tag; none: one a boot finds, whose tag says (one it can't read leaves it open).
enum { JOURNAL_KIND_NONE, JOURNAL_KIND_RESETUP, JOURNAL_KIND_TOKEN };
static int s_journal_kind;
static bool s_rolled_back_token;   // the last rollback put back a token update's journal (its marks left)
static bool s_marks_count;         // boot's recovery: config_reprovision_marks_count()
// A reading of the marker that found no journal open (config_reprovision_state()), since none began: boot's recovery
// takes it over a later read that fails, as nothing opens a journal in between.
static bool s_seen_closed;
// Bumped before and after every change to the journal's marker or its copies
// (odd while one is under way): a device key binding read that overlaps one
// reads again (read_committed_binding()), so it never takes a kept-aside
// binding that a commit or rollback just retired for an absent one.
static atomic_uint s_journal_seq;
// One change at a time, whichever task makes it (a token update, a revoked
// token's unpair, a setup again), so the count's parity means what it says.
static atomic_bool s_journal_changing;

static void journal_wait(void) {
#if defined(ESP_PLATFORM)
    vTaskDelay(1);   // a journal change is a few NVS writes: let it finish
#endif
}

static void journal_change_begin(void) {
    bool idle = false;
    while (!atomic_compare_exchange_weak(&s_journal_changing, &idle, true)) {
        idle = false;
        journal_wait();
    }
    atomic_fetch_add(&s_journal_seq, 1u);
}

static void journal_change_end(void) {
    atomic_fetch_add(&s_journal_seq, 1u);
    atomic_store(&s_journal_changing, false);
}
// The journalled pair itself, for a reader while it can't be applied.
static bool read_token_update(char *access_token, size_t access_size, char *refresh_token, size_t refresh_size) {
    char *journal = calloc(1, TOKEN_UPDATE_MAX);
    if (!journal) return false;
    bool ok = false;
    char *access, *refresh;
    size_t alen;
    if (config_get_str(TOKEN_UPDATE_KEY, journal, TOKEN_UPDATE_MAX)
        && split_token_update(journal, &access, &alen, &refresh)
        && alen < access_size && strlen(refresh) < refresh_size) {
        memcpy(access_token, access, alen);
        access_token[alen] = '\0';
        strcpy(refresh_token, refresh);
        ok = true;
    }
    wipe(journal, TOKEN_UPDATE_MAX);
    free(journal);
    return ok;
}
static const char *DEVICE_KEY_KEY = "dev_key";
static const char *DEVICE_KEY_ID_KEY = "dev_key_id";
static const char *BOUND_VM_ID_KEY = "bound_vm_id";
static const char *BOUND_VM_KIND_KEY = "bound_vm_kind";
static const char *const DEVICE_KEY_KEYS[] = {
    "dev_key",
    "dev_key_id",
    "bound_vm_id",
    "bound_vm_kind",
};
#define DEVICE_KEY_KEY_COUNT (sizeof(DEVICE_KEY_KEYS) / sizeof(DEVICE_KEY_KEYS[0]))
// Their copies while a re-provisioning journal is open (REPROVISION_KEYS).
static const char *const DEVICE_KEY_KEPT_KEYS[] = {
    "rp_dk",
    "rp_dkid",
    "rp_bvm",
    "rp_bvk",
};
enum { BINDING_KEY, BINDING_KEY_ID, BINDING_VM_ID, BINDING_VM_KIND };

static bool s_nvs_encrypted = false;
static config_make_room_t s_make_room = NULL;

void config_store_set_make_room(config_make_room_t make_room) {
    s_make_room = make_room;
}
// Owner reset is serialized by the app's operation gate/auth lock. This latch
// also refuses new credentials and keyless fallback after a failed reset,
// until the durable intent has been completed (or verified absent at boot).
static atomic_bool s_owner_reset_blocked;
static atomic_bool s_owner_reset_reboot_required;
// Tokens a boot left the gadget unset with (config_withhold_credentials()): no reader takes them until a setup stores
// its own pair.
static atomic_bool s_credentials_withheld;
static atomic_bool s_setup_held;   // config_hold_setup(): this boot read the setup marker unknown
// The pair a re-provisioning journal kept aside was withheld: a rollback puts it back withheld, and its own writes
// (s_restoring_withheld) aren't a setup's pair.
static atomic_bool s_journal_withheld, s_restoring_withheld;
static atomic_uint s_config_writers;

static const char *OWNER_RESET_KEY = "owner_reset";
typedef enum {
    OWNER_RESET_ERROR = -1,
    OWNER_RESET_NONE,
    OWNER_RESET_FAILED_SETUP,   /* a failed setup's clean-up: the network it saved stays */
    OWNER_RESET_FORGET_WIFI,    /* every unpair and reset */
} owner_reset_t;
// The scope of the reset record this boot wrote and hasn't finished (boot finishes every earlier one before anything
// runs): a retry keeps it, never narrowing an unpair's.
static owner_reset_t s_written_scope = OWNER_RESET_NONE;

static bool nvs_encryption_possible(void) {
#ifndef CONFIG_NVS_ENCRYPTION
    ESP_LOGI(TAG, "NVS encryption not compiled in");
    return false;
#else
    esp_efuse_block_t hmac_blk =
        (esp_efuse_block_t)(EFUSE_BLK_KEY0 + CONFIG_NVS_SEC_HMAC_EFUSE_KEY_ID);
    if (esp_efuse_get_key_purpose(hmac_blk) == ESP_EFUSE_KEY_PURPOSE_HMAC_UP) {
        ESP_LOGI(TAG, "HMAC key present in eFuse block %d", CONFIG_NVS_SEC_HMAC_EFUSE_KEY_ID);
        return true;
    }
    ESP_LOGI(TAG, "no HMAC key in eFuse block %d", CONFIG_NVS_SEC_HMAC_EFUSE_KEY_ID);
    if (esp_efuse_read_field_bit(ESP_EFUSE_WR_DIS_RD_DIS)) {
        ESP_LOGE(TAG, "NVS encryption is configured but the eFuse state cannot "
                 "support it; refusing to fall back to plaintext");
        abort();
    }
    ESP_LOGI(TAG, "eFuse read-protection available; HMAC key will be generated");
    return true;
#endif
}

void config_store_init(void) {
    bool encrypted = nvs_encryption_possible();
    ESP_LOGI(TAG, "NVS mode: %s", encrypted ? "encrypted" : "plaintext");
    esp_err_t err = encrypted
        ? nvs_flash_init()
        : nvs_flash_init_partition(NVS_DEFAULT_PART_NAME);

    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGE(TAG, "NVS requires explicit recovery; refusing identity erase: %s",
                 esp_err_to_name(err));
    }
    ESP_ERROR_CHECK(err);
    s_nvs_encrypted = encrypted && err == ESP_OK;
    // A token pair update a power cut interrupted: finish it.
    if (config_key_lookup(TOKEN_UPDATE_KEY) == CONFIG_KEY_FOUND) {
        bool done = apply_token_update();
        ESP_LOGW(TAG, "finishing an interrupted token pair update: %s", done ? "done" : "failed");
        (void)done;
    }
}

// The device session's credentials_update: the
// pair in one commit through the re-provisioning journal, K and node_id
// untouched. The journal keeps the old setup aside, the pair is written, and
// closing the journal is the commit point; a failed write rolls the old pair
// back, and a power cut before the commit leaves the journal open, so boot
// (config_reprovision_recover()) puts the old pair back. Refused while a
// journal is already open (a re-setup's).
// access_expires_at as NVS keeps it: unsigned decimal, absent for none.
#define TOKEN_EXPIRES_KEY "tok_exp"

static bool journal_begin(bool token_update);

static bool set_token_expires(uint64_t at) {
    if (!at) return config_erase_key(TOKEN_EXPIRES_KEY);
    char d[21], out[21];
    int n = 0;
    while (at) {
        d[n++] = (char)('0' + (int)(at % 10u));
        at /= 10u;
    }
    for (int i = 0; i < n; i++) out[i] = d[n - 1 - i];
    out[n] = '\0';
    return config_set_str(TOKEN_EXPIRES_KEY, out);
}

static uint64_t parse_token_expires(const char *s) {
    uint64_t v = 0;
    size_t n = strlen(s);
    if (n == 0 || n > 20) return 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        uint64_t d = (uint64_t)(s[i] - '0');
        if (v > (UINT64_MAX - d) / 10u) return 0;
        v = v * 10u + d;
    }
    return v;
}

bool config_set_token_pair(const char *access_token, const char *refresh_token, uint64_t access_expires_at) {
    if (!access_token || !*access_token || !refresh_token || !*refresh_token) return false;
    if (atomic_load(&s_setup_held)) return false;   // held: a pair stored now would make the withheld one readable
    if (config_reprovision_open()) return false;
    // A legacy update journal still there (its erase failed) would be applied over this pair at the next read:
    // gone first, or nothing is written.
    if (!config_erase_key(TOKEN_UPDATE_KEY)) return false;
    if (!journal_begin(true)) return false;
    bool ok = config_set_str("refresh_token", refresh_token)
              && config_set_str("access_token", access_token)
              && set_token_expires(access_expires_at);
    if (ok && config_reprovision_commit()) return true;
    if (!config_reprovision_rollback()) {
        ESP_LOGE(TAG, "token pair update failed and the old pair couldn't be put back yet (boot retries)");
    }
    return false;
}

bool config_get_token_pair(char *access_token, size_t access_size, char *refresh_token, size_t refresh_size) {
    if (atomic_load(&s_credentials_withheld)) return false;
    if (config_reprovision_open()) {
        // A journal is open (a re-setup, or a token update a failed write
        // couldn't roll back yet): the committed pair is the one kept aside,
        // none while that's the pair boot withheld.
        if (atomic_load(&s_journal_withheld)) return false;
        return config_get_str("rp_at", access_token, access_size)
               && config_get_str("rp_rt", refresh_token, refresh_size)
               && access_token[0] && refresh_token[0];
    }
    if (config_key_lookup(TOKEN_UPDATE_KEY) == CONFIG_KEY_FOUND && !apply_token_update()
        && config_key_lookup(TOKEN_UPDATE_KEY) == CONFIG_KEY_FOUND) {
        // Still half applied (NVS refused a key): the journal holds the pair.
        return read_token_update(access_token, access_size, refresh_token, refresh_size);
    }
    return config_get_str("access_token", access_token, access_size)
           && config_get_str("refresh_token", refresh_token, refresh_size)
           && access_token[0] && refresh_token[0];
}

typedef enum { JOURNAL_CLOSED, JOURNAL_OPEN, JOURNAL_UNKNOWN } journal_state_t;
static journal_state_t journal_state(void);

config_key_lookup_t config_get_refresh_token(char *out, size_t size) {
    out[0] = '\0';
    // Which pair is committed: a journal marker that can't be read leaves it unknown (as config_read_node_id()).
    journal_state_t journal = journal_state();
    if (journal == JOURNAL_UNKNOWN) return CONFIG_KEY_LOOKUP_ERROR;
    bool open = journal == JOURNAL_OPEN;
    if (!open && config_key_lookup(TOKEN_UPDATE_KEY) != CONFIG_KEY_NOT_FOUND) {
        // A token update a failed write left journalled (or one that can't be read): its pair is the committed one.
        char *access = calloc(1, size);
        bool read = access && config_get_token_pair(access, size, out, size);
        if (access) {
            for (volatile char *c = access; c < access + size; c++) *c = 0;
            free(access);
        }
        return read ? CONFIG_KEY_FOUND : CONFIG_KEY_LOOKUP_ERROR;
    }
    // A journal open: the committed pair is the one kept aside.
    const char *key = open ? "rp_rt" : "refresh_token";
    config_key_lookup_t found = config_key_lookup(key);
    if (found != CONFIG_KEY_FOUND) return found;
    return config_get_str(key, out, size) && out[0] ? CONFIG_KEY_FOUND : CONFIG_KEY_LOOKUP_ERROR;
}

bool config_get_node_id(char *out, size_t size) {
    return config_read_node_id(out, size) == CONFIG_KEY_FOUND;
}

config_key_lookup_t config_read_node_id(char *out, size_t size) {
    out[0] = '\0';
    // Which key holds the id in use: a journal marker that can't be read leaves it unknown, never either key's answer.
    journal_state_t journal = journal_state();
    if (journal == JOURNAL_UNKNOWN) return CONFIG_KEY_LOOKUP_ERROR;
    const char *key = journal == JOURNAL_OPEN ? "rp_node" : "node_id";
    config_key_lookup_t found = config_key_lookup(key);
    if (found != CONFIG_KEY_FOUND) return found;
    // There, but read back empty or not at all: unreadable, never "none".
    return config_get_str(key, out, size) && out[0] ? CONFIG_KEY_FOUND : CONFIG_KEY_LOOKUP_ERROR;
}

bool config_get_proof_key_hex(char *out, size_t size) {
    return config_get_str(config_reprovision_open() ? "rp_k" : "mg_proof_k", out, size) && out[0];
}

uint64_t config_get_token_expires(void) {
    char s[24];
    // While a journal is open the committed pair is the one kept aside, and
    // its expiry with it.
    const char *key = config_reprovision_open() ? "rp_exp" : TOKEN_EXPIRES_KEY;
    if (!config_get_str(key, s, sizeof(s))) return 0;
    return parse_token_expires(s);
}

bool config_store_encrypted(void) {
    return s_nvs_encrypted;
}

bool config_get_str(const char *key, char *out, size_t buf_size) {
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = buf_size;
    esp_err_t err = nvs_get_str(h, key, out, &len);
    nvs_close(h);
    return err == ESP_OK;
}

static esp_err_t write_str(const char *key, const char *value) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, key, value);
    // A string goes on one page: diagnostics give a setting their room rather than keep it out (a token
    // pair that can't be written is erased).
    if (err == ESP_ERR_NVS_NOT_ENOUGH_SPACE && s_make_room && s_make_room()) {
        ESP_LOGW(TAG, "set %s: no room until the diagnostics gave theirs; again", key);
        err = nvs_set_str(h, key, value);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "set %s failed: %s", key, esp_err_to_name(err));
        return err;
    }
#if CONFIG_MUSE_PIXEL_AVATAR
    pixel_owner_changed(key); /* committed owner boundary, not a speculative VM switch */
#endif
    return ESP_OK;
}

bool config_set_str(const char *key, const char *value) {
    // Some Wi-Fi/proxy/settings writers do not take the app's auth lock. Join
    // the writer set BEFORE checking the latch: reset either observes us and
    // defers cleanup, or we observe reset and never start an NVS write.
    atomic_fetch_add(&s_config_writers, 1);
    bool ok = !atomic_load(&s_owner_reset_blocked)
        && !atomic_load(&s_owner_reset_reboot_required) && write_str(key, value) == ESP_OK;
    atomic_fetch_sub(&s_config_writers, 1);
    // Every pair writer stores the access token last: the pair there now is a setup's own, not the one withheld
    // (unless a rollback is putting that one back).
    if (ok && !strcmp(key, "access_token") && !atomic_load(&s_restoring_withheld)) {
        atomic_store(&s_credentials_withheld, false);
    }
    return ok;
}

bool config_erase_key(const char *key) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "open for erase %s failed: %s", key,
                 esp_err_to_name(err));
        return false;
    }
    err = nvs_erase_key(h, key);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "erase %s failed: %s", key, esp_err_to_name(err));
        return false;
    }
#if CONFIG_MUSE_PIXEL_AVATAR
    if (err == ESP_OK) pixel_owner_changed(key);   /* a key that wasn't there changed nothing */
#endif
    return true;
}

config_key_lookup_t config_key_lookup(const char *key) {
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        // A read-only open of a namespace never written yet (a factory unit, or the setup partition erased):
        // no key is there. Absent, not unreadable, so a factory unit reads as not set up on every layer.
        return CONFIG_KEY_NOT_FOUND;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "lookup %s failed to open NVS: %s", key,
                 esp_err_to_name(err));
        return CONFIG_KEY_LOOKUP_ERROR;
    }
    size_t len = 0;
    err = nvs_get_str(h, key, NULL, &len);
    nvs_close(h);
    if (err == ESP_OK) return CONFIG_KEY_FOUND;
    if (err == ESP_ERR_NVS_NOT_FOUND) return CONFIG_KEY_NOT_FOUND;
    ESP_LOGW(TAG, "lookup %s failed: %s", key, esp_err_to_name(err));
    return CONFIG_KEY_LOOKUP_ERROR;
}

static bool keys_are_absent(const char *const *keys, size_t key_count) {
    bool absent = true;
    for (size_t i = 0; i < key_count; i++) {
        config_key_lookup_t state = config_key_lookup(keys[i]);
        if (state != CONFIG_KEY_NOT_FOUND) {
            ESP_LOGE(TAG, "credential %s was not verified absent (state=%d)",
                     keys[i], (int)state);
            absent = false;
        }
    }
    return absent;
}

static bool clear_and_verify(const char *const *keys, size_t key_count) {
    bool erased = true;
    for (size_t i = 0; i < key_count; i++) {
        if (!config_erase_key(keys[i])) erased = false;
    }
    bool absent = keys_are_absent(keys, key_count);
    return erased && absent;
}

bool config_erase_face(void) {
    // Every key mg_face.c keeps (the record, the pick, the Muse's name, the Size), and "owner", which an earlier
    // test build kept beside the record (the owner is in the record now).
    static const char *const keys[] = { "rec", "owner", "pick", "name", "size" };
    nvs_handle_t h;
    esp_err_t err = nvs_open(CONFIG_STORE_FACE_NS, NVS_READWRITE, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return true;   // never written
    if (err != ESP_OK) return false;
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]) && (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND); i++) {
        err = nvs_erase_key(h, keys[i]);
    }
    if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) err = nvs_commit(h);
    nvs_close(h);
    if (err != ESP_OK) ESP_LOGW(TAG, "face erase failed: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

static bool copy_key(const char *from, const char *to, bool past_hold);

bool config_clear_pairing(void) {
    if (atomic_load(&s_setup_held)) return false;   // held (config_hold_setup()): nothing goes until it's decided
    // The endpoints, then the re-provisioning journal's marker, before the
    // rest: boot must never restore what this erases, and while the marker
    // stays so do the copies it makes count (a reader takes them as the
    // committed setup), so they go only once it has.
    static const char *const first[] = {"api_url", "api_url_v2", "noise_host", "rp_open"};
    static const char *const keys[] = {
        "rp_at", "rp_rt", "rp_auth", "rp_k", "rp_wifi", "rp_user",
        "rp_api", "rp_api2", "rp_noise", "rp_hint", "rp_vm", "rp_svm", "rp_node", "rp_exp",
        "rp_dk", "rp_dkid", "rp_bvm", "rp_bvk", TOKEN_JOURNAL_KEY,
        "access_token",
        "refresh_token",
        "auth_token",
        "vm_url",
        "setup_vm",
        "username",
        "pair_sdk_hint",
        "mg_proof_k",
        "node_id",       // goes with the tokens it names
        "avatar_vm",     // avatar sync's VM: every image erases it, whether or not it syncs the avatar
        "tok_exp",
        "tok_update",
        // A token-only setup's mark that it skipped Wi-Fi: the setup's, not the network's. Kept, a clean-up that keeps
        // Wi-Fi (a setup's own) would read as that setup cut short at the next boot, which clears the Wi-Fi saved since.
        "setup_wifi",
    };
    // A Wi-Fi setup's staged mark goes last, once all it staged is verified gone: a token left behind keeps it, so no
    // boot takes that token for a pair from older firmware.
    static const char *const staged[] = {SETUP_STAGED_KEY};
    // The face goes with a set-up gadget's pairing. One never set up (no setup marker: a Wi-Fi setup staged and never
    // committed, a half-written pair) leaves the face set by hand before it, which a setup's commit takes
    // (config_erase_face()). A staged setup's device key binding goes with its tokens, once they're verified gone, and
    // before its mark.
    config_key_lookup_t marker = config_key_lookup(SETUP_COMPLETE_KEY);
    config_key_lookup_t staged_mark = marker == CONFIG_KEY_NOT_FOUND ? config_key_lookup(SETUP_STAGED_KEY)
                                                                     : CONFIG_KEY_NOT_FOUND;
    bool set_up = marker == CONFIG_KEY_FOUND, staged_setup = staged_mark == CONFIG_KEY_FOUND;
    journal_change_begin();   // the journal's marker and copies go too
    journal_state_t journal = journal_state();
    // Can't tell what it would retire, or whether the gadget was set up or staged: nothing goes.
    bool cleared = journal != JOURNAL_UNKNOWN && marker != CONFIG_KEY_LOOKUP_ERROR
                   && staged_mark != CONFIG_KEY_LOOKUP_ERROR;
    // Retiring a journal still open (a setup again cut short, its rollback not
    // finished): the committed binding is the kept-aside one, so it goes back
    // live first, and a clear that keeps the device key keeps that one, never
    // the staged one or none. An owner reset erases the binding anyway (its
    // latch makes it unusable meanwhile).
    if (cleared && journal == JOURNAL_OPEN && !atomic_load(&s_owner_reset_blocked)) {
        for (size_t i = 0; cleared && i < DEVICE_KEY_KEY_COUNT; i++) {
            cleared = copy_key(DEVICE_KEY_KEPT_KEYS[i], DEVICE_KEY_KEYS[i], true);   // the erase's own step
        }
    }
    cleared = cleared && clear_and_verify(first, sizeof(first) / sizeof(first[0]))
              && clear_and_verify(keys, sizeof(keys) / sizeof(keys[0]))
              && (!staged_setup || clear_and_verify(DEVICE_KEY_KEYS, DEVICE_KEY_KEY_COUNT))
              && clear_and_verify(staged, 1);
    journal_change_end();
    // The avatar face is the user's: it goes with a set-up gadget's
    // pairing, after the endpoints and credentials.
    if (set_up) (void)config_erase_face();
    return cleared;
}


// The record's value: "forget_wifi" for every unpair and reset; "keep_wifi" for a failed setup's clean-up, which is
// what firmware before every unpair forgot Wi-Fi wrote for its unpairs too, so an image an update rolls back to still
// reads it. One that can't be told apart from the other, a record found at boot finishes as an unpair: Wi-Fi too (a
// failed setup cut short loses the network it saved; a new setup brings one).
static const char *owner_reset_value(owner_reset_t scope) {
    return scope == OWNER_RESET_FORGET_WIFI ? "forget_wifi" : "keep_wifi";
}

static owner_reset_t read_owner_reset_into(char *value, size_t cap);

static owner_reset_t read_owner_reset(void) {
    char value[16];
    return read_owner_reset_into(value, sizeof(value));
}

static owner_reset_t read_owner_reset_into(char *value, size_t cap) {
    nvs_handle_t h;
    memset(value, 0, cap);
    esp_err_t err = nvs_open(NS, NVS_READONLY, &h);
    // A fresh partition has no homehub namespace yet. Only NOT_FOUND means
    // no intent; an unreadable/unknown marker must never authorize boot.
    if (err == ESP_ERR_NVS_NOT_FOUND) return OWNER_RESET_NONE;
    if (err != ESP_OK) return OWNER_RESET_ERROR;
    size_t len = cap;
    err = nvs_get_str(h, OWNER_RESET_KEY, value, &len);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return OWNER_RESET_NONE;
    if (err != ESP_OK) return OWNER_RESET_ERROR;
    if (strcmp(value, "keep_wifi") == 0 || strcmp(value, "forget_wifi") == 0) return OWNER_RESET_FORGET_WIFI;
    return OWNER_RESET_ERROR;
}



static const char *const WIFI_KEYS[] = {
    "ssid", "password", "wifi_auth", "wifi_channel", "wifi_others", "wifi_hidden",
    "wifi_proxy", "setup_wifi", "wifi_trial", "wifi_trial_f", "wifi_trial_o",
    "wifi_trial_r", "wifi_trial_n",
};
#define WIFI_KEY_COUNT (sizeof(WIFI_KEYS) / sizeof(WIFI_KEYS[0]))

bool config_unpair(void) {
    // The saved Wi-Fi goes with the pairing: none of the owner's networks stays.
    // The marker goes last, and only once both are verifiably gone: boot treats
    // tokens and Wi-Fi without the marker as a legacy pair and marks it complete
    // again, which would undo a half-finished unpair.
    return config_clear_pairing()
        && clear_and_verify(WIFI_KEYS, WIFI_KEY_COUNT)
        && config_clear_setup_complete();
}

bool config_store_owns(const char *key) {
    // Not in REPROVISION_KEYS, WIFI_KEYS or DEVICE_KEY_KEYS: the markers and the journals. Avatar sync's VM isn't
    // this store's to keep: config_clear_pairing() erases it with the pairing, and every owner change's sweep does,
    // so a new owner's setup never starts from the last owner's VM.
    static const char *const own[] = {
        "setup_complete", "rp_open", TOKEN_JOURNAL_KEY, "tok_update", "owner_reset", SETUP_STAGED_KEY,
    };
    for (size_t i = 0; i < REPROVISION_COUNT; i++) {
        if (!strcmp(key, REPROVISION_KEYS[i][0]) || !strcmp(key, REPROVISION_KEYS[i][1])) return true;
    }
    for (size_t i = 0; i < WIFI_KEY_COUNT; i++) {
        if (!strcmp(key, WIFI_KEYS[i])) return true;
    }
    for (size_t i = 0; i < DEVICE_KEY_KEY_COUNT; i++) {
        if (!strcmp(key, DEVICE_KEY_KEYS[i]) || !strcmp(key, DEVICE_KEY_KEPT_KEYS[i])) return true;
    }
    for (size_t i = 0; i < sizeof(own) / sizeof(own[0]); i++) {
        if (!strcmp(key, own[i])) return true;
    }
    return false;
}

static bool finish_owner_reset(owner_reset_t scope) {
    // The intent is already durable. An older writer may still be inside NVS;
    // leave the intent for retry/boot instead of racing its eventual commit.
    if (atomic_load(&s_config_writers) != 0) return false;
    const char *intent_keys[] = {OWNER_RESET_KEY};
    // No part of the binding may disappear until ALL credential state is
    // durably gone and read back absent. Each phase is repeatable after a cut.
    // Keep the scope marker until Wi-Fi (but a failed setup's) and the binding are gone. The setup marker goes after
    // the pairing and Wi-Fi (as config_unpair() erases it last).
    if (!config_clear_pairing()
        || (scope == OWNER_RESET_FORGET_WIFI && !clear_and_verify(WIFI_KEYS, WIFI_KEY_COUNT))
        || !config_clear_setup_complete()
        || !clear_and_verify(DEVICE_KEY_KEYS, DEVICE_KEY_KEY_COUNT)
        || !clear_and_verify(intent_keys, 1)) {
        return false;
    }
    // Full reset callers reboot. Until then, even queued Wi-Fi/keeper writes
    // that start after cleanup must not recreate the forgotten networks.
    if (scope == OWNER_RESET_FORGET_WIFI) {
        atomic_store(&s_owner_reset_reboot_required, true);
    }
    atomic_store(&s_owner_reset_blocked, false);
    return true;
}

bool config_unpair_until_restart(void) {
    // Writers join their set before checking the latch (config_set_str()): one
    // already in has passed it, so the erase waits for it.
    atomic_store(&s_owner_reset_reboot_required, true);
    return !config_writers_active() && config_unpair();
}

bool config_writers_active(void) {
    return atomic_load(&s_config_writers) != 0;
}

void config_hold_writes_until_restart(void) {
    atomic_store(&s_owner_reset_reboot_required, true);
}

bool config_owner_reset_recorded(void) {
    return read_owner_reset() == OWNER_RESET_FORGET_WIFI;   // any record (boot finishes each as an unpair)
}

bool config_resume_owner_reset(void) {
    return config_resume_owner_reset_forgetting(NULL);
}

bool config_resume_owner_reset_forgetting(bool (*forget_wifi_copies)(void)) {
    atomic_store(&s_credentials_withheld, false);   // each boot decides for itself whose tokens it uses (app.c)
    atomic_store(&s_setup_held, false);             // and what its setup marker says
    atomic_store(&s_owner_reset_blocked, true);
    owner_reset_t scope = read_owner_reset();
    if (scope == OWNER_RESET_ERROR) return false;
    // Every record finishes as an unpair: the other copies of the networks first, while the record still says so.
    if (scope == OWNER_RESET_FORGET_WIFI && forget_wifi_copies && !forget_wifi_copies()) return false;
    if (scope != OWNER_RESET_NONE && !finish_owner_reset(scope)) return false;
    s_written_scope = OWNER_RESET_NONE;
    // Boot calls this before starting any writers, so a completed full reset
    // may now admit a new setup. Runtime reset callers must not use this escape.
    atomic_store(&s_owner_reset_reboot_required, false);
    atomic_store(&s_owner_reset_blocked, false);
    return true;
}

bool config_make_room_for_reset(bool forget_wifi) {
    // Only entries whose loss leaves boot seeing the same set-up gadget: it
    // reads the setup marker, the access token, the network's name and a
    // gadget's proof key (setup_boot.h), all kept, and the re-provisioning
    // journal is left alone. A power cut from here leaves the owner a gadget to
    // reset again, never an unpaired one that kept their data.
    static const char *const keys[] = {"username", "pair_sdk_hint", "avatar_vm", "refresh_token"};
    // A Wi-Fi trial's copies of the networks go too (with no name, wifi_known
    // never reads them); the first network's kind stays with its name, so its
    // password gone never makes it an open network (wifi_known.h).
    static const char *const wifi[] = {"wifi_trial", "wifi_trial_f", "wifi_trial_o", "wifi_trial_r",
                                       "wifi_trial_n", "password", "wifi_others", "wifi_proxy",
                                       "wifi_channel", "wifi_hidden"};
    // A writer already inside NVS could put one back after its erase.
    if (atomic_load(&s_config_writers) != 0) return false;
    ESP_LOGW(TAG, "NVS full: erasing the last owner's entries a set-up gadget can do without");
    // The face is a set-up gadget's owner's (best effort, as config_clear_pairing() takes it). One never set up (a
    // first setup's failure cleanup) has no last owner: its face was set by hand, and stays.
    if (config_key_lookup(SETUP_COMPLETE_KEY) == CONFIG_KEY_FOUND) (void)config_erase_face();
    bool ok = clear_and_verify(keys, sizeof(keys) / sizeof(keys[0]));
    if (forget_wifi) ok = clear_and_verify(wifi, sizeof(wifi) / sizeof(wifi[0])) && ok;
    return ok;
}

static bool begin_owner_reset(owner_reset_t requested) {
    if (atomic_load(&s_setup_held)) return false;   // held: no reset recorded until it's decided
    atomic_store(&s_owner_reset_blocked, true);
    owner_reset_t previous = read_owner_reset();
    if (previous == OWNER_RESET_ERROR) return false;
    // A retry keeps the scope of this boot's record (a failed setup's stays one) and never narrows an unpair's; a record
    // this boot didn't write (boot finishes those first) finishes as an unpair, Wi-Fi too.
    owner_reset_t scope = previous == OWNER_RESET_NONE ? requested
                        : s_written_scope == OWNER_RESET_FAILED_SETUP && requested == OWNER_RESET_FAILED_SETUP
                            ? OWNER_RESET_FAILED_SETUP : OWNER_RESET_FORGET_WIFI;
    const char *value = owner_reset_value(scope);
    esp_err_t err = write_str(OWNER_RESET_KEY, value);
    if (err == ESP_ERR_NVS_NOT_ENOUGH_SPACE && config_make_room_for_reset(scope == OWNER_RESET_FORGET_WIFI)) {
        err = write_str(OWNER_RESET_KEY, value);   // still no room: no reset, and nothing it guards has gone
    }
    if (err == ESP_OK) s_written_scope = scope;   // written, whether or not it reads back now
    char stored[16];
    if (err != ESP_OK || read_owner_reset_into(stored, sizeof(stored)) == OWNER_RESET_ERROR || strcmp(stored, value) != 0) {
        return false;
    }
    if (!finish_owner_reset(scope)) return false;
    s_written_scope = OWNER_RESET_NONE;
    return true;
}

bool config_clear_failed_setup(void) {
    return begin_owner_reset(OWNER_RESET_FAILED_SETUP);
}

bool config_clear_setup(void) {
    return begin_owner_reset(OWNER_RESET_FORGET_WIFI);
}

bool config_clear_device_key(void) {
    // Explicit keyless provisioning is separate from owner reset. It must not
    // bypass a failed reset's credential-before-binding barrier.
    return !atomic_load(&s_owner_reset_blocked)
        && clear_and_verify(DEVICE_KEY_KEYS, DEVICE_KEY_KEY_COUNT);
}

bool config_set_device_key(const device_key_binding_t *binding) {
    if (atomic_load(&s_owner_reset_blocked)) return false;
    device_vm_kind_t parsed = DEVICE_VM_KIND_NONE;
    const char *kind = binding ? binding->vm_kind_name : NULL;
    if (!kind || !device_vm_kind_parse(kind, &parsed) || parsed != binding->vm_kind
        || !device_key_vm_id_valid(binding->vm_id)) {
        return false;
    }

    char key_b64[DEVICE_KEY_B64_LEN(DEVICE_KEY_BYTES) + 1];
    char key_id_b64[DEVICE_KEY_B64_LEN(DEVICE_KEY_ID_BYTES) + 1];
    bool ok = device_key_b64_encode(binding->key, DEVICE_KEY_BYTES,
                                    key_b64, sizeof(key_b64))
              && device_key_b64_encode(binding->key_id, DEVICE_KEY_ID_BYTES,
                                       key_id_b64, sizeof(key_id_b64))
              && config_set_str(BOUND_VM_KIND_KEY, kind)
              && config_set_str(BOUND_VM_ID_KEY, binding->vm_id)
              && config_set_str(DEVICE_KEY_ID_KEY, key_id_b64)
              && config_set_str(DEVICE_KEY_KEY, key_b64);
    device_key_wipe(key_b64, sizeof(key_b64));
    if (!ok) {
        ESP_LOGE(TAG, "device key write failed; clearing partial binding");
        config_clear_device_key();
    }
    return ok;
}

static bool get_b64_bytes(const char *key, uint8_t *out, size_t out_len) {
    // One spare byte so an over-long value fails the read instead of being
    // clipped into something that decodes.
    char b64[DEVICE_KEY_B64_LEN(DEVICE_KEY_BYTES) + 2];
    bool ok = config_get_str(key, b64, sizeof(b64))
              && device_key_b64_decode(b64, out, out_len);
    device_key_wipe(b64, sizeof(b64));
    if (!ok) device_key_wipe(out, out_len);
    return ok;
}

// The committed setup's binding: while a re-provisioning journal is open (a
// setup again under way, or one whose rollback hasn't finished), the one kept
// aside, as config_get_token_pair() reads the pair. A new binding is never
// read beside the old setup's tokens, nor a cleared one taken for keyless.
// A marker that can't be read makes the binding unusable, never the absent
// copies of a journal that isn't there.
static journal_state_t journal_state(void) {
    switch (config_key_lookup(REPROVISION_OPEN_KEY)) {
    case CONFIG_KEY_NOT_FOUND: return JOURNAL_CLOSED;
    case CONFIG_KEY_FOUND: {
        char value[2] = {0};
        if (!config_get_str(REPROVISION_OPEN_KEY, value, sizeof(value))) return JOURNAL_UNKNOWN;
        return value[0] == '1' ? JOURNAL_OPEN : JOURNAL_CLOSED;
    }
    default: return JOURNAL_UNKNOWN;
    }
}

typedef config_device_key_state_t (*binding_reader_t)(const char *const *names, void *ctx);
#define BINDING_READ_ATTEMPTS 50

// Runs read on the committed binding's keys, again until no journal change
// overlapped it; unusable if the journal keeps changing or can't be told.
static config_device_key_state_t read_committed_binding(binding_reader_t read, void *ctx) {
    for (int attempt = 0; attempt < BINDING_READ_ATTEMPTS; attempt++) {
        unsigned seq = atomic_load(&s_journal_seq);
        if ((seq & 1u) == 0) {
            journal_state_t journal = journal_state();
            config_device_key_state_t state = journal == JOURNAL_UNKNOWN
                ? CONFIG_DEVICE_KEY_UNUSABLE
                : read(journal == JOURNAL_OPEN ? DEVICE_KEY_KEPT_KEYS : DEVICE_KEY_KEYS, ctx);
            if (atomic_load(&s_journal_seq) == seq) return state;
        }
        journal_wait();
    }
    ESP_LOGW(TAG, "the device key binding kept changing while it was read; unusable for now");
    return CONFIG_DEVICE_KEY_UNUSABLE;
}

static bool get_bound_vm(const char *const *names, char *vm_id, size_t vm_id_cap,
                         device_vm_kind_t *kind, char *kind_name) {
    if (kind) *kind = DEVICE_VM_KIND_NONE;
    if (kind_name) kind_name[0] = '\0';
    if (!vm_id || vm_id_cap < DEVICE_KEY_VM_ID_MAX + 1) return false;
    char kind_str[DEVICE_VM_KIND_NAME_MAX + 1] = {0};
    device_vm_kind_t parsed = DEVICE_VM_KIND_NONE;
    if (!config_get_str(names[BINDING_VM_ID], vm_id, vm_id_cap)
        || !device_key_vm_id_valid(vm_id)
        || !config_get_str(names[BINDING_VM_KIND], kind_str, sizeof(kind_str))
        || !device_vm_kind_parse(kind_str, &parsed)) {
        vm_id[0] = '\0';
        return false;
    }
    if (kind) *kind = parsed;
    if (kind_name) memcpy(kind_name, kind_str, sizeof(kind_str));
    return true;
}

typedef struct {
    size_t index;
    uint8_t *out;
    size_t len;
} binding_bytes_t;

static config_device_key_state_t read_binding_bytes(const char *const *names, void *ctx) {
    binding_bytes_t *b = ctx;
    return get_b64_bytes(names[b->index], b->out, b->len) ? CONFIG_DEVICE_KEY_PRESENT
                                                           : CONFIG_DEVICE_KEY_UNUSABLE;
}

bool config_get_device_key(uint8_t out[DEVICE_KEY_BYTES]) {
    if (!out) return false;
    binding_bytes_t b = {BINDING_KEY, out, DEVICE_KEY_BYTES};
    if (read_committed_binding(read_binding_bytes, &b) == CONFIG_DEVICE_KEY_PRESENT) return true;
    device_key_wipe(out, DEVICE_KEY_BYTES);
    return false;
}

bool config_get_device_key_id(uint8_t out[DEVICE_KEY_ID_BYTES]) {
    if (!out) return false;
    binding_bytes_t b = {BINDING_KEY_ID, out, DEVICE_KEY_ID_BYTES};
    if (read_committed_binding(read_binding_bytes, &b) == CONFIG_DEVICE_KEY_PRESENT) return true;
    device_key_wipe(out, DEVICE_KEY_ID_BYTES);
    return false;
}

typedef struct {
    char *vm_id;
    size_t vm_id_cap;
    device_vm_kind_t *kind;
    char *kind_name;
} bound_vm_read_t;

static config_device_key_state_t read_bound_vm(const char *const *names, void *ctx) {
    bound_vm_read_t *r = ctx;
    return get_bound_vm(names, r->vm_id, r->vm_id_cap, r->kind, r->kind_name) ? CONFIG_DEVICE_KEY_PRESENT
                                                                              : CONFIG_DEVICE_KEY_UNUSABLE;
}

bool config_get_bound_vm(char *vm_id, size_t vm_id_cap, device_vm_kind_t *kind,
                         char *kind_name) {
    bound_vm_read_t r = {vm_id, vm_id_cap, kind, kind_name};
    if (read_committed_binding(read_bound_vm, &r) == CONFIG_DEVICE_KEY_PRESENT) return true;
    if (kind) *kind = DEVICE_VM_KIND_NONE;
    if (kind_name) kind_name[0] = '\0';
    if (vm_id && vm_id_cap) vm_id[0] = '\0';
    return false;
}

static config_device_key_state_t binding_state(const char *const *names, void *ctx) {
    (void)ctx;
    if (atomic_load(&s_owner_reset_blocked)) return CONFIG_DEVICE_KEY_UNUSABLE;
    size_t found = 0;
    for (size_t i = 0; i < DEVICE_KEY_KEY_COUNT; i++) {
        config_key_lookup_t state = config_key_lookup(names[i]);
        if (state == CONFIG_KEY_LOOKUP_ERROR) return CONFIG_DEVICE_KEY_UNUSABLE;
        if (state == CONFIG_KEY_FOUND) found++;
    }
    if (found == 0) return CONFIG_DEVICE_KEY_ABSENT;
    if (found != DEVICE_KEY_KEY_COUNT) {
        ESP_LOGE(TAG, "device key partly present (%u of %u keys)",
                 (unsigned)found, (unsigned)DEVICE_KEY_KEY_COUNT);
        return CONFIG_DEVICE_KEY_UNUSABLE;
    }

    uint8_t key[DEVICE_KEY_BYTES];
    uint8_t key_id[DEVICE_KEY_ID_BYTES];
    char vm_id[DEVICE_KEY_VM_ID_MAX + 1];
    bool ok = get_b64_bytes(names[BINDING_KEY], key, sizeof(key))
              && get_b64_bytes(names[BINDING_KEY_ID], key_id, sizeof(key_id))
              && get_bound_vm(names, vm_id, sizeof(vm_id), NULL, NULL);
    device_key_wipe(key, sizeof(key));
    if (!ok) {
        ESP_LOGE(TAG, "stored device key is malformed");
        return CONFIG_DEVICE_KEY_UNUSABLE;
    }
    return CONFIG_DEVICE_KEY_PRESENT;
}

config_device_key_state_t config_device_key_state(void) {
    return read_committed_binding(binding_state, NULL);
}

typedef struct {
    char *key_b64;
    size_t key_cap;
    char *key_id_b64;
    size_t key_id_cap;
    char *vm_id;
    size_t vm_id_cap;
    char *vm_kind;
    size_t vm_kind_cap;
} binding_text_t;

static void wipe_binding_text(binding_text_t *b) {
    if (b->key_cap) device_key_wipe(b->key_b64, b->key_cap);
    if (b->key_id_cap) b->key_id_b64[0] = '\0';
    if (b->vm_id_cap) b->vm_id[0] = '\0';
    if (b->vm_kind_cap) b->vm_kind[0] = '\0';
}

static config_device_key_state_t read_binding_text(const char *const *names, void *ctx) {
    binding_text_t *b = ctx;
    wipe_binding_text(b);
    config_device_key_state_t state = binding_state(names, NULL);
    if (state != CONFIG_DEVICE_KEY_PRESENT) return state;
    // Validated just above; read again as stored, and refuse a value that
    // doesn't fit rather than clip it.
    if (config_get_str(names[BINDING_KEY], b->key_b64, b->key_cap)
        && config_get_str(names[BINDING_KEY_ID], b->key_id_b64, b->key_id_cap)
        && config_get_str(names[BINDING_VM_ID], b->vm_id, b->vm_id_cap)
        && config_get_str(names[BINDING_VM_KIND], b->vm_kind, b->vm_kind_cap)) {
        return CONFIG_DEVICE_KEY_PRESENT;
    }
    wipe_binding_text(b);
    return CONFIG_DEVICE_KEY_UNUSABLE;
}

config_device_key_state_t config_get_device_key_text(char *key_b64, size_t key_cap,
                                                     char *key_id_b64, size_t key_id_cap,
                                                     char *vm_id, size_t vm_id_cap,
                                                     char *vm_kind, size_t vm_kind_cap) {
    binding_text_t b = {key_b64, key_cap, key_id_b64, key_id_cap, vm_id, vm_id_cap, vm_kind, vm_kind_cap};
    config_device_key_state_t state = read_committed_binding(read_binding_text, &b);
    if (state != CONFIG_DEVICE_KEY_PRESENT) wipe_binding_text(&b);
    return state;
}

bool config_is_provisioned(void) {
    if (atomic_load(&s_owner_reset_blocked) || atomic_load(&s_credentials_withheld)) return false;
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = 0;
    esp_err_t err = nvs_get_str(h, "access_token", NULL, &len);
    if (err != ESP_OK || len <= 1) {
        len = 0;
        err = nvs_get_str(h, "auth_token", NULL, &len);
    }
    nvs_close(h);
    return err == ESP_OK && len > 1;
}

config_setup_t config_setup_state(void) {
    if (atomic_load(&s_setup_held)) return CONFIG_SETUP_UNKNOWN;
    char value[2] = {0};
    switch (config_key_lookup(SETUP_COMPLETE_KEY)) {
    case CONFIG_KEY_NOT_FOUND: return CONFIG_SETUP_UNSET;
    case CONFIG_KEY_FOUND:
        // "1" is the only value ever written (config_mark_setup_complete()); anything else read back says nothing.
        if (!config_get_str(SETUP_COMPLETE_KEY, value, sizeof(value))) return CONFIG_SETUP_UNKNOWN;
        return strcmp(value, "1") == 0 ? CONFIG_SETUP_DONE : CONFIG_SETUP_UNKNOWN;
    default: return CONFIG_SETUP_UNKNOWN;
    }
}

void config_hold_setup(void) {
    atomic_store(&s_setup_held, true);
    atomic_store(&s_credentials_withheld, true);
}

bool config_setup_held(void) {
    return atomic_load(&s_setup_held);
}

void config_release_setup_hold(void) {
    atomic_store(&s_setup_held, false);
}

bool config_setup_complete(void) {
    return config_setup_state() == CONFIG_SETUP_DONE;
}

bool config_setup_unset(void) {
    return config_setup_state() == CONFIG_SETUP_UNSET;
}

bool config_setup_complete_or_unreadable(void) {
    return !config_setup_unset();
}

bool config_set_up_or_unreadable(void) {
    // Tokens withheld are no proof the gadget is unset either: a boot couldn't tell whose they are.
    if (atomic_load(&s_credentials_withheld)) return true;
    if (config_setup_complete_or_unreadable() || config_is_provisioned()) return true;
    // A device token that's there but can't be read is no proof the gadget is unset.
    return config_key_lookup("access_token") == CONFIG_KEY_LOOKUP_ERROR
           || config_key_lookup("auth_token") == CONFIG_KEY_LOOKUP_ERROR;
}

bool config_mark_setup_complete(void) {
    if (atomic_load(&s_setup_held)) return false;
    return config_set_str(SETUP_COMPLETE_KEY, "1");
}

bool config_wifi_skipped(void) {
    char value[8] = {0};
    return config_get_str(SETUP_WIFI_KEY, value, sizeof(value))
           && strcmp(value, "skipped") == 0;
}

bool config_mark_wifi_skipped(void) {
    return config_set_str(SETUP_WIFI_KEY, "skipped");
}

bool config_mark_setup_staged(void) {
    return config_set_str(SETUP_STAGED_KEY, "1");
}

bool config_mark_setup_committing(void) {
    return config_set_str(SETUP_STAGED_KEY, SETUP_STAGED_COMMITTING);
}

void config_withhold_credentials(void) {
    atomic_store(&s_credentials_withheld, true);
}

bool config_credentials_withheld(void) {
    return atomic_load(&s_credentials_withheld);
}

bool config_setup_staged_or_unreadable(void) {
    return config_key_lookup(SETUP_STAGED_KEY) != CONFIG_KEY_NOT_FOUND;
}

bool config_clear_setup_complete(void) {
    const char *keys[] = {SETUP_COMPLETE_KEY};
    return clear_and_verify(keys, sizeof(keys) / sizeof(keys[0]));
}

// ---- Re-provisioning journal ------------------------------------------------

// Copies one key's value to another key, an absent value as an absent key.
// past_hold: the erase's own step (config_clear_pairing() putting the committed binding back), which goes on while
// config writes are held until a restart (config_unpair_until_restart()); every other copy is an ordinary write.
static bool copy_key(const char *from, const char *to, bool past_hold) {
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = 0;
    esp_err_t err = nvs_get_str(h, from, NULL, &len);
    char *value = NULL;
    size_t cap = 0;   /* what was allocated: the second read sets len to the value's size now, which can differ */
    if (err == ESP_OK) {
        cap = len ? len : 1;
        value = malloc(cap);
        if (!value) {
            nvs_close(h);
            return false;
        }
        err = nvs_get_str(h, from, value, &len);
    }
    nvs_close(h);
    bool ok;
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ok = config_erase_key(to);
    } else {
        ok = err == ESP_OK && (past_hold ? write_str(to, value) == ESP_OK : config_set_str(to, value));
    }
    if (value) {
        wipe(value, cap);
        free(value);
    }
    if (!ok) ESP_LOGW(TAG, "copying %s to %s failed", from, to);
    return ok;
}

static bool erase_backups(void) {
    bool ok = config_erase_key(TOKEN_JOURNAL_KEY);
    for (size_t i = 0; i < REPROVISION_COUNT; i++) {
        if (!config_erase_key(REPROVISION_KEYS[i][1])) ok = false;
    }
    return ok;
}

config_journal_t config_reprovision_state(void) {
    journal_state_t state = journal_state();
    if (state == JOURNAL_UNKNOWN) state = journal_state();   // a read that failed: again
    if (state == JOURNAL_CLOSED) s_seen_closed = true;
    return state == JOURNAL_OPEN ? CONFIG_JOURNAL_OPEN
           : state == JOURNAL_CLOSED ? CONFIG_JOURNAL_CLOSED : CONFIG_JOURNAL_UNKNOWN;
}

bool config_reprovision_open(void) {
    // A marker that can't be read counts as open: the kept-aside setup stays
    // the one in use rather than a half-written new one.
    config_key_lookup_t found = config_key_lookup(REPROVISION_OPEN_KEY);
    if (found != CONFIG_KEY_FOUND) return found == CONFIG_KEY_LOOKUP_ERROR;
    char value[2] = {0};
    return !config_get_str(REPROVISION_OPEN_KEY, value, sizeof(value)) || value[0] == '1';
}

static bool reprovision_rollback(void);

static bool reprovision_begin(bool token_update) {
    s_seen_closed = false;   // from here a journal may be open
    // A marker that can't be read: whether there are copies to keep is
    // unknown, so nothing is written (a rollback would put back copies that
    // may not exist over the live setup).
    journal_state_t journal = journal_state();
    if (journal == JOURNAL_UNKNOWN) {
        ESP_LOGE(TAG, "the re-provisioning marker can't be read; refusing a new setup");
        return false;
    }
    // A journal still open (a rollback that failed): its copies are the only
    // intact setup. Put them back first; a new transaction never copies the
    // mixed live keys over them.
    if (journal == JOURNAL_OPEN && !reprovision_rollback()) {
        ESP_LOGE(TAG, "the last setup's rollback is still unfinished; refusing a new one");
        return false;
    }
    // A re-setup beside an earlier owner change's marks (its cleanup still owed, or a mark that can't be read): none
    // begins until boot has finished that cleanup. Its rollback erases the marks beside it as its own, which would take
    // that owed cleanup with them. A token update leaves them, so it goes on.
    for (size_t i = 0; !token_update && i < sizeof(SETUP_COMMIT_MARKS) / sizeof(SETUP_COMMIT_MARKS[0]); i++) {
        config_key_lookup_t mark = config_key_lookup(SETUP_COMMIT_MARKS[i]);
        if (mark == CONFIG_KEY_LOOKUP_ERROR) mark = config_key_lookup(SETUP_COMMIT_MARKS[i]);   // a read that failed: again
        if (mark != CONFIG_KEY_NOT_FOUND) {
            ESP_LOGE(TAG, "an earlier owner change's cleanup is still owed (%s); refusing a new setup",
                     SETUP_COMMIT_MARKS[i]);
            return false;
        }
    }
    // Copies first, the marker last: a power loss before the marker leaves
    // copies nothing restores (boot erases them). Which kind it is goes first.
    bool ok = config_erase_key(REPROVISION_OPEN_KEY)
              && (token_update ? config_set_str(TOKEN_JOURNAL_KEY, "1") : config_erase_key(TOKEN_JOURNAL_KEY));
    for (size_t i = 0; ok && i < REPROVISION_COUNT; i++) {
        ok = copy_key(REPROVISION_KEYS[i][0], REPROVISION_KEYS[i][1], false);
    }
    ok = ok && config_set_str(REPROVISION_OPEN_KEY, "1");
    if (!ok) {
        (void)config_erase_key(REPROVISION_OPEN_KEY);
        (void)erase_backups();
        ESP_LOGE(TAG, "couldn't keep the old setup aside; nothing changed");
    }
    atomic_store(&s_journal_withheld, ok && atomic_load(&s_credentials_withheld));
    if (ok) s_journal_kind = token_update ? JOURNAL_KIND_TOKEN : JOURNAL_KIND_RESETUP;
    return ok;
}

static bool journal_begin(bool token_update) {
    journal_change_begin();
    bool ok = reprovision_begin(token_update);
    journal_change_end();
    return ok;
}

bool config_reprovision_begin(void) {
    return journal_begin(false);
}

bool config_reprovision_commit(void) {
    journal_change_begin();
    // The commit point: from here the new values are the setup.
    bool ok = config_erase_key(REPROVISION_OPEN_KEY);
    if (ok) s_journal_kind = JOURNAL_KIND_NONE;
    if (ok && !erase_backups()) ESP_LOGW(TAG, "old setup copies not erased yet (boot erases them)");
    journal_change_end();
    return ok;
}

static bool reprovision_rollback(void) {
    journal_state_t journal = journal_state();
    if (journal == JOURNAL_UNKNOWN) return false;   // never copies that may not exist over the setup
    if (journal == JOURNAL_CLOSED) {
        (void)erase_backups();
        return true;
    }
    bool ok = true;
    // The pair put back is the one boot withheld: withheld again before it's readable, and while it's written.
    bool withheld = atomic_load(&s_journal_withheld);
    if (withheld) {
        atomic_store(&s_credentials_withheld, true);
        atomic_store(&s_restoring_withheld, true);
    }
    for (size_t i = 0; i < REPROVISION_COUNT; i++) {
        if (!copy_key(REPROVISION_KEYS[i][1], REPROVISION_KEYS[i][0], false)) ok = false;
    }
    atomic_store(&s_restoring_withheld, false);
    // Then a re-setup's marks, of the owner change it never committed (SETUP_COMMIT_MARKS); a token update's leaves
    // them. Which it is: this run's own (s_journal_kind), else its tag (TOKEN_JOURNAL_KEY, read again if a read
    // failed). Still unreadable, it's unknown: the journal stays open, the marks as they are, for a retry or the next
    // boot (never erased as a re-setup's when they may be owed).
    config_key_lookup_t token = s_journal_kind == JOURNAL_KIND_TOKEN     ? CONFIG_KEY_FOUND
                                : s_journal_kind == JOURNAL_KIND_RESETUP ? CONFIG_KEY_NOT_FOUND
                                                                         : config_key_lookup(TOKEN_JOURNAL_KEY);
    if (token == CONFIG_KEY_LOOKUP_ERROR) token = config_key_lookup(TOKEN_JOURNAL_KEY);
    if (token == CONFIG_KEY_LOOKUP_ERROR) {
        ESP_LOGE(TAG, "rollback: whether it's a token update can't be read; the journal stays open");
        ok = false;
    }
    for (size_t i = 0; ok && token != CONFIG_KEY_FOUND && i < sizeof(SETUP_COMMIT_MARKS) / sizeof(SETUP_COMMIT_MARKS[0]);
         i++) {
        if (!config_erase_key(SETUP_COMMIT_MARKS[i])) {
            ESP_LOGE(TAG, "rollback: the owner change's mark %s wasn't erased; the journal stays open",
                     SETUP_COMMIT_MARKS[i]);
            ok = false;
        }
    }
    // Only once every value is back does the journal go; until then a
    // retry, or the next boot, restores again.
    ok = ok && config_erase_key(REPROVISION_OPEN_KEY);
    if (ok) {
        s_rolled_back_token = token == CONFIG_KEY_FOUND;
        s_journal_kind = JOURNAL_KIND_NONE;
        (void)erase_backups();
    }
    return ok;
}

bool config_reprovision_rollback(void) {
    journal_change_begin();
    bool ok = reprovision_rollback();
    journal_change_end();
    return ok;
}

static config_recover_t reprovision_recover(void);

config_recover_t config_reprovision_recover(void) {
    // Boot, before anything else changes the journal: a change a power cut
    // stopped left nothing in RAM, so none is under way.
    atomic_store(&s_journal_changing, false);
    atomic_store(&s_journal_seq, 0u);
    s_journal_kind = JOURNAL_KIND_NONE;   // nor which journal it was: its tag says
    journal_change_begin();
    config_recover_t result = reprovision_recover();
    journal_change_end();
    return result;
}

static config_recover_t reprovision_recover(void) {
    // What the journal says, read again if a read failed: a marker that can't
    // be read is never taken for an open journal whose rollback (finding it
    // closed) restores nothing, nor for a closed one.
    journal_state_t state = journal_state();
    if (state == JOURNAL_UNKNOWN) state = journal_state();
    if (state == JOURNAL_UNKNOWN && s_seen_closed) state = JOURNAL_CLOSED;   // read closed just before, none begun
    s_marks_count = false;
    if (state == JOURNAL_UNKNOWN) {
        ESP_LOGE(TAG, "the re-provisioning journal can't be read: left as it is");
        return CONFIG_RECOVER_FAILED;
    }
    if (state == JOURNAL_CLOSED) {
        s_marks_count = true;
        // Copies without the marker: a begin cut short, or a commit that
        // didn't get to erase them. Neither is part of the setup.
        bool found = config_key_lookup(TOKEN_JOURNAL_KEY) == CONFIG_KEY_FOUND;
        for (size_t i = 0; i < REPROVISION_COUNT && !found; i++) {
            found = config_key_lookup(REPROVISION_KEYS[i][1]) == CONFIG_KEY_FOUND;
        }
        if (found) (void)erase_backups();
        return CONFIG_RECOVER_NONE;
    }
    ESP_LOGW(TAG, "re-provisioning cut short before its commit: restoring the old setup");
    if (!reprovision_rollback()) {
        ESP_LOGE(TAG, "restoring the old setup failed");
        return CONFIG_RECOVER_FAILED;
    }
    s_marks_count = s_rolled_back_token;
    return CONFIG_RECOVER_RESTORED;
}

bool config_reprovision_marks_count(void) {
    return s_marks_count;
}
