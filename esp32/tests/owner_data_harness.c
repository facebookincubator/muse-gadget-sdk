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
 * main/owner_data.c on a fake 16 MB Muse table (partitions_muse.csv plus a crash dump, vendors' partitions and one a
 * table might add; every partition 16 KB here) and NVS holding a previous owner's data: what an unpair or a reset
 * leaves on each build (tests/test_owner_data.py sets the build's options in sdkconfig.h). The marks are looked up
 * under the names the apps' store and the offline queue read (STORE_NS/STORE_KEY, QUEUE_NS/QUEUE_KEY). The WG1200's
 * card prompt and station fix are written and read back through their own stores (wg1200_card_prompt.c,
 * wg1200_station_gps.c), the Muse server, VM and token set by hand where muse_settings.c keeps them. "table CSV" runs
 * an unpair on that partition table instead and prints what it erased.
 */

#include <assert.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "muse_owner_keys.h"
#include "owner_data.h"
#include "owner_data_fakes.h"
#include "wg1200_card_prompt.h"
#include "wg1200_gps.h"

#define SECTOR 4096u
#define SIZE (4 * SECTOR)
#define MAXPARTS 32

static struct part {
    esp_partition_t p;
    uint8_t bytes[SIZE];
    unsigned erases;
} s_parts[MAXPARTS] = {
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, 0x11000, SIZE, SECTOR, MUSE_NVS}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, 0x1D000, SIZE, SECTOR, "otadata"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_PHY, 0x1F000, SIZE, SECTOR, "phy_init"}, {0}, 0},
    /* A crash dump partition, as the ESP-Mosaico's tables have, whatever its label. */
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, 0x1E0000, SIZE, SECTOR, "crash"}, {0}, 0},
    /* Vendors' own (partitions_opengnd_sku01.csv, partitions_mosaico.csv, partitions_wg1200_dualboot.csv): factory
     * NVS, NVS keys, assets. */
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, 0x1000, SIZE, SECTOR, "fctry"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, 0x5000, SIZE, SECTOR, "ft_state"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS_KEYS, 0x9000, SIZE, SECTOR, "nvs_keys"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, 0xEE0000, SIZE, SECTOR, "lang_pack"}, {0}, 0},
    /* One a table adds that nothing here knows: a board's own notes, say. */
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_FAT, 0xF00000, SIZE, SECTOR, "notes"}, {0}, 0},
    {{ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, 0x20000, SIZE, SECTOR, "ota_0"}, {0}, 0},
    {{ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_1, 0x420000, SIZE, SECTOR, "ota_1"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, 0x820000, SIZE, SECTOR, "prod_data"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x41, 0x821000, SIZE, SECTOR, "prod_bak"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_LITTLEFS, 0x830000, SIZE, SECTOR, "apps"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_LITTLEFS, 0xA30000, SIZE, SECTOR, "files"}, {0}, 0},
    {{ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x4D, 0xE30000, SIZE, SECTOR, "mg_queue"}, {0}, 0},
};
static size_t NPARTS;   /* the table's, counted at start */
static bool s_table_8mb;               /* partitions_muse_8mb.csv: no apps, files, mg_queue, crash dump or notes */
static bool s_table_fails;             /* listing the table fails (no memory for the iterator) */
static bool s_iter_fails;              /* listing NVS fails */
static const char *s_fail_label;       /* erasing this partition's second sector fails */
static bool s_fail_stuck;              /* ... reports success but leaves the bytes */
static bool s_task_fails;              /* xTaskCreate fails: a power cut before the erase, for the test */
static const char *s_lookup_fails;     /* looking this partition up fails (no memory for the iterator) */
static bool s_nvs_fails;               /* NVS writes fail */
static bool s_erase_fails;             /* NVS erases fail */
static bool s_files_mounted;           /* the avatar has "files" mounted */
static const char *s_unreadable;       /* reading this NVS key fails (it's there, but can't be read) */
static bool s_listening, s_photo_notes; /* the wake word's microphone and photo notes' camera, live */
static bool s_voice_notes;              /* recording voice notes to send later, live */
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
    return !strcmp(label, "apps") || !strcmp(label, "files") || !strcmp(label, "mg_queue") || !strcmp(label, "crash") ||
           !strcmp(label, "notes");
}

static bool listed(size_t i) {
    return !(s_table_8mb && owner_part(s_parts[i].p.label));
}

/* The table, listed: an iterator is the index of the next partition it gives. */
struct esp_partition_iterator_opaque_ {
    size_t at;
    esp_partition_type_t type;
};
static esp_partition_iterator_t seek(esp_partition_iterator_t it) {
    while (it->at < NPARTS && (!listed(it->at) || s_parts[it->at].p.type != it->type)) it->at++;
    if (it->at < NPARTS) return it;
    free(it);
    return NULL;
}
esp_err_t esp_partition_find_err(esp_partition_type_t type, esp_partition_subtype_t subtype, const char *label,
                                 esp_partition_iterator_t *out) {
    assert(subtype == ESP_PARTITION_SUBTYPE_ANY && !label);   /* every data partition */
    *out = NULL;
    if (s_table_fails) return ESP_ERR_NO_MEM;
    esp_partition_iterator_t it = calloc(1, sizeof(*it));
    assert(it);
    it->type = type;
    *out = seek(it);
    return *out ? ESP_OK : ESP_ERR_NOT_FOUND;
}
esp_partition_iterator_t esp_partition_next(esp_partition_iterator_t it) {
    it->at++;
    return seek(it);
}
const esp_partition_t *esp_partition_get(esp_partition_iterator_t it) { return &s_parts[it->at].p; }
void esp_partition_iterator_release(esp_partition_iterator_t it) { free(it); }

esp_err_t esp_partition_find_first_err(esp_partition_type_t type, esp_partition_subtype_t subtype, const char *label,
                                       const esp_partition_t **partition) {
    *partition = NULL;
    if (s_lookup_fails && label && !strcmp(s_lookup_fails, label)) return ESP_ERR_NO_MEM;
    for (size_t i = 0; i < NPARTS; i++) {
        const esp_partition_t *p = &s_parts[i].p;
        if (!listed(i)) continue;
        if (p->type == type && p->subtype == subtype && (!label || !strcmp(p->label, label))) {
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
#define NVS_SLOTS 48
static struct entry {
    char ns[16], key[16];
    nvs_type_t type;
    uint8_t value[WG1200_CARD_PROMPT_MAX + 1];
    size_t len;
    bool used;
} s_nvs[NVS_SLOTS];
static size_t s_room = NVS_SLOTS;
static unsigned s_nvs_gen;   /* bumped by each erase: the iterators listed before it are spent */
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
    if (s_unreadable && !strcmp(s_unreadable, key)) return ESP_FAIL;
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
    s_nvs_gen++;
    return ESP_OK;
}

/* The Muse's partition listed: an iterator is the index of the next entry it gives. Erasing an entry moves the
 * rest, as NVS does: an iterator is only good until then (owner_data.c lists, then erases). */
struct nvs_opaque_iterator_t {
    size_t at;
    unsigned gen;
};
static nvs_iterator_t nvs_seek(nvs_iterator_t it) {
    while (it->at < NVS_SLOTS && !s_nvs[it->at].used) it->at++;
    if (it->at < NVS_SLOTS) return it;
    free(it);
    return NULL;
}
esp_err_t nvs_entry_find(const char *part, const char *ns, nvs_type_t type, nvs_iterator_t *out) {
    assert(!strcmp(part, MUSE_NVS) && !ns && type == NVS_TYPE_ANY);   /* the Muse's own partition, all of it */
    *out = NULL;
    if (s_iter_fails) return ESP_FAIL;
    nvs_iterator_t it = calloc(1, sizeof(*it));
    assert(it);
    it->gen = s_nvs_gen;
    *out = nvs_seek(it);
    return *out ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_entry_next(nvs_iterator_t *it) {
    assert((*it)->gen == s_nvs_gen);
    (*it)->at++;
    *it = nvs_seek(*it);
    return *it ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_entry_info(const nvs_iterator_t it, nvs_entry_info_t *out) {
    assert(it->gen == s_nvs_gen);
    const struct entry *e = &s_nvs[it->at];
    snprintf(out->namespace_name, sizeof(out->namespace_name), "%s", e->ns);
    snprintf(out->key, sizeof(out->key), "%s", e->key);
    out->type = e->type;
    return ESP_OK;
}
void nvs_release_iterator(nvs_iterator_t it) { free(it); }

/* Link's store keeps these (config_store.c): an owner change's sweep of it leaves them to it. */
bool config_store_owns(const char *key) {
    static const char *const own[] = {"access_token", "setup_complete", "ssid", "password", "node_id", "dev_key"};
    for (size_t i = 0; i < sizeof(own) / sizeof(own[0]); i++) {
        if (!strcmp(own[i], key)) return true;
    }
    return false;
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

#if CONFIG_MUSE_WASM_APPS
/* The apps' store as it is (muse_apps_store.c: its mark, the mark's reader and its forget_all, copied into
 * apps_store_marks.inc by tests/test_owner_data.py), on this NVS. Its task's wipe, which clears the mark once the apps
 * and files are gone, isn't run here. */
typedef enum { ST_FORGET = 1 } st_kind_t;
typedef struct {
    st_kind_t kind;
} st_req_t;
static void *s_q;
static int xQueueSend(void *q, const void *r, int t) { (void)q; (void)r; (void)t; return pdPASS; }
static const char *TAG = "muse_apps_store";
static atomic_uint s_epoch;
static atomic_bool s_forget, s_unwiped;
#include "apps_store_marks.inc"
bool muse_apps_forget_all(bool *no_room) {
    s_apps_forgets++;
    return muse_apps_store_forget_all(no_room);
}
#endif
/* app.c's passcode_forget() as it is (app_passcode_forget.inc, copied by tests/test_owner_data.py): what every owner
 * change runs once the pairing's erase is verified. Its other parts are faked here. */
static atomic_uint s_setup_gen;
static unsigned s_face_forgets;
static inline bool mg_face_forget(const char *why) { (void)why; s_face_forgets++; return true; }
static inline bool config_erase_key(const char *key) { (void)key; return true; }
static inline void muse_passcode_forget(const char *why) { (void)why; }   /* the live lock (Muse UI builds) */
static bool s_set_up;                  /* the gadget is set up (a setup's commit): its new phone keeps its bond */
static bool s_set_up_unreadable;       /* the setup marker can't be read: counted as set up */
static inline bool config_setup_complete(void) { return s_set_up; }
static inline bool config_setup_complete_or_unreadable(void) { return s_set_up || s_set_up_unreadable; }
#include "app_passcode_forget.inc"
void muse_wakeword_set_enabled(bool on) { s_listening = on; }
void muse_settings_set_photo_notes(bool on) { s_photo_notes = on; }
void muse_settings_set_voice_notes(bool on) { s_voice_notes = on; }
bool mg_glue_queue_forget(const char *why) { assert(why); s_queue_forgets++; return true; }
/* The restart's steps (muse_restart.c): the last one set, run by the test as a restart would. */
static void (*s_pre)(void);
void muse_restart_set_pre(void (*fn)(void)) { s_pre = fn; }
bool muse_avatar_files_mounted(void) { return s_files_mounted; }
void wg1200_weather_forget_owner(void) { s_weather_forgets++; }

/* ---- the previous owner's flash ---- */

static uint8_t s_before[MAXPARTS][SIZE];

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
    s_fail_stuck = s_task_fails = s_table_8mb = s_nvs_fails = s_erase_fails = s_table_fails = s_iter_fails = false;
    s_files_mounted = false;
    s_unreadable = NULL;
    s_listening = s_photo_notes = s_set_up = false;
    s_tasks = s_apps_forgets = s_queue_forgets = s_weather_forgets = s_face_forgets = 0;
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

/* Nothing an owner change may not touch: the app slots, otadata, NVS (the Muse's own goes entry by entry), PHY, the
 * product parameters and vendors' partitions. */
static void others_kept(void) {
    static const char *const others[] = {MUSE_NVS,  "otadata",  "phy_init", "ota_0",    "ota_1",   "prod_data",
                                         "prod_bak", "fctry",    "ft_state", "nvs_keys", "lang_pack"};
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
        assert(kept(others[i]) && part(others[i])->erases == 0);
    }
}

static bool apps_marked(void) {
    struct entry *e = find(STORE_NS, STORE_KEY);
    return e && e->type == NVS_TYPE_U8 && e->value[0];
}

/* A raw partition's mark, as owner_data.c names it: the label's start and a hash of all of it. */
static const char *rk(const char *label) {
    static char keys[4][16];
    static int next;
    char *k = keys[next++ % 4];
    uint16_t h = 0x811C;
    for (const char *c = label; *c; c++) h = (uint16_t)((h ^ (uint8_t)*c) * 0x0193);
    snprintf(k, 16, "p:%.9s%04x", label, h);
    return k;
}

static bool core_marked(void) {
    struct entry *e = find(MARK_NS, rk("crash"));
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

static void put_u8(const char *ns, const char *key, uint8_t value) {
    nvs_handle_t h;
    assert(nvs_open(ns, NVS_READWRITE, &h) == ESP_OK && nvs_set_u8(h, key, value) == ESP_OK);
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
    /* Their opt-ins: Developer mode, the always-on wake word and photo notes (which a later image would take as the
     * next owner's), their clock offset and the HID keymap their phone set. */
    put_u8(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_DEVELOPER, 1);
    put_u8(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_WAKEWORD, 1);
    put_u8(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PHOTO_NOTES, 1);
    put_u8(MUSE_CLOCK_NS, MUSE_CLOCK_KEY_OFFSET, 60);
    static const uint8_t keymap[8] = {2};
    assert(nvs_open(HID_NS, NVS_READWRITE, &h) == ESP_OK && nvs_set_blob(h, HID_KEY, keymap, sizeof(keymap)) == ESP_OK);
}

static bool opt_ins(void) {
    return find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_DEVELOPER) || find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_WAKEWORD) ||
           find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PHOTO_NOTES) || find(MUSE_CLOCK_NS, MUSE_CLOCK_KEY_OFFSET) ||
           find(HID_NS, HID_KEY);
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
#if (CONFIG_MUSE_AVATAR_SYNC || CONFIG_MUSE_PIXEL_AVATAR) && !CONFIG_MUSE_WASM_APPS
#define FILES_LIVE 1   /* the avatar or its pixel pack mounts files: closed to it at once, erased once it can't be reading them */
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
    assert(owner_data_forget("BLE unpair", true));
    assert(s_apps_forgets == (APPS_RAW ? 0 : 1));
    expect_wiped("apps", APPS_RAW);
    expect_wiped("files", APPS_RAW);
    expect_wiped("mg_queue", QUEUE_RAW);
    expect_wiped("crash", true);   /* whatever the last owner's tasks held when it panicked */
    expect_wiped("notes", true);   /* and one a table adds: wiped without being listed */
    assert(s_queue_forgets == (QUEUE_RAW ? 0 : 1));
    others_kept();
    assert(apps_marked() == !APPS_RAW);   /* gone with them, or the apps' store's, cleared by its own wipe */
    assert(!core_marked() && !find(MARK_NS, rk("notes")));
    assert(queue_marked() == (QUEUE_RAW ? 0 : SIZE));
    /* A restart before a new owner: nothing the last owner's settings left in RAM stays. */
    assert(owner_data_restart_owed());
#if FILES_LIVE
    assert(owner_data_files_busy());
#endif
    printf("a reset wipes apps=%d files=%d mg_queue=%d, nothing else\n", blank("apps"), blank("files"),
           blank("mg_queue"));
}

/* Every NVS entry goes on every build, whatever wrote it, one in a namespace nothing here knows included, but the
 * keep list: a boot after the reset has no station fix to send, the prompt is the default and no hand-set token wins
 * over the next owner's pairing. The unit's calibration and firmware state, its maker's SDK token and the Wi-Fi an
 * unpair keeps stay; the late ones (the lock, the face, Link's store) wait for the pairing's erase, and the bonds for
 * ble_server.c. */
static const struct {
    const char *ns, *key;
} k_unit[] = {
    {"phy", "cal_data"},   {"muse_boot", "safe_elf"}, {"mg_smp", "rb"},          {"link_time", "floor"},
    {"muse_spk", "dsp"},   {"epd154g", "turns"},      {WG1200_NS, "region"},     {"homehub", "sdk_token"},
    {"homehub", "ota_verify"},
}, k_unknown[] = {
    {"a_new_board", "pref"},   /* a namespace added later */
    {MUSE_SETTINGS_NS, "theme_v9"}, {MUSE_SETTINGS_NS, "volume"}, {"mg", "settings"}, {"muse_battery", "run"},
    {MUSE_CLOCK_NS, "flags"}, {"mg", "hid_shown"}, {MUSE_SETTINGS_NS, "voice_notes"},   /* whatever the image */
}, k_late_only[] = {
    {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASSCODE_SET}, {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASSCODE},
    {"mg_face", "rec"}, {"mg_face", "a_new_key"}, {"homehub", "voice_volume"}, {"homehub", "pixel_style"},
};
#define N(a) (sizeof(a) / sizeof((a)[0]))

static void all_present(void) {
    for (size_t i = 0; i < N(k_unit); i++) assert(find(k_unit[i].ns, k_unit[i].key));
    assert(find("nimble_bond", "peer_sec_1") && find("homehub", "access_token") && find("homehub", "ssid"));
}

static void every_setting_goes_but_the_keep_list(void) {
    owned();
    records();
    for (size_t i = 0; i < N(k_unit); i++) put_u8(k_unit[i].ns, k_unit[i].key, 1);
    for (size_t i = 0; i < N(k_unknown); i++) put_u8(k_unknown[i].ns, k_unknown[i].key, 1);
    for (size_t i = 0; i < N(k_late_only); i++) put_u8(k_late_only[i].ns, k_late_only[i].key, 1);
    put_u8("nimble_bond", "peer_sec_1", 1);
    put_str("homehub", "access_token", "tok");   /* the pairing: config_store.c's, erased in its own order */
    put_str("homehub", "ssid", "home");
    assert(custom_prompt() && station_fix() && hand_set_muse() && opt_ins());
    assert(owner_data_forget("server unpair", true));
    assert(!custom_prompt() && !station_fix() && !hand_set_muse() && !opt_ins() && !find(WG1200_NS, WG1200_KEY_DAILY));
    for (size_t i = 0; i < N(k_unknown); i++) assert(!find(k_unknown[i].ns, k_unknown[i].key));
    for (size_t i = 0; i < N(k_late_only); i++) assert(find(k_late_only[i].ns, k_late_only[i].key));
    all_present();
    assert(owner_data_late_owed());
#if CONFIG_MUSE_BOARD_WXM_WG1200
    assert(s_weather_forgets == 1);   /* and the weather task's own copies */
#endif
    /* Once the pairing's erase is verified: the lock, the face and what the owner left in Link's store. */
    assert(owner_data_forget_late(false));
    for (size_t i = 0; i < N(k_late_only); i++) assert(!find(k_late_only[i].ns, k_late_only[i].key));
    all_present();
    assert(!owner_data_late_owed());
    printf("every setting goes but the keep list: a new namespace's, the lock and face once the pairing has\n");
}

/* An erase that fails keeps the late part owed: a boot finishes it. A mark it can't read is one owed. */
static void the_late_part_stays_owed_until_done(void) {
    owned();
    /* Every setup's commit runs it: with nothing owed it writes nothing, not even its mark's namespace. */
    assert(owner_data_forget_late(false) && used() == 0);
    put_u8("mg_face", "rec", 1);
    assert(owner_data_forget("BLE unpair", true) && owner_data_late_owed());
    s_erase_fails = true;
    assert(!owner_data_forget_late(false) && owner_data_late_owed() && find("mg_face", "rec"));
    s_erase_fails = false;
    s_unreadable = "late";
    assert(owner_data_late_owed());
    s_unreadable = NULL;
    assert(owner_data_forget_late(false) && !owner_data_late_owed() && !find("mg_face", "rec"));
    printf("the late part stays owed until it's done\n");
}

/* The bonds go with a late part that has no phone to keep (the gadget isn't set up): its mark stays until they have.
 * A setup's commit keeps them (its new phone's), and the early part never touches them (ble_server.c's). */
static void the_bonds_go_with_a_late_part_with_no_phone(void) {
    owned();
    put_u8("nimble_bond", "peer_sec_1", 1);
    assert(owner_data_forget("BLE unpair", true) && find("nimble_bond", "peer_sec_1"));
    assert(owner_data_forget_late(false) && find("nimble_bond", "peer_sec_1"));
    assert(owner_data_forget("BLE unpair", true));
    s_erase_fails = true;
    assert(!owner_data_forget_late(true) && owner_data_late_owed() && find("nimble_bond", "peer_sec_1"));
    s_erase_fails = false;
    assert(owner_data_forget_late(true) && !owner_data_late_owed() && !find("nimble_bond", "peer_sec_1"));
    /* app.c's passcode_forget() tells them apart by whether the gadget is set up. */
    put_u8("nimble_bond", "peer_sec_2", 1);
    s_set_up = true;
    assert(passcode_forget("Link setup") && find("nimble_bond", "peer_sec_2"));
    s_set_up = false;
    s_set_up_unreadable = true;   /* a marker it can't read: the phone that may have just set it up keeps its bond */
    assert(passcode_forget("Link setup") && find("nimble_bond", "peer_sec_2"));
    s_set_up_unreadable = false;
    assert(passcode_forget("setup reset") && !find("nimble_bond", "peer_sec_2"));
    printf("the bonds go with a late part that has no phone to keep\n");
}

/* What a component writes back between the owner change and its restart (a setting saved whole from RAM) goes at
 * the restart, before the RAM does, in the forget's scope. */
static void the_restart_erases_what_was_written_back(void) {
    owned();
    s_pre = NULL;
    put_u8(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_SSID, 1);
    assert(owner_data_forget("factory reset", true));
    owner_data_sweep_at_restart();
    assert(s_pre);
    put_u8("mg", "settings", 7);                                 /* saved from what mg_ble held in RAM */
    put_u8(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_SSID, 1);           /* and Muse's Wi-Fi copy, which this reset forgot */
    put_u8("phy", "cal_data", 1);
    s_pre();
    assert(!find("mg", "settings") && !find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_SSID) && find("phy", "cal_data"));
    /* Once the late part ran this boot, the restart takes what came back there too, but never the bonds. */
    put_u8(MUSE_LINK_NS, "voice_volume", 3);
    s_pre();
    assert(find(MUSE_LINK_NS, "voice_volume"));
    assert(owner_data_forget_late(true));
    put_u8(MUSE_LINK_NS, "voice_volume", 3);                       /* a dial save still pending at the late part */
    put_u8("nimble_bond", "peer_sec_1", 1);                        /* a new owner's phone */
    s_pre();
    assert(!find(MUSE_LINK_NS, "voice_volume") && find("nimble_bond", "peer_sec_1"));
    printf("the restart erases what was written back\n");
}

/* A re-setup's sweep of what was written back goes before the new owner's answer: what that owner's phone writes once
 * it has auth_ok (its clock, say) outlives the restart. A boot that finishes an owner change a power cut stopped
 * takes what was written back before the cut. */
static void the_new_owners_writes_outlive_the_restart(void) {
    owned();
    s_pre = NULL;
    assert(owner_data_forget("Link setup", false));
    put_u8("mg", "settings", 7);                 /* written back from the last owner's RAM */
    assert(owner_data_sweep_before_answer());
    assert(!find("mg", "settings"));
    owner_data_sweep_at_restart();
    put_u8("muse_clock", "offset", 9);           /* the new owner's phone, after auth_ok */
    if (s_pre) s_pre();
    assert(find("muse_clock", "offset"));
    /* That sweep failing (NVS won't erase): the restart sweeps after all, so nothing of the last owner's stays. */
    owned();
    s_pre = NULL;
    assert(owner_data_forget("Link setup", false));
    put_u8("mg", "settings", 7);
    s_erase_fails = true;
    assert(!owner_data_sweep_before_answer());   /* not all erased: no answer goes (app.c) */
    s_erase_fails = false;
    owner_data_sweep_at_restart();
    assert(s_pre && find("mg", "settings"));
    s_pre();
    assert(!find("mg", "settings"));
    /* A power cut after an unpair's forget, before its restart: the boot's finish takes what came back. */
    owned();
    assert(owner_data_forget("BLE unpair", false));
    put_u8("mg", "settings", 7);
    put_u8("phy", "cal_data", 1);                /* the unit's: kept */
    put_str(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_SSID, "home");   /* a network written back: an unpair takes it */
    assert(owner_data_sweep_early() && !find("mg", "settings") && find("phy", "cal_data"));
    assert(!find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_SSID));
    printf("the new owner's writes outlive the restart\n");
}

/* NVS that can't be listed, or a table that can't be read, stops the reset: nothing tells what's the owner's. */
static void what_cant_be_read_stops_the_reset(void) {
    owned();
    records();
    s_iter_fails = true;
    assert(!owner_data_forget("BLE unpair", true) && !owner_data_short_of_room());
    s_iter_fails = false;
    owned();
    s_table_fails = true;
    assert(!owner_data_forget("BLE unpair", true) && !owner_data_short_of_room());
    s_table_fails = false;
    printf("NVS or a table that can't be read stops the reset\n");
}

/* One NVS won't erase stops the reset, as an unrecorded mark does. */
static void a_record_that_stays_stops_the_reset(void) {
    owned();
    records();
    s_erase_fails = true;
    assert(!owner_data_forget("BLE unpair", true) && !owner_data_short_of_room());
    s_erase_fails = false;
    printf("a record that stays stops the reset\n");
}

/* An NVS too full for one more entry still takes the wipe's marks: the records go first and make the room. */
static void a_full_nvs_still_records_the_wipe(void) {
    owned();
    records();
    s_room = used();
    assert(owner_data_forget("BLE unpair", true));
    assert(!custom_prompt() && !station_fix() && !hand_set_muse());
    expect_wiped("apps", APPS_RAW);
    expect_wiped("mg_queue", QUEUE_RAW);
    assert(queue_marked() == (QUEUE_RAW ? 0 : SIZE));
    /* With nothing of the owner's to erase it can't, and says it's NVS that is full: the caller makes room. */
    owned();
    s_room = used();
    assert(!owner_data_forget("BLE unpair", true) && owner_data_short_of_room());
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
    assert(!owner_data_forget("BLE unpair", true) && owner_data_short_of_room());
    s_room = NVS_SLOTS;   /* the pairing's entries gone */
    assert(owner_data_forget("BLE unpair", true) && !owner_data_short_of_room());
    printf("an apps store out of room asks for it\n");
}

/* The apps' store's own mark, unrecorded, stops the reset too; its wipe still starts. */
static void an_unrecorded_apps_mark_stops_the_reset(void) {
    owned();
    s_nvs_fails = true;
    assert(!owner_data_forget("BLE unpair", true) && !owner_data_short_of_room());
    assert(s_apps_forgets == 1);
    s_nvs_fails = false;
    printf("an unrecorded apps mark stops the reset\n");
}
#endif

#if FILES_LIVE
/* Files the avatar has mounted are closed to it at once and can't be erased under it: they stay marked for the
 * next boot, and a restart is owed before a new owner. */
static void mounted_files_close_at_once(void) {
    owned();
    s_files_mounted = true;
    assert(owner_data_forget("BLE unpair", true));
    assert(owner_data_files_busy() && owner_data_restart_owed());
    assert(kept("files") && part("files")->erases == 0 && blank("apps") && apps_marked());
    /* The second forget once the old session is gone (finish_setup_reset): still nothing under the mount. */
    assert(owner_data_forget("unpaired", true));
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

/* A boot erases only the raw partitions whose marks are owed: one it can't list never takes an unmarked one. */
static void a_boot_wipes_only_what_is_marked(void) {
    owned();
    nvs_handle_t h;
    assert(nvs_open(MARK_NS, NVS_READWRITE, &h) == ESP_OK && nvs_set_u8(h, rk("crash"), 1) == ESP_OK);
    owner_data_resume();
    expect_wiped("crash", true);
    assert(kept("notes"));
    owned();
    s_table_fails = true;   /* the table can't be listed at boot: nothing marked, so nothing goes */
    owner_data_resume();
    s_table_fails = false;
    assert(kept("crash") && kept("notes"));
    /* A crash dump's wipe that firmware before the keep list left marked under its own name is finished too. */
    owned();
    assert(nvs_open(MARK_NS, NVS_READWRITE, &h) == ESP_OK && nvs_set_u8(h, "coredump", 1) == ESP_OK);
    owner_data_resume();
    expect_wiped("crash", true);
    assert(kept("notes") && !find(MARK_NS, "coredump"));
    /* Two labels alike in their first characters never share a mark. */
    char a[16];
    snprintf(a, sizeof(a), "%s", rk("measurements_a"));
    assert(strcmp(a, rk("measurements_b")) != 0);
    printf("a boot wipes only what is marked\n");
}

#if APPS_RAW || QUEUE_RAW
static void a_failed_erase_keeps_its_mark_for_the_next_boot(bool stuck) {
    owned();
    const char *label = APPS_RAW ? "apps" : "mg_queue";
    s_fail_label = label;
    s_fail_stuck = stuck;   /* the erase says it worked: only reading it back tells */
    owner_data_forget("factory reset", true);
    assert(!blank(label));
    assert(APPS_RAW ? apps_marked() : queue_marked() != 0);
    others_kept();
    s_fail_label = NULL;
    owner_data_resume();
    assert(blank(label) && apps_marked() == !APPS_RAW && queue_marked() == (QUEUE_RAW ? 0 : SIZE));
#if APPS_RAW
    assert(blank("files"));
#endif
    others_kept();
    printf("a failed erase (%s) is finished at the next boot\n", stuck ? "unchanged bytes" : "an error");
}

static void a_power_cut_before_the_erase_is_finished_at_boot(void) {
    owned();
    s_task_fails = true;
    owner_data_forget("server unpair", true);
    assert(kept("apps") && kept("files") && kept("mg_queue"));
    /* What the next image reads, whichever it is: the apps' store's and the offline queue's marks. */
    assert(apps_marked());   /* the raw wipe's, or the apps' store's own */
    assert(queue_marked() == SIZE);
    assert(kept("crash") && core_marked());
    s_task_fails = false;
    owner_data_resume();
    expect_wiped("apps", APPS_RAW);
    expect_wiped("files", APPS_RAW);
    expect_wiped("mg_queue", QUEUE_RAW);
    expect_wiped("crash", true);
    assert(!core_marked());
    /* With BLE audio the queue resumes its own wipe when it mounts: its mark stays for it. */
    assert(apps_marked() == !APPS_RAW && queue_marked() == (QUEUE_RAW ? 0 : SIZE));
    others_kept();
    printf("a wipe a power cut stopped is finished at boot\n");
}

/* An unpair while a wipe runs adds to it: one task, a second pass. */
static unsigned s_again;
static void unpair_again(const char *label) {
    if (!s_again++) {
        (void)label;
        owner_data_forget("server unpair", true);
    }
}

static void an_unpair_during_a_wipe_joins_it(void) {
    owned();
    s_again = 0;
    s_on_erase = unpair_again;
    owner_data_forget("BLE unpair", true);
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
    assert(owner_data_forget("BLE unpair", true));
    owner_data_resume();
    assert(s_tasks == 0 && apps_marked() == !APPS_RAW && !queue_marked() && s_queue_forgets == 0);
    for (size_t i = 0; i < NPARTS; i++) assert(s_parts[i].erases == 0);
    printf("an 8 MB table: nothing to wipe\n");
}

/* A partition whose lookup fails is never taken for one the table doesn't have. */
static void a_failed_lookup_is_not_an_absent_partition(void) {
    owned();
    s_lookup_fails = APPS_RAW ? "apps" : "mg_queue";
    assert(owner_data_forget("BLE unpair", true));
    assert(APPS_RAW ? kept("apps") && apps_marked() : queue_marked() == UINT32_MAX);
    others_kept();
    s_lookup_fails = NULL;
    owner_data_resume();
    expect_wiped("apps", APPS_RAW);
    expect_wiped("mg_queue", QUEUE_RAW);
    assert(apps_marked() == !APPS_RAW);
    others_kept();
    printf("a failed lookup keeps the mark until a boot can wipe\n");
}

/* A mark NVS can't hold: the caller hears it (a reset doesn't go ahead), and the wipe still runs. */
static void an_unrecorded_wipe_says_so(void) {
    owned();
    s_nvs_fails = true;
    assert(!owner_data_forget("BLE unpair", true) && !owner_data_short_of_room());   /* broken, not full */
    s_nvs_fails = false;
    expect_wiped("apps", APPS_RAW);
    expect_wiped("files", APPS_RAW);
    expect_wiped("crash", true);
    others_kept();
    printf("an unrecorded wipe is reported\n");
}

/* A mark that's there but can't be read is a wipe owed: a boot never shows the last owner's things, or keeps their
 * crash dump, for a read that failed. Only NVS saying there's none is none. */
static void an_unreadable_mark_is_a_wipe_owed(void) {
    char crash[16], notes[16];
    snprintf(crash, sizeof(crash), "%s", rk("crash"));
    snprintf(notes, sizeof(notes), "%s", rk("notes"));
    const struct {
        const char *ns, *key, *label;
        bool raw;
    } marks[] = {
        {MARK_NS, crash, "crash", true},
        {MARK_NS, notes, "notes", true},
        {STORE_NS, STORE_KEY, "apps", APPS_RAW},    /* else the apps' store reads it (below) */
        {QUEUE_NS, QUEUE_KEY, "mg_queue", QUEUE_RAW},   /* else the offline queue reads it */
    };
    for (size_t i = 0; i < sizeof(marks) / sizeof(marks[0]); i++) {
        if (!marks[i].raw) continue;
        owned();
        put_u8(marks[i].ns, marks[i].key, 0);   /* there, but reading it fails */
        s_unreadable = marks[i].key;
        owner_data_resume();
        s_unreadable = NULL;
        assert(blank(marks[i].label));
        others_kept();
    }
    printf("an unreadable mark is a wipe owed\n");
}

/* The passcode lock stays through the wipe that goes before the pairing's erase (a reset that then fails keeps it),
 * and goes, read back, once that erase is verified: whichever image wrote it. */
static void the_lock_goes_only_after_the_pairing(void) {
    owned();
    static const uint8_t lock[40] = {1};
    nvs_handle_t h;
    assert(nvs_open(MUSE_SETTINGS_NS, NVS_READWRITE, &h) == ESP_OK &&
           nvs_set_blob(h, MUSE_SETTINGS_KEY_PASSCODE, lock, sizeof(lock)) == ESP_OK &&
           nvs_set_u8(h, MUSE_SETTINGS_KEY_PASSCODE_SET, 1) == ESP_OK);
    assert(owner_data_forget("BLE unpair", true) && find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASSCODE));
    s_erase_fails = true;   /* one that won't erase says so */
    assert(!owner_data_forget_late(false) && find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASSCODE));
    s_erase_fails = false;
    /* The marker goes with it: left alone it would boot the next owner locked (muse_passcode_esp.c). */
    assert(owner_data_forget_late(false) && !find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASSCODE) &&
           !find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASSCODE_SET));
    printf("the passcode goes once the pairing has\n");
}

/* app.c's own erase at those moments (passcode_forget()) takes the record too, on an image without the Muse UI that
 * set it: a later UI image would lock the next owner out with it. */
static void an_owner_change_erases_the_passcode(void) {
    owned();
    static const uint8_t lock[40] = {1};
    nvs_handle_t h;
    assert(nvs_open(MUSE_SETTINGS_NS, NVS_READWRITE, &h) == ESP_OK &&
           nvs_set_blob(h, MUSE_SETTINGS_KEY_PASSCODE, lock, sizeof(lock)) == ESP_OK);
    assert(passcode_forget("setup reset") && s_face_forgets == 1);
    assert(!find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASSCODE));
    printf("an owner change erases the passcode\n");
}

/* The Wi-Fi driver's and Muse's own copies of the network go with every unpair and reset; a setup's owner change
 * keeps them (the network it brings). */
static void wifi_goes_with_every_unpair(void) {
    owned();
    put_str(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_SSID, "home");
    put_str(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASS, "secret");
    put_u8("nvs.net80211", "sta.ssid", 1);
    assert(owner_data_forget("Link setup", false));
    assert(find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_SSID) && find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASS));
    assert(find("nvs.net80211", "sta.ssid"));
    assert(owner_data_forget("BLE unpair", true));
    assert(!find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_SSID) && !find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASS));
    assert(!find("nvs.net80211", "sta.ssid"));
    printf("Wi-Fi goes with every unpair\n");
}

/* A boot finishing an unpair a power cut stopped erases the Wi-Fi driver's and Muse's copies alone, before the record
 * goes: nothing else of the owner's (the rest has its own marks) and nothing the unit keeps. */
static void a_boot_forgets_the_wifi_copies_alone(void) {
    owned();
    put_str(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_SSID, "home");
    put_str(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASS, "secret");
    put_u8("nvs.net80211", "sta.ssid", 1);
    put_u8("mg", "settings", 7);
    put_u8("phy", "cal_data", 1);
    assert(owner_data_forget_wifi_copies());
    assert(!find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_SSID) && !find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASS));
    assert(!find("nvs.net80211", "sta.ssid"));
    assert(find("mg", "settings") && find("phy", "cal_data"));
    printf("a boot forgets the Wi-Fi copies alone\n");
}

#if CONFIG_MUSE_WAKEWORD_ENABLE && CONFIG_MUSE_PHOTO_NOTES
/* The always-on wake word stops listening, photo notes stop taking photos and voice notes stop recording at the
 * owner change itself, not at the restart. */
static void the_mic_and_camera_stop_at_once(void) {
    owned();
    s_listening = s_photo_notes = s_voice_notes = true;
    assert(owner_data_forget("BLE unpair", true));
    assert(!s_listening && !s_photo_notes && !s_voice_notes);
    printf("the microphone and camera stop at once\n");
}
#endif

/* A first setup's wipe (owner_data_forget_unowned()): what was set by hand on the unset gadget goes, the same
 * records and partitions, Wi-Fi kept; with no owner before it, it owes no restart, unless it closed the avatar's
 * files. An owner's does. */
static void a_first_setup_wipes_but_owes_no_restart(void) {
    owned();
    records();
    put_u8("a_new_board", "pref", 1);
    put_u8(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_SSID, 1);
    assert(hand_set_muse());
    assert(owner_data_forget_unowned("Link setup"));
    assert(!hand_set_muse() && !find("a_new_board", "pref") && find(MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_SSID));
    assert(owner_data_late_owed());
    assert(owner_data_restart_owed() == FILES_LIVE);
    assert(owner_data_forget("BLE unpair", true) && owner_data_restart_owed());
    printf("a first setup wipes but owes no restart\n");
}

#if CONFIG_MUSE_WASM_APPS
/* The apps' store reads its own mark the same way: one it can't read keeps the last owner's apps and files hidden. */
static void an_unreadable_store_mark_hides_the_apps(void) {
    owned();
    assert(!forget_marked());   /* never written */
    put_u8(STORE_NS, STORE_KEY, 1);
    s_unreadable = STORE_KEY;
    assert(forget_marked());
    s_unreadable = NULL;
    printf("an unreadable store mark hides the apps\n");
}
#endif

static void a_boot_without_a_mark_erases_nothing(void) {
    owned();
    owner_data_resume();
    assert(s_tasks == 0);
    for (size_t i = 0; i < NPARTS; i++) assert(kept(s_parts[i].p.label) && s_parts[i].erases == 0);
    printf("a boot with no wipe owed erases nothing\n");
}

/* "table LABEL:TYPE:SUBTYPE...": an unpair on that partition table instead (tests/test_owner_data.py runs every
 * table in the repository), printing each partition it erased. */
static int run_table(int argc, char **argv) {
    NPARTS = 0;
    for (int i = 2; i < argc; i++) {
        assert(NPARTS < MAXPARTS);
        unsigned type = 0, subtype = 0;
        char label[17] = {0};
        assert(sscanf(argv[i], "%16[^:]:%u:%u", label, &type, &subtype) == 3);
        struct part *q = &s_parts[NPARTS++];
        memset(q, 0, sizeof(*q));
        q->p.type = (esp_partition_type_t)type;
        q->p.subtype = (esp_partition_subtype_t)subtype;
        q->p.size = SIZE;
        q->p.erase_size = SECTOR;
        snprintf(q->p.label, sizeof(q->p.label), "%s", label);
    }
    owned();
    assert(owner_data_forget("table", false));
    for (size_t i = 0; i < NPARTS; i++) {
        if (s_parts[i].erases) printf("wiped %s\n", s_parts[i].p.label);
    }
    printf("ok\n");
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "table")) return run_table(argc, argv);
    while (NPARTS < MAXPARTS && s_parts[NPARTS].p.label[0]) NPARTS++;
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
    if (argc > 1 && !strcmp(argv[1], "first")) {   /* its own run: nothing forgotten before it this boot */
        a_first_setup_wipes_but_owes_no_restart();
        printf("ok\n");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "restart")) {   /* its own run: a forget arms the restart's sweep */
        the_restart_erases_what_was_written_back();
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
    every_setting_goes_but_the_keep_list();
    the_late_part_stays_owed_until_done();
    what_cant_be_read_stops_the_reset();
    the_bonds_go_with_a_late_part_with_no_phone();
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
    a_boot_wipes_only_what_is_marked();
    the_new_owners_writes_outlive_the_restart();
    a_table_without_them_has_nothing_to_wipe();
    an_unrecorded_wipe_says_so();
    a_boot_without_a_mark_erases_nothing();
    an_unreadable_mark_is_a_wipe_owed();
    the_lock_goes_only_after_the_pairing();
    an_owner_change_erases_the_passcode();
    wifi_goes_with_every_unpair();
    a_boot_forgets_the_wifi_copies_alone();
#if CONFIG_MUSE_WAKEWORD_ENABLE && CONFIG_MUSE_PHOTO_NOTES
    the_mic_and_camera_stop_at_once();
#endif
#if CONFIG_MUSE_WASM_APPS
    an_unreadable_store_mark_hides_the_apps();
#endif
    printf("ok\n");
    return 0;
}
