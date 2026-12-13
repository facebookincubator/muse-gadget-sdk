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

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"

#include "muse_perf.h"
#include "muse_lang.h"
#include "muse_text.h"

#define HAPPY_SECS 1.6f

#define AWAKE_BIT BIT0   /* while !s_asleep */
#define NUDGE_BIT BIT1

static volatile muse_mode_t s_mode = MUSE_MODE_BOOT;
static volatile int64_t s_mode_since_us;
static volatile float s_level;
static volatile float s_progress;
static volatile int64_t s_last_poke_us;
static volatile int64_t s_happy_until_us;
static volatile uint32_t s_happy_seq;
#if CONFIG_MUSE_REPLY_NOTIFY
static volatile int64_t s_flash_start_us;   /* 0 = no reply flash */
#endif
static volatile bool s_asleep;
static volatile bool s_own_turn;

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
MUSE_CAPTION_BSS static char s_caption[MUSE_CAPTION_MAX];
static uint32_t s_caption_version;
static volatile int64_t s_hint_until_us;   /* hint caption expiry; 0 = none pending */
static muse_presence_t s_presence;   /* Muse's own status (s_lock) */
static char s_presence_text[MUSE_PRESENCE_TEXT_MAX];
static uint32_t s_presence_version;
static bool s_approval_woke;   /* the screen woke for the approval pending (s_lock) */
static volatile bool s_presence_shown;   /* the face shows the status (muse_state_show_presence) */
static SemaphoreHandle_t s_format_lock;
static EventGroupHandle_t s_wake;
static volatile int s_page_cols = 16, s_page_lines = 2;
static volatile int s_cjk_cols, s_cjk_lines;
static volatile int s_latin_cols, s_latin_lines;
static muse_power_t s_power = { .battery_pct = -1 };
static const char *TAG = "muse_state";
static muse_as_if_t s_as_if;   /* ">nap": as if on battery (s_lock) */

static float secs_since(int64_t us)
{
    return (float)(esp_timer_get_time() - us) / 1e6f;
}

void muse_state_init(void)
{
    static StaticSemaphore_t lock;
    s_format_lock = xSemaphoreCreateMutexStatic(&lock);
    static StaticEventGroup_t wake;
    s_wake = xEventGroupCreateStatic(&wake);
    xEventGroupSetBits(s_wake, AWAKE_BIT);
    int64_t now = esp_timer_get_time();
    s_mode_since_us = now;
    s_last_poke_us = now;
}

void muse_state_set_own_turn(bool own)
{
    s_own_turn = own;
}

bool muse_state_own_turn(void)
{
    return s_own_turn;
}

void muse_state_set_mode(muse_mode_t mode)
{
    if (mode == MUSE_MODE_IDLE || mode == MUSE_MODE_BOOT || mode == MUSE_MODE_OFF) {
        s_own_turn = false;   /* the turn is over (the panel's timer runs again) */
    }
    if (mode == s_mode) {
        return;
    }
    /* Shutting down wins over the voice pipeline finishing a turn. */
    if (s_mode == MUSE_MODE_OFF && mode != MUSE_MODE_IDLE) {
        return;
    }
    s_mode_since_us = esp_timer_get_time();
    s_mode = mode;
    muse_perf_mode(mode);
}

muse_mode_t muse_state_mode(float *secs_in_mode)
{
    if (secs_in_mode) {
        *secs_in_mode = secs_since(s_mode_since_us);
    }
    return s_mode;
}

void muse_state_set_level(float level)
{
    s_level = level < 0 ? 0 : (level > 1 ? 1 : level);
}

float muse_state_level(void)
{
    return s_level;
}

void muse_state_set_progress(float progress)
{
    s_progress = progress < 0 ? 0 : (progress > 1 ? 1 : progress);
}

float muse_state_progress(void)
{
    return s_progress;
}

/* Sets the caption and its expiry (0: none) in one step, so a hint's timer
 * can never land on a caption set after it. */
static void set_caption(int64_t until_us, const char *fmt, va_list ap)
{
    MUSE_CAPTION_BSS static char buf[sizeof(s_caption)];   /* too big for some callers' stacks */
    xSemaphoreTake(s_format_lock, portMAX_DELAY);
    /* A format the screen's language has ("LISTENING %.1fs"), then a caption
     * passed whole as "%s" (a turn's failure). */
    vsnprintf(buf, sizeof(buf), muse_lang_message(fmt), ap);
    const char *shown = muse_lang_message(buf);
    if (shown != buf) {
        strlcpy(buf, shown, sizeof(buf));
    }
    muse_text_to_caption(buf, sizeof(buf));   /* replies have curly quotes and dashes */

    portENTER_CRITICAL(&s_lock);
    if (strcmp(buf, s_caption) != 0) {
        memcpy(s_caption, buf, sizeof(s_caption));
        s_caption_version++;
    }
    s_hint_until_us = until_us;
    portEXIT_CRITICAL(&s_lock);
    xSemaphoreGive(s_format_lock);
}

void muse_state_set_caption(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    set_caption(0, fmt, ap);
    va_end(ap);
}

static void set_hint(uint32_t duration_ms, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    set_caption(esp_timer_get_time() + duration_ms * 1000LL, fmt, ap);
    va_end(ap);
}

void muse_state_set_hint(const char *text)
{
    muse_state_set_hint_for(text, MUSE_HINT_MS);
}

void muse_state_set_hint_for(const char *text, uint32_t duration_ms)
{
    set_hint(duration_ms, "%s", text);
}

bool muse_state_hint_pending(void)
{
    portENTER_CRITICAL(&s_lock);
    bool pending = s_hint_until_us && esp_timer_get_time() <= s_hint_until_us;
    portEXIT_CRITICAL(&s_lock);
    return pending;
}

bool muse_state_caption(char *out, size_t out_len, uint32_t *version)
{
    bool changed = false;
    portENTER_CRITICAL(&s_lock);
    if (s_hint_until_us && esp_timer_get_time() > s_hint_until_us) {
        s_hint_until_us = 0;
        if (s_caption[0]) {
            s_caption[0] = '\0';
            s_caption_version++;   /* the UI redraws: the hint is gone */
        }
    }
    if (*version != s_caption_version) {
        strlcpy(out, s_caption, out_len);
        *version = s_caption_version;
        changed = true;
    }
    portEXIT_CRITICAL(&s_lock);
    return changed;
}

void muse_state_set_presence(muse_presence_t presence, const char *text)
{
    char label[MUSE_PRESENCE_TEXT_MAX];
    if (strlcpy(label, text ? text : "", sizeof(label)) >= sizeof(label)) {
        /* Cut before a character that didn't fit whole, not inside it. */
        size_t n = sizeof(label) - 1, lead = n;
        while (lead && ((unsigned char)label[lead - 1] & 0xc0) == 0x80) {
            lead--;
        }
        if (lead) {
            unsigned char c = (unsigned char)label[lead - 1];
            size_t len = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 1;
            if (n - (lead - 1) < len) {
                label[lead - 1] = '\0';
            }
        }
    }
    muse_text_to_label(label, sizeof(label));   /* the state label's font: no emoji, stand-ins for curly quotes */

    portENTER_CRITICAL(&s_lock);
    /* Wakes once per approval: a reconnect's bootstrap repeating one still
     * pending (UNKNOWN between them) doesn't count as a new one. */
    bool approval = presence == MUSE_PRESENCE_APPROVAL && !s_approval_woke;
    if (presence == MUSE_PRESENCE_APPROVAL) {
        s_approval_woke = true;
    } else if (presence != MUSE_PRESENCE_UNKNOWN) {
        s_approval_woke = false;
    }
    if (presence != s_presence || strcmp(label, s_presence_text) != 0) {
        s_presence = presence;
        strlcpy(s_presence_text, label, sizeof(s_presence_text));
        s_presence_version++;
    }
    portEXIT_CRITICAL(&s_lock);
    if (approval && s_presence_shown) {
        if (muse_state_asleep()) {
            muse_state_set_asleep(false);
        }
        muse_state_poke();
    }
}

void muse_state_show_presence(bool shown)
{
    s_presence_shown = shown;
}

bool muse_state_presence(muse_presence_t *presence, char *text, size_t text_len, uint32_t *version)
{
    bool changed = false;
    portENTER_CRITICAL(&s_lock);
    if (*version != s_presence_version) {
        *presence = s_presence;
        strlcpy(text, s_presence_text, text_len);
        *version = s_presence_version;
        changed = true;
    }
    portEXIT_CRITICAL(&s_lock);
    return changed;
}

void muse_state_set_page(int cols, int lines)
{
    s_page_cols = cols;
    s_page_lines = lines;
}

void muse_state_set_cjk_page(int cols, int lines)
{
    s_cjk_cols = cols;
    s_cjk_lines = lines;
}

void muse_state_set_latin_page(int cols, int lines)
{
    s_latin_cols = cols;
    s_latin_lines = lines;
}

void muse_state_page(const char *text, int *cols, int *lines)
{
    if (s_cjk_cols > 0 && muse_text_has_cjk(text)) {
        *cols = s_cjk_cols;
        *lines = s_cjk_lines;
    } else if (s_latin_cols > 0 && muse_text_has_latin(text)) {
        *cols = s_latin_cols;
        *lines = s_latin_lines;
    } else {
        *cols = s_page_cols;
        *lines = s_page_lines;
    }
}

void muse_state_set_power(const muse_power_t *power)
{
    bool was = muse_state_on_battery();
    portENTER_CRITICAL(&s_lock);
    s_power = *power;
    portEXIT_CRITICAL(&s_lock);
    if (muse_state_on_battery() != was) {
        muse_state_nudge();
    }
}

muse_power_t muse_state_power(void)
{
    portENTER_CRITICAL(&s_lock);
    muse_power_t p = s_power;
    portEXIT_CRITICAL(&s_lock);
    return p;
}

bool muse_state_on_battery(void)
{
    bool expired;
    portENTER_CRITICAL(&s_lock);
    muse_power_t p = s_power;
    bool as_if = muse_as_if_on(&s_as_if, esp_timer_get_time(), &expired);
    portEXIT_CRITICAL(&s_lock);
    if (expired) {
        /* A forced low-power test on USB dropped the Mosaico's USB link, and the device, still "as if on
         * battery", stayed asleep and out of reach. */
        ESP_LOGI(TAG, "as if on battery (bench nap): ended by itself after %d min", (int)(MUSE_AS_IF_BATTERY_US / 60000000));
        muse_state_nudge();
    }
    return as_if || muse_power_real_battery(&p);
}

bool muse_state_on_battery_real(void)
{
    muse_power_t p = muse_state_power();
    return muse_power_real_battery(&p);
}

void muse_state_set_as_if_battery(bool on)
{
    portENTER_CRITICAL(&s_lock);
    bool was = s_as_if.on;
    muse_as_if_set(&s_as_if, on, esp_timer_get_time());
    portEXIT_CRITICAL(&s_lock);
    if (on != was) {
        if (on) {
            ESP_LOGI(TAG, "as if on battery (bench nap): on, for %d min at most", (int)(MUSE_AS_IF_BATTERY_US / 60000000));
        } else {
            ESP_LOGI(TAG, "as if on battery (bench nap): off");
        }
        muse_state_nudge();
    }
}

static void (*volatile s_poke_listener)(void);

void muse_state_set_poke_listener(void (*fn)(void))
{
    s_poke_listener = fn;
}

void muse_state_poke(void)
{
    s_last_poke_us = esp_timer_get_time();
    void (*fn)(void) = s_poke_listener;
    if (fn) {
        fn();
    }
}

float muse_state_idle_secs(void)
{
    return secs_since(s_last_poke_us);
}

void muse_state_set_asleep(bool asleep)
{
    if (!asleep) {
        muse_state_poke();
    }
    s_asleep = asleep;
    if (asleep) {
        xEventGroupClearBits(s_wake, AWAKE_BIT);
    } else {
        xEventGroupSetBits(s_wake, AWAKE_BIT);
    }
}

bool muse_state_asleep(void)
{
    return s_asleep;
}

void muse_state_wait_awake(uint32_t timeout_ms)
{
    xEventGroupWaitBits(s_wake, AWAKE_BIT | NUDGE_BIT, pdFALSE, pdFALSE,
#if CONFIG_MUSE_AVATAR_SYNC
                       timeout_ms == UINT32_MAX ? portMAX_DELAY :
#endif
                       pdMS_TO_TICKS(timeout_ms));
    xEventGroupClearBits(s_wake, NUDGE_BIT);
}

void muse_state_nudge(void)
{
    if (s_wake) {   /* reachable before muse_state's init (an owner change replayed at boot) */
        xEventGroupSetBits(s_wake, NUDGE_BIT);
    }
}

#if CONFIG_MUSE_REPLY_NOTIFY
#define FLASH_SECS 0.9f

void muse_state_flash(void)
{
    if (muse_state_asleep()) {
        muse_state_set_asleep(false);
    }
    muse_state_poke();
    s_flash_start_us = esp_timer_get_time();
}

float muse_state_flash_level(void)
{
    int64_t start = s_flash_start_us;
    if (!start) {
        return 0;
    }
    float t = (float)(esp_timer_get_time() - start) / 1e6f;
    if (t < 0 || t >= FLASH_SECS) {
        s_flash_start_us = 0;
        return 0;
    }
    /* Two pulses, like a phone's double buzz: each rises fast, fades out. */
    float half = FLASH_SECS / 2;
    float x = (t < half ? t : t - half) / half;
    return x < 0.15f ? x / 0.15f : (1.0f - x) / 0.85f;
}
#endif

void muse_state_make_happy(void)
{
    s_happy_until_us = esp_timer_get_time() + (int64_t)(HAPPY_SECS * 1e6f);
    s_happy_seq++;
    muse_state_poke();
}

uint32_t muse_state_happy_seq(void)
{
    return s_happy_seq;
}

float muse_state_happiness(void)
{
    float left = (float)(s_happy_until_us - esp_timer_get_time()) / 1e6f;
    if (left <= 0) {
        return 0;
    }
    /* Ease out over the last 0.4 s. */
    return left > 0.4f ? 1.0f : left / 0.4f;
}
