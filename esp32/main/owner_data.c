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

#include "owner_data.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config_store.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "muse_owner_keys.h"
#include "muse_restart.h"
#include "nvs.h"
#if CONFIG_MUSE_WASM_APPS
#include "muse_apps.h"
#endif
#if CONFIG_MUSE_GADGET_BLE_AUDIO
#include "mg_glue.h"
#endif
#if CONFIG_MUSE_BOARD_WXM_WG1200
#include "wg1200_weather.h"
#endif
#if CONFIG_MUSE_WAKEWORD_ENABLE
#include "muse_wakeword_glue.h"
#endif
#if CONFIG_MUSE_ENABLED
#include "muse_settings.h"
#endif

/* The Muse's NVS partition: on the WG1200 its own beside WeatherXM's (wxm_boot_mgr.c sends every nvs_open there). */
#if CONFIG_MUSE_BOARD_WXM_WG1200
#define MUSE_NVS "muse_nvs"
#else
#define MUSE_NVS "nvs"
#endif

/* Partitions this image erases itself: the rest have an owner here (owner_data.h). */
#if !CONFIG_MUSE_WASM_APPS
#define WIPE_APPS 1    /* apps and files */
#endif
#if CONFIG_MUSE_GADGET_BLE_AUDIO
#define QUEUE_OWNED 1  /* mg_ble wipes mg_queue, with or without the queue: asked from the wipe task, holding no lock */
#else
#define WIPE_QUEUE 1
#endif
#if (CONFIG_MUSE_AVATAR_SYNC || CONFIG_MUSE_PIXEL_AVATAR) && !CONFIG_MUSE_WASM_APPS
#define FILES_LIVE 1   /* the avatar mounts files: closed to it at a forget, erased once it can't be reading them */
#include "muse_avatar.h"
#endif

static const char *TAG = "link.owner_data";

/* The apps' store's mark (muse_apps_store.c): an image with apps wipes both partitions before showing either. */
#define APPS_NS "muse_apps"
#define APPS_KEY "forget"
/* The offline queue's (mg_ble.c): how far the clips may reach. An image with the queue erases that far first. */
#define QUEUE_NS "mg"
#define QUEUE_KEY "q_wipe"
/* This file's own: "p:" and the label for every other data partition this wipe erases, and the late part owed. */
#define MARK_NS "owner_data"
#define LATE_KEY "late"

/* P_OTHER: every raw partition (a forget's); P_MARKED: those whose mark is owed (a boot's). */
enum { P_APPS = 1, P_FILES = 2, P_QUEUE = 4, P_OTHER = 8, P_MARKED = 16 };

/* The partitions with a wipe of their own: their owners hold them mounted or read their marks. */
static const struct {
    unsigned bit;
    const char *label;
    esp_partition_subtype_t subtype;
} k_parts[] = {   /* the clips first: a queue forget is quick, and a new owner's clips come soon after */
    {P_QUEUE, "mg_queue", (esp_partition_subtype_t)0x4D},   /* partitions_muse.csv */
    {P_APPS, "apps", ESP_PARTITION_SUBTYPE_DATA_LITTLEFS},
    {P_FILES, "files", ESP_PARTITION_SUBTYPE_DATA_LITTLEFS},
};

typedef struct {
    const char *ns, *key;   /* key NULL: the whole namespace */
} owner_key_t;

static const owner_key_t k_keep[] = {MUSE_KEEP_KEYS};
static const owner_key_t k_keep_wifi[] = {MUSE_KEEP_WIFI_KEYS};
static const owner_key_t k_late[] = {MUSE_LATE_KEYS};
static const owner_key_t k_own[] = {MUSE_OWN_KEYS};
static const char *const k_keep_parts[] = {MUSE_KEEP_PARTITIONS};
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static atomic_uint s_asked;                    /* partitions to wipe, taken by the task */
static atomic_flag s_running = ATOMIC_FLAG_INIT;
#ifdef QUEUE_OWNED
static const char *_Atomic s_why;              /* the last forget's, for the queue's log */
#endif
#ifdef FILES_LIVE
static atomic_bool s_files_busy;                /* a boot's wipe of the last run's files, until they're blank */
#endif
static atomic_bool s_forgot;                    /* an owner's forget this run: what their settings left in RAM goes at a restart */
static atomic_bool s_files_closed;              /* a forget closed the avatar's files until the next boot */
static atomic_bool s_forgot_wifi;               /* ... one that forgot Wi-Fi */
static atomic_bool s_late_done;                 /* ... and its late part, once the pairing's erase was verified */
static atomic_bool s_swept_for_answer;          /* ... and its restart's sweep went before a new owner's first answer */
static atomic_bool s_short_of_room;             /* the last forget failed only for a mark NVS had no room for */

/* ESP_ERR_NOT_FOUND only when the table has no such partition; any other error (an allocation that failed) is
 * never taken for that. */
static esp_err_t find(unsigned bit, const esp_partition_t **p)
{
    *p = NULL;
    for (size_t i = 0; i < COUNT(k_parts); i++) {
        if (k_parts[i].bit == bit) {
            return esp_partition_find_first_err(ESP_PARTITION_TYPE_DATA, k_parts[i].subtype, k_parts[i].label, p);
        }
    }
    return ESP_ERR_NOT_FOUND;
}

/* A data partition an owner change leaves to others: firmware state (otadata, PHY init data, NVS keys, eFuse
 * emulation), any NVS partition (the Muse's own is wiped entry by entry; the others are their vendors'), the kept
 * labels, and those with a wipe of their own (k_parts: by label and subtype, as find() takes them). Every other one
 * is erased raw: a crash dump, and whatever a table adds. */
static bool not_raw(const esp_partition_t *p)
{
    switch (p->subtype) {
        case ESP_PARTITION_SUBTYPE_DATA_OTA:
        case ESP_PARTITION_SUBTYPE_DATA_PHY:
        case ESP_PARTITION_SUBTYPE_DATA_NVS:
        case ESP_PARTITION_SUBTYPE_DATA_NVS_KEYS:
        case ESP_PARTITION_SUBTYPE_DATA_EFUSE_EM:
            return true;
        default:
            break;
    }
    for (size_t i = 0; i < COUNT(k_keep_parts); i++) {
        if (!strcmp(p->label, k_keep_parts[i])) return true;
    }
    for (size_t i = 0; i < COUNT(k_parts); i++) {
        if (!strcmp(p->label, k_parts[i].label) && p->subtype == k_parts[i].subtype) return true;
    }
    return false;
}

/* A raw partition's mark: its label's start and a hash of all of it, so two labels alike in their first characters
 * never share one. */
static void raw_key(const esp_partition_t *p, char key[NVS_KEY_NAME_MAX_SIZE])
{
    uint16_t h = 0x811C;
    for (const char *c = p->label; *c; c++) h = (uint16_t)((h ^ (uint8_t)*c) * 0x0193);
    snprintf(key, NVS_KEY_NAME_MAX_SIZE, "p:%.9s%04x", p->label, h);
}

/* The crash dump's mark as firmware before the keep list wrote it: a wipe it left unfinished is finished too. */
#define LEGACY_CORE_KEY "coredump"

static bool commit(nvs_handle_t h, esp_err_t err)
{
    if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;   /* already cleared */
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

/* A mark's write: NVS out of room is told apart from every other failure. */
static esp_err_t full(esp_err_t err, bool *short_of_room)
{
    if (err == ESP_ERR_NVS_NOT_ENOUGH_SPACE && short_of_room) *short_of_room = true;
    return err;
}

/* A mark, read: only NVS saying there's none (no namespace, no key) is no wipe owed. Any other error, a mark it
 * couldn't read, is one owed: a boot never skips a wipe for a read that failed. */
static bool owed(const char *ns, const char *key, bool u32)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(ns, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return false;   /* never written */
    if (err != ESP_OK) return true;
    uint32_t to = 0;
    uint8_t on = 0;
    err = u32 ? nvs_get_u32(h, key, &to) : nvs_get_u8(h, key, &on);
    nvs_close(h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return false;
    return err != ESP_OK || to || on;
}

/* A u8 mark, set or cleared. Opening a namespace never written takes an entry too. */
static bool mark(const char *ns, const char *key, bool on, bool *short_of_room)
{
    nvs_handle_t h;
    if (full(nvs_open(ns, NVS_READWRITE, &h), short_of_room) != ESP_OK) return false;
    return commit(h, full(on ? nvs_set_u8(h, key, 1) : nvs_erase_key(h, key), short_of_room));
}

/* The clips' mark: how far they may reach, 0 clears it. */
static bool mark_queue(uint32_t to, bool *short_of_room)
{
    nvs_handle_t h;
    if (full(nvs_open(QUEUE_NS, NVS_READWRITE, &h), short_of_room) != ESP_OK) return false;
    return commit(h, full(to ? nvs_set_u32(h, QUEUE_KEY, to) : nvs_erase_key(h, QUEUE_KEY), short_of_room));
}

/* ---- the Muse's NVS: everything but the keep list ---- */

static bool listed(const owner_key_t *list, size_t n, const char *ns, const char *key)
{
    for (size_t i = 0; i < n; i++) {
        if (!strcmp(list[i].ns, ns) && (!list[i].key || !strcmp(list[i].key, key))) return true;
    }
    return false;
}

enum { EARLY, LATE, LATE_BONDS, WIFI_ONLY };   /* before the pairing's erase, or once it is verified (with no phone
                                                * to keep); WIFI_ONLY: the Wi-Fi driver's and Muse's copies alone */

/* Whether a sweep erases an entry: anything not kept, in its phase. Link's own pairing is config_store.c's; the BLE
 * stack's bonds are ble_server.c's, but for a late part with no phone to keep, whose mark stays until they're gone. */
static bool swept(const char *ns, const char *key, int phase, bool forget_wifi)
{
    if (phase == WIFI_ONLY) return listed(k_keep_wifi, COUNT(k_keep_wifi), ns, key);
    if (listed(k_own, COUNT(k_own), ns, key)) return phase == LATE_BONDS;
    if (phase == LATE_BONDS) phase = LATE;
    if (listed(k_keep, COUNT(k_keep), ns, key)) return false;
    if (!forget_wifi && listed(k_keep_wifi, COUNT(k_keep_wifi), ns, key)) return false;
    if (!listed(k_late, COUNT(k_late), ns, key)) return phase == EARLY;
    return phase == LATE && !(!strcmp(ns, MUSE_LINK_NS) && config_store_owns(key));
}

/* One entry, erased: ESP_ERR_NVS_NOT_FOUND already is. */
static bool erase_entry(const char *ns, const char *key)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(ns, NVS_READWRITE, &h);
    if (err == ESP_OK) err = commit(h, nvs_erase_key(h, key)) ? ESP_OK : ESP_FAIL;
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "the last owner's %s/%s wasn't erased (%d)", ns, key, err);
        return false;
    }
    return true;
}

#define BATCH 16      /* entries listed per pass: the iterator's entries move as they're erased */
#define PASSES 1024   /* 16384 entries, more than any NVS partition here holds; a pass that finds none ends it */

typedef struct {
    char ns[NVS_NS_NAME_MAX_SIZE], key[NVS_KEY_NAME_MAX_SIZE];
} entry_t;

/* Every entry the phase erases, whichever image or component wrote it, then read back: done once a pass finds none
 * left. A namespace never written holds none; nothing is created. false: one stayed, or NVS couldn't be read. */
static bool sweep(int phase, bool forget_wifi)
{
    entry_t *batch = calloc(BATCH, sizeof(*batch));
    if (!batch) return false;
    bool ok = false;
    for (int pass = 0; pass < PASSES; pass++) {
        size_t n = 0;
        nvs_iterator_t it = NULL;
        esp_err_t err = nvs_entry_find(MUSE_NVS, NULL, NVS_TYPE_ANY, &it);
        while (err == ESP_OK) {
            nvs_entry_info_t info;
            err = nvs_entry_info(it, &info);
            if (err == ESP_OK && swept(info.namespace_name, info.key, phase, forget_wifi)) {
                if (n == BATCH) break;   /* the rest next pass */
                memcpy(batch[n].ns, info.namespace_name, sizeof(batch[n].ns));
                memcpy(batch[n].key, info.key, sizeof(batch[n].key));
                n++;
            }
            if (err == ESP_OK) err = nvs_entry_next(&it);
        }
        nvs_release_iterator(it);
        if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGE(TAG, "NVS couldn't be read for the wipe (%d)", err);
            break;
        }
        if (!n) {
            ok = true;   /* nothing left of the owner's */
            break;
        }
        bool erased = true;
        for (size_t i = 0; i < n; i++) erased = erase_entry(batch[i].ns, batch[i].key) && erased;
        if (!erased) break;
    }
    free(batch);
    return ok;
}

/* ---- the partitions ---- */

#define BUF_WORDS 64   /* the wipe task's read buffer, on its stack */

static bool blank(const esp_partition_t *p, size_t off, size_t n, uint32_t *buf)
{
    for (size_t at = 0; at < n; at += BUF_WORDS * 4) {
        size_t len = n - at < BUF_WORDS * 4 ? n - at : BUF_WORDS * 4;
        if (esp_partition_read(p, off + at, buf, len) != ESP_OK) return false;
        for (size_t i = 0; i < len / 4; i++) {
            if (buf[i] != UINT32_MAX) return false;
        }
    }
    return true;
}

/* A sector at a time, each read back; blank ones are left alone. An erase stops the flash cache, so the rest of
 * the system, the idle tasks and their watchdog included, runs between sectors. */
static bool erase(const esp_partition_t *p, unsigned *erased, uint32_t *buf)
{
    const size_t sector = p->erase_size ? p->erase_size : 4096;
    bool ok = true;
    for (size_t off = 0; off + sector <= p->size; off += sector) {
        bool dirty = !blank(p, off, sector, buf);
        if (dirty) {
            bool done = esp_partition_erase_range(p, off, sector) == ESP_OK && blank(p, off, sector, buf);
            ok = ok && done;
            *erased += done;
        }
        vTaskDelay(dirty ? pdMS_TO_TICKS(10) : 1);
    }
    return ok;
}

/* Every data partition erased raw (not_raw()), each mark cleared once it's blank; marked: only those whose mark is
 * owed (a boot finishing a wipe; a mark it can't read is owed), so a table read that failed then never takes an
 * unmarked one. false: one wasn't, or the table couldn't be read. */
static bool wipe_raw(unsigned *erased, uint32_t *buf, bool marked)
{
    esp_partition_iterator_t it = NULL;
    esp_err_t err = esp_partition_find_err(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, NULL, &it);
    if (err == ESP_ERR_NOT_FOUND) return true;
    bool ok = err == ESP_OK;
    for (; it; it = esp_partition_next(it)) {
        const esp_partition_t *p = esp_partition_get(it);
        if (not_raw(p)) continue;
        char key[NVS_KEY_NAME_MAX_SIZE];
        raw_key(p, key);
        bool core = p->subtype == ESP_PARTITION_SUBTYPE_DATA_COREDUMP;
        if (marked && !owed(MARK_NS, key, false) && !(core && owed(MARK_NS, LEGACY_CORE_KEY, false))) continue;
        if (erase(p, erased, buf)) {
            (void)mark(MARK_NS, key, false, NULL);
            if (core) (void)mark(MARK_NS, LEGACY_CORE_KEY, false, NULL);
        } else {
            ESP_LOGE(TAG, "\"%s\" not wiped: the next boot tries again", p->label);
            ok = false;
        }
    }
    return ok;
}

static void wipe(unsigned asked, uint32_t *buf)
{
    unsigned wiped = 0, erased = 0;
    if ((asked & P_OTHER) && wipe_raw(&erased, buf, false)) wiped |= P_OTHER;
    if ((asked & P_MARKED) && !(asked & P_OTHER) && wipe_raw(&erased, buf, true)) wiped |= P_MARKED;
    if (asked & P_OTHER) asked &= ~(unsigned)P_MARKED;   /* covered */
    for (size_t i = 0; i < COUNT(k_parts); i++) {
        if (!(asked & k_parts[i].bit)) continue;
#ifdef QUEUE_OWNED
        if (k_parts[i].bit == P_QUEUE) {   /* its owner's wipe, which clears the mark when done */
            if (mg_glue_queue_forget(atomic_load(&s_why))) {
                wiped |= P_QUEUE;
            } else {
                ESP_LOGE(TAG, "the offline clips' wipe didn't start: the next boot does it");
            }
            continue;
        }
#endif
        const esp_partition_t *p;
        esp_err_t err = find(k_parts[i].bit, &p);
        if (err == ESP_ERR_NOT_FOUND || (err == ESP_OK && erase(p, &erased, buf))) {
            wiped |= k_parts[i].bit;
        } else {
            ESP_LOGE(TAG, "\"%s\" not wiped (%d): the next boot tries again", k_parts[i].label, err);
        }
    }
    /* The marks go only once everything they cover is blank. */
#ifdef WIPE_APPS
    if ((wiped & (P_APPS | P_FILES)) == (P_APPS | P_FILES) && mark(APPS_NS, APPS_KEY, false, NULL)) {
#ifdef FILES_LIVE
        /* A boot's wipe opens them again once they're gone and nothing marks them; a forget's keeps them closed
         * until the next boot, whatever pass of it comes last. */
        atomic_store(&s_files_busy, false);
#endif
    }
#endif
#ifdef WIPE_QUEUE
    if (wiped & P_QUEUE) (void)mark_queue(0, NULL);
#endif
    if (wiped == asked) ESP_LOGI(TAG, "the last owner's partitions wiped: %u sector(s) erased", erased);
}

static void wipe_task(void *arg)
{
    (void)arg;
    uint32_t buf[BUF_WORDS];
    for (;;) {
        unsigned asked;
        while ((asked = atomic_exchange(&s_asked, 0)) != 0) wipe(asked, buf);
        atomic_flag_clear(&s_running);
        /* Asked after the last exchange: go on, unless a new task already has. */
        if (!atomic_load(&s_asked) || atomic_flag_test_and_set(&s_running)) break;
    }
    vTaskDelete(NULL);
}

static void start(unsigned ask)
{
    atomic_fetch_or(&s_asked, ask);
    if (atomic_flag_test_and_set(&s_running)) return;   /* the running task takes it */
    if (xTaskCreate(wipe_task, "owner_wipe", 3584, NULL, tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
        atomic_flag_clear(&s_running);
        ESP_LOGE(TAG, "wipe task couldn't start: the next boot does it");
    }
}

/* Marks every partition erased raw. false: a mark wasn't recorded (*full: for lack of room), or the table couldn't
 * be read, so nothing tells which partitions are the owner's. */
static bool mark_raw(bool *any, bool *full)
{
    esp_partition_iterator_t it = NULL;
    esp_err_t err = esp_partition_find_err(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, NULL, &it);
    if (err == ESP_ERR_NOT_FOUND) return true;
    bool ok = err == ESP_OK;
    for (; it; it = esp_partition_next(it)) {
        const esp_partition_t *p = esp_partition_get(it);
        if (not_raw(p)) continue;
        char key[NVS_KEY_NAME_MAX_SIZE];
        raw_key(p, key);
        ok = mark(MARK_NS, key, true, full) && ok;
        *any = true;
    }
    return ok;
}

static bool forget(const char *why, bool forget_wifi, bool owned)
{
    atomic_store(&s_swept_for_answer, false);   /* this owner change sweeps for itself */
    if (owned) atomic_store(&s_forgot, true);
    if (owned && forget_wifi) atomic_store(&s_forgot_wifi, true);
    /* The microphone and the camera stop now, not at the restart: the owner's opt-ins are theirs alone. */
#if CONFIG_MUSE_WAKEWORD_ENABLE
    muse_wakeword_set_enabled(false);
#endif
#if CONFIG_MUSE_PHOTO_NOTES
    muse_settings_set_photo_notes(false);
#endif
#if CONFIG_MUSE_ENABLED
    muse_settings_set_voice_notes(false);   /* recording to send later */
#endif
#if CONFIG_MUSE_BOARD_WXM_WG1200
    wg1200_weather_forget_owner();   /* its copies first: the weather task writes them back on its own */
#endif
    /* The owner's entries first: they go anyway, and the room they free takes the marks. */
    bool erased = sweep(EARLY, forget_wifi);
    bool recorded = true, short_of_room = false;
#if CONFIG_MUSE_WASM_APPS
    recorded = muse_apps_forget_all(&short_of_room);   /* its mark first, then apps and files through LittleFS */
#endif
    bool others = erased && (recorded || short_of_room);   /* nothing but a full NVS failed */
    unsigned ask = 0;
    const esp_partition_t *p;
#ifdef WIPE_APPS
    if (find(P_APPS, &p) != ESP_ERR_NOT_FOUND || find(P_FILES, &p) != ESP_ERR_NOT_FOUND) {
        bool marked = mark(APPS_NS, APPS_KEY, true, &short_of_room);
        others = others && (marked || short_of_room);
        recorded = marked && recorded;
        ask |= P_APPS | P_FILES;
#ifdef FILES_LIVE
        /* Closed to the avatar from here until the next boot (owner_data_files_busy()), so no mount meets a raw erase
         * and no new owner's file meets a wipe left marked; the gadget restarts before a new owner. Erased now when it
         * hasn't mounted them, else at the next boot before it does. */
        atomic_store(&s_files_closed, true);
        if (muse_avatar_files_mounted()) ask &= ~(unsigned)P_FILES;
#endif
    }
#endif
    bool any = false, full = false;
    bool marked = mark_raw(&any, &full);
    others = others && (marked || full);
    short_of_room = short_of_room || full;
    recorded = marked && recorded;
    if (any || !marked) ask |= P_OTHER;
    esp_err_t queue = find(P_QUEUE, &p);
    if (queue != ESP_ERR_NOT_FOUND) {   /* a lookup that failed marks it all */
        full = false;
        marked = mark_queue(queue == ESP_OK ? (uint32_t)p->size : UINT32_MAX, &full);
        others = others && (marked || full);
        short_of_room = short_of_room || full;
        recorded = marked && recorded;
        ask |= P_QUEUE;
    }
    /* Last: the late part owed (owner_data_forget_late()), so a power cut once the pairing has gone finishes it. */
    full = false;
    marked = mark(MARK_NS, LATE_KEY, true, &full);
    others = others && (marked || full);
    short_of_room = short_of_room || full;
    recorded = marked && recorded;
    atomic_store(&s_short_of_room, !recorded && short_of_room && others);
    if (!erased) ESP_LOGE(TAG, "the last owner's settings weren't all erased (%s)", why);
    if (!recorded) {
        ESP_LOGE(TAG, "the last owner's wipe couldn't be recorded%s (%s)", short_of_room ? ": NVS is full" : "", why);
    }
    if (ask) {
#ifdef QUEUE_OWNED
        atomic_store(&s_why, why);
#endif
        ESP_LOGI(TAG, "wiping the last owner's partitions in the background (%s)", why);
        start(ask);
    }
    return erased && recorded;
}

bool owner_data_forget_late(bool bonds)
{
    /* The lock's own entries in their order first: its marker before the record (muse_passcode_esp.c). */
    bool ok = true;
    for (size_t i = 0; i < COUNT(k_late); i++) {
        if (k_late[i].key && !listed(k_keep, COUNT(k_keep), k_late[i].ns, k_late[i].key)) {
            nvs_handle_t h;
            esp_err_t err = nvs_open(k_late[i].ns, NVS_READONLY, &h);
            if (err == ESP_ERR_NVS_NOT_FOUND) continue;   /* never written: opening it to write would take an entry */
            if (err == ESP_OK) nvs_close(h);
            ok = (err == ESP_OK && erase_entry(k_late[i].ns, k_late[i].key)) && ok;
        }
    }
    ok = sweep(bonds ? LATE_BONDS : LATE, false) && ok;
    if (ok && owed(MARK_NS, LATE_KEY, false) && !mark(MARK_NS, LATE_KEY, false, NULL)) ok = false;   /* none: nothing written */
    if (ok) atomic_store(&s_late_done, true);
    return ok;
}

bool owner_data_late_owed(void)
{
    return owed(MARK_NS, LATE_KEY, false);
}

bool owner_data_short_of_room(void)
{
    return atomic_load(&s_short_of_room);
}

void owner_data_resume(void)
{
    unsigned ask = 0;
    esp_partition_iterator_t it = NULL;
    esp_err_t err = esp_partition_find_err(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, NULL, &it);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) ask |= P_MARKED;   /* can't tell: each mark read again */
    for (; it; it = esp_partition_next(it)) {
        const esp_partition_t *p = esp_partition_get(it);
        char key[NVS_KEY_NAME_MAX_SIZE];
        raw_key(p, key);
        if (!not_raw(p) && owed(MARK_NS, key, false)) ask |= P_MARKED;
        if (!not_raw(p) && p->subtype == ESP_PARTITION_SUBTYPE_DATA_COREDUMP && owed(MARK_NS, LEGACY_CORE_KEY, false)) {
            ask |= P_MARKED;
        }
    }
#ifdef WIPE_APPS
    if (owed(APPS_NS, APPS_KEY, false)) ask |= P_APPS | P_FILES;
#endif
#ifdef WIPE_QUEUE
    if (owed(QUEUE_NS, QUEUE_KEY, true)) ask |= P_QUEUE;
#endif
    if (!ask) return;
#ifdef FILES_LIVE
    if (ask & P_FILES) atomic_store(&s_files_busy, true);
#endif
    ESP_LOGW(TAG, "a wipe the last run left unfinished starts again");
    start(ask);
}

bool owner_data_forget(const char *why, bool forget_wifi)
{
    return forget(why, forget_wifi, true);
}

bool owner_data_forget_unowned(const char *why)
{
    return forget(why, false, false);
}

bool owner_data_restart_owed(void)
{
    return atomic_load(&s_forgot) || atomic_load(&s_files_closed);
}

/* Whatever a component wrote back since the forget (a setting saved from what it held in RAM) goes, in each part this
 * run did. The forget's marks, not this, carry what a power cut stopped; false: not all erased (before a new owner's
 * answer, that answer doesn't go: owner_data_sweep_before_answer()). */
static bool sweep_written_back(void)
{
    if (!atomic_load(&s_forgot)) return true;
    bool ok = sweep(EARLY, atomic_load(&s_forgot_wifi));
    if (atomic_load(&s_late_done)) ok = sweep(LATE, false) && ok;   /* never the bonds: a new owner's phone may keep its own */
    return ok;
}

/* The restart's own step (muse_restart_set_pre()), before the RAM goes; not again once it went before a new owner's
 * answer (owner_data_sweep_before_answer()), whose phone may have written since. */
static void sweep_at_restart(void)
{
    if (!atomic_load(&s_swept_for_answer)) (void)sweep_written_back();
}

bool owner_data_sweep_before_answer(void)
{
    if (!atomic_load(&s_forgot)) return true;
    /* Not all erased: the restart sweeps again (the last owner's never stay), so the caller sends no auth_ok. */
    if (!sweep_written_back()) return false;
    atomic_store(&s_swept_for_answer, true);
    return true;
}

bool owner_data_sweep_early(void)
{
    return sweep(EARLY, true);   /* the gadget is unpaired: an unpair, which takes the Wi-Fi copies too */
}

bool owner_data_forget_wifi_copies(void)
{
    return sweep(WIFI_ONLY, true);
}

void owner_data_sweep_at_restart(void)
{
    if (atomic_load(&s_forgot)) muse_restart_set_pre(sweep_at_restart);
}

#ifdef FILES_LIVE
bool owner_data_files_busy(void)
{
    return atomic_load(&s_files_busy) || atomic_load(&s_files_closed);
}
#endif
