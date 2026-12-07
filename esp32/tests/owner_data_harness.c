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
 * partition 16 KB here) and NVS holding a previous owner's data: what an
 * unpair or a reset leaves on each build (tests/test_owner_data.py sets the
 * build's options in sdkconfig.h). The marks are looked up under the names the
 * apps' store and the offline queue read (STORE_NS/STORE_KEY,
 * QUEUE_NS/QUEUE_KEY). The WG1200's card prompt and station fix are written
 * and read back through their own stores (wg1200_card_prompt.c,
 * wg1200_station_gps.c), the Muse server, VM and token set by hand where
 * muse_settings.c keeps them.
 */

#include <assert.h>
#include <math.h>
#include <string.h>

#include "muse_owner_keys.h"
#include "owner_data.h"
#include "owner_data_fakes.h"
#include "wg1200_card_prompt.h"
#include "wg1200_gps.h"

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
static bool s_erase_fails;             /* NVS erases fail */
static bool s_apps_mark_fails;         /* the apps' store can't record its mark */
static bool s_files_mounted;           /* the avatar has "files" mounted */
static unsigned s_tasks, s_apps_forgets, s_queue_forgets, s_weather_forgets;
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

/* NVS: entries, each a namespace, a key and its value; s_room of them fit (fewer: a fuller NVS). */
#define NVS_SLOTS 16
static struct entry {
    char ns[16], key[16];
    nvs_type_t type;
    uint8_t value[WG1200_CARD_PROMPT_MAX + 1];
    size_t len;
    bool used;
} s_nvs[NVS_SLOTS];
static size_t s_room = NVS_SLOTS;
static const char *s_open[64];   /* each handle's namespace */
static int s_nopen;

static size_t used(void) {
    size_t n = 0;
    for (size_t i = 0; i < NVS_SLOTS; i++) n += s_nvs[i].used;
    return n;
}

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out) {
    bool known = false;
    for (size_t i = 0; i < NVS_SLOTS; i++) known |= s_nvs[i].used && !strcmp(s_nvs[i].ns, ns);
    if (mode == NVS_READONLY && !known) return ESP_ERR_NVS_NOT_FOUND;
    *out = s_nopen++ % 64;
    s_open[*out] = ns;
    return ESP_OK;
}

void nvs_close(nvs_handle_t h) { (void)h; }
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }

static struct entry *find(const char *ns, const char *key) {
    for (size_t i = 0; i < NVS_SLOTS; i++) {
        if (s_nvs[i].used && !strcmp(s_nvs[i].ns, ns) && !strcmp(s_nvs[i].key, key)) return &s_nvs[i];
    }
    return NULL;
}

static esp_err_t set(nvs_handle_t h, const char *key, nvs_type_t type, const void *value, size_t len) {
    if (s_nvs_fails) return ESP_FAIL;
    assert(len <= sizeof(s_nvs[0].value));
    if (used() >= s_room) return ESP_ERR_NVS_NOT_ENOUGH_SPACE;   /* a write takes an entry before the old one goes */
    struct entry *e = find(s_open[h], key);
    for (size_t i = 0; !e && i < NVS_SLOTS; i++) {
        if (!s_nvs[i].used) e = &s_nvs[i];
    }
    assert(e);
    snprintf(e->ns, sizeof(e->ns), "%s", s_open[h]);
    snprintf(e->key, sizeof(e->key), "%s", key);
    e->type = type;
    memcpy(e->value, value, len);
    e->len = len;
    e->used = true;
    return ESP_OK;
}

static esp_err_t get(nvs_handle_t h, const char *key, nvs_type_t type, void *out, size_t *len) {
    struct entry *e = find(s_open[h], key);
    if (!e) return ESP_ERR_NVS_NOT_FOUND;
    assert(e->type == type);   /* read back as it was written */
    if (*len < e->len) return ESP_ERR_NVS_INVALID_LENGTH;
    memcpy(out, e->value, e->len);
    *len = e->len;
    return ESP_OK;
}

esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v) { return set(h, key, NVS_TYPE_U8, &v, 1); }
esp_err_t nvs_set_u32(nvs_handle_t h, const char *key, uint32_t v) { return set(h, key, NVS_TYPE_U32, &v, 4); }
esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *out) {
    size_t n = 1;
    return get(h, key, NVS_TYPE_U8, out, &n);
}
esp_err_t nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *out) {
    size_t n = 4;
    return get(h, key, NVS_TYPE_U32, out, &n);
}
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *v) {
    return set(h, key, NVS_TYPE_STR, v, strlen(v) + 1);
}
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len) {
    return get(h, key, NVS_TYPE_STR, out, len);
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *v, size_t len) {
    return set(h, key, NVS_TYPE_BLOB, v, len);
}
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len) {
    return get(h, key, NVS_TYPE_BLOB, out, len);
}
esp_err_t nvs_find_key(nvs_handle_t h, const char *key, nvs_type_t *out_type) {
    struct entry *e = find(s_open[h], key);
    if (!e) return ESP_ERR_NVS_NOT_FOUND;
    if (out_type) *out_type = e->type;
    return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key) {
    if (s_erase_fails) return ESP_FAIL;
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

/* The apps' store (muse_apps_store.c): its mark in NVS first, which takes an entry, then its own task's wipe, which
 * runs at once here and clears it. */
bool muse_apps_forget_all(bool *no_room) {
    s_apps_forgets++;
    *no_room = false;
    if (s_apps_mark_fails) return false;
    nvs_handle_t h;
    esp_err_t err = nvs_open(STORE_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) err = nvs_set_u8(h, STORE_KEY, 1);
    if (err == ESP_OK) err = nvs_erase_key(h, STORE_KEY);
    *no_room = err == ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    return err == ESP_OK;
}
bool mg_glue_queue_forget(const char *why) { assert(why); s_queue_forgets++; return true; }
bool muse_avatar_files_mounted(void) { return s_files_mounted; }
void wg1200_weather_forget_owner(void) { s_weather_forgets++; }

/* ---- the previous owner's flash ---- */

static uint8_t s_before[NPARTS][SIZE];

/* Every partition holds data; each owner partition's last sector is already blank. */
static void owned(void) {
    s_nopen = 0;
    memset(s_nvs, 0, sizeof(s_nvs));
    s_room = NVS_SLOTS;
    for (size_t i = 0; i < NPARTS; i++) {
        for (size_t b = 0; b < SIZE; b++) s_parts[i].bytes[b] = (uint8_t)(i * 31 + b);
        if (owner_part(s_parts[i].p.label)) memset(s_parts[i].bytes + SIZE - SECTOR, 0xFF, SECTOR);
        s_parts[i].erases = 0;
        memcpy(s_before[i], s_parts[i].bytes, SIZE);
    }
    s_fail_label = s_lookup_fails = NULL;
    s_fail_stuck = s_task_fails = s_table_8mb = s_nvs_fails = s_erase_fails = false;
    s_apps_mark_fails = s_files_mounted = false;
    s_tasks = s_apps_forgets = s_queue_forgets = s_weather_forgets = 0;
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
    return e && e->type == NVS_TYPE_U8 && e->value[0];
}

static uint32_t queue_marked(void) {
    struct entry *e = find(QUEUE_NS, QUEUE_KEY);
    uint32_t to = 0;
    if (e && e->type == NVS_TYPE_U32) memcpy(&to, e->value, sizeof(to));
    return to;
}

/* ---- the previous owner's records beside the pairing ---- */

static void put_str(const char *ns, const char *key, const char *value) {
    nvs_handle_t h;
    assert(nvs_open(ns, NVS_READWRITE, &h) == ESP_OK && nvs_set_str(h, key, value) == ESP_OK);
}

/* A WG1200 owner's custom card prompt, its station's fix and the day's rain, and a Muse server, VM and token
 * set by hand (which a later Muse image reads, and whose token wins over a new pairing's account). */
static void records(void) {
    const char *answer = NULL;
    assert(wg1200_card_prompt_command("card.prompt", "the last owner's card at {location}", &answer));
    assert(answer && !strncmp(answer, "ok", 2));
    assert(wg1200_gps_save(0x1234ABCDu, 37.9807, 23.7108));
    nvs_handle_t h;
    static const uint8_t rain[24] = {1};
    assert(nvs_open(WG1200_NS, NVS_READWRITE, &h) == ESP_OK && nvs_set_blob(h, WG1200_KEY_DAILY, rain, 24) == ESP_OK);
    put_str(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_HOST, "other.example.com");
    put_str(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_VM, "vm-b");
    put_str(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_TOKEN, "tok-5");
}

static bool custom_prompt(void) {
    char text[WG1200_CARD_PROMPT_MAX + 1];
    wg1200_card_prompt_get(text, sizeof(text));
    return strcmp(text, WG1200_CARD_PROMPT_DEFAULT) != 0;
}

/* What a boot restores: wg1200_weather.c sends this fix with every forecast swipe. */
static bool station_fix(void) {
    double lat = 0, lon = 0;
    return wg1200_gps_load(&lat, &lon);
}

static bool hand_set_muse(void) {
    return find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_HOST) || find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_VM) ||
           find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_TOKEN);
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
#define FILES_LIVE 1   /* the avatar mounts files: closed to it at once, erased once it can't be reading them */
#else
#define FILES_LIVE 0
#endif

#if FILES_LIVE
static void files_closed(const char *label) {
    if (!strcmp(label, "files")) assert(owner_data_files_busy());   /* never read or mounted while they go */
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
#if FILES_LIVE
    s_on_erase = files_closed;
#endif
    assert(owner_data_forget("BLE unpair"));
    assert(s_apps_forgets == (APPS_RAW ? 0 : 1));
    expect_wiped("apps", APPS_RAW);
    expect_wiped("files", APPS_RAW);
    expect_wiped("mg_queue", QUEUE_RAW);
    assert(s_queue_forgets == (QUEUE_RAW ? 0 : 1));
    others_kept();
    assert(!apps_marked());   /* gone with them, or never set here (the apps' store keeps its own) */
    assert(queue_marked() == (QUEUE_RAW ? 0 : SIZE));
    /* The avatar's files stay closed to it until the next boot, which comes before a new owner. */
    assert(owner_data_restart_owed() == (bool)FILES_LIVE);
#if FILES_LIVE
    assert(owner_data_files_busy());
#endif
    printf("a reset wipes apps=%d files=%d mg_queue=%d, nothing else\n", blank("apps"), blank("files"),
           blank("mg_queue"));
}

/* The records an owner keeps in NVS beside the pairing go on every build, whatever wrote them, and nothing else
 * there: a boot after the reset has no station fix to send, the prompt is the default and no hand-set token
 * wins over the next owner's pairing. */
static void the_last_owners_records_go(void) {
    owned();
    records();
    put_str(WG1200_NS, "region", "1");   /* the station's radio region: the hardware's, not the owner's */
    assert(custom_prompt() && station_fix() && hand_set_muse());
    assert(owner_data_forget("server unpair"));
    assert(!custom_prompt() && !station_fix() && !hand_set_muse() && !find(WG1200_NS, WG1200_KEY_DAILY));
    assert(find(WG1200_NS, "region"));
#if CONFIG_MUSE_BOARD_WXM_WG1200
    assert(s_weather_forgets == 1);   /* and the weather task's own copies */
#endif
    printf("the last owner's records go: card prompt, station fix, rain, hand-set Muse server, VM and token\n");
}

/* One NVS won't erase stops the reset, as an unrecorded mark does. */
static void a_record_that_stays_stops_the_reset(void) {
    owned();
    records();
    s_erase_fails = true;
    assert(!owner_data_forget("BLE unpair") && !owner_data_short_of_room());
    s_erase_fails = false;
    printf("a record that stays stops the reset\n");
}

/* An NVS too full for one more entry still takes the wipe's marks: the records go first and make the room. */
static void a_full_nvs_still_records_the_wipe(void) {
    owned();
    records();
    s_room = used();
    assert(owner_data_forget("BLE unpair"));
    assert(!custom_prompt() && !station_fix() && !hand_set_muse());
    expect_wiped("apps", APPS_RAW);
    expect_wiped("mg_queue", QUEUE_RAW);
    assert(queue_marked() == (QUEUE_RAW ? 0 : SIZE));
    /* With nothing of the owner's to erase it can't, and says it's NVS that is full: the caller makes room. */
    owned();
    s_room = used();
    assert(!owner_data_forget("BLE unpair") && owner_data_short_of_room());
    printf("a full NVS still records the wipe\n");
}

/* A fix the station can't have reported is never kept: NaN, infinities, off the globe, the "no fix" 0,0. */
static void a_fix_off_the_globe_is_never_kept(void) {
    owned();
    const double bad[][2] = {{NAN, 23.7}, {37.9, INFINITY}, {91.0, 0.5}, {10.0, -180.5}, {0.0, 0.0}};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        assert(!wg1200_gps_save(1, bad[i][0], bad[i][1]));
    }
    assert(!station_fix());
    printf("a fix off the globe is never kept\n");
}

#if CONFIG_MUSE_WASM_APPS
/* The apps' store's mark out of room says so, as the others do: the caller makes room and asks again. On a table
 * without the raw-wiped partitions (an 8 MB one) it is the only mark. */
static void an_apps_store_out_of_room_asks_for_it(void) {
    owned();
    s_table_8mb = true;
    s_room = used();
    assert(!owner_data_forget("BLE unpair") && owner_data_short_of_room());
    s_room = NVS_SLOTS;   /* the pairing's entries gone */
    assert(owner_data_forget("BLE unpair") && !owner_data_short_of_room());
    printf("an apps store out of room asks for it\n");
}

/* The apps' store's own mark, unrecorded, stops the reset too; its wipe still starts. */
static void an_unrecorded_apps_mark_stops_the_reset(void) {
    owned();
    s_apps_mark_fails = true;
    assert(!owner_data_forget("BLE unpair") && !owner_data_short_of_room());
    assert(s_apps_forgets == 1);
    s_apps_mark_fails = false;
    printf("an unrecorded apps mark stops the reset\n");
}
#endif

#if FILES_LIVE
/* Files the avatar has mounted are closed to it at once and can't be erased under it: they stay marked for the
 * next boot, and a restart is owed before a new owner. */
static void mounted_files_close_at_once(void) {
    owned();
    s_files_mounted = true;
    assert(owner_data_forget("BLE unpair"));
    assert(owner_data_files_busy() && owner_data_restart_owed());
    assert(kept("files") && part("files")->erases == 0 && blank("apps") && apps_marked());
    /* The second forget once the old session is gone (finish_setup_reset): still nothing under the mount. */
    assert(owner_data_forget("unpaired"));
    assert(kept("files") && apps_marked() && owner_data_files_busy());
    printf("mounted files close at once and stay marked for the next boot\n");
}

/* The next boot (its own process: nothing of the last run's RAM) erases them before the avatar mounts them,
 * closed while they go, and opens them once they're blank and unmarked; one that fails keeps them closed until a
 * boot finishes it. */
static void the_next_boot_wipes_marked_files(void) {
    owned();
    nvs_handle_t h;
    assert(nvs_open(STORE_NS, NVS_READWRITE, &h) == ESP_OK && nvs_set_u8(h, STORE_KEY, 1) == ESP_OK);
    s_fail_label = "files";
    owner_data_resume();
    assert(!blank("files") && apps_marked() && owner_data_files_busy());
    s_fail_label = NULL;
    s_on_erase = files_closed;
    owner_data_resume();
    assert(blank("files") && blank("apps") && !apps_marked() && !owner_data_files_busy());
    assert(!owner_data_restart_owed());
    others_kept();
    printf("the next boot wipes marked files, closed until they're gone\n");
}
#endif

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
    assert(!owner_data_forget("BLE unpair") && !owner_data_short_of_room());   /* broken, not full */
    s_nvs_fails = false;
    expect_wiped("apps", APPS_RAW);
    expect_wiped("files", APPS_RAW);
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
    if (argc > 1 && !strcmp(argv[1], "mounted")) {   /* its own run: a forget closes files for the rest of it */
#if FILES_LIVE
        mounted_files_close_at_once();
#endif
        printf("ok\n");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "boot")) {   /* a boot with a wipe the last run marked */
#if FILES_LIVE
        the_next_boot_wipes_marked_files();
#endif
        printf("ok\n");
        return 0;
    }
    a_reset_wipes_every_owner_partition();
    the_last_owners_records_go();
    a_record_that_stays_stops_the_reset();
    a_full_nvs_still_records_the_wipe();
    a_fix_off_the_globe_is_never_kept();
#if CONFIG_MUSE_WASM_APPS
    an_unrecorded_apps_mark_stops_the_reset();
    an_apps_store_out_of_room_asks_for_it();
#endif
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
