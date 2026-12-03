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

#include "muse_link.h"
#include <stdatomic.h>

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"

#include "muse_state.h"

static const char *TAG = "muse_link";
static const muse_link_ops_t *s_ops;
static volatile muse_link_state_t s_state = MUSE_LINK_BOOT;

void muse_link_register(const muse_link_ops_t *ops)
{
    s_ops = ops;
}

/* The prompt's showings (muse_link_prompt_seq), whether the one now up is armed (on show), and whether a screen
 * draws it (muse_link_set_prompt_ui: it arms at its first showing, muse_link_prompt_shown). s_prompt_link: Link's
 * own arming (muse_link_ops_t.confirm_seq) read as this showing armed, so a press seen up after this showing was
 * seen up after that arming too. */
static atomic_uint s_prompt_seq, s_prompt_link;
static atomic_bool s_prompt_armed, s_prompt_ui;

static uint32_t link_seq(void)
{
    return s_ops && s_ops->confirm_seq ? s_ops->confirm_seq() : 0;
}

static void arm(void)
{
    atomic_store(&s_prompt_link, link_seq());   /* before the showing: Link's arming it follows */
    atomic_fetch_add(&s_prompt_seq, 1);   /* a key seen up only before this is older */
    atomic_store(&s_prompt_armed, true);
}

/* Link armed a new prompt under the one up (another phone's takeover): this showing isn't its, so it disarms, and
 * arms again at once with no screen to show it (else at its next showing). */
static void follow_link(void)
{
    if (atomic_load(&s_prompt_armed) && link_seq() != atomic_load(&s_prompt_link)) {
        atomic_store(&s_prompt_armed, false);
        if (!atomic_load(&s_prompt_ui)) {
            arm();
        }
    }
}

void muse_link_set_state(muse_link_state_t state)
{
    if (state != s_state) {
        s_state = state;
        if (state == MUSE_LINK_CONFIRM) {
            atomic_store(&s_prompt_armed, false);
            if (!atomic_load(&s_prompt_ui)) {
                arm();   /* no screen draws it: armed as it comes */
            }
            muse_state_poke();      /* keep the screen awake for the prompt */
        }
    } else if (state == MUSE_LINK_CONFIRM) {
        follow_link();
    }
}

void muse_link_set_prompt_ui(void)
{
    atomic_store(&s_prompt_ui, true);
}

void muse_link_prompt_shown(void)
{
    if (s_state != MUSE_LINK_CONFIRM) {
        return;
    }
    follow_link();
    if (!atomic_load(&s_prompt_armed)) {
        arm();
    }
}

void muse_link_prompt_hidden(void)
{
    atomic_store(&s_prompt_armed, false);   /* its next showing arms it again, as a new showing */
}

uint32_t muse_link_prompt_seq(void)
{
    return atomic_load(&s_prompt_seq);
}

bool muse_link_prompt_armed(void)
{
    return atomic_load(&s_prompt_armed);
}

muse_link_state_t muse_link_state(void)
{
    return s_state;
}

const char *muse_link_state_name(muse_link_state_t state)
{
    switch (state) {
    case MUSE_LINK_BOOT: return "Starting";
    case MUSE_LINK_UNPAIRED: return "Ready to pair";
    case MUSE_LINK_PAIRING: return "App connected";
    case MUSE_LINK_CONFIRM: return "Confirm pairing";
    case MUSE_LINK_CONNECTING: return "Connecting";
    case MUSE_LINK_ONLINE: return "Online";
    case MUSE_LINK_OFFLINE: return "Offline";
    case MUSE_LINK_ERROR: return "Error";
    }
    return "";
}

bool muse_link_hatch_linked(void)
{
    return s_ops && s_ops->hatch_linked && s_ops->hatch_linked();
}

bool muse_link_token_stored(void)
{
    /* An NVS read, so not on every UI tick: at most every 2 s. */
    static int64_t s_read_us = -1;
    static bool s_stored;
    int64_t now = esp_timer_get_time();
    if (s_read_us < 0 || now - s_read_us >= 2000 * 1000) {
        s_read_us = now;
        s_stored = s_ops && s_ops->token_stored ? s_ops->token_stored() : muse_link_hatch_linked();
    }
    return s_stored;
}

bool muse_link_set_up_or_unreadable(void)
{
    return !s_ops || !s_ops->set_up_or_unreadable || s_ops->set_up_or_unreadable();
}

bool muse_link_setup_gate_take(int wait_ms)
{
    return !s_ops || !s_ops->setup_gate_take || s_ops->setup_gate_take(wait_ms);
}

void muse_link_setup_gate_give(void)
{
    if (s_ops && s_ops->setup_gate_give) {
        s_ops->setup_gate_give();
    }
}

const char *muse_link_sdk_token(void)
{
    return s_ops && s_ops->sdk_token ? s_ops->sdk_token() : NULL;
}

bool muse_link_sdk_token_set(const char *token)
{
    return s_ops && s_ops->sdk_token_set && s_ops->sdk_token_set(token);
}

bool muse_link_sdk_token_changed(void)
{
    return s_ops && s_ops->sdk_token_changed && s_ops->sdk_token_changed();
}

bool muse_link_sdk_token_fp(unsigned *len, char hex[MUSE_LINK_FP_HEX])
{
    *len = 0;
    hex[0] = 0;
    const char *token = muse_link_sdk_token();
    if (!token || !token[0]) return false;
    *len = (unsigned)strlen(token);
    if (s_ops->sdk_token_fp && !s_ops->sdk_token_fp(len, hex)) hex[0] = 0;
    return true;
}

bool muse_link_hatch_vm(const char *want_vm, char *vm_id, size_t id_cap, char *vm_name, size_t name_cap,
                        char **vm_token, char *host, size_t host_cap, muse_device_auth_t *auth)
{
    *auth = (muse_device_auth_t){ .mode = MUSE_DEVICE_AUTH_KEYLESS };
    if (host_cap) {
        host[0] = '\0';
    }
    return s_ops && s_ops->hatch_vm
        && s_ops->hatch_vm(want_vm, vm_id, id_cap, vm_name, name_cap, vm_token, host, host_cap, auth);
}

/* up_seq: the showing read before the press's key was last seen up. Only the showing armed now counts: a key seen up
 * only before it went down (or started debouncing, or was reported late) before the prompt showed. */
static bool press(bool talk_key, uint32_t up_seq)
{
    if (!s_ops || !s_ops->talk_press) {
        return false;
    }
    if (muse_link_state() == MUSE_LINK_CONFIRM) {
        follow_link();
    }
    /* Asleep first: a press that wakes the screen only wakes it, even with the prompt still armed. */
    if (muse_link_state() == MUSE_LINK_CONFIRM &&
        (muse_state_asleep() || !muse_link_prompt_armed() || up_seq != muse_link_prompt_seq())) {
        ESP_LOGI(TAG, "a press that began before the pairing prompt was on show: it confirms nothing");
        if (muse_state_asleep()) {
            muse_state_set_asleep(false);   /* a dark screen wakes to show it: the next press confirms */
        }
        return true;   /* the prompt's, never a talk turn */
    }
    return s_ops->talk_press(atomic_load(&s_prompt_link), talk_key);
}

bool muse_link_confirm_press(uint32_t up_seq)
{
    return press(true, up_seq);
}

bool muse_link_talk_press(uint32_t up_seq)
{
    return press(true, up_seq);
}

bool muse_link_confirm_key_press(uint32_t up_seq)
{
    return press(false, up_seq);
}

bool muse_link_confirm_dismiss(void)
{
    if (muse_link_state() != MUSE_LINK_CONFIRM || !s_ops || !s_ops->confirm_dismiss) {
        return false;
    }
    s_ops->confirm_dismiss();
    return true;
}

bool muse_link_bench_confirm(bool *confirmed)
{
    bool before = s_ops && s_ops->session_confirmed && s_ops->session_confirmed();
    bool taken = press(true, muse_link_prompt_seq());   /* the console's word, made now */
    if (confirmed) {
        *confirmed = taken && !before && s_ops->session_confirmed && s_ops->session_confirmed();
    }
    return taken;
}

void muse_link_reset_setup(void)
{
    if (s_ops && s_ops->reset_setup) {
        s_ops->reset_setup();
    }
}

bool muse_link_wifi_get(char *ssid, char *pass)
{
    if (!s_ops || !s_ops->wifi_get) {
        return false;
    }
    s_ops->wifi_get(ssid, pass);
    return true;
}

bool muse_link_wifi_set(const char *ssid, const char *pass)
{
    if (!s_ops || !s_ops->wifi_set) {
        return false;
    }
    s_ops->wifi_set(ssid, pass);
    return true;
}

bool muse_link_ble_started(void)
{
    return s_ops && s_ops->ble_started && s_ops->ble_started();
}

bool muse_link_req_ready(void)
{
    return s_ops && s_ops->req_ready && s_ops->req_ready();
}

bool muse_link_face_available(void)
{
    return s_ops && s_ops->face_label && s_ops->face_avatar_picked && s_ops->face_pick && s_ops->face_size_small &&
           s_ops->face_size_set;
}

void muse_link_face_label(char *out, size_t cap)
{
    if (muse_link_face_available()) {
        s_ops->face_label(out, cap);
    } else if (cap) {
        out[0] = '\0';
    }
}

bool muse_link_face_avatar_picked(void)
{
    return muse_link_face_available() && s_ops->face_avatar_picked();
}

void muse_link_face_pick(bool avatar)
{
    if (muse_link_face_available()) {
        s_ops->face_pick(avatar);
    }
}

bool muse_link_face_size_small(void)
{
    return muse_link_face_available() && s_ops->face_size_small();
}

void muse_link_face_size_set(bool small)
{
    if (muse_link_face_available()) {
        s_ops->face_size_set(small);
    }
}

bool muse_link_image_test(void)
{
    return s_ops && s_ops->image_ask && s_ops->image_status;
}

bool muse_link_image_ask(char *why, size_t why_cap)
{
    if (!muse_link_image_test()) {
        snprintf(why, why_cap, "not on this gadget");
        return false;
    }
    return s_ops->image_ask(why, why_cap);
}

bool muse_link_image_status(char *out, size_t cap)
{
    if (cap) {
        out[0] = '\0';
    }
    return muse_link_image_test() && s_ops->image_status(out, cap);
}

int64_t muse_link_req_open(const char *verb, const char *path, const char *const *headers, bool end_body,
                           muse_link_req_cb cb, void *ctx)
{
    return s_ops && s_ops->req_open ? s_ops->req_open(verb, path, headers, end_body, cb, ctx) : 0;
}

bool muse_link_req_send(int64_t id, const void *data, size_t len, bool end_body, int wait_ms)
{
    return s_ops && s_ops->req_send && s_ops->req_send(id, data, len, end_body, wait_ms);
}

void muse_link_req_cancel(int64_t id)
{
    if (s_ops && s_ops->req_cancel) {
        s_ops->req_cancel(id);
    }
}

#if CONFIG_MUSE_WASM_APPS
size_t muse_link_req_max_body(void)
{
    /* Without Link's answer, what any board's session takes. */
    return s_ops && s_ops->req_max_body ? s_ops->req_max_body() : 4096;
}
#endif

void muse_link_ble_apply(void)
{
    if (s_ops && s_ops->ble_apply) {
        s_ops->ble_apply();
    }
}

/* ---- muse_wifi.h, backed by Link's wifi_mgr ---- */

esp_err_t muse_wifi_start(void)
{
    muse_wifi_apply();
    return ESP_OK;
}

void muse_wifi_apply(void)
{
    if (s_ops && s_ops->wifi_apply) {
        s_ops->wifi_apply();
    }
}

void muse_wifi_status(muse_wifi_status_t *out)
{
    if (s_ops && s_ops->wifi_status) {
        s_ops->wifi_status(out);
        return;
    }
    memset(out, 0, sizeof(*out));
    out->state = MUSE_WIFI_OFF;
    strlcpy(out->detail, "Starting...", sizeof(out->detail));
}

bool muse_wifi_connected(void)
{
    muse_wifi_status_t w;
    muse_wifi_status(&w);
    return w.state == MUSE_WIFI_CONNECTED;
}

static muse_wifi_power_t s_power_level = MUSE_WIFI_FULL;
static wifi_ps_type_t s_power_before;   /* none, or modem sleep for BLE coexistence */
static int s_awake_holds;               /* muse_wifi_keep_awake */
static portMUX_TYPE s_power_lock = portMUX_INITIALIZER_UNLOCKED;

/* What the level (and any hold) asks of the radio. */
static wifi_ps_type_t power_ps(void)
{
    portENTER_CRITICAL(&s_power_lock);
    muse_wifi_power_t level = s_power_level;
    bool held = s_awake_holds > 0;
    portEXIT_CRITICAL(&s_power_lock);
    /* Resting, the radio wakes for every tenth beacon (the listen interval
     * wifi_mgr joins with, about 1 s), not every DTIM; replies can wait that
     * long. */
    return held                      ? WIFI_PS_NONE
           : level == MUSE_WIFI_REST ? WIFI_PS_MAX_MODEM
           : level == MUSE_WIFI_DOZE ? WIFI_PS_MIN_MODEM
                                     : s_power_before;
}

void muse_wifi_power(muse_wifi_power_t level)
{
    if (level == s_power_level) {
        return;
    }
    if (s_ops && s_ops->power_save) {
        s_ops->power_save(level == MUSE_WIFI_REST);
    }
#if CONFIG_MUSE_GADGET_BLE_STANDALONE
    /* BLE only: Wi-Fi never starts (esp_wifi_get_ps / set_ps would only fail),
     * and leaving them out keeps the Wi-Fi stack out of the image. */
    if (s_power_level == MUSE_WIFI_FULL && s_awake_holds == 0) {
        s_power_before = WIFI_PS_NONE;   /* what the failed esp_wifi_get_ps() left */
    }
    portENTER_CRITICAL(&s_power_lock);
    s_power_level = level;
    portEXIT_CRITICAL(&s_power_lock);
#else
    if (s_power_level == MUSE_WIFI_FULL && s_awake_holds == 0 && esp_wifi_get_ps(&s_power_before) != ESP_OK) {
        s_power_before = WIFI_PS_NONE;   /* as wifi_mgr starts it */
    }
    portENTER_CRITICAL(&s_power_lock);
    s_power_level = level;
    portEXIT_CRITICAL(&s_power_lock);
    esp_wifi_set_ps(power_ps());
#endif
}

void muse_link_ble_quiet(bool quiet)
{
    static int holds;
    portENTER_CRITICAL(&s_power_lock);
    int was = holds;
    holds += quiet ? 1 : (holds > 0 ? -1 : 0);
    int now = holds;
    portEXIT_CRITICAL(&s_power_lock);
    if ((was == 0) != (now == 0) && s_ops && s_ops->ble_quiet) {
        s_ops->ble_quiet(now > 0);
    }
}

void muse_wifi_keep_awake(bool on)
{
    wifi_ps_type_t was = WIFI_PS_NONE;
    esp_wifi_get_ps(&was);
    portENTER_CRITICAL(&s_power_lock);
    bool first = on && s_awake_holds == 0;
    s_awake_holds += on ? 1 : (s_awake_holds > 0 ? -1 : 0);
    portEXIT_CRITICAL(&s_power_lock);
    if (first && s_power_level == MUSE_WIFI_FULL) {
        s_power_before = was;   /* what FULL means once the hold goes */
    }
    esp_err_t err = esp_wifi_set_ps(power_ps());
    ESP_LOGI(TAG, "wifi power save %d -> %d%s (%s)", (int)was, (int)power_ps(), on ? ", held awake" : "",
             esp_err_to_name(err));
}

void muse_wifi_nap(bool nap)
{
    if (s_ops && s_ops->wifi_nap) {
        s_ops->wifi_nap(nap);
    }
}

esp_err_t muse_wifi_scan(void)
{
    return s_ops && s_ops->wifi_scan ? s_ops->wifi_scan() : ESP_ERR_INVALID_STATE;
}

bool muse_wifi_scanning(void)
{
    return s_ops && s_ops->wifi_scanning && s_ops->wifi_scanning();
}

int muse_wifi_scan_results(muse_wifi_ap_t *out, int max, uint32_t *gen)
{
    if (s_ops && s_ops->wifi_scan_results) {
        return s_ops->wifi_scan_results(out, max, gen);
    }
    *gen = 0;
    return 0;
}

int muse_wifi_saved(muse_wifi_saved_t *out, int max)
{
    return s_ops && s_ops->wifi_saved ? s_ops->wifi_saved(out, max) : 0;
}

void muse_wifi_forget(const char *ssid)
{
    if (s_ops && s_ops->wifi_forget) {
        s_ops->wifi_forget(ssid);
    }
}

int muse_link_wifi_proxy_get(const char *ssid, network_proxy_config_t *out)
{
    return s_ops && s_ops->wifi_proxy_get ? s_ops->wifi_proxy_get(ssid, out) : -1;
}

bool muse_link_wifi_proxy_set(const char *ssid, const network_proxy_config_t *proxy)
{
    return s_ops && s_ops->wifi_proxy_set && s_ops->wifi_proxy_set(ssid, proxy);
}
