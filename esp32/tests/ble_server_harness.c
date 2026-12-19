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
 * main/ble_server.c, whole, on the host (test_ble_server.py). Every ESP-IDF,
 * FreeRTOS and NimBLE header it includes is empty here: this file supplies that
 * API, a radio that records what goes on the air and the wire, and a pairing
 * layer whose "encryption" is the identity, with each record's counter in clear.
 * A scenario (argv[1]) drives the real entry points: the GATT table's write
 * callback, the GAP events, host sync and the senders. One host executor, as on the device: ble_server.c's own host
 * task runs on a thread of its own (nimble_port_freertos_init), and only it runs the host's queue, in order: the NPL
 * events posted to it, and the GAP events, GATT writes and host sync the scenario hands it (h_host_call), never two
 * at once and never one inside another. The scenario's thread is the application's tasks: a worker started from one
 * of them runs inline; one the host starts runs on the scenario's thread once the host is idle (h_host_sync), as a
 * task of its own would, never on the host.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"

#define CONFIG_MUSE_GADGET_BLE_AUDIO 1   /* a Muse Gadget: SAFE's identity is only there (app.c) */

/* ---- ESP-IDF ---- */
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
const char *esp_err_to_name(esp_err_t err);
/* NVS: only ble_server_forget_bonds() opens it (NimBLE's bond namespace, never written here). */
typedef uint32_t nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;
#define ESP_ERR_NVS_NOT_FOUND 0x1102
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out);
esp_err_t nvs_erase_all(nvs_handle_t h);
esp_err_t nvs_commit(nvs_handle_t h);
void nvs_close(nvs_handle_t h);
void h_log(const char *tag, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define ESP_LOGE(tag, ...) h_log(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) h_log(tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) h_log(tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) h_log(tag, __VA_ARGS__)
#define RTC_NOINIT_ATTR
#define __NOINIT_ATTR
int64_t esp_timer_get_time(void);
typedef struct h_timer *esp_timer_handle_t;
typedef struct {
    void (*callback)(void *arg);
    void *arg;
    const char *name;
} esp_timer_create_args_t;
esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out);
esp_err_t esp_timer_start_once(esp_timer_handle_t timer, uint64_t timeout_us);
typedef struct { char version[32]; } esp_app_desc_t;
const esp_app_desc_t *esp_app_get_description(void);
typedef enum { ESP_BT_MODE_BLE = 1 } esp_bt_mode_t;
esp_err_t esp_bt_mem_release(esp_bt_mode_t mode);
void esp_restart(void);
void mbedtls_platform_zeroize(void *buf, size_t len);

/* ---- FreeRTOS ---- */
typedef int BaseType_t;
typedef unsigned UBaseType_t;
typedef uint32_t TickType_t;
typedef void (*TaskFunction_t)(void *arg);
typedef struct h_task *TaskHandle_t;
#define pdPASS 1
#define pdFAIL 0
#define pdTRUE 1
#define pdFALSE 0
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio,
                       TaskHandle_t *out);
void vTaskDelete(TaskHandle_t task);
void vTaskDelay(TickType_t ticks);
TickType_t xTaskGetTickCount(void);
typedef struct h_sem *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t ticks);
BaseType_t xSemaphoreGive(SemaphoreHandle_t sem);

/* ---- NimBLE ---- */
#define MYNEWT_VAL(name) MYNEWT_VAL_##name
#define MYNEWT_VAL_BLE_STORE_MAX_BONDS 4
#define BLE_HS_CONN_HANDLE_NONE 0xffff
#define BLE_HS_FOREVER INT32_MAX
#define BLE_HS_EINVAL 3
#define BLE_HS_ENOENT 5
#define BLE_HS_ENOTCONN 7
#define BLE_HS_ETIMEOUT 13
#define BLE_HS_ENOADDR 23
#define BLE_ERR_REM_USER_CONN_TERM 0x13
#define BLE_ATT_ERR_INSUFFICIENT_AUTHOR 0x08
#define BLE_ATT_ERR_UNLIKELY 0x0e
#define BLE_ATT_ERR_INSUFFICIENT_RES 0x11
#define BLE_ADDR_PUBLIC 0
#define BLE_ADDR_RANDOM 1
#define BLE_OWN_ADDR_PUBLIC 0
#define BLE_OWN_ADDR_RANDOM 1
#define BLE_UUID_TYPE_16 16
#define BLE_UUID_TYPE_128 128
typedef struct { uint8_t type; } ble_uuid_t;
typedef struct { ble_uuid_t u; uint16_t value; } ble_uuid16_t;
typedef struct { ble_uuid_t u; uint32_t value; } ble_uuid32_t;
typedef struct { ble_uuid_t u; uint8_t value[16]; } ble_uuid128_t;
#define BLE_UUID16_INIT(v) { .u = { .type = BLE_UUID_TYPE_16 }, .value = (v) }
#define BLE_UUID128_INIT(...) { .u = { .type = BLE_UUID_TYPE_128 }, .value = { __VA_ARGS__ } }
typedef struct { uint8_t type; uint8_t val[6]; } ble_addr_t;
static inline int ble_addr_cmp(const ble_addr_t *a, const ble_addr_t *b) {
    return a->type != b->type ? a->type - b->type : memcmp(a->val, b->val, sizeof(a->val));
}

struct os_mbuf { uint16_t len; uint8_t *data; };
#define OS_MBUF_PKTLEN(om) ((om)->len)
struct os_mbuf *ble_hs_mbuf_from_flat(const void *buf, uint16_t len);
int ble_hs_mbuf_to_flat(const struct os_mbuf *om, void *flat, uint16_t max_len, uint16_t *out_len);
int os_mbuf_append(struct os_mbuf *om, const void *data, uint16_t len);

#define BLE_GATT_ACCESS_OP_READ_CHR 0
#define BLE_GATT_ACCESS_OP_WRITE_CHR 1
#define BLE_GATT_CHR_F_READ 0x02
#define BLE_GATT_CHR_F_WRITE_NO_RSP 0x04
#define BLE_GATT_CHR_F_WRITE 0x08
#define BLE_GATT_CHR_F_NOTIFY 0x10
#define BLE_GATT_SVC_TYPE_PRIMARY 1
struct ble_gatt_access_ctxt { uint8_t op; struct os_mbuf *om; };
typedef int ble_gatt_access_fn(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt,
                               void *arg);
struct ble_gatt_chr_def {
    const ble_uuid_t *uuid;
    ble_gatt_access_fn *access_cb;
    void *arg;
    uint16_t flags;
    uint16_t *val_handle;
};
struct ble_gatt_svc_def {
    uint8_t type;
    const ble_uuid_t *uuid;
    const struct ble_gatt_chr_def *characteristics;
};
int ble_gatts_count_cfg(const struct ble_gatt_svc_def *defs);
int ble_gatts_add_svcs(const struct ble_gatt_svc_def *defs);
int ble_gatts_notify_custom(uint16_t conn, uint16_t handle, struct os_mbuf *om);

#define BLE_GAP_EVENT_CONNECT 0
#define BLE_GAP_EVENT_DISCONNECT 1
#define BLE_GAP_EVENT_ADV_COMPLETE 9
#define BLE_GAP_EVENT_SUBSCRIBE 14
#define BLE_GAP_EVENT_MTU 15
#define BLE_GAP_CONN_MODE_UND 2
#define BLE_GAP_DISC_MODE_GEN 2
#define BLE_HCI_ADV_FILT_NONE 0
#define BLE_HCI_ADV_FILT_CONN 2
#define BLE_GAP_ADV_ITVL_MS(t) ((t) * 1000 / 625)
#define BLE_HS_ADV_F_DISC_GEN 0x02
#define BLE_HS_ADV_F_BREDR_UNSUP 0x04
struct ble_gap_event {
    uint8_t type;
    union {
        struct { int status; uint16_t conn_handle; } connect;
        struct { int reason; struct { uint16_t conn_handle; } conn; } disconnect;
        struct { int reason; } adv_complete;
        struct { uint16_t conn_handle; uint16_t attr_handle; uint8_t reason; uint8_t cur_notify; } subscribe;
        struct { uint16_t conn_handle; uint16_t channel_id; uint16_t value; } mtu;
    };
};
typedef int ble_gap_event_fn(struct ble_gap_event *event, void *arg);
struct ble_gap_adv_params {
    uint8_t conn_mode, disc_mode;
    uint16_t itvl_min, itvl_max;
    uint8_t channel_map, filter_policy, high_duty_cycle;
};
struct ble_hs_adv_fields {
    uint8_t flags;
    const ble_uuid16_t *uuids16;
    uint8_t num_uuids16;
    unsigned uuids16_is_complete : 1;
    const ble_uuid32_t *uuids32;
    uint8_t num_uuids32;
    unsigned uuids32_is_complete : 1;
    const ble_uuid128_t *uuids128;
    uint8_t num_uuids128;
    unsigned uuids128_is_complete : 1;
    const uint8_t *name;
    uint8_t name_len;
    unsigned name_is_complete : 1;
    uint16_t appearance;
    unsigned appearance_is_present : 1;
    const uint8_t *mfg_data;
    uint8_t mfg_data_len;
};
struct ble_gap_conn_desc { ble_addr_t peer_id_addr; };
int ble_gap_adv_set_fields(const struct ble_hs_adv_fields *fields);
int ble_gap_adv_rsp_set_fields(const struct ble_hs_adv_fields *fields);
int ble_gap_adv_start(uint8_t own_addr_type, const ble_addr_t *direct, int32_t duration_ms,
                      const struct ble_gap_adv_params *params, ble_gap_event_fn *cb, void *arg);
int ble_gap_adv_stop(void);
int ble_gap_terminate(uint16_t conn, uint8_t reason);
int ble_gap_wl_set(const ble_addr_t *addrs, uint8_t count);
int ble_gap_conn_find(uint16_t conn, struct ble_gap_conn_desc *out);
int ble_gap_unpair(const ble_addr_t *peer);
int ble_store_clear(void);
int ble_store_util_bonded_peers(ble_addr_t *out, int *count, int max);
int ble_hs_util_ensure_addr(int prefer_random);
int ble_hs_id_copy_addr(uint8_t type, uint8_t *out, int *nrpa);
int ble_hs_id_set_rnd(const uint8_t *addr);
int ble_hs_id_gen_rnd(int nrpa, ble_addr_t *out);
struct ble_hs_cfg {
    void (*sync_cb)(void);
    void (*reset_cb)(int reason);
};
extern struct ble_hs_cfg ble_hs_cfg;
void ble_svc_gap_init(void);
void ble_svc_gatt_init(void);
int ble_svc_gap_device_name_set(const char *name);
esp_err_t nimble_port_init(void);
void nimble_port_run(void);
int nimble_port_stop(void);
esp_err_t nimble_port_deinit(void);
void nimble_port_freertos_init(TaskFunction_t host_task_fn);
void nimble_port_freertos_deinit(void);
struct ble_npl_event;
typedef void ble_npl_event_fn(struct ble_npl_event *ev);
struct ble_npl_event { ble_npl_event_fn *fn; void *arg; bool block; };   /* block: it holds one from the pool */
struct ble_npl_eventq { int unused; };
struct ble_npl_callout { ble_npl_event_fn *fn; void *arg; };
typedef uint32_t ble_npl_time_t;
struct ble_npl_eventq *nimble_port_get_dflt_eventq(void);
void ble_npl_callout_init(struct ble_npl_callout *co, struct ble_npl_eventq *q, ble_npl_event_fn *fn, void *arg);
int ble_npl_callout_reset(struct ble_npl_callout *co, ble_npl_time_t ticks);
void ble_npl_callout_stop(struct ble_npl_callout *co);
uint32_t ble_npl_time_ms_to_ticks32(uint32_t ms);
void ble_npl_event_init(struct ble_npl_event *ev, ble_npl_event_fn *fn, void *arg);
void *ble_npl_event_get_arg(struct ble_npl_event *ev);
void ble_npl_event_deinit(struct ble_npl_event *ev);
void ble_npl_eventq_put(struct ble_npl_eventq *q, struct ble_npl_event *ev);

#include "../main/ble_server.c"

/* device_key.c's rule (tests/device_key_harness.c checks the real one): 1..64 printable ASCII bytes, no spaces. */
bool device_key_vm_id_valid(const char *vm_id) {
    if (!vm_id) return false;
    size_t len = strnlen(vm_id, DEVICE_KEY_VM_ID_MAX + 1);
    if (len == 0 || len > DEVICE_KEY_VM_ID_MAX) return false;
    for (size_t i = 0; i < len; i++) {
        if ((unsigned char)vm_id[i] < 0x21 || (unsigned char)vm_id[i] > 0x7e) return false;
    }
    return true;
}

/* ---- Checks ---- */

static atomic_int h_failures;
#define CHECK(cond, ...)                                                          \
    do {                                                                          \
        if (!(cond)) {                                                            \
            atomic_fetch_add(&h_failures, 1);                                     \
            fprintf(stderr, "%s:%d: CHECK(%s) failed: ", __FILE__, __LINE__, #cond); \
            fprintf(stderr, __VA_ARGS__);                                         \
            fputc('\n', stderr);                                                  \
        }                                                                         \
    } while (0)

/* ---- The platform ---- */

static bool h_verbose;

void h_log(const char *tag, const char *fmt, ...) {
    if (!h_verbose) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "%s: ", tag);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

const char *esp_err_to_name(esp_err_t err) { return err == ESP_OK ? "ESP_OK" : "ESP_FAIL"; }
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out) {
    (void)ns; (void)out;
    return mode == NVS_READONLY ? ESP_ERR_NVS_NOT_FOUND : ESP_FAIL;
}
esp_err_t nvs_erase_all(nvs_handle_t h) { (void)h; return ESP_FAIL; }
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_FAIL; }
void nvs_close(nvs_handle_t h) { (void)h; }

int64_t esp_timer_get_time(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out) {
    (void)args;
    *out = NULL;
    return ESP_FAIL;
}

esp_err_t esp_timer_start_once(esp_timer_handle_t timer, uint64_t timeout_us) { return ESP_FAIL; }

const esp_app_desc_t *esp_app_get_description(void) {
    static const esp_app_desc_t desc = { "host" };
    return &desc;
}

esp_err_t esp_bt_mem_release(esp_bt_mode_t mode) { return ESP_OK; }

void esp_restart(void) {
    fprintf(stderr, "esp_restart\n");
    abort();
}

void mbedtls_platform_zeroize(void *buf, size_t len) {
    volatile uint8_t *p = buf;
    while (len--) *p++ = 0;
}

static void h_host_sync(void);
static bool h_on_host(void);

/* h_hold_tasks: a worker started meanwhile waits in h_held until h_run_held() runs it, as one still in its wait
 * would. h_deferred: workers the host started, run on the scenario's thread once the host is idle (h_host_sync).
 * h_dc_tasks: delayed-disconnect workers started. */
typedef struct { TaskFunction_t fn; void *arg; } h_task_t;
static atomic_bool h_hold_tasks;
static h_task_t h_held[64], h_deferred[64];
static int h_nheld, h_ndeferred;
static atomic_int h_dc_tasks;
static pthread_mutex_t h_tasks_lock = PTHREAD_MUTEX_INITIALIZER;

static bool h_task_park(h_task_t *list, int *n, TaskFunction_t fn, void *arg) {
    pthread_mutex_lock(&h_tasks_lock);
    bool parked = *n < 64;
    if (parked) list[(*n)++] = (h_task_t){ fn, arg };
    pthread_mutex_unlock(&h_tasks_lock);
    return parked;
}

static bool h_task_take(h_task_t *list, int *n, h_task_t *out) {
    pthread_mutex_lock(&h_tasks_lock);
    bool got = *n > 0;
    if (got) {
        *out = list[0];
        memmove(list, list + 1, (size_t)--(*n) * sizeof(*list));
    }
    pthread_mutex_unlock(&h_tasks_lock);
    return got;
}

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio,
                       TaskHandle_t *out) {
    if (out) *out = NULL;
    if (strcmp(name, "ble_dc") == 0) atomic_fetch_add(&h_dc_tasks, 1);
    if (atomic_load(&h_hold_tasks)) return h_task_park(h_held, &h_nheld, fn, arg) ? pdPASS : pdFAIL;
    if (h_on_host()) return h_task_park(h_deferred, &h_ndeferred, fn, arg) ? pdPASS : pdFAIL;
    fn(arg);   /* every worker ends in vTaskDelete(NULL), which returns here */
    h_host_sync();
    return pdPASS;
}

static void h_run_held(void) {
    atomic_store(&h_hold_tasks, false);
    h_task_t t;
    while (h_task_take(h_held, &h_nheld, &t)) {
        t.fn(t.arg);
        h_host_sync();
    }
}

void vTaskDelete(TaskHandle_t task) {}

/* A scenario's one-shot hooks: set by the scenario, taken and run by whichever thread gets to its point first (the
 * host, a worker, the stopping task), one atomic exchange, so exactly one runs it and none reads it unlocked. */
typedef void (*h_hook_t)(void);
static void h_hook_run(_Atomic(h_hook_t) *hook) {
    h_hook_t fn = atomic_exchange(hook, NULL);
    if (fn) fn();
}

/* Run once inside the next wait (a task's vTaskDelay), as the host's events would meanwhile. */
static _Atomic(h_hook_t) h_during_delay;
static _Atomic TickType_t h_ticks;   /* FreeRTOS's clock: only the waits move it, 1 tick = 1 ms */

void vTaskDelay(TickType_t ticks) {
    h_hook_run(&h_during_delay);
    struct timespec t = { 0, (long)ticks * 20000L };   /* 1 ms of FreeRTOS per 20 us: the chunk spacing still yields */
    nanosleep(&t, NULL);
    atomic_fetch_add(&h_ticks, ticks);
}

TickType_t xTaskGetTickCount(void) { return atomic_load(&h_ticks); }

struct h_sem { pthread_mutex_t mutex; };
static struct h_sem h_sems[16];   /* every start makes a TX mutex: room for a few restarts */
static int h_nsems;
/* Run once, right after the delayed disconnect's lock is given with its drop posted (the task preempted there). */
static _Atomic(h_hook_t) h_after_posted_give;

SemaphoreHandle_t xSemaphoreCreateMutex(void) {
    if (h_nsems == (int)(sizeof(h_sems) / sizeof(h_sems[0]))) return NULL;
    struct h_sem *s = &h_sems[h_nsems++];
    pthread_mutex_init(&s->mutex, NULL);
    return s;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t ticks) {
    pthread_mutex_lock(&sem->mutex);
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t sem) {
    bool posted = sem == s_dc_lock && s_dc_state == DC_POSTED;   /* read while the lock is still held */
    pthread_mutex_unlock(&sem->mutex);
    if (posted) h_hook_run(&h_after_posted_give);
    return pdTRUE;
}

struct os_mbuf *ble_hs_mbuf_from_flat(const void *buf, uint16_t len) {
    struct os_mbuf *om = calloc(1, sizeof(*om));
    if (!om) return NULL;
    om->data = malloc(len ? len : 1);
    if (!om->data) {
        free(om);
        return NULL;
    }
    memcpy(om->data, buf, len);
    om->len = len;
    return om;
}

int ble_hs_mbuf_to_flat(const struct os_mbuf *om, void *flat, uint16_t max_len, uint16_t *out_len) {
    uint16_t n = om->len < max_len ? om->len : max_len;
    memcpy(flat, om->data, n);
    *out_len = n;
    return n == om->len ? 0 : -1;
}

int os_mbuf_append(struct os_mbuf *om, const void *data, uint16_t len) {
    uint8_t *grown = realloc(om->data, (size_t)om->len + len + 1);
    if (!grown) return -1;
    memcpy(grown + om->len, data, len);
    om->data = grown;
    om->len += len;
    return 0;
}

/* The GATT table as registered: the Link service is the one this file didn't supply. */
static const struct ble_gatt_svc_def *h_tables[8];
static int h_ntables;
static uint16_t h_next_handle = 0x10;

int ble_gatts_count_cfg(const struct ble_gatt_svc_def *defs) { return 0; }

int ble_gatts_add_svcs(const struct ble_gatt_svc_def *defs) {
    if (h_ntables == (int)(sizeof(h_tables) / sizeof(h_tables[0]))) return -1;
    h_tables[h_ntables++] = defs;
    for (const struct ble_gatt_svc_def *s = defs; s->type; s++) {
        for (const struct ble_gatt_chr_def *c = s->characteristics; c && c->uuid; c++) {
            if (c->val_handle) *c->val_handle = h_next_handle++;
        }
    }
    return 0;
}

/* What the radio sent: every notification, and every advertisement it started. */
#define H_CONN 7
#define H_WIRE_MAX 256
typedef struct { uint8_t data[256]; uint16_t len; } h_pkt_t;
static h_pkt_t h_wire[H_WIRE_MAX];
static size_t h_nwire;
static pthread_mutex_t h_wire_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t h_wire_cond = PTHREAD_COND_INITIALIZER;
static uint16_t h_tx_handle;   /* the Link status characteristic's, once found */

/* The race (scenario tx_order): the first record allocated after arming waits, its counter taken, for another record
 * to begin on the wire; then the first chunk of the first record on the wire waits for the same. Under one TX lock
 * across allocation and sending, neither can see one, and each goes on after H_RACE_WAIT_MS. */
#define H_RACE_WAIT_MS 200
static bool h_race_armed, h_race_entered, h_race_chunk_waited;
static int h_race_records;   /* chunked messages begun on the wire since arming */

static void h_wait_for_another_record(int seen) {   /* h_wire_lock held */
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += H_RACE_WAIT_MS * 1000000L;
    until.tv_sec += until.tv_nsec / 1000000000L;
    until.tv_nsec %= 1000000000L;
    while (h_race_records == seen) {
        if (pthread_cond_timedwait(&h_wire_cond, &h_wire_lock, &until) == ETIMEDOUT) break;
    }
}

int ble_gatts_notify_custom(uint16_t conn, uint16_t handle, struct os_mbuf *om) {
    pthread_mutex_lock(&h_wire_lock);
    CHECK(conn == H_CONN && handle == h_tx_handle, "notified conn %u handle %u", (unsigned)conn, (unsigned)handle);
    CHECK(h_nwire < H_WIRE_MAX && om->len <= sizeof(h_wire[0].data), "wire full");
    if (h_nwire < H_WIRE_MAX && om->len <= sizeof(h_wire[0].data)) {
        memcpy(h_wire[h_nwire].data, om->data, om->len);
        h_wire[h_nwire].len = om->len;
        h_nwire++;
    }
    bool chunk = om->len >= CHUNK_HEADER_BYTES && om->data[0] == CHUNK_MAGIC;
    if (chunk && om->data[1] == 0) {
        h_race_records++;
        pthread_cond_broadcast(&h_wire_cond);
        if (h_race_armed && !h_race_chunk_waited && om->data[2] > 1) {
            h_race_chunk_waited = true;
            h_wait_for_another_record(h_race_records);
        }
    }
    pthread_mutex_unlock(&h_wire_lock);
    free(om->data);
    free(om);
    return 0;
}

static size_t h_wire_mark(void) {
    pthread_mutex_lock(&h_wire_lock);
    size_t n = h_nwire;
    pthread_mutex_unlock(&h_wire_lock);
    return n;
}

typedef struct {
    uint8_t own;
    uint8_t addr[6];
    char name[40];
    int uuids;     /* service UUIDs of any size */
    int mfg_len;
    int seq;
} h_adv_t;
static int h_seq;   /* orders the identity calls */
static uint8_t h_public[6] = { 0x66, 0x55, 0x44, 0x33, 0x22, 0x24 };   /* little-endian; top bits 00 */
static uint8_t h_rnd[6];
static bool h_rnd_set;
static int h_rnd_seq;
static int h_set_rnd_refusals;   /* the next N ble_hs_id_set_rnd() calls fail */
static bool h_gen_rnd_fails;
static bool h_adv_random_fails;  /* advertising from the random address fails */
static int h_fields_uuids, h_fields_mfg;
static char h_fields_name[40], h_rsp_name[40];
static h_adv_t h_advs[64];
static int h_nadvs;
static ble_gap_event_fn *h_gap_cb;
static void *h_gap_arg;
static int h_terminated;
static TickType_t h_terminated_at;   /* the tick of the last drop */

int ble_gap_adv_set_fields(const struct ble_hs_adv_fields *f) {
    h_fields_uuids = (f->uuids16 ? f->num_uuids16 : 0) + (f->uuids32 ? f->num_uuids32 : 0)
                     + (f->uuids128 ? f->num_uuids128 : 0);
    h_fields_mfg = f->mfg_data ? f->mfg_data_len : 0;
    snprintf(h_fields_name, sizeof(h_fields_name), "%.*s", f->name ? (int)f->name_len : 0,
             f->name ? (const char *)f->name : "");
    return 0;
}

int ble_gap_adv_rsp_set_fields(const struct ble_hs_adv_fields *f) {
    snprintf(h_rsp_name, sizeof(h_rsp_name), "%.*s", f->name ? (int)f->name_len : 0,
             f->name ? (const char *)f->name : "");
    return 0;
}

int ble_gap_adv_start(uint8_t own_addr_type, const ble_addr_t *direct, int32_t duration_ms,
                      const struct ble_gap_adv_params *params, ble_gap_event_fn *cb, void *arg) {
    int seq = ++h_seq;
    if (own_addr_type == BLE_OWN_ADDR_RANDOM && (!h_rnd_set || h_adv_random_fails)) return BLE_HS_ENOADDR;
    CHECK(h_nadvs < (int)(sizeof(h_advs) / sizeof(h_advs[0])), "too many advertisements");
    if (h_nadvs == (int)(sizeof(h_advs) / sizeof(h_advs[0]))) return -1;
    h_adv_t *a = &h_advs[h_nadvs++];
    a->own = own_addr_type;
    memcpy(a->addr, own_addr_type == BLE_OWN_ADDR_RANDOM ? h_rnd : h_public, sizeof(a->addr));
    snprintf(a->name, sizeof(a->name), "%s", h_fields_name[0] ? h_fields_name : h_rsp_name);
    a->uuids = h_fields_uuids;
    a->mfg_len = h_fields_mfg;
    a->seq = seq;
    h_gap_cb = cb;
    h_gap_arg = arg;
    return 0;
}

int ble_gap_adv_stop(void) { return 0; }

int ble_gap_terminate(uint16_t conn, uint8_t reason) {
    if (conn == H_CONN) {
        h_terminated++;
        h_terminated_at = xTaskGetTickCount();
    }
    return 0;
}

int ble_gap_wl_set(const ble_addr_t *addrs, uint8_t count) { return 0; }
int ble_gap_conn_find(uint16_t conn, struct ble_gap_conn_desc *out) { return BLE_HS_ENOTCONN; }
int ble_gap_unpair(const ble_addr_t *peer) { return 0; }
int ble_store_clear(void) { return 0; }

int ble_store_util_bonded_peers(ble_addr_t *out, int *count, int max) {
    *count = 0;
    return 0;
}

int ble_hs_util_ensure_addr(int prefer_random) { return 0; }

int ble_hs_id_copy_addr(uint8_t type, uint8_t *out, int *nrpa) {
    if (nrpa) *nrpa = 0;
    if (type == BLE_ADDR_PUBLIC) {
        memcpy(out, h_public, sizeof(h_public));
        return 0;
    }
    if (!h_rnd_set) return BLE_HS_ENOADDR;
    memcpy(out, h_rnd, sizeof(h_rnd));
    return 0;
}

/* As NimBLE's: a random address is a static (top bits 11) or a non-resolvable private one (00), and its random part
 * isn't all zeros or all ones. */
int ble_hs_id_set_rnd(const uint8_t *addr) {
    int seq = ++h_seq;
    if (h_set_rnd_refusals > 0) {
        h_set_rnd_refusals--;
        return BLE_HS_EINVAL;
    }
    uint8_t kind = addr[5] & 0xc0;
    int ones = __builtin_popcount(addr[5] & 0x3f);
    for (int i = 0; i < 5; i++) ones += __builtin_popcount(addr[i]);
    if ((kind != 0x00 && kind != 0xc0) || ones == 0 || ones == 46) return BLE_HS_EINVAL;
    memcpy(h_rnd, addr, sizeof(h_rnd));
    h_rnd_set = true;
    h_rnd_seq = seq;
    return 0;
}

int ble_hs_id_gen_rnd(int nrpa, ble_addr_t *out) {
    if (h_gen_rnd_fails) return BLE_HS_EINVAL;
    static const uint8_t made[6] = { 0x5c, 0x3a, 0x91, 0x07, 0xe2, 0x1b };
    out->type = BLE_ADDR_RANDOM;
    memcpy(out->val, made, sizeof(made));
    if (nrpa) out->val[5] &= 0x3f;
    else out->val[5] |= 0xc0;
    return 0;
}

uint8_t ble_hs_hci_get_hci_version(void) { return 0x0c; }

struct ble_hs_cfg ble_hs_cfg;
void ble_svc_gap_init(void) {}
void ble_svc_gatt_init(void) {}
int ble_svc_gap_device_name_set(const char *name) { return 0; }
/* The NimBLE host: up from nimble_port_init(), its task started by nimble_port_freertos_init() (a thread running
 * ble_server.c's host_task, whose nimble_port_run() is the only runner of the host's queue), stopped by
 * nimble_port_stop() (its stop event goes in behind what's queued; the task runs those, then the stop, and ends),
 * gone with nimble_port_deinit() (the queue and the event pool freed). An event init or enqueue that isn't on a
 * running host is counted, never run: on the chip it takes a block from a freed pool or puts into a deleted queue. */
typedef enum { H_HOST_DOWN, H_HOST_UP, H_HOST_STOPPED } h_host_t;
static _Atomic h_host_t h_host;
static atomic_int h_late_npl;   /* event inits and enqueues after nimble_port_stop() */
static int h_lost_events;       /* still queued when the queue was freed: never run, their pool blocks gone */

/* The host's queue, one FIFO for everything the host runs (NPL events, and the GAP events, writes and sync the
 * scenario hands it), as NimBLE's default queue carries both. h_busy: the host is running one. */
static struct ble_npl_event *h_queue[64];
static int h_nqueue;
static bool h_busy, h_stop_run;
static pthread_mutex_t h_queue_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t h_queue_cond = PTHREAD_COND_INITIALIZER;
static pthread_t h_host_thread;
static atomic_bool h_host_running;   /* its task is up (from nimble_port_freertos_init until its stop ran) */
static struct ble_npl_event h_stop_event;

static bool h_on_host(void) {
    return atomic_load(&h_host_running) && pthread_equal(pthread_self(), h_host_thread);
}

static void h_queue_push(struct ble_npl_event *ev) {   /* h_queue_lock held */
    CHECK(h_nqueue < (int)(sizeof(h_queue) / sizeof(h_queue[0])), "the host's queue is full");
    if (h_nqueue < (int)(sizeof(h_queue) / sizeof(h_queue[0]))) h_queue[h_nqueue++] = ev;
    pthread_cond_broadcast(&h_queue_cond);
}

esp_err_t nimble_port_init(void) {
    pthread_mutex_lock(&h_queue_lock);
    h_nqueue = 0;
    h_stop_run = false;
    pthread_mutex_unlock(&h_queue_lock);
    atomic_store(&h_host, H_HOST_UP);
    return ESP_OK;
}

/* The host task's loop: the queue in order, one at a time, until the stop event. */
void nimble_port_run(void) {
    for (;;) {
        pthread_mutex_lock(&h_queue_lock);
        while (h_nqueue == 0) pthread_cond_wait(&h_queue_cond, &h_queue_lock);
        struct ble_npl_event *ev = h_queue[0];
        memmove(h_queue, h_queue + 1, (size_t)--h_nqueue * sizeof(h_queue[0]));
        if (ev == &h_stop_event) {
            h_stop_run = true;
            pthread_cond_broadcast(&h_queue_cond);
            pthread_mutex_unlock(&h_queue_lock);
            return;
        }
        h_busy = true;
        pthread_mutex_unlock(&h_queue_lock);
        ev->fn(ev);
        pthread_mutex_lock(&h_queue_lock);
        h_busy = false;
        pthread_cond_broadcast(&h_queue_cond);
        pthread_mutex_unlock(&h_queue_lock);
    }
}

int nimble_port_stop(void) {
    CHECK(!h_on_host(), "nimble_port_stop() on the host task");
    if (!atomic_load(&h_host_running) || h_on_host()) {
        atomic_store(&h_host, H_HOST_STOPPED);
        return 0;
    }
    pthread_mutex_lock(&h_queue_lock);
    h_queue_push(&h_stop_event);
    while (!h_stop_run) pthread_cond_wait(&h_queue_cond, &h_queue_lock);
    pthread_mutex_unlock(&h_queue_lock);
    pthread_join(h_host_thread, NULL);
    atomic_store(&h_host_running, false);
    atomic_store(&h_host, H_HOST_STOPPED);
    return 0;
}

static int h_queued(void) {
    pthread_mutex_lock(&h_queue_lock);
    int n = h_nqueue;
    h_nqueue = 0;
    pthread_mutex_unlock(&h_queue_lock);
    return n;
}

esp_err_t nimble_port_deinit(void) {
    h_lost_events += h_queued();
    atomic_store(&h_host, H_HOST_DOWN);
    return ESP_OK;
}

static void *h_host_main(void *arg) {
    TaskFunction_t fn = *(TaskFunction_t *)arg;
    free(arg);
    fn(NULL);   /* host_task: nimble_port_run(), then nimble_port_freertos_deinit() */
    return NULL;
}

void nimble_port_freertos_init(TaskFunction_t host_task_fn) {
    TaskFunction_t *fn = malloc(sizeof(*fn));
    CHECK(fn != NULL, "no memory for the host task");
    if (!fn) return;
    *fn = host_task_fn;
    pthread_mutex_lock(&h_queue_lock);   /* h_on_host() reads h_host_thread only once it's set */
    int rc = pthread_create(&h_host_thread, NULL, h_host_main, fn);
    atomic_store(&h_host_running, rc == 0);
    pthread_mutex_unlock(&h_queue_lock);
    CHECK(rc == 0, "no host task");
    if (rc != 0) free(fn);
}

void nimble_port_freertos_deinit(void) {}   /* the host task returns from host_task */

/* Hands fn to the host, behind what's queued, and waits until it has run there. */
typedef struct {
    struct ble_npl_event ev;
    void (*fn)(void *arg);
    void *arg;
    bool done;
} h_call_t;

static void h_call_run(struct ble_npl_event *ev) {
    h_call_t *c = ev->arg;
    c->fn(c->arg);
    pthread_mutex_lock(&h_queue_lock);
    c->done = true;
    pthread_cond_broadcast(&h_queue_cond);
    pthread_mutex_unlock(&h_queue_lock);
}

static void h_host_call(void (*fn)(void *arg), void *arg) {
    CHECK(!h_on_host(), "a call handed to the host from the host");
    CHECK(atomic_load(&h_host_running), "no host task to hand it to");
    if (h_on_host() || !atomic_load(&h_host_running)) return;
    h_call_t c = { .ev = { .fn = h_call_run, .arg = &c }, .fn = fn, .arg = arg };
    pthread_mutex_lock(&h_queue_lock);
    h_queue_push(&c.ev);
    while (!c.done) pthread_cond_wait(&h_queue_cond, &h_queue_lock);
    pthread_mutex_unlock(&h_queue_lock);
}

/* Until the host is idle with nothing queued, and every worker it started has run (here, as their tasks would). */
static void h_host_sync(void) {
    CHECK(!h_on_host(), "the host waiting on itself");
    if (h_on_host()) return;
    for (;;) {
        pthread_mutex_lock(&h_queue_lock);
        while (atomic_load(&h_host_running) && !h_stop_run && (h_nqueue > 0 || h_busy)) {
            pthread_cond_wait(&h_queue_cond, &h_queue_lock);
        }
        pthread_mutex_unlock(&h_queue_lock);
        h_task_t t;
        if (!h_task_take(h_deferred, &h_ndeferred, &t)) return;
        t.fn(t.arg);
    }
}

struct ble_npl_eventq *nimble_port_get_dflt_eventq(void) {
    static struct ble_npl_eventq q;
    return &q;
}

void ble_npl_callout_init(struct ble_npl_callout *co, struct ble_npl_eventq *q, ble_npl_event_fn *fn, void *arg) {
    co->fn = fn;
    co->arg = arg;
}

int ble_npl_callout_reset(struct ble_npl_callout *co, ble_npl_time_t ticks) { return 0; }   /* never fires */
void ble_npl_callout_stop(struct ble_npl_callout *co) {}
uint32_t ble_npl_time_ms_to_ticks32(uint32_t ms) { return ms; }

/* NimBLE's NPL event pool, as ESP-IDF's port: ble_npl_event_init takes a block for an event that holds none (an
 * empty pool asserts), and reuses the one it holds; ble_npl_event_deinit gives it back. The pool is shared with the
 * host, sized for the host's own events and its HCI traffic: h_late_takes counts blocks taken once the host task
 * runs, out of that headroom. h_event_inits: blocks taken; h_events_taken: blocks held. */
static atomic_int h_event_inits, h_events_taken, h_late_takes;
static atomic_int h_posts;   /* events put on the host's queue (ble_npl_eventq_put) */

void ble_npl_event_init(struct ble_npl_event *ev, ble_npl_event_fn *fn, void *arg) {
    if (atomic_load(&h_host) != H_HOST_UP) {
        atomic_fetch_add(&h_late_npl, 1);
        return;
    }
    if (!ev->block) {
        ev->block = true;
        atomic_fetch_add(&h_event_inits, 1);
        atomic_fetch_add(&h_events_taken, 1);
        if (atomic_load(&h_host_running)) atomic_fetch_add(&h_late_takes, 1);
    }
    ev->fn = fn;
    ev->arg = arg;
}

void *ble_npl_event_get_arg(struct ble_npl_event *ev) { return ev->arg; }
void ble_npl_event_deinit(struct ble_npl_event *ev) {
    if (!ev->block) return;
    ev->block = false;
    atomic_fetch_sub(&h_events_taken, 1);
}

/* Run once at the next post, before its event goes on the queue (the posting task preempted there). */
static _Atomic(h_hook_t) h_on_post;

/* The host's queue: run in order by the host task (nimble_port_run), never by the task that posts. */
void ble_npl_eventq_put(struct ble_npl_eventq *q, struct ble_npl_event *ev) {
    h_hook_run(&h_on_post);
    if (atomic_load(&h_host) != H_HOST_UP) {
        atomic_fetch_add(&h_late_npl, 1);
        return;
    }
    CHECK(ev->block, "an event put on the host's queue holds no pool block");
    atomic_fetch_add(&h_posts, 1);
    pthread_mutex_lock(&h_queue_lock);
    h_queue_push(ev);
    pthread_mutex_unlock(&h_queue_lock);
}

/* ---- The rest of the firmware ---- */

void muse_restart_soon(muse_restart_why_t why) {}
void muse_boot_mark(const char *name) {}
void muse_local_press_link_new(void) {}
void stack_monitor_record(stack_monitor_t *state) {}
/* config_store.h's reading of the setup marker: unset unless a scenario says otherwise. */
static config_setup_t h_setup = CONFIG_SETUP_UNSET;
config_setup_t config_setup_state(void) { return h_setup; }
bool config_setup_complete(void) { return h_setup == CONFIG_SETUP_DONE; }
bool config_setup_unset(void) { return h_setup == CONFIG_SETUP_UNSET; }
bool app_resetup_open(void) { return false; }
void factory_test_on_disconnect(void) {}

bool network_proxy_parse(const cJSON *object, network_proxy_config_t *out) {
    memset(out, 0, sizeof(*out));
    return object == NULL;
}

void network_proxy_wipe(void *data, unsigned len) { mbedtls_platform_zeroize(data, len); }

static const ble_uuid128_t h_factory_uuid = BLE_UUID128_INIT(1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16);
static int h_noop_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg) { return 0; }
static uint16_t h_factory_handle, h_companion_handle;
static const struct ble_gatt_chr_def h_factory_chrs[] = {
    { .uuid = &h_factory_uuid.u, .access_cb = h_noop_access, .flags = BLE_GATT_CHR_F_READ,
      .val_handle = &h_factory_handle },
    { 0 },
};
static const struct ble_gatt_svc_def h_factory_svcs[] = {
    { .type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &h_factory_uuid.u, .characteristics = h_factory_chrs },
    { 0 },
};

const struct ble_gatt_svc_def *factory_test_svcs(void) { return h_factory_svcs; }

/* The musegadgets companion: its own service and UUID, and it always wants to be found. */
static const ble_uuid128_t h_companion_uuid =
    BLE_UUID128_INIT(0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf);
static const struct ble_gatt_chr_def h_companion_chrs[] = {
    { .uuid = &h_companion_uuid.u, .access_cb = h_noop_access,
      .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY, .val_handle = &h_companion_handle },
    { 0 },
};
static const struct ble_gatt_svc_def h_companion_svcs[] = {
    { .type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &h_companion_uuid.u, .characteristics = h_companion_chrs },
    { 0 },
};
static bool h_companion_wants(void) { return true; }
static const ble_companion_t h_companion = {
    .svcs = h_companion_svcs,
    .adv_uuid128 = h_companion_uuid.value,
    .wants_advertising = h_companion_wants,
};

/* ---- Pairing: the session, its confirmation and its records ---- */

static pthread_mutex_t h_pair_lock = PTHREAD_MUTEX_INITIALIZER;
static bool h_keys;              /* an encrypted session is up */
static bool h_confirmed;         /* ...and the press confirmed it */
static uint32_t h_generation;    /* the session's phase token */
static uint32_t h_keys_gen;      /* its record token: lasts until the keys go */
static uint32_t h_tokens;
static unsigned long long h_counter;
static int h_record_pad;         /* bytes of padding per record, so a record takes several chunks */
static int h_hello_calls;

bool link_pairing_mgcommands(void) { return true; }
link_wifi_mode_t link_pairing_wifi_mode(void) { return LINK_WIFI_REQUIRED; }
bool link_pairing_plaintext_setup_blocked(void) { return true; }

const char *link_pairing_handle_client_hello(cJSON *root, char **response_json) {
    h_hello_calls++;
    pthread_mutex_lock(&h_pair_lock);
    h_keys = true;
    h_confirmed = false;
    h_generation = h_keys_gen = ++h_tokens;
    pthread_mutex_unlock(&h_pair_lock);
    *response_json = strdup("{\"action\":\"pairing_ready\"}");
    return NULL;
}

/* Encrypted command: {"action": "pairing_encrypted", "ciphertext": <the command's text>}. */
const char *link_pairing_decrypt_command(cJSON *root, char **plaintext_json) {
    const cJSON *c = cJSON_GetObjectItemCaseSensitive(root, "ciphertext");
    if (!h_keys || !cJSON_IsString(c)) return "error_pairing_decrypt";
    *plaintext_json = strdup(c->valuestring);
    return NULL;
}

uint32_t link_pairing_handle_client_finished(void) {
    pthread_mutex_lock(&h_pair_lock);
    uint32_t token = h_keys ? (h_generation = ++h_tokens) : 0;
    pthread_mutex_unlock(&h_pair_lock);
    return token;
}

/* The press. */
static void h_confirm(void) {
    pthread_mutex_lock(&h_pair_lock);
    h_confirmed = h_keys;
    h_generation = ++h_tokens;
    pthread_mutex_unlock(&h_pair_lock);
}

bool link_pairing_session_confirmed(void) {
    pthread_mutex_lock(&h_pair_lock);
    bool c = h_keys && h_confirmed;
    pthread_mutex_unlock(&h_pair_lock);
    return c;
}

uint32_t link_pairing_mark_provisioning_active(void) {
    return link_pairing_session_confirmed() ? h_generation : 0;
}

bool link_pairing_provisioning_session_valid(uint32_t generation) {
    return generation != 0 && generation == h_generation && link_pairing_session_confirmed();
}

uint32_t link_pairing_session_generation(void) {
    pthread_mutex_lock(&h_pair_lock);
    uint32_t g = h_keys ? h_generation : 0;
    pthread_mutex_unlock(&h_pair_lock);
    return g;
}

bool link_pairing_session_is_current(uint32_t generation) {
    return generation != 0 && generation == link_pairing_session_generation();
}

bool link_pairing_record_session_is_current(uint32_t generation) {
    pthread_mutex_lock(&h_pair_lock);
    bool current = h_keys && generation == h_keys_gen;
    pthread_mutex_unlock(&h_pair_lock);
    return current;
}

void link_pairing_reset(void) {
    pthread_mutex_lock(&h_pair_lock);
    h_keys = h_confirmed = false;
    h_generation = h_keys_gen = 0;
    pthread_mutex_unlock(&h_pair_lock);
}

/* Run once right after the next session reset (the task that ended it preempted there). */
static _Atomic(h_hook_t) h_after_session_reset;

bool link_pairing_reset_session(uint32_t generation) {
    if (!link_pairing_session_is_current(generation)) return false;
    link_pairing_reset();
    h_hook_run(&h_after_session_reset);
    return true;
}

static void h_race_encrypted(void) {
    pthread_mutex_lock(&h_wire_lock);
    if (h_race_armed && !h_race_entered) {
        h_race_entered = true;
        pthread_cond_broadcast(&h_wire_cond);
        h_wait_for_another_record(h_race_records);
    }
    pthread_mutex_unlock(&h_wire_lock);
}

/* A record: {"counter": "<n>", <field>: <value>, "pad": ...}. The counter is taken under the pairing lock, which is
 * let go before the record is sent, as link_pairing.c does. */
static char *h_record(const char *field, const char *value, uint32_t generation, uint32_t *record_generation) {
    pthread_mutex_lock(&h_pair_lock);
    bool ok = h_keys && (generation == 0 || generation == h_generation);
    unsigned long long counter = ok ? ++h_counter : 0;
    uint32_t rec = h_keys_gen;
    pthread_mutex_unlock(&h_pair_lock);
    if (!ok) return NULL;
    h_race_encrypted();
    cJSON *r = cJSON_CreateObject();
    char text[24], pad[256];
    snprintf(text, sizeof(text), "%llu", counter);
    cJSON_AddStringToObject(r, "counter", text);
    cJSON_AddStringToObject(r, field, value);
    memset(pad, '.', (size_t)h_record_pad);
    pad[h_record_pad] = '\0';
    cJSON_AddStringToObject(r, "pad", pad);
    char *out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    *record_generation = rec;
    return out;
}

char *link_pairing_encrypt_status(const char *status, const char *reason, uint32_t generation,
                                  uint32_t *record_generation) {
    (void)reason;
    return h_record("status", status, generation, record_generation);
}

char *link_pairing_encrypt_json(const char *plain_json, uint32_t generation, uint32_t *record_generation) {
    return h_record("json", plain_json, generation, record_generation);
}

/* ---- The application's callbacks ---- */

static int h_confirm_calls, h_ota_calls, h_unpair_calls;
static uint32_t h_confirm_gen;
static char h_ota_url[128];
static bool h_ota_force;

static int h_provision_calls;
static wifi_known_auth_t h_provision_auth;
static char h_provision_vm[96];

static void h_on_provision(const char *ssid, const char *password, wifi_known_auth_t auth, const char *access_token,
                           const char *refresh_token, const char *username, const char *ota_url, bool ota_force,
                           const char *api_url, const char *api_url_v2, const char *noise_host,
                           const network_proxy_config_t *proxy, const device_key_binding_t *device_key,
                           const char *preferred_vm_id, uint32_t session_generation) {
    h_provision_calls++;
    h_provision_auth = auth;
    snprintf(h_provision_vm, sizeof(h_provision_vm), "%s", preferred_vm_id ? preferred_vm_id : "(null)");
}
static void h_on_simple(void) {}
static void h_on_ota(const char *url, bool force, uint32_t generation) {
    h_ota_calls++;
    snprintf(h_ota_url, sizeof(h_ota_url), "%s", url);
    h_ota_force = force;
}
static void h_on_unpair(void) { h_unpair_calls++; }
static void h_on_pairing_client_finished(uint32_t generation) {
    h_confirm_calls++;
    h_confirm_gen = generation;
}

static const ble_callbacks_t h_callbacks = {
    .on_provision = h_on_provision,
    .on_wifi_scan = h_on_simple,
    .on_ota = h_on_ota,
    .on_unpair = h_on_unpair,
    .on_get_device_info = h_on_simple,
    .on_client_connected = h_on_simple,
    .on_client_disconnected = h_on_simple,
    .on_pairing_client_finished = h_on_pairing_client_finished,
};

/* ---- The phone ---- */

#define H_NAME "MuseGadget-TST-a1b2c3"
#define H_TAIL "a1b2c3"
static uint16_t h_mtu = 185;

static const struct ble_gatt_chr_def *h_link_chr(uint16_t flag) {
    for (int t = 0; t < h_ntables; t++) {
        if (h_tables[t] == h_factory_svcs || h_tables[t] == h_companion_svcs) continue;
        for (const struct ble_gatt_svc_def *s = h_tables[t]; s->type; s++) {
            for (const struct ble_gatt_chr_def *c = s->characteristics; c && c->uuid; c++) {
                if (c->flags & flag) return c;
            }
        }
    }
    return NULL;
}

/* The host's sync, on the host task as NimBLE runs it. */
static void h_sync_on_host(void *arg) {
    (void)arg;
    ble_hs_cfg.sync_cb();
}

static void h_host_synced(void) {
    CHECK(ble_hs_cfg.sync_cb != NULL, "no host sync callback");
    if (ble_hs_cfg.sync_cb) h_host_call(h_sync_on_host, NULL);
    h_host_sync();
}

static int h_start_blocks;   /* NPL blocks held right after the last start */

static void h_boot(bool safe) {
    ble_server_set_companion(&h_companion);
    ble_server_set_safe_identity(safe);
    ble_server_start(H_NAME, &h_callbacks);
    h_start_blocks = h_events_taken;
    ble_server_begin_advertising();
    h_host_synced();
    const struct ble_gatt_chr_def *tx = h_link_chr(BLE_GATT_CHR_F_NOTIFY);
    CHECK(tx && h_link_chr(BLE_GATT_CHR_F_WRITE), "no Link service registered");
    if (tx) h_tx_handle = *tx->val_handle;
}

static void h_gap_on_host(void *arg) { h_gap_cb(arg, h_gap_arg); }

/* A GAP event, on the host task, behind what's queued there. */
static void h_gap(struct ble_gap_event *ev) {
    CHECK(h_gap_cb != NULL, "nothing advertised to connect to");
    if (h_gap_cb) h_host_call(h_gap_on_host, ev);
    h_host_sync();
}

static void h_connect(void) {
    struct ble_gap_event ev = { .type = BLE_GAP_EVENT_CONNECT };
    ev.connect.status = 0;
    ev.connect.conn_handle = H_CONN;
    h_gap(&ev);
    ev = (struct ble_gap_event){ .type = BLE_GAP_EVENT_MTU };
    ev.mtu.conn_handle = H_CONN;
    ev.mtu.value = h_mtu;
    h_gap(&ev);
    ev = (struct ble_gap_event){ .type = BLE_GAP_EVENT_SUBSCRIBE };
    ev.subscribe.conn_handle = H_CONN;
    ev.subscribe.attr_handle = h_tx_handle;
    ev.subscribe.cur_notify = 1;
    h_gap(&ev);
}

static void h_disconnect(void) {
    struct ble_gap_event ev = { .type = BLE_GAP_EVENT_DISCONNECT };
    ev.disconnect.reason = BLE_ERR_REM_USER_CONN_TERM;
    ev.disconnect.conn.conn_handle = H_CONN;
    h_gap(&ev);
}

typedef struct {
    const struct ble_gatt_chr_def *chr;
    struct ble_gatt_access_ctxt ctxt;
    int rc;
} h_write_t;

static void h_write_on_host(void *arg) {
    h_write_t *w = arg;
    w->rc = w->chr->access_cb(H_CONN, *w->chr->val_handle, &w->ctxt, w->chr->arg);
}

/* One write to the Link command characteristic, as the host hands it over (on its task); its ATT result. */
static int h_write(const void *data, size_t len) {
    const struct ble_gatt_chr_def *rx = h_link_chr(BLE_GATT_CHR_F_WRITE);
    if (!rx) return -1;
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, (uint16_t)len);
    h_write_t w = { .chr = rx, .ctxt = { .op = BLE_GATT_ACCESS_OP_WRITE_CHR, .om = om }, .rc = -1 };
    h_host_call(h_write_on_host, &w);
    free(om->data);
    free(om);
    h_host_sync();
    return w.rc;
}

static int h_send(const char *json) { return h_write(json, strlen(json)); }

static int h_send_encrypted(const char *inner) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "action", "pairing_encrypted");
    cJSON_AddStringToObject(r, "ciphertext", inner);
    char *text = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    int rc = h_send(text);
    free(text);
    return rc;
}

/* The next message from the wire, as the phone reassembles it: a chunked one is [CHUNK_MAGIC, idx, total, payload],
 * its chunks in order, anything else a bare status. */
typedef struct {
    bool garbled;
    bool plain;              /* a bare plaintext status */
    char text[160];          /* the status, a record's status or json, or a plaintext JSON message's action */
    bool record;             /* under the session's keys */
    unsigned long long counter;
    char field[8];           /* the record's "status" or "json" */
} h_msg_t;

static bool h_next_msg(size_t *pos, h_msg_t *m) {
    memset(m, 0, sizeof(*m));
    pthread_mutex_lock(&h_wire_lock);
    size_t end = h_nwire;
    pthread_mutex_unlock(&h_wire_lock);
    if (*pos >= end) return false;
    const h_pkt_t *p = &h_wire[(*pos)++];
    if (p->len < CHUNK_HEADER_BYTES || p->data[0] != CHUNK_MAGIC) {
        m->plain = true;
        snprintf(m->text, sizeof(m->text), "%.*s", (int)p->len, (const char *)p->data);
        return true;
    }
    char joined[4096];
    size_t n = 0;
    uint8_t total = p->data[2];
    for (uint8_t idx = 0; idx < total; idx++) {
        if (idx) {
            if (*pos >= end) {
                m->garbled = true;
                return true;
            }
            p = &h_wire[(*pos)++];
        }
        if (p->len < CHUNK_HEADER_BYTES || p->data[0] != CHUNK_MAGIC || p->data[1] != idx || p->data[2] != total
            || n + p->len - CHUNK_HEADER_BYTES >= sizeof(joined)) {
            m->garbled = true;
            return true;
        }
        memcpy(joined + n, p->data + CHUNK_HEADER_BYTES, p->len - CHUNK_HEADER_BYTES);
        n += p->len - CHUNK_HEADER_BYTES;
    }
    cJSON *j = cJSON_ParseWithLength(joined, n);
    if (!j) {
        m->garbled = true;
        return true;
    }
    const cJSON *counter = cJSON_GetObjectItemCaseSensitive(j, "counter");
    if (cJSON_IsString(counter)) {
        m->record = true;
        m->counter = strtoull(counter->valuestring, NULL, 10);
        const char *field = cJSON_GetObjectItemCaseSensitive(j, "status") ? "status" : "json";
        snprintf(m->field, sizeof(m->field), "%s", field);
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(j, field);
        snprintf(m->text, sizeof(m->text), "%s", cJSON_IsString(v) ? v->valuestring : "");
    } else {
        const cJSON *a = cJSON_GetObjectItemCaseSensitive(j, "action");
        snprintf(m->text, sizeof(m->text), "%s", cJSON_IsString(a) ? a->valuestring : "");
    }
    cJSON_Delete(j);
    return true;
}

static size_t h_read_pos;

/* The one message the device answered with since the last read (false: none, or more than one). */
static bool h_reply(h_msg_t *m) {
    size_t end = h_wire_mark();
    bool got = h_next_msg(&h_read_pos, m);
    if (h_read_pos != end) {
        h_read_pos = end;
        return false;
    }
    return got && !m->garbled;
}

static void h_drain(void) { h_read_pos = h_wire_mark(); }

static void h_hello(void) {
    h_send("{\"action\":\"pairing_client_hello\"}");
    h_drain();
}

/* ---- Scenarios ---- */

/* A decrypted pairing_client_finished counts only as exactly {"action": "pairing_client_finished"}; the
 * confirmation prompt starts from that alone, never from the hello. */
static void scenario_client_finished(void) {
    h_boot(false);
    h_connect();
    h_send("{\"action\":\"pairing_client_hello\"}");
    CHECK(h_hello_calls == 1, "the hello didn't reach pairing");
    CHECK(link_pairing_session_generation() != 0, "the hello opened no session");
    CHECK(h_confirm_calls == 0, "the hello started the confirmation");
    h_drain();
    h_send("{\"action\":\"pairing_client_finished\"}");
    CHECK(h_confirm_calls == 0, "a plaintext pairing_client_finished started the confirmation");

    static const char *const inexact[] = {
        "{\"action\":\"pairing_client_finished\",\"client_proof\":\"AAAA\"}",
        "{\"client_proof\":\"AAAA\",\"action\":\"pairing_client_finished\"}",
        "{\"action\":\"pairing_client_finished\",\"client_proof\":{\"r\":\"AAAA\"}}",
        "{\"action\":\"pairing_client_finished\",\"extra\":1}",
        "{\"action\":\"pairing_client_finished\",\"action\":\"pairing_client_finished\"}",
    };
    for (size_t i = 0; i < sizeof(inexact) / sizeof(inexact[0]); i++) {
        h_disconnect();
        h_connect();
        h_hello();
        int terminated = h_terminated;
        h_send_encrypted(inexact[i]);
        h_msg_t m;
        CHECK(h_confirm_calls == 0, "accepted %s", inexact[i]);
        CHECK(h_reply(&m) && m.record && strncmp(m.text, "error_", 6) == 0,
              "%s: no error under the session's keys (got \"%s\")", inexact[i], m.text);
        CHECK(link_pairing_session_generation() == 0, "%s left the session up", inexact[i]);
        CHECK(h_terminated > terminated, "%s left the link up", inexact[i]);
    }

    /* Exact, however it's spaced: the prompt starts, for the session the finished moved to. */
    h_disconnect();
    h_connect();
    h_hello();
    int terminated = h_terminated;
    h_send_encrypted("{ \"action\" : \"pairing_client_finished\" }");
    CHECK(h_confirm_calls == 1, "the exact pairing_client_finished started no confirmation");
    CHECK(h_confirm_gen != 0 && h_confirm_gen == link_pairing_session_generation(),
          "the confirmation isn't the finished session's (%u, current %u)", h_confirm_gen,
          link_pairing_session_generation());
    CHECK(h_terminated == terminated, "the exact pairing_client_finished dropped the link");
}

/* A delayed disconnect (a dismissed prompt's, a failed hello's) drops the link that was up when it was asked for,
 * after its delay; a phone that connected during it (the old link gone, NimBLE handing out the same handle again)
 * keeps its link. */
static void h_reconnect(void) {
    h_disconnect();
    h_connect();
}

static void scenario_delayed_disconnect(void) {
    h_boot(false);
    h_connect();
    int terminated = h_terminated;
    ble_server_delayed_disconnect(100);
    CHECK(h_terminated == terminated + 1, "the link it was asked for stayed up");
    h_reconnect();
    terminated = h_terminated;
    h_during_delay = h_reconnect;   /* that link drops and a new phone connects within the 100 ms */
    ble_server_delayed_disconnect(100);
    CHECK(h_during_delay == NULL, "no delay ran");
    CHECK(h_terminated == terminated, "the phone that connected since was dropped");
    h_disconnect();
    terminated = h_terminated;
    ble_server_delayed_disconnect(100);   /* no link up: nothing to drop, now or for the next one */
    h_connect();
    CHECK(h_terminated == terminated, "a link that connected after the ask was dropped");
}

/* A dismiss during a takeover's hello ends that session from its own task and drops the link that carried it, 100 ms
 * on (app.c, ble_server_end_pairing_session). The task is preempted right after the session ends, and meanwhile that
 * link goes and a new phone connects (NimBLE handing out the same handle again): the new phone keeps its link. */
static void scenario_end_session_vs_replacement(void) {
    h_boot(false);
    h_connect();
    h_hello();
    uint32_t session = link_pairing_session_generation();
    int terminated = h_terminated;
    TickType_t asked = xTaskGetTickCount();
    CHECK(ble_server_end_pairing_session(session, 100), "the current session wasn't ended");
    CHECK(link_pairing_session_generation() == 0, "the session is still up");
    CHECK(h_terminated == terminated + 1 && h_terminated_at - asked == 100,
          "its own link: %d drop(s), %u ms on", h_terminated - terminated, (unsigned)(h_terminated_at - asked));
    h_reconnect();
    h_hello();
    session = link_pairing_session_generation();
    terminated = h_terminated;
    h_after_session_reset = h_reconnect;   /* that link drops and a new phone connects before the drop is asked */
    CHECK(ble_server_end_pairing_session(session, 100), "the current session wasn't ended");
    CHECK(h_after_session_reset == NULL, "the session was never reset");
    CHECK(h_terminated == terminated, "the phone that connected after the session ended was dropped");
    h_hello();
    terminated = h_terminated;
    CHECK(!ble_server_end_pairing_session(session, 100), "a session long gone was ended");
    CHECK(h_terminated == terminated && link_pairing_session_generation() != 0,
          "ending a session long gone dropped the link or ended the one up now");
}

/* The dismissing task preempted right after the session ends: that link drops, a new phone connects (the same
 * handle again) and its first write is refused, so its own drop is on the way, 300 ms after that write. */
static TickType_t h_refused_at;
static void h_reconnect_and_refuse(void) {
    h_reconnect();
    h_refused_at = xTaskGetTickCount();
    h_send("{\"action\":\"pairing_encrypted\"}");
}

/* A dismiss's drop asked for a link already gone (ble_server_end_pairing_session read it before it was preempted)
 * never takes over the drop of the phone that connected since: that phone's refused write still drops it, at its
 * own 300 ms. */
static void scenario_stale_ask_vs_newer_drop(void) {
    h_boot(false);
    h_connect();
    h_hello();
    uint32_t session = link_pairing_session_generation();
    int terminated = h_terminated;
    h_hold_tasks = true;   /* the drops' wait still on its way when the dismiss asks */
    h_after_session_reset = h_reconnect_and_refuse;
    CHECK(ble_server_end_pairing_session(session, 100), "the current session wasn't ended");
    CHECK(h_after_session_reset == NULL, "the session was never reset");
    h_run_held();
    CHECK(h_terminated - terminated == 1 && h_terminated_at - h_refused_at == 300,
          "the new phone's own drop: %d, %u ms after its refused write", h_terminated - terminated,
          (unsigned)(h_terminated_at - h_refused_at));
}

/* Malformed pairing_encrypted writes on one link, no session needed: each is answered, and all of them share one
 * delayed disconnect: one worker, one NPL event, one drop, at the first write's time and never later; the next link's
 * malformed write gets its own. */
static void scenario_malformed_burst(void) {
    h_boot(false);
    h_connect();
    h_drain();
    int terminated = h_terminated, tasks = h_dc_tasks, posts = h_posts, held = h_events_taken;
    h_hold_tasks = true;   /* the drop's worker still in its 300 ms while the writes come */
    TickType_t first = xTaskGetTickCount();
    for (int i = 0; i < 20; i++) {
        if (i == 10) atomic_fetch_add(&h_ticks, 150);   /* the rest of the writes 150 ms on */
        h_send("{\"action\":\"pairing_encrypted\"}");
        h_msg_t m;
        CHECK(h_reply(&m) && strcmp(m.text, "error_pairing_decrypt") == 0, "malformed write %d wasn't answered", i);
    }
    CHECK(h_dc_tasks - tasks == 1, "20 malformed writes started %d delayed disconnects", h_dc_tasks - tasks);
    CHECK(h_terminated == terminated, "the link dropped before its delay");
    h_run_held();
    CHECK(h_posts - posts == 1, "20 malformed writes posted %d NPL events", h_posts - posts);
    CHECK(h_late_takes == 0, "the drops took %d NPL block(s) from the host's pool", h_late_takes);
    CHECK(h_terminated - terminated == 1, "20 malformed writes dropped the link %d times", h_terminated - terminated);
    CHECK(h_terminated_at - first == 300, "the drop came %u ms after the first write, not at its 300 ms",
          (unsigned)(h_terminated_at - first));
    CHECK(h_events_taken == held, "%d NPL block(s) held since the start", h_events_taken);
    h_disconnect();   /* the drop's own disconnect */
    h_connect();
    terminated = h_terminated;
    h_send("{\"action\":\"pairing_encrypted\"}");
    CHECK(h_terminated - terminated == 1, "the next link's malformed write didn't drop it");
    /* A link gone before its drop, and the next one's malformed write within that wait: the wait goes on, to the
     * new link's own 300 ms, and drops that link. */
    h_disconnect();
    h_connect();
    terminated = h_terminated;
    tasks = h_dc_tasks;
    h_hold_tasks = true;
    h_send("{\"action\":\"pairing_encrypted\"}");
    h_disconnect();
    atomic_fetch_add(&h_ticks, 100);
    h_connect();
    first = xTaskGetTickCount();
    h_send("{\"action\":\"pairing_encrypted\"}");
    h_run_held();
    CHECK(h_dc_tasks - tasks == 1, "a wait already on its way, and %d started", h_dc_tasks - tasks);
    CHECK(h_terminated - terminated == 1 && h_terminated_at - first == 300,
          "the new link's drop: %d, %u ms after its write", h_terminated - terminated,
          (unsigned)(h_terminated_at - first));
    CHECK(h_events_taken == held && h_late_takes == 0, "%d NPL block(s) held since the start, %d taken since",
          h_events_taken, h_late_takes);
}

/* The stack back up after a stop (ble.power on): the same GATT table again. */
static void h_restart(void) {
    h_ntables = 0;
    h_next_handle = 0x10;
    ble_server_start(H_NAME, &h_callbacks);
    h_start_blocks = h_events_taken;
    ble_server_begin_advertising();
    h_host_synced();
    const struct ble_gatt_chr_def *tx = h_link_chr(BLE_GATT_CHR_F_NOTIFY);
    if (tx) h_tx_handle = *tx->val_handle;
}

static void h_power_off(void) { CHECK(ble_server_power_off(), "BLE didn't stop"); }

/* Another task stops the stack (ble.power off, the post-setup shutdown) while this one is posting: it gets up to
 * 300 ms to finish, and is let go as soon as it has (or, when it waits for the post, at the end of them). */
static pthread_t h_stopper;
static atomic_bool h_stopped;
static void *h_stopper_main(void *arg) {
    (void)arg;
    h_power_off();
    atomic_store(&h_stopped, true);
    return NULL;
}
static void h_stop_from_another_task(void) {
    atomic_store(&h_stopped, false);
    CHECK(pthread_create(&h_stopper, NULL, h_stopper_main, NULL) == 0, "no stopping task");
    for (int i = 0; i < 300 && !atomic_load(&h_stopped); i++) {
        struct timespec t = { 0, 1000000L };
        nanosleep(&t, NULL);
    }
}

static void h_check_no_late_post(const char *when) {
    CHECK(atomic_load(&h_late_npl) == 0, "%s: %d NimBLE event call(s) after nimble_port_stop()", when,
          atomic_load(&h_late_npl));
    CHECK(h_lost_events == 0, "%s: %d event(s) left in the queue the stop freed", when, h_lost_events);
    int held = ble_server_is_started() ? h_start_blocks : 0;   /* a running ble_server holds what it took at its start */
    CHECK(atomic_load(&h_events_taken) == held, "%s: %d event block(s) held, %d expected", when,
          atomic_load(&h_events_taken), held);
    CHECK(pthread_mutex_trylock(&s_dc_lock->mutex) == 0, "%s: the post lock is still held", when);
    pthread_mutex_unlock(&s_dc_lock->mutex);
    atomic_store(&h_late_npl, 0);
    h_lost_events = 0;
}

/* A delayed disconnect or a pairing session's drop being posted while the stack stops: the post is in the host's
 * queue ahead of the stop and runs there, or it's dropped with no NimBLE call; nothing reaches NimBLE after
 * nimble_port_stop(), the lock is free, and a drop asked after the next start comes as before. */
static void scenario_post_vs_shutdown(void) {
    h_boot(false);
    h_connect();

    /* The drop's task has decided to post, and the stack stops before its event goes out. */
    h_hold_tasks = true;
    ble_server_delayed_disconnect(300);
    atomic_fetch_add(&h_ticks, 300);
    h_after_posted_give = h_power_off;
    h_run_held();
    CHECK(h_after_posted_give == NULL, "the drop wasn't posted");
    CHECK(!ble_server_is_started(), "BLE still up");
    h_check_no_late_post("stopped as the drop was posted");

    /* The stack stops from another task while the drop's event is being posted. */
    h_restart();
    h_connect();
    h_hold_tasks = true;
    ble_server_delayed_disconnect(300);
    atomic_fetch_add(&h_ticks, 300);
    h_on_post = h_stop_from_another_task;
    h_run_held();
    pthread_join(h_stopper, NULL);
    CHECK(!ble_server_is_started(), "BLE still up");
    h_check_no_late_post("stopped while the drop was being posted");

    /* The same for a pairing session's drop (app.c's setup failures and timeouts, from their own tasks). */
    h_restart();
    h_connect();
    h_on_post = h_stop_from_another_task;
    ble_server_disconnect_pairing_session(7);
    pthread_join(h_stopper, NULL);
    CHECK(!ble_server_is_started(), "BLE still up");
    h_check_no_late_post("stopped while a pairing session's drop was being posted");

    /* Asked while the stack is stopping, or once it's stopped: dropped, no NimBLE call. */
    h_restart();
    h_connect();
    h_hold_tasks = true;
    ble_server_delayed_disconnect(300);
    atomic_fetch_add(&h_ticks, 300);
    int posts = atomic_load(&h_posts), terminated = h_terminated;
    h_during_delay = h_run_held;   /* the stop's wait for its terminate: the drop's task wakes */
    h_power_off();
    CHECK(h_during_delay == NULL, "the stop didn't wait for its terminate");
    ble_server_disconnect_pairing_session(7);
    CHECK(atomic_load(&h_posts) == posts, "%d event(s) posted while stopping or stopped",
          atomic_load(&h_posts) - posts);
    CHECK(h_terminated == terminated + 1, "the link: %d terminate(s), only the stop's own one expected",
          h_terminated - terminated);
    h_check_no_late_post("asked while stopping or stopped");

    /* The next start: one drop, at its time. */
    h_restart();
    h_connect();
    terminated = h_terminated;
    int tasks = h_dc_tasks;
    TickType_t first = xTaskGetTickCount();
    ble_server_delayed_disconnect(300);
    CHECK(h_dc_tasks - tasks == 1 && h_terminated - terminated == 1 && h_terminated_at - first == 300,
          "after a restart: %d wait(s), %d drop(s), %u ms on", h_dc_tasks - tasks, h_terminated - terminated,
          (unsigned)(h_terminated_at - first));
    h_check_no_late_post("after a restart");
}

/* The host held up in a long event (its queue backed up), as the application's tasks end pairing sessions. */
static bool h_holding;
static void h_hold_run(struct ble_npl_event *ev) {
    (void)ev;
    pthread_mutex_lock(&h_queue_lock);
    while (h_holding) pthread_cond_wait(&h_queue_cond, &h_queue_lock);
    pthread_mutex_unlock(&h_queue_lock);
}
static struct ble_npl_event h_hold_event = { .fn = h_hold_run };

static void h_host_hold(void) {
    pthread_mutex_lock(&h_queue_lock);
    h_holding = true;
    h_queue_push(&h_hold_event);
    pthread_mutex_unlock(&h_queue_lock);
}

static void h_host_release(void) {
    pthread_mutex_lock(&h_queue_lock);
    h_holding = false;
    pthread_cond_broadcast(&h_queue_cond);
    pthread_mutex_unlock(&h_queue_lock);
    h_host_sync();
}

/* Events on the host's queue that run fn. */
static int h_queued_running(ble_npl_event_fn *fn) {
    pthread_mutex_lock(&h_queue_lock);
    int n = 0;
    for (int i = 0; i < h_nqueue; i++) n += h_queue[i]->fn == fn;
    pthread_mutex_unlock(&h_queue_lock);
    return n;
}

/* NimBLE's NPL events come from one finite pool shared with the host (an empty pool asserts). ble_server takes its
 * blocks once, at the start, and none while the host runs, however many ask: with the host held up, 20 asks to end
 * the session up, a newer session's, and a late one for the older session queue one event, and when the host gets to
 * it the newer session ends and its link drops once. Stopped, the blocks go back; started again, an ask still works. */
static void scenario_npl_budget(void) {
    h_boot(false);
    int at_start = h_events_taken, late = h_late_takes;
    h_connect();
    h_hello();
    uint32_t older = link_pairing_session_generation();
    int terminated = h_terminated;
    h_host_hold();
    for (int i = 0; i < 20; i++) ble_server_disconnect_pairing_session(older);
    char *ready = NULL;
    link_pairing_handle_client_hello(NULL, &ready);   /* a newer session, as a takeover's hello makes one */
    free(ready);
    uint32_t newer = link_pairing_session_generation();
    ble_server_disconnect_pairing_session(newer);
    ble_server_disconnect_pairing_session(older);   /* late */
    int queued = h_queued_running(disconnect_pairing_session_event);
    h_host_release();
    CHECK(queued == 1, "22 asks to end a session queued %d NPL events", queued);
    CHECK(h_late_takes == late, "the asks took %d NPL block(s) from the host's pool while it ran",
          h_late_takes - late);
    CHECK(newer != older && link_pairing_session_generation() == 0, "the newer session is still up");
    CHECK(h_terminated - terminated == 1, "the link dropped %d time(s)", h_terminated - terminated);
    CHECK(at_start == 2 && h_events_taken == at_start,
          "ble_server took %d NPL block(s) at the start (its two events) and holds %d", at_start, h_events_taken);
    h_power_off();
    CHECK(h_events_taken == 0, "stopped, %d NPL block(s) never went back", h_events_taken);
    h_restart();
    h_connect();
    h_hello();
    terminated = h_terminated;
    ble_server_disconnect_pairing_session(link_pairing_session_generation());
    h_host_sync();
    CHECK(h_terminated - terminated == 1 && link_pairing_session_generation() == 0,
          "after a restart: %d drop(s), session %s", h_terminated - terminated,
          link_pairing_session_generation() ? "still up" : "ended");
    CHECK(h_events_taken == at_start && h_late_takes == late, "after a restart: %d block(s) held, %d taken late",
          h_events_taken, h_late_takes - late);
}

/* ota, device.ota and unpair: plaintext gets error_encryption_required; decrypted, they wait for the press
 * (error_pairing_confirm_required); only decrypted on a confirmed session do they run. */
static void scenario_sensitive_gate(void) {
    static const char *const commands[] = {
        "{\"action\":\"ota\",\"url\":\"https://ota.example/fw.bin\"}",
        "{\"action\":\"device.ota\",\"url\":\"https://ota.example/fw.bin\",\"force\":true}",
        "{\"action\":\"unpair\"}",
    };
    h_msg_t m;
    h_boot(false);
    h_connect();
    for (size_t i = 0; i < 3; i++) {
        h_send(commands[i]);
        CHECK(h_reply(&m) && m.plain && strcmp(m.text, "error_encryption_required") == 0,
              "plaintext %s: answered \"%s\"", commands[i], m.text);
    }
    CHECK(h_ota_calls == 0 && h_unpair_calls == 0, "a plaintext command ran");

    h_hello();
    for (size_t i = 0; i < 3; i++) {
        h_send_encrypted(commands[i]);
        CHECK(h_reply(&m) && m.record && strcmp(m.text, "error_pairing_confirm_required") == 0,
              "unconfirmed %s: answered \"%s\"", commands[i], m.text);
    }
    CHECK(h_ota_calls == 0 && h_unpair_calls == 0, "a command ran before the press");

    h_confirm();
    h_send(commands[1]);
    h_send(commands[2]);
    CHECK(h_ota_calls == 0 && h_unpair_calls == 0, "a plaintext command ran on the confirmed link");
    h_send_encrypted(commands[1]);
    CHECK(h_ota_calls == 1 && strcmp(h_ota_url, "https://ota.example/fw.bin") == 0 && h_ota_force,
          "the confirmed device.ota didn't start the update (%d, \"%s\")", h_ota_calls, h_ota_url);
    h_send_encrypted(commands[2]);
    CHECK(h_unpair_calls == 1, "the confirmed unpair didn't unpair");
}

/* provision_v2's "auth": the network's kind as the app names it, none when it sends none (or null). A name this
 * firmware doesn't know, or a value that isn't a string, reaches the setup as a kind it can't join (refused there),
 * never as none, which would let the device's own scan decide. */
static void scenario_provision_auth(void) {
    static const struct {
        const char *field;
        wifi_known_auth_t auth;
    } cases[] = {
        { "", WIFI_KNOWN_AUTH_UNKNOWN },
        { ",\"auth\":\"open\"", WIFI_KNOWN_AUTH_OPEN },
        { ",\"auth\":\"owe\"", WIFI_KNOWN_AUTH_OWE },
        { ",\"auth\":\"psk\"", WIFI_KNOWN_AUTH_PSK },
        { ",\"auth\":\"sae\"", WIFI_KNOWN_AUTH_SAE },
        { ",\"auth\":\"eap\"", WIFI_KNOWN_AUTH_UNSUPPORTED },
        { ",\"auth\":\"OPEN\"", WIFI_KNOWN_AUTH_UNSUPPORTED },
        { ",\"auth\":1", WIFI_KNOWN_AUTH_UNSUPPORTED },
        { ",\"auth\":null", WIFI_KNOWN_AUTH_UNKNOWN },          /* null: none, as absent */
        { ",\"Auth\":\"open\"", WIFI_KNOWN_AUTH_UNKNOWN },     /* names are case-sensitive */
    };
    h_boot(false);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char command[256];
        snprintf(command, sizeof(command),
                 "{\"action\":\"provision_v2\",\"ssid\":\"home\",\"password\":\"\",\"access_token\":\"a\","
                 "\"refresh_token\":\"r\",\"token_type\":\"device\"%s}", cases[i].field);
        h_connect();
        h_hello();
        h_confirm();
        int calls = h_provision_calls;
        h_provision_auth = (wifi_known_auth_t)-1;
        h_send_encrypted(command);
        CHECK(h_provision_calls == calls + 1, "%s: no setup", command);
        CHECK(h_provision_auth == cases[i].auth, "%s: auth %d, expected %d", command, (int)h_provision_auth,
              (int)cases[i].auth);
        h_disconnect();
    }
}


/* provision_v2's preferred_vm_id reaches the application as sent when it is a VM id, and as "" otherwise (absent,
 * not a string, a space, too long): a hint never refuses the setup. */
static void scenario_preferred_vm(void) {
#define H_PROVISION_BASE "{\"action\":\"provision_v2\",\"ssid\":\"home\",\"password\":\"pw\"," \
                         "\"access_token\":\"a\",\"refresh_token\":\"r\",\"token_type\":\"device\""
#define H_ID64 "4e024627-69ec-4c83-a7fa-9ff8b8d73c61-0123456789abcdef0123456789a"
    static const struct {
        const char *json;
        const char *expect;
    } cases[] = {
        { H_PROVISION_BASE ",\"preferred_vm_id\":\"4e024627-69ec-4c83-a7fa-9ff8b8d73c61\"}",
          "4e024627-69ec-4c83-a7fa-9ff8b8d73c61" },
        { H_PROVISION_BASE ",\"preferred_vm_id\":\"" H_ID64 "\"}", H_ID64 },
        { H_PROVISION_BASE "}", "" },
        { H_PROVISION_BASE ",\"preferred_vm_id\":\"\"}", "" },
        { H_PROVISION_BASE ",\"preferred_vm_id\":42}", "" },
        { H_PROVISION_BASE ",\"preferred_vm_id\":\"vm one\"}", "" },
        { H_PROVISION_BASE ",\"preferred_vm_id\":\"" H_ID64 "x\"}", "" },
    };
    _Static_assert(sizeof(H_ID64) - 1 == DEVICE_KEY_VM_ID_MAX, "H_ID64 is the longest id");
    h_boot(false);
    h_connect();
    h_hello();
    h_confirm();
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        h_provision_calls = 0;
        h_provision_vm[0] = '\0';
        h_send_encrypted(cases[i].json);
        CHECK(h_provision_calls == 1, "case %zu: provision ran %d times", i, h_provision_calls);
        CHECK(strcmp(h_provision_vm, cases[i].expect) == 0, "case %zu: preferred VM \"%s\", wanted \"%s\"", i,
              h_provision_vm, cases[i].expect);
        h_drain();
    }
#undef H_ID64
#undef H_PROVISION_BASE
}

#define H_RACE_STATUS "wifi_connecting"
#define H_RACE_JSON "{\"networks\":[{\"ssid\":\"home\",\"rssi\":-40}]}"
static uint32_t h_race_generation;
static bool h_json_sent;

static void *h_status_thread(void *arg) {
    ble_server_send_status(H_RACE_STATUS);
    return NULL;
}

static void *h_json_thread(void *arg) {
    h_json_sent = ble_server_send_encrypted_json(H_RACE_JSON, h_race_generation);
    return NULL;
}

/* Two producers, an encrypted status and an encrypted JSON reply, each started while the other is between taking
 * its record's counter and sending its chunks: the records leave whole, in counter order. */
static void scenario_tx_order(void) {
    h_mtu = 64;   /* each record takes several chunks */
    h_boot(false);
    h_connect();
    h_hello();
    h_record_pad = 80;
    h_race_generation = link_pairing_session_generation();
    for (int first_json = 0; first_json < 2; first_json++) {
        size_t start = h_wire_mark();
        pthread_mutex_lock(&h_wire_lock);
        h_race_armed = true;
        h_race_entered = h_race_chunk_waited = false;
        pthread_mutex_unlock(&h_wire_lock);
        h_json_sent = false;
        pthread_t a, b;
        pthread_create(&a, NULL, first_json ? h_json_thread : h_status_thread, NULL);
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_sec += 5;
        pthread_mutex_lock(&h_wire_lock);
        while (!h_race_entered) {
            if (pthread_cond_timedwait(&h_wire_cond, &h_wire_lock, &until) == ETIMEDOUT) break;
        }
        bool entered = h_race_entered;
        pthread_mutex_unlock(&h_wire_lock);
        CHECK(entered, "the first sender took no counter");
        pthread_create(&b, NULL, first_json ? h_status_thread : h_json_thread, NULL);
        pthread_join(a, NULL);
        pthread_join(b, NULL);
        pthread_mutex_lock(&h_wire_lock);
        h_race_armed = false;
        pthread_mutex_unlock(&h_wire_lock);

        CHECK(h_json_sent, "the JSON reply wasn't sent");
        size_t pos = start;
        h_msg_t m;
        int records = 0, statuses = 0, jsons = 0;
        unsigned long long last = 0;
        while (h_next_msg(&pos, &m)) {
            CHECK(!m.garbled, "%s first: records interleaved on the wire", first_json ? "JSON" : "status");
            if (m.garbled) break;
            CHECK(m.record, "%s first: a plaintext message", first_json ? "JSON" : "status");
            CHECK(m.counter > last, "%s first: record %llu after record %llu", first_json ? "JSON" : "status",
                  m.counter, last);
            last = m.counter;
            records++;
            statuses += strcmp(m.field, "status") == 0 && strcmp(m.text, H_RACE_STATUS) == 0;
            jsons += strcmp(m.field, "json") == 0 && strcmp(m.text, H_RACE_JSON) == 0;
        }
        CHECK(records == 2 && statuses == 1 && jsons == 1, "%s first: %d records, %d status, %d JSON",
              first_json ? "JSON" : "status", records, statuses, jsons);
    }
}

static bool h_safe_name(const char *name) {
    size_t n = strlen(name), tail = strlen(H_TAIL);
    return strncmp(name, "SAFE-", 5) == 0 && n > tail && strcmp(name + n - tail, H_TAIL) == 0
           && !strstr(name, "MuseGadget");
}

/* Every advertisement so far was SAFE's identity: its name, no service UUID, no Link flags. */
static void h_check_only_safe_advertised(void) {
    CHECK(h_nadvs > 0, "SAFE never advertised");
    for (int i = 0; i < h_nadvs; i++) {
        CHECK(h_safe_name(h_advs[i].name) && h_advs[i].uuids == 0 && h_advs[i].mfg_len == 0,
              "advertisement %d: name \"%s\", %d service UUIDs, %d bytes of manufacturer data", i, h_advs[i].name,
              h_advs[i].uuids, h_advs[i].mfg_len);
    }
}

/* SAFE advertises from a static random address, set before advertising starts. */
static void h_check_static_random(void) {
    h_check_only_safe_advertised();
    for (int i = 0; i < h_nadvs; i++) {
        const h_adv_t *a = &h_advs[i];
        CHECK(a->own == BLE_OWN_ADDR_RANDOM, "advertisement %d from the public address", i);
        CHECK((a->addr[5] & 0xc0) == 0xc0, "advertisement %d: %02x:%02x:..., not a static random address", i,
              (unsigned)a->addr[5], (unsigned)a->addr[4]);
        CHECK(memcmp(a->addr, h_public, sizeof(h_public)) != 0, "advertisement %d: the public address", i);
        CHECK(h_rnd_seq != 0 && h_rnd_seq < a->seq, "advertisement %d started before its address was set", i);
    }
    CHECK(!ble_server_muse_gatt_refused(), "the GATT refused on a random address");
}

/* A normal boot, for contrast: the Muse identity, from the public address, and Link writes taken. */
static void scenario_normal_identity(void) {
    h_boot(false);
    CHECK(h_nadvs > 0, "nothing advertised");
    if (h_nadvs > 0) {
        const h_adv_t *a = &h_advs[h_nadvs - 1];
        CHECK(a->own == BLE_OWN_ADDR_PUBLIC && strcmp(a->name, H_NAME) == 0 && a->uuids > 0,
              "advertised \"%s\" with %d service UUIDs from %s", a->name, a->uuids,
              a->own == BLE_OWN_ADDR_PUBLIC ? "the public address" : "a random address");
    }
    CHECK(!ble_server_muse_gatt_refused(), "a normal boot refuses the Muse GATT");
    h_connect();
    CHECK(h_send("{\"action\":\"pairing_client_hello\"}") == 0 && h_hello_calls == 1, "the Link write wasn't taken");
}

static void scenario_safe_random(void) {
    h_boot(true);
    h_check_static_random();
    h_connect();
    CHECK(h_send("{\"action\":\"pairing_client_hello\"}") == 0 && h_hello_calls == 1,
          "the Link write wasn't taken on SAFE's random address");
}

/* The derived address refused: another random one. */
static void scenario_safe_second_random(void) {
    h_set_rnd_refusals = 1;
    h_boot(true);
    h_check_static_random();
}

/* No random address at all, or none that advertises: the public address, as SAFE, with the Muse GATT refused. */
static void h_check_public_fallback(void) {
    h_check_only_safe_advertised();
    CHECK(h_nadvs > 0 && h_advs[h_nadvs - 1].own == BLE_OWN_ADDR_PUBLIC, "not advertising from the public address");
    CHECK(ble_server_muse_gatt_refused(), "the Muse GATT served on the public address");
}

static void scenario_safe_public(void) {
    h_set_rnd_refusals = 1000;
    h_boot(true);
    h_check_public_fallback();
}

static void scenario_safe_no_random(void) {
    h_set_rnd_refusals = 1;
    h_gen_rnd_fails = true;
    h_boot(true);
    h_check_public_fallback();
}

static void scenario_safe_adv_refused(void) {
    h_adv_random_fails = true;
    h_boot(true);
    h_check_public_fallback();
}

/* SAFE on the public address: the Link write callback refuses every write and nothing reaches dispatch. */
static void scenario_safe_link_write(void) {
    h_set_rnd_refusals = 1000;
    h_boot(true);
    CHECK(ble_server_muse_gatt_refused(), "not on the public-address fallback");
    h_connect();
    size_t wire = h_wire_mark();
    static const char hello[] = "{\"action\":\"pairing_client_hello\"}";
    uint8_t chunk[3 + sizeof(hello)] = { CHUNK_MAGIC, 0, 1 };
    memcpy(chunk + CHUNK_HEADER_BYTES, hello, sizeof(hello) - 1);
    CHECK(h_send(hello) == BLE_ATT_ERR_INSUFFICIENT_AUTHOR, "the hello's write wasn't refused");
    CHECK(h_write(chunk, CHUNK_HEADER_BYTES + sizeof(hello) - 1) == BLE_ATT_ERR_INSUFFICIENT_AUTHOR,
          "the chunked hello wasn't refused");
    CHECK(h_send("{\"action\":\"unpair\"}") == BLE_ATT_ERR_INSUFFICIENT_AUTHOR, "the unpair's write wasn't refused");
    CHECK(h_hello_calls == 0, "a refused write reached pairing");
    CHECK(h_unpair_calls == 0 && link_pairing_session_generation() == 0, "a refused write did something");
    CHECK(h_wire_mark() == wire, "a refused write was answered");
}

/* A setup marker that can't be read (config_setup_t): no setup is offered or started. Nothing advertises Link setup,
 * and a hello is refused in plaintext before pairing sees it; once the marker reads unset, a hello is taken. */
static void scenario_unknown_marker(void) {
    h_setup = CONFIG_SETUP_UNKNOWN;
    h_boot(false);
    CHECK(!s_adv_link, "Link setup advertised on a marker that can't be read");
    h_connect();
    h_drain();
    h_send("{\"action\":\"pairing_client_hello\"}");
    h_msg_t m;
    CHECK(h_reply(&m) && m.plain && strcmp(m.text, "error_pairing_unavailable") == 0,
          "the hello's answer: \"%s\"", m.text);
    CHECK(h_hello_calls == 0 && link_pairing_session_generation() == 0, "a hello reached pairing");
    h_setup = CONFIG_SETUP_UNSET;
    h_send("{\"action\":\"pairing_client_hello\"}");
    CHECK(h_hello_calls == 1, "the hello on an unset marker didn't reach pairing");
    h_disconnect();
    CHECK(s_adv_link, "Link setup not advertised once the marker reads unset");
}

int main(int argc, char **argv) {
    static const struct {
        const char *name;
        void (*run)(void);
    } scenarios[] = {
        { "client_finished", scenario_client_finished },
        { "delayed_disconnect", scenario_delayed_disconnect },
        { "malformed_burst", scenario_malformed_burst },
        { "post_vs_shutdown", scenario_post_vs_shutdown },
        { "end_session_vs_replacement", scenario_end_session_vs_replacement },
        { "stale_ask_vs_newer_drop", scenario_stale_ask_vs_newer_drop },
        { "sensitive_gate", scenario_sensitive_gate },
        { "preferred_vm", scenario_preferred_vm },
        { "tx_order", scenario_tx_order },
        { "normal_identity", scenario_normal_identity },
        { "safe_random", scenario_safe_random },
        { "safe_second_random", scenario_safe_second_random },
        { "safe_public", scenario_safe_public },
        { "safe_no_random", scenario_safe_no_random },
        { "safe_adv_refused", scenario_safe_adv_refused },
        { "safe_link_write", scenario_safe_link_write },
        { "provision_auth", scenario_provision_auth },
        { "unknown_marker", scenario_unknown_marker },
        { "npl_budget", scenario_npl_budget },
    };
    h_verbose = getenv("BLE_SERVER_HARNESS_LOG") != NULL;
    for (size_t i = 0; argc == 2 && i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
        if (strcmp(argv[1], scenarios[i].name) == 0) {
            scenarios[i].run();
            int failures = atomic_load(&h_failures);
            printf("%s: %s\n", argv[1], failures ? "FAILED" : "ok");
            return failures ? 1 : 0;
        }
    }
    fprintf(stderr, "usage: %s SCENARIO\n", argv[0]);
    return 2;
}
