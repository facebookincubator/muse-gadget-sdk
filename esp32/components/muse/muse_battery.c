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

#include "muse_battery.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "sdkconfig.h"
#if CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif

static const char *TAG = "muse_battery";

#if CONFIG_PM_PROFILING
#define MAX_LOCKS 24
#define DUMP_MAX 3072

/* Power-management modes, by the strongest lock held: none (light sleep allowed), none
 * (light sleep off), APB_FREQ_MAX (a peripheral), CPU_FREQ_MAX (a core running a task). */
enum { MODE_SLEEP, MODE_APB_MIN, MODE_APB_MAX, MODE_CPU_MAX, MODE_COUNT };
static const char *const MODE_NAMES[MODE_COUNT] = { "SLEEP", "APB_MIN", "APB_MAX", "CPU_MAX" };

typedef struct {
    char name[16], type[16];
    int64_t held_us;
    int taken;
} lock_stat_t;

typedef struct {
    int64_t at_us;   /* 0 if they couldn't be read */
    int64_t mode_us[MODE_COUNT];
    long rejects;    /* light sleeps refused, a wake-up already pending */
    int n;
    lock_stat_t locks[MAX_LOCKS];
} pm_stats_t;

typedef struct {
    const lock_stat_t *lock;
    int64_t held_us;
    int taken;
} lock_delta_t;

static char *s_dump;
static lock_delta_t s_deltas[MAX_LOCKS];
#endif

/* The counters at one moment; a measurement is the difference of two. */
typedef struct {
    int64_t at_us;
    int64_t slept_us;
    uint32_t sleeps;
#if CONFIG_PM_PROFILING
    pm_stats_t pm;
#endif
} snap_t;

/*
 * The measurement as JSON, kept in RTC memory across resets (not power loss):
 * saved when it starts, when USB comes back, and on battery at most every
 * SAVE_MS, from a battery reading the input task takes anyway, so it never
 * wakes the chip. Plugging back in resets some boards once their port opens,
 * and a board can crash on battery; either way the next boot reports the last
 * one saved. The USB-back and periodic saves also go to flash, for a battery
 * that runs flat. The one at the start doesn't, or each boot on battery would
 * replace the run with an empty one.
 */
#define SAVE_MS (30 * 60 * 1000)
#define NVS_NS "muse_battery"
#define SAVED_MAGIC 0x4d424154   /* "MBAT" */
#if CONFIG_PM_PROFILING
#define SAVED_MAX 2048           /* the head and 18 locks at their longest; typically two dozen */
#else
#define SAVED_MAX 512            /* the whole record at its longest is 380 bytes */
#endif

typedef struct {
    uint32_t magic, len, sum;
    char json[SAVED_MAX];
} saved_t;

static RTC_NOINIT_ATTR saved_t s_saved;
static char *s_prev;             /* the one saved before this boot, until power.reset */
static int64_t s_saved_us;
static nvs_handle_t s_nvs;
static uint16_t s_boots;         /* boots on battery since USB power was last seen, in flash */
static bool s_seen_usb;          /* on USB power at some point since boot (">nap" included) */
static bool s_counted;           /* this boot is in s_boots */

static SemaphoreHandle_t s_lock;
static snap_t *s_start, *s_end, *s_now;   /* s_end once stopped; s_now for reads while running */
static bool s_started, s_running;
static int s_pct_start, s_pct_now, s_mv_start, s_mv_now;
/* The latest reading's own percentage, -1 when it had none: what a run counts from and by (s_power's keeps the
 * last one, for the reading's display). */
static int s_pct_read = -1;
static int64_t s_off_us, s_rest_us, s_last_us;   /* screen off, resting, and when last added to */
static bool s_screen_off, s_resting;
static size_t s_rest_free_min;   /* lowest free internal RAM seen resting this run; 0 none */
static bool s_cpu_pd;            /* the CPU powers down in light sleep (muse_input_power_init) */
static muse_power_t s_power = { .battery_pct = -1 };

#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
static portMUX_TYPE s_sleep_lock = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_slept_us;
static uint32_t s_sleeps;

/* The idle task, on every wake from automatic light sleep. */
static esp_err_t IRAM_ATTR on_wake(int64_t slept_us, void *arg)
{
    (void)arg;
    if (slept_us > 0) {
        portENTER_CRITICAL_ISR(&s_sleep_lock);
        s_slept_us += slept_us;
        s_sleeps++;
        portEXIT_CRITICAL_ISR(&s_sleep_lock);
    }
    return ESP_OK;
}
#endif

#if CONFIG_PM_PROFILING
static int split(char *line, char **w, int max)
{
    int n = 0;
    char *save;
    for (char *t = strtok_r(line, " \r", &save); t && n < max; t = strtok_r(NULL, " \r", &save)) {
        w[n++] = t;
    }
    return n;
}

/* IDF keeps these counters to itself; esp_pm_dump_locks() is the only way out. */
static void pm_read(pm_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    memset(s_dump, 0, DUMP_MAX);
    FILE *f = fmemopen(s_dump, DUMP_MAX - 1, "w");
    if (!f) {
        return;
    }
    esp_pm_dump_locks(f);
    fclose(f);

    enum { OTHER, LOCKS, MODES } section = OTHER;
    char *save;
    for (char *line = strtok_r(s_dump, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *w[8];
        int n;
        if (!strncmp(line, "Time since boot up:", 19)) {
            out->at_us = strtoll(line + 19, NULL, 10);
        } else if (!strcmp(line, "Lock stats:")) {
            section = LOCKS;
        } else if (!strcmp(line, "Mode stats:")) {
            section = MODES;
        } else if (!strncmp(line, "light_sleep_counts:", 19)) {
            char *r = strstr(line, "reject_counts:");
            out->rejects = r ? strtol(r + 14, NULL, 10) : 0;
        } else if ((n = split(line, w, 8)) >= 7 && section == LOCKS && strcmp(w[0], "Name") && out->n < MAX_LOCKS) {
            /* Name Type Arg Active Total_count Time(us) Time(%), and "5  %" is two words */
            lock_stat_t *l = &out->locks[out->n++];
            strlcpy(l->name, w[0], sizeof(l->name));
            strlcpy(l->type, w[1], sizeof(l->type));
            l->taken = atoi(w[4]);
            l->held_us = strtoll(w[5], NULL, 10);
        } else if (section == MODES && n >= 3) {
            /* Mode CPU_freq Time(us) Time(%), the frequency "240M" or "40 M" */
            int t = w[1][strlen(w[1]) - 1] == 'M' ? 2 : 3;
            for (int i = 0; i < MODE_COUNT && t < n; i++) {
                if (!strcmp(w[0], MODE_NAMES[i])) {
                    out->mode_us[i] = strtoll(w[t], NULL, 10);
                }
            }
        }
    }
}

/* Each lock's use since the start, matched to its start counters by name and type. */
static int lock_deltas(const pm_stats_t *end)
{
    const pm_stats_t *start = &s_start->pm;
    bool used[MAX_LOCKS] = { 0 };
    for (int i = 0; i < end->n; i++) {
        const lock_stat_t *l = &end->locks[i];
        s_deltas[i] = (lock_delta_t){ .lock = l, .held_us = l->held_us, .taken = l->taken };
        for (int j = 0; j < start->n; j++) {
            const lock_stat_t *was = &start->locks[j];
            if (!used[j] && !strcmp(was->name, l->name) && !strcmp(was->type, l->type)) {
                used[j] = true;
                if (l->held_us >= was->held_us) {   /* else a new lock under an old name */
                    s_deltas[i].held_us -= was->held_us;
                    s_deltas[i].taken -= was->taken;
                }
                break;
            }
        }
    }
    return end->n;
}
#endif

static void snap(snap_t *s)
{
    s->at_us = esp_timer_get_time();
#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
    portENTER_CRITICAL(&s_sleep_lock);
    s->slept_us = s_slept_us;
    s->sleeps = s_sleeps;
    portEXIT_CRITICAL(&s_sleep_lock);
#endif
#if CONFIG_PM_PROFILING
    pm_read(&s->pm);
#endif
}

static void accrue(int64_t now)
{
    if (s_running) {
        s_off_us += s_screen_off ? now - s_last_us : 0;
        s_rest_us += s_resting ? now - s_last_us : 0;
    }
    s_last_us = now;
}

static void persist(bool flash);

/*
 * The lowest free internal RAM seen resting (display stopped, CPU free to
 * light-sleep) this run, sampled on entry and with each battery reading. With
 * CPU power-down, muse_input_power_init() takes the retention memory at boot
 * and keeps it, so it's out of the free figure awake and resting alike and
 * resting shows no dip of its own: this is the headroom Wi-Fi, BLE and the
 * tunnel had while the board rested, beside "min", the lowest at any time.
 */
static void note_rest_heap(void)
{
    if (s_running && s_resting) {
        size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        if (!s_rest_free_min || free_int < s_rest_free_min) {
            s_rest_free_min = free_int;
        }
    }
}

static void save_boots(uint16_t n)
{
    s_boots = n;
    if (s_nvs) {
        nvs_set_u16(s_nvs, "boots", n);
        nvs_commit(s_nvs);
    }
}

static void start(void)
{
    snap(s_start);
    s_started = s_running = true;
    s_pct_start = s_pct_now = s_pct_read;   /* none read: it starts over at its first (note_power_locked) */
    s_mv_start = s_mv_now = s_power.battery_mv;
    s_off_us = s_rest_us = 0;
    s_rest_free_min = 0;
    s_last_us = s_start->at_us;
    ESP_LOGI(TAG, "on battery at %d%% (%d mV): measuring", s_pct_start, s_mv_start);
    persist(false);
}

static void stop(void)
{
    snap(s_end);
    accrue(s_end->at_us);
    s_running = false;
    ESP_LOGI(TAG, "USB back after %lld s on battery: %d%% -> %d%% (%d -> %d mV)",
             (long long)((s_end->at_us - s_start->at_us) / 1000000), s_pct_start, s_pct_now,
             s_mv_start, s_mv_now);
    persist(true);
}

/* Brings a running measurement up to now; returns its end. */
static const snap_t *measure_end(void)
{
    if (!s_running) {
        return s_end;
    }
    snap(s_now);
    accrue(s_now->at_us);
    return s_now;
}

/* 0 to 1000, so a JSON percentage is never longer than "100.0" (and nothing
 * overflows, however long the run). */
static int per_mille(int64_t part, int64_t whole)
{
    if (whole <= 0 || part <= 0) {
        return 0;
    }
    if (part >= whole) {
        return 1000;
    }
    return (int)(whole > INT64_MAX / 1000 ? part / (whole / 1000) : part * 1000 / whole);
}

static void summarize(const snap_t *end, muse_battery_t *out)
{
    memset(out, 0, sizeof(*out));
    out->slept_pm = out->busy_pm = -1;
    out->pct_start = out->pct_now = -1;
    if (!s_started) {
        return;
    }
    int64_t span = end->at_us - s_start->at_us;
    out->started = true;
    out->running = s_running;
    out->secs = span / 1000000;
    out->pct_start = s_pct_start;
    out->pct_now = s_pct_now;
    out->mv_start = s_mv_start;
    out->mv_now = s_mv_now;
    out->screen_off_pm = per_mille(s_off_us, span);
    out->resting_pm = per_mille(s_rest_us, span);
#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
    out->slept_pm = per_mille(end->slept_us - s_start->slept_us, span);
    out->sleeps = end->sleeps - s_start->sleeps;
#endif
#if CONFIG_PM_PROFILING
    int64_t pm_span = end->pm.at_us - s_start->pm.at_us;
    if (!s_start->pm.at_us || !end->pm.at_us || pm_span <= 0) {
        return;
    }
    out->busy_pm = per_mille(end->pm.mode_us[MODE_CPU_MAX] - s_start->pm.mode_us[MODE_CPU_MAX], pm_span);
    /* The two held longest, past the CPUs' own (rtos0, rtos1: a core running a task). */
    int n = lock_deltas(&end->pm);
    const lock_delta_t *top[2] = { 0 };
    for (int i = 0; i < n; i++) {
        const lock_delta_t *d = &s_deltas[i];
        if (!strncmp(d->lock->name, "rtos", 4) || per_mille(d->held_us, pm_span) < 1) {
            continue;
        }
        if (!top[0] || d->held_us > top[0]->held_us) {
            top[1] = top[0];
            top[0] = d;
        } else if (!top[1] || d->held_us > top[1]->held_us) {
            top[1] = d;
        }
    }
    size_t len = 0;
    for (int i = 0; i < 2 && top[i]; i++) {
        int pm = per_mille(top[i]->held_us, pm_span);
        len += snprintf(out->awake + len, sizeof(out->awake) - len, "%s%s %d.%d%%", i ? ", " : "",
                        top[i]->lock->name, pm / 10, pm % 10);
        len = len < sizeof(out->awake) ? len : sizeof(out->awake) - 1;
    }
    if (!len) {
        strlcpy(out->awake, "nothing", sizeof(out->awake));
    }
#endif
}

static void *alloc(size_t size)
{
    void *p = heap_caps_calloc(1, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    p = p ? p : calloc(1, size);
    configASSERT(p);
    return p;
}

static uint32_t checksum(const char *p, size_t n)
{
    uint32_t h = 2166136261u;   /* FNV-1a */
    while (n--) {
        h = (h ^ (uint8_t)*p++) * 16777619u;
    }
    return h;
}

void muse_battery_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    /* "rtc": the run kept in RTC memory goes with this namespace. An owner change erases the namespace
     * (main/owner_data.c), so the run the last owner's restart left in RTC memory is dropped with it. */
    if (nvs_open(NVS_NS, NVS_READWRITE, &s_nvs) != ESP_OK) {
        s_nvs = 0;
    } else {
        uint8_t witness = 0;
        if (nvs_get_u8(s_nvs, "rtc", &witness) != ESP_OK) {
            s_saved.magic = 0;   /* gone for every later boot too, before the new witness can vouch for it */
            if (nvs_set_u8(s_nvs, "rtc", 1) == ESP_OK) nvs_commit(s_nvs);
        }
        nvs_get_u16(s_nvs, "boots", &s_boots);
        uint16_t lowbat = 0;
        if (nvs_get_u16(s_nvs, "lowbat_mv", &lowbat) == ESP_OK) {
            /* The last power-off was the low-battery shutdown, not a fault. 0: its voltage wasn't measured (a
             * gauge-only cutoff needs none). */
            if (lowbat) {
                ESP_LOGW(TAG, "boot: after a low-battery shutdown at %u mV", (unsigned)lowbat);
            } else {
                ESP_LOGW(TAG, "boot: after a low-battery shutdown, voltage unavailable");
            }
            nvs_erase_key(s_nvs, "lowbat_mv");
            nvs_commit(s_nvs);
        }
    }
    size_t n = SAVED_MAX;
    if (s_saved.magic == SAVED_MAGIC && s_saved.len < SAVED_MAX && s_saved.sum == checksum(s_saved.json, s_saved.len)) {
        s_prev = alloc(s_saved.len + 1);
        memcpy(s_prev, s_saved.json, s_saved.len);
    } else if (s_nvs && nvs_get_blob(s_nvs, "run", NULL, &n) == ESP_OK && n < SAVED_MAX) {
        s_prev = alloc(n + 1);
        nvs_get_blob(s_nvs, "run", s_prev, &n);
        s_prev[n] = '\0';
    }
    if (s_prev) {
        /* Also unasked: a board whose USB is a UART bridge (the Watcher) takes no commands. */
        printf("@power.saved %s\n", s_prev);
    }
    s_start = alloc(sizeof(snap_t));
    s_end = alloc(sizeof(snap_t));
    s_now = alloc(sizeof(snap_t));
#if CONFIG_PM_PROFILING
    s_dump = alloc(DUMP_MAX);
#endif
#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
    esp_pm_sleep_cbs_register_config_t cbs = { .exit_cb = on_wake };
    esp_err_t err = esp_pm_light_sleep_register_cbs(&cbs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "light-sleep callback: %s", esp_err_to_name(err));
    }
#endif
}

static void muse_battery_note_power_locked(const muse_power_t *p, bool on_battery);
static muse_battery_listener_t s_listener;
static int64_t s_reading_us;
static bool s_have_reading;
static muse_battery_policy_t s_low;
static muse_battery_thresholds_t s_low_thresholds;

/* muse_input.c: the board's goodbye and low-battery power-off, on the input task. */
void muse_input_request_low_battery_off(uint32_t caption);

#ifndef MUSE_BATTERY_HOST_HOOKS   /* the host harness defines its own */
__attribute__((weak)) void muse_ui_notify_low_battery(int pct, muse_battery_level_t level)
{
    (void)pct;
    (void)level;
}
#endif

#ifndef MUSE_BATTERY_HOST_OWNED_HOOK
/* A UI that defines only the plain hook: it gets every warning, and no caption token. */
__attribute__((weak)) uint32_t muse_ui_notify_low_battery_owned(int pct, muse_battery_level_t level)
{
    muse_ui_notify_low_battery(pct, level);
    return 0;
}
#endif

void muse_battery_set_shutdown_mv(int mv)
{
    s_low_thresholds.shutdown_mv = mv;
}

void muse_battery_set_shutdown_below_pct(int pct)
{
    /* Its call-off, the cutoff plus the hysteresis, stays a percentage the gauge can read. */
    s_low_thresholds.shutdown_below_pct = pct > 0 && pct <= 100 - MUSE_BATTERY_SHUTDOWN_HYSTERESIS_PCT ? pct : 0;
}

/* A low-battery shutdown called off leaves no "lowbat_mv" for the next boot
 * to report. An erase or commit the store refuses is tried again at the next
 * readings, at most LOWBAT_CLEAR_TRIES times; a new shutdown's own marker
 * replaces the pending clear. Only that key. */
#define LOWBAT_CLEAR_TRIES 10
static bool s_lowbat_clear;   /* the marker still to clear */
static int s_lowbat_clear_tries;

static void lowbat_clear(void)
{
    if (!s_lowbat_clear) {
        return;
    }
    esp_err_t err = s_nvs ? nvs_erase_key(s_nvs, "lowbat_mv") : ESP_OK;
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;   /* not there, or erased by a try whose commit failed */
    }
    if (err == ESP_OK && s_nvs) {
        err = nvs_commit(s_nvs);
    }
    if (err == ESP_OK) {
        s_lowbat_clear = false;
    } else if (++s_lowbat_clear_tries >= LOWBAT_CLEAR_TRIES) {
        s_lowbat_clear = false;
        ESP_LOGE(TAG, "low-battery marker not known cleared (%s): the next boot may report a shutdown",
                 esp_err_to_name(err));
    } else {
        ESP_LOGW(TAG, "low-battery marker not known cleared (%s): trying again", esp_err_to_name(err));
    }
}

void muse_battery_call_off(const char *why)
{
    s_low.low_readings = 0;
    if (s_low.level == MUSE_BATTERY_LEVEL_CRITICAL) {
        s_low.level = MUSE_BATTERY_LEVEL_WARN10;   /* the next reading sets the level as usual */
        ESP_LOGI(TAG, "low-battery shutdown called off (%s)", why);
        s_lowbat_clear = true;
        s_lowbat_clear_tries = 0;
        lowbat_clear();
    }
}

bool muse_battery_recheck(const muse_power_t *p)
{
    /* A run goes on only strictly below the cutoff; a confirmed shutdown stands until past its hysteresis. */
    bool critical = s_low.level == MUSE_BATTERY_LEVEL_CRITICAL;
    if (p && p->battery_pct >= 0
        && (critical ? muse_battery_policy_holds(&s_low_thresholds, p->battery_pct, p->battery_mv, p->usb)
                     : muse_battery_policy_low(&s_low_thresholds, p->battery_pct, p->battery_mv, p->usb))) {
        return critical;
    }
    muse_battery_call_off(!p ? "no reading" : p->usb ? "USB" : p->battery_pct < 0 ? "no percentage" : "past the cutoff");
    return false;
}

muse_battery_level_t muse_battery_low_level(void)
{
    return s_low.level;
}

/* Low battery: from the input task, after each reading. It goes by the
 * reading's own USB flag, never on_battery's as-if (a bench nap on USB): on
 * USB nothing is low and nothing shuts down (muse_battery_policy_step). */
static void check_low(const muse_power_t *p)
{
    lowbat_clear();   /* a called-off shutdown's marker the store refused */
    muse_battery_level_t was = s_low.level;
    muse_battery_level_t now = muse_battery_policy_step(&s_low, &s_low_thresholds, p->battery_pct, p->battery_mv,
                                                        p->usb);
    if (now == was) {
        return;
    }
    ESP_LOGI(TAG, "battery level %d -> %d (%d%%, %d mV%s)", was, now, p->battery_pct, p->battery_mv,
             p->usb ? ", USB" : "");
    if (now == MUSE_BATTERY_LEVEL_WARN10) {
        if (s_low.toasted) {
            return;
        }
        s_low.toasted = true;
    }
    uint32_t caption = muse_ui_notify_low_battery_owned(p->battery_pct, now);
    if (now == MUSE_BATTERY_LEVEL_CRITICAL) {
        char mv[24] = "voltage unavailable";   /* not measured: a gauge-only cutoff needs none */
        if (p->battery_mv > 0) {
            snprintf(mv, sizeof(mv), "%d mV", p->battery_mv);
        }
        ESP_LOGW(TAG, "battery at %d%%, %s (shutdown at %d mV, below %d%%): powering off", p->battery_pct, mv,
                 s_low_thresholds.shutdown_mv, s_low_thresholds.shutdown_below_pct);
        bool stored = s_nvs && nvs_set_u16(s_nvs, "lowbat_mv", (uint16_t)p->battery_mv) == ESP_OK
                      && nvs_commit(s_nvs) == ESP_OK;
        if (stored) {
            s_lowbat_clear = false;   /* this shutdown's marker replaces one still to clear */
        } else if (s_nvs) {
            /* A failed set or commit may still have written it: the next boot may report this shutdown, an
             * earlier one, or none. */
            ESP_LOGW(TAG, "low-battery marker not verified: the next boot may report this shutdown, or not");
        }
        muse_input_request_low_battery_off(caption);
    }
}

void muse_battery_set_listener(muse_battery_listener_t fn)
{
    s_listener = fn;
}

int64_t muse_battery_reading_us(void)
{
    return s_reading_us;
}

void muse_battery_note_power(const muse_power_t *p, bool on_battery)
{
    bool changed = !s_have_reading || p->charging != s_power.charging || p->usb != s_power.usb;
    s_have_reading = true;
    s_reading_us = esp_timer_get_time();
    muse_battery_note_power_locked(p, on_battery);
    if (s_listener) {
        s_listener(p, changed);
    }
    check_low(p);
}

static void muse_battery_note_power_locked(const muse_power_t *p, bool on_battery)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int last_pct = s_power.battery_pct;
    s_power = *p;
    s_pct_read = p->battery_pct;
    if (p->battery_pct_unknown) {
        s_power.battery_pct = last_pct;   /* the battery still there, its percentage unread: the last one stands */
    }
    if (p->usb && !s_seen_usb) {
        s_seen_usb = true;
        if (s_boots) {
            save_boots(0);   /* charged: a later power-on from battery counts from 1 */
        }
    }
    if (on_battery && !s_running) {
        /* Once a boot, and only one that began on battery: a run started
         * after unplugging, or by power.reset, isn't a boot. */
        if (!s_seen_usb && !s_counted) {
            s_counted = true;
            save_boots(s_boots + 1);
        }
        start();
    } else if (!on_battery && s_running) {
        stop();
    } else if (s_running && s_pct_start < 0 && s_pct_read >= 0) {
        start();   /* begun with no percentage: the run, its rate included, counts from its first one */
    }
    if (s_running) {
        if (s_pct_read >= 0) {
            s_pct_now = s_pct_read;   /* a reading without one keeps the run's last: no -1 counted as used */
        }
        s_mv_now = p->battery_mv;
        note_rest_heap();
        if (esp_timer_get_time() - s_saved_us >= SAVE_MS * 1000LL) {
            persist(true);
        }
    }
    xSemaphoreGive(s_lock);
}

void muse_battery_note_state(bool screen_off, bool resting)
{
    if (screen_off == s_screen_off && resting == s_resting) {
        return;   /* only the input task changes them */
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    accrue(esp_timer_get_time());
    s_screen_off = screen_off;
    s_resting = resting;
    note_rest_heap();
    xSemaphoreGive(s_lock);
}

void muse_battery_reset(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    free(s_prev);
    s_prev = NULL;
    s_saved.magic = 0;
    if (s_nvs) {
        nvs_erase_key(s_nvs, "run");
        nvs_commit(s_nvs);
    }
    if (s_running) {
        start();
    } else {
        s_started = false;
    }
    xSemaphoreGive(s_lock);
}

void muse_battery_read(muse_battery_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    summarize(s_started ? measure_end() : NULL, out);
    xSemaphoreGive(s_lock);
}

bool muse_battery_drain(const muse_battery_t *b, int *rate10, int *full_h)
{
    int used = b->pct_start - b->pct_now;
    if (!b->started || used <= 0 || b->secs < 600) {
        return false;
    }
    *rate10 = (int)(used * 36000LL / b->secs);
    *full_h = (int)(b->secs / (used * 36LL));
    return true;
}

/* JSON going into a buffer that may be too small for it. */
typedef struct {
    char *buf;
    size_t cap, len;
    bool cut;   /* a piece didn't fit: nothing more goes in but the closing brackets */
} out_t;

/*
 * Appends one piece, whole or not at all, leaving room for the `keep` closing
 * brackets still to come (and the NUL), so a record too long for its buffer
 * loses its last pieces but stays valid JSON. Once a piece is left out, so
 * is every later one, or a comma would follow nothing.
 */
static void add(out_t *o, size_t keep, const char *fmt, ...)
{
    if (o->cut) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(o->buf + o->len, o->cap - o->len, fmt, ap);
    va_end(ap);
    if (n < 0 || o->len + n + keep >= o->cap) {
        o->buf[o->len] = '\0';
        o->cut = true;
    } else {
        o->len += n;
    }
}

/* A closing bracket, in the room add() kept for it. */
static void close_with(out_t *o, char c)
{
    if (o->len + 1 < o->cap) {
        o->buf[o->len++] = c;
        o->buf[o->len] = '\0';
    }
}

/* A per-mille figure as a JSON percentage. */
static const char *pct(char out[16], int pm)
{
    if (pm < 0) {
        return "null";
    }
    snprintf(out, 16, "%d.%d", pm / 10, pm % 10);
    return out;
}

static const char *reset_name(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_SW: return "restart";
    case ESP_RST_PANIC: return "panic";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_USB: return "usb";
    case ESP_RST_JTAG: return "jtag";
    default: return "other";
    }
}

/* With s_lock held. Never longer than cap - 1, and valid JSON even when cut
 * short (from cap 3, "{}"): the head first, the lock list last. The saved
 * record leaves out the retention-capable RAM, which says nothing after the
 * fact that cpu_pd doesn't: the retention memory is taken at boot or never. */
static int json(char *buf, size_t cap, bool saved)
{
    char a[16], b[16], c[16], d[16];
    out_t o = { .buf = buf, .cap = cap };
    if (cap) {
        buf[0] = '\0';
    }
    const snap_t *end = s_started ? measure_end() : NULL;
    muse_battery_t m;
    summarize(end, &m);
    add(&o, 1, "{");
    /* How this boot began and how long ago: a panic or brownout on battery shows here. */
    add(&o, 1,
        "\"boot\":\"%s\",\"uptime\":%lld,\"battery_boots\":%u,"
        "\"started\":%s,\"running\":%s,\"secs\":%lld,\"battery_pct\":[%d,%d],\"battery_mv\":[%d,%d],"
        "\"screen_off\":%s,\"resting\":%s,\"slept\":%s,\"sleeps\":%lu,\"busy\":%s",
        reset_name(esp_reset_reason()), (long long)(esp_timer_get_time() / 1000000), s_boots,
        m.started ? "true" : "false", m.running ? "true" : "false", (long long)m.secs, m.pct_start, m.pct_now,
        m.mv_start, m.mv_now, pct(a, m.screen_off_pm), pct(b, m.resting_pm), pct(c, m.slept_pm),
        (unsigned long)m.sleeps, pct(d, m.busy_pm));
    /* Internal RAM, in bytes: free and largest block now, lowest since boot,
     * and lowest while resting on battery this run (note_rest_heap); what's
     * left of the RAM light sleep's retention memory can come from (the
     * reserved DMA pool can't), after muse_input_power_init() took its share
     * at boot; and whether it got it, so the CPU powers down in light sleep.
     * Before the locks, so a long lock list can't cut it off. */
    snprintf(a, sizeof(a), "%u", (unsigned)s_rest_free_min);
    char ret[64] = "";
    if (!saved) {
        snprintf(ret, sizeof(ret), ",\"retention_free\":%u,\"retention_largest\":%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_RETENTION),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_RETENTION));
    }
    add(&o, 1, ",\"heap\":{\"free\":%u,\"largest\":%u,\"min\":%u,\"resting_min\":%s%s,\"cpu_pd\":%s}",
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL), s_rest_free_min ? a : "null", ret,
        s_cpu_pd ? "true" : "false");
#if CONFIG_PM_PROFILING
    int64_t pm_span = end ? end->pm.at_us - s_start->pm.at_us : 0;
    if (end && s_start->pm.at_us && end->pm.at_us && pm_span > 0) {
        const int64_t *e = end->pm.mode_us, *s = s_start->pm.mode_us;
        add(&o, 1, ",\"modes\":{\"%s\":%s,\"%s\":%s,\"%s\":%s,\"%s\":%s}",
            MODE_NAMES[0], pct(a, per_mille(e[0] - s[0], pm_span)), MODE_NAMES[1], pct(b, per_mille(e[1] - s[1], pm_span)),
            MODE_NAMES[2], pct(c, per_mille(e[2] - s[2], pm_span)), MODE_NAMES[3], pct(d, per_mille(e[3] - s[3], pm_span)));
        add(&o, 2, ",\"sleep_rejects\":%ld,\"locks\":[", end->pm.rejects - s_start->pm.rejects);
        bool listed = !o.cut;
        int n = lock_deltas(&end->pm);
        for (int i = 0; i < n; i++) {
            const lock_delta_t *l = &s_deltas[i];
            add(&o, 2, "%s{\"name\":\"%s\",\"type\":\"%s\",\"held\":%s,\"taken\":%d}", i ? "," : "",
                l->lock->name, l->lock->type, pct(a, per_mille(l->held_us, pm_span)), l->taken);
        }
        if (listed) {
            close_with(&o, ']');
        }
    }
#endif
    if (o.len) {   /* the "{" went in */
        close_with(&o, '}');
    }
    return (int)o.len;
}

/* With s_lock held. Written in place: a reset partway leaves a bad checksum. */
static void persist(bool flash)
{
    s_saved.len = json(s_saved.json, sizeof(s_saved.json), true);
    s_saved.sum = checksum(s_saved.json, s_saved.len);
    s_saved.magic = SAVED_MAGIC;
    s_saved_us = esp_timer_get_time();
    if (flash && s_nvs && s_saved.len < SAVED_MAX) {
        nvs_set_blob(s_nvs, "run", s_saved.json, s_saved.len);
        nvs_commit(s_nvs);
    }
}

int muse_battery_json(char *buf, size_t cap)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int len = json(buf, cap, false);
    xSemaphoreGive(s_lock);
    return len;
}

void muse_battery_note_cpu_pd(bool on)
{
    s_cpu_pd = on;
}

const char *muse_battery_saved_json(void)
{
    return s_prev;
}
