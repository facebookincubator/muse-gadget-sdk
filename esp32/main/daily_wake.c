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

#include "daily_wake.h"

#if CONFIG_HOMEHUB_DAILY_WAKE

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#include "config_store.h"
#include "daily_wake_core.h"
#include "image_fetch.h"
#include "led_status.h"
#include "muse_bootguard.h"
#include "ota.h"
#include "reterminal_battery.h"
#include "wifi_mgr.h"

static const char *TAG = "link.dwake";

// The reTerminal E1001/E1002's pins this module holds or wakes on.
#define GREEN_GPIO        CONFIG_HOMEHUB_BUTTON_GPIO   // the setup button
#define WAKE_GPIO         CONFIG_HOMEHUB_DAILY_WAKE_WAKE_GPIO
#define WAKE2_GPIO        CONFIG_HOMEHUB_DAILY_WAKE_WAKE2_GPIO
#define EPD_RST_GPIO      12   // high through the sleep: the panel stays in its own deep sleep
#define BATTERY_EN_GPIO   21   // the battery divider, off through the sleep

#define WALL_CLOCK_SET_AFTER 1704067200LL   // 2024-01-01, as app.c
#define EARLY_SLACK_S     120               // a scheduled wake this close to the window stays up
#define EARLY_MAX_S       (3 * 3600)        // further out than this isn't an early wake
#define DRIFT_PCT         3                 // the margin for the RTC's drift over a sleep
#define MIN_MARGIN_S      300
#define MIN_SLEEP_S       60
#define NO_CLOCK_RETRY_S  3600              // no wall clock at all: try again in an hour
#define LOOP_MS           50
#define DEBOUNCE_MS       30

_Static_assert(CONFIG_HOMEHUB_DAILY_WAKE_START_MIN < CONFIG_HOMEHUB_DAILY_WAKE_END_MIN,
               "the morning window can't cross midnight");

static const dw_policy_t s_policy = {
    .window_start_min = CONFIG_HOMEHUB_DAILY_WAKE_START_MIN,
    .window_end_min = CONFIG_HOMEHUB_DAILY_WAKE_END_MIN,
    .early_max_s = EARLY_MAX_S,
    .button_awake_s = CONFIG_HOMEHUB_DAILY_WAKE_BUTTON_AWAKE_S,
    .after_draw_s = 60,
    .after_command_s = 60,
    .schedule_fallback_s = 40 * 60,
};

// ---- The history (NVS) -------------------------------------------------------
//
// One record per sleep, in a ring of HISTORY_LEN, printed at a power-on boot:
// a discharge test reads how the battery fell and how each wake went without
// a serial cable attached while it ran.

#define HISTORY_LEN 48
#define NVS_NS      "dwake"

typedef struct __attribute__((packed)) {
    uint32_t slept_at;      // wall clock (UTC) when it went to sleep, 0 unknown
    uint32_t sleep_s;       // the sleep it asked for
    uint16_t battery_mv;    // 0 unknown
    uint16_t awake_s;       // this wake's length
    int16_t drift_s;        // SNTP minus the RTC's own time at this wake, 0 unknown
    uint8_t why;            // dw_wake_t, or 3 for an early wake sent back to sleep
    uint8_t flags;          // bit 0: drawn, bit 1: clock set by SNTP
} dw_record_t;

typedef struct {
    uint16_t next;
    uint16_t count;
    dw_record_t rec[HISTORY_LEN];
} dw_history_t;

static const char *why_name(uint8_t why) {
    switch (why) {
        case DW_WAKE_POWER_ON: return "power-on";
        case DW_WAKE_SCHEDULE: return "morning";
        case DW_WAKE_BUTTON:   return "button";
        case 3:                return "early";
        default:               return "?";
    }
}

static void history_append(const dw_record_t *r) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    dw_history_t *hist = calloc(1, sizeof(*hist));
    if (hist) {
        size_t len = sizeof(*hist);
        if (nvs_get_blob(h, "hist", hist, &len) != ESP_OK || len != sizeof(*hist) || hist->next >= HISTORY_LEN
            || hist->count > HISTORY_LEN) {
            memset(hist, 0, sizeof(*hist));
        }
        hist->rec[hist->next] = *r;
        hist->next = (hist->next + 1) % HISTORY_LEN;
        if (hist->count < HISTORY_LEN) hist->count++;
        if (nvs_set_blob(h, "hist", hist, sizeof(*hist)) == ESP_OK) nvs_commit(h);
        free(hist);
    }
    nvs_close(h);
}

static void history_print(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    dw_history_t *hist = calloc(1, sizeof(*hist));
    size_t len = sizeof(*hist);
    if (hist && nvs_get_blob(h, "hist", hist, &len) == ESP_OK && len == sizeof(*hist) && hist->count
        && hist->count <= HISTORY_LEN && hist->next < HISTORY_LEN) {
        ESP_LOGI(TAG, "history (oldest first, local time):");
        for (int i = 0; i < hist->count; i++) {
            const dw_record_t *r = &hist->rec[(hist->next + HISTORY_LEN - hist->count + i) % HISTORY_LEN];
            char when[24] = "?";
            if (r->slept_at) {
                time_t t = r->slept_at;
                struct tm tm;
                localtime_r(&t, &tm);
                strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tm);
            }
            ESP_LOGI(TAG, "  %s %-8s awake %5us, battery %4u mV, drift %+ds, slept %lus%s%s", when,
                     why_name(r->why), r->awake_s, r->battery_mv, r->drift_s, (unsigned long)r->sleep_s,
                     (r->flags & 1) ? ", drawn" : "", (r->flags & 2) ? ", sntp" : "");
        }
    }
    free(hist);
    nvs_close(h);
}

// ---- State --------------------------------------------------------------------

#define RTC_MAGIC 0x44574B31u   // "DWK1"
// Kept through the deep sleep (not through a power-on or reset).
RTC_DATA_ATTR static uint32_t s_rtc_magic;
// When the last image was drawn (wall clock), so a wake inside a window that
// already has its image doesn't wait for another.
RTC_DATA_ATTR static time_t s_rtc_last_draw;

static dw_wake_t s_why;
static int s_wake_gpio = -1;          // the button that woke it, if one did
static bool s_keep_panel;
static dw_awake_t s_awake;
// A mutex, not a spinlock: the core calls localtime_r, which takes a libc
// lock. Every caller is a task (download, session, this module's own).
static StaticSemaphore_t s_lock_buf;
static SemaphoreHandle_t s_lock;
#define LOCK()   xSemaphoreTake(s_lock, portMAX_DELAY)
#define UNLOCK() xSemaphoreGive(s_lock)
static volatile bool s_synced;
static volatile int16_t s_drift_s;
static bool s_drawn;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static bool clock_known(time_t *out) {
    time_t t = time(NULL);
    if (out) *out = t;
    return (int64_t)t >= WALL_CLOCK_SET_AFTER;
}

// ---- Boot ---------------------------------------------------------------------

// What the clock read at the boot, before anything could set it (device-key
// auth runs SNTP of its own as soon as Wi-Fi is up): the sleep's drift is
// measured against it.
static time_t s_rtc_wall_at_start;
static int64_t s_rtc_us_at_start;

void daily_wake_boot(void) {
    s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf);
    setenv("TZ", CONFIG_HOMEHUB_DAILY_WAKE_TZ, 1);
    tzset();
    // The pins held low or high through the sleep, and the wake pins' RTC
    // mode, go back to the drivers that own them.
    gpio_deep_sleep_hold_dis();
    gpio_hold_dis(EPD_RST_GPIO);
    gpio_hold_dis(BATTERY_EN_GPIO);
    rtc_gpio_deinit(GREEN_GPIO);
    rtc_gpio_deinit(WAKE_GPIO);
    rtc_gpio_deinit(WAKE2_GPIO);

    bool from_sleep = s_rtc_magic == RTC_MAGIC;
    s_rtc_magic = 0;
    if (!from_sleep) s_rtc_last_draw = 0;
    // A button wins over the timer if both fired.
    uint32_t causes = esp_sleep_get_wakeup_causes();
    if (from_sleep && (causes & BIT(ESP_SLEEP_WAKEUP_EXT1))) {
        s_why = DW_WAKE_BUTTON;
        uint64_t bits = esp_sleep_get_ext1_wakeup_status();
        if (bits & (1ULL << GREEN_GPIO)) s_wake_gpio = GREEN_GPIO;
        else if (bits & (1ULL << WAKE_GPIO)) s_wake_gpio = WAKE_GPIO;
        else if (bits & (1ULL << WAKE2_GPIO)) s_wake_gpio = WAKE2_GPIO;
    } else if (from_sleep && (causes & BIT(ESP_SLEEP_WAKEUP_TIMER))) {
        s_why = DW_WAKE_SCHEDULE;
    } else {
        s_why = DW_WAKE_POWER_ON;
    }
    // Every boot keeps the panel's picture, a restart (power loss, crash,
    // reflash) as much as a wake: a "Connected" screen would replace the
    // last image with nothing worth reading. The status screen still shows
    // while unpaired.
    s_keep_panel = true;
    time_t wall = 0;
    bool known = clock_known(&wall);
    s_rtc_wall_at_start = known ? wall : 0;
    s_rtc_us_at_start = esp_timer_get_time();
    dw_awake_begin(&s_awake, &s_policy, s_why, now_ms(), wall, known, s_rtc_last_draw);
    char when[24] = "unknown";
    if (known) {
        struct tm tm;
        localtime_r(&wall, &tm);
        strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm);
    }
    ESP_LOGI(TAG, "woke: %s%s%s (clock %s, window %02d:%02d-%02d:%02d)", why_name(s_why),
             s_wake_gpio >= 0 ? ", " : "", s_wake_gpio < 0 ? "" : s_wake_gpio == GREEN_GPIO ? "setup button"
                                                     : s_wake_gpio == WAKE_GPIO ? "wake button" : "second wake button",
             when, CONFIG_HOMEHUB_DAILY_WAKE_START_MIN / 60, CONFIG_HOMEHUB_DAILY_WAKE_START_MIN % 60,
             CONFIG_HOMEHUB_DAILY_WAKE_END_MIN / 60, CONFIG_HOMEHUB_DAILY_WAKE_END_MIN % 60);
    if (s_why == DW_WAKE_POWER_ON) history_print();
}

bool daily_wake_keep_panel(void) {
    // Not set up (a setup reset restarts into this): the status screen, for
    // pairing. SAFE mode: the status screen, for its error.
    return s_keep_panel && config_setup_complete() && muse_bootguard_mode() != MUSE_BOOT_SAFE;
}

// ---- Hooks --------------------------------------------------------------------

void daily_wake_command(void) {
    LOCK();
    dw_awake_command(&s_awake, &s_policy, now_ms());
    UNLOCK();
}

void daily_wake_image_gone(void) {
    LOCK();
    dw_awake_image_gone(&s_awake);
    UNLOCK();
}

void daily_wake_drawn(void) {
    time_t wall = 0;
    if (!clock_known(&wall)) wall = 0;
    LOCK();
    s_drawn = true;
    dw_awake_drawn(&s_awake, &s_policy, now_ms(), wall);
    UNLOCK();
    ESP_LOGI(TAG, "image drawn");
}

// ---- The clock ----------------------------------------------------------------

static bool s_sntp_started;

// ESP-NETIF has one SNTP client. Another module may have started it first
// (device-key authentication does at boot), so this one doesn't take its
// sync callback: it starts the client only if nothing has, and watches for
// the clock to be set (sntp_poll()). False if the client couldn't be started
// (the caller tries again later).
static bool sntp_begin(void) {
    if (esp_sntp_enabled()) {
        ESP_LOGI(TAG, "SNTP already running: following it");
        s_sntp_started = true;
        return true;
    }
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(CONFIG_HOMEHUB_DAILY_WAKE_NTP_SERVER);
    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SNTP: %s (trying again)", esp_err_to_name(err));
        return false;
    }
    s_sntp_started = true;
    return true;
}

// SNTP set the clock: lwIP reports the sync, or the wall clock stepped
// against the uptime (a first set after a power-on, or a correction). The
// step against what the RTC kept is the sleep's drift.
static void sntp_poll(void) {
    if (s_synced || !s_sntp_started) return;
    time_t t = time(NULL);
    int64_t predicted = s_rtc_wall_at_start + (esp_timer_get_time() - s_rtc_us_at_start) / 1000000;
    int64_t d = (int64_t)t - predicted;
    bool had_clock = s_rtc_wall_at_start >= WALL_CLOCK_SET_AFTER;
    bool stepped = had_clock ? (d >= 2 || d <= -2) : (int64_t)t >= WALL_CLOCK_SET_AFTER;
    if (!stepped && sntp_get_sync_status() != SNTP_SYNC_STATUS_COMPLETED) return;
    if (had_clock) s_drift_s = (int16_t)(d > INT16_MAX ? INT16_MAX : d < INT16_MIN ? INT16_MIN : d);
    s_synced = true;
}

// ---- Sleep ----------------------------------------------------------------------

static bool button_down(int gpio) { return gpio_get_level(gpio) == 0; }

// The claims sleep_blocker() takes, held into the sleep so nothing it guards
// starts in the meantime.
static bool s_held_ota, s_held_panel, s_held_auth, s_held_discover;

static void release_claims(void) {
    if (s_held_discover) app_discover_release();
    if (s_held_auth) app_auth_release();
    if (s_held_panel) led_status_release_panel();
    if (s_held_ota) ota_release(OTA_OWNER_WIFI);
    s_held_ota = s_held_panel = s_held_auth = s_held_discover = false;
}

// NULL, with every claim held, when the board may sleep now; otherwise why
// not, with none held.
static const char *sleep_blocker(void) {
    if (!config_setup_complete()) return "setup";
    if (muse_bootguard_mode() == MUSE_BOOT_SAFE) return "SAFE mode";
    if (button_down(GREEN_GPIO) || button_down(WAKE_GPIO) || button_down(WAKE2_GPIO)) return "button held";
    // A new image still on trial: its health check needs the board up, or
    // the next boot rolls back an update that worked. A state that can't be
    // read counts as on trial.
    bool on_trial = true;
    if (app_image_rollback_pending(&on_trial) != ESP_OK || on_trial) return "update check";
    // An update's slot (a Wi-Fi or Bluetooth update claims it first).
    if (!(s_held_ota = ota_claim(OTA_OWNER_WIFI))) return "update";
    // The panel: a deep sleep mid-refresh would cut its power.
    if (!(s_held_panel = led_status_claim_panel())) {
        release_claims();
        return "panel refresh";
    }
    // A device-token refresh: it rotates the single-use refresh token, and a
    // sleep between the server's answer and the NVS write would leave the
    // gadget holding a spent one.
    if (!(s_held_auth = app_auth_claim())) {
        release_claims();
        return "token refresh";
    }
    // A device.discover scan (~25 s on a /24, ~50 s at the 1024-host cap: it
    // can outlast its command's minute). discover_task() restarts that minute
    // before it frees the slot, so the reply goes out before any sleep.
    if (!(s_held_discover = app_discover_claim())) {
        release_claims();
        return "network scan";
    }
    // Last, the download slot (never released: the sleep follows).
    if (!image_fetch_claim()) {
        release_claims();
        return "download";
    }
    return NULL;
}

// Holds sleep_blocker()'s claims. Returns only if the sleep's timer can't be
// set (the claims are then released and the board stays up).
static void go_to_sleep(uint8_t why, int64_t sleep_s) {
    if (esp_sleep_enable_timer_wakeup((uint64_t)sleep_s * 1000000ULL) != ESP_OK) {
        ESP_LOGE(TAG, "can't set the sleep timer (%llds): staying awake", (long long)sleep_s);
        image_fetch_release();
        release_claims();
        return;
    }
    const int wake_pins[] = {GREEN_GPIO, WAKE_GPIO, WAKE2_GPIO};
    uint64_t mask = 0;
    for (size_t i = 0; i < sizeof(wake_pins) / sizeof(wake_pins[0]); i++) mask |= 1ULL << wake_pins[i];
    esp_err_t ext1 = esp_sleep_enable_ext1_wakeup_io(mask, ESP_EXT1_WAKEUP_ANY_LOW);
    if (ext1 != ESP_OK) ESP_LOGE(TAG, "the buttons can't wake it (%s): the timer only", esp_err_to_name(ext1));
    // The last draw, as dw_awake_clock_set() last dated it (earlier or later
    // than the retained clock said), is kept through the sleep.
    s_rtc_last_draw = s_awake.last_draw;
    time_t wall = 0;
    bool known = clock_known(&wall);
    int mv = 0, pct = 0;
    if (!reterminal_battery_read(&mv, &pct)) mv = 0;
    int64_t awake_s = esp_timer_get_time() / 1000000;
    dw_record_t rec = {
        .slept_at = known ? (uint32_t)wall : 0,
        .sleep_s = (uint32_t)sleep_s,
        .battery_mv = (uint16_t)mv,
        .awake_s = (uint16_t)(awake_s > UINT16_MAX ? UINT16_MAX : awake_s),
        .drift_s = s_drift_s,
        .why = why,
        .flags = (s_drawn ? 1 : 0) | (s_synced ? 2 : 0),
    };
    history_append(&rec);
    char next[24] = "?";
    if (known) {
        time_t t = wall + sleep_s;
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(next, sizeof(next), "%a %H:%M", &tm);
    }
    ESP_LOGI(TAG, "sleeping %llds (wake about %s), awake %llds, battery %d mV, drift %+ds",
             (long long)sleep_s, next, (long long)awake_s, mv, s_drift_s);

    esp_wifi_stop();
    gpio_set_level(BATTERY_EN_GPIO, 0);
    gpio_hold_en(BATTERY_EN_GPIO);
    gpio_set_level(EPD_RST_GPIO, 1);
    gpio_hold_en(EPD_RST_GPIO);
    // On the ESP32-S3 a pad's hold lasts through deep sleep only with this.
    gpio_deep_sleep_hold_en();
    for (size_t i = 0; i < sizeof(wake_pins) / sizeof(wake_pins[0]); i++) {
        rtc_gpio_pulldown_dis(wake_pins[i]);
        rtc_gpio_pullup_en(wake_pins[i]);
    }
    esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
    s_rtc_magic = RTC_MAGIC;
    vTaskDelay(pdMS_TO_TICKS(50));   // the log line out of the UART
    esp_deep_sleep_start();
}

// ---- The task -------------------------------------------------------------------

static void daily_wake_task(void *arg) {
    (void)arg;
    const gpio_config_t in = {
        .pin_bit_mask = 1ULL << WAKE_GPIO | 1ULL << WAKE2_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&in);
    bool clock_applied = false;
    // SNTP starts once Wi-Fi is up; a start that fails is tried again, 5 s
    // later at first, doubling up to a minute.
    int64_t sntp_next_ms = 0, sntp_backoff_ms = 5000;
    // Debounced state: the press that woke the board doesn't count again.
    dw_button_t buttons[3] = {{true, -1}, {true, -1}, {true, -1}};
    const int pins[3] = {GREEN_GPIO, WAKE_GPIO, WAKE2_GPIO};
    int64_t last_block_log_ms = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(LOOP_MS));
        int64_t now = now_ms();

        for (int i = 0; i < 3; i++) {
            if (!dw_debounce(&buttons[i], button_down(pins[i]), now, DEBOUNCE_MS)) continue;
            // Any press keeps it awake. The setup button's double tap and
            // hold stay button.c's.
            ESP_LOGI(TAG, "%s button pressed", pins[i] == GREEN_GPIO ? "setup" : pins[i] == WAKE_GPIO ? "wake" : "second wake");
            LOCK();
            dw_awake_press(&s_awake, &s_policy, now);
            UNLOCK();
        }

        if (!s_sntp_started && now >= sntp_next_ms && wifi_mgr_is_connected() && !sntp_begin()) {
            sntp_next_ms = now + sntp_backoff_ms;
            if (sntp_backoff_ms < 60000) sntp_backoff_ms *= 2;
        }

        sntp_poll();
        time_t wall = 0;
        if (s_synced && !clock_applied && clock_known(&wall)) {
            clock_applied = true;
            if (s_why == DW_WAKE_POWER_ON) {
                ESP_LOGI(TAG, "clock set by SNTP");
            } else {
                ESP_LOGI(TAG, "clock set by SNTP (the sleep's drift %+d s)", s_drift_s);
            }
            LOCK();
            dw_awake_clock_set(&s_awake, &s_policy, now, wall);
            UNLOCK();
        }

        // A scheduled wake SNTP showed to be early goes back to sleep until
        // the window, as soon as nothing (a button, a command, a blocker)
        // holds it up: checked every pass, so a blocker that clears is enough.
        // The lock is held from the check to the sleep: a command or a press
        // after the check waits, and never gets its time cut off.
        if (clock_applied && s_why == DW_WAKE_SCHEDULE && clock_known(&wall)
            && dw_woke_early_for(wall, &s_policy, EARLY_SLACK_S)) {
            LOCK();
            const char *why = dw_awake_quiet(&s_awake, now) ? sleep_blocker() : "busy";
            if (!why) {
                int64_t s = dw_sleep_seconds(wall, true, CONFIG_HOMEHUB_DAILY_WAKE_START_MIN, 0, 0, MIN_SLEEP_S,
                                             NO_CLOCK_RETRY_S);
                ESP_LOGI(TAG, "woke %llds before the window: back to sleep", (long long)s);
                go_to_sleep(3, s);
            }
            UNLOCK();
            continue;
        }

        // As above, the lock is held from the check to the sleep.
        bool known = clock_known(&wall);
        LOCK();
        if (!dw_awake_may_sleep(&s_awake, &s_policy, now, wall, known)) {
            UNLOCK();
            continue;
        }
        const char *why = sleep_blocker();
        if (why) {
            UNLOCK();
            if (now - last_block_log_ms > 60000) {
                last_block_log_ms = now;
                ESP_LOGI(TAG, "staying awake: %s", why);
            }
            continue;
        }
        go_to_sleep((uint8_t)s_why, dw_sleep_seconds(wall, known, CONFIG_HOMEHUB_DAILY_WAKE_START_MIN, DRIFT_PCT,
                                                     MIN_MARGIN_S, MIN_SLEEP_S, NO_CLOCK_RETRY_S));
        UNLOCK();   // only if the sleep couldn't start
    }
}

void daily_wake_start(void) {
    if (xTaskCreate(daily_wake_task, "dwake", 4096, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to start the daily wake task: the board stays awake");
    }
}

#endif  // CONFIG_HOMEHUB_DAILY_WAKE
