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

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "link_events.h"
#include "noise_device_key_time.h"
#include "nvs.h"

#define CHECK(cond, ...)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            fprintf(stderr, "%s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                             \
            fputc('\n', stderr);                                      \
            exit(1);                                                  \
        }                                                             \
    } while (0)

static int64_t g_now_us;
static bool g_fail_psram;
static size_t g_dma_free = 30000;
// One depth per mutex, so nesting the store lock over the ring lock is fine
// but taking either twice is caught.
static int g_lock_depth[2];
static int g_locks_made;
static uint64_t g_unix_now;  // 0: wall clock not trusted
static size_t g_stack_free = 8192;
static shutdown_handler_t g_shutdown;

int64_t esp_timer_get_time(void) { return g_now_us; }

void *heap_caps_malloc(size_t size, int caps) {
    CHECK(caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT), "events must live in PSRAM");
    return g_fail_psram ? NULL : malloc(size);
}
size_t heap_caps_get_free_size(int caps) {
    CHECK(caps == MALLOC_CAP_DMA, "unexpected caps %d", caps);
    return g_dma_free;
}
size_t heap_caps_get_minimum_free_size(int caps) { (void)caps; return 0; }
size_t heap_caps_get_largest_free_block(int caps) {
    CHECK(caps == MALLOC_CAP_DMA, "unexpected caps %d", caps);
    return 4096;
}

SemaphoreHandle_t xSemaphoreCreateMutex(void) {
    CHECK(g_locks_made < 2, "unexpected mutex");
    return (SemaphoreHandle_t)&g_lock_depth[g_locks_made++];
}
void vSemaphoreDelete(SemaphoreHandle_t s) { (void)s; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t ticks) {
    (void)ticks;
    int *depth = (int *)s;
    CHECK(*depth == 0, "lock is not reentrant");
    if (depth == &g_lock_depth[1]) CHECK(g_lock_depth[0] == 0, "store lock taken under ring lock");
    (*depth)++;
    return pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t s) {
    int *depth = (int *)s;
    CHECK(*depth == 1, "unbalanced give");
    (*depth)--;
    return pdTRUE;
}

noise_device_key_time_status_t noise_device_key_time_trusted_now(uint64_t *now_unix_s) {
    if (!g_unix_now) return NOISE_DEVICE_KEY_TIME_NOT_SYNCED;
    *now_unix_s = g_unix_now;
    return NOISE_DEVICE_KEY_TIME_TRUSTED;
}

StackType_t *xTaskGetStackStart(TaskHandle_t task) {
    CHECK(task == NULL, "expected the calling task");
    return (StackType_t *)((uintptr_t)__builtin_frame_address(0) - g_stack_free);
}

esp_err_t esp_register_shutdown_handler(shutdown_handler_t handler) {
    CHECK(!g_shutdown, "shutdown handler registered twice");
    g_shutdown = handler;
    return ESP_OK;
}

// ---- Fake NVS: the "homehub" namespace (config_store's, which the history
// shares), saved to a file between runs so each run of this binary is one
// boot. Tests name slots e00..e15; the history writes them as le00..le15. ----

#define NVS_MAX_KEYS 48
#define NVS_PAGE_ENTRIES 126
static size_t g_nvs_total = 6 * NVS_PAGE_ENTRIES;   // six 4 KiB pages
// The namespace, which NVS keeps once written, also when erase_all() empties it.
static bool g_nvs_ns_exists;

typedef struct {
    char key[16];
    size_t len;
    unsigned char data[256];
} nvs_item_t;

static nvs_item_t g_nvs[NVS_MAX_KEYS];
static size_t g_nvs_count;
static size_t g_nvs_other_used = 120;  // credentials and the like
static int g_nvs_commits;
static int g_nvs_rw_opens;
static bool g_nvs_erase_fails, g_nvs_commit_fails;
static bool g_nvs_open_fails;  // a read-only open that fails (not "not found")
// A power cut after this many more writes: later ones never reach flash
// (-1: none).
static int g_nvs_writes_left = -1;

static nvs_item_t *nvs_find(const char *key) {
    for (size_t i = 0; i < g_nvs_count; i++) {
        if (strcmp(g_nvs[i].key, key) == 0) return &g_nvs[i];
    }
    return NULL;
}

static esp_err_t nvs_put(const char *key, const void *value, size_t len) {
    CHECK(strlen(key) < 16, "NVS key too long: %s", key);
    if (g_nvs_writes_left == 0) return ESP_FAIL;
    if (g_nvs_writes_left > 0) g_nvs_writes_left--;
    CHECK(len <= sizeof(g_nvs[0].data), "value too long for %s", key);
    nvs_item_t *item = nvs_find(key);
    if (!item) {
        CHECK(g_nvs_count < NVS_MAX_KEYS, "fake NVS full");
        item = &g_nvs[g_nvs_count++];
        snprintf(item->key, sizeof(item->key), "%s", key);
    }
    memcpy(item->data, value, len);
    item->len = len;
    g_nvs_ns_exists = true;
    return ESP_OK;
}

esp_err_t nvs_open(const char *namespace_name, nvs_open_mode_t mode, nvs_handle_t *out) {
    CHECK(strcmp(namespace_name, "homehub") == 0, "namespace %s", namespace_name);
    if (mode == NVS_READONLY && g_nvs_open_fails) return ESP_FAIL;
    if (mode == NVS_READONLY && !g_nvs_ns_exists) return ESP_ERR_NVS_NOT_FOUND;
    if (mode == NVS_READWRITE) g_nvs_rw_opens++;
    *out = 7;
    return ESP_OK;
}
void nvs_close(nvs_handle_t h) { CHECK(h == 7, "bad handle"); }
esp_err_t nvs_commit(nvs_handle_t h) {
    (void)h;
    g_nvs_commits++;
    return g_nvs_commit_fails ? ESP_FAIL : ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len) {
    (void)h;
    nvs_item_t *item = nvs_find(key);
    if (!item) return ESP_ERR_NVS_NOT_FOUND;
    if (item->len > *len) return ESP_ERR_NVS_INVALID_LENGTH;
    memcpy(out, item->data, item->len);
    *len = item->len;
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *value, size_t len) {
    (void)h;
    return nvs_put(key, value, len);
}
esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *out) {
    size_t len = 1;
    return nvs_get_blob(h, key, out, &len);
}
esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t value) {
    (void)h;
    return nvs_put(key, &value, 1);
}
esp_err_t nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *out) {
    size_t len = 4;
    return nvs_get_blob(h, key, out, &len);
}
esp_err_t nvs_set_u32(nvs_handle_t h, const char *key, uint32_t value) {
    (void)h;
    return nvs_put(key, &value, 4);
}
// The namespace is shared: erasing it all would take config_store's keys.
esp_err_t nvs_erase_all(nvs_handle_t h) {
    (void)h;
    CHECK(false, "the history erased config_store's whole namespace");
    return ESP_FAIL;
}
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key) {
    (void)h;
    if (g_nvs_erase_fails) return ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    nvs_item_t *item = nvs_find(key);
    if (!item) return ESP_ERR_NVS_NOT_FOUND;
    *item = g_nvs[--g_nvs_count];
    return ESP_OK;
}
#ifndef ESP_ERR_NVS_NOT_INITIALIZED
#define ESP_ERR_NVS_NOT_INITIALIZED 0x1101
#endif
esp_err_t nvs_get_stats(const char *part_name, nvs_stats_t *stats) {
#if CONFIG_MUSE_BOARD_WXM_WG1200
    // Its stock partition is unmounted after startup; every nvs_open() goes to muse_nvs (wxm_boot_mgr.c).
    if (!part_name) return ESP_ERR_NVS_NOT_INITIALIZED;
    CHECK(strcmp(part_name, "muse_nvs") == 0, "stats for %s", part_name);
#else
    CHECK(part_name == NULL, "expected the default partition");
#endif
    size_t used = g_nvs_other_used + g_nvs_count * 5 + (g_nvs_ns_exists ? 1 : 0);   // the namespace takes one
    stats->used_entries = used;
    stats->total_entries = g_nvs_total;
    stats->free_entries = used < g_nvs_total ? g_nvs_total - used : 0;
    stats->available_entries = stats->free_entries >= NVS_PAGE_ENTRIES
                               ? stats->free_entries - NVS_PAGE_ENTRIES : 0;
    stats->namespace_count = 2;
    return ESP_OK;
}

static void nvs_load(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char key[16];
    size_t len;
    while (fscanf(f, "%15s %zu", key, &len) == 2) {
        if (strcmp(key, "@ns") == 0) {   // the namespace, kept empty
            g_nvs_ns_exists = true;
            continue;
        }
        unsigned char data[256];
        CHECK(len <= sizeof(data), "bad NVS file");
        for (size_t i = 0; i < len; i++) {
            unsigned byte;
            CHECK(fscanf(f, "%2x", &byte) == 1, "bad NVS file");
            data[i] = (unsigned char)byte;
        }
        nvs_put(key, data, len);
    }
    fclose(f);
}

static void nvs_save(const char *path) {
    FILE *f = fopen(path, "w");
    CHECK(f, "cannot write %s", path);
    if (g_nvs_ns_exists) fputs("@ns 0\n", f);
    for (size_t i = 0; i < g_nvs_count; i++) {
        fprintf(f, "%s %zu ", g_nvs[i].key, g_nvs[i].len);
        for (size_t j = 0; j < g_nvs[i].len; j++) fprintf(f, "%02x", g_nvs[i].data[j]);
        fputc('\n', f);
    }
    fclose(f);
}

// A slot as the history names it: e07 is le07.
static const char *slot_name(const char *key) {
    static char name[8];
    snprintf(name, sizeof(name), "l%s", key);
    return name;
}

// The detail text a saved slot holds (after the 24-byte header).
static const char *slot_detail(const char *key) {
    nvs_item_t *item = nvs_find(slot_name(key));
    return item && item->len > 24 ? (const char *)item->data + 24 : NULL;
}

// A saved slot's sequence number.
static uint32_t slot_seq(const char *key) {
    nvs_item_t *item = nvs_find(slot_name(key));
    CHECK(item && item->len > 24, "no %s", key);
    uint32_t seq;
    memcpy(&seq, item->data + 4, sizeof(seq));
    return seq;
}

static cJSON *events_json_max(size_t max) {
    cJSON *root = cJSON_CreateObject();
    CHECK(link_events_add_json(root, "events", max), "add_json failed");
    cJSON *events = cJSON_GetObjectItem(root, "events");
    CHECK(cJSON_IsArray(events), "events is not an array");
    return root;
}

static cJSON *events_json(void) {
    return events_json_max(LINK_EVENTS_CAPACITY);
}

static int count(const cJSON *array) {
    int n = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, array) n++;
    return n;
}

static const char *at(const cJSON *array, int index) {
    const cJSON *item;
    cJSON_ArrayForEach(item, array) {
        if (index-- == 0) return item->valuestring;
    }
    return NULL;
}

static void run_ring(void) {
    // Without PSRAM: recording is a no-op and health still gets an empty array.
    g_fail_psram = true;
    CHECK(!link_events_init(), "init must fail without PSRAM");
    link_events_record(LINK_EVENT_WIFI_DOWN, "dropped");
    cJSON *root = events_json();
    CHECK(count(cJSON_GetObjectItem(root, "events")) == 0, "no-PSRAM ring recorded");
    cJSON_Delete(root);

    g_fail_psram = false;
    CHECK(link_events_init(), "init failed");
    g_now_us = 1000000;
    g_dma_free = 12345;
    link_events_record(LINK_EVENT_TUNNEL_DOWN, "keepalive timeout, last ping %us ago", 61u);
    g_now_us = 91000000;
    root = events_json();
    cJSON *events = cJSON_GetObjectItem(root, "events");
    CHECK(count(events) == 1, "expected 1 event");
    CHECK(strcmp(at(events, 0),
                 "90s ago tunnel_down: keepalive timeout, last ping 61s ago "
                 "(dma_free=12345 dma_largest=4096)") == 0,
          "bad line: %s", at(events, 0));
    char *printed = cJSON_PrintUnformatted(root);
    CHECK(printed && strstr(printed, "\"events\":[\"90s ago tunnel_down"), "bad JSON: %s",
          printed ? printed : "(null)");
    free(printed);
    cJSON_Delete(root);

    // Overlong details are truncated, not overflowed.
    char long_detail[200];
    memset(long_detail, 'x', sizeof(long_detail) - 1);
    long_detail[sizeof(long_detail) - 1] = '\0';
    link_events_record(LINK_EVENT_SESSION_DOWN, "%s", long_detail);
    root = events_json();
    events = cJSON_GetObjectItem(root, "events");
    CHECK(strlen(strstr(at(events, 1), "xxx")) < LINK_EVENTS_DETAIL_MAX + 48,
          "detail not truncated");
    cJSON_Delete(root);

    // Wrap keeps the newest CAPACITY events, oldest first.
    for (int i = 0; i < LINK_EVENTS_CAPACITY + 5; i++) {
        g_now_us += 1000000;
        link_events_record(LINK_EVENT_WIFI_UP, "n=%d", i);
    }
    root = events_json();
    events = cJSON_GetObjectItem(root, "events");
    CHECK(count(events) == LINK_EVENTS_CAPACITY, "expected full ring, got %d", count(events));
    CHECK(strstr(at(events, 0), "wifi_up: n=5 "), "oldest wrong: %s", at(events, 0));
    char newest[32];
    snprintf(newest, sizeof(newest), "0s ago wifi_up: n=%d ", LINK_EVENTS_CAPACITY + 4);
    CHECK(strstr(at(events, LINK_EVENTS_CAPACITY - 1), newest),
          "newest wrong: %s", at(events, LINK_EVENTS_CAPACITY - 1));
    cJSON_Delete(root);

    // A smaller max keeps only the newest events, still oldest first.
    root = events_json_max(LINK_EVENTS_HEALTH_MAX);
    events = cJSON_GetObjectItem(root, "events");
    CHECK(count(events) == LINK_EVENTS_HEALTH_MAX, "expected %d, got %d",
          LINK_EVENTS_HEALTH_MAX, count(events));
    char oldest[32];
    snprintf(oldest, sizeof(oldest), "wifi_up: n=%d ",
             LINK_EVENTS_CAPACITY + 5 - LINK_EVENTS_HEALTH_MAX);
    CHECK(strstr(at(events, 0), oldest), "oldest wrong: %s", at(events, 0));
    CHECK(strstr(at(events, LINK_EVENTS_HEALTH_MAX - 1), newest),
          "newest wrong: %s", at(events, LINK_EVENTS_HEALTH_MAX - 1));
    cJSON_Delete(root);
    CHECK(g_lock_depth[0] == 0 && g_lock_depth[1] == 0, "lock leaked");
}

#define DMA " (dma_free=30000 dma_largest=4096)"
#define SEC 1000000LL
#define DAY (24 * 60 * 60 * SEC)

static void expect_events(const char *const *want, int n) {
    cJSON *root = events_json();
    cJSON *events = cJSON_GetObjectItem(root, "events");
    CHECK(count(events) == n, "expected %d events, got %d", n, count(events));
    for (int i = 0; i < n; i++) {
        CHECK(strcmp(at(events, i), want[i]) == 0, "event %d: got \"%s\", want \"%s\"",
              i, at(events, i), want[i]);
    }
    cJSON_Delete(root);
}

static void check_slot(const char *key, const char *detail) {
    const char *got = slot_detail(key);
    CHECK(got && strcmp(got, detail) == 0, "%s holds \"%s\", want \"%s\"", key,
          got ? got : "(none)", detail);
}

static void tick_at(int64_t now_us, bool online) {
    g_now_us = now_us;
    link_events_persist_tick(online);
}

// Boot 1 on a blank NVS: nothing is written while online or briefly
// offline. Five minutes offline saves everything so far, later events wait
// for the minute or for a restart.
static void run_boot1(const char *path) {
    nvs_load(path);
    CHECK(link_events_init(), "init failed");
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=power_on");
    link_events_restore();
    CHECK(g_shutdown, "no restart hook");
    tick_at(10 * SEC, true);
    g_now_us = 100 * SEC;
    link_events_record(LINK_EVENT_SESSION_DOWN, "keepalive timeout");
    tick_at(100 * SEC, false);
    g_now_us = 250 * SEC;
    link_events_record(LINK_EVENT_WIFI_DOWN, "esp-idf reason=201 rssi=-80");
    tick_at(399 * SEC, false);
    g_shutdown();  // not offline long enough yet
    CHECK(g_nvs_count == 0 && g_nvs_commits == 0, "wrote before 5 minutes offline");

    tick_at(400 * SEC, false);
    check_slot("e00", "reset=power_on");
    check_slot("e01", "keepalive timeout");
    check_slot("e02", "esp-idf reason=201 rssi=-80");
    CHECK(slot_seq("e00") == 0 && slot_seq("e02") == 2, "seq %u..%u", slot_seq("e00"),
          slot_seq("e02"));
    CHECK(!nvs_find("next"), "a cursor outside the slots");

    g_now_us = 430 * SEC;
    link_events_record(LINK_EVENT_WIFI_UP, "got IP after 180s without Wi-Fi");
    tick_at(440 * SEC, false);
    CHECK(!slot_detail("e03"), "saved again within the minute");
    g_now_us = 450 * SEC;
    g_unix_now = 1800000000;
    g_shutdown();
    check_slot("e03", "got IP after 180s without Wi-Fi");
    CHECK(slot_seq("e03") == 3, "seq %u", slot_seq("e03"));

    const char *want[] = {
        "449s ago boot: reset=power_on" DMA,
        "350s ago session_down: keepalive timeout" DMA,
        "200s ago wifi_down: esp-idf reason=201 rssi=-80" DMA,
        "20s ago wifi_up: got IP after 180s without Wi-Fi" DMA,
    };
    expect_events(want, 4);

    // Nothing new: no write.
    int commits = g_nvs_commits;
    tick_at(600 * SEC, false);
    g_shutdown();
    CHECK(g_nvs_commits == commits, "wrote with nothing to save");
    nvs_save(path);
}

// Boot 2: boot 1's events come back ahead of this boot's, without a write;
// unreadable slots are skipped. A day online erases the saved copy but not
// the events in RAM, which the next outage saves again.
static void run_boot2(const char *path) {
    nvs_load(path);
    nvs_put(slot_name("e10"), "junk", 4);
    nvs_item_t *first = nvs_find(slot_name("e00"));
    CHECK(first, "no e00");
    unsigned char future[256];
    memcpy(future, first->data, first->len);
    future[0] = 9;  // a version this firmware doesn't know
    nvs_put(slot_name("e11"), future, first->len);
    size_t keys = g_nvs_count;

    CHECK(link_events_init(), "init failed");
    g_now_us = 2 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=brownout");
    link_events_restore();
    CHECK(g_nvs_count == keys && g_nvs_commits == 0, "restore wrote to NVS");

    const char *untrusted[] = {
        "earlier boot +1s boot: reset=power_on" DMA,
        "earlier boot +100s session_down: keepalive timeout" DMA,
        "earlier boot +250s wifi_down: esp-idf reason=201 rssi=-80" DMA,
        "earlier boot +430s wifi_up: got IP after 180s without Wi-Fi" DMA,
        "0s ago boot: reset=brownout" DMA,
    };
    expect_events(untrusted, 5);

    // Boot 1 knew the time only for the event it saved at its restart.
    g_unix_now = 1800000100;
    const char *trusted[] = {
        "earlier boot +1s boot: reset=power_on" DMA,
        "earlier boot +100s session_down: keepalive timeout" DMA,
        "earlier boot +250s wifi_down: esp-idf reason=201 rssi=-80" DMA,
        "120s ago (earlier boot) wifi_up: got IP after 180s without Wi-Fi" DMA,
        "0s ago boot: reset=brownout" DMA,
    };
    expect_events(trusted, 5);
    g_unix_now = 0;

    tick_at(10 * SEC, true);
    tick_at(10 * SEC + DAY - SEC, true);
    CHECK(g_nvs_count == keys, "erased before a day online");
    tick_at(10 * SEC + DAY, true);
    CHECK(g_nvs_count == 0, "%zu keys left after a day online", g_nvs_count);
    const char *after_a_day[] = {
        "earlier boot +1s boot: reset=power_on" DMA,
        "earlier boot +100s session_down: keepalive timeout" DMA,
        "earlier boot +250s wifi_down: esp-idf reason=201 rssi=-80" DMA,
        "earlier boot +430s wifi_up: got IP after 180s without Wi-Fi" DMA,
        "86408s ago boot: reset=brownout" DMA,
    };
    expect_events(after_a_day, 5);

    tick_at(20 * SEC + DAY, false);
    tick_at(20 * SEC + DAY + 300 * SEC, false);
    check_slot("e00", "reset=power_on");
    check_slot("e03", "got IP after 180s without Wi-Fi");
    check_slot("e04", "reset=brownout");
    CHECK(slot_seq("e00") == 4 && slot_seq("e04") == 8, "seq %u..%u", slot_seq("e00"),
          slot_seq("e04"));
    nvs_save(path);
}

// Boot 3: two earlier boots, then an owner change forgets them all, also
// what this boot recorded before it, and the restart that follows saves
// nothing.
static void run_boot3(const char *path) {
    nvs_load(path);
    CHECK(link_events_init(), "init failed");
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=software planned=setup");
    link_events_restore();
    g_unix_now = 1800000000 + 2 * DAY / SEC;
    const char *want[] = {
        "earlier boot +1s boot: reset=power_on" DMA,
        "earlier boot +100s session_down: keepalive timeout" DMA,
        "earlier boot +250s wifi_down: esp-idf reason=201 rssi=-80" DMA,
        // Re-saved by boot 2 with the wall clock boot 1 recorded.
        "172820s ago (earlier boot) wifi_up: got IP after 180s without Wi-Fi" DMA,
        "earlier boot +2s boot: reset=brownout" DMA,
        "0s ago boot: reset=software planned=setup" DMA,
    };
    expect_events(want, 6);

    // Offline long enough to save: this boot's event goes to NVS.
    tick_at(2 * SEC, false);
    tick_at(400 * SEC, false);
    check_slot("e05", "reset=software planned=setup");

    g_now_us = 410 * SEC;
    link_events_record(LINK_EVENT_SESSION_DOWN, "the last owner's");
    CHECK(link_events_forget_owner(), "forget failed");
    CHECK(g_nvs_count == 0, "%zu keys left after forgetting", g_nvs_count);
    // Out of RAM too: only this boot's events stay, for device.health until
    // the restart.
    const char *after[] = {
        "409s ago boot: reset=software planned=setup" DMA,
        "0s ago session_down: the last owner's" DMA,
    };
    expect_events(after, 2);
    g_shutdown();
    tick_at(470 * SEC, false);
    tick_at(2000 * SEC, false);
    g_shutdown();
    CHECK(g_nvs_count == 0, "saved after forgetting");
    nvs_save(path);
}

// Boot 4: nothing left, and a healthy boot writes nothing.
static void run_boot4(const char *path) {
    nvs_load(path);
    CHECK(link_events_init(), "init failed");
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=power_on");
    link_events_restore();
    const char *want[] = {"0s ago boot: reset=power_on" DMA};
    expect_events(want, 1);
    tick_at(30 * SEC, true);
    tick_at(30 * SEC + 2 * DAY, true);
    g_shutdown();
    CHECK(g_nvs_count == 0 && g_nvs_commits == 0, "a healthy boot wrote to NVS");
}

// Only the newest LINK_EVENTS_PERSIST_MAX are kept; a save is skipped when
// NVS is short of room or the restarting task is short of stack, and a brief
// reconnect restarts the five minutes.
static void run_limits(const char *path) {
    CHECK(link_events_init(), "init failed");
    link_events_restore();
    for (int i = 0; i < 20; i++) {
        g_now_us = (i + 1) * SEC;
        link_events_record(LINK_EVENT_WIFI_UP, "n=%d", i);
    }
    tick_at(300 * SEC, false);
    check_slot("e00", "n=4");
    check_slot("e15", "n=19");
    CHECK(slot_seq("e15") == 15, "seq %u", slot_seq("e15"));

    for (int i = 20; i < 25; i++) {
        g_now_us = (281 + i) * SEC;
        link_events_record(LINK_EVENT_WIFI_UP, "n=%d", i);
    }
    // Room for what's saved, not for five more events: the save waits, the copy stays.
    const size_t token = 1 + (2048 + 31) / 32;
    const size_t reserve = token + (g_nvs_total / NVS_PAGE_ENTRIES - 1) * (token - 1) + 1;
    g_nvs_other_used = g_nvs_total - NVS_PAGE_ENTRIES - (reserve + 10) - g_nvs_count * 5 - 1;
    tick_at(400 * SEC, false);
    check_slot("e00", "n=4");

    g_nvs_other_used = 120;
    g_stack_free = 1024;
    g_shutdown();
    check_slot("e00", "n=4");

    g_stack_free = 8192;
    g_shutdown();
    check_slot("e00", "n=20");
    check_slot("e04", "n=24");
    check_slot("e05", "n=9");
    CHECK(slot_seq("e00") == 16 && slot_seq("e04") == 20, "seq %u..%u", slot_seq("e00"),
          slot_seq("e04"));

    tick_at(500 * SEC, true);
    tick_at(510 * SEC, false);
    g_now_us = 515 * SEC;
    link_events_record(LINK_EVENT_WIFI_UP, "n=25");
    tick_at(809 * SEC, false);
    check_slot("e05", "n=9");
    nvs_save(path);
}

// The wrapped slots come back oldest first.
static void run_limits_reload(const char *path) {
    nvs_load(path);
    CHECK(link_events_init(), "init failed");
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=panic");
    link_events_restore();
    cJSON *root = events_json();
    cJSON *events = cJSON_GetObjectItem(root, "events");
    CHECK(count(events) == LINK_EVENTS_PERSIST_MAX + 1, "got %d", count(events));
    CHECK(strcmp(at(events, 0), "earlier boot +10s wifi_up: n=9" DMA) == 0, "oldest: %s",
          at(events, 0));
    CHECK(strcmp(at(events, LINK_EVENTS_PERSIST_MAX - 1),
                 "earlier boot +305s wifi_up: n=24" DMA) == 0,
          "newest saved: %s", at(events, LINK_EVENTS_PERSIST_MAX - 1));
    CHECK(strcmp(at(events, LINK_EVENTS_PERSIST_MAX), "0s ago boot: reset=panic" DMA) == 0,
          "this boot: %s", at(events, LINK_EVENTS_PERSIST_MAX));
    cJSON_Delete(root);
}

// Saves n=0..15 while offline, then n=16..18 with a power cut after `writes`
// of their three slot writes.
static void run_cut(const char *path, int writes) {
    CHECK(link_events_init(), "init failed");
    link_events_restore();
    for (int i = 0; i < 16; i++) {
        g_now_us = (i + 1) * SEC;
        link_events_record(LINK_EVENT_WIFI_UP, "n=%d", i);
    }
    tick_at(300 * SEC, false);
    check_slot("e15", "n=15");
    for (int i = 16; i < 19; i++) {
        g_now_us = (i + 300) * SEC;
        link_events_record(LINK_EVENT_WIFI_UP, "n=%d", i);
    }
    g_nvs_writes_left = writes;
    tick_at(360 * SEC, false);
    nvs_save(path);
}

// Whatever the cut left reads back oldest first: the newest `writes` of
// n=16..18 after the 16 - writes newest of n=0..15. The next save goes in the
// slot after the newest.
static void run_cut_reload(const char *path, int writes) {
    nvs_load(path);
    CHECK(link_events_init(), "init failed");
    link_events_restore();
    cJSON *root = events_json();
    cJSON *events = cJSON_GetObjectItem(root, "events");
    CHECK(count(events) == LINK_EVENTS_PERSIST_MAX, "got %d", count(events));
    for (int i = 0; i < LINK_EVENTS_PERSIST_MAX; i++) {
        int n = writes + i;
        char want[128];
        snprintf(want, sizeof(want), "earlier boot +%ds wifi_up: n=%d" DMA, n < 16 ? n + 1 : n + 300, n);
        CHECK(strcmp(at(events, i), want) == 0, "after a cut at %d, event %d: %s", writes, i,
              at(events, i));
    }
    cJSON_Delete(root);
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=power_on");
    tick_at(300 * SEC, false);
    char key[4] = {'e', '0', (char)('0' + writes), '\0'};
    check_slot(key, "reset=power_on");
    CHECK(slot_seq(key) == 16u + (unsigned)writes, "seq %u", slot_seq(key));
}

// A session that ends and comes back between two ticks starts the day online
// again; so does one the ticks see.
static void run_blip(void) {
    CHECK(link_events_init(), "init failed");
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=power_on");
    link_events_restore();
    tick_at(1 * SEC, false);
    tick_at(300 * SEC, false);
    CHECK(g_nvs_count == 1, "not saved offline");
    g_now_us = 400 * SEC;
    link_events_record(LINK_EVENT_SESSION_UP, "established");
    tick_at(405 * SEC, true);
    g_now_us = 1000 * SEC;
    link_events_record(LINK_EVENT_SESSION_DOWN, "server closed connection");
    g_now_us = 1002 * SEC;
    link_events_record(LINK_EVENT_SESSION_UP, "established");
    tick_at(1005 * SEC, true);
    tick_at(400 * SEC + DAY, true);
    CHECK(g_nvs_count == 1, "erased a day after the first session_up, through a short outage");
    tick_at(1002 * SEC + DAY - SEC, true);
    CHECK(g_nvs_count == 1, "erased before a day online");
    tick_at(1002 * SEC + DAY, true);
    CHECK(g_nvs_count == 0, "not erased a day after the outage");
}

// The server's text after the RAM-only mark shows in device.health but is never
// saved, also where an event quotes it.
static void run_ram_only(void) {
    CHECK(link_events_init(), "init failed");
    link_events_restore();
    g_now_us = 10 * SEC;
    link_events_record(LINK_EVENT_TUNNEL_DOWN, "%s",
                       "server reset stream, code=3" LINK_EVENTS_RAM_ONLY ": replaced by 10.0.0.7");
    link_events_record(LINK_EVENT_TUNNEL_UP, "back after 0s: 1 reopens, last fail: %s",
                       "server reset stream, code=3" LINK_EVENTS_RAM_ONLY ": replaced by 10.0.0.7");
    const char *want[] = {
        "0s ago tunnel_down: server reset stream, code=3: replaced by 10.0.0.7" DMA,
        "0s ago tunnel_up: back after 0s: 1 reopens, last fail: server reset stream, code=3: replaced by 10.0.0.7" DMA,
    };
    expect_events(want, 2);
    tick_at(10 * SEC, false);
    tick_at(400 * SEC, false);
    check_slot("e00", "server reset stream, code=3");
    check_slot("e01", "back after 0s: 1 reopens, last fail: server reset stream, code=3");
}

// A failed erase is reported, saves nothing until a later tick's erase goes
// through, and a namespace never written isn't created to be erased.
static void run_forget_failures(void) {
    CHECK(link_events_init(), "init failed");
    link_events_restore();
    CHECK(link_events_forget_owner() && g_nvs_rw_opens == 0, "a blank namespace was opened to write");
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=power_on");
    tick_at(1 * SEC, false);
    tick_at(400 * SEC, false);
    check_slot("e00", "reset=power_on");

    g_nvs_erase_fails = true;
    CHECK(!link_events_forget_owner(), "a failed erase reported as done");
    g_now_us = 500 * SEC;
    link_events_record(LINK_EVENT_WIFI_DOWN, "after the forget");
    tick_at(1000 * SEC, false);
    CHECK(g_nvs_count == 1 && !slot_detail("e01"), "saved while the erase is owed");
    g_nvs_erase_fails = false;
    g_nvs_commit_fails = true;
    tick_at(1005 * SEC, false);
    CHECK(!slot_detail("e01"), "saved after an erase whose commit failed");
    g_nvs_commit_fails = false;
    tick_at(1010 * SEC, false);
    CHECK(g_nvs_count == 0, "%zu keys after the erase", g_nvs_count);
    tick_at(1060 * SEC, false);
    CHECK(g_nvs_count == 1, "%zu keys after the next save", g_nvs_count);
    check_slot("e00", "after the forget");   // events after the forget save once it's done

    g_nvs_commit_fails = true;
    CHECK(!link_events_forget_owner(), "a failed commit reported as done");
    g_nvs_commit_fails = false;
}

// The first offline save fails at its third slot write; two more events come,
// then the retry is cut after `writes` slot writes.
static void run_retry(const char *path, int writes) {
    CHECK(link_events_init(), "init failed");
    link_events_restore();
    for (int i = 0; i < 16; i++) {
        g_now_us = (i + 1) * SEC;
        link_events_record(LINK_EVENT_WIFI_UP, "n=%d", i);
    }
    g_nvs_writes_left = 2;
    tick_at(300 * SEC, false);
    check_slot("e00", "n=0");
    check_slot("e01", "n=1");
    CHECK(!slot_detail("e02"), "the failed write reached flash");
    g_nvs_writes_left = -1;
    for (int i = 16; i < 18; i++) {
        g_now_us = (i + 300) * SEC;
        link_events_record(LINK_EVENT_WIFI_UP, "n=%d", i);
    }
    g_nvs_writes_left = writes;
    tick_at(360 * SEC, false);
    nvs_save(path);
}

// Reads back exactly n=first..last, oldest first.
static void expect_saved_run(int first, int last, const char *when) {
    cJSON *root = events_json();
    cJSON *events = cJSON_GetObjectItem(root, "events");
    CHECK(count(events) == last - first + 1, "%s: %d events, want n=%d..%d", when, count(events), first, last);
    for (int i = 0; i < count(events); i++) {
        const char *n = strstr(at(events, i), "n=");
        CHECK(n && atoi(n + 2) == first + i, "%s: event %d is %s, want n=%d", when, i, at(events, i), first + i);
    }
    cJSON_Delete(root);
}

// The failed slot is written again on the retry: n=0, n=1, then n=2.. as far
// as the cut let it, the newest 16 of them.
static void run_retry_reload(const char *path, int writes) {
    nvs_load(path);
    CHECK(link_events_init(), "init failed");
    link_events_restore();
    char when[48];
    snprintf(when, sizeof(when), "after a retry cut at %d", writes);
    int last = 1 + writes;
    expect_saved_run(last - 15 > 0 ? last - 15 : 0, last, when);
}

// The same with no event between the failure and the retry: all 16 saved.
static void run_retry_same(const char *path) {
    CHECK(link_events_init(), "init failed");
    link_events_restore();
    for (int i = 0; i < 16; i++) {
        g_now_us = (i + 1) * SEC;
        link_events_record(LINK_EVENT_WIFI_UP, "n=%d", i);
    }
    g_nvs_writes_left = 2;
    tick_at(300 * SEC, false);
    g_nvs_writes_left = -1;
    tick_at(360 * SEC, false);
    nvs_save(path);
}

static void run_retry_same_reload(const char *path) {
    nvs_load(path);
    CHECK(link_events_init(), "init failed");
    link_events_restore();
    expect_saved_run(0, 15, "a retry with nothing new");
}

// A setting with no room gets the history's: erased, and nothing more saved
// this boot, offline or at a restart.
static void run_make_room(const char *path) {
    nvs_load(path);
    CHECK(g_nvs_count > 0, "nothing saved to give");
    CHECK(link_events_init(), "init failed");
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=power_on");
    link_events_restore();
    CHECK(link_events_make_room() && g_nvs_count == 0, "%zu keys left after making room", g_nvs_count);
    g_now_us = 100 * SEC;
    link_events_record(LINK_EVENT_WIFI_DOWN, "esp-idf reason=201 rssi=-80");
    tick_at(1 * SEC, false);
    tick_at(400 * SEC, false);
    tick_at(500 * SEC, false);
    g_shutdown();
    CHECK(g_nvs_count == 0, "saved again after making room");
    CHECK(!link_events_make_room(), "nothing left to give, yet it said it freed some");
    nvs_save(path);
}

// The namespace is config_store's too: a set-up gadget's keys stay through
// every erase, and once the history is erased nothing of it is left, not even
// a namespace entry (NVS never deletes one).
static void run_shared_ns(void) {
    nvs_put("node_id", "gadget-1", 9);   // config_store's
    const size_t used_before = g_nvs_other_used + g_nvs_count * 5 + 1;
    CHECK(link_events_init(), "init failed");
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=power_on");
    link_events_restore();
    tick_at(1 * SEC, false);
    tick_at(400 * SEC, false);
    check_slot("e00", "reset=power_on");
    CHECK(link_events_make_room(), "a saved slot gave no room");
    CHECK(nvs_find("node_id") && !nvs_find(slot_name("e00")), "the make-room erase took the wrong keys");
    nvs_stats_t stats;
    CHECK(nvs_get_stats(NULL, &stats) == ESP_OK && stats.used_entries == used_before, "%zu entries used, %zu before",
          stats.used_entries, used_before);
    CHECK(!link_events_make_room(), "config_store's keys counted as the history's");
}

// The same with an owner change's erase.
static void run_shared_ns_forget(void) {
    nvs_put("node_id", "gadget-1", 9);
    CHECK(link_events_init(), "init failed");
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=power_on");
    link_events_restore();
    tick_at(1 * SEC, false);
    tick_at(400 * SEC, false);
    check_slot("e00", "reset=power_on");
    CHECK(link_events_forget_owner(), "forget failed");
    CHECK(g_nvs_count == 1 && nvs_find("node_id"), "%zu keys left", g_nvs_count);
}

// A boot after that: the namespace is there, emptied, with nothing to give.
static void run_make_room_emptied(const char *path) {
    nvs_load(path);
    CHECK(g_nvs_ns_exists && g_nvs_count == 0, "the emptied namespace isn't there");
    CHECK(link_events_init(), "init failed");
    link_events_restore();
    CHECK(!link_events_make_room(), "an emptied namespace said it freed room");
}

// A copy saved with room to spare goes once other writes take the room
// credentials need, and nothing is saved again until it's back.
static void run_room_lost(void) {
    const size_t token = 1 + (2048 + 31) / 32;
    const size_t reserve = token + 5 * (token - 1) + 1;
    g_nvs_other_used = g_nvs_total - NVS_PAGE_ENTRIES - 8 - reserve;   // one event and the namespace
    CHECK(link_events_init(), "init failed");
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=power_on");
    link_events_restore();
    tick_at(1 * SEC, false);
    tick_at(400 * SEC, false);
    check_slot("e00", "reset=power_on");
    tick_at(405 * SEC, false);
    CHECK(g_nvs_count == 1, "erased while there was room");
    g_nvs_other_used += 3;   // a setting written elsewhere
    tick_at(410 * SEC, false);
    CHECK(g_nvs_count == 0, "kept the copy once credentials needed the room");
    g_now_us = 420 * SEC;
    link_events_record(LINK_EVENT_WIFI_DOWN, "esp-idf reason=201 rssi=-80");
    tick_at(500 * SEC, false);
    CHECK(g_nvs_count == 0, "saved again without the room");
    g_nvs_other_used -= 100;   // it's back
    tick_at(560 * SEC, false);
    check_slot("e00", "reset=power_on");
    check_slot("e01", "esp-idf reason=201 rssi=-80");
}

// A save goes only when it leaves room for a token refresh whatever the
// fragmentation: two strings of a token's entries, the second on a page the
// pigeonhole guarantees. One event short of that, nothing is saved.
static void run_room(int pages, bool fits) {
    const size_t token = 1 + (2048 + 31) / 32;
    const size_t reserve = token + (size_t)(pages - 1) * (token - 1) + 1;
    g_nvs_total = (size_t)pages * NVS_PAGE_ENTRIES;
    g_nvs_other_used = g_nvs_total - NVS_PAGE_ENTRIES - 8 - reserve + (fits ? 0 : 1);   // one event, the namespace
    CHECK(link_events_init(), "init failed");
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=power_on");
    link_events_restore();
    tick_at(1 * SEC, false);
    tick_at(400 * SEC, false);
    CHECK((g_nvs_count == 1) == fits, "%d pages, %zu other entries used: %zu saved", pages, g_nvs_other_used,
          g_nvs_count);
}

// A namespace never written has nothing to give, and isn't created to say so.
static void run_make_room_blank(void) {
    CHECK(link_events_init(), "init failed");
    link_events_restore();
    CHECK(!link_events_make_room() && g_nvs_rw_opens == 0, "a blank namespace was opened to write");
}

// A boot whose restore couldn't read the store (no memory to read it into, or
// an open that failed) writes nothing over it, offline or at a restart.
static void run_restore_unreadable(const char *path, bool no_memory) {
    nvs_load(path);
    CHECK(g_nvs_count > 0, "nothing saved to keep");
    nvs_item_t before[NVS_MAX_KEYS];
    size_t before_count = g_nvs_count;
    memcpy(before, g_nvs, sizeof(before));
    CHECK(link_events_init(), "init failed");
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=power_on");
    if (no_memory) g_fail_psram = true;
    else g_nvs_open_fails = true;
    link_events_restore();
    g_fail_psram = false;
    g_nvs_open_fails = false;
    tick_at(1 * SEC, false);
    g_now_us = 100 * SEC;
    link_events_record(LINK_EVENT_WIFI_DOWN, "esp-idf reason=201 rssi=-80");
    tick_at(400 * SEC, false);
    tick_at(500 * SEC, false);
    if (g_shutdown) g_shutdown();
    CHECK(g_nvs_count == before_count && memcmp(before, g_nvs, sizeof(before)) == 0,
          "wrote over a store it couldn't read (%s)", no_memory ? "no memory" : "open failed");
}

// A restart right after the session came back saves nothing: the Link may be
// online again.
static void run_shutdown_after_reconnect(void) {
    CHECK(link_events_init(), "init failed");
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=power_on");
    link_events_restore();
    tick_at(1 * SEC, false);
    tick_at(400 * SEC, false);
    check_slot("e00", "reset=power_on");
    g_now_us = 410 * SEC;
    link_events_record(LINK_EVENT_SESSION_UP, "established");
    g_now_us = 470 * SEC;
    g_shutdown();
    CHECK(!slot_detail("e01"), "saved at a restart after the session came back");
}

// Five minutes offline passed since the last tick: a restart saves the outage.
static void run_shutdown_crossed(void) {
    CHECK(link_events_init(), "init failed");
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=power_on");
    link_events_restore();
    tick_at(1 * SEC, false);
    tick_at(299 * SEC, false);
    CHECK(g_nvs_count == 0, "saved before five minutes offline");
    g_now_us = 301 * SEC;
    g_shutdown();
    check_slot("e00", "reset=power_on");
}

// The restart right after an owner change saves nothing, however long the
// device was offline before it.
static void run_shutdown_after_forget(void) {
    CHECK(link_events_init(), "init failed");
    g_now_us = 1 * SEC;
    link_events_record(LINK_EVENT_BOOT, "reset=power_on");
    link_events_restore();
    tick_at(1 * SEC, false);
    tick_at(400 * SEC, false);
    check_slot("e00", "reset=power_on");
    g_now_us = 410 * SEC;
    CHECK(link_events_forget_owner() && g_nvs_count == 0, "not forgotten");
    g_now_us = 411 * SEC;
    link_events_record(LINK_EVENT_WIFI_DOWN, "after the forget");
    g_now_us = 420 * SEC;
    g_shutdown();
    CHECK(g_nvs_count == 0, "saved at the restart after an owner change");
}

// Without PSRAM nothing is saved, but an earlier boot's copy is erased.
static void run_forget_no_psram(const char *path) {
    nvs_load(path);
    CHECK(g_nvs_count > 0, "nothing saved to forget");
    g_fail_psram = true;
    CHECK(!link_events_init(), "init must fail without PSRAM");
    link_events_restore();
    g_nvs_erase_fails = true;
    CHECK(!link_events_forget_owner(), "a failed erase reported as done");
    g_nvs_erase_fails = false;
    CHECK(link_events_forget_owner() && g_nvs_count == 0, "%zu keys left", g_nvs_count);
}

int main(int argc, char **argv) {
    if (argc == 1) {
        run_ring();
    } else {
        CHECK(argc >= 2 && argc <= 4, "usage: %s [MODE [NVS_FILE [WRITES]]]", argv[0]);
        const char *mode = argv[1];
        const char *path = argc > 2 ? argv[2] : NULL;
        int writes = argc > 3 ? atoi(argv[3]) : 0;
        if (strcmp(mode, "blip") == 0) run_blip();
        else if (strcmp(mode, "ram_only") == 0) run_ram_only();
        else if (strcmp(mode, "forget_failures") == 0) run_forget_failures();
        else if (strcmp(mode, "shutdown_after_reconnect") == 0) run_shutdown_after_reconnect();
        else if (strcmp(mode, "make_room_blank") == 0) run_make_room_blank();
        else if (strcmp(mode, "room6_fits") == 0) run_room(6, true);
        else if (strcmp(mode, "room6_short") == 0) run_room(6, false);
        else if (strcmp(mode, "room12_fits") == 0) run_room(12, true);
        else if (strcmp(mode, "room12_short") == 0) run_room(12, false);
        else if (strcmp(mode, "room_lost") == 0) run_room_lost();
        else if (strcmp(mode, "shared_ns") == 0) run_shared_ns();
        else if (strcmp(mode, "shared_ns_forget") == 0) run_shared_ns_forget();
        else if (strcmp(mode, "shutdown_crossed") == 0) run_shutdown_crossed();
        else if (strcmp(mode, "shutdown_after_forget") == 0) run_shutdown_after_forget();
        else if (!path) CHECK(false, "%s needs an NVS file", mode);
        else if (strcmp(mode, "forget_no_psram") == 0) run_forget_no_psram(path);
        else if (strcmp(mode, "cut") == 0) run_cut(path, writes);
        else if (strcmp(mode, "cut_reload") == 0) run_cut_reload(path, writes);
        else if (strcmp(mode, "retry") == 0) run_retry(path, writes);
        else if (strcmp(mode, "retry_reload") == 0) run_retry_reload(path, writes);
        else if (strcmp(mode, "retry_same") == 0) run_retry_same(path);
        else if (strcmp(mode, "retry_same_reload") == 0) run_retry_same_reload(path);
        else if (strcmp(mode, "make_room") == 0) run_make_room(path);
        else if (strcmp(mode, "make_room_emptied") == 0) run_make_room_emptied(path);
        else if (strcmp(mode, "restore_no_memory") == 0) run_restore_unreadable(path, true);
        else if (strcmp(mode, "restore_open_fails") == 0) run_restore_unreadable(path, false);
        else if (strcmp(mode, "boot1") == 0) run_boot1(path);
        else if (strcmp(mode, "boot2") == 0) run_boot2(path);
        else if (strcmp(mode, "boot3") == 0) run_boot3(path);
        else if (strcmp(mode, "boot4") == 0) run_boot4(path);
        else if (strcmp(mode, "limits") == 0) run_limits(path);
        else if (strcmp(mode, "limits_reload") == 0) run_limits_reload(path);
        else CHECK(false, "unknown mode %s", mode);
    }
    CHECK(g_lock_depth[0] == 0 && g_lock_depth[1] == 0, "lock leaked");
    puts("link_events harness OK");
    return 0;
}
