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

#include "muse_settings.h"

#include <stdatomic.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#if CONFIG_MUSE_APP_VIEW
#include "muse_restart.h"
#endif

#include "muse_link.h"
#include "muse_owner_keys.h"
#include "muse_server_hosts.h"

static const char *TAG = "muse_settings";

#define NS MUSE_SETTINGS_NS
#define DEFAULT_HOST "hatch.metaaivm.com"
#define TEXT_SIZE_KEY "text_sz5"     /* MUSE_TEXT_*; "text_size" had three */
#define TEXT_SIZE_UNSET 0xff

static struct {
    uint8_t volume;
    bool speaker_on;
    uint8_t mic_gain;
    uint8_t brightness;
    uint16_t sleep_s;
    bool sleep_charged;   /* Display > Sleep when charged: true = Always (the default), false = Never */
    uint8_t talk;       /* muse_talk_mode_t */
    uint8_t rotation;   /* Display > Rotation: clockwise quarter turns */
    bool haptics;       /* the motor's buzz at the talk threshold */
    bool developer;     /* Developer mode: off by default */
    uint8_t text_size;
    bool wifi_on;
    bool ble_on;
    char ssid[MUSE_SSID_MAX + 1];
    char pass[MUSE_PASS_MAX + 1];
    char host[MUSE_HOST_MAX + 1];
    char vm[MUSE_VM_MAX + 1];
    char token[MUSE_TOKEN_MAX + 1];
} s = {
    .volume = CONFIG_MUSE_DEFAULT_VOLUME,
    .speaker_on = true,
    .mic_gain = MUSE_MIC_GAIN_TUNED,
    .brightness = 100,
    .sleep_s = 120,   /* desk and dev boards: 2 min */
    .sleep_charged = true,
    .talk = MUSE_TALK_BUTTON,   /* "Button only" by default; boards without the choice ignore it */
    .haptics = true,
    .text_size = TEXT_SIZE_UNSET,
    .wifi_on = true,
    .host = DEFAULT_HOST,
};

static SemaphoreHandle_t s_lock;
#if CONFIG_MUSE_BRIGHTNESS_FLOOR
static int s_brightness_min = 10;   /* muse_settings_set_brightness_min */
#define BRIGHTNESS_MIN s_brightness_min
#else
#define BRIGHTNESS_MIN 10
#endif
/* StopWatch samples this at the next press, never during an active call. */
static atomic_bool s_voice_notes;
#if CONFIG_MUSE_MOTION_GESTURES
static atomic_bool s_lift_wake, s_face_down_quiet;
#endif
#if CONFIG_MUSE_APP_VIEW
static bool s_apps_on;
#endif
#if CONFIG_MUSE_UI_THEME
static atomic_uint s_theme;
static atomic_bool s_theme_chosen;                        /* a stored choice; none: the panel's default */
static atomic_uint s_theme_default = MUSE_THEME_AUTO;     /* muse_settings_set_theme_default */
#endif
static nvs_handle_t s_nvs;
static muse_setting_cb_t s_listener;
static int s_text_default = MUSE_TEXT_SMALL;
#if CONFIG_MUSE_AVATAR_SYNC
static atomic_uint s_avatar_source;
#endif
static muse_setting_cb_t s_observer;   /* a second listener: the musegadgets client's reports */
static void (*s_token_observer)(bool stored);   /* the hand-set token was stored (true) or cleared */

#define LOCKED(body) do { xSemaphoreTake(s_lock, portMAX_DELAY); body; xSemaphoreGive(s_lock); } while (0)

static int clampi(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* Missing keys leave the default in place. */
static void load_str(const char *key, char *out, size_t len)
{
    size_t n = len;
    nvs_get_str(s_nvs, key, out, &n);
}

static void load_u8(const char *key, uint8_t *out)
{
    nvs_get_u8(s_nvs, key, out);
}

static void save_u8(const char *key, uint8_t v)
{
    nvs_set_u8(s_nvs, key, v);
    nvs_commit(s_nvs);
}

static void save_str(const char *key, const char *v)
{
    nvs_set_str(s_nvs, key, v);
    nvs_commit(s_nvs);
}

/* A hand-set token, checked: an error means the store doesn't hold it. REMOVE_FAILED: NVS stored the new value;
 * only removing the old record failed. */
static esp_err_t token_store(const char *v)
{
    esp_err_t err = nvs_set_str(s_nvs, MUSE_SETTINGS_KEY_TOKEN, v);
    if (err == ESP_ERR_NVS_REMOVE_FAILED) {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "token not saved: %s", esp_err_to_name(err));
    }
    return err;
}

/* Off by default: no key at all, which takes no entry (and is what an owner change leaves). */
static void erase_key(const char *key)
{
    if (nvs_erase_key(s_nvs, key) == ESP_OK) {
        nvs_commit(s_nvs);
    }
}

static void notify(muse_setting_t what)
{
    if (s_listener) {
        s_listener(what);
    }
    if (s_observer) {
        s_observer(what);
    }
}

/* The text size someone chose. Before there were five sizes, "text_size"
 * kept one of three for small screens' full-screen replies: their Small
 * (unscii-8), Medium (Montserrat 14) and Large (Montserrat 20) are now Extra
 * small, Small and Large. */
static void load_text_size(void)
{
    static const uint8_t FROM_THREE[] = { MUSE_TEXT_XSMALL, MUSE_TEXT_SMALL, MUSE_TEXT_LARGE };
    uint8_t v;
    if (nvs_get_u8(s_nvs, TEXT_SIZE_KEY, &v) == ESP_OK) {
        s.text_size = v < MUSE_TEXT_SIZES ? v : TEXT_SIZE_UNSET;
    } else if (nvs_get_u8(s_nvs, "text_size", &v) == ESP_OK && v < sizeof(FROM_THREE)) {
        s.text_size = FROM_THREE[v];
    }
}

esp_err_t muse_settings_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS layout changed, erasing");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        return err;
    }
    s_lock = xSemaphoreCreateMutex();
    err = nvs_open(NS, NVS_READWRITE, &s_nvs);
    if (err != ESP_OK) {
        return err;
    }

    uint8_t b;
#if CONFIG_MUSE_MOTION_GESTURES
    if (nvs_get_u8(s_nvs, "lift_wake", &b) == ESP_OK) atomic_store(&s_lift_wake, b != 0);
    if (nvs_get_u8(s_nvs, "face_quiet", &b) == ESP_OK) atomic_store(&s_face_down_quiet, b != 0);
#endif
#if CONFIG_MUSE_UI_THEME
    bool theme_chosen = nvs_get_u8(s_nvs, "ui_theme_v1", &b) == ESP_OK && b <= MUSE_THEME_LIGHT;
    atomic_store(&s_theme, theme_chosen ? b : MUSE_THEME_AUTO);
    atomic_store(&s_theme_chosen, theme_chosen);
#endif
#if CONFIG_MUSE_AVATAR_SYNC
    b = MUSE_AVATAR_BUILTIN;
    load_u8("avatar_src_v1", &b);
    atomic_store(&s_avatar_source, b == MUSE_AVATAR_PERSONAL ? b : MUSE_AVATAR_BUILTIN);
#endif
    load_u8("volume", &s.volume);
    if (nvs_get_u8(s_nvs, "speaker", &b) == ESP_OK) {
        s.speaker_on = b;
    }
    load_u8("mic_gain", &s.mic_gain);
#if CONFIG_MUSE_BOARD_M5STACK_STOPWATCH_FAMILY && CONFIG_MUSE_REALTIME_VOICE
    if (nvs_get_u8(s_nvs, "voice_notes", &b) == ESP_OK) {
        atomic_store(&s_voice_notes, b != 0);
    }
#endif
    load_u8("bright", &s.brightness);
    nvs_get_u16(s_nvs, "sleep_s", &s.sleep_s);
    if (nvs_get_u8(s_nvs, "sleep_chg", &b) == ESP_OK) {
        s.sleep_charged = b != 0;
    }
    load_u8("talk", &s.talk);
    load_u8("rotation", &s.rotation);
    s.rotation &= 3;
    if (s.talk > MUSE_TALK_BUTTON) {
        s.talk = MUSE_TALK_BUTTON;
    }
    if (nvs_get_u8(s_nvs, "haptics", &b) == ESP_OK) {
        s.haptics = b;
    }
    if (nvs_get_u8(s_nvs, MUSE_SETTINGS_KEY_DEVELOPER, &b) == ESP_OK) {
        s.developer = b != 0;
    }
    load_text_size();
    if (nvs_get_u8(s_nvs, "wifi_on", &b) == ESP_OK) {
        s.wifi_on = b;
    }
    if (nvs_get_u8(s_nvs, "ble_on", &b) == ESP_OK) {
        s.ble_on = b;
    }
#if CONFIG_MUSE_APP_VIEW
    if (nvs_get_u8(s_nvs, "apps_on", &b) == ESP_OK) {
        s_apps_on = b;
    }
#endif
    load_str(MUSE_SETTINGS_KEY_SSID, s.ssid, sizeof(s.ssid));
    load_str(MUSE_SETTINGS_KEY_PASS, s.pass, sizeof(s.pass));
    load_str(MUSE_SETTINGS_KEY_HOST, s.host, sizeof(s.host));
    if (!muse_server_noise_allowed(s.host)) {
        /* Saved by firmware that allowed it: this build uses the default. */
        strlcpy(s.host, DEFAULT_HOST, sizeof(s.host));
    }
    load_str(MUSE_SETTINGS_KEY_VM, s.vm, sizeof(s.vm));
    /* A token that doesn't read back whole is none: no bytes of a failed read stay in use. */
    size_t token_n = sizeof(s.token);
    if (nvs_get_str(s_nvs, MUSE_SETTINGS_KEY_TOKEN, s.token, &token_n) != ESP_OK) {
        memset(s.token, 0, sizeof(s.token));
    }
    s.token[MUSE_TOKEN_MAX] = '\0';

    s.volume = clampi(s.volume, 0, 100);
    s.mic_gain = clampi(s.mic_gain, 0, MUSE_MIC_GAIN_MAX);
    s.brightness = clampi(s.brightness, BRIGHTNESS_MIN, 100);
    ESP_LOGI(TAG, "vol %d%s, mic %d dB, bright %d, sleep %ds, wifi %s (%s), ble %s, muse %s",
             s.volume, s.speaker_on ? "" : " (speaker off)", s.mic_gain, s.brightness, s.sleep_s, s.wifi_on ? "on" : "off",
             "network saved by Link", s.ble_on ? "on" : "off", s.token[0] ? "token set" : "no token");
    return ESP_OK;
}

void muse_settings_set_listener(muse_setting_cb_t cb)
{
    s_listener = cb;
}

#if CONFIG_MUSE_UI_THEME
muse_theme_mode_t muse_settings_theme(void) {
    return (muse_theme_mode_t)(atomic_load(&s_theme_chosen)?atomic_load(&s_theme):atomic_load(&s_theme_default));
}
void muse_settings_set_theme_default(muse_theme_mode_t mode) {
    if(mode>=MUSE_THEME_AUTO && mode<=MUSE_THEME_LIGHT)atomic_store(&s_theme_default,(unsigned)mode);
}
esp_err_t muse_settings_set_theme(muse_theme_mode_t mode) {
    if(mode<MUSE_THEME_AUTO || mode>MUSE_THEME_LIGHT)return ESP_ERR_INVALID_ARG;
    esp_err_t error=ESP_OK;
    LOCKED({
        if(!atomic_load(&s_theme_chosen) || (unsigned)mode!=atomic_load(&s_theme)) {
            error=nvs_set_u8(s_nvs,"ui_theme_v1",(uint8_t)mode);
            if(error==ESP_OK)error=nvs_commit(s_nvs);
            if(error==ESP_OK) {
                atomic_store(&s_theme,(unsigned)mode);
                atomic_store(&s_theme_chosen,true);
            } else if(atomic_load(&s_theme_chosen)) {
                /* Do not let a later unrelated settings commit persist a
                 * theme value whose failed commit was rolled back in RAM. */
                nvs_set_u8(s_nvs,"ui_theme_v1",(uint8_t)atomic_load(&s_theme));
            } else {
                /* Best-effort removal after a failed first write; RAM stays on the panel default. */
                esp_err_t erase_err=nvs_erase_key(s_nvs,"ui_theme_v1");
                if(erase_err!=ESP_OK && erase_err!=ESP_ERR_NVS_NOT_FOUND) {
                    ESP_LOGW(TAG,"ui_theme_v1 erase failed: %s",esp_err_to_name(erase_err));
                }
            }
        }
    });
    return error;
}
#endif

#if CONFIG_MUSE_AVATAR_SYNC
muse_avatar_source_t muse_settings_avatar_source(void) {
    return (muse_avatar_source_t)atomic_load(&s_avatar_source);
}

esp_err_t muse_settings_set_avatar_source(muse_avatar_source_t source) {
    if (source != MUSE_AVATAR_BUILTIN && source != MUSE_AVATAR_PERSONAL) return ESP_ERR_INVALID_ARG;
    esp_err_t err = ESP_OK;
    LOCKED({
        if (atomic_load(&s_avatar_source) != (unsigned)source) {
            err = nvs_set_u8(s_nvs, "avatar_src_v1", source);
            if (err == ESP_OK) err = nvs_commit(s_nvs);
            if (err == ESP_OK) atomic_store(&s_avatar_source, source);
            else {
                /* An unrelated setting must not later commit the source
                 * whose failed save was rolled back in RAM. */
                nvs_set_u8(s_nvs, "avatar_src_v1", (uint8_t)atomic_load(&s_avatar_source));
            }
        }
    });
    if (err == ESP_OK) notify(MUSE_SETTING_AVATAR);
    return err;
}
#endif

void muse_settings_set_observer(muse_setting_cb_t cb)
{
    s_observer = cb;
}

void muse_settings_set_token_observer(void (*cb)(bool stored))
{
    s_token_observer = cb;
}

static void token_changed(bool stored)
{
    if (s_token_observer) {
        s_token_observer(stored);
    }
}

int muse_settings_volume(void) { return s.volume; }
bool muse_settings_speaker_on(void) { return s.speaker_on; }
int muse_settings_mic_gain(void) { return s.mic_gain; }
int muse_settings_brightness(void) { return s.brightness; }
int muse_settings_sleep_s(void) { return s.sleep_s; }
bool muse_settings_sleep_when_charged(void) { return s.sleep_charged; }
muse_talk_mode_t muse_settings_talk_mode(void) { return (muse_talk_mode_t)s.talk; }
bool muse_settings_haptics(void) { return s.haptics; }
int muse_settings_rotation(void) { return s.rotation; }

/* The turn this boot runs, back in NVS over a write that can't be shown to have landed. */
static void rotation_put_back(void)
{
    nvs_set_u8(s_nvs, "rotation", s.rotation);
    nvs_commit(s_nvs);
}

esp_err_t muse_settings_set_rotation(int quarter_turns)
{
    const uint8_t want = (uint8_t)(quarter_turns & 3);
    esp_err_t err = nvs_set_u8(s_nvs, "rotation", want);
    if (err == ESP_ERR_NVS_REMOVE_FAILED) {
        err = ESP_OK;   /* written: only the old record stayed (as token_store) */
    }
    if (err == ESP_OK) {
        err = nvs_commit(s_nvs);
    }
    if (err != ESP_OK) {
        rotation_put_back();   /* undo a write that landed anyway; the read below decides */
    }
    uint8_t stored = 0;
    esp_err_t read = nvs_get_u8(s_nvs, "rotation", &stored);
    if (read == ESP_ERR_NVS_NOT_FOUND) {
        stored = 0;   /* no key: muse_settings_init keeps upright */
    } else if (read != ESP_OK) {
        if (err == ESP_OK) {
            rotation_put_back();   /* written but unconfirmed: "Not saved" mustn't turn the next boot */
        }
        return read;   /* the turn this boot runs stands */
    }
    s.rotation = stored & 3;
    return s.rotation == want ? ESP_OK : err != ESP_OK ? err : ESP_FAIL;
}

void muse_settings_set_talk_mode(muse_talk_mode_t mode)
{
    s.talk = mode <= MUSE_TALK_BUTTON ? mode : MUSE_TALK_BUTTON;
    save_u8("talk", s.talk);
    notify(MUSE_SETTING_TALK);
}

void muse_settings_set_haptics(bool on)
{
    s.haptics = on;
    save_u8("haptics", on);
    notify(MUSE_SETTING_HAPTICS);
}
bool muse_settings_developer(void) { return s.developer; }

void muse_settings_set_developer(bool on)
{
    if (s.developer == on) {
        return;
    }
    s.developer = on;
    if (on) {
        save_u8(MUSE_SETTINGS_KEY_DEVELOPER, 1);
    } else {
        erase_key(MUSE_SETTINGS_KEY_DEVELOPER);   /* off is the default: no key, as after an owner change */
    }
    ESP_LOGI(TAG, "developer mode %s", on ? "on" : "off");
    notify(MUSE_SETTING_DEVELOPER);
}
int muse_settings_text_size(void) { return s.text_size == TEXT_SIZE_UNSET ? s_text_default : s.text_size; }
bool muse_settings_wifi_on(void) { return s.wifi_on; }
bool muse_settings_ble_on(void) { return s.ble_on; }
bool muse_settings_voice_notes(void) { return atomic_load(&s_voice_notes); }
#if CONFIG_MUSE_MOTION_GESTURES
bool muse_settings_lift_wake(void) { return atomic_load(&s_lift_wake); }
bool muse_settings_face_down_quiet(void) { return atomic_load(&s_face_down_quiet); }
void muse_settings_set_lift_wake(bool on)
{
    atomic_store(&s_lift_wake, on);
    save_u8("lift_wake", on);
}
void muse_settings_set_face_down_quiet(bool on)
{
    atomic_store(&s_face_down_quiet, on);
    save_u8("face_quiet", on);
}
#endif

void muse_settings_set_voice_notes(bool on)
{
    atomic_store(&s_voice_notes, on);
    save_u8("voice_notes", on);
    notify(MUSE_SETTING_VOICE_NOTES);
}

#if CONFIG_MUSE_APP_VIEW
bool muse_settings_apps_on(void) { return s_apps_on; }

void muse_settings_set_apps_on(bool on)
{
    s_apps_on = on;
    save_u8("apps_on", on);
    /* Muse learns of the app commands, or that there are none, as it reconnects:
     * a planned restart, marked as one, off the UI's stack. */
    muse_restart_soon(MUSE_RESTART_OTHER);
}
#endif

/* Home Link owns the saved networks (this is the first); the local copy is only a fallback. */
void muse_settings_wifi(char ssid[MUSE_SSID_MAX + 1], char pass[MUSE_PASS_MAX + 1])
{
    if (muse_link_wifi_get(ssid, pass)) {
        return;
    }
    LOCKED({
        strlcpy(ssid, s.ssid, MUSE_SSID_MAX + 1);
        if (pass) {
            strlcpy(pass, s.pass, MUSE_PASS_MAX + 1);
        }
    });
}

void muse_settings_server_host(char out[MUSE_HOST_MAX + 1])
{
    LOCKED(strlcpy(out, s.host, MUSE_HOST_MAX + 1));
}

void muse_settings_vm_id(char out[MUSE_VM_MAX + 1])
{
    LOCKED(strlcpy(out, s.vm, MUSE_VM_MAX + 1));
}

void muse_settings_device_token(char out[MUSE_TOKEN_MAX + 1])
{
    LOCKED(strlcpy(out, s.token, MUSE_TOKEN_MAX + 1));
}

size_t muse_settings_device_token_len(void)
{
    size_t n;
    LOCKED(n = strlen(s.token));
    return n;
}

/* Valid before muse_settings_init() and in a boot that never runs it: the store is read through a read-only
 * handle of its own. Only the store saying there's nothing (no namespace yet, or no token) is "no token"; any
 * other error counts as one. */
bool muse_settings_token_set_or_unreadable(void)
{
    bool have = false;
    if (s_lock) {
        LOCKED(have = s.token[0] != '\0');
    }
    size_t n = 0;
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READONLY, &h);
    if (err == ESP_OK) {
        err = nvs_get_str(h, MUSE_SETTINGS_KEY_TOKEN, NULL, &n);
        nvs_close(h);
    }
    /* n counts the terminator: 1 is an empty token. */
    return have || (err == ESP_OK ? n > 1 : err != ESP_ERR_NVS_NOT_FOUND);
}

/* The bench volume (bench and
 * test mutes are RAM-only): vol=N sets the speaker in RAM, never in NVS, and
 * the saved values wait here until vol=saved or the next user or app change.
 * A reboot comes back at the saved volume (nothing was written). */
static bool s_vol_ram;              /* a bench volume is in effect */
static volatile uint32_t s_vol_changes;   /* every speaker change since boot */
static volatile muse_vol_by_t s_vol_by;   /* ...and who made the latest */
static uint8_t s_saved_volume;      /* ...and what NVS holds meanwhile */
static bool s_saved_speaker_on;

/* A user's or the app's change ends the bench volume: the saved values come
 * back (silently: the change that follows notifies), then the change applies
 * and is saved, so the saved volume never holds a bench value. */
static bool end_bench_volume(void)
{
    if (!s_vol_ram) {
        return false;
    }
    s_vol_ram = false;
    bool level = s.volume != s_saved_volume;
    s.volume = s_saved_volume;
    s.speaker_on = s_saved_speaker_on;
    return level;   /* the level moved back: a speaker-only change notifies it too */
}

static void count_change(muse_vol_by_t by)
{
    s_vol_by = by;   /* before the count, so a reader that sees the count sees who */
    s_vol_changes = s_vol_changes + 1;
}

uint32_t muse_settings_volume_changes(muse_vol_by_t *by)
{
    uint32_t n = s_vol_changes;
    if (by) {
        *by = s_vol_by;
    }
    return n;
}

void muse_settings_set_volume_by(int pct, muse_vol_by_t by)
{
    end_bench_volume();
    s.volume = clampi(pct, 0, 100);
    save_u8("volume", s.volume);
    count_change(by);
    notify(MUSE_SETTING_VOLUME);
}

void muse_settings_set_speaker_on_by(bool on, muse_vol_by_t by)
{
    bool level = end_bench_volume();
    s.speaker_on = on;
    save_u8("speaker", on);
    count_change(by);
    notify(MUSE_SETTING_SPEAKER);
    if (level) {
        notify(MUSE_SETTING_VOLUME);   /* the codec follows the saved level again */
    }
}

void muse_settings_set_volume(int pct)
{
    muse_settings_set_volume_by(pct, MUSE_VOL_BY_DEVICE);
}

void muse_settings_set_speaker_on(bool on)
{
    muse_settings_set_speaker_on_by(on, MUSE_VOL_BY_DEVICE);
}

void muse_settings_set_volume_ram(int pct)
{
    pct = clampi(pct, 0, 100);
    if (!s_vol_ram) {
        s_saved_volume = s.volume;
        s_saved_speaker_on = s.speaker_on;
        s_vol_ram = true;
    }
    if (pct > 0) {
        s.volume = (uint8_t)pct;
    }
    s.speaker_on = pct > 0;   /* 0 is off, the level kept, as a mute */
    count_change(MUSE_VOL_BY_BENCH);
    notify(MUSE_SETTING_VOLUME);
}

void muse_settings_volume_restore(void)
{
    if (!s_vol_ram) {
        return;
    }
    end_bench_volume();
    count_change(MUSE_VOL_BY_BENCH);   /* a bench restore is a change the gadget shows */
    notify(MUSE_SETTING_VOLUME);
}

bool muse_settings_volume_is_ram(void) { return s_vol_ram; }

int muse_settings_saved_speaker_volume(void)
{
    if (s_vol_ram) {
        return s_saved_speaker_on ? s_saved_volume : 0;
    }
    return s.speaker_on ? s.volume : 0;
}

void muse_settings_set_mic_gain(int db)
{
    s.mic_gain = clampi(db, 0, MUSE_MIC_GAIN_MAX);
    save_u8("mic_gain", s.mic_gain);
    notify(MUSE_SETTING_MIC_GAIN);
}

#if CONFIG_MUSE_BRIGHTNESS_FLOOR
void muse_settings_set_brightness_min(int pct)
{
    s_brightness_min = clampi(pct, 1, 100);
}

int muse_settings_brightness_min(void) { return s_brightness_min; }
#endif

void muse_settings_set_brightness(int pct)
{
    s.brightness = clampi(pct, BRIGHTNESS_MIN, 100);
    save_u8("bright", s.brightness);
    notify(MUSE_SETTING_BRIGHTNESS);
}

void muse_settings_set_sleep_s(int secs)
{
    s.sleep_s = clampi(secs, 0, 3600);
    nvs_set_u16(s_nvs, "sleep_s", s.sleep_s);
    nvs_commit(s_nvs);
    notify(MUSE_SETTING_SLEEP);
}

/* Device-local (no protocol field), so no listener hears it. */
void muse_settings_set_sleep_when_charged(bool always)
{
    s.sleep_charged = always;
    save_u8("sleep_chg", always);
}

void muse_settings_set_text_size(int size)
{
    s.text_size = clampi(size, MUSE_TEXT_XSMALL, MUSE_TEXT_XLARGE);
    save_u8(TEXT_SIZE_KEY, s.text_size);   /* the UI polls it */
}

void muse_settings_set_text_size_default(int size)
{
    s_text_default = clampi(size, MUSE_TEXT_XSMALL, MUSE_TEXT_XLARGE);
}

void muse_settings_set_wifi_on(bool on)
{
    s.wifi_on = on;
    save_u8("wifi_on", on);
    notify(MUSE_SETTING_WIFI);
}

void muse_settings_set_ble_on(bool on)
{
    s.ble_on = on;
    save_u8("ble_on", on);
    notify(MUSE_SETTING_BLE);
}

void muse_settings_set_wifi(const char *ssid, const char *pass)
{
    if (muse_link_wifi_set(ssid ? ssid : "", ssid && ssid[0] && pass ? pass : "")) {
        ESP_LOGI(TAG, "wifi network: %s", ssid && ssid[0] ? ssid : "(all forgotten)");
        notify(MUSE_SETTING_WIFI);
        return;
    }
    LOCKED({
        strlcpy(s.ssid, ssid ? ssid : "", sizeof(s.ssid));
        strlcpy(s.pass, s.ssid[0] && pass ? pass : "", sizeof(s.pass));
        save_str(MUSE_SETTINGS_KEY_SSID, s.ssid);
        save_str(MUSE_SETTINGS_KEY_PASS, s.pass);
    });
    ESP_LOGI(TAG, "wifi network: %s", s.ssid[0] ? s.ssid : "(forgotten)");
    notify(MUSE_SETTING_WIFI);
}

bool muse_settings_set_server_host(const char *host)
{
    if (!muse_server_noise_allowed(host)) {
        ESP_LOGW(TAG, "Muse server not allowed in this build; keeping the current one");
        return false;
    }
    const char *next = host && host[0] ? host : DEFAULT_HOST;
    bool changes = false;
    LOCKED({ changes = strncmp(s.host, next, sizeof(s.host) - 1) != 0; });
    /* Another server is another account, under any token: what Muse holds for the last one goes first. */
    if (changes) notify(MUSE_SETTING_ACCOUNT);
    LOCKED({
        strlcpy(s.host, next, sizeof(s.host));
        save_str(MUSE_SETTINGS_KEY_HOST, s.host);
    });
    notify(MUSE_SETTING_SERVER);
    return true;
}

void muse_settings_set_vm_id(const char *vm)
{
    bool changes = false;
    LOCKED({ changes = strncmp(s.vm, vm ? vm : "", sizeof(s.vm) - 1) != 0; });
    /* Another VM is another Muse to send to: notes saved for the last one never go to this one. */
    if (changes) notify(MUSE_SETTING_ACCOUNT);
    LOCKED({
        strlcpy(s.vm, vm ? vm : "", sizeof(s.vm));
        save_str(MUSE_SETTINGS_KEY_VM, s.vm);
    });
    notify(MUSE_SETTING_SERVER);
}

esp_err_t muse_settings_set_device_token(const char *token, bool append)
{
    esp_err_t err = ESP_OK;
    bool cleared = false, changes = false;
    /* Another account, or none: what Muse holds of the last one goes before the new token can be read. */
    LOCKED({
        size_t fits = (append ? strlen(s.token) : 0) + strlen(token ? token : "") <= MUSE_TOKEN_MAX;
        changes = fits && (append ? token && token[0] : strcmp(s.token, token ? token : "") != 0);
    });
    if (changes) notify(MUSE_SETTING_ACCOUNT);
    LOCKED({
        size_t have = append ? strlen(s.token) : 0;
        size_t add = strlen(token ? token : "");
        if (have + add > MUSE_TOKEN_MAX) {
            err = ESP_ERR_INVALID_SIZE;
        } else if (append) {
            memcpy(s.token + have, token, add);
            s.token[have + add] = '\0';
            err = token_store(s.token);
            if (err != ESP_OK) {
                memset(s.token + have, 0, add + 1);   /* the token before this part */
            }
        } else {
            err = token_store(token ? token : "");
            if (err == ESP_OK) {
                memset(s.token, 0, sizeof(s.token));   /* none of the old token stays past the new one */
                memcpy(s.token, token, add);
                s.token[add] = '\0';
            }
        }
        cleared = err == ESP_OK && s.token[0] == '\0';
    });
    if (err == ESP_OK) {
        notify(MUSE_SETTING_SERVER);
    }
    if (err != ESP_ERR_INVALID_SIZE) {
        /* Stored or replaced, or a write the store may have half taken: a token that may be new. Cleared: none. */
        token_changed(!cleared);
    }
    return err;
}

#if CONFIG_MUSE_WAKEWORD_ENABLE
/* The wake word opt-in, kept apart (and last) so builds without the feature
 * compile this file exactly as before. Read from NVS on first use, which is
 * muse_wakeword_init() after muse_settings_init(). Default off: listening is
 * an explicit opt-in. */
static bool s_wakeword_on, s_wakeword_loaded;

bool muse_settings_wakeword_on(void)
{
    if (!s_wakeword_loaded) {
        uint8_t b = 0;
        s_wakeword_on = nvs_get_u8(s_nvs, MUSE_SETTINGS_KEY_WAKEWORD, &b) == ESP_OK && b;
        s_wakeword_loaded = true;
    }
    return s_wakeword_on;
}

bool muse_settings_wakeword_saved(void)
{
    uint8_t v = 0;
    return s_nvs && nvs_get_u8(s_nvs, MUSE_SETTINGS_KEY_WAKEWORD, &v) == ESP_OK && v;
}

void muse_settings_set_wakeword_on(bool on)
{
    s_wakeword_on = on;
    s_wakeword_loaded = true;
    if (on) {
        save_u8(MUSE_SETTINGS_KEY_WAKEWORD, 1);
    } else {
        erase_key(MUSE_SETTINGS_KEY_WAKEWORD);
    }
    notify(MUSE_SETTING_WAKEWORD);
}
#endif

#if CONFIG_MUSE_PHOTO_NOTES
/* Photo with voice notes, kept apart like the wake word so builds without it
 * compile this file as before. Read from NVS on first use. Default off: the
 * camera takes photos only once the person turns it on. */
static atomic_bool s_photo_notes, s_photo_notes_loaded;

bool muse_settings_photo_notes(void)
{
    if (!atomic_load(&s_photo_notes_loaded)) {
        uint8_t b = 0;
        atomic_store(&s_photo_notes, nvs_get_u8(s_nvs, MUSE_SETTINGS_KEY_PHOTO_NOTES, &b) == ESP_OK && b);
        atomic_store(&s_photo_notes_loaded, true);
    }
    return atomic_load(&s_photo_notes);
}

void muse_settings_set_photo_notes(bool on)
{
    atomic_store(&s_photo_notes, on);
    atomic_store(&s_photo_notes_loaded, true);
    if (on) {
        save_u8(MUSE_SETTINGS_KEY_PHOTO_NOTES, 1);
    } else {
        erase_key(MUSE_SETTINGS_KEY_PHOTO_NOTES);
    }
}
#endif

/* An owner change: the live server, VM and token Muse talks to go now, so its session with the last owner's VM ends
 * (MUSE_SETTING_SERVER) before a new owner's setup completes. Their records went with the rest (main/owner_data.c);
 * everything else this file holds goes at the restart that follows. */
void muse_settings_forget_owner(void)
{
    if (s_lock) {
        LOCKED({
            strlcpy(s.host, DEFAULT_HOST, sizeof(s.host));
            s.vm[0] = '\0';
            memset(s.token, 0, sizeof(s.token));
        });
    }
    s.developer = false;
    ESP_LOGI(TAG, "owner change: Muse server, VM, device token and Developer mode back to their defaults");
    if (s_lock) {
        notify(MUSE_SETTING_SERVER);
        notify(MUSE_SETTING_DEVELOPER);
    }
    token_changed(false);   /* the hand-set token is gone: what's set up is read from the store again */
}
