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
 * main/owner_data.c on a fake 16 MB Muse table (partitions_muse.csv, every
 * partition 16 KB here) holding a previous owner's data: what an unpair or a
 * reset leaves on each build (tests/test_owner_data.py sets the build's
 * options in sdkconfig.h). The marks are looked up under the names the apps'
 * store and the offline queue read (STORE_NS/STORE_KEY, QUEUE_NS/QUEUE_KEY).
 */

#include <assert.h>
#include <string.h>

#include "owner_data.h"
#include "owner_data_fakes.h"

#define SECTOR 4096u
#define SIZE (4 * SECTOR)

static struct part {
    esp_partition_t p;
    uint8_t bytes[SIZE];
    unsigned erases;
} s_parts[] = {
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, 0x11000, SIZE, SECTOR, "nvs"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, 0x1D000, SIZE, SECTOR, "otadata"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_PHY, 0x1F000, SIZE, SECTOR, "phy_init"}, {0}, 0},
    {{ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, 0x20000, SIZE, SECTOR, "ota_0"}, {0}, 0},
    {{ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, 0x420000, SIZE, SECTOR, "ota_1"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, 0x820000, SIZE, SECTOR, "prod_data"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x41, 0x821000, SIZE, SECTOR, "prod_bak"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_LITTLEFS, 0x830000, SIZE, SECTOR, "apps"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_LITTLEFS, 0xA30000, SIZE, SECTOR, "files"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x4D, 0xE30000, SIZE, SECTOR, "mg_queue"}, {0}, 0},
};
#define NPARTS (sizeof(s_parts) / sizeof(s_parts[0]))
static bool s_table_8mb;               /* partitions_muse_8mb.csv: no apps, files or mg_queue */
static const char *s_fail_label;       /* erasing this partition's second sector fails */
static bool s_fail_stuck;              /* ... reports success but leaves the bytes */
static bool s_task_fails;              /* xTaskCreate fails: a power cut before the erase, for the test */
static const char *s_lookup_fails;     /* looking this partition up fails (no memory for the iterator) */
static bool s_nvs_fails;               /* NVS writes fail */
static unsigned s_tasks, s_apps_forgets, s_queue_forgets;
static void (*s_on_erase)(const char *label);

static struct part *part(const char *label) {
    for (size_t i = 0; i < NPARTS; i++) {
        if (!strcmp(s_parts[i].p.label, label)) return &s_parts[i];
    }
    assert(!"no such partition");
    return NULL;
}

static bool owner_part(const char *label) {
    return !strcmp(label, "apps") || !strcmp(label, "files") || !strcmp(label, "mg_queue");
}

esp_err_t esp_partition_find_first_err(esp_partition_type_t type, esp_partition_subtype_t subtype, const char *label,
                                       const esp_partition_t **partition) {
    *partition = NULL;
    if (s_lookup_fails && !strcmp(s_lookup_fails, label)) return ESP_ERR_NO_MEM;
    for (size_t i = 0; i < NPARTS; i++) {
        const esp_partition_t *p = &s_parts[i].p;
        if (s_table_8mb && owner_part(p->label)) continue;
        if (p->type == type && p->subtype == subtype && !strcmp(p->label, label)) {
            *partition = p;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

static struct part *of(const esp_partition_t *p) {
    for (size_t i = 0; i < NPARTS; i++) {
        if (&s_parts[i].p == p) return &s_parts[i];
    }
    assert(!"not a partition");
    return NULL;
}

esp_err_t esp_partition_read(const esp_partition_t *p, size_t offset, void *dst, size_t size) {
    assert(offset + size <= p->size);
    memcpy(dst, of(p)->bytes + offset, size);
    return ESP_OK;
}

esp_err_t esp_partition_erase_range(const esp_partition_t *p, size_t offset, size_t size) {
    struct part *q = of(p);
    assert(offset % SECTOR == 0 && size % SECTOR == 0 && offset + size <= p->size);
    /* Never more than a sector at a time: each erase stops the cache. */
    assert(size == SECTOR);
    q->erases++;
    if (s_on_erase) s_on_erase(p->label);
    if (s_fail_label && !strcmp(s_fail_label, p->label) && offset == SECTOR) {
        return s_fail_stuck ? ESP_OK : ESP_FAIL;
    }
    memset(q->bytes + offset, 0xFF, size);
    return ESP_OK;
}

/* NVS: a few entries, each a namespace, a key and its value. */
static struct entry {
    char ns[16], key[16];
    uint32_t value;
    int width;   /* 1: u8, 4: u32 */
    bool used;
} s_nvs[8];
static const char *s_open[64];   /* each handle's namespace */
static int s_nopen;

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out) {
    bool known = false;
    for (size_t i = 0; i < 8; i++) known |= s_nvs[i].used && !strcmp(s_nvs[i].ns, ns);
    if (mode == NVS_READONLY && !known) return ESP_ERR_NVS_NOT_FOUND;
    *out = s_nopen++ % 64;
    s_open[*out] = ns;
    return ESP_OK;
}

void nvs_close(nvs_handle_t h) { (void)h; }
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }

static struct entry *find(const char *ns, const char *key) {
    for (size_t i = 0; i < 8; i++) {
        if (s_nvs[i].used && !strcmp(s_nvs[i].ns, ns) && !strcmp(s_nvs[i].key, key)) return &s_nvs[i];
    }
    return NULL;
}

static esp_err_t set(nvs_handle_t h, const char *key, uint32_t value, int width) {
    if (s_nvs_fails) return ESP_FAIL;
    struct entry *e = find(s_open[h], key);
    for (size_t i = 0; !e && i < 8; i++) {
        if (!s_nvs[i].used) e = &s_nvs[i];
    }
    assert(e);
    snprintf(e->ns, sizeof(e->ns), "%s", s_open[h]);
    snprintf(e->key, sizeof(e->key), "%s", key);
    e->value = value;
    e->width = width;
    e->used = true;
    return ESP_OK;
}

static esp_err_t get(nvs_handle_t h, const char *key, uint32_t *out, int width) {
    struct entry *e = find(s_open[h], key);
    if (!e) return ESP_ERR_NVS_NOT_FOUND;
    assert(e->width == width);   /* read back as it was written */
    *out = e->value;
    return ESP_OK;
}

esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v) { return set(h, key, v, 1); }
esp_err_t nvs_set_u32(nvs_handle_t h, const char *key, uint32_t v) { return set(h, key, v, 4); }
esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *out) {
    uint32_t v = 0;
    esp_err_t err = get(h, key, &v, 1);
    *out = (uint8_t)v;
    return err;
}
esp_err_t nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *out) { return get(h, key, out, 4); }
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key) {
    struct entry *e = find(s_open[h], key);
    if (!e) return ESP_ERR_NVS_NOT_FOUND;
    e->used = false;
    return ESP_OK;
}

/* A task runs to its end before xTaskCreate returns. */
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, unsigned stack, void *arg, unsigned prio,
                       TaskHandle_t *out) {
    (void)name; (void)stack; (void)prio; (void)out;
    if (s_task_fails) return pdFAIL;
    s_tasks++;
    fn(arg);
    return pdPASS;
}
void vTaskDelete(TaskHandle_t task) { (void)task; }
void vTaskDelay(int ticks) { assert(ticks > 0); }   /* the rest of the system runs between sectors */

void muse_apps_forget_all(void) { s_apps_forgets++; }
bool mg_glue_queue_forget(const char *why) { assert(why); s_queue_forgets++; return true; }

/* ---- the previous owner's flash ---- */

static uint8_t s_before[NPARTS][SIZE];

/* Every partition holds data; each owner partition's last sector is already blank. */
static void owned(void) {
    s_nopen = 0;
    memset(s_nvs, 0, sizeof(s_nvs));
    for (size_t i = 0; i < NPARTS; i++) {
        for (size_t b = 0; b < SIZE; b++) s_parts[i].bytes[b] = (uint8_t)(i * 31 + b);
        if (owner_part(s_parts[i].p.label)) memset(s_parts[i].bytes + SIZE - SECTOR, 0xFF, SECTOR);
        s_parts[i].erases = 0;
        memcpy(s_before[i], s_parts[i].bytes, SIZE);
    }
    s_fail_label = s_lookup_fails = NULL;
    s_fail_stuck = s_task_fails = s_table_8mb = s_nvs_fails = false;
    s_tasks = s_apps_forgets = s_queue_forgets = 0;
    s_on_erase = NULL;
}

static bool blank(const char *label) {
    const struct part *q = part(label);
    for (size_t b = 0; b < SIZE; b++) {
        if (q->bytes[b] != 0xFF) return false;
    }
    return true;
}

static bool kept(const char *label) {
    const struct part *q = part(label);
    return !memcmp(q->bytes, s_before[q - s_parts], SIZE);
}

/* Nothing an owner change may not touch: the app slots, otadata, NVS, PHY and factory data. */
static void others_kept(void) {
    static const char *const others[] = {"nvs", "otadata", "phy_init", "ota_0", "ota_1", "prod_data", "prod_bak"};
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        assert(kept(others[i]) && part(others[i])->erases == 0);
    }
}

static bool apps_marked(void) {
    struct entry *e = find(STORE_NS, STORE_KEY);
    return e && e->width == 1 && e->value;
}

static uint32_t queue_marked(void) {
    struct entry *e = find(QUEUE_NS, QUEUE_KEY);
    return e && e->width == 4 ? e->value : 0;
}

#if CONFIG_MUSE_WASM_APPS
#define APPS_RAW 0   /* the apps' store wipes apps and files */
#else
#define APPS_RAW 1
#endif
#if CONFIG_MUSE_GADGET_BLE_AUDIO
#define QUEUE_RAW 0  /* the offline queue wipes its clips, asked from the wipe task; the mark is its to clear */
#else
#define QUEUE_RAW 1
#endif
#if CONFIG_MUSE_AVATAR_SYNC && !CONFIG_MUSE_WASM_APPS
#define FILES_LATER 1   /* the avatar may have files mounted: erased at the next boot */
#else
#define FILES_LATER 0
#endif

#if FILES_LATER
static void files_busy(const char *label) {
    assert(owner_data_files_busy() == !!strcmp(label, "mg_queue"));   /* until files are done */
}
#endif

static void expect_wiped(const char *label, bool raw) {
    if (raw) {
        assert(blank(label));
        assert(part(label)->erases == 3);   /* the blank fourth sector is left alone */
    } else {
        assert(kept(label) && part(label)->erases == 0);
    }
}

static void a_reset_wipes_every_owner_partition(void) {
    owned();
    assert(owner_data_forget("BLE unpair"));
    assert(s_apps_forgets == (APPS_RAW ? 0 : 1));
    expect_wiped("apps", APPS_RAW);
    expect_wiped("files", APPS_RAW && !FILES_LATER);
    expect_wiped("mg_queue", QUEUE_RAW);
    assert(s_queue_forgets == (QUEUE_RAW ? 0 : 1));
    others_kept();
    assert(apps_marked() == (bool)FILES_LATER);   /* kept until files go too */
    assert(queue_marked() == (QUEUE_RAW ? 0 : SIZE));
    printf("a reset wipes apps=%d files=%d mg_queue=%d, nothing else\n", blank("apps"), blank("files"),
           blank("mg_queue"));
#if FILES_LATER
    /* The next boot erases files before the avatar mounts them: it doesn't while they go. */
    s_on_erase = files_busy;
    owner_data_resume();
    assert(blank("files") && !apps_marked() && !owner_data_files_busy());
    others_kept();
    printf("the next boot wipes files\n");
    /* One that fails keeps them closed to the avatar for that boot, and the next boot tries again. */
    owned();
    owner_data_forget("BLE unpair");
    s_fail_label = "files";
    owner_data_resume();
    assert(!blank("files") && apps_marked() && owner_data_files_busy());
    s_fail_label = NULL;
    owner_data_resume();
    assert(blank("files") && !apps_marked() && !owner_data_files_busy());
    printf("a failed files erase keeps them closed until a boot finishes it\n");
#endif
}

#if APPS_RAW || QUEUE_RAW
static void a_failed_erase_keeps_its_mark_for_the_next_boot(bool stuck) {
    owned();
    const char *label = APPS_RAW ? "apps" : "mg_queue";
    s_fail_label = label;
    s_fail_stuck = stuck;   /* the erase says it worked: only reading it back tells */
    owner_data_forget("factory reset");
    assert(!blank(label));
    assert(APPS_RAW ? apps_marked() : queue_marked() != 0);
    others_kept();
    s_fail_label = NULL;
    owner_data_resume();
    assert(blank(label) && !apps_marked() && queue_marked() == (QUEUE_RAW ? 0 : SIZE));
#if APPS_RAW
    assert(blank("files"));
#endif
    others_kept();
    printf("a failed erase (%s) is finished at the next boot\n", stuck ? "unchanged bytes" : "an error");
}

static void a_power_cut_before_the_erase_is_finished_at_boot(void) {
    owned();
    s_task_fails = true;
    owner_data_forget("server unpair");
    assert(kept("apps") && kept("files") && kept("mg_queue"));
    /* What the next image reads, whichever it is: the apps' store's and the offline queue's marks. */
    assert(apps_marked() == (bool)APPS_RAW);
    assert(queue_marked() == SIZE);
    s_task_fails = false;
    owner_data_resume();
    expect_wiped("apps", APPS_RAW);
    expect_wiped("files", APPS_RAW);
    expect_wiped("mg_queue", QUEUE_RAW);
    /* With BLE audio the queue resumes its own wipe when it mounts: its mark stays for it. */
    assert(!apps_marked() && queue_marked() == (QUEUE_RAW ? 0 : SIZE));
    others_kept();
    printf("a wipe a power cut stopped is finished at boot\n");
}

/* An unpair while a wipe runs adds to it: one task, a second pass. */
static unsigned s_again;
static void unpair_again(const char *label) {
    if (!s_again++) {
        (void)label;
        owner_data_forget("server unpair");
    }
}

static void an_unpair_during_a_wipe_joins_it(void) {
    owned();
    s_again = 0;
    s_on_erase = unpair_again;
    owner_data_forget("BLE unpair");
    assert(s_tasks == 1 && s_again > 0);
    expect_wiped("apps", APPS_RAW);
    expect_wiped("mg_queue", QUEUE_RAW);
    others_kept();
    printf("an unpair during a wipe joins it\n");
}
#endif

static void a_table_without_them_has_nothing_to_wipe(void) {
    owned();
    s_table_8mb = true;
    assert(owner_data_forget("BLE unpair"));
    owner_data_resume();
    assert(s_tasks == 0 && !apps_marked() && !queue_marked() && s_queue_forgets == 0);
    for (size_t i = 0; i < NPARTS; i++) assert(s_parts[i].erases == 0);
    printf("an 8 MB table: nothing to wipe\n");
}

/* A partition whose lookup fails is never taken for one the table doesn't have. */
static void a_failed_lookup_is_not_an_absent_partition(void) {
    owned();
    s_lookup_fails = APPS_RAW ? "apps" : "mg_queue";
    assert(owner_data_forget("BLE unpair"));
    assert(APPS_RAW ? kept("apps") && apps_marked() : queue_marked() == UINT32_MAX);
    others_kept();
    s_lookup_fails = NULL;
    owner_data_resume();
    expect_wiped("apps", APPS_RAW);
    expect_wiped("mg_queue", QUEUE_RAW);
    assert(!apps_marked());
    others_kept();
    printf("a failed lookup keeps the mark until a boot can wipe\n");
}

/* A mark NVS can't hold: the caller hears it (a reset doesn't go ahead), and the wipe still runs. */
static void an_unrecorded_wipe_says_so(void) {
    owned();
    s_nvs_fails = true;
    assert(!owner_data_forget("BLE unpair"));
    s_nvs_fails = false;
    expect_wiped("apps", APPS_RAW);
    expect_wiped("files", APPS_RAW && !FILES_LATER);
    others_kept();
    printf("an unrecorded wipe is reported\n");
}

static void a_boot_without_a_mark_erases_nothing(void) {
    owned();
    owner_data_resume();
    assert(s_tasks == 0);
    for (size_t i = 0; i < NPARTS; i++) assert(kept(s_parts[i].p.label) && s_parts[i].erases == 0);
    printf("a boot with no wipe owed erases nothing\n");
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "lookup")) {   /* its own run: the queue's mark stays set where its owner has it */
        a_failed_lookup_is_not_an_absent_partition();
        printf("ok\n");
        return 0;
    }
    a_reset_wipes_every_owner_partition();
#if APPS_RAW || QUEUE_RAW
    a_failed_erase_keeps_its_mark_for_the_next_boot(false);
    a_failed_erase_keeps_its_mark_for_the_next_boot(true);
    a_power_cut_before_the_erase_is_finished_at_boot();
    an_unpair_during_a_wipe_joins_it();
#endif
    a_table_without_them_has_nothing_to_wipe();
    an_unrecorded_wipe_says_so();
    a_boot_without_a_mark_erases_nothing();
    printf("ok\n");
    return 0;
}
