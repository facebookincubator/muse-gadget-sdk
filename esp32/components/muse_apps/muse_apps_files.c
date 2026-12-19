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
 * The API's file_read and state_* groups: files on Muse's VM, through the VM
 * worker (muse_apps_vm.h). Reads are Range requests of at most a frame each
 * (muse_apps_vm_file_path()); a state file is written whole in one request
 * (the gadget's file write: PUT /api/gadget/files, or POST /fs/upload on the
 * device session over BLE), its body sent in pieces, so a save replaces the
 * last one or fails without leaving half a file.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "muse_apps_flash.h"
#include "muse_apps_priv.h"
#include "muse_apps_vm.h"
#include "muse_link.h"

static const char *TAG = "muse_apps_files";

#define READ_MAX (64 * 1024)        /* limits.read_bytes */
#define STATE_MAX (64 * 1024)       /* limits.state_bytes */
#define NAME_CHARS 32               /* limits.name_chars */
#define STATE_NAMES 32              /* state files one app can have */
#define PATH_CAP 256
#define PIECE_TIMEOUT_MS 15000
#define WRITE_TIMEOUT_MS 30000

/* ---- The app's state files this run, for state_bytes ----
 * There's no list or stat route, so the total counts the files this run
 * saved or loaded. Allocated with the first state call, freed with the app. */

typedef struct {
    char name[NAME_CHARS + 1];
    uint32_t size;      /* counted: the latest save in flight, else saved */
    uint32_t saved;     /* on the VM as far as known, NO_SIZE for no file */
    uint16_t saving;    /* saves in flight, which run in order */
} state_size_t;

#define NO_SIZE UINT32_MAX

static state_size_t *s_sizes;
static uint32_t s_sizes_gen;   /* moves when the app stops: its saves and loads still out don't count after */
static portMUX_TYPE s_sizes_mux = portMUX_INITIALIZER_UNLOCKED;

/* Under s_sizes_mux: name's entry, or a free one if make; NULL if none. */
static state_size_t *size_entry(const char *name, bool make)
{
    state_size_t *free_one = NULL;
    for (int i = 0; s_sizes && i < STATE_NAMES; i++) {
        if (!strcmp(s_sizes[i].name, name)) {
            return &s_sizes[i];
        }
        if (!free_one && !s_sizes[i].name[0]) {
            free_one = &s_sizes[i];
        }
    }
    if (make && free_one) {
        snprintf(free_one->name, sizeof(free_one->name), "%s", name);
        free_one->size = 0;
        free_one->saved = NO_SIZE;
        free_one->saving = 0;
        return free_one;
    }
    return NULL;
}

/* The table, made by the app's first state save or load (on its task, so a load
 * before any save counts too). False without memory. */
static bool sizes_ready(void)
{
    if (!s_sizes) {
        state_size_t *t = muse_apps_calloc(STATE_NAMES, sizeof(state_size_t));
        if (!t) {
            return false;
        }
        taskENTER_CRITICAL(&s_sizes_mux);
        if (!s_sizes) {
            s_sizes = t;
            t = NULL;
        }
        taskEXIT_CRITICAL(&s_sizes_mux);
        muse_apps_free(t);
    }
    return true;
}

/* Room for name at len bytes: 0, or GADGET_ERR_TOO_LARGE, ERR_LIMIT or
 * ERR_NO_MEMORY. It's counted as a save in flight (sizes_saved), and *prev
 * is the count it replaced (sizes_unsave). */
static int32_t sizes_take(const char *name, size_t len, uint32_t *prev)
{
    if (!sizes_ready()) {
        return GADGET_ERR_NO_MEMORY;
    }
    int32_t r = 0;
    taskENTER_CRITICAL(&s_sizes_mux);
    size_t total = 0;
    bool room = false;
    for (int i = 0; s_sizes && i < STATE_NAMES; i++) {
        bool other = s_sizes[i].name[0] && strcmp(s_sizes[i].name, name);
        total += other ? s_sizes[i].size : 0;
        room |= !other;   /* its own entry, or a free one */
    }
    if (total + len > STATE_MAX) {
        r = GADGET_ERR_TOO_LARGE;
    } else if (!room) {
        r = GADGET_ERR_LIMIT;
    } else {
        state_size_t *e = size_entry(name, true);
        *prev = e->size;
        e->size = (uint32_t)len;
        e->saving++;
    }
    taskEXIT_CRITICAL(&s_sizes_mux);
    return r;
}

/* Under s_sizes_mux: one save of e fewer in flight. Once none is left, the
 * count is what the VM has. */
static void sizes_settle(state_size_t *e)
{
    if (!--e->saving && e->saved == NO_SIZE) {
        e->name[0] = '\0';
    } else if (!e->saving) {
        e->size = e->saved;
    }
}

/* A save that ran (or was dropped) is done: ok, the VM has len bytes. A
 * failed one gives its quota back once no other of the name is in flight. */
static void sizes_saved(uint32_t gen, const char *name, bool ok, size_t len)
{
    taskENTER_CRITICAL(&s_sizes_mux);
    state_size_t *e = gen == s_sizes_gen ? size_entry(name, false) : NULL;
    if (e && e->saving) {
        e->saved = ok ? (uint32_t)len : e->saved;
        sizes_settle(e);
    }
    taskEXIT_CRITICAL(&s_sizes_mux);
}

/* A save refused before it went out: the count is back to prev, the last
 * accepted save's, or what the VM has. */
static void sizes_unsave(const char *name, uint32_t prev)
{
    taskENTER_CRITICAL(&s_sizes_mux);
    state_size_t *e = size_entry(name, false);
    if (e && e->saving) {
        e->size = prev;
        sizes_settle(e);
    }
    taskEXIT_CRITICAL(&s_sizes_mux);
}

/* A loaded file's size: any task. False if there's no room left to count it
 * (STATE_NAMES names), or the app has stopped. */
static bool sizes_note(uint32_t gen, const char *name, size_t len)
{
    taskENTER_CRITICAL(&s_sizes_mux);
    state_size_t *e = gen == s_sizes_gen ? size_entry(name, true) : NULL;
    if (e) {
        e->saved = (uint32_t)len;
        e->size = e->saving ? e->size : (uint32_t)len;
    }
    taskEXIT_CRITICAL(&s_sizes_mux);
    return e != NULL;
}

void muse_apps_files_stop(void)
{
    taskENTER_CRITICAL(&s_sizes_mux);
    state_size_t *t = s_sizes;
    s_sizes = NULL;
    s_sizes_gen++;
    taskEXIT_CRITICAL(&s_sizes_mux);
    muse_apps_free(t);
}

/* ---- Names and paths ---- */

static bool valid_name(const char *name)
{
    size_t n = name ? strlen(name) : 0;
    if (!n || n > NAME_CHARS || !strcmp(name, ".") || !strcmp(name, "..")) {
        return false;
    }
    for (const char *p = name; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.')) {
            return false;
        }
    }
    return true;
}

/* <gadget's folder>/state/<app>/<name>, with the app's name made safe for a
 * path (one from a file name may hold anything). */
static bool state_path(const char *name, char *out, size_t cap)
{
    char app[48];
    size_t k = 0;
    for (const char *p = muse_apps_name(); *p && k < sizeof(app) - 1; p++) {
        char c = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
                  c == '_' || c == '.';
        app[k++] = ok ? c : '_';
    }
    app[k] = '\0';
    if (!k || !strcmp(app, ".") || !strcmp(app, "..")) {
        snprintf(app, sizeof(app), "app");
    }
    int n = snprintf(out, cap, "%s/state/%s/%s", muse_apps_device_dir(), app, name);
    return n > 0 && (size_t)n < cap;
}

/* ---- Reads: file_read and state_load ---- */

typedef struct {
    int32_t op;
    bool state;                 /* state_load: a file larger than the buffer is ERR_TOO_LARGE */
    uint32_t gen;               /* state_load: the app's, for its size */
    char name[NAME_CHARS + 1];
    size_t offset, want;
    char path[PATH_CAP];
} read_job_t;

static void read_run(void *arg)
{
    read_job_t *j = arg;
    size_t ask = j->want + (j->state ? 1 : 0);   /* one byte more tells a state file too large */
    uint8_t *buf = heap_caps_malloc(ask, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *url = muse_apps_vm_file_path(j->path);
    size_t piece_max = muse_link_req_max_body();
    size_t have = 0;
    int status = 0;
    int32_t result = buf && url ? 0 : GADGET_ERR_NO_MEMORY;
    while (!result && have < ask) {
        size_t piece = ask - have < piece_max ? ask - have : piece_max;
        char range[48];
        snprintf(range, sizeof(range), "bytes=%u-%u", (unsigned)(j->offset + have),
                 (unsigned)(j->offset + have + piece - 1));
        muse_apps_fetch_t f = {.verb = "GET", .path = url, .range = range, .reply = buf + have,
                               .reply_cap = piece, .timeout_ms = PIECE_TIMEOUT_MS};
        status = muse_apps_vm_fetch(&f);
        if (status == 206) {
            have += f.reply_len;
            if (f.reply_len < piece) {
                break;   /* the end of the file */
            }
        } else if (status == 200 && j->offset == 0 && have == 0 && !f.reply_cut) {
            have = f.reply_len;   /* the VM sent the whole file, which fits */
            break;
        } else if (status == 416) {
            break;   /* at or past the end */
        } else if (status == 200) {
            ESP_LOGW(TAG, "%s: the VM ignored Range", url);
            result = f.reply_cut ? GADGET_ERR_TOO_LARGE : GADGET_ERR_FAILED;
        } else {
            result = muse_apps_vm_error(status);
        }
    }
    if (!result && j->state && have > j->want) {
        result = GADGET_ERR_TOO_LARGE;
    }
    if (!result && j->state && !sizes_note(j->gen, j->name, have)) {
        result = GADGET_ERR_LIMIT;   /* uncounted, it could take the app past state_bytes */
    }
    if (!result) {
        result = (int32_t)have;
    } else if (status != MUSE_APPS_VM_CANCELLED && !(j->state && result == GADGET_ERR_NOT_FOUND)) {
        muse_apps_log("%s %s: %s %d", j->state ? "state_load" : "file_read", j->state ? j->name : j->path,
                      status > 0 ? "HTTP" : "status", status);
    }
    if (result > 0) {
        muse_apps_op_finish(j->op, result, buf, have);   /* the runtime frees buf */
    } else {
        heap_caps_free(buf);
        muse_apps_op_finish(j->op, result, NULL, 0);
    }
    free(url);
    heap_caps_free(j);
}

static void read_drop(void *arg)
{
    read_job_t *j = arg;
    muse_apps_op_finish(j->op, GADGET_ERR_FAILED, NULL, 0);
    heap_caps_free(j);
}

static int32_t start_read(wasm_exec_env_t env, read_job_t *j, void *buf)
{
    int32_t op = muse_apps_op_begin(env, buf, (uint32_t)j->want);
    if (op < 0) {
        heap_caps_free(j);
        return op;
    }
    j->op = op;
    if (!muse_apps_vm_job(read_run, read_drop, j)) {
        heap_caps_free(j);
        muse_apps_op_finish(op, GADGET_ERR_NO_MEMORY, NULL, 0);
    }
    return op;
}

/* A path from "/": the gadget's own file, read on the store's reader task. */
static int32_t gadget_read(wasm_exec_env_t env, const char *path, int32_t offset, void *buf, uint32_t buf_size)
{
    char name[MUSE_APPS_FLASH_NAME_MAX];
    int32_t r = muse_apps_gadget_path(path, name, sizeof(name));
    if (r < 0) {
        return r;
    }
    uint32_t want = buf_size < READ_MAX ? buf_size : READ_MAX;
    int32_t op = muse_apps_op_begin(env, buf, want);
    if (op >= 0 && !muse_apps_store_file_read(name, (size_t)offset, want, op)) {
        muse_apps_op_finish(op, GADGET_ERR_BUSY, NULL, 0);
    }
    return op;
}

int32_t gadget_file_read(wasm_exec_env_t env, const char *path, int32_t offset, void *buf, uint32_t buf_size)
{
    if (offset < 0 || !buf || !buf_size) {
        return GADGET_ERR_ARG;
    }
    if (path && path[0] == '/') {
        return gadget_read(env, path, offset, buf, buf_size);
    }
    read_job_t *j = heap_caps_calloc(1, sizeof(*j), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!j) {
        return GADGET_ERR_NO_MEMORY;
    }
    int32_t r = muse_apps_vm_path(path, j->path, sizeof(j->path));
    if (r == 0 && !muse_link_req_ready()) {
        r = GADGET_ERR_OFFLINE;
    }
    if (r < 0) {
        heap_caps_free(j);
        return r;
    }
    j->offset = (size_t)offset;
    j->want = buf_size < READ_MAX ? buf_size : READ_MAX;
    return start_read(env, j, buf);
}

int32_t gadget_state_load(wasm_exec_env_t env, const char *name, void *buf, uint32_t buf_size)
{
    if (!valid_name(name) || !buf || !buf_size) {
        return GADGET_ERR_ARG;
    }
    if (!sizes_ready()) {   /* the loaded file's size counts against state_bytes */
        return GADGET_ERR_NO_MEMORY;
    }
    read_job_t *j = heap_caps_calloc(1, sizeof(*j), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!j) {
        return GADGET_ERR_NO_MEMORY;
    }
    if (!state_path(name, j->path, sizeof(j->path))) {
        heap_caps_free(j);
        return GADGET_ERR_ARG;
    }
    if (!muse_link_req_ready()) {
        heap_caps_free(j);
        return GADGET_ERR_OFFLINE;
    }
    j->state = true;
    j->gen = s_sizes_gen;   /* moves only on this task */
    snprintf(j->name, sizeof(j->name), "%s", name);
    j->want = buf_size < STATE_MAX ? buf_size : STATE_MAX;
    return start_read(env, j, buf);
}

/* ---- state_save: one PUT /api/gadget/files (POST /fs/upload on the device session over BLE) ---- */

typedef struct {
    int32_t op;
    char name[NAME_CHARS + 1];
    uint32_t gen;               /* the app's, for its quota */
    size_t data_len, len;
#if MUSE_LINK_GADGET_API
    char *route;                /* the PUT's path (muse_apps_vm_write_path) */
#else
    char content_type[MUSE_APPS_VM_UPLOAD_TYPE_CAP];
#endif
    char body[];                /* the request's body: the data, or (POST /fs/upload) its multipart form */
} save_job_t;

static void save_free(save_job_t *j)
{
#if MUSE_LINK_GADGET_API
    free(j->route);
#endif
    heap_caps_free(j);
}

/* On the worker, in order: still room for len bytes of name beside the other
 * files as the VM has them now, the loads and saves queued before it done
 * (sizes_take checked at queueing, with saves still to come counted). */
static bool sizes_room(uint32_t gen, const char *name, size_t len)
{
    taskENTER_CRITICAL(&s_sizes_mux);
    size_t total = len;
    for (int i = 0; gen == s_sizes_gen && s_sizes && i < STATE_NAMES; i++) {
        bool other = s_sizes[i].name[0] && strcmp(s_sizes[i].name, name);
        total += other && s_sizes[i].saved != NO_SIZE ? s_sizes[i].saved : 0;
    }
    taskEXIT_CRITICAL(&s_sizes_mux);
    return total <= STATE_MAX;
}

static void save_run(void *arg)
{
    save_job_t *j = arg;
    if (!sizes_room(j->gen, j->name, j->data_len)) {
        sizes_saved(j->gen, j->name, false, 0);
        muse_apps_op_finish(j->op, GADGET_ERR_TOO_LARGE, NULL, 0);
        save_free(j);
        return;
    }
#if MUSE_LINK_GADGET_API
    muse_apps_fetch_t f = {.verb = "PUT", .path = j->route, .json = true, .body = j->body, .body_len = j->len,
                           .content_type = "application/octet-stream", .timeout_ms = WRITE_TIMEOUT_MS};
#else
    muse_apps_fetch_t f = {.verb = "POST", .path = "/fs/upload", .json = true, .body = j->body,
                           .body_len = j->len, .content_type = j->content_type, .timeout_ms = WRITE_TIMEOUT_MS};
#endif
    int status = muse_apps_vm_fetch(&f);
    bool ok = status >= 200 && status < 300;
    /* Every write's status, so a refusal's cause shows (the error body is in the log too). */
    ESP_LOGI(TAG, "state_save %s: %s %d, %u bytes", j->name, status > 0 ? "HTTP" : "status", status,
             (unsigned)j->data_len);
    if (!ok && status != MUSE_APPS_VM_CANCELLED) {
        muse_apps_log("state_save %s: %s %d%s%s", j->name, status > 0 ? "HTTP" : "status", status,
                      f.error[0] ? ": " : "", f.error);
    }
    sizes_saved(j->gen, j->name, ok, j->data_len);
    muse_apps_op_finish(j->op, ok ? 0 : muse_apps_vm_error(status), NULL, 0);
    save_free(j);
}

static void save_drop(void *arg)
{
    save_job_t *j = arg;
    sizes_saved(j->gen, j->name, false, 0);
    muse_apps_op_finish(j->op, GADGET_ERR_FAILED, NULL, 0);
    save_free(j);
}

int32_t gadget_state_save(wasm_exec_env_t env, const char *name, const void *data, uint32_t data_len)
{
    if (!valid_name(name) || (!data && data_len)) {
        return GADGET_ERR_ARG;
    }
    if (data_len > STATE_MAX) {
        return GADGET_ERR_TOO_LARGE;
    }
    char path[PATH_CAP];
    if (!state_path(name, path, sizeof(path))) {
        return GADGET_ERR_ARG;
    }
    if (!muse_link_req_ready()) {
        return GADGET_ERR_OFFLINE;
    }
#if MUSE_LINK_GADGET_API
    save_job_t *j = heap_caps_malloc(sizeof(*j) + data_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *route = j ? muse_apps_vm_write_path(path) : NULL;
    if (!route) {
        heap_caps_free(j);
        return GADGET_ERR_NO_MEMORY;
    }
    j->route = route;
    if (data_len) {
        memcpy(j->body, data, data_len);
    }
    j->len = data_len;
#else
    size_t head = strlen(path) + MUSE_APPS_VM_UPLOAD_HEAD_EXTRA, tail = MUSE_APPS_VM_BOUNDARY_CAP + 8;
    save_job_t *j = heap_caps_malloc(sizeof(*j) + head + data_len + tail, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!j) {
        return GADGET_ERR_NO_MEMORY;
    }
    char boundary[MUSE_APPS_VM_BOUNDARY_CAP];
    muse_apps_vm_upload_type(j->content_type, sizeof(j->content_type), boundary, sizeof(boundary));
    size_t n = muse_apps_vm_upload_head(j->body, head, boundary, path);
    if (data_len) {
        memcpy(j->body + n, data, data_len);
    }
    n += data_len;
    n += muse_apps_vm_upload_tail(j->body + n, tail, boundary);
    j->len = n;
#endif
    j->data_len = data_len;
    snprintf(j->name, sizeof(j->name), "%s", name);
    j->gen = s_sizes_gen;   /* moves only on this task */
    uint32_t prev = 0;
    int32_t r = sizes_take(name, data_len, &prev);
    int32_t op = r ? r : muse_apps_op_begin(env, NULL, 0);
    if (op < 0) {
        if (!r) {
            sizes_unsave(name, prev);
        }
        save_free(j);
        return op;
    }
    j->op = op;
    if (!muse_apps_vm_job(save_run, save_drop, j)) {
        sizes_unsave(name, prev);
        save_free(j);
        muse_apps_op_finish(op, GADGET_ERR_NO_MEMORY, NULL, 0);
    }
    return op;
}
