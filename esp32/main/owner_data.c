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

#include "esp_log.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "muse_owner_keys.h"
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
#if CONFIG_MUSE_PHOTO_NOTES
#include "muse_settings.h"
#endif
#if CONFIG_MUSE_ENABLED
#include "muse_clock.h"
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
#if CONFIG_MUSE_AVATAR_SYNC && !CONFIG_MUSE_WASM_APPS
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
/* This file's own, for a crash dump partition (any board's table with one: the ESP-Mosaico's). */
#define CORE_NS "owner_data"
#define CORE_KEY "coredump"

enum { P_APPS = 1, P_FILES = 2, P_QUEUE = 4, P_CORE = 8 };

static const struct {
    unsigned bit;
    const char *label;   /* NULL: whatever the table calls it */
    esp_partition_subtype_t subtype;
} k_parts[] = {   /* the clips first: a queue forget is quick, and a new owner's clips come soon after */
    {P_QUEUE, "mg_queue", (esp_partition_subtype_t)0x4D},   /* partitions_muse.csv */
    {P_CORE, NULL, ESP_PARTITION_SUBTYPE_DATA_COREDUMP},     /* a panic's dump of RAM: whatever the owner's tasks held */
    {P_APPS, "apps", ESP_PARTITION_SUBTYPE_DATA_LITTLEFS},
    {P_FILES, "files", ESP_PARTITION_SUBTYPE_DATA_LITTLEFS},
};

static atomic_uint s_asked;                    /* partitions to wipe, taken by the task */
static atomic_flag s_running = ATOMIC_FLAG_INIT;
#ifdef QUEUE_OWNED
static const char *_Atomic s_why;              /* the last forget's, for the queue's log */
#endif
#ifdef FILES_LIVE
static atomic_bool s_files_busy;                /* a boot's wipe of the last run's files, until they're blank */
static atomic_bool s_files_closed;              /* a forget this run: closed to the avatar until the next boot */
#endif
static atomic_bool s_short_of_room;             /* the last forget failed only for a mark NVS had no room for */

/* ESP_ERR_NOT_FOUND only when the table has no such partition; any other error (an allocation that failed) is
 * never taken for that. */
static esp_err_t find(unsigned bit, const esp_partition_t **p)
{
    *p = NULL;
    for (size_t i = 0; i < sizeof(k_parts) / sizeof(k_parts[0]); i++) {
        if (k_parts[i].bit == bit) {
            return esp_partition_find_first_err(ESP_PARTITION_TYPE_DATA, k_parts[i].subtype, k_parts[i].label, p);
        }
    }
    return ESP_ERR_NOT_FOUND;
}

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

static void wipe(unsigned asked, uint32_t *buf)
{
    unsigned wiped = 0, erased = 0;
    for (size_t i = 0; i < sizeof(k_parts) / sizeof(k_parts[0]); i++) {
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
            ESP_LOGE(TAG, "\"%s\" not wiped (%d): the next boot tries again",
                     k_parts[i].label ? k_parts[i].label : "coredump", err);
        }
    }
    /* The marks go only once everything they cover is blank. */
    if (wiped & P_CORE) (void)mark(CORE_NS, CORE_KEY, false, NULL);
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

typedef struct {
    const char *ns, *key;
} owner_key_t;

static const owner_key_t k_keys[] = {MUSE_OWNER_KEYS};
static const owner_key_t k_lock_keys[] = {MUSE_OWNER_LOCK_KEYS};
static const owner_key_t k_wifi_keys[] = {MUSE_OWNER_WIFI_KEYS};
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

/* The owner's records beside the pairing (muse_owner_keys.h), whichever image wrote them: erased, then read back. A
 * namespace never written holds none, and opening it to write would create it, which takes an entry. */
static bool forget_keys(const owner_key_t *keys, size_t n)
{
    bool ok = true;
    for (size_t i = 0; i < n; i++) {
        nvs_handle_t h;
        esp_err_t err = nvs_open(keys[i].ns, NVS_READONLY, &h);
        if (err == ESP_ERR_NVS_NOT_FOUND) continue;
        if (err == ESP_OK) {
            nvs_close(h);
            err = nvs_open(keys[i].ns, NVS_READWRITE, &h);
        }
        if (err == ESP_OK) {
            err = nvs_erase_key(h, keys[i].key);
            if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) err = nvs_commit(h);
            if (err == ESP_OK && nvs_find_key(h, keys[i].key, NULL) != ESP_ERR_NVS_NOT_FOUND) err = ESP_FAIL;
            nvs_close(h);
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "the last owner's %s/%s wasn't erased (%d)", keys[i].ns, keys[i].key, err);
            ok = false;
        }
    }
    return ok;
}

bool owner_data_forget(const char *why)
{
    /* The microphone and the camera stop now, not at the next boot: the owner's opt-ins are theirs alone. */
#if CONFIG_MUSE_WAKEWORD_ENABLE
    muse_wakeword_set_enabled(false);
#endif
#if CONFIG_MUSE_PHOTO_NOTES
    muse_settings_set_photo_notes(false);
#endif
#if CONFIG_MUSE_ENABLED
    muse_clock_forget_owner();   /* its copy first: a later clock update could store it again */
#endif
#if CONFIG_MUSE_BOARD_WXM_WG1200
    wg1200_weather_forget_owner();   /* its copies first: the weather task can't write them back once erased */
#endif
    /* The records first: they go anyway, and the entries they free make room for the marks. */
    bool erased = forget_keys(k_keys, COUNT(k_keys));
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
        /* Closed to the avatar from here until the next boot, so no mount meets a raw erase and no new owner's
         * file meets a wipe left marked; the gadget restarts before a new owner. Erased now when it hasn't mounted
         * them, else at the next boot before it does. */
        atomic_store(&s_files_closed, true);
        if (muse_avatar_files_mounted()) ask &= ~(unsigned)P_FILES;
#endif
    }
#endif
    if (find(P_CORE, &p) != ESP_ERR_NOT_FOUND) {
        bool full = false;
        bool marked = mark(CORE_NS, CORE_KEY, true, &full);
        others = others && (marked || full);
        short_of_room = short_of_room || full;
        recorded = marked && recorded;
        ask |= P_CORE;
    }
    esp_err_t queue = find(P_QUEUE, &p);
    if (queue != ESP_ERR_NOT_FOUND) {   /* a lookup that failed marks it all */
        bool full = false;
        bool marked = mark_queue(queue == ESP_OK ? (uint32_t)p->size : UINT32_MAX, &full);
        others = others && (marked || full);
        short_of_room = short_of_room || full;
        recorded = marked && recorded;
        ask |= P_QUEUE;
    }
    atomic_store(&s_short_of_room, !recorded && short_of_room && others);
    if (!erased) ESP_LOGE(TAG, "the last owner's records weren't all erased (%s)", why);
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

bool owner_data_forget_lock(void)
{
    return forget_keys(k_lock_keys, COUNT(k_lock_keys));
}

bool owner_data_forget_wifi(void)
{
    return forget_keys(k_wifi_keys, COUNT(k_wifi_keys));
}

bool owner_data_short_of_room(void)
{
    return atomic_load(&s_short_of_room);
}

void owner_data_resume(void)
{
    unsigned ask = owed(CORE_NS, CORE_KEY, false) ? P_CORE : 0;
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

bool owner_data_restart_owed(void)
{
#ifdef FILES_LIVE
    return atomic_load(&s_files_closed);
#else
    return false;
#endif
}

#ifdef FILES_LIVE
bool owner_data_files_busy(void)
{
    return atomic_load(&s_files_busy) || atomic_load(&s_files_closed);
}
#endif
