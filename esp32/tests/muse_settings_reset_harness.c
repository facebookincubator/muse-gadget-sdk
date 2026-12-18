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

/* muse_settings.c on the host (tests/test_link_reset_forgets_pairings.py): after an owner change (main/owner_data.c
 * erases every record of the namespace but Wi-Fi, and the gadget restarts) the Muse server, VM, device token and
 * Developer mode boot at their defaults, and the owner's wake word and photo notes, off, keep no record a later image
 * could read as on; a hand-set token counts as set up before init and while it can't
 * be read, and a token the store doesn't take is an error. */
#include <assert.h>
#include "esp_log.h"
#ifndef ESP_ERR_NVS_NOT_FOUND
#define ESP_ERR_NVS_NOT_FOUND 0x1102
#endif
#ifndef ESP_ERR_NVS_REMOVE_FAILED
#define ESP_ERR_NVS_REMOVE_FAILED 0x1108
#endif
#ifndef ESP_LOGE
#define ESP_LOGE(tag, ...) ((void)(tag))
#endif
/* Keep the log tag referenced with the host stubs. */
#undef ESP_LOGI
#undef ESP_LOGW
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#include "muse_settings.c"

static struct { char key[16]; char val[MUSE_TOKEN_MAX + 1]; } nv[8];
static esp_err_t token_err;   /* the stored token can't be read */
static esp_err_t open_err;    /* the store can't be opened */
static const char *refuse;    /* a write of this key fails */
static int remove_failed;     /* a write stores the new value but its old record stays until the next init */

static int find(const char *key)
{
    for (int i = 0; i < 8; i++) {
        if (!strcmp(nv[i].key, key)) return i;
    }
    return -1;
}
static const char *stored(const char *key)
{
    int i = find(key);
    return i < 0 ? NULL : nv[i].val;
}
esp_err_t nvs_flash_init(void) { return ESP_OK; }
esp_err_t nvs_flash_erase(void) { assert(!"must preserve existing settings"); return ESP_FAIL; }
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *h) { (void)ns; (void)mode; *h = 1; return open_err; }
esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v);
esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *v)
{
    (void)h;
    int i = find(key);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    *v = (uint8_t)(nv[i].val[0] - '0');
    return ESP_OK;
}
esp_err_t nvs_get_u16(nvs_handle_t h, const char *key, uint16_t *v) { (void)h; (void)key; (void)v; return ESP_FAIL; }
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *v, size_t *n)
{
    (void)h;
    if (token_err && !strcmp(key, "token")) {
        if (v) memset(v, 'x', *n);   /* a failed read can leave bytes behind, unterminated */
        return token_err;
    }
    int i = find(key);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    if (!v) { *n = strlen(nv[i].val) + 1; return ESP_OK; }   /* the length query */
    assert(strlen(nv[i].val) < *n);
    strcpy(v, nv[i].val);
    return ESP_OK;
}
esp_err_t nvs_set_str(nvs_handle_t h, const char *key, const char *v)
{
    (void)h;
    if (refuse && !strcmp(key, refuse)) return ESP_FAIL;
    int i = find(key);
    for (int j = 0; i < 0 && j < 8; j++) {
        if (!nv[j].key[0]) { i = j; strcpy(nv[i].key, key); }
    }
    assert(i >= 0 && strlen(v) <= MUSE_TOKEN_MAX);
    strcpy(nv[i].val, v);
    return remove_failed ? ESP_ERR_NVS_REMOVE_FAILED : ESP_OK;
}
esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v)
{
    char d[2] = {(char)('0' + v), 0};
    return nvs_set_str(h, key, d);
}
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    (void)h;
    int i = find(key);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    memset(&nv[i], 0, sizeof(nv[i]));
    return ESP_OK;
}
void nvs_close(nvs_handle_t h) { (void)h; }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return (void *)1; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t h, TickType_t wait) { (void)wait; assert(h == (void *)1); return pdTRUE; }
BaseType_t xSemaphoreGive(SemaphoreHandle_t h) { assert(h == (void *)1); return pdTRUE; }
static unsigned server_notices, developer_notices, account_notices;
static size_t token_len_at_account;
static void changed(muse_setting_t what)
{
    server_notices += what == MUSE_SETTING_SERVER;
    developer_notices += what == MUSE_SETTING_DEVELOPER;
    if (what == MUSE_SETTING_ACCOUNT) {
        account_notices++;
        token_len_at_account = muse_settings_device_token_len();   /* what Muse could still read then */
    }
}

int main(void)
{
    const __typeof__(s) at_boot = s;   /* this file's RAM as a boot finds it */
    /* Before muse_settings_init() (a boot that never runs it): no lock taken (the fake lock asserts on NULL), the
     * store read on its own handle, an error that isn't "nothing there" counted as set up. */
    assert(!muse_settings_token_set_or_unreadable());   /* no token */
    open_err = ESP_ERR_NVS_NOT_FOUND;   /* no namespace yet */
    assert(!muse_settings_token_set_or_unreadable());
    open_err = ESP_FAIL;   /* NVS not initialized, or broken */
    assert(muse_settings_token_set_or_unreadable());
    open_err = ESP_OK;
    assert(nvs_set_str(1, "token", "tok-0") == ESP_OK && muse_settings_token_set_or_unreadable());
    assert(nvs_erase_key(1, "token") == ESP_OK);

    assert(muse_settings_init() == ESP_OK);
    muse_settings_set_listener(changed);
    char host[MUSE_HOST_MAX + 1], vm[MUSE_VM_MAX + 1];
    assert(muse_settings_set_server_host("other.example.com"));   /* a build that allows custom hosts */
    muse_settings_set_vm_id("vm-b");
    assert(muse_settings_set_device_token("tok-5", false) == ESP_OK);
    muse_settings_set_developer(true);
    /* The owner change: the live server, VM, token and Developer mode go at once, and the UI and chat follow (Muse's
     * session with the last owner's VM ends now, not at the restart). */
    unsigned servers = server_notices, developers = developer_notices;
    muse_settings_forget_owner();
    muse_settings_server_host(host);
    muse_settings_vm_id(vm);
    assert(!strcmp(host, "hatch.metaaivm.com") && !vm[0] && muse_settings_device_token_len() == 0);
    assert(!muse_settings_developer());
    assert(server_notices == servers + 1 && developer_notices == developers + 1);
    /* Every record goes but Wi-Fi's, then the restart (this file's RAM as a boot finds it): the defaults again. */
    for (int i = 0; i < 8; i++) {
        if (strcmp(nv[i].key, MUSE_SETTINGS_KEY_SSID) && strcmp(nv[i].key, MUSE_SETTINGS_KEY_PASS)) {
            memset(&nv[i], 0, sizeof(nv[i]));
        }
    }
    s = at_boot;
    assert(muse_settings_init() == ESP_OK);
    muse_settings_server_host(host);
    muse_settings_vm_id(vm);
    assert(!strcmp(host, "hatch.metaaivm.com") && !vm[0] && muse_settings_device_token_len() == 0);
    assert(!muse_settings_developer());

    /* The opt-ins: on is a record, off is none, which takes no entry and is what an owner change leaves. */
    muse_settings_set_wakeword_on(true);
    muse_settings_set_photo_notes(true);
    assert(stored(MUSE_SETTINGS_KEY_WAKEWORD) && stored(MUSE_SETTINGS_KEY_PHOTO_NOTES));
    muse_settings_set_wakeword_on(false);   /* what main/owner_data.c asks first at an owner change */
    muse_settings_set_photo_notes(false);
    assert(!muse_settings_wakeword_on() && !muse_settings_photo_notes());
    assert(!stored(MUSE_SETTINGS_KEY_WAKEWORD) && !stored(MUSE_SETTINGS_KEY_PHOTO_NOTES));

    /* A hand-set token that can't be read counts as there, though RAM holds none of a failed read's bytes. */
    assert(muse_settings_set_device_token("tok-6", false) == ESP_OK && muse_settings_token_set_or_unreadable());
    token_err = ESP_FAIL;
    assert(muse_settings_init() == ESP_OK && muse_settings_device_token_len() == 0);
    assert(muse_settings_token_set_or_unreadable());
    token_err = 0;
    assert(muse_settings_set_device_token("", false) == ESP_OK && stored("token"));   /* stored empty: none */
    assert(!muse_settings_token_set_or_unreadable());

    /* Another account (Settings, phone setup) or none: Muse hears of it before the new token can be read, so what
     * it holds of the last account (saved voice notes, the latest reply: muse_account_forget()) goes first. The same
     * token again is no change. */
    assert(muse_settings_set_device_token("tok-a", false) == ESP_OK);
    unsigned accounts = account_notices;
    assert(muse_settings_set_device_token("tok-bbb", false) == ESP_OK);
    assert(account_notices == accounts + 1 && token_len_at_account == 5);   /* while "tok-a" was the token */
    assert(muse_settings_set_device_token("tok-bbb", false) == ESP_OK && account_notices == accounts + 1);
    assert(muse_settings_set_device_token("+more", true) == ESP_OK && account_notices == accounts + 2);
    static char huge[MUSE_TOKEN_MAX + 1];
    memset(huge, 'x', MUSE_TOKEN_MAX - 4);   /* with "tok-bbb+more", over the most it holds */
    assert(muse_settings_set_device_token(huge, true) == ESP_ERR_INVALID_SIZE && account_notices == accounts + 2);
    assert(muse_settings_set_device_token("", false) == ESP_OK && account_notices == accounts + 3);
    assert(token_len_at_account == 12);   /* told while "tok-bbb+more" was the token */
    /* Another server or VM under the same token is another Muse to send to: told too, before it's in use. The same
     * one again is no change. */
    char at[MUSE_VM_MAX + 1];
    accounts = account_notices;
    muse_settings_set_vm_id("vm-c");
    muse_settings_vm_id(at);
    assert(account_notices == accounts + 1 && !strcmp(at, "vm-c"));
    muse_settings_set_vm_id("vm-c");
    assert(account_notices == accounts + 1);
    assert(muse_settings_set_server_host("third.example.com") && account_notices == accounts + 2);
    assert(muse_settings_set_server_host("third.example.com") && account_notices == accounts + 2);

    /* A token the store doesn't take: an error, and RAM keeps the token it had. */
    refuse = "token";
    assert(muse_settings_set_device_token("tok-10", false) != ESP_OK);
    assert(muse_settings_device_token_len() == 0 && !muse_settings_token_set_or_unreadable());
    refuse = NULL;
    assert(muse_settings_set_device_token("tok-11", false) == ESP_OK);
    refuse = "token";
    unsigned before = server_notices;
    assert(muse_settings_set_device_token("+part", true) != ESP_OK && server_notices == before);
    assert(muse_settings_device_token_len() == 6 && !strcmp(stored("token"), "tok-11"));
    refuse = NULL;
    /* A write whose old record couldn't go still stored the new token. */
    remove_failed = 1;
    assert(muse_settings_set_device_token("t-12", false) == ESP_OK && muse_settings_device_token_len() == 4);
    assert(!s.token[5]);   /* nothing of the longer old token stays past it */
    remove_failed = 0;
    assert(!strcmp(stored("token"), "t-12"));
    puts("settings reset: Muse server, VM and device token back to their defaults; an unreadable token counts");
    return 0;
}
