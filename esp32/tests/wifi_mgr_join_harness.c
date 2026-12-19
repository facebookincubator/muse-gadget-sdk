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

// The real main/wifi_mgr.c against a fake radio (tests/test_wifi_join_auth.py):
// which access point a join can end up on when another one shares the
// network's name, and what a scan says about whether a network is open.
//
// The radio follows ESP-IDF's rules as documented for wifi_sta_config_t: the
// threshold is the weakest auth mode a join takes (left OPEN with a password
// of 8 or more characters, the driver takes WPA2 as the floor itself), a
// pinned BSSID is the only AP tried, an open AP lets anyone in whatever
// password is set, and a secured one only with its password.

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

#include "wifi_mgr_fakes.h"
#include "link_events.h"
#include "wifi_known.h"
#include "wifi_mgr.h"

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

esp_event_base_t const WIFI_EVENT = "WIFI_EVENT";
esp_event_base_t const IP_EVENT = "IP_EVENT";

const char *esp_err_to_name(esp_err_t err) { (void)err; return "error"; }
void fake_log(const char *tag, const char *fmt, ...) { (void)tag; (void)fmt; }
void link_events_record(link_event_kind_t kind, const char *fmt, ...) { (void)kind; (void)fmt; }
void network_proxy_set_active(const struct network_proxy_config *proxy) { (void)proxy; }
void network_proxy_wipe(void *data, unsigned len) { memset(data, 0, len); }
size_t fake_strlcpy(char *dst, const char *src, size_t size) {
    size_t n = strlen(src);
    if (size) {
        size_t c = n < size - 1 ? n : size - 1;
        memcpy(dst, src, c);
        dst[c] = '\0';
    }
    return n;
}
// The saved proxy is wifi_known's (test_link_wifi_known): none here.
bool wifi_known_join_proxy(const char *ssid, wifi_known_auth_t auth, network_proxy_config_t *out) {
    (void)ssid; (void)auth;
    memset(out, 0, sizeof(*out));
    return false;
}

// ---- FreeRTOS: one task, no waiting -----------------------------------------
static TickType_t s_ticks;
static int64_t s_now_us;
TickType_t xTaskGetTickCount(void) { return s_ticks; }
void vTaskDelay(TickType_t ticks) { s_ticks += ticks; s_now_us += (int64_t)ticks * 1000; }
int64_t esp_timer_get_time(void) { return s_now_us; }
/* Armed, runs once as the next critical section is asked for (another task, the event loop, just before it). */
static void (*s_on_critical)(void);
void fake_enter_critical(void) {
    void (*hook)(void) = s_on_critical;
    s_on_critical = NULL;
    if (hook) hook();
}

struct fake_event_group { EventBits_t bits; };
EventGroupHandle_t xEventGroupCreate(void) { return calloc(1, sizeof(struct fake_event_group)); }
EventBits_t xEventGroupSetBits(EventGroupHandle_t g, EventBits_t b) { return g->bits |= b; }
EventBits_t xEventGroupClearBits(EventGroupHandle_t g, EventBits_t b) {
    EventBits_t was = g->bits;
    g->bits &= ~b;
    return was;
}
EventBits_t xEventGroupGetBits(EventGroupHandle_t g) { return g->bits; }
// The radio answers inside esp_wifi_connect() and esp_wifi_scan_start():
// whatever it set is there now.
EventBits_t xEventGroupWaitBits(EventGroupHandle_t g, EventBits_t b, BaseType_t clear,
                                BaseType_t all, TickType_t wait) {
    (void)all; (void)wait;
    EventBits_t got = g->bits;
    if (clear) g->bits &= ~(got & b);
    return got;
}

// One task, but a case may run two threads (cfg_race): a mutex another
// thread holds is waited for; one this thread holds, or a take that doesn't
// wait, fails at once, as before.
struct fake_mutex { pthread_mutex_t m; _Atomic int held; pthread_t owner; };
SemaphoreHandle_t xSemaphoreCreateMutex(void) {
    struct fake_mutex *f = calloc(1, sizeof(*f));
    pthread_mutex_init(&f->m, NULL);
    return f;
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t m, TickType_t wait) {
    if (pthread_mutex_trylock(&m->m) != 0) {
        if (wait == 0 || (m->held && pthread_equal(m->owner, pthread_self()))) return pdFALSE;
        pthread_mutex_lock(&m->m);
    }
    m->owner = pthread_self();
    m->held = 1;
    return pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t m) {
    if (!m->held) return pdTRUE;
    m->held = 0;
    pthread_mutex_unlock(&m->m);
    return pdTRUE;
}

// A timer fires only when a case says it came due (fire_timer()), as the
// timer task would, and only while it's running, as FreeRTOS's one-shot
// timers do: started (a change of period starts a stopped one too), stopped,
// and stopped as it fires. Commands sent while the timer task runs a callback,
// from the callback or from another task, wait in its queue and take effect
// after the callback, in the order sent; and the timer task runs the callback
// of a timer that came due before it reads a stop sent since
// (prvProcessTimerOrBlockTask() before prvProcessReceivedCommands()).
struct fake_timer { TimerCallbackFunction_t cb; int changes; bool running; };
static TimerHandle_t s_timer;   // the last one made (wifi_mgr's reconnect timer)
static _Atomic bool s_timer_task_busy;
static bool s_timer_queue[8];
static int s_timer_queued;
TimerHandle_t xTimerCreate(const char *name, TickType_t period, BaseType_t reload, void *id,
                           TimerCallbackFunction_t cb) {
    (void)name; (void)period; (void)reload; (void)id;
    struct fake_timer *t = calloc(1, sizeof(*t));
    t->cb = cb;
    return s_timer = t;
}
static BaseType_t timer_command(TimerHandle_t t, bool run) {
    if (!s_timer_task_busy) {
        t->running = run;
    } else if (s_timer_queued < (int)(sizeof(s_timer_queue) / sizeof(s_timer_queue[0]))) {
        s_timer_queue[s_timer_queued++] = run;
    } else {
        return pdFALSE;
    }
    return pdTRUE;
}
BaseType_t xTimerChangePeriod(TimerHandle_t t, TickType_t p, TickType_t w) { (void)p; (void)w; t->changes++; return timer_command(t, true); }
BaseType_t xTimerStart(TimerHandle_t t, TickType_t w) { (void)w; return timer_command(t, true); }
BaseType_t xTimerStop(TimerHandle_t t, TickType_t w) { (void)w; return timer_command(t, false); }
// Another task, between the timer coming due and its callback (its commands
// queued behind the callback's run): once, at the next firing.
static void (*s_as_timer_fires)(void);
// The timer task: the reconnect timer came due (before whatever
// s_as_timer_fires does). False if it wasn't running.
static bool timer_due(void) {
    if (!s_timer || !s_timer->running) return false;
    s_timer->running = false;   // a one-shot: stopped as it fires
    s_timer_task_busy = true;
    void (*other)(void) = s_as_timer_fires;
    s_as_timer_fires = NULL;
    if (other) other();
    s_timer->cb(s_timer);
    s_timer_task_busy = false;
    for (int i = 0; i < s_timer_queued; i++) s_timer->running = s_timer_queue[i];
    s_timer_queued = 0;
    return true;
}

// ---- esp_event / esp_netif -------------------------------------------------
// The event loop: an event goes to each handler registered for its base and
// its id (or any id), there and then.
static struct { esp_event_base_t base; int32_t id; esp_event_handler_t h; } s_handlers[8];
static int s_nhandlers;
static void post_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    for (int i = 0; i < s_nhandlers; i++) {
        if (s_handlers[i].base == base && (s_handlers[i].id == ESP_EVENT_ANY_ID || s_handlers[i].id == id)) {
            s_handlers[i].h(arg, base, id, data);
        }
    }
}
static const esp_event_handler_t s_handler = post_event;
esp_err_t esp_event_loop_create_default(void) { return ESP_OK; }
esp_err_t esp_event_handler_instance_register(esp_event_base_t base, int32_t id, esp_event_handler_t h,
                                              void *arg, esp_event_handler_instance_t *inst) {
    (void)arg; (void)inst;
    if (s_nhandlers == (int)(sizeof(s_handlers) / sizeof(s_handlers[0]))) return ESP_FAIL;
    s_handlers[s_nhandlers].base = base;
    s_handlers[s_nhandlers].id = id;
    s_handlers[s_nhandlers++].h = h;
    return ESP_OK;
}

// ble_awake.h's (this build has a BLE controller that sleeps): how deep the
// holds are, and how deep as the radio was asked to scan or join.
static int s_awake_depth, s_awake_holds, s_awake_releases;
static int s_awake_at_scan = -1, s_awake_at_connect = -1;
void ble_awake_hold(void) { s_awake_depth++; s_awake_holds++; }
void ble_awake_release(void) { s_awake_depth--; s_awake_releases++; }
void ble_awake_controller_up(void) {}
struct fake_netif { int unused; };
static struct fake_netif s_netif;
esp_err_t esp_netif_init(void) { return ESP_OK; }
esp_netif_t *esp_netif_create_default_wifi_sta(void) { return &s_netif; }

// ---- The radio ----------------------------------------------------------------
typedef struct {
    const char *ssid;
    uint8_t bssid[6];
    int8_t rssi;
    uint8_t channel;
    wifi_auth_mode_t auth;
    const char *password;   // a secured AP's
    bool hidden;            // answers only a scan or join that names it
    bool present;
} fake_ap_t;

static fake_ap_t s_aps[640];
static int s_nap;
static wifi_config_t s_cfg;
static int s_joined = -1;   // the AP associated with
static int s_connect_calls;
static wifi_config_t s_first_cfg;   // the config of the first association attempt
static int s_attempts;
static wifi_ap_record_t s_scan[640];
static int s_nscan;
static int s_order;            // esp_wifi_scan_get_ap_record()'s order
static int s_fail_after = -1;  // and a read that fails partway
static int s_popped;

static int add_ap(const char *ssid, uint8_t last, int8_t rssi, wifi_auth_mode_t auth, const char *pw) {
    fake_ap_t *a = &s_aps[s_nap];
    memset(a, 0, sizeof(*a));
    a->ssid = ssid;
    memcpy(a->bssid, "\x02\x00\x00\x00\x00", 5);
    a->bssid[5] = last;
    a->rssi = rssi;
    a->channel = 6;
    a->auth = auth;
    a->password = pw;
    a->present = true;
    return s_nap++;
}

// 45-ish networks of a WPA2 AP each, at -40..-84 dBm, for a scan to meet
// before the ones a case is about.
static void add_early(int count) {
    static char names[64][16];
    for (int k = 0; k < count && k < 64; k++) {
        snprintf(names[k], sizeof(names[k]), "early-%d", k);
        add_ap(names[k], (uint8_t)(160 + k % 90), (int8_t)(-40 - k), WIFI_AUTH_WPA2_PSK, "longpassword");
    }
}

// How strong an auth mode is, for the threshold (ESP-IDF: a mixed mode
// counts as its stronger half when it is the threshold, and an AP's mixed
// mode can take a join at its weaker half).
static int ap_strength(wifi_auth_mode_t m) {
    switch (m) {
        case WIFI_AUTH_OPEN: return 0;
        case WIFI_AUTH_WEP: return 1;
        case WIFI_AUTH_WPA_PSK: return 2;
        case WIFI_AUTH_WPA2_PSK: case WIFI_AUTH_WPA_WPA2_PSK: case WIFI_AUTH_WPA2_WPA3_PSK: return 3;
        case WIFI_AUTH_WPA3_PSK: return 4;
        default: return 9;
    }
}

// Whether a join can take an AP of this mode at all: an OWE AP needs a join
// with OWE on, and an OWE threshold takes OWE APs alone; a WPA3 threshold
// takes an AP that speaks WPA3 (a WPA2/WPA3 one joined with WPA3).
static bool ap_takes(wifi_auth_mode_t ap, wifi_auth_mode_t floor, bool owe) {
    if (floor == WIFI_AUTH_OWE) return owe && ap == WIFI_AUTH_OWE;
    if (floor == WIFI_AUTH_WPA3_PSK) return ap == WIFI_AUTH_WPA3_PSK || ap == WIFI_AUTH_WPA2_WPA3_PSK;
    if (ap == WIFI_AUTH_OWE) return owe;
    return ap_strength(ap) >= ap_strength(floor);
}

static void deliver_disconnect(int reason, const uint8_t *bssid) {
    wifi_event_sta_disconnected_t ev = { .reason = (uint8_t)reason, .rssi = -60 };
    if (bssid) memcpy(ev.bssid, bssid, 6);
    s_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &ev);
}

// A scan the radio is running (inside esp_wifi_scan_start()), and whether
// something cut it short: ESP-IDF's disconnect and connect cancel a scan in
// progress (ieee80211_sta_disconnect() and cnx_sta_connect_cmd() call
// scan_cancel()), and so does esp_wifi_scan_stop().
static bool s_scan_running, s_scan_cut;
// Another task, while the radio listens: run once, inside the next scan.
static void (*s_during_scan)(void);

// reconnect_mid_connect: the first connect by the timer task (the main
// thread) stops at its start until the other task's disconnect has returned,
// or for 200 ms if it doesn't (it waits for this connect).
static _Atomic int s_connect_stall;   // 1: armed, 2: stalled
static _Atomic bool s_disconnect_returned;
static void stall_connect(void) {
    if (s_connect_stall != 1) return;
    s_connect_stall = 2;
    for (int i = 0; i < 200 && !s_disconnect_returned; i++) {
        struct timespec t = { 0, 1000000 };
        nanosleep(&t, NULL);
    }
    s_connect_stall = 0;
}

esp_err_t esp_wifi_connect(void) {
    stall_connect();
    s_connect_calls++;
    s_awake_at_connect = s_awake_depth;
    if (s_scan_running) s_scan_cut = true;
    if (s_attempts++ == 0) s_first_cfg = s_cfg;
    const char *pw = (const char *)s_cfg.sta.password;
    wifi_auth_mode_t floor = s_cfg.sta.threshold.authmode;
    if (floor == WIFI_AUTH_OPEN && strnlen(pw, 64) >= 8) floor = WIFI_AUTH_WPA2_PSK;   // the driver's own default
    int best = -1;
    bool named = false;
    for (int i = 0; i < s_nap; i++) {
        fake_ap_t *a = &s_aps[i];
        if (!a->present || strncmp(a->ssid, (const char *)s_cfg.sta.ssid, 32) != 0) continue;
        if (s_cfg.sta.bssid_set && memcmp(a->bssid, s_cfg.sta.bssid, 6) != 0) continue;
        named = true;
        if (!ap_takes(a->auth, floor, s_cfg.sta.owe_enabled)) continue;
        if (best < 0 || a->rssi > s_aps[best].rssi) best = i;
    }
    if (best < 0) {
        deliver_disconnect(named ? WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD : WIFI_REASON_NO_AP_FOUND, NULL);
        return ESP_OK;
    }
    fake_ap_t *a = &s_aps[best];
    if (a->auth != WIFI_AUTH_OPEN && a->auth != WIFI_AUTH_OWE && strncmp(pw, a->password, 64) != 0) {
        deliver_disconnect(WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT, a->bssid);
        return ESP_OK;
    }
    s_joined = best;
    // Associated (the driver names the network), then the address.
    wifi_event_sta_connected_t assoc = { .channel = a->channel, .authmode = a->auth };
    size_t n = strnlen(a->ssid, sizeof(assoc.ssid));
    memcpy(assoc.ssid, a->ssid, n);
    assoc.ssid_len = (uint8_t)n;
    memcpy(assoc.bssid, a->bssid, 6);
    s_handler(NULL, WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, &assoc);
    ip_event_got_ip_t ip = {0};
    s_handler(NULL, IP_EVENT, IP_EVENT_STA_GOT_IP, &ip);
    return ESP_OK;
}

static int s_disconnect_calls;
esp_err_t esp_wifi_disconnect(void) {
    s_disconnect_calls++;
    if (s_scan_running) s_scan_cut = true;
    if (s_joined >= 0) {
        uint8_t bssid[6];
        memcpy(bssid, s_aps[s_joined].bssid, 6);
        s_joined = -1;
        deliver_disconnect(8, bssid);   // left on purpose
    }
    return ESP_OK;
}

static bool s_ap_info_fails;   // the driver's AP lookup fails (a coprocessor call that timed out)
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap) {
    if (s_joined < 0 || s_ap_info_fails) return ESP_FAIL;
    fake_ap_t *a = &s_aps[s_joined];
    memset(ap, 0, sizeof(*ap));
    memcpy(ap->bssid, a->bssid, 6);
    strncpy((char *)ap->ssid, a->ssid, 32);
    ap->primary = a->channel;
    ap->rssi = a->rssi;
    ap->authmode = a->auth;
    return ESP_OK;
}

// cfg_race: the first read of the config by the thread named stops there,
// its copy taken, until the case lets it go on.
static pthread_t s_stall_thread;
static _Atomic int s_stall;   // 1: armed, 2: stalled, 3: go on
esp_err_t esp_wifi_get_config(wifi_interface_t ifx, wifi_config_t *conf) {
    (void)ifx;
    *conf = s_cfg;
    if (s_stall == 1 && pthread_equal(pthread_self(), s_stall_thread)) {
        s_stall = 2;
        while (s_stall != 3) {
            struct timespec t = { 0, 1000000 };
            nanosleep(&t, NULL);
        }
    }
    return ESP_OK;
}
esp_err_t esp_wifi_set_config(wifi_interface_t ifx, wifi_config_t *conf) { (void)ifx; s_cfg = *conf; return ESP_OK; }

static int by_rssi(const void *a, const void *b) {
    return ((const wifi_ap_record_t *)b)->rssi - ((const wifi_ap_record_t *)a)->rssi;
}

static int s_scans;
esp_err_t esp_wifi_scan_start(const wifi_scan_config_t *sc, bool block) {
    s_scans++;
    s_awake_at_scan = s_awake_depth;
    s_scan_running = true;
    s_scan_cut = false;
    void (*during)(void) = s_during_scan;
    s_during_scan = NULL;
    if (during) during();
    s_nscan = 0;
    for (int i = 0; i < s_nap && !s_scan_cut; i++) {   // cut short at once: nothing heard
        fake_ap_t *a = &s_aps[i];
        if (!a->present) continue;
        if (sc->ssid && strcmp(a->ssid, (const char *)sc->ssid) != 0) continue;
        wifi_ap_record_t *r = &s_scan[s_nscan++];
        memset(r, 0, sizeof(*r));
        memcpy(r->bssid, a->bssid, 6);
        if (!a->hidden || sc->ssid) strncpy((char *)r->ssid, a->ssid, 32);
        r->primary = a->channel;
        r->rssi = a->rssi;
        r->authmode = a->auth;
    }
    if (s_order != 2) qsort(s_scan, (size_t)s_nscan, sizeof(s_scan[0]), by_rssi);
    s_popped = 0;
    s_scan_running = false;
    // A blocked scan returns ESP_OK whether it ran to its end or not, and
    // posts nothing; one that doesn't block posts its end, and says how.
    if (!block) {
        wifi_event_sta_scan_done_t done = { .status = s_scan_cut ? 1 : 0, .number = (uint8_t)s_nscan };
        s_handler(NULL, WIFI_EVENT, WIFI_EVENT_SCAN_DONE, &done);
    }
    return ESP_OK;
}
esp_err_t esp_wifi_scan_stop(void) {
    if (s_scan_running) s_scan_cut = true;
    return ESP_OK;
}
static bool s_ap_num_fails;
static int s_claimed = -1;   // a count of its own (a coprocessor's word), else what the scan heard
esp_err_t esp_wifi_scan_get_ap_num(uint16_t *n) {
    if (s_ap_num_fails) return ESP_FAIL;
    *n = (uint16_t)(s_claimed >= 0 ? s_claimed : s_nscan);
    return ESP_OK;
}
esp_err_t esp_wifi_scan_get_ap_records(uint16_t *n, wifi_ap_record_t *out) {
    if (*n > s_nscan) *n = (uint16_t)s_nscan;
    memcpy(out, s_scan, *n * sizeof(*out));
    return ESP_OK;
}
// One record at a time (ESP-IDF promises no order): weakest first,
// strongest first, or as the access points were added (s_order 0, 1, 2).
// s_fail_after >= 0: the read fails after that many more records.
static int s_records_read;
esp_err_t esp_wifi_scan_get_ap_record(wifi_ap_record_t *out) {
    if (s_nscan <= 0 || s_fail_after == 0) return ESP_FAIL;
    if (s_fail_after > 0) s_fail_after--;
    s_records_read++;
    *out = s_order ? s_scan[s_popped++] : s_scan[s_nscan - 1];
    if (--s_nscan == 0) s_popped = 0;
    return ESP_OK;
}
esp_err_t esp_wifi_clear_ap_list(void) { s_nscan = 0; s_popped = 0; return ESP_OK; }
esp_err_t esp_wifi_init(const wifi_init_config_t *cfg) { (void)cfg; return ESP_OK; }
esp_err_t esp_wifi_set_storage(wifi_storage_t s) { (void)s; return ESP_OK; }
esp_err_t esp_wifi_set_mode(wifi_mode_t m) { (void)m; return ESP_OK; }
esp_err_t esp_wifi_set_country(const wifi_country_t *c) { (void)c; return ESP_OK; }
esp_err_t esp_wifi_get_country(wifi_country_t *c) { memset(c, 0, sizeof(*c)); return ESP_OK; }
esp_err_t esp_wifi_start(void) { return ESP_OK; }
esp_err_t esp_wifi_set_ps(wifi_ps_type_t t) { (void)t; return ESP_OK; }
esp_err_t esp_wifi_get_mac(wifi_interface_t ifx, uint8_t mac[6]) { (void)ifx; memset(mac, 0, 6); return ESP_OK; }

// ---- Scenarios --------------------------------------------------------------------

static bool join_as(const char *ssid, const char *password, wifi_known_auth_t auth) {
    s_attempts = 0;
    return wifi_mgr_connect(ssid, password, auth, 60000);
}

// As a person typing them in: a password is a secured network, none an open one.
static bool join(const char *ssid, const char *password) {
    return join_as(ssid, password, password[0] ? WIFI_KNOWN_AUTH_PSK : WIFI_KNOWN_AUTH_OPEN);
}

static bool on(int ap) { return s_joined == ap && wifi_mgr_is_connected(); }
/* The driver reconnecting to home a second on (run as s_on_critical: just as a reader asks for the links). */
static void rejoin_home(void) {
    s_now_us += 1000000;
    if (!join("home", "longpassword")) abort();
}

static bool first_pinned(int ap) {
    return s_first_cfg.sta.bssid_set && memcmp(s_first_cfg.sta.bssid, s_aps[ap].bssid, 6) == 0;
}

static int cached_auth(const char *ssid) {
    wifi_scan_entry_t seen[25];
    int n = wifi_mgr_get_cached_scan(seen, 25);
    for (int i = 0; i < n; i++) if (!strcmp(seen[i].ssid, ssid)) return seen[i].auth_mode;
    return -1;
}

static _Atomic int s_ups;
static void count_up(void) { s_ups++; }

static bool s_held;
static void *race_disconnect(void *arg) {
    (void)arg;
    s_stall_thread = pthread_self();
    deliver_disconnect(WIFI_REASON_NO_AP_FOUND, NULL);
    return NULL;
}
static void *race_hold(void *arg) {
    (void)arg;
    s_held = wifi_mgr_require_wpa3();
    return NULL;
}

// What other tasks do during a scan (s_during_scan).
static void stop_retries(void) { wifi_mgr_disconnect(); }   // join_saved_networks(), before its own scans
static void stop_scan(void) { esp_wifi_scan_stop(); }        // something else ends it
static void cancel_join(void) { wifi_mgr_cancel_join(); }    // setup taking over
static void fire_timer(void) { CHECK(timer_due()); }       // the timer task
static void wifi_off(void) { wifi_mgr_disconnect(); }         // Wi-Fi turned off, a nap, a forget, an unpair
// A connect's join under way, as the timer task's own callback runs (s_on_critical).
static void late_reconnect(void) { s_timer->cb(s_timer); }
static void *disconnect_mid_connect(void *arg) {
    (void)arg;
    while (s_connect_stall != 2) {
        struct timespec t = { 0, 1000000 };
        nanosleep(&t, NULL);
    }
    wifi_mgr_disconnect();
    s_disconnect_returned = true;
    return NULL;
}
// Joined home, then dropped: a reconnect scheduled.
static int joined_then_dropped(void) {
    s_nap = 0;
    int home = add_ap("home", 1, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
    add_ap("cafe", 2, -60, WIFI_AUTH_OPEN, NULL);
    CHECK(join("home", "longpassword") && on(home));
    int was = s_joined;
    s_joined = -1;
    deliver_disconnect(WIFI_REASON_BEACON_TIMEOUT, s_aps[was].bssid);
    CHECK(s_timer && s_timer->running && !wifi_mgr_is_connected());
    return home;
}

int main(int argc, char **argv) {
    wifi_mgr_init();
    const char *which = argc > 1 ? argv[1] : "";

    if (!strcmp(which, "floor")) {
        // A password asks for WPA2 or better, whatever its length.
        int home = add_ap("home", 1, -70, WIFI_AUTH_WPA2_PSK, "longpassword");
        CHECK(join("home", "longpassword") && on(home));
        CHECK(s_cfg.sta.threshold.authmode == WIFI_AUTH_WPA2_PSK);
        // Without one, only an open network.
        int cafe = add_ap("cafe", 2, -60, WIFI_AUTH_OPEN, NULL);
        CHECK(join("cafe", "") && on(cafe));
        CHECK(s_cfg.sta.threshold.authmode == WIFI_AUTH_OPEN);
        printf("PASS floor\n");
    } else if (!strcmp(which, "no_open_lookalike")) {
        // A short password (WEP-length) for a network with a stronger open
        // lookalike nearby: the join never lands on the open one.
        add_ap("old", 1, -70, WIFI_AUTH_WEP, "abcde");
        int twin = add_ap("old", 2, -40, WIFI_AUTH_OPEN, NULL);
        join("old", "abcde");
        CHECK(s_joined != twin);
        CHECK(s_cfg.sta.threshold.authmode == WIFI_AUTH_WPA2_PSK);
        printf("PASS no_open_lookalike\n");
    } else if (!strcmp(which, "pin_secured")) {
        // A scan heard a stronger open lookalike of a secured network: a join
        // with the password goes straight to the secured AP, first try.
        int home = add_ap("home", 1, -70, WIFI_AUTH_WPA2_PSK, "longpassword");
        int twin = add_ap("home", 2, -40, WIFI_AUTH_OPEN, NULL);
        wifi_scan_entry_t seen[8];
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1);
        CHECK(join("home", "longpassword") && on(home));
        CHECK(first_pinned(home) && !first_pinned(twin));
        CHECK(s_connect_calls == 1);
        CHECK(wifi_mgr_has_cached_ap("home", WIFI_KNOWN_AUTH_PSK, -75));
        CHECK(!wifi_mgr_has_cached_ap("home", WIFI_KNOWN_AUTH_SAE, -75));   // WPA2 alone: no WPA3 join
        CHECK(!wifi_mgr_has_cached_ap("home", WIFI_KNOWN_AUTH_PSK, -60));   // the secured AP is -70
        printf("PASS pin_secured\n");
    } else if (!strcmp(which, "pin_open")) {
        // And the reverse: an open network with a stronger secured AP under its name.
        int cafe = add_ap("cafe", 1, -70, WIFI_AUTH_OPEN, NULL);
        int other = add_ap("cafe", 2, -40, WIFI_AUTH_WPA2_PSK, "theirpassword");
        wifi_scan_entry_t seen[8];
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1);
        CHECK(join("cafe", "") && on(cafe));
        CHECK(first_pinned(cafe) && !first_pinned(other));
        CHECK(s_connect_calls == 1);
        printf("PASS pin_open\n");
    } else if (!strcmp(which, "joined_ap_cached_by_kind")) {
        // The AP joined (GOT_IP) is cached for its kind: a later join of the
        // other kind doesn't go to it.
        int home = add_ap("home", 1, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        CHECK(join("home", "longpassword") && on(home));
        CHECK(wifi_mgr_has_cached_ap("home", WIFI_KNOWN_AUTH_PSK, -75));
        CHECK(!wifi_mgr_has_cached_ap("home", WIFI_KNOWN_AUTH_OPEN, -75));
        CHECK(!wifi_mgr_has_cached_ap("home", WIFI_KNOWN_AUTH_OWE, -75));
        printf("PASS joined_ap_cached_by_kind\n");
    } else if (!strcmp(which, "merge_keeps_secured")) {
        // The picker's list: a refresh scan that heard only an open lookalike
        // (the secured AP missed under BLE coexistence) doesn't turn the
        // network open.
        int home = add_ap("home", 1, -70, WIFI_AUTH_WPA2_PSK, "longpassword");
        CHECK(wifi_mgr_scan_and_cache() == 1);
        CHECK(cached_auth("home") == WIFI_AUTH_WPA2_PSK);
        s_aps[home].present = false;
        add_ap("home", 2, -40, WIFI_AUTH_OPEN, NULL);
        CHECK(wifi_mgr_scan_and_merge_cache() == 1);
        CHECK(cached_auth("home") != WIFI_AUTH_OPEN);
        printf("PASS merge_keeps_secured\n");
    } else if (!strcmp(which, "network_auth")) {
        int home = add_ap("home", 1, -70, WIFI_AUTH_WPA2_PSK, "longpassword");
        add_ap("cafe", 2, -60, WIFI_AUTH_OPEN, NULL);
        int hidden = add_ap("hid", 3, -60, WIFI_AUTH_OPEN, NULL);
        s_aps[hidden].hidden = true;
        add_ap("corp", 7, -60, WIFI_AUTH_WPA2_ENTERPRISE, NULL);
        CHECK(wifi_mgr_scan_and_cache() == 3);
        CHECK(wifi_mgr_network_auth("home") == WIFI_KNOWN_AUTH_PSK);   // the picker showed it secured
        CHECK(wifi_mgr_network_auth("cafe") == WIFI_KNOWN_AUTH_OPEN);
        CHECK(wifi_mgr_network_auth("hid") == WIFI_KNOWN_AUTH_OPEN);  // entered by hand: a scan for it answers open
        CHECK(wifi_mgr_network_auth("gone") == WIFI_KNOWN_AUTH_UNKNOWN);   // nothing answers
        CHECK(wifi_mgr_network_auth("corp") == WIFI_KNOWN_AUTH_UNSUPPORTED);   // no join here takes it
        // An open lookalike appears; the secured AP still answers a scan for
        // the name: secured.
        add_ap("home", 4, -40, WIFI_AUTH_OPEN, NULL);
        CHECK(wifi_mgr_network_auth("home") == WIFI_KNOWN_AUTH_PSK);
        // A secured AP under an open network's name answers now: secured.
        add_ap("cafe", 5, -50, WIFI_AUTH_WPA2_PSK, "x1234567");
        CHECK(wifi_mgr_network_auth("cafe") == WIFI_KNOWN_AUTH_PSK);
        // Not heard now (coexistence): as the picker showed it.
        s_aps[home].present = false;
        for (int i = 0; i < s_nap; i++) if (!strcmp(s_aps[i].ssid, "cafe")) s_aps[i].present = false;
        add_ap("cafe2", 6, -60, WIFI_AUTH_OPEN, NULL);
        CHECK(wifi_mgr_scan_and_merge_cache() >= 1);
        s_aps[s_nap - 1].present = false;
        CHECK(wifi_mgr_network_auth("cafe2") == WIFI_KNOWN_AUTH_OPEN);
        // A name longer than 802.11 allows is no network, and never reaches the driver.
        char long_name[40];
        memset(long_name, 'A', 33);
        long_name[33] = '\0';
        int scans = s_scans;
        CHECK(wifi_mgr_network_auth(long_name) == WIFI_KNOWN_AUTH_UNKNOWN);
        wifi_scan_entry_t seen[4];
        CHECK(wifi_mgr_scan(seen, 4, 0, long_name) == 0);
        CHECK(s_scans == scans);
        printf("PASS network_auth\n");
    } else if (!strcmp(which, "owe")) {
        // An OWE network (Enhanced Open) joins with no password, as OWE,
        // never on an open AP under its name; an open join can't take it.
        int airport = add_ap("airport", 1, -70, WIFI_AUTH_OWE, NULL);
        int twin = add_ap("airport", 2, -40, WIFI_AUTH_OPEN, NULL);
        wifi_scan_entry_t seen[8];
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1);
        s_aps[twin].present = false;
        CHECK(wifi_mgr_network_auth("airport") == WIFI_KNOWN_AUTH_OWE);
        s_aps[twin].present = true;
        CHECK(join_as("airport", "", WIFI_KNOWN_AUTH_OWE) && on(airport));
        CHECK(s_cfg.sta.threshold.authmode == WIFI_AUTH_OWE && s_cfg.sta.owe_enabled);
        CHECK(first_pinned(airport) && !first_pinned(twin));
        CHECK(wifi_mgr_has_cached_ap("airport", WIFI_KNOWN_AUTH_OWE, -75));
        CHECK(!wifi_mgr_has_cached_ap("airport", WIFI_KNOWN_AUTH_PSK, -75));
        // Joined as open, the same name lands on the open AP only, OWE off.
        CHECK(join_as("airport", "", WIFI_KNOWN_AUTH_OPEN) && on(twin) && !s_cfg.sta.owe_enabled);
        s_aps[twin].present = false;
        CHECK(!join_as("airport", "", WIFI_KNOWN_AUTH_OPEN) && !on(airport));
        printf("PASS owe\n");
    } else if (!strcmp(which, "sae")) {
        // A network saved as WPA3 joins with WPA3 and protected management
        // frames, never a WPA2 AP under its name (whose handshake would give
        // the password away to guessing).
        int twin = add_ap("lab", 1, -40, WIFI_AUTH_WPA2_PSK, "lab-pass");
        wifi_scan_entry_t seen[8];
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1);
        CHECK(!wifi_mgr_has_cached_ap("lab", WIFI_KNOWN_AUTH_SAE, -75));
        CHECK(!join_as("lab", "lab-pass", WIFI_KNOWN_AUTH_SAE) && s_joined != twin);
        CHECK(s_cfg.sta.threshold.authmode == WIFI_AUTH_WPA3_PSK && s_cfg.sta.pmf_cfg.required);
        // The WPA3 AP (or a WPA2/WPA3 one) is joined, the stronger WPA2 one
        // never.
        int lab = add_ap("lab", 2, -60, WIFI_AUTH_WPA3_PSK, "lab-pass");
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1);
        CHECK(join_as("lab", "lab-pass", WIFI_KNOWN_AUTH_SAE) && on(lab));
        s_aps[lab].auth = WIFI_AUTH_WPA2_WPA3_PSK;
        CHECK(join_as("lab", "lab-pass", WIFI_KNOWN_AUTH_SAE) && on(lab));
        // The strongest AP speaking WPA3: pinned from the scan, first try.
        s_aps[twin].present = false;
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1);
        CHECK(wifi_mgr_has_cached_ap("lab", WIFI_KNOWN_AUTH_SAE, -75));
        CHECK(join_as("lab", "lab-pass", WIFI_KNOWN_AUTH_SAE) && on(lab) && first_pinned(lab));
        s_aps[twin].present = true;
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1);
        // As WPA2-or-better, the same password takes any of them; the
        // strongest here, the WPA2 one.
        CHECK(join_as("lab", "lab-pass", WIFI_KNOWN_AUTH_PSK) && on(twin) && !s_cfg.sta.pmf_cfg.required);
        printf("PASS sae\n");
    } else if (!strcmp(which, "wpa3_only")) {
        // A network whose APs asking for a password all speak WPA3 alone is
        // WPA3 (SAE); one taking WPA2 (or WPA2/WPA3) makes it WPA2 or better,
        // in a scan or across cached scans.
        int lab = add_ap("lab", 1, -50, WIFI_AUTH_WPA3_PSK, "lab-pass");
        add_ap("lab", 2, -60, WIFI_AUTH_WPA3_PSK, "lab-pass");
        add_ap("lab", 4, -45, WIFI_AUTH_OPEN, NULL);   // an open lookalike changes nothing
        CHECK(wifi_mgr_network_auth("lab") == WIFI_KNOWN_AUTH_SAE);
        CHECK(wifi_mgr_scan_and_cache() == 1 && wifi_mgr_heard_network_auth("lab", true) == WIFI_KNOWN_AUTH_SAE);
        int old = add_ap("lab", 3, -70, WIFI_AUTH_WPA2_PSK, "lab-pass");
        CHECK(wifi_mgr_scan_and_merge_cache() == 1 && wifi_mgr_heard_network_auth("lab", true) == WIFI_KNOWN_AUTH_PSK);
        s_aps[old].present = false;   // missed by a later scan: still WPA2 or better
        CHECK(wifi_mgr_scan_and_merge_cache() == 1 && wifi_mgr_heard_network_auth("lab", true) == WIFI_KNOWN_AUTH_PSK);
        s_nap = 0;
        add_ap("mixed", 5, -50, WIFI_AUTH_WPA2_WPA3_PSK, "pw-mixed");
        CHECK(wifi_mgr_network_auth("mixed") == WIFI_KNOWN_AUTH_PSK);
        // What scans heard outlasts more networks than a scan shows: one heard
        // again stays (the one heard least recently goes), and one gone from it
        // is the cached scan list's word.
        s_nap = 0;
        add_ap("cafe", 7, -50, WIFI_AUTH_OWE, NULL);
        CHECK(wifi_mgr_scan_and_cache() == 1);   // home isn't in the cached list: only what scans heard has it
        for (int round = 0; round < 12; round++) {
            s_nap = 0;
            add_ap("home", 8, -55, WIFI_AUTH_WPA2_PSK, "longpassword");
            static char names[12][7][16];   // the fake APs keep their names by pointer
            for (int k = 0; k < 7; k++) {
                snprintf(names[round][k], sizeof(names[round][k]), "net-%d-%d", round, k);
                add_ap(names[round][k], (uint8_t)(16 + k), -60, WIFI_AUTH_WPA2_PSK, "longpassword");
            }
            wifi_scan_entry_t flood[8];
            CHECK(wifi_mgr_scan(flood, 8, 0, NULL) == 8);
            CHECK(wifi_mgr_heard_network_auth("home", true) == WIFI_KNOWN_AUTH_PSK);   // heard every time: kept
        }
        CHECK(wifi_mgr_heard_network_auth("cafe", false) == WIFI_KNOWN_AUTH_OWE);   // gone from it: the cached list
        // A plain scan (a picker's) is heard too.
        s_nap = 0;
        add_ap("lounge", 6, -50, WIFI_AUTH_OWE, NULL);
        CHECK(wifi_mgr_heard_network_auth("lounge", false) == WIFI_KNOWN_AUTH_UNKNOWN);
        wifi_scan_entry_t seen[8];
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1 && wifi_mgr_heard_network_auth("lounge", false) == WIFI_KNOWN_AUTH_OWE);
        // Whether the AP the connection in use joined speaks WPA3 alone.
        s_nap = 0;
        lab = add_ap("lab", 1, -50, WIFI_AUTH_WPA3_PSK, "lab-pass");
        CHECK(!wifi_mgr_connected_wpa3_only());
        CHECK(join_as("lab", "lab-pass", WIFI_KNOWN_AUTH_PSK) && on(lab) && wifi_mgr_connected_wpa3_only());
        // Held to WPA3 from here: the configuration its reconnects use asks for
        // WPA3 and protected management frames.
        CHECK(s_cfg.sta.threshold.authmode == WIFI_AUTH_WPA2_PSK && !s_cfg.sta.pmf_cfg.required);
        CHECK(wifi_mgr_require_wpa3());
        CHECK(s_cfg.sta.threshold.authmode == WIFI_AUTH_WPA3_PSK && s_cfg.sta.pmf_cfg.required);
        wifi_mgr_disconnect();
        CHECK(!wifi_mgr_connected_wpa3_only());
        s_aps[lab].auth = WIFI_AUTH_WPA2_WPA3_PSK;
        CHECK(join_as("lab", "lab-pass", WIFI_KNOWN_AUTH_PSK) && on(lab) && !wifi_mgr_connected_wpa3_only());
        printf("PASS wpa3_only\n");
    } else if (!strcmp(which, "dense")) {
        // More, stronger networks than a scan keeps: the saved one is kept
        // (and its AP cached for the join), without a probe naming it; the
        // rest are the strongest, strongest first.
        static char names[48][16];
        for (int k = 0; k < 48; k++) {
            snprintf(names[k], sizeof(names[k]), "near-%d", k);
            add_ap(names[k], (uint8_t)(16 + k), (int8_t)(-30 - k), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        int home = add_ap("home", 8, -88, WIFI_AUTH_WPA2_PSK, "longpassword");
        wifi_scan_entry_t seen[40];
        for (int order = 0; order < 3; order++) {   // whichever order the records come in
            s_order = order;
            int n = wifi_mgr_scan(seen, 40, 0, NULL);
            bool there = false;
            for (int i = 0; i < n; i++) there = there || !strcmp(seen[i].ssid, "home");
            CHECK(n == 40 && !there);   // not kept: the strongest 40
            for (int i = 1; i < n; i++) CHECK(seen[i - 1].rssi >= seen[i].rssi);
            CHECK(!strcmp(seen[0].ssid, "near-0") && !strcmp(seen[39].ssid, "near-39"));
        }
        s_order = 0;
        int n;
        bool there;
        const char *keep[] = { "home" };
        n = wifi_mgr_scan_keeping(seen, 40, 0, NULL, keep, 1);
        there = false;
        for (int i = 0; i < n; i++) there = there || !strcmp(seen[i].ssid, "home");
        CHECK(n == 40 && there && !strcmp(seen[n - 1].ssid, "home"));
        CHECK(!strcmp(seen[0].ssid, "near-0") && !strcmp(seen[38].ssid, "near-38"));
        CHECK(wifi_mgr_has_cached_ap("home", WIFI_KNOWN_AUTH_PSK, INT8_MIN));
        CHECK(join("home", "longpassword") && on(home));
        CHECK(wifi_mgr_scan_keeping(seen, 40, 0, NULL, keep, 1) == 40 && wifi_mgr_joined_ap_broadcasts());
        printf("PASS dense\n");
    } else if (!strcmp(which, "order")) {
        // A scan's summary doesn't depend on the order its records come in: a
        // mixed network's weak WPA2 radio counts however many stronger
        // networks come between it and its WPA3 one.
        add_ap("office", 8, -80, WIFI_AUTH_WPA2_PSK, "longpassword");
        static char names[16][16];
        for (int k = 0; k < 16; k++) {
            snprintf(names[k], sizeof(names[k]), "near-%d", k);
            add_ap(names[k], (uint8_t)(16 + k), (int8_t)(-40 - k), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        add_ap("office", 9, -30, WIFI_AUTH_WPA3_PSK, "longpassword");
        for (int order = 0; order < 3; order++) {
            s_order = order;
            wifi_scan_entry_t seen[16];
            CHECK(wifi_mgr_scan(seen, 16, 0, NULL) == 16);
            CHECK(!strcmp(seen[0].ssid, "office") && seen[0].auth_mode == WIFI_AUTH_WPA2_PSK);
            CHECK(wifi_mgr_heard_network_auth("office", true) == WIFI_KNOWN_AUTH_PSK);
            CHECK(!strcmp(seen[15].ssid, "near-14"));
        }
        printf("PASS order\n");
    } else if (!strcmp(which, "deep")) {
        // Past the records a scan holds (a very crowded place) the strongest
        // count, and the kept networks' however weak, in any order: a mixed
        // network's WPA2 radio, the 126th strongest other, still counts.
        add_ap("mixed", 8, -21, WIFI_AUTH_WPA3_PSK, "longpassword");
        add_ap("home", 10, -99, WIFI_AUTH_WPA2_PSK, "longpassword");
        add_ap("home2", 11, -100, WIFI_AUTH_WPA2_PSK, "longpassword");
        static char names[138][16];
        for (int k = 0; k < 124; k++) {
            snprintf(names[k], sizeof(names[k]), "n-%d", k);
            add_ap(names[k], (uint8_t)(16 + k), (int8_t)(-22 - k * 58 / 124), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        add_ap("mixed", 9, -81, WIFI_AUTH_WPA2_PSK, "longpassword");   // the 128th record added
        for (int k = 124; k < 138; k++) {
            snprintf(names[k], sizeof(names[k]), "n-%d", k);
            add_ap(names[k], (uint8_t)(16 + k), (int8_t)(-85 - (k - 124)), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        const char *keep[] = { "home", "home2" };
        for (int order = 0; order < 3; order++) {
            s_order = order;
            wifi_scan_entry_t seen[40];
            CHECK(wifi_mgr_scan_keeping(seen, 40, 0, NULL, keep, 2) == 40);
            CHECK(!strcmp(seen[0].ssid, "mixed") && seen[0].auth_mode == WIFI_AUTH_WPA2_PSK);
            CHECK(!strcmp(seen[38].ssid, "home") && !strcmp(seen[39].ssid, "home2"));
            for (int i = 1; i < 40; i++) CHECK(seen[i - 1].rssi >= seen[i].rssi);
        }
        printf("PASS deep\n");
    } else if (!strcmp(which, "partial")) {
        add_early(45);
        // A scan that held only some of a network's records (a very crowded
        // place, no keep list: the boot scan's, a picker's) is no word that it
        // speaks WPA3 alone: its WPA2 radio, 129th strongest, went unheld.
        add_ap("office", 8, -21, WIFI_AUTH_WPA3_PSK, "longpassword");
        static char names[140][16];
        for (int k = 0; k < 127; k++) {
            snprintf(names[k], sizeof(names[k]), "n-%d", k);
            add_ap(names[k], (uint8_t)(16 + k), (int8_t)(-22 - k * 58 / 127), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        add_ap("office", 9, -90, WIFI_AUTH_WPA2_PSK, "longpassword");
        for (int order = 0; order < 3; order++) {
            s_order = order;
            wifi_scan_entry_t seen[40];
            CHECK(wifi_mgr_scan(seen, 40, 0, NULL) == 40);
            CHECK(!strcmp(seen[0].ssid, "office") && seen[0].auth_mode != WIFI_AUTH_WPA3_PSK);
            CHECK(wifi_mgr_heard_network_auth("office", true) == WIFI_KNOWN_AUTH_PSK);
        }
        printf("PASS partial\n");
    } else if (!strcmp(which, "kept_full")) {
        // A saved network with more access points than a scan holds: its
        // strongest are held whatever order they come in (the strongest last).
        for (int k = 0; k < 140; k++) {
            add_ap("corp", (uint8_t)(16 + k), (int8_t)(-60 - k / 4), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        int best = add_ap("corp", 8, -20, WIFI_AUTH_WPA2_PSK, "longpassword");
        s_order = 2;
        const char *keep[] = { "corp" };
        wifi_scan_entry_t seen[40];
        CHECK(wifi_mgr_scan_keeping(seen, 40, 0, NULL, keep, 1) == 1 && seen[0].rssi == -20);
        CHECK(wifi_mgr_has_cached_ap("corp", WIFI_KNOWN_AUTH_PSK, -20));
        CHECK(join("corp", "longpassword") && on(best));
        printf("PASS kept_full\n");
    } else if (!strcmp(which, "unheld_owe")) {
        // 45 networks heard before the rest (as added), weaker than all but the
        // last of them: past the first 40 networks a scan meets.
        add_early(45);
        // What a record says counts whether the scan holds it or not: an open
        // AP strongest and the same network's OWE AP weakest, a join without a
        // password is OWE, never open.
        add_ap("guest", 8, -21, WIFI_AUTH_OPEN, NULL);
        static char names[127][16];
        for (int k = 0; k < 127; k++) {
            snprintf(names[k], sizeof(names[k]), "n-%d", k);
            add_ap(names[k], (uint8_t)(16 + k), (int8_t)(-22 - k * 58 / 127), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        add_ap("guest", 9, -90, WIFI_AUTH_OWE, NULL);
        for (int order = 0; order < 3; order++) {
            s_order = order;
            wifi_scan_entry_t seen[40];
            CHECK(wifi_mgr_scan(seen, 40, 0, NULL) == 40);
            CHECK(!strcmp(seen[0].ssid, "guest") && seen[0].auth_mode == WIFI_AUTH_OWE);
        }
        CHECK(wifi_mgr_heard_network_auth("guest", false) == WIFI_KNOWN_AUTH_OWE);
        printf("PASS unheld_owe\n");
    } else if (!strcmp(which, "past_the_list")) {
        // What a record says counts past the networks a scan lists: Office's
        // WPA2 radio, 17th network of a 16-entry picker scan, keeps a later
        // WPA3-only hearing from making it WPA3 alone.
        add_ap("office", 8, -50, WIFI_AUTH_OWE, NULL);
        CHECK(wifi_mgr_scan_and_cache() == 1);   // cached as OWE
        s_nap = 0;
        static char names[16][16];
        for (int k = 0; k < 16; k++) {
            snprintf(names[k], sizeof(names[k]), "near-%d", k);
            add_ap(names[k], (uint8_t)(16 + k), (int8_t)(-30 - k), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        add_early(45);
        add_ap("office", 9, -80, WIFI_AUTH_WPA2_PSK, "longpassword");
        s_order = 2;
        wifi_scan_entry_t seen[16];
        CHECK(wifi_mgr_scan(seen, 16, 0, NULL) == 16);
        s_nap = 0;
        add_ap("office", 10, -40, WIFI_AUTH_WPA3_PSK, "longpassword");
        CHECK(wifi_mgr_scan(seen, 16, 0, NULL) == 1);
        CHECK(wifi_mgr_heard_network_auth("office", true) == WIFI_KNOWN_AUTH_PSK);
        printf("PASS past_the_list\n");
    } else if (!strcmp(which, "kept_each")) {
        // Every saved network keeps a record however many the others have:
        // Backup's only AP, weak, stays when a stronger Corp AP comes after
        // 127 of Corp's; and a stronger Backup AP later takes its place.
        add_ap("backup", 8, -95, WIFI_AUTH_WPA2_PSK, "longpassword");
        for (int k = 0; k < 127; k++) {
            add_ap("corp", (uint8_t)(16 + k), (int8_t)(-40 - k / 8), WIFI_AUTH_WPA2_PSK, "longpassword");   // all stronger than -70
        }
        add_ap("corp", 9, -20, WIFI_AUTH_WPA2_PSK, "longpassword");
        const char *keep[] = { "corp", "backup" };
        for (int order = 0; order < 3; order++) {
            s_order = order;
            wifi_scan_entry_t seen[40];
            CHECK(wifi_mgr_scan_keeping(seen, 40, 0, NULL, keep, 2) == 2);
            CHECK(!strcmp(seen[0].ssid, "corp") && seen[0].rssi == -20 && !strcmp(seen[1].ssid, "backup"));
        }
        int better = add_ap("backup", 10, -70, WIFI_AUTH_WPA2_PSK, "longpassword");
        for (int order = 0; order < 3; order++) {
            s_order = order;
            wifi_scan_entry_t seen[40];
            CHECK(wifi_mgr_scan_keeping(seen, 40, 0, NULL, keep, 2) == 2);
            CHECK(!strcmp(seen[1].ssid, "backup") && seen[1].rssi == -70);
        }
        CHECK(wifi_mgr_has_cached_ap("backup", WIFI_KNOWN_AUTH_PSK, -70));
        CHECK(join("backup", "longpassword") && on(better));
        printf("PASS kept_each\n");
    } else if (!strcmp(which, "many_networks")) {
        // What a scan heard of every network counts, however many it heard
        // and wherever this one came: late's WPA2 radio, 45th network heard,
        // keeps an earlier WPA3-only hearing from standing.
        add_ap("late", 8, -40, WIFI_AUTH_WPA3_PSK, "longpassword");
        wifi_scan_entry_t seen[40];
        CHECK(wifi_mgr_scan(seen, 40, 0, NULL) == 1);
        CHECK(wifi_mgr_heard_network_auth("late", true) == WIFI_KNOWN_AUTH_SAE);
        s_nap = 0;
        static char names[44][16];
        for (int k = 0; k < 44; k++) {
            snprintf(names[k], sizeof(names[k]), "n-%d", k);
            add_ap(names[k], (uint8_t)(16 + k), (int8_t)(-30 - k), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        add_ap("late", 9, -90, WIFI_AUTH_WPA2_PSK, "longpassword");   // the 45th network heard
        s_order = 2;
        CHECK(wifi_mgr_scan(seen, 40, 0, NULL) == 40);
        CHECK(wifi_mgr_heard_network_auth("late", true) == WIFI_KNOWN_AUTH_PSK);
        printf("PASS many_networks\n");
    } else if (!strcmp(which, "history_kept")) {
        // What scans heard before stays with a network a scan lists, however
        // many others the scan makes room for: Guest, heard as OWE, and
        // Office, heard taking WPA2, are the oldest of a full history when a
        // 16-entry picker scan lists Guest open and Office's WPA3 radio alone
        // and leaves one new network out.
        add_ap("guest", 8, -50, WIFI_AUTH_OWE, NULL);
        wifi_scan_entry_t seen[64];
        CHECK(wifi_mgr_scan(seen, 40, 0, NULL) == 1);   // the oldest
        s_nap = 0;
        add_ap("office", 9, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        CHECK(wifi_mgr_scan(seen, 40, 0, NULL) == 1);   // the next oldest
        s_nap = 0;
        static char names[62][16];
        for (int k = 0; k < 62; k++) {
            snprintf(names[k], sizeof(names[k]), "f-%d", k);
            add_ap(names[k], (uint8_t)(16 + k), (int8_t)(-30 - k / 2), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        CHECK(wifi_mgr_scan(seen, 64, 0, NULL) == 62);   // the history full, Guest and Office the oldest
        s_nap = 0;
        add_ap("guest", 10, -20, WIFI_AUTH_OPEN, NULL);
        add_ap("office", 11, -21, WIFI_AUTH_WPA3_PSK, "longpassword");
        for (int k = 0; k < 14; k++) add_ap(names[k], (uint8_t)(16 + k), (int8_t)(-30 - k), WIFI_AUTH_WPA2_PSK, "longpassword");
        add_ap("newbie", 12, -90, WIFI_AUTH_WPA2_PSK, "longpassword");
        s_order = 2;
        CHECK(wifi_mgr_scan(seen, 16, 0, NULL) == 16);
        CHECK(wifi_mgr_heard_network_auth("guest", false) == WIFI_KNOWN_AUTH_OWE);
        CHECK(wifi_mgr_heard_network_auth("office", true) == WIFI_KNOWN_AUTH_PSK);
        printf("PASS history_kept\n");
    } else if (!strcmp(which, "ap_num_fails")) {
        // A scan whose count can't be read is no scan: nothing changes.
        int lab = add_ap("lab", 8, -40, WIFI_AUTH_WPA2_PSK, "lab-pass");
        wifi_scan_entry_t seen[8];
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1);
        CHECK(join("lab", "lab-pass") && on(lab) && wifi_mgr_joined_ap_broadcasts());
        s_ap_num_fails = true;
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == -1);
        s_ap_num_fails = false;
        CHECK(wifi_mgr_joined_ap_broadcasts());
        printf("PASS ap_num_fails\n");
    } else if (!strcmp(which, "short_read_keeps")) {
        // A read that fails partway leaves what the last scan knew: the
        // joined AP still known to broadcast its name.
        int lab = add_ap("lab", 8, -40, WIFI_AUTH_WPA2_PSK, "lab-pass");
        add_ap("other", 9, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        wifi_scan_entry_t seen[8];
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 2);
        CHECK(join("lab", "lab-pass") && on(lab) && wifi_mgr_joined_ap_broadcasts());
        s_order = 1;
        s_fail_after = 1;
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == -1);
        CHECK(wifi_mgr_joined_ap_broadcasts());
        s_fail_after = -1;
        printf("PASS short_read_keeps\n");
    } else if (!strcmp(which, "broadcasts_late")) {
        // The access points broadcasting a name a scan remembers are the
        // strongest, whichever order they come in: the joined AP, heard last
        // after 45 weaker ones, is known to broadcast.
        static char names[45][16];
        for (int k = 0; k < 45; k++) {
            snprintf(names[k], sizeof(names[k]), "far-%d", k);
            add_ap(names[k], (uint8_t)(16 + k), (int8_t)(-50 - k), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        int lab = add_ap("lab", 8, -20, WIFI_AUTH_WPA2_PSK, "lab-pass");
        s_order = 2;
        wifi_scan_entry_t seen[40];
        CHECK(wifi_mgr_scan(seen, 40, 0, NULL) == 40);
        CHECK(join("lab", "lab-pass") && on(lab));
        CHECK(wifi_mgr_joined_ap_broadcasts());
        printf("PASS broadcasts_late\n");
    } else if (!strcmp(which, "short_read")) {
        // A read that fails partway is no scan: nothing from it is used, so a
        // mixed network's missing WPA2 radio can't make it WPA3-only.
        add_ap("mixed", 9, -40, WIFI_AUTH_WPA3_PSK, "longpassword");
        add_ap("mixed", 10, -60, WIFI_AUTH_WPA2_PSK, "longpassword");
        s_order = 1;
        s_fail_after = 1;
        wifi_scan_entry_t seen[8];
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == -1);
        CHECK(wifi_mgr_heard_network_auth("mixed", true) == WIFI_KNOWN_AUTH_UNKNOWN);
        CHECK(!wifi_mgr_has_cached_ap("mixed", WIFI_KNOWN_AUTH_SAE, INT8_MIN));
        s_fail_after = -1;
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1);
        CHECK(wifi_mgr_heard_network_auth("mixed", true) == WIFI_KNOWN_AUTH_PSK);
        printf("PASS short_read\n");
    } else if (!strcmp(which, "cache_keeps_saved")) {
        // A full BSSID cache makes room for every saved network a scan keeps:
        // one never pushes another out.
        static char names[30][16];
        for (int k = 0; k < 30; k++) {
            snprintf(names[k], sizeof(names[k]), "near-%d", k);
            add_ap(names[k], (uint8_t)(16 + k), (int8_t)(-30 - k), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        wifi_scan_entry_t seen[40];
        CHECK(wifi_mgr_scan(seen, 40, 0, NULL) == 30);   // fills the cache
        add_ap("k1", 8, -80, WIFI_AUTH_WPA2_PSK, "longpassword");
        add_ap("k2", 9, -85, WIFI_AUTH_WPA2_PSK, "longpassword");
        const char *keep[] = { "k1", "k2" };
        CHECK(wifi_mgr_scan_keeping(seen, 40, 0, NULL, keep, 2) == 32);
        CHECK(wifi_mgr_has_cached_ap("k1", WIFI_KNOWN_AUTH_PSK, INT8_MIN));
        CHECK(wifi_mgr_has_cached_ap("k2", WIFI_KNOWN_AUTH_PSK, INT8_MIN));
        printf("PASS cache_keeps_saved\n");
    } else if (!strcmp(which, "heard_merge")) {
        // What scans heard, merged with the cached list's word by auth_rank:
        // a hearing of only some of its access points, after it went from what
        // scans heard, never weakens it.
        add_ap("cafe", 7, -50, WIFI_AUTH_OWE, NULL);
        add_ap("mixed", 9, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        add_ap("mixed", 10, -60, WIFI_AUTH_WPA3_PSK, "longpassword");
        add_ap("cafe2", 12, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        CHECK(wifi_mgr_scan_and_cache() == 3);
        static char names[12][7][16];
        for (int round = 0; round < 12; round++) {
            s_nap = 0;
            for (int k = 0; k < 7; k++) {
                snprintf(names[round][k], sizeof(names[round][k]), "flood-%d-%d", round, k);
                add_ap(names[round][k], (uint8_t)(16 + k), -60, WIFI_AUTH_WPA2_PSK, "longpassword");
            }
            wifi_scan_entry_t flood[8];
            CHECK(wifi_mgr_scan(flood, 8, 0, NULL) == 7);
        }
        s_nap = 0;
        add_ap("cafe", 11, -40, WIFI_AUTH_OPEN, NULL);   // only an open lookalike heard now
        add_ap("mixed", 10, -60, WIFI_AUTH_WPA3_PSK, "longpassword");   // only the WPA3 AP
        add_ap("cafe2", 13, -45, WIFI_AUTH_OWE, NULL);   // a password before, OWE now
        wifi_scan_entry_t seen[8];
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 3);
        CHECK(wifi_mgr_heard_network_auth("cafe", false) == WIFI_KNOWN_AUTH_OWE);
        CHECK(wifi_mgr_heard_network_auth("mixed", true) == WIFI_KNOWN_AUTH_PSK);
        CHECK(wifi_mgr_heard_network_auth("cafe2", false) == WIFI_KNOWN_AUTH_OWE);   // never open
        CHECK(wifi_mgr_heard_network_auth("cafe2", true) == WIFI_KNOWN_AUTH_PSK);    // a password: WPA2 heard
        // Not gone from what scans heard (just heard asking for a password),
        // the same: each join takes what was heard for its own kind.
        s_nap = 0;
        add_ap("cafe3", 14, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        add_ap("lab2", 15, -50, WIFI_AUTH_OWE, NULL);
        CHECK(wifi_mgr_scan_and_cache() == 2);
        s_nap = 0;
        add_ap("cafe3", 16, -45, WIFI_AUTH_OWE, NULL);
        add_ap("lab2", 17, -45, WIFI_AUTH_WPA3_PSK, "longpassword");
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 2);
        CHECK(wifi_mgr_heard_network_auth("cafe3", false) == WIFI_KNOWN_AUTH_OWE);
        CHECK(wifi_mgr_heard_network_auth("lab2", true) == WIFI_KNOWN_AUTH_SAE);    // OWE takes no password
        CHECK(wifi_mgr_heard_network_auth("lab2", false) == WIFI_KNOWN_AUTH_OWE);
        // Both kinds in one scan, the same.
        s_nap = 0;
        add_ap("duo", 18, -40, WIFI_AUTH_WPA2_PSK, "longpassword");
        add_ap("duo", 19, -50, WIFI_AUTH_OWE, NULL);
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1);
        CHECK(wifi_mgr_heard_network_auth("duo", false) == WIFI_KNOWN_AUTH_OWE);
        CHECK(wifi_mgr_heard_network_auth("duo", true) == WIFI_KNOWN_AUTH_PSK);
        printf("PASS heard_merge\n");
    } else if (!strcmp(which, "link_stats")) {
        // The connections to each network, each that got an address, and the
        // time connected to it, whichever networks were joined in between.
        int home = add_ap("home", 1, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        uint32_t links, epoch, home_epoch;
        int64_t on_us;
        CHECK(!wifi_mgr_link_stats("home", &links, &on_us, &epoch) && links == 0 && on_us == 0);
        CHECK(join("home", "longpassword") && on(home));
        s_now_us += 5000000;
        CHECK(wifi_mgr_link_stats("home", &links, &on_us, &epoch) && links == 1 && on_us >= 5000000 && on_us < 6000000);
        home_epoch = epoch;
        wifi_mgr_disconnect();
        s_now_us += 60000000;   // off it a minute: not counted
        CHECK(wifi_mgr_link_stats("home", &links, &on_us, &epoch) && links == 1 && on_us >= 5000000 && on_us < 6000000);
        CHECK(join("home", "longpassword") && on(home));
        s_now_us += 2000000;
        CHECK(wifi_mgr_link_stats("home", &links, &on_us, &epoch) && links == 2 && on_us >= 7000000 && on_us < 9000000);
        int cafe = add_ap("cafe", 2, -40, WIFI_AUTH_OPEN, NULL);
        CHECK(join("cafe", "") && on(cafe));
        s_now_us += 3000000;
        CHECK(wifi_mgr_link_stats("home", &links, &on_us, &epoch) && links == 2 && on_us >= 7000000 && on_us < 9000000
              && epoch == home_epoch);   // another since: home's own count stands
        CHECK(wifi_mgr_link_stats("cafe", &links, &on_us, &epoch) && links == 1 && on_us >= 3000000);
        CHECK(join("home", "longpassword") && on(home));
        CHECK(wifi_mgr_link_stats("home", &links, &on_us, &epoch) && links == 3 && epoch == home_epoch);
        // Four other networks joined since: home made room, its count starts
        // afresh, told apart from the old one.
        static const char *const others[] = { "a", "b", "c", "d" };
        for (int i = 0; i < 4; i++) {
            add_ap(others[i], (uint8_t)(10 + i), -40, WIFI_AUTH_OPEN, NULL);
            CHECK(join(others[i], ""));
        }
        CHECK(!wifi_mgr_link_stats("home", &links, &on_us, &epoch) && links == 0);
        CHECK(join("home", "longpassword") && on(home));
        CHECK(wifi_mgr_link_stats("home", &links, &on_us, &epoch) && links == 1 && epoch != home_epoch);
        // The AP lookup failing as the connection gets its address: counted
        // all the same, under the network its association named.
        s_ap_info_fails = true;
        CHECK(join("cafe", "") && on(cafe));
        s_now_us += 3000000;
        s_ap_info_fails = false;
        CHECK(wifi_mgr_link_stats("cafe", &links, &on_us, &epoch) && links == 1 && on_us >= 3000000);   // counted afresh (made room)
        CHECK(join("home", "longpassword") && on(home));
        // A reconnect just as the time is read (the event loop first): the
        // time connected never goes back.
        s_now_us += 4000000;
        int64_t before;
        uint32_t had;
        CHECK(wifi_mgr_link_stats("home", &had, &before, &epoch) && before >= 4000000);
        wifi_mgr_disconnect();
        s_now_us += 1000000;
        s_on_critical = rejoin_home;
        CHECK(wifi_mgr_link_stats("home", &links, &on_us, &epoch) && links == had + 1 && on_us >= before);
        printf("PASS link_stats\n");
    } else if (!strcmp(which, "answered")) {
        // An answer from Muse is noted against the connection it came over,
        // whatever happens to the link after, and only that network's.
        int home = add_ap("home", 1, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        int cafe = add_ap("cafe", 2, -40, WIFI_AUTH_OPEN, NULL);
        wifi_mgr_on_link_up(count_up);
        CHECK(wifi_mgr_link_answered_us("home") == 0);
        s_now_us = 5000000;
        CHECK(join("home", "longpassword") && on(home) && s_ups == 1);   // the hook, once the connection is counted
        s_now_us = 6000000;
        wifi_mgr_note_answer();
        wifi_mgr_disconnect();
        CHECK(wifi_mgr_link_answered_us("home") == 6000000);   // dropped since: still noted
        s_now_us = 7000000;
        wifi_mgr_note_answer();   // off Wi-Fi: no connection to note it against
        CHECK(join("cafe", "") && on(cafe) && s_ups == 2);
        s_now_us = 8000000;
        wifi_mgr_note_answer();
        CHECK(wifi_mgr_link_answered_us("home") == 6000000 && wifi_mgr_link_answered_us("cafe") == 8000000);
        printf("PASS answered\n");
    } else if (!strcmp(which, "cached_kinds")) {
        // The scan list keeps every kind it heard for a network: one heard
        // with a WPA2 AP and an OWE one, long after other scans pushed it out
        // of what scans heard, is still OWE with no password, not open.
        add_ap("duo", 18, -40, WIFI_AUTH_WPA2_PSK, "longpassword");
        add_ap("duo", 19, -50, WIFI_AUTH_OWE, NULL);
        CHECK(wifi_mgr_scan_and_cache() == 1);
        s_nap = 0;
        add_early(64);
        static char more[16][16];
        for (int k = 0; k < 16; k++) {
            snprintf(more[k], sizeof(more[k]), "late-%d", k);
            add_ap(more[k], (uint8_t)(100 + k), (int8_t)(-30 - k), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        wifi_scan_entry_t seen[8];
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) > 0);   // 80 other networks heard since
        CHECK(wifi_mgr_heard_network_auth("duo", false) == WIFI_KNOWN_AUTH_OWE);
        CHECK(wifi_mgr_heard_network_auth("duo", true) == WIFI_KNOWN_AUTH_PSK);
        // A refresh that hears only the WPA2 AP (BLE coexistence missing the
        // other) keeps the OWE the list heard before.
        s_nap = 0;
        add_ap("duo", 18, -40, WIFI_AUTH_WPA2_PSK, "longpassword");
        CHECK(wifi_mgr_scan_and_merge_cache() >= 1);
        s_nap = 0;
        add_early(64);
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) > 0);
        CHECK(wifi_mgr_heard_network_auth("duo", false) == WIFI_KNOWN_AUTH_OWE);
        CHECK(wifi_mgr_heard_network_auth("duo", true) == WIFI_KNOWN_AUTH_PSK);
        // One listed as WPA3 alone whose refresh hears its WPA2 AP past the
        // fresh list's cap (more, stronger networks): the list has the WPA2
        // too, long after other scans pushed it out of what scans heard, so a
        // password joins it WPA2 or better, not WPA3 alone.
        s_nap = 0;
        add_ap("mix", 40, -40, WIFI_AUTH_WPA3_PSK, "longpassword");
        CHECK(wifi_mgr_scan_and_cache() == 1);
        s_nap = 0;
        static char crowd[25 /* MAX_CACHED_SCANS */][16];
        for (int k = 0; k < 25 /* MAX_CACHED_SCANS */; k++) {
            snprintf(crowd[k], sizeof(crowd[k]), "crowd-%d", k);
            add_ap(crowd[k], (uint8_t)(140 + k), (int8_t)(-20 - k), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        add_ap("mix", 41, -89, WIFI_AUTH_WPA2_PSK, "longpassword");   // past the cap
        CHECK(wifi_mgr_scan_and_merge_cache() >= 1);
        s_nap = 0;
        static char flood[200][16];   // past what scans heard holds
        for (int k = 0; k < 200; k++) {
            snprintf(flood[k], sizeof(flood[k]), "flood-%d", k);
            add_ap(flood[k], (uint8_t)k, (int8_t)(-30 - k % 60), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) > 0);   // 200 other networks heard since
        CHECK(wifi_mgr_heard_network_auth("mix", true) == WIFI_KNOWN_AUTH_PSK);
        // The same with the refresh itself hearing more networks than what
        // scans heard holds (its WPA2 AP heard first, made room for before
        // the refresh merges): into the list as the scan completes.
        s_nap = 0;
        add_ap("mix", 40, -40, WIFI_AUTH_WPA3_PSK, "longpassword");
        CHECK(wifi_mgr_scan_and_cache() == 1);
        s_nap = 0;
        add_ap("mix", 41, -95, WIFI_AUTH_WPA2_PSK, "longpassword");   // read first, the weakest
        for (int k = 0; k < 200; k++) {
            add_ap(flood[k], (uint8_t)k, (int8_t)(-30 - k % 60), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        CHECK(wifi_mgr_scan_and_merge_cache() >= 1);
        CHECK(wifi_mgr_heard_network_auth("mix", true) == WIFI_KNOWN_AUTH_PSK);
        // One listed open whose refresh hears its secured AP past the cap:
        // the list says it asks for a password (the phone's secure).
        s_nap = 0;
        add_ap("cafe", 50, -40, WIFI_AUTH_OPEN, NULL);
        CHECK(wifi_mgr_scan_and_cache() == 1 && cached_auth("cafe") == WIFI_AUTH_OPEN);
        s_nap = 0;
        for (int k = 0; k < 25; k++) {
            add_ap(crowd[k], (uint8_t)(140 + k), (int8_t)(-20 - k), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        add_ap("cafe", 51, -90, WIFI_AUTH_WPA2_PSK, "longpassword");
        CHECK(wifi_mgr_scan_and_merge_cache() >= 1);
        CHECK(cached_auth("cafe") == WIFI_AUTH_WPA2_PSK);
        // One first listed by a refresh that hears only its WPA3 AP, its WPA2
        // AP heard by a scan before: the list takes it in with both, so a
        // password still joins it WPA2 or better long after.
        s_nap = 0;
        add_ap("duet", 60, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1);   // Settings' picker, say
        s_nap = 0;
        add_ap("duet", 61, -40, WIFI_AUTH_WPA3_PSK, "longpassword");
        CHECK(wifi_mgr_scan_and_cache() == 1);
        s_nap = 0;
        for (int k = 0; k < 200; k++) {
            add_ap(flood[k], (uint8_t)k, (int8_t)(-30 - k % 60), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) > 0);   // 200 other networks heard since
        CHECK(wifi_mgr_heard_network_auth("duet", true) == WIFI_KNOWN_AUTH_PSK);
        // One a scan heard asking for a password, first listed by a refresh
        // that hears only an open AP by its name: listed secured (the phone's
        // secure), not open.
        s_nap = 0;
        add_ap("lure", 70, -60, WIFI_AUTH_WPA2_PSK, "longpassword");
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1);
        s_nap = 0;
        add_ap("lure", 71, -40, WIFI_AUTH_OPEN, NULL);
        CHECK(wifi_mgr_scan_and_cache() == 1);
        CHECK(cached_auth("lure") == WIFI_AUTH_WPA2_PSK);
        // A scan's own rows say no less than the list: one listed secured,
        // long gone from what scans heard, heard by a scan (Settings') only
        // as an open AP by its name, is a secured row (a password asked for).
        s_nap = 0;
        add_ap("vault", 80, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        CHECK(wifi_mgr_scan_and_cache() == 1);
        s_nap = 0;
        for (int k = 0; k < 200; k++) {
            add_ap(flood[k], (uint8_t)k, (int8_t)(-30 - k % 60), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) > 0);   // 200 other networks heard: vault gone from what scans heard
        s_nap = 0;
        for (int k = 0; k < 200; k++) {
            add_ap(flood[k], (uint8_t)k, (int8_t)(-30 - k % 60), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        add_ap("vault", 81, -20, WIFI_AUTH_OPEN, NULL);
        int rows = wifi_mgr_scan(seen, 8, 0, NULL);
        bool secured = false;
        for (int i = 0; i < rows; i++) secured = secured || (!strcmp(seen[i].ssid, "vault") && seen[i].auth_mode != WIFI_AUTH_OPEN);
        CHECK(rows > 0 && secured);
        printf("PASS cached_kinds\n");
    } else if (!strcmp(which, "records_bound")) {
        // A count past what any driver holds (a coprocessor's word for it):
        // the scan reads SCAN_RECORDS_MAX records, no more, and goes by them.
        static char names[600][12];
        for (int k = 0; k < 600; k++) {
            snprintf(names[k], sizeof(names[k]), "n-%d", k);
            add_ap(names[k], (uint8_t)k, (int8_t)(-30 - k % 60), WIFI_AUTH_WPA2_PSK, "longpassword");
        }
        s_claimed = 65535;
        s_records_read = 0;
        wifi_scan_entry_t seen[8];
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 8);
        CHECK(s_records_read == 512);
        s_claimed = -1;
        printf("PASS records_bound\n");
    } else if (!strcmp(which, "cfg_race")) {
        // A reconnect's unpinning (the event loop) and a hold to WPA3 (another
        // task) at once: neither writes back a copy of the config read before
        // the other's change; both stand.
        int home = add_ap("home", 1, -50, WIFI_AUTH_WPA3_PSK, "longpassword");
        CHECK(join_as("home", "longpassword", WIFI_KNOWN_AUTH_PSK) && on(home));
        s_cfg.sta.bssid_set = true;
        memcpy(s_cfg.sta.bssid, s_aps[home].bssid, 6);
        s_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        s_cfg.sta.pmf_cfg.required = false;
        s_joined = -1;   // the AP gone: the drop's reason says so
        pthread_t loop, task;
        s_stall = 1;
        CHECK(pthread_create(&loop, NULL, race_disconnect, NULL) == 0);
        while (s_stall != 2) {
            struct timespec t = { 0, 1000000 };
            nanosleep(&t, NULL);
        }
        CHECK(pthread_create(&task, NULL, race_hold, NULL) == 0);
        struct timespec t = { 0, 200000000 };
        nanosleep(&t, NULL);   // the hold, if nothing stops it, is done by now
        s_stall = 3;
        CHECK(pthread_join(loop, NULL) == 0 && pthread_join(task, NULL) == 0);
        CHECK(s_held);
        CHECK(!s_cfg.sta.bssid_set);   // unpinned
        CHECK(s_cfg.sta.threshold.authmode == WIFI_AUTH_WPA3_PSK && s_cfg.sta.pmf_cfg.required);   // still held
        printf("PASS cfg_race\n");
    } else if (!strcmp(which, "broadcasts")) {
        // Whether the AP joined broadcasts its name: as the last scan naming no
        // network heard it; a probe naming the network is answered by a hidden
        // one too.
        int home = add_ap("home", 1, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        int hid = add_ap("hid", 2, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        s_aps[hid].hidden = true;
        CHECK(join("home", "longpassword") && on(home) && !wifi_mgr_joined_ap_broadcasts());   // no scan yet
        wifi_scan_entry_t seen[8];
        CHECK(wifi_mgr_scan(seen, 8, 0, "home") == 1 && !wifi_mgr_joined_ap_broadcasts());   // named: says nothing
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1 && wifi_mgr_joined_ap_broadcasts());
        CHECK(join("hid", "longpassword") && on(hid) && !wifi_mgr_joined_ap_broadcasts());
        // A visible lookalike of the hidden one, by its name: the AP joined still doesn't.
        int twin = add_ap("hid", 3, -80, WIFI_AUTH_OPEN, NULL);
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 2 && on(hid) && !wifi_mgr_joined_ap_broadcasts());
        (void)twin;
        // A scan that heard nothing leaves no access point broadcasting from
        // before (one that has since hidden its name may have the same BSSID).
        CHECK(join("home", "longpassword") && on(home));
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) >= 1 && wifi_mgr_joined_ap_broadcasts());
        for (int i = 0; i < s_nap; i++) s_aps[i].present = false;   // nothing answers now
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 0 && on(home) && !wifi_mgr_joined_ap_broadcasts());
        // An AP heard broadcasting another name, since renamed and hidden on
        // the same BSSID (no scan since): what it broadcast says nothing of
        // the name it hides now.
        int moved = add_ap("old", 4, -45, WIFI_AUTH_WPA2_PSK, "longpassword");
        for (int i = 0; i < s_nap; i++) s_aps[i].present = i == moved;
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1);
        s_aps[moved].ssid = "new";
        s_aps[moved].hidden = true;
        CHECK(join("new", "longpassword") && on(moved) && !wifi_mgr_joined_ap_broadcasts());
        printf("PASS broadcasts\n");
    } else if (!strcmp(which, "owe_shadow")) {
        // An OWE AP never hides an AP that asks for a password under the same
        // name, whichever is stronger or heard first, in a scan or across
        // scans: the network asks for a password.
        for (int hidden = 0; hidden < 2; hidden++) {
            s_nap = 0;
            int home = add_ap("home", 1, -70, WIFI_AUTH_WPA2_PSK, "longpassword");
            int twin = add_ap("home", 2, -40, WIFI_AUTH_OWE, NULL);
            s_aps[twin].hidden = hidden;
            CHECK(wifi_mgr_network_auth("home") == WIFI_KNOWN_AUTH_PSK);
            // The picker's scan heard only the OWE lookalike: listed secured
            // all the same (the setup's scan heard the secured AP before);
            // the setup's own scan hears both.
            s_aps[home].present = false;
            s_aps[twin].hidden = false;
            CHECK(wifi_mgr_scan_and_cache() == 1);
            CHECK(cached_auth("home") == WIFI_AUTH_WPA2_PSK);
            s_aps[home].present = true;
            s_aps[twin].hidden = hidden;
            CHECK(wifi_mgr_network_auth("home") == WIFI_KNOWN_AUTH_PSK);
            // A refresh that hears the secured AP now makes the cached network
            // ask for a password.
            CHECK(wifi_mgr_scan_and_merge_cache() == 1);
            CHECK(cached_auth("home") == WIFI_AUTH_WPA2_PSK);
            // And one that misses it again doesn't make it OWE.
            s_aps[home].present = false;
            s_aps[twin].hidden = false;
            CHECK(wifi_mgr_scan_and_merge_cache() == 1);
            CHECK(cached_auth("home") == WIFI_AUTH_WPA2_PSK);
        }
        // An open AP and an OWE one under one name: OWE, which an open join
        // can't make (OWE over open).
        s_nap = 0;
        add_ap("cafe", 1, -40, WIFI_AUTH_OPEN, NULL);
        add_ap("cafe", 2, -70, WIFI_AUTH_OWE, NULL);
        CHECK(wifi_mgr_network_auth("cafe") == WIFI_KNOWN_AUTH_OWE);
        // What a scan list shows as needing a password: not open, not OWE.
        CHECK(!wifi_mgr_authmode_asks_password(WIFI_AUTH_OPEN) && !wifi_mgr_authmode_asks_password(WIFI_AUTH_OWE));
        CHECK(wifi_mgr_authmode_asks_password(WIFI_AUTH_WPA2_PSK) && wifi_mgr_authmode_asks_password(WIFI_AUTH_WPA3_PSK)
              && wifi_mgr_authmode_asks_password(WIFI_AUTH_WPA2_ENTERPRISE));
        printf("PASS owe_shadow\n");
    } else if (!strcmp(which, "kind_mismatch")) {
        // A join whose password doesn't fit its kind, or of a kind nobody
        // knows, goes to no driver: no password never makes a secured network
        // an open one.
        add_ap("home", 1, -40, WIFI_AUTH_OPEN, NULL);   // an open lookalike of a secured network
        int calls = s_connect_calls;
        CHECK(!join_as("home", "", WIFI_KNOWN_AUTH_PSK));
        CHECK(!join_as("home", "", WIFI_KNOWN_AUTH_SAE));
        CHECK(!join_as("home", "", WIFI_KNOWN_AUTH_UNKNOWN));
        CHECK(!join_as("home", "", WIFI_KNOWN_AUTH_UNSUPPORTED));
        CHECK(!join_as("home", "longpassword", WIFI_KNOWN_AUTH_OPEN));
        CHECK(!join_as("home", "longpassword", WIFI_KNOWN_AUTH_OWE));
        CHECK(s_connect_calls == calls && s_joined < 0);
        CHECK(!strcmp(wifi_mgr_last_join_failure(), "unsupported_security"));
        CHECK(!wifi_mgr_joins(WIFI_KNOWN_AUTH_UNKNOWN) && !wifi_mgr_joins(WIFI_KNOWN_AUTH_UNSUPPORTED));
        CHECK(wifi_mgr_joins(WIFI_KNOWN_AUTH_OWE) && wifi_mgr_joins(WIFI_KNOWN_AUTH_SAE));   // this build has OWE
        printf("PASS kind_mismatch\n");
    } else if (!strcmp(which, "scan_through_disconnect")) {
        // Another task stops wifi_mgr's retries while a scan runs (a join of
        // the saved networks, as the boot scan runs): with nothing joined or
        // joining, the driver isn't told to disconnect, which would end the
        // scan having heard nothing.
        int home = add_ap("home", 1, -80, WIFI_AUTH_WPA2_PSK, "longpassword");
        add_ap("cafe", 2, -60, WIFI_AUTH_OPEN, NULL);
        wifi_scan_entry_t seen[8];
        s_during_scan = stop_retries;
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 2);
        CHECK(s_disconnect_calls == 0);
        // With a connection, the disconnect still ends it.
        CHECK(join("home", "longpassword") && on(home));
        wifi_mgr_disconnect();
        CHECK(s_disconnect_calls == 1 && s_joined < 0 && !wifi_mgr_is_connected());
        printf("PASS scan_through_disconnect\n");
    } else if (!strcmp(which, "scan_cut_short")) {
        // A scan cut short (stopped, or ended by someone else's disconnect or
        // connect) is no scan to go by: not "nothing here", and what the last
        // whole scan heard stands.
        int home = add_ap("home", 1, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        CHECK(join("home", "longpassword") && on(home));
        CHECK(wifi_mgr_scan_and_cache() == 1 && wifi_mgr_joined_ap_broadcasts());
        wifi_scan_entry_t seen[8];
        s_during_scan = stop_scan;
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == -1);
        CHECK(wifi_mgr_joined_ap_broadcasts());
        s_during_scan = stop_scan;
        CHECK(wifi_mgr_scan_and_merge_cache() == 0);
        CHECK(cached_auth("home") == WIFI_AUTH_WPA2_PSK);
        // Setup cancelling a background join ends its scan the same way.
        s_during_scan = cancel_join;
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == -1);
        CHECK(wifi_mgr_joined_ap_broadcasts());
        // And a whole scan after them counts as ever.
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1 && on(home));
        printf("PASS scan_cut_short\n");
    } else if (!strcmp(which, "reconnect_waits_for_scan")) {
        // The reconnect after a drop comes due while a scan runs: it waits
        // for the scan, which a connect would end.
        int home = add_ap("home", 1, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        add_ap("cafe", 2, -60, WIFI_AUTH_OPEN, NULL);
        CHECK(join("home", "longpassword") && on(home));
        s_aps[home].present = false;
        s_joined = -1;
        deliver_disconnect(WIFI_REASON_BEACON_TIMEOUT, s_aps[home].bssid);   // dropped: a reconnect scheduled
        CHECK(s_timer && !wifi_mgr_is_connected());
        int connects = s_connect_calls, changes = s_timer->changes;
        wifi_scan_entry_t seen[8];
        s_during_scan = fire_timer;
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1 && !strcmp(seen[0].ssid, "cafe"));
        CHECK(s_connect_calls == connects && s_timer->changes == changes + 1);   // put off, not dropped
        fire_timer();   // no scan now: it reconnects
        CHECK(s_connect_calls == connects + 1);
        printf("PASS reconnect_waits_for_scan\n");
    } else if (!strcmp(which, "reconnect_cancelled_during_scan")) {
        // The reconnect comes due while a scan runs, and Wi-Fi is turned off
        // (a nap, a forget) before its callback puts it off: it stays off,
        // the scan ends and nothing reconnects, ever.
        joined_then_dropped();
        int connects = s_connect_calls;
        wifi_scan_entry_t seen[8];
        s_as_timer_fires = wifi_off;
        s_during_scan = fire_timer;
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 2);
        CHECK(!timer_due());   // nothing waits on the scan any more
        CHECK(s_connect_calls == connects && s_joined < 0 && !wifi_mgr_is_connected());
        // Nor does a drop of anything joined before bring it back.
        deliver_disconnect(WIFI_REASON_BEACON_TIMEOUT, NULL);
        CHECK(!timer_due() && s_connect_calls == connects);
        // And a put-off one, turned off between its waits, the same.
        joined_then_dropped();
        connects = s_connect_calls;
        s_during_scan = fire_timer;
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 2 && s_timer->running);   // put off
        s_as_timer_fires = wifi_off;
        CHECK(timer_due() && !timer_due());
        CHECK(s_connect_calls == connects && !wifi_mgr_is_connected());
        printf("PASS reconnect_cancelled_during_scan\n");
    } else if (!strcmp(which, "reconnect_cancelled_as_due")) {
        // No scan: Wi-Fi turned off after the reconnect came due, before the
        // timer task ran it. Nothing reconnects.
        joined_then_dropped();
        int connects = s_connect_calls;
        s_as_timer_fires = wifi_off;
        CHECK(timer_due() && !timer_due());
        CHECK(s_connect_calls == connects && s_joined < 0 && !wifi_mgr_is_connected());
        printf("PASS reconnect_cancelled_as_due\n");
    } else if (!strcmp(which, "reconnect_mid_connect")) {
        // Wi-Fi turned off while the timer task's reconnect is under way
        // (another task): it ends that reconnect, and nothing comes back.
        joined_then_dropped();
        pthread_t other;
        s_connect_stall = 1;
        CHECK(pthread_create(&other, NULL, disconnect_mid_connect, NULL) == 0);
        CHECK(timer_due());
        CHECK(pthread_join(other, NULL) == 0);
        CHECK(s_joined < 0 && !wifi_mgr_is_connected());
        CHECK(!timer_due());
        printf("PASS reconnect_mid_connect\n");
    } else if (!strcmp(which, "reconnect_during_join")) {
        // A reconnect that came due before a join began runs while the join
        // has the radio (its stop came too late for it, or a scan's wait
        // started it again): it leaves the join alone.
        int home = joined_then_dropped();
        int connects = s_connect_calls;
        s_on_critical = late_reconnect;   // the join takes its cached AP under a critical section
        CHECK(join("cafe", "") && s_connect_calls == connects + 1 && s_joined != home);
        CHECK(!timer_due());
        // And one that came due during a scan and got put off, its stop
        // undone, the same, after the join too.
        joined_then_dropped();
        wifi_scan_entry_t seen[8];
        s_during_scan = fire_timer;
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 2 && s_timer->running);
        connects = s_connect_calls;
        CHECK(join("cafe", "") && s_connect_calls == connects + 1);
        s_timer->running = true;   // the stop lost behind the wait's restart
        CHECK(timer_due() && s_connect_calls == connects + 1 && wifi_mgr_is_connected());
        printf("PASS reconnect_during_join\n");
    } else if (!strcmp(which, "ble_awake")) {
        // The BLE controller is held awake while the radio scans or joins,
        // and let go after, whatever the outcome.
        int home = add_ap("home", 1, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        wifi_scan_entry_t seen[8];
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == 1);
        CHECK(s_awake_at_scan == 1 && s_awake_depth == 0);
        s_during_scan = stop_scan;
        CHECK(wifi_mgr_scan(seen, 8, 0, NULL) == -1);
        CHECK(s_awake_depth == 0);
        CHECK(join("home", "longpassword") && on(home));
        CHECK(s_awake_at_connect == 1 && s_awake_depth == 0);
        s_awake_at_connect = -1;
        CHECK(!join("gone", "longpassword"));
        CHECK(s_awake_at_connect == 1 && s_awake_depth == 0);
        CHECK(s_awake_holds == s_awake_releases && s_awake_holds == 4);
        printf("PASS ble_awake\n");
    } else if (!strcmp(which, "connected")) {
        // The network the connection in use is on, and since when.
        int home = add_ap("home", 1, -50, WIFI_AUTH_WPA2_PSK, "longpassword");
        CHECK(!wifi_mgr_connected_ssid((char[33]){0}, 33) && wifi_mgr_connected_at_us() == 0);
        s_now_us = 5000000;
        CHECK(join("home", "longpassword") && on(home));
        char ssid[33];
        CHECK(wifi_mgr_connected_ssid(ssid, sizeof(ssid)) && !strcmp(ssid, "home"));
        CHECK(wifi_mgr_connected_at_us() == 5000000);
        CHECK(!wifi_mgr_connected_ssid(ssid, 4));   // a buffer too small for the name
        wifi_mgr_disconnect();
        CHECK(!wifi_mgr_connected_ssid(ssid, sizeof(ssid)) && wifi_mgr_connected_at_us() == 0);
        printf("PASS connected\n");
    } else {
        return 2;
    }
    return 0;
}
