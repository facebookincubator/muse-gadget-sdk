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

#include "muse_state.h"
#include "sim_services.h"

#include <stdio.h>
#include <string.h>

#include "muse_console.h"
#include "muse_input.h"
#include "muse_menu.h"
#include "muse_settings.h"
#include "muse_settings_ui.h"
#include "muse_voice.h"

/* The preview drives modes directly; it has no call transport. */
static bool s_in_call;
bool muse_voice_in_call(void) { return s_in_call; }
bool muse_voice_reply_waiting(void) { return false; }
muse_voice_view_t muse_voice_call_view(void) { return s_in_call ? MUSE_VOICE_VIEW_SPEAKING : MUSE_VOICE_VIEW_NONE; }

#define SIM_DEFAULT_NAME "MuseGadget-SIM001"
#define SIM_DEFAULT_SSID "Muse Simulator"

static muse_wifi_status_t s_wifi = {
    .state = MUSE_WIFI_CONNECTED,
    .ssid = SIM_DEFAULT_SSID,
    .ip = "192.0.2.2",
    .rssi = -45,
};
static muse_ble_status_t s_ble = {
    .state = MUSE_BLE_CONNECTED,
    .secure = true,
    .name = SIM_DEFAULT_NAME,
};
static muse_chat_status_t s_chat = {
    .state = MUSE_CHAT_REACHABLE,
};
static muse_link_state_t s_link = MUSE_LINK_ONLINE;
static int s_brightness = 75;
static bool s_speaker = true;
#if CONFIG_MUSE_UI_THEME
static muse_theme_mode_t s_ui_theme, s_ui_theme_default;
static bool s_ui_theme_chosen;
#endif

static void copy_text(char *out, size_t cap, const char *text)
{
    if (!cap) {
        return;
    }
    if (!text) {
        text = "";
    }
    size_t n = strlen(text);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(out, text, n);
    out[n] = '\0';
}

void sim_services_reset(void)
{
    s_wifi = (muse_wifi_status_t){
        .state = MUSE_WIFI_CONNECTED,
        .ssid = SIM_DEFAULT_SSID,
        .ip = "192.0.2.2",
        .rssi = -45,
    };
    s_ble = (muse_ble_status_t){
        .state = MUSE_BLE_CONNECTED,
        .secure = true,
        .name = SIM_DEFAULT_NAME,
    };
    s_chat = (muse_chat_status_t){
        .state = MUSE_CHAT_REACHABLE,
    };
    s_link = MUSE_LINK_ONLINE;
    s_brightness = 75;
    s_speaker = true;
    s_in_call = false;
#if CONFIG_MUSE_UI_THEME
    s_ui_theme = MUSE_THEME_AUTO;
    s_ui_theme_default = MUSE_THEME_AUTO;
    s_ui_theme_chosen = false;
#endif
}

void sim_services_set_wifi(muse_wifi_state_t state, const char *ssid)
{
    s_wifi.state = state;
    copy_text(s_wifi.ssid, sizeof(s_wifi.ssid), ssid);
    copy_text(s_wifi.ip, sizeof(s_wifi.ip), state == MUSE_WIFI_CONNECTED ? "192.0.2.2" : "");
    s_wifi.rssi = state == MUSE_WIFI_CONNECTED ? -45 : 0;
    s_wifi.detail[0] = '\0';
}

void sim_services_set_ble(muse_ble_state_t state, const char *name, uint32_t passkey)
{
    s_ble.state = state;
    s_ble.passkey = passkey;
    s_ble.secure = state == MUSE_BLE_CONNECTED;
    copy_text(s_ble.name, sizeof(s_ble.name), name);
}

bool sim_services_paired(void)
{
    return s_chat.state != MUSE_CHAT_NOT_SET;
}

void sim_services_set_paired(bool paired)
{
    if (!paired) {
        s_chat.state = MUSE_CHAT_NOT_SET;
        s_chat.detail[0] = '\0';
    } else if (s_chat.state == MUSE_CHAT_NOT_SET) {
        s_chat.state = MUSE_CHAT_REACHABLE;
    }
}

void sim_services_set_chat_status(muse_chat_state_t state, const char *detail)
{
    s_chat.state = state;
    copy_text(s_chat.detail, sizeof(s_chat.detail), detail);
}

/* muse_link.c's prompt arming: each prompt arms at its first showing (the UI's muse_link_prompt_shown). */
static unsigned s_prompt_seq;
static bool s_prompt_armed;

void sim_services_set_link_state(muse_link_state_t state)
{
    if (state != s_link && state == MUSE_LINK_CONFIRM) {
        s_prompt_armed = false;
    }
    s_link = state;
}

void muse_link_set_prompt_ui(void) {}

/* muse_input.c's read as a showing arms: no keys here, only the UI's touch read (muse_input_set_arm_touch_read). */
static bool (*s_arm_touch_read)(void);

void muse_input_set_arm_touch_read(bool (*read)(void))
{
    s_arm_touch_read = read;
}

void muse_input_prompt_armed(void)
{
    if (s_arm_touch_read) {
        (void)s_arm_touch_read();
    }
}

void muse_link_prompt_shown(void)
{
    if (s_link == MUSE_LINK_CONFIRM && !s_prompt_armed) {
        s_prompt_seq++;
        muse_input_prompt_armed();   /* read under the new showing before it takes a press */
        s_prompt_armed = true;
    }
}

void muse_link_prompt_hidden(void)
{
    s_prompt_armed = false;
}

uint32_t muse_link_showing_new(void)
{
    s_prompt_armed = false;   /* another prompt has the screen */
    ++s_prompt_seq;
    muse_input_prompt_armed();
    return s_prompt_seq;
}

bool muse_link_prompt_current(void)
{
    return s_prompt_armed;
}

uint32_t muse_link_prompt_seq(void)
{
    return s_prompt_seq;
}

bool muse_link_prompt_armed(void)
{
    return s_prompt_armed;
}

void sim_services_set_brightness(int pct)
{
    if (pct < 10) {
        pct = 10;
    } else if (pct > 100) {
        pct = 100;
    }
    s_brightness = pct;
}

void sim_services_set_speaker(bool on)
{
    s_speaker = on;
}

int muse_settings_brightness(void)
{
    return s_brightness;
}

bool muse_settings_speaker_on(void)
{
    return s_speaker;
}

void muse_settings_set_brightness(int pct)
{
    sim_services_set_brightness(pct);
}

void muse_settings_set_speaker_on_by(bool on, muse_vol_by_t by)
{
    sim_services_set_speaker(on);
    sim_stubs_count_volume(by);
}

void muse_settings_set_speaker_on(bool on)
{
    muse_settings_set_speaker_on_by(on, MUSE_VOL_BY_DEVICE);
}

/* Text size: the screen's default until someone picks one, as on a board. */
static int s_text_default = MUSE_TEXT_SMALL;
int muse_settings_text_size(void) { return s_text_default; }
void muse_settings_set_text_size_default(int size) { s_text_default = size; }
void muse_settings_set_text_size(int size) { s_text_default = size; }

void muse_wifi_status(muse_wifi_status_t *out)
{
    if (out) {
        *out = s_wifi;
    }
}

bool muse_wifi_connected(void)
{
    return s_wifi.state == MUSE_WIFI_CONNECTED;
}

void muse_ble_status(muse_ble_status_t *out)
{
    if (out) {
        *out = s_ble;
    }
}

void muse_chat_status(muse_chat_status_t *out)
{
    if (out) {
        *out = s_chat;
    }
}

/* The latest-reply harness links the production text helpers. */
#if !CONFIG_MUSE_LATEST_REPLY
void muse_chat_set_caption_px(int width_px, int (*glyph_px)(uint32_t letter, uint32_t next))
{
    (void)width_px;
    (void)glyph_px;
}
#endif

muse_link_state_t muse_link_state(void)
{
    return s_link;
}

/* Settings: the production menu (muse_settings_ui.c) over sim_stubs.c. */

void muse_menu_key(muse_menu_key_t key)
{
    (void)key;
}

bool muse_menu_is_open(void)
{
    return false;
}

void muse_menu_build(lv_obj_t *parent, int w, int h)
{
    (void)parent;
    (void)w;
    (void)h;
}

bool muse_menu_tick(float now)
{
    (void)now;
    return false;
}

void muse_menu_close(void)
{
}

bool muse_console_write(const void *buf, size_t n)
{
    if (!n) {
        return true;
    }
    return buf && fwrite(buf, 1, n, stdout) == n && fflush(stdout) == 0;
}

static bool s_touch_talk;

void muse_input_touch_talk(bool pressed)
{
    s_touch_talk = pressed;
}

bool sim_services_touch_talk(void)
{
    return s_touch_talk;
}

/* The simulator has no touch reads of its own: a scripted tap was seen up as it went down. */
uint32_t muse_input_touch_press_seq(void)
{
    return muse_link_prompt_seq();
}

uint32_t muse_input_touch_now(void)
{
    return muse_link_prompt_seq();
}

/* No voice task here: its answer to a tap on the hold region. */
void muse_input_note_touch_tap(void)
{
    muse_state_make_happy();
}

bool muse_input_take_touch_tap(void)
{
    return false;
}

void sim_services_set_call(bool on)
{
    s_in_call = on;
}

#if CONFIG_MUSE_UI_THEME
muse_theme_mode_t muse_settings_theme(void) {return s_ui_theme_chosen?s_ui_theme:s_ui_theme_default;}
esp_err_t muse_settings_set_theme(muse_theme_mode_t mode) {
    if(mode<MUSE_THEME_AUTO || mode>MUSE_THEME_LIGHT)return ESP_ERR_INVALID_ARG;
    if(!s_ui_theme_chosen || mode!=s_ui_theme) {s_ui_theme=mode;s_ui_theme_chosen=true;}
    return ESP_OK;
}
void muse_settings_set_theme_default(muse_theme_mode_t mode) {
    if(mode>=MUSE_THEME_AUTO && mode<=MUSE_THEME_LIGHT)s_ui_theme_default=mode;
}
#endif
