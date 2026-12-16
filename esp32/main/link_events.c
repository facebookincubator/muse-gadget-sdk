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

#include "link_events.h"

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "noise_device_key_time.h"
#include "nvs.h"


#define TAG "link.events"

typedef struct {
    uint64_t at_us;   // since the start of the boot it was recorded in
    uint32_t unix_s;  // wall clock when recorded, 0 if unknown; earlier boots only
    uint32_t dma_free;
    uint32_t dma_largest;
    link_event_kind_t kind;
    bool earlier;     // saved by an earlier boot
    char detail[LINK_EVENTS_DETAIL_MAX];
} link_event_t;

static link_event_t *s_ring = NULL;
static size_t s_head = 0;  // next slot to write
static size_t s_len = 0;
// Events ever put in the ring; the event `back` places behind the newest is
// number s_seq - back.
static uint32_t s_seq = 0;
// When the latest session_up or session_down was recorded (0: none yet).
static int64_t s_session_change_us = 0;
static SemaphoreHandle_t s_lock = NULL;

// The NVS copy: slots le00..le15, written in turn. Each event carries its own
// sequence number, so the slots read back in order whatever a power cut
// stopped: nothing outside a slot says which is the oldest. The state below
// is guarded by s_store_lock, taken before s_lock when both are held.
// The slots sit in config_store.c's namespace, which every set-up gadget has:
// NVS never deletes a namespace, so one of the history's own would keep an
// entry for good, also once the history is erased. Erased slot by slot, never
// the namespace (owner_data.c's sweep erases them at owner changes too).
#define STORE_NAMESPACE "homehub"
#define STORE_VERSION 1
// The partition nvs_open() reaches, whose room the saves check: on the WG1200
// its own beside WeatherXM's (wxm_boot_mgr.c sends every nvs_open there).
#if CONFIG_MUSE_BOARD_WXM_WG1200
#define STORE_PARTITION "muse_nvs"
#else
#define STORE_PARTITION NULL
#endif
// A save leaves room for a token refresh however NVS is fragmented. A string
// takes its entries on one page, and garbage collection frees one page at a
// time, so a page with E unused entries is certain only when the pages beside
// NVS's reserved one hold more than (pages - 1) * (E - 1) unused (pigeonhole):
// with one string's worth more, the refresh's two strings both fit. Short of
// that, nothing is saved; credentials never fail to save because of
// diagnostics.
#define STORE_PAGE_ENTRIES 126
// The longest string a credential write makes: a token, NUL included (app.c's
// TOKEN_BUF_BYTES), as entries: a header and its 32-byte data entries.
#define STORE_CREDENTIAL_BYTES 2048
#define STORE_CREDENTIAL_ENTRIES (1 + (STORE_CREDENTIAL_BYTES + 31) / 32)
// One slot is one blob: an index entry, a data header and up to 5 data entries.
#define STORE_ENTRIES_PER_EVENT 7
// Stack a save needs left on the task restarting the device: esp_restart()
// runs shutdown handlers on whichever task calls it.
#define STORE_SHUTDOWN_STACK_MIN 2560
#define STORE_SHUTDOWN_WAIT_MS 500

typedef struct {
    uint8_t version;
    uint8_t kind;
    uint16_t reserved;
    uint32_t seq;  // one more than the slot saved before it, across boots
    uint32_t at_s;
    uint32_t unix_s;
    uint32_t dma_free;
    uint32_t dma_largest;
    char detail[LINK_EVENTS_DETAIL_MAX];  // stored up to and including its NUL
} stored_event_t;

static SemaphoreHandle_t s_store_lock = NULL;
static bool s_restored = false;
static bool s_store_enabled = false;  // restored: until then nothing is saved
static bool s_store_has_data = false;  // the namespace may hold saved events
static bool s_room_logged = false;     // a save skipped for room, said once a boot
static bool s_erase_owed = false;      // a forget whose erase failed: nothing is saved until it's done
static bool s_erase_failing = false;   // reported once: each tick tries again, quietly
static uint32_t s_saved_seq = 0;       // events before this one are in NVS
static uint32_t s_save_from_seq = 0;   // events before this one are never saved (the last owner's)
static uint8_t s_store_next = 0;       // the slot to write next
static uint32_t s_store_seq = 0;       // and its sequence number
static bool s_online = false;
static int64_t s_state_since_us = 0;   // when s_online last changed (boot: offline)
static bool s_offline_saving = false;  // offline long enough to save
static int64_t s_last_save_us = 0;

static const char *kind_name(link_event_kind_t kind) {
    switch (kind) {
        case LINK_EVENT_WIFI_DOWN: return "wifi_down";
        case LINK_EVENT_WIFI_UP: return "wifi_up";
        case LINK_EVENT_SESSION_UP: return "session_up";
        case LINK_EVENT_SESSION_DOWN: return "session_down";
        case LINK_EVENT_TUNNEL_UP: return "tunnel_up";
        case LINK_EVENT_TUNNEL_DOWN: return "tunnel_down";
        case LINK_EVENT_TUNNEL_TX_BLOCKED: return "tunnel_tx_blocked";
        case LINK_EVENT_STALL_PROBE: return "stall_probe";
        case LINK_EVENT_DEVICE_AUTH: return "device_auth";
        case LINK_EVENT_BOOT: return "boot";
        default: return "unknown";
    }
}

bool link_events_init(void) {
    if (s_ring) return true;
    link_event_t *ring = heap_caps_malloc(
        LINK_EVENTS_CAPACITY * sizeof(link_event_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ring) return false;
    SemaphoreHandle_t lock = xSemaphoreCreateMutex();
    SemaphoreHandle_t store_lock = lock ? xSemaphoreCreateMutex() : NULL;
    if (!store_lock) {
        if (lock) vSemaphoreDelete(lock);
        free(ring);
        return false;
    }
    s_lock = lock;
    s_store_lock = store_lock;
    s_ring = ring;
    return true;
}

void link_events_record(link_event_kind_t kind, const char *fmt, ...) {
    if (!s_ring) return;
    link_event_t ev;
    ev.at_us = (uint64_t)esp_timer_get_time();
    ev.unix_s = 0;
    ev.dma_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_DMA);
    ev.dma_largest = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
    ev.kind = kind;
    ev.earlier = false;
    va_list args;
    va_start(args, fmt);
    vsnprintf(ev.detail, sizeof(ev.detail), fmt, args);
    va_end(args);

    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) return;
    s_ring[s_head] = ev;
    s_head = (s_head + 1) % LINK_EVENTS_CAPACITY;
    if (s_len < LINK_EVENTS_CAPACITY) s_len++;
    s_seq++;
    if (kind == LINK_EVENT_SESSION_UP || kind == LINK_EVENT_SESSION_DOWN) {
        s_session_change_us = (int64_t)ev.at_us;
    }
    xSemaphoreGive(s_lock);
}

static void slot_key(char key[5], unsigned slot) {
    key[0] = 'l';
    key[1] = 'e';
    key[2] = (char)('0' + slot / 10);
    key[3] = (char)('0' + slot % 10);
    key[4] = '\0';
}

static bool stored_event_load(const stored_event_t *rec, size_t len, link_event_t *out) {
    const size_t header = offsetof(stored_event_t, detail);
    if (len <= header || len > sizeof(*rec) || rec->version != STORE_VERSION
        || rec->kind >= LINK_EVENT_KIND_COUNT || rec->detail[len - header - 1] != '\0') {
        return false;
    }
    out->at_us = (uint64_t)rec->at_s * 1000000;
    out->unix_s = rec->unix_s;
    out->dma_free = rec->dma_free;
    out->dma_largest = rec->dma_largest;
    out->kind = (link_event_kind_t)rec->kind;
    out->earlier = true;
    memcpy(out->detail, rec->detail, len - header);
    return true;
}

// Reads the saved events into `saved` (room for LINK_EVENTS_PERSIST_MAX),
// oldest first by sequence number, into *n. *next is the slot after the
// newest, and *next_seq the number after its. Sets *found when the namespace
// exists at all. False: the store couldn't be read (no memory to read it
// into, or an open or a slot read that failed), so where the next save goes
// isn't known.
static bool load_saved(link_event_t *saved, uint8_t *next, uint32_t *next_seq, bool *found, size_t *n_out) {
    *next = 0;
    *next_seq = 0;
    *found = false;
    *n_out = 0;
    nvs_handle_t h;
    esp_err_t err = nvs_open(STORE_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) return true;   // never written
    if (err != ESP_OK || !saved) {
        if (err == ESP_OK) nvs_close(h);
        return false;
    }
    *found = true;
    uint32_t seqs[LINK_EVENTS_PERSIST_MAX];
    size_t n = 0;
    bool readable = true;
    for (unsigned slot = 0; slot < LINK_EVENTS_PERSIST_MAX; slot++) {
        char key[5];
        slot_key(key, slot);
        stored_event_t rec;
        size_t len = sizeof(rec);
        link_event_t ev;
        err = nvs_get_blob(h, key, &rec, &len);
        if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) readable = false;
        if (err != ESP_OK || !stored_event_load(&rec, len, &ev)) {
            continue;
        }
        if (!n || rec.seq >= *next_seq) {
            *next = (uint8_t)((slot + 1) % LINK_EVENTS_PERSIST_MAX);
            *next_seq = rec.seq + 1;
        }
        // Insertion sort: at most LINK_EVENTS_PERSIST_MAX.
        size_t i = n++;
        for (; i > 0 && seqs[i - 1] > rec.seq; i--) {
            seqs[i] = seqs[i - 1];
            saved[i] = saved[i - 1];
        }
        seqs[i] = rec.seq;
        saved[i] = ev;
    }
    nvs_close(h);
    *n_out = n;
    return readable;
}

static void save_on_shutdown(void);

void link_events_restore(void) {
    if (!s_ring || s_restored) return;
    s_restored = true;
    link_event_t *saved = heap_caps_malloc(LINK_EVENTS_PERSIST_MAX * sizeof(link_event_t),
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t next;
    uint32_t next_seq;
    bool found;
    size_t n_saved;
    bool readable = load_saved(saved, &next, &next_seq, &found, &n_saved);

    // A new ring: the saved events, then this boot's so far.
    link_event_t *ring = n_saved ? heap_caps_malloc(LINK_EVENTS_CAPACITY * sizeof(link_event_t),
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
                                 : NULL;
    link_event_t *old_ring = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t this_boot = s_len;
    size_t keep = 0;
    if (ring) {
        size_t start = (s_head + LINK_EVENTS_CAPACITY - s_len) % LINK_EVENTS_CAPACITY;
        keep = n_saved < LINK_EVENTS_CAPACITY - s_len ? n_saved : LINK_EVENTS_CAPACITY - s_len;
        memcpy(ring, &saved[n_saved - keep], keep * sizeof(link_event_t));
        for (size_t i = 0; i < s_len; i++) {
            ring[keep + i] = s_ring[(start + i) % LINK_EVENTS_CAPACITY];
        }
        old_ring = s_ring;
        s_ring = ring;
        s_len += keep;
        s_head = s_len % LINK_EVENTS_CAPACITY;
        s_seq += keep;
    }
    // The restored events are in NVS already; this boot's are not.
    uint32_t saved_seq = s_seq - this_boot;
    xSemaphoreGive(s_lock);
    free(old_ring);
    free(saved);

    xSemaphoreTake(s_store_lock, portMAX_DELAY);
    s_saved_seq = saved_seq;
    s_store_next = next;
    s_store_seq = next_seq;
    // A namespace holds more than the history's slots: only saved events count.
    s_store_has_data = n_saved > 0 || !readable;
    (void)found;
    // A store it couldn't read gets nothing written this boot: a save would
    // take the first slot and number, ahead of older events still there.
    s_store_enabled = readable;
    xSemaphoreGive(s_store_lock);
    if (!readable) {
        ESP_LOGW(TAG, "the saved connectivity history couldn't be read: nothing is saved this boot");
    }

    if (esp_register_shutdown_handler(save_on_shutdown) != ESP_OK) {
        ESP_LOGW(TAG, "no restart hook: a restart while offline loses up to a minute of events");
    }
    nvs_stats_t stats;
    if (found && nvs_get_stats(STORE_PARTITION, &stats) == ESP_OK) {
        ESP_LOGI(TAG, "restored %u events saved by an earlier boot (nvs %u/%u entries used)",
                 (unsigned)keep, (unsigned)stats.used_entries, (unsigned)stats.total_entries);
    }
}

// Copies event number `seq`, unless the ring has overwritten it.
static bool copy_event(uint32_t seq, link_event_t *out) {
    bool ok = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t back = s_seq - seq;
    if (back >= 1 && back <= s_len) {
        *out = s_ring[(s_head + LINK_EVENTS_CAPACITY - back) % LINK_EVENTS_CAPACITY];
        ok = true;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

// Whether NVS keeps the room a token refresh needs (STORE_PAGE_ENTRIES) with
// `needed` more entries taken. Stats that can't be read count as no room.
static bool room_for_credentials(size_t needed, size_t *available) {
    nvs_stats_t stats;
    if (available) *available = 0;
    if (nvs_get_stats(STORE_PARTITION, &stats) != ESP_OK) return false;
    if (available) *available = stats.available_entries;
    size_t pages = stats.total_entries / STORE_PAGE_ENTRIES;
    if (pages < 2) return false;
    size_t reserve = STORE_CREDENTIAL_ENTRIES + (pages - 1) * (STORE_CREDENTIAL_ENTRIES - 1) + 1;
    return stats.available_entries >= needed + reserve;
}

static void note_no_room(size_t available) {
    (void)available;   // logging only
    if (!s_room_logged) {
        ESP_LOGI(TAG, "connectivity history not kept in NVS: it keeps room for credentials (%u entries available)",
                 (unsigned)available);
    }
    s_room_logged = true;
}

// Writes the unsaved events, newest LINK_EVENTS_PERSIST_MAX only, each in
// the slot after the last one written and numbered one more. A power cut
// partway leaves the slots written so far, still in order. NVS writes each
// slot as it goes (its commit undoes nothing), so a failure counts the events
// written before it as saved and leaves the slot it failed on, with its
// number, to the next save: that one goes on from there, writing that slot
// again (the same number, whatever the failed write left), so no number is
// written behind one already in a slot and no slot is skipped. Caller holds
// s_store_lock.
static void save_pending_locked(void) {
    if (!s_store_enabled || s_erase_owed) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t end = s_seq;
    xSemaphoreGive(s_lock);
    uint32_t first = s_saved_seq > s_save_from_seq ? s_saved_seq : s_save_from_seq;
    if (end == first) return;
    if (end - first > LINK_EVENTS_PERSIST_MAX) first = end - LINK_EVENTS_PERSIST_MAX;

    // A namespace not written yet (a gadget never set up) takes an entry of its own.
    size_t needed = (size_t)(end - first) * STORE_ENTRIES_PER_EVENT + (s_store_has_data ? 0 : 1);
    size_t available;
    if (!room_for_credentials(needed, &available)) {
        note_no_room(available);
        return;
    }

    uint64_t now_unix = 0;
    bool have_unix = noise_device_key_time_trusted_now(&now_unix) == NOISE_DEVICE_KEY_TIME_TRUSTED;
    uint64_t now_us = (uint64_t)esp_timer_get_time();
    nvs_handle_t h;
    if (nvs_open(STORE_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    s_store_has_data = true;
    uint8_t next = s_store_next;
    uint32_t store_seq = s_store_seq;
    uint32_t saved_through = first;   // the events before this one are written
    esp_err_t err = ESP_OK;
    for (uint32_t seq = first; err == ESP_OK && seq < end; seq++) {
        link_event_t ev;
        if (!copy_event(seq, &ev)) continue;
        stored_event_t rec;
        memset(&rec, 0, sizeof(rec));
        rec.version = STORE_VERSION;
        rec.kind = (uint8_t)ev.kind;
        rec.seq = store_seq;
        rec.at_s = (uint32_t)(ev.at_us / 1000000);
        if (ev.earlier) {
            rec.unix_s = ev.unix_s;
        } else {
            uint64_t ago_s = now_us > ev.at_us ? (now_us - ev.at_us) / 1000000 : 0;
            rec.unix_s = have_unix && now_unix > ago_s ? (uint32_t)(now_unix - ago_s) : 0;
        }
        rec.dma_free = ev.dma_free;
        rec.dma_largest = ev.dma_largest;
        size_t detail_len = strcspn(ev.detail, LINK_EVENTS_RAM_ONLY);
        memcpy(rec.detail, ev.detail, detail_len);
        char key[5];
        slot_key(key, next);
        err = nvs_set_blob(h, key, &rec, offsetof(stored_event_t, detail) + detail_len + 1);
        if (err == ESP_OK) {
            next = (uint8_t)((next + 1) % LINK_EVENTS_PERSIST_MAX);
            store_seq++;
            saved_through = seq + 1;
        }
    }
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    s_store_next = next;
    s_store_seq = store_seq;
    s_saved_seq = err == ESP_OK ? end : saved_through;
}

// Erases the saved slots, verified by the commit, and says so when it can't.
// A namespace never written stays that way: opening it to write would take an
// entry. *any: whether a slot was there. Caller holds s_store_lock, if there
// is one.
static bool erase_slots_locked(bool *any) {
    if (any) *any = false;
    nvs_handle_t h;
    esp_err_t err = nvs_open(STORE_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    } else if (err == ESP_OK) {
        nvs_close(h);
        err = nvs_open(STORE_NAMESPACE, NVS_READWRITE, &h);
        if (err == ESP_OK) {
            bool erased = false;
            for (unsigned slot = 0; err == ESP_OK && slot < LINK_EVENTS_PERSIST_MAX; slot++) {
                char key[5];
                slot_key(key, slot);
                err = nvs_erase_key(h, key);
                if (err == ESP_OK) erased = true;
                else if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
            }
            if (err == ESP_OK) err = nvs_commit(h);
            nvs_close(h);
            if (err == ESP_OK && any) *any = erased;
        }
    }
    if (err != ESP_OK) {
        if (!s_erase_failing) {
            ESP_LOGE(TAG, "the saved connectivity history wasn't erased (%s)", esp_err_to_name(err));
        }
        s_erase_failing = true;
        return false;
    }
    if (s_erase_failing) ESP_LOGI(TAG, "the saved connectivity history is erased");
    s_erase_failing = false;
    s_store_has_data = false;
    s_store_next = 0;
    return true;
}

// Erases the NVS copy; the ring keeps its events, all unsaved again. Caller
// holds s_store_lock.
static void erase_saved_locked(void) {
    if (!erase_slots_locked(NULL)) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_saved_seq = s_seq - (uint32_t)s_len;
    xSemaphoreGive(s_lock);
}

void link_events_persist_tick(bool online) {
    if (!s_store_lock) return;
    xSemaphoreTake(s_store_lock, portMAX_DELAY);
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int64_t session_change_us = s_session_change_us;
    xSemaphoreGive(s_lock);
    // A session that went down and came back between two ticks ended the
    // streak all the same: it starts again from the session's own event.
    if (online != s_online || session_change_us > s_state_since_us) {
        s_online = online;
        s_state_since_us = session_change_us > s_state_since_us ? session_change_us : now;
        s_offline_saving = false;
    }
    if (s_erase_owed && erase_slots_locked(NULL)) s_erase_owed = false;
    // A copy saved while there was room goes once other writes leave NVS
    // without the room credentials need: its entries are theirs.
    size_t available;
    if (s_store_enabled && s_store_has_data && !room_for_credentials(0, &available)) {
        note_no_room(available);
        erase_saved_locked();
    }
    int64_t held_us = now - s_state_since_us;
    if (s_store_enabled && online) {
        if (s_store_has_data && held_us >= LINK_EVENTS_CLEAR_ONLINE_US) erase_saved_locked();
    } else if (s_store_enabled && held_us >= LINK_EVENTS_OFFLINE_SAVE_US) {
        // Everything up to the outage at once, then at most once a minute.
        if (!s_offline_saving || now - s_last_save_us >= LINK_EVENTS_PERSIST_INTERVAL_US) {
            s_offline_saving = true;
            s_last_save_us = now;
            save_pending_locked();
        }
    }
    xSemaphoreGive(s_store_lock);
}

static void save_on_shutdown(void) {
    // Skip rather than overflow a small task's stack, which grows down.
    uintptr_t sp = (uintptr_t)__builtin_frame_address(0);
    uintptr_t stack_start = (uintptr_t)xTaskGetStackStart(NULL);
    if (!stack_start || sp < stack_start || sp - stack_start < STORE_SHUTDOWN_STACK_MIN) {
        return;
    }
    if (xSemaphoreTake(s_store_lock, pdMS_TO_TICKS(STORE_SHUTDOWN_WAIT_MS)) != pdTRUE) return;
    // A session that came up (or went down) since the last tick: whether the
    // Link is still offline isn't known, so this restart saves nothing.
    bool changed = true;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(STORE_SHUTDOWN_WAIT_MS)) == pdTRUE) {
        changed = s_session_change_us > s_state_since_us;
        xSemaphoreGive(s_lock);
    }
    // Offline long enough by now, if not yet at the last tick (a heartbeat can
    // sleep a minute): the restart saves the outage all the same. An owner
    // change started the offline clock again, so the restart after it doesn't.
    bool offline_long = !s_online && esp_timer_get_time() - s_state_since_us >= LINK_EVENTS_OFFLINE_SAVE_US;
    if ((s_offline_saving || offline_long) && !changed) save_pending_locked();
    xSemaphoreGive(s_store_lock);
}

bool link_events_make_room(void) {
    if (s_store_lock) xSemaphoreTake(s_store_lock, portMAX_DELAY);
    s_store_enabled = false;   // nothing more is saved this boot
    // Events saved (known once restored; before that, or without PSRAM, a
    // namespace that's there at all).
    bool present = s_store_has_data;
    if (!s_restored) {
        nvs_handle_t h;
        present = nvs_open(STORE_NAMESPACE, NVS_READONLY, &h) == ESP_OK;
        if (present) nvs_close(h);
    }
    bool any = false;
    bool erased = present && erase_slots_locked(&any);
    bool freed = erased && any;
    if (s_store_lock) xSemaphoreGive(s_store_lock);
    if (freed || (present && !erased)) {
        ESP_LOGW(TAG, "a setting needed the room: the saved connectivity history %s, and nothing more is saved "
                      "this boot", freed ? "is erased" : "couldn't be erased");
    }
    return freed;
}

bool link_events_forget_owner(void) {
    // No lock without PSRAM: nothing is saved this boot, but an earlier boot's
    // copy is erased all the same.
    if (s_store_lock) xSemaphoreTake(s_store_lock, portMAX_DELAY);
    if (s_ring) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        // The earlier boots' events are the oldest in the ring.
        size_t earlier = 0;
        size_t start = (s_head + LINK_EVENTS_CAPACITY - s_len) % LINK_EVENTS_CAPACITY;
        while (earlier < s_len && s_ring[(start + earlier) % LINK_EVENTS_CAPACITY].earlier) earlier++;
        s_len -= earlier;
        s_save_from_seq = s_seq;
        xSemaphoreGive(s_lock);
    }
    // Saving starts over only after another LINK_EVENTS_OFFLINE_SAVE_US
    // offline, so the restart that follows a reset saves nothing.
    s_state_since_us = esp_timer_get_time();
    s_offline_saving = false;
    bool erased = erase_slots_locked(NULL);
    s_erase_owed = !erased;
    if (s_store_lock) xSemaphoreGive(s_store_lock);
    return erased;
}

bool link_events_add_json(struct cJSON *parent, const char *name, size_t max) {
    cJSON *array = cJSON_CreateArray();
    if (!array || !cJSON_AddItemToObject(parent, name, array)) {
        cJSON_Delete(array);
        return false;
    }
    if (!s_ring) return true;

    // Copy out under the lock so formatting never blocks a recorder.
    link_event_t *copy = heap_caps_malloc(
        LINK_EVENTS_CAPACITY * sizeof(link_event_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!copy) return false;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        free(copy);
        return false;
    }
    size_t len = s_len < max ? s_len : max;
    size_t start = (s_head + LINK_EVENTS_CAPACITY - len) % LINK_EVENTS_CAPACITY;
    for (size_t i = 0; i < len; i++) {
        copy[i] = s_ring[(start + i) % LINK_EVENTS_CAPACITY];
    }
    xSemaphoreGive(s_lock);

    uint64_t now = (uint64_t)esp_timer_get_time();
    uint64_t now_unix = 0;
    bool have_unix = noise_device_key_time_trusted_now(&now_unix) == NOISE_DEVICE_KEY_TIME_TRUSTED;
    bool ok = true;
    for (size_t i = 0; ok && i < len; i++) {
        const link_event_t *ev = &copy[i];
        char when[64];
        if (!ev->earlier) {
            uint64_t ago_s = now > ev->at_us ? (now - ev->at_us) / 1000000 : 0;
            snprintf(when, sizeof(when), "%llus ago", (unsigned long long)ago_s);
        } else if (ev->unix_s && have_unix) {
            uint64_t ago_s = now_unix > ev->unix_s ? now_unix - ev->unix_s : 0;
            snprintf(when, sizeof(when), "%llus ago (earlier boot)", (unsigned long long)ago_s);
        } else {
            snprintf(when, sizeof(when), "earlier boot +%llus",
                     (unsigned long long)(ev->at_us / 1000000));
        }
        // Shown whole: the RAM-only mark goes, the text after it stays.
        char detail[LINK_EVENTS_DETAIL_MAX];
        size_t n = 0;
        for (const char *p = ev->detail; *p && n < sizeof(detail) - 1; p++) {
            if (*p != LINK_EVENTS_RAM_ONLY[0]) detail[n++] = *p;
        }
        detail[n] = '\0';
        char line[LINK_EVENTS_DETAIL_MAX + 160];
        snprintf(line, sizeof(line), "%s %s: %s (dma_free=%u dma_largest=%u)",
                 when, kind_name(ev->kind), detail,
                 (unsigned)ev->dma_free, (unsigned)ev->dma_largest);
        cJSON *item = cJSON_CreateString(line);
        ok = item && cJSON_AddItemToArray(array, item);
        if (!ok) cJSON_Delete(item);
    }
    free(copy);
    return ok;
}
