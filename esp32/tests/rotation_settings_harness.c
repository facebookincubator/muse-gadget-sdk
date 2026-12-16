/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include <assert.h>
#include "esp_log.h"
/* Retain log-tag references when compiling the settings source with host stubs. */
#undef ESP_LOGI
#undef ESP_LOGW
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#include "muse_settings.c"

/* The "rotation" key as flash holds it. As in ESP-IDF, a set writes at once (REMOVE_FAILED: written, only the old
 * record stayed) and a failed commit takes nothing back. set_plan and commit_plan: the next calls' answers;
 * read_fail: the next read's error, once. */
static bool present;
static uint8_t stored;
static esp_err_t set_plan[2], commit_plan[2], read_fail;
static int sets, commits;
esp_err_t nvs_flash_init(void) { return ESP_OK; }
esp_err_t nvs_flash_erase(void) { assert(!"must preserve existing settings"); return ESP_FAIL; }
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *h)
{
    assert(!strcmp(ns, "muse") && mode == NVS_READWRITE);
    *h = 1;
    return ESP_OK;
}
esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *v)
{
    assert(h == 1);
    if (!strcmp(key, "rotation") && read_fail) {
        esp_err_t r = read_fail;
        read_fail = ESP_OK;
        return r;
    }
    if (!strcmp(key, "rotation") && present) {
        *v = stored;
        return ESP_OK;
    }
    return ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_get_u16(nvs_handle_t h, const char *key, uint16_t *v) { (void)h; (void)key; (void)v; return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *v, size_t *n) { (void)h; (void)key; (void)v; (void)n; return ESP_ERR_NVS_NOT_FOUND; }
esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v)
{
    assert(h == 1 && !strcmp(key, "rotation") && sets < 2);
    esp_err_t r = set_plan[sets++];
    if (r == ESP_OK || r == ESP_ERR_NVS_REMOVE_FAILED) {
        stored = v;
        present = true;
    }
    return r;
}
esp_err_t nvs_commit(nvs_handle_t h)
{
    assert(h == 1 && commits < 2);
    return commit_plan[commits++];
}
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (void *)1; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t h, TickType_t wait) { (void)wait; assert(h == (void *)1); return pdTRUE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t h) { assert(h == (void *)1); return pdTRUE; }

/* Display > Rotation saving q with the store answering so. Read back: ESP_OK exactly when the store holds q, the
 * setting reads what the store holds, and a restart loads that. Unreadable: an error, and the setting unchanged. */
static esp_err_t save(int q, esp_err_t set, esp_err_t commit, esp_err_t put_back, esp_err_t read)
{
    sets = commits = 0;
    set_plan[0] = set;
    set_plan[1] = put_back;
    commit_plan[0] = commit;
    commit_plan[1] = ESP_OK;
    read_fail = read;
    int before = muse_settings_rotation();
    esp_err_t r = muse_settings_set_rotation(q);
    int now = muse_settings_rotation();
    if (read) {
        assert(r != ESP_OK && now == before);
        if (put_back == ESP_OK) {
            assert(present && (stored & 3) == before);   /* and a restart runs it too */
        }
        return r;
    }
    assert(now == (present ? (stored & 3) : 0));
    assert((r == ESP_OK) == (now == q));
    assert(muse_settings_init() == ESP_OK && muse_settings_rotation() == now);
    return r;
}

int main(void)
{
    assert(muse_settings_init() == ESP_OK && muse_settings_rotation() == 0);   /* no key: upright */
    assert(save(1, ESP_OK, ESP_OK, ESP_OK, ESP_OK) == ESP_OK && stored == 1 && sets == 1);
    /* Nothing written: the old turn stays. */
    assert(save(2, ESP_FAIL, ESP_OK, ESP_OK, ESP_OK) != ESP_OK && stored == 1);
    /* Written with the old record left behind: saved, as a restart will find it. */
    assert(save(2, ESP_ERR_NVS_REMOVE_FAILED, ESP_OK, ESP_OK, ESP_OK) == ESP_OK && stored == 2);
    /* Written but the commit failed: put back. */
    assert(save(3, ESP_OK, ESP_FAIL, ESP_OK, ESP_OK) != ESP_OK && stored == 2 && sets == 2);
    /* ...and putting it back failed too: it's saved after all, not "Not saved" into a restart that applies it. */
    assert(save(3, ESP_OK, ESP_FAIL, ESP_FAIL, ESP_OK) == ESP_OK && stored == 3);
    assert(save(0, ESP_ERR_NVS_REMOVE_FAILED, ESP_FAIL, ESP_ERR_NVS_REMOVE_FAILED, ESP_OK) != ESP_OK && stored == 3);
    /* The read-back fails: Upright, which an unreadable key would look like, isn't taken as saved, and no other
     * failed save moves the setting. */
    assert(save(0, ESP_FAIL, ESP_OK, ESP_OK, ESP_FAIL) != ESP_OK && stored == 3);
    assert(save(2, ESP_FAIL, ESP_OK, ESP_OK, ESP_FAIL) != ESP_OK && stored == 3);
    /* Written and committed, but the read-back fails: put back, so "Not saved" holds after a restart too. */
    assert(save(1, ESP_OK, ESP_OK, ESP_OK, ESP_FAIL) != ESP_OK && stored == 3 && sets == 2);
    assert(muse_settings_init() == ESP_OK && muse_settings_rotation() == 3);
    puts("PASS rotation setting: saved exactly when the store holds it, through refused, half-done and undone writes "
         "and unreadable keys");
    return 0;
}
