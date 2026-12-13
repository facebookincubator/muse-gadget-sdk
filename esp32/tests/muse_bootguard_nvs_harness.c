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

/* components/muse_restart/muse_bootguard.c itself over an in-memory NVS whose set, erase and commit can fail
 * (tests/test_muse_bootguard.py). Changes reach storage at a commit that succeeds, as nvs_commit() promises; RTC
 * memory (the guard's record) and storage both outlast a "boot". The ESP-IDF headers it includes are empty
 * stand-ins: what it uses of them is here.
 *
 * One command a line, an answer for some:
 *   image <n>               the running image (its ELF SHA-256 is n repeated)
 *   fail <set|erase|commit> that NVS call fails from now on;  ok: none fails
 *   boot <reason> <intentional>   muse_bootguard_begin()  -> "boot <mode> <SAFE's why> <error lines logged>"
 *   healthy | lost          30 s up (the guard's own timer) | a running boot went unreachable
 *   reenable                muse_bootguard_reenable()  -> "reenable <result> <error lines logged>"
 *   reenable_from <trusted> muse_bootguard_reenable_from() -> the same */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CONFIG_MUSE_BOOTGUARD 1
#define RTC_NOINIT_ATTR
#define __NOINIT_ATTR

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
#define ESP_ERR_NVS_NOT_FOUND 0x1102

static int s_error_lines;
__attribute__((format(printf, 3, 4))) static void log_line(char level, const char *tag, const char *fmt, ...)
{
    if (level == 'E') {
        s_error_lines++;
    }
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "%c %s: ", level, tag);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}
#define ESP_LOGE(tag, ...) log_line('E', tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) log_line('W', tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) log_line('I', tag, __VA_ARGS__)

typedef struct {
    uint8_t app_elf_sha256[32];
} esp_app_desc_t;
static esp_app_desc_t s_image;
static const esp_app_desc_t *esp_app_get_description(void)
{
    return &s_image;
}

/* NVS: committed entries, and one open handle's pending changes. */
typedef int nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;
#define ENTRIES 4
typedef struct {
    bool used;
    char key[16];
    uint8_t value[32];
    size_t len;
} entry_t;
static entry_t s_stored[ENTRIES], s_pending[ENTRIES];
static bool s_fail_set, s_fail_erase, s_fail_commit;

static entry_t *find(entry_t *table, const char *key)
{
    for (int i = 0; i < ENTRIES; i++) {
        if (table[i].used && strcmp(table[i].key, key) == 0) {
            return &table[i];
        }
    }
    return NULL;
}
static esp_err_t nvs_flash_init(void)
{
    return ESP_OK;
}
static esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *h)
{
    (void)ns;
    (void)mode;
    memcpy(s_pending, s_stored, sizeof(s_pending));
    *h = 1;
    return ESP_OK;
}
static void nvs_close(nvs_handle_t h)
{
    (void)h;
}
static esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    (void)h;
    entry_t *e = find(s_pending, key);
    if (!e) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    if (*len < e->len) {
        return ESP_FAIL;
    }
    memcpy(out, e->value, e->len);
    *len = e->len;
    return ESP_OK;
}
static esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *value, size_t len)
{
    (void)h;
    if (s_fail_set || len > sizeof(s_pending[0].value) || strlen(key) >= sizeof(s_pending[0].key)) {
        return ESP_FAIL;
    }
    entry_t *e = find(s_pending, key);
    for (int i = 0; !e && i < ENTRIES; i++) {
        if (!s_pending[i].used) {
            e = &s_pending[i];
        }
    }
    if (!e) {
        return ESP_FAIL;
    }
    e->used = true;
    snprintf(e->key, sizeof(e->key), "%s", key);
    memcpy(e->value, value, len);
    e->len = len;
    return ESP_OK;
}
static esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    (void)h;
    if (s_fail_erase) {
        return ESP_FAIL;
    }
    entry_t *e = find(s_pending, key);
    if (!e) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    e->used = false;
    return ESP_OK;
}
static esp_err_t nvs_commit(nvs_handle_t h)
{
    (void)h;
    if (s_fail_commit) {
        return ESP_FAIL;
    }
    memcpy(s_stored, s_pending, sizeof(s_stored));
    return ESP_OK;
}

/* Time, timers and tasks: nothing here runs them. */
typedef struct {
    void (*callback)(void *);
    const char *name;
} esp_timer_create_args_t;
typedef const esp_timer_create_args_t *esp_timer_handle_t;
static int64_t esp_timer_get_time(void)
{
    return 0;
}
static esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *out)
{
    *out = args;
    return ESP_OK;
}
static esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t us)
{
    (void)t;
    (void)us;
    return ESP_OK;
}
#define pdMS_TO_TICKS(ms) (ms)
#define pdPASS 1
static void vTaskDelay(int ticks)
{
    (void)ticks;
}
static int xTaskCreate(void (*fn)(void *), const char *name, int stack, void *arg, int prio, void *handle)
{
    (void)fn;
    (void)name;
    (void)stack;
    (void)arg;
    (void)prio;
    (void)handle;
    return 0;
}
static void vTaskDelete(void *task)
{
    (void)task;
}
static void esp_restart(void)
{
    fprintf(stderr, "unexpected esp_restart()\n");
    abort();
}

#include "muse_bootguard.c"

/* The restart component: this boot's reset reason, as the driver says. */
static int s_reason;
static bool s_intentional;
int muse_restart_boot_reason(void)
{
    return s_reason;
}
bool muse_restart_boot_intentional(muse_restart_why_t *why, uint32_t *core)
{
    (void)why;
    (void)core;
    return s_intentional;
}
bool muse_restart_later(muse_restart_why_t why, int core, uint32_t delay_ms)
{
    (void)why;
    (void)core;
    (void)delay_ms;
    return true;
}
void muse_restart_soon(muse_restart_why_t why)
{
    (void)why;
}
bool muse_crashrec_last(char *out, size_t cap)
{
    (void)out;
    (void)cap;
    return false;
}

static const char *mode_name(muse_boot_mode_t mode)
{
    return mode == MUSE_BOOT_NORMAL ? "normal" : mode == MUSE_BOOT_SAFE ? "safe" : "other";
}

static const char *why_name(muse_boot_why_t why)
{
    switch (why) {
    case MUSE_BOOT_WHY_NONE: return "none";
    case MUSE_BOOT_WHY_FAILED_BOOTS: return "failed_boots";
    case MUSE_BOOT_WHY_CRASHES: return "crashes";
    case MUSE_BOOT_WHY_KEPT_OFF: return "kept_off";
    case MUSE_BOOT_WHY_LOST: return "lost";
    case MUSE_BOOT_WHY_BUTTON: return "button";
    }
    return "other";
}

int main(void)
{
    char line[128];
    while (fgets(line, sizeof(line), stdin)) {
        char op[16] = "";
        int a = 0, b = 0;
        int n = sscanf(line, "%15s %d %d", op, &a, &b);
        if (n < 1) {
            continue;
        }
        s_error_lines = 0;
        if (!strcmp(op, "image")) {
            memset(s_image.app_elf_sha256, a, sizeof(s_image.app_elf_sha256));
        } else if (!strcmp(op, "fail")) {
            char what[16] = "";
            sscanf(line, "%*s %15s", what);
            s_fail_set |= !strcmp(what, "set");
            s_fail_erase |= !strcmp(what, "erase");
            s_fail_commit |= !strcmp(what, "commit");
        } else if (!strcmp(op, "ok")) {
            s_fail_set = s_fail_erase = s_fail_commit = false;
        } else if (!strcmp(op, "boot") && n == 3) {
            s_reason = a;
            s_intentional = b;
            muse_boot_mode_t mode = muse_bootguard_begin();
            printf("boot %s %s %d\n", mode_name(mode), why_name(muse_bootguard_safe_why()), s_error_lines);
        } else if (!strcmp(op, "healthy")) {
            on_healthy(NULL);
        } else if (!strcmp(op, "lost")) {
            muse_bootguard_rec_lost(&s_rec);
        } else if (!strcmp(op, "reenable")) {
            bool on = muse_bootguard_reenable();
            printf("reenable %d %d\n", on, s_error_lines);
        } else if (!strcmp(op, "reenable_from") && n == 2) {
            bool on = muse_bootguard_reenable_from(a != 0);
            printf("reenable %d %d\n", on, s_error_lines);
        } else {
            fprintf(stderr, "unknown command: %s", line);
            return 2;
        }
    }
    return 0;
}
