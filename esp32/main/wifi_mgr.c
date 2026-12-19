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

#include "wifi_mgr.h"
#include "wifi_known.h"
#include "network_proxy_tls.h"

#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>

#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "soc/soc_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/timers.h"

#include "ble_awake.h"
#include "link_events.h"

static const char *TAG = "link.wifi";

#define SSID_MAX 32   // bytes in an 802.11 network name

#define BIT_CONNECTED   BIT0
#define BIT_FAIL        BIT1
#define BIT_GOT_IP      BIT2
#define BIT_CANCEL      BIT3    // wifi_mgr_cancel_join()
#define BIT_SCAN_DONE   BIT4    // the scan wifi_mgr_scan_keeping() waits on ended (s_scan_status)

// How long a scan may take before it's stopped: every channel at 120 ms, under
// BLE coexistence too (a C5 with BLE advertising took 17 s for both bands),
// with room to spare; and how long the stop then has to say so.
#define SCAN_DONE_WAIT_MS  30000
#define SCAN_STOP_WAIT_MS  2000

#define MAX_CACHED_SCANS 25
// Access points broadcasting a name a scan remembers (s_named_bssids), and
// with it the size of what scans heard (HEARD_MAX).
#define SCAN_MAX_RECORDS 40
// Per-BSSID records a scan holds before collapsing them to one entry per
// SSID: the strongest, and the kept networks' however weak. Past it (a very
// crowded place) the weakest others' records count for nothing.
#define SCAN_READ_MAX 128
// Records a scan reads at most. The driver keeps each in its own memory, a few
// hundred at the most on any board; a count past this (a coprocessor's word
// for it) reads this many, and the rest go with the list. Keeps a scan's
// memory and time bounded whatever the count says.
#define SCAN_RECORDS_MAX 512

static EventGroupHandle_t s_events;
static SemaphoreHandle_t s_scan_mutex = NULL;
static SemaphoreHandle_t s_cache_mutex = NULL;
static esp_netif_t *s_sta_netif;
static bool s_inited = false;
static bool s_connecting = false;        // true during initial wifi_mgr_connect() call
// The network wifi_mgr_connect() is joining, for status screens.
static portMUX_TYPE s_join_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_join_ssid[33];
// Whether a drop is followed by a reconnect, as wifi_mgr_connect() and
// wifi_mgr_disconnect() last said: each starts a new generation
// (new_link_gen()). A join's address keeps the connection only for the
// generation the join began in, so one a disconnect has since withdrawn keeps
// nothing (keep_connected()).
static atomic_uint s_link_gen = ATOMIC_VAR_INIT(1);
static atomic_uint s_join_gen = ATOMIC_VAR_INIT(0);    // the last wifi_mgr_connect()'s
static atomic_uint s_kept_gen = ATOMIC_VAR_INIT(0);    // the one whose join got an address
static atomic_uint s_armed_gen = ATOMIC_VAR_INIT(0);   // the one the reconnect timer was armed in
// Held by the reconnect timer's callback for its whole decision, its connect
// included, and while a disconnect or connect starts a new generation: either
// comes after the reconnect it started (and ends it as any other), or makes it
// stale before it decides.
static SemaphoreHandle_t s_reconnect_mutex;
static atomic_bool s_connect_pending = ATOMIC_VAR_INIT(false);
// wifi_mgr_scan() has a scan running in the driver (wifi_mgr_cancel_join(),
// scan_done_handler(), and nothing of wifi_mgr's own may cut it short).
static atomic_bool s_scanning = ATOMIC_VAR_INIT(false);
// The status its WIFI_EVENT_SCAN_DONE gave: 0, it ran to its end; anything
// else, it was cut short (stopped, or ended by a disconnect or a connect).
static atomic_uint s_scan_status = ATOMIC_VAR_INIT(0);
// Not joined or joining: nothing for wifi_mgr_connect() to tear down first.
static atomic_bool s_sta_idle = ATOMIC_VAR_INIT(true);
static int s_retry = 0;
// The join wifi_mgr_connect() is making: the most telling reason the driver
// gave for a failed attempt (join_failure_t), and whether it is associated.
static atomic_int s_join_failure = ATOMIC_VAR_INIT(0);
static atomic_bool s_join_associated = ATOMIC_VAR_INIT(false);
// Why the last wifi_mgr_connect() failed (wifi_mgr_last_join_failure()).
static const char *s_last_join_failure = "";
static int s_reconnect_backoff_ms = 1000;  // grows on consecutive failures
// Connectivity history: record only IP-up/down transitions, not every retry.
static bool s_has_ip = false;
static int64_t s_ip_lost_us = 0;
static _Atomic int64_t s_got_ip_us;   // when the connection in use got its address (wifi_mgr_connected_at_us())
// The networks last connected to (got an address), each with its own count of
// connections and time connected, whichever networks were joined in between
// (wifi_mgr_link_stats()), and when Muse's API last answered over one of them
// (wifi_mgr_note_answer()). The least recently joined makes room.
#define LINK_NETS 4
typedef struct {
    char ssid[SSID_MAX + 1];
    uint32_t epoch;      // tells this count from an earlier one of the same name
    uint32_t count;
    int64_t closed_us;   // time connected over its connections that ended
    bool up;             // one is in use
    int64_t open_us;     // when it got its address
    int64_t answered_us; // the last answer over one of its connections; 0 none
    uint32_t used;       // when it was last joined, for the room
} link_net_t;
static portMUX_TYPE s_link_lock = portMUX_INITIALIZER_UNLOCKED;
static link_net_t s_link_nets[LINK_NETS];
// The network the station is associated with, as the driver's own
// association event names it (until it drops): what a connection that gets
// its address is counted under.
static char s_assoc_ssid[SSID_MAX + 1];
static int s_link_cur = -1;        // the entry of the connection in use, or the last one
static uint32_t s_link_seq;
static void (*s_link_up_hook)(void);   // wifi_mgr_on_link_up()
// The station config is read, changed and written back from the event loop
// (drop_rssi_floor(), unpin_bssid()) and from the tasks that join and hold a
// connection (wifi_mgr_connect(), wifi_mgr_require_wpa3()): one at a time, so
// none writes back a copy read before another's change.
static SemaphoreHandle_t s_sta_cfg_mutex;
#define MAX_INITIAL_RETRY        3
#define RECONNECT_BACKOFF_MIN_MS 1000
#define RECONNECT_BACKOFF_MAX_MS 60000

static wifi_scan_entry_t s_cache[MAX_CACHED_SCANS];
static int s_cache_count = 0;

// Best-BSSID cache: stores the strongest BSSID seen per SSID from the most
// recent scan, one for each kind of access point a join can take (open, OWE,
// or with a password: ap_kind). wifi_mgr_connect uses this to target a
// specific AP with WIFI_FAST_SCAN, skipping the ~10s all-channel re-scan the
// driver does when selecting by signal across all BSSIDs.
typedef struct {
    char ssid[33];
    uint8_t bssid[6];
    int8_t rssi;
    uint8_t channel;
    uint8_t authmode;   // the AP's, as heard: a join pins only an AP it can take
} bssid_cache_entry_t;

static bssid_cache_entry_t s_bssid_cache[MAX_CACHED_SCANS];
static int s_bssid_cache_count = 0;

// The kind of join that takes an AP of this auth mode, as wifi_mgr_connect()'s
// threshold lets it through: open, OWE, or with a password (WPA2-Personal or
// better, WPA3 included). Unknown for one no join here takes (WEP, WPA
// alone, enterprise).
static wifi_known_auth_t ap_kind(uint8_t authmode) {
    switch (authmode) {
        case WIFI_AUTH_OPEN:
            return WIFI_KNOWN_AUTH_OPEN;
        case WIFI_AUTH_OWE:
            return WIFI_KNOWN_AUTH_OWE;
        case WIFI_AUTH_WPA2_PSK:
        case WIFI_AUTH_WPA_WPA2_PSK:
        case WIFI_AUTH_WPA3_PSK:
        case WIFI_AUTH_WPA2_WPA3_PSK:
            return WIFI_KNOWN_AUTH_PSK;
        default:
            return WIFI_KNOWN_AUTH_UNKNOWN;
    }
}

// Whether a join of this kind can take an AP of this auth mode: a WPA3 join
// (SAE) only an AP that speaks WPA3, a WPA2-or-better join any with a
// password, and an open or OWE join only its own kind. An AP of another kind
// under the same name (an open lookalike of a secured network, a WPA2
// lookalike of a WPA3 one) is never pinned: the join would only stall on it.
static bool ap_fits_join(uint8_t authmode, wifi_known_auth_t auth) {
    if (auth == WIFI_KNOWN_AUTH_SAE) {
        return authmode == WIFI_AUTH_WPA3_PSK || authmode == WIFI_AUTH_WPA2_WPA3_PSK;
    }
    wifi_known_auth_t kind = ap_kind(authmode);
    return kind != WIFI_KNOWN_AUTH_UNKNOWN && kind == auth;
}

// How much an AP asks of a join, to sum a network's APs up in one auth mode:
// a password (or a kind no join here takes) over OWE over open, so an open or
// OWE lookalike never hides the AP that asks for a password. Among those
// asking for one, an AP that takes WPA2 over one that speaks WPA3 alone: the
// sum is WPA3 only when every AP heard asking for a password is (and a WPA3
// network is saved so, wifi_mgr_network_auth()).
static int auth_rank(uint8_t authmode) {
    return authmode == WIFI_AUTH_OPEN ? 0 : authmode == WIFI_AUTH_OWE ? 1
           : authmode == WIFI_AUTH_WPA3_PSK ? 2 : 3;
}

bool wifi_mgr_authmode_asks_password(uint8_t authmode) {
    return auth_rank(authmode) >= 2;
}

// The cached AP for ssid that a join of this kind can take, or -1. Called
// under s_bssid_lock.
static int cached_ap_locked(const char *ssid, wifi_known_auth_t auth) {
    for (int i = 0; i < s_bssid_cache_count; i++) {
        if (strcmp(s_bssid_cache[i].ssid, ssid) == 0
            && ap_fits_join(s_bssid_cache[i].authmode, auth)) {
            return i;
        }
    }
    return -1;
}

// Caches an AP as the one for its SSID and kind: it replaces the entry of
// that kind, and entries of the other kinds stay. An AP no join can take
// (WEP, WPA alone, enterprise) isn't cached. Called under s_bssid_lock.
// keep: one the device needs (a saved network's, the one it's on) takes the
// weakest entry's place when the cache is full, never one in *kept_now (the
// entries other kept ones took in the same scan; NULL: none), which it adds
// its own to.
static void cache_ap_locked(const char *ssid, const uint8_t bssid[6], int8_t rssi,
                            uint8_t channel, uint8_t authmode, bool keep, uint32_t *kept_now) {
    wifi_known_auth_t kind = ap_kind(authmode);
    if (kind == WIFI_KNOWN_AUTH_UNKNOWN) return;
    int k = cached_ap_locked(ssid, kind);
    if (k < 0 && s_bssid_cache_count < MAX_CACHED_SCANS) k = s_bssid_cache_count++;
    for (int j = 0; k < 0 && keep && j < s_bssid_cache_count; j++) {   // full: the weakest other goes
        if (kept_now && (*kept_now >> j & 1)) continue;
        int weakest = j;
        for (int m = j + 1; m < s_bssid_cache_count; m++) {
            if (!(kept_now && (*kept_now >> m & 1)) && s_bssid_cache[m].rssi < s_bssid_cache[weakest].rssi) weakest = m;
        }
        k = weakest;
    }
    if (k < 0) return;
    if (keep && kept_now) *kept_now |= 1u << k;
    bssid_cache_entry_t *e = &s_bssid_cache[k];
    strlcpy(e->ssid, ssid, sizeof(e->ssid));
    memcpy(e->bssid, bssid, sizeof(e->bssid));
    e->rssi = rssi;
    e->channel = channel;
    e->authmode = authmode;
}
// Guards s_bssid_cache: a scan and a connect (both holding s_scan_mutex)
// update and read it, and so do the event loop's GOT_IP (cache_connected_ap,
// which can't take s_scan_mutex: a connect holds it while it waits for that
// very event) and wifi_mgr_has_cached_ap. Held for copies only, never a log.
static portMUX_TYPE s_bssid_lock = portMUX_INITIALIZER_UNLOCKED;
// The access points the last scan that named no network heard broadcasting a
// name (a probe that names a network is answered by one hiding its name too),
// each with the name it broadcast (hashed): an AP since renamed and hidden on
// the same BSSID says nothing of its new name.
// wifi_mgr_joined_ap_broadcasts(). Under s_bssid_lock.
typedef struct {
    uint8_t bssid[6];
    uint32_t name;   // name_hash() of the SSID it broadcast
} named_ap_t;
static named_ap_t s_named_aps[SCAN_MAX_RECORDS];
static int s_named_count;

static uint32_t name_hash(const char *ssid, size_t max) {   // FNV-1a
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < max && ssid[i]; i++) h = (h ^ (uint8_t)ssid[i]) * 16777619u;
    return h;
}
// What scans heard of a network: one bit per kind of access point.
#define HEARD_OPEN    0x01
#define HEARD_OWE     0x02
#define HEARD_WPA3    0x04   // WPA3 alone
#define HEARD_WPA2    0x08   // takes WPA2 (WPA2/WPA3 too)
#define HEARD_OTHER   0x10   // a password no join here takes (WEP, WPA alone, enterprise)

static uint8_t heard_bit(uint8_t authmode) {
    switch (authmode) {
        case WIFI_AUTH_OPEN: return HEARD_OPEN;
        case WIFI_AUTH_OWE: return HEARD_OWE;
        case WIFI_AUTH_WPA3_PSK: return HEARD_WPA3;
        case WIFI_AUTH_WPA2_PSK:
        case WIFI_AUTH_WPA_WPA2_PSK:
        case WIFI_AUTH_WPA2_WPA3_PSK: return HEARD_WPA2;
        default: return HEARD_OTHER;
    }
}

// Every network a scan heard since boot, every kind of access point any scan
// heard for it (HEARD_*), only ever added to: what a picker's scan or a
// join's own scan saw (wifi_mgr_heard_network_auth()). When it's full, the
// one heard least recently goes (a scan notes the networks it lists and
// keeps last). Under s_bssid_lock.
#define HEARD_MAX (SCAN_MAX_RECORDS + 24)
static struct { char ssid[SSID_MAX + 1]; uint8_t kinds; uint32_t heard; } s_heard[HEARD_MAX];
static int s_heard_count;
static uint32_t s_heard_seq;

// The access point just joined goes into the cache too (the one actually
// associated with, replacing a scan's strongest for that SSID), so a rejoin
// after a drop goes straight to it (wifi_mgr_has_cached_ap).
static void cache_connected_ap(void) {
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK || !ap.ssid[0]) return;
    ap.ssid[sizeof(ap.ssid) - 1] = '\0';   // a C string for the copies below
    portENTER_CRITICAL(&s_bssid_lock);
    cache_ap_locked((const char *)ap.ssid, ap.bssid, ap.rssi, ap.primary, (uint8_t)ap.authmode, true, NULL);
    portEXIT_CRITICAL(&s_bssid_lock);
}

// A drop leaves the joined AP's cached signal at the last one heard, so a
// gadget that moved away from it probes for a nearer one next time
// (wifi_mgr_has_cached_ap's floor) instead of going straight back.
static void cache_disconnect_rssi(const wifi_event_sta_disconnected_t *ev) {
    if (!ev || ev->rssi >= 0) return;
    portENTER_CRITICAL(&s_bssid_lock);
    for (int i = 0; i < s_bssid_cache_count; i++) {
        if (memcmp(s_bssid_cache[i].bssid, ev->bssid, sizeof(ev->bssid)) == 0) {
            s_bssid_cache[i].rssi = ev->rssi;
        }
    }
    portEXIT_CRITICAL(&s_bssid_lock);
}

bool wifi_mgr_has_cached_ap(const char *ssid, wifi_known_auth_t auth, int min_rssi) {
    if (!ssid || !ssid[0]) return false;
    portENTER_CRITICAL(&s_bssid_lock);
    int k = cached_ap_locked(ssid, auth);
    bool found = k >= 0 && s_bssid_cache[k].rssi >= min_rssi;
    portEXIT_CRITICAL(&s_bssid_lock);
    return found;
}
static struct {
    char ssid[33];
    uint8_t channel;
} s_channel_hint;

static bool channel_hint_valid(uint8_t channel) {
    return (channel >= 1 && channel <= 13)
           || (channel >= 36 && channel <= 64 && channel % 4 == 0)
           || (channel >= 100 && channel <= 144 && channel % 4 == 0)
           || (channel >= 149 && channel <= 177 && (channel - 149) % 4 == 0);
}

static bool keep_connected(void) {
    return atomic_load(&s_kept_gen) == atomic_load(&s_link_gen);
}

// No reconnect from before this: a disconnect or connect is starting over.
static unsigned new_link_gen(void) {
    xSemaphoreTake(s_reconnect_mutex, portMAX_DELAY);
    unsigned gen = atomic_fetch_add(&s_link_gen, 1) + 1;
    xSemaphoreGive(s_reconnect_mutex);
    return gen;
}

static void reconnect_timer_cb(TimerHandle_t t) {
    // Held: a disconnect or connect is starting a new generation, which this
    // reconnect isn't of.
    if (xSemaphoreTake(s_reconnect_mutex, 0) != pdTRUE) return;
    if (atomic_load(&s_armed_gen) != atomic_load(&s_link_gen)
        || atomic_load_explicit(&s_connect_pending, memory_order_acquire)) {
        // Asked for before a disconnect or connect (the timer started again
        // by a wait below or a drop's schedule from before it), or a connect
        // has the radio: nothing to do.
    } else if (atomic_load(&s_scanning)) {
        // A connect ends a scan in progress (the driver cancels it): this one
        // waits for the scan instead, which takes seconds at most.
        xTimerChangePeriod(t, pdMS_TO_TICKS(500), 0);
    } else {
        ESP_LOGI(TAG, "reconnect attempt (post-association)");
        atomic_store(&s_sta_idle, false);
        esp_wifi_connect();
    }
    xSemaphoreGive(s_reconnect_mutex);
}

static TimerHandle_t s_reconnect_timer = NULL;

static void schedule_reconnect(unsigned gen) {
    atomic_store(&s_armed_gen, gen);
    if (!s_reconnect_timer) {
        s_reconnect_timer = xTimerCreate("wifi_rcn",
                                         pdMS_TO_TICKS(s_reconnect_backoff_ms),
                                         pdFALSE, NULL, reconnect_timer_cb);
    } else {
        xTimerChangePeriod(s_reconnect_timer,
                           pdMS_TO_TICKS(s_reconnect_backoff_ms), 0);
    }
    xTimerStart(s_reconnect_timer, 0);
    ESP_LOGI(TAG, "reconnect scheduled in %dms", s_reconnect_backoff_ms);

    // Exponential backoff, capped.
    s_reconnect_backoff_ms *= 2;
    if (s_reconnect_backoff_ms > RECONNECT_BACKOFF_MAX_MS) {
        s_reconnect_backoff_ms = RECONNECT_BACKOFF_MAX_MS;
    }
}

static void note_associated(const wifi_event_sta_connected_t *ev) {
    portENTER_CRITICAL(&s_link_lock);
    size_t n = ev && ev->ssid_len <= SSID_MAX ? ev->ssid_len : 0;
    if (ev) memcpy(s_assoc_ssid, ev->ssid, n);
    s_assoc_ssid[n] = '\0';
    portEXIT_CRITICAL(&s_link_lock);
}

// A connection got its address (a new one: not a renewal), or ended. Counted
// under the network its association named; an AP lookup only if none did.
static void note_link_up(void) {
    char ssid[SSID_MAX + 1];
    portENTER_CRITICAL(&s_link_lock);
    memcpy(ssid, s_assoc_ssid, sizeof(ssid));
    portEXIT_CRITICAL(&s_link_lock);
    wifi_ap_record_t ap;
    if (!ssid[0] && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        size_t n = strnlen((const char *)ap.ssid, SSID_MAX);
        memcpy(ssid, ap.ssid, n);
        ssid[n] = '\0';
    }
    portENTER_CRITICAL(&s_link_lock);
    // Read with the links it's measured against (here and in each reader): no
    // event comes between, so a connection's time only ever grows.
    int64_t now = esp_timer_get_time();
    if (s_link_cur >= 0 && s_link_nets[s_link_cur].up) {   // a drop the driver never told
        link_net_t *was = &s_link_nets[s_link_cur];
        was->closed_us += now - was->open_us;
        was->up = false;
    }
    int at = -1, room = 0;
    for (int i = 0; i < LINK_NETS && at < 0; i++) {
        if (s_link_nets[i].count && strcmp(s_link_nets[i].ssid, ssid) == 0) at = i;
        else if (s_link_nets[i].used < s_link_nets[room].used) room = i;
    }
    if (at < 0) {   // counted afresh, and told apart from an earlier count
        at = room;
        uint32_t epoch = s_link_nets[at].epoch + 1;
        memset(&s_link_nets[at], 0, sizeof(s_link_nets[at]));
        memcpy(s_link_nets[at].ssid, ssid, sizeof(s_link_nets[at].ssid));
        s_link_nets[at].epoch = epoch;
    }
    link_net_t *net = &s_link_nets[at];
    net->count++;
    net->up = true;
    net->open_us = now;
    net->used = ++s_link_seq;
    s_link_cur = at;
    portEXIT_CRITICAL(&s_link_lock);
    void (*hook)(void) = s_link_up_hook;
    if (hook) hook();
}

static void note_link_down(void) {
    portENTER_CRITICAL(&s_link_lock);
    int64_t now = esp_timer_get_time();
    if (s_link_cur >= 0 && s_link_nets[s_link_cur].up) {
        link_net_t *net = &s_link_nets[s_link_cur];
        net->closed_us += now - net->open_us;
        net->up = false;
    }
    portEXIT_CRITICAL(&s_link_lock);
}

static void sta_cfg_lock(void) {
    if (s_sta_cfg_mutex) xSemaphoreTake(s_sta_cfg_mutex, portMAX_DELAY);
}

static void sta_cfg_unlock(void) {
    if (s_sta_cfg_mutex) xSemaphoreGive(s_sta_cfg_mutex);
}

#if CONFIG_MUSE_ENABLED
// A saved channel only says where the last AP was: on a mesh, the node found
// there can be a room too far, and a join to it limps along at -80 dBm. The
// fast scan skips APs weaker than this and goes on to the other channels.
#define FAST_SCAN_MIN_RSSI (-75)

// With no AP above the floor, take the strongest there is.
static bool drop_rssi_floor(uint8_t reason) {
    if (reason != WIFI_REASON_NO_AP_FOUND
        && reason != WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD) {
        return false;
    }
    wifi_config_t wc;
    sta_cfg_lock();
    if (esp_wifi_get_config(WIFI_IF_STA, &wc) != ESP_OK
        || wc.sta.threshold.rssi != FAST_SCAN_MIN_RSSI) {
        sta_cfg_unlock();
        return false;
    }
    wc.sta.threshold.rssi = 0;
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    bool set = esp_wifi_set_config(WIFI_IF_STA, &wc) == ESP_OK;
    sta_cfg_unlock();
    if (!set) return false;
    ESP_LOGI(TAG, "no AP above %d dBm; joining the strongest",
             FAST_SCAN_MIN_RSSI);
    return true;
}
#else
static bool drop_rssi_floor(uint8_t reason) {
    (void)reason;
    return false;
}
#endif

// wifi_mgr_connect() pins the strongest BSSID from the last scan, and
// reconnects after an association reuse that config. Once that AP is gone
// (a mesh node unplugged, a new router), look for the network on every
// channel instead of retrying the vanished BSSID forever.
static bool unpin_bssid(uint8_t reason) {
    if (reason != WIFI_REASON_NO_AP_FOUND
        && reason != WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY
        && reason != WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD
        && reason != WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD) {
        return false;
    }
    wifi_config_t wc;
    sta_cfg_lock();
    if (esp_wifi_get_config(WIFI_IF_STA, &wc) != ESP_OK || !wc.sta.bssid_set) {
        sta_cfg_unlock();
        return false;
    }
    wc.sta.bssid_set = false;
    memset(wc.sta.bssid, 0, sizeof(wc.sta.bssid));
    wc.sta.channel = 0;
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    bool set = esp_wifi_set_config(WIFI_IF_STA, &wc) == ESP_OK;
    sta_cfg_unlock();
    if (!set) return false;
    ESP_LOGI(TAG, "pinned AP not found; scanning every channel for the network");
    return true;
}

// What a failed attempt's disconnect reason tells the person setting the
// device up, the more telling the higher: over a join's retries the highest
// stays (a wrong password can also end one attempt as "not found").
typedef enum {
    JOIN_FAILURE_UNKNOWN = 0,     // no attempt has ended: nothing heard back
    JOIN_FAILURE_UNEXPLAINED,     // one ended for a reason that says none of the below
    JOIN_FAILURE_NOT_FOUND,
    JOIN_FAILURE_UNSUPPORTED_SECURITY,
    JOIN_FAILURE_WRONG_PASSWORD,
} join_failure_t;

static join_failure_t join_failure_of(uint8_t reason) {
    switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return JOIN_FAILURE_NOT_FOUND;
    // The network is there, but not with security this join can use: a
    // password for an open network or none for a secured one, or a mode the
    // chip doesn't speak.
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return JOIN_FAILURE_UNSUPPORTED_SECURITY;
    // How the driver reports a wrong password (WPA2: the handshake times
    // out; WPA3: authentication fails). A very weak signal can end the same
    // way.
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return JOIN_FAILURE_WRONG_PASSWORD;
    default:
        return JOIN_FAILURE_UNEXPLAINED;
    }
}

// The failed join's reason for setup's wifi_failed status (wifi_mgr.h).
// waited_out: the join ran out of time rather than giving up.
static const char *join_failure_name(bool waited_out) {
    switch ((join_failure_t)atomic_load(&s_join_failure)) {
    case JOIN_FAILURE_NOT_FOUND: return "not_found";
    case JOIN_FAILURE_UNSUPPORTED_SECURITY: return "unsupported_security";
    case JOIN_FAILURE_WRONG_PASSWORD: return "wrong_password";
    default: break;
    }
    if (!waited_out) return "";
    if (atomic_load(&s_join_associated)) return "no_ip";
    return atomic_load(&s_join_failure) == JOIN_FAILURE_UNKNOWN ? "timeout" : "";
}

static void event_handler(void *arg, esp_event_base_t base,
                          int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        // Don't auto-connect — wait for explicit wifi_mgr_connect() call.
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        note_associated((const wifi_event_sta_connected_t *)data);
        if (s_connecting) {
            // Joined: the network is there and took the password, whatever an
            // earlier attempt's reason said.
            atomic_store(&s_join_failure, (int)JOIN_FAILURE_UNKNOWN);
            atomic_store(&s_join_associated, true);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *ev =
            (const wifi_event_sta_disconnected_t *)data;
        ESP_LOGW(TAG, "station disconnected reason=%u rssi=%d",
                 ev ? ev->reason : 0, ev ? ev->rssi : 0);

        if (s_has_ip) {
            s_has_ip = false;
            note_link_down();
            s_ip_lost_us = esp_timer_get_time();
            link_events_record(LINK_EVENT_WIFI_DOWN, "esp-idf reason=%u rssi=%d",
                               ev ? ev->reason : 0u, ev ? ev->rssi : 0);
            cache_disconnect_rssi(ev);
        }

        xEventGroupClearBits(s_events, BIT_CONNECTED | BIT_GOT_IP);
        atomic_store(&s_sta_idle, true);
        const wifi_event_sta_disconnected_t *event =
            (const wifi_event_sta_disconnected_t *)data;
        ESP_LOGW(TAG, "disconnected reason=%u", event ? event->reason : 0u);

        bool floor_dropped = event && drop_rssi_floor(event->reason);
        if (s_connecting) {
            atomic_store(&s_join_associated, false);
            // Not when the firmware's own RSSI floor ended a fast scan: that
            // says nothing about the network, and a full scan follows.
            int failure = event && !floor_dropped ? (int)join_failure_of(event->reason) : 0;
            if (failure > atomic_load(&s_join_failure)) atomic_store(&s_join_failure, failure);
            // Initial connect: retry up to MAX_INITIAL_RETRY, then fail.
            // Dropping the RSSI floor starts a fresh scan, not a retry.
            if (floor_dropped) {
                atomic_store(&s_sta_idle, false);
                esp_wifi_connect();
            } else if (s_retry < MAX_INITIAL_RETRY) {
                s_retry++;
                ESP_LOGI(TAG, "retry connect (%d/%d)", s_retry, MAX_INITIAL_RETRY);
                atomic_store(&s_sta_idle, false);
                esp_wifi_connect();
            } else {
                xEventGroupSetBits(s_events, BIT_FAIL);
            }
        } else if (keep_connected()) {
            // Post-association drop. Reconnect forever with exponential backoff.
            ESP_LOGW(TAG, "wifi disconnected post-association, scheduling reconnect");
            if (event) unpin_bssid(event->reason);
            schedule_reconnect(atomic_load(&s_kept_gen));
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "got IP " IPSTR, IP2STR(&ev->ip_info.ip));
        cache_connected_ap();
        atomic_store(&s_got_ip_us, esp_timer_get_time());
        if (!s_has_ip) {
            s_has_ip = true;
            note_link_up();
            if (s_ip_lost_us) {
                link_events_record(LINK_EVENT_WIFI_UP, "got IP after %llus without Wi-Fi",
                                   (unsigned long long)((esp_timer_get_time() - s_ip_lost_us) / 1000000));
            } else {
                link_events_record(LINK_EVENT_WIFI_UP, "got IP");
            }
        }
        s_retry = 0;
        atomic_store(&s_kept_gen, atomic_load(&s_join_gen));
        s_reconnect_backoff_ms = RECONNECT_BACKOFF_MIN_MS;  // reset on success
        xEventGroupSetBits(s_events, BIT_CONNECTED | BIT_GOT_IP);
    }
}

// The driver's word that a scan ended. ESP-IDF posts it only for a scan that
// doesn't block, which is why wifi_mgr's scans don't: a blocked scan returns
// ESP_OK whether it ran to its end or was cut short. Only the scan
// wifi_mgr_scan_keeping() is waiting on counts.
static void scan_done_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg; (void)base; (void)id;
    if (!atomic_load(&s_scanning)) return;
    const wifi_event_sta_scan_done_t *ev = (const wifi_event_sta_scan_done_t *)data;
    atomic_store(&s_scan_status, ev ? (unsigned)ev->status : 1u);
    xEventGroupSetBits(s_events, BIT_SCAN_DONE);
}

void wifi_mgr_init(void) {
    if (s_inited) return;
    s_events = xEventGroupCreate();
    s_scan_mutex = xSemaphoreCreateMutex();
    s_cache_mutex = xSemaphoreCreateMutex();
    s_reconnect_mutex = xSemaphoreCreateMutex();
    s_sta_cfg_mutex = xSemaphoreCreateMutex();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta_netif = esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, WIFI_EVENT_SCAN_DONE, &scan_done_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, NULL));

    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    wifi_country_t country = {
        .cc = "US", .schan = 1, .nchan = 13,
        .policy = WIFI_COUNTRY_POLICY_MANUAL,
    };
    ESP_ERROR_CHECK(esp_wifi_set_country(&country));
    ESP_ERROR_CHECK(esp_wifi_start());
#if SOC_WIFI_SUPPORT_5G
    ESP_ERROR_CHECK(esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO));
#endif
#ifdef CONFIG_HOMEHUB_WIFI_MIN_MODEM
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
#else
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
#endif
    s_inited = true;

    uint8_t mac[6] = {0};
    if (esp_wifi_get_mac(WIFI_IF_STA, mac) == ESP_OK) {
        ESP_LOGI(TAG, "WIFI STA MAC: %02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        ESP_LOGW(TAG, "esp_wifi_get_mac failed");
    }
}

// Whether this build joins OWE networks (ESP-IDF's OWE station support).
#if CONFIG_ESP_WIFI_ENABLE_WPA3_OWE_STA
#define OWE_JOINS 1
#else
#define OWE_JOINS 0
#endif

bool wifi_mgr_joins(wifi_known_auth_t auth) {
    return auth == WIFI_KNOWN_AUTH_OPEN || auth == WIFI_KNOWN_AUTH_PSK || auth == WIFI_KNOWN_AUTH_SAE
           || (auth == WIFI_KNOWN_AUTH_OWE && OWE_JOINS);
}

bool wifi_mgr_connect(const char *ssid, const char *password, wifi_known_auth_t auth, int timeout_ms) {
    if (!s_inited) wifi_mgr_init();
    // A join this kind of network can't make (a secured one with no
    // password, an open one with one, a kind nobody knows) goes to no driver:
    // a missing password never joins whatever open access point has the name.
    if (!wifi_known_auth_fits(auth, password) || !wifi_mgr_joins(auth)) {
        s_last_join_failure = "unsupported_security";
        ESP_LOGW(TAG, "not joining %s: its kind of network and password don't go together, or this build can't join it",
                 ssid ? ssid : "");
        return false;
    }

    TickType_t started = xTaskGetTickCount();
    TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);
    bool connected = false;
    bool waited_out = false;
    bool cancelled = false;   // by wifi_mgr_cancel_join(): no failure to report

    // Connect owns the radio. If an optional refresh scan is active, abort it
    // and wait for the scan task to release the shared operation mutex.
    s_connecting = false;
    atomic_store(&s_join_gen, new_link_gen());
    if (s_reconnect_timer) xTimerStop(s_reconnect_timer, 0);
    atomic_store_explicit(&s_connect_pending, true, memory_order_release);
    bool scan_cancelled = false;
    while (xSemaphoreTake(s_scan_mutex, 0) != pdTRUE) {
        esp_err_t stop_err = esp_wifi_scan_stop();
        if (stop_err == ESP_OK && !scan_cancelled) {
            ESP_LOGI(TAG, "cancelled background scan for wifi connect");
            scan_cancelled = true;
        }
        if (xTaskGetTickCount() - started >= timeout_ticks) {
            s_last_join_failure = "";
            ESP_LOGW(TAG, "wifi connect timed out waiting for radio");
            atomic_store_explicit(&s_connect_pending, false,
                                  memory_order_release);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    // The radio is the join's now: the BLE controller stays out of modem
    // sleep until it's done (ble_awake.h).
    ble_awake_hold();

    wifi_config_t wc = {0};
    // The driver reads these arrays without a terminator, so a 32-byte SSID
    // (the 802.11 maximum, which wifi_known and the scan picker accept) or a
    // 64-char PSK fills the whole field. wc is zeroed, so shorter values stay
    // NUL-padded.
    memcpy(wc.sta.ssid, ssid, strnlen(ssid, sizeof(wc.sta.ssid)));
    if (auth == WIFI_KNOWN_AUTH_PSK || auth == WIFI_KNOWN_AUTH_SAE) {
        memcpy(wc.sta.password, password,
               strnlen(password, sizeof(wc.sta.password)));
    }
    // The weakest access point the join takes. With a password, WPA2 or
    // better, so an open (or WEP or WPA) access point under the network's
    // name never gets the device. ESP-IDF picks WPA2 itself only for a
    // password of 8 or more characters, and only while this is left unset.
    // An OWE network takes OWE alone (its open access points aren't it), and
    // a WPA3 one WPA3 alone, with management frames protected, as WPA3
    // requires (a WPA2 lookalike would hand out a handshake to guess the
    // password from).
    wc.sta.threshold.authmode = auth == WIFI_KNOWN_AUTH_OPEN ? WIFI_AUTH_OPEN
                                : auth == WIFI_KNOWN_AUTH_OWE ? WIFI_AUTH_OWE
                                : auth == WIFI_KNOWN_AUTH_SAE ? WIFI_AUTH_WPA3_PSK
                                : WIFI_AUTH_WPA2_PSK;
#if OWE_JOINS
    wc.sta.owe_enabled = auth == WIFI_KNOWN_AUTH_OWE;
#endif
    wc.sta.pmf_cfg.capable = true;   // OWE needs it
    wc.sta.pmf_cfg.required = auth == WIFI_KNOWN_AUTH_SAE;
#if CONFIG_MUSE_ENABLED
    // Beacons between wakes in max modem sleep (Muse asleep on battery):
    // about 1 s at the usual 102.4 ms interval, a third of the wakes of the
    // default 3. Min modem sleep (awake between turns) wakes every DTIM.
    wc.sta.listen_interval = 10;
#endif

    // If we have a cached BSSID for this SSID from a recent scan, target it
    // directly with WIFI_FAST_SCAN. This skips the ~10s all-channel re-scan
    // the driver does with WIFI_ALL_CHANNEL_SCAN + WIFI_CONNECT_AP_BY_SIGNAL.
    // Fall back to the full scan when no cache is available (e.g. reconnect
    // after the AP changed channels).
    bool have_bssid = false;
    int cached_rssi = 0;
    portENTER_CRITICAL(&s_bssid_lock);
    int cached = cached_ap_locked(ssid, auth);
    if (cached >= 0) {
        memcpy(wc.sta.bssid, s_bssid_cache[cached].bssid, 6);
        wc.sta.bssid_set = true;
        wc.sta.channel = s_bssid_cache[cached].channel;
        cached_rssi = s_bssid_cache[cached].rssi;
        have_bssid = true;
    }
    portEXIT_CRITICAL(&s_bssid_lock);
    if (have_bssid) {
        ESP_LOGI(TAG, "using cached BSSID %02x:%02x:%02x:%02x:%02x:%02x ch%d (rssi %d)",
                 wc.sta.bssid[0], wc.sta.bssid[1], wc.sta.bssid[2],
                 wc.sta.bssid[3], wc.sta.bssid[4], wc.sta.bssid[5],
                 wc.sta.channel, cached_rssi);
    }

    bool have_channel_hint = !have_bssid && s_channel_hint.channel != 0
                             && strcmp(s_channel_hint.ssid, ssid) == 0;
    if (have_channel_hint) {
        wc.sta.channel = s_channel_hint.channel;
#if CONFIG_MUSE_ENABLED
        wc.sta.threshold.rssi = FAST_SCAN_MIN_RSSI;
#endif
        ESP_LOGI(TAG, "starting fast scan on saved channel %u",
                 wc.sta.channel);
    }

    if (have_bssid || have_channel_hint) {
        wc.sta.scan_method = WIFI_FAST_SCAN;
    } else {
        // No cached BSSID — full scan to find the best AP.
        wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    }

    // Let a join in progress (or a connection) wind down first; with none,
    // that would only cost half a second of every rejoin.
    if (!atomic_load(&s_sta_idle)) {
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    network_proxy_config_t proxy;
    wifi_known_join_proxy(ssid, auth, &proxy);
    network_proxy_set_active(&proxy);
    network_proxy_wipe(&proxy, sizeof(proxy));

    s_retry = 0;
    atomic_store(&s_join_failure, (int)JOIN_FAILURE_UNKNOWN);
    atomic_store(&s_join_associated, false);
    s_connecting = true;
    portENTER_CRITICAL(&s_join_lock);
    strlcpy(s_join_ssid, ssid, sizeof(s_join_ssid));
    portEXIT_CRITICAL(&s_join_lock);
    s_reconnect_backoff_ms = RECONNECT_BACKOFF_MIN_MS;
    xEventGroupClearBits(s_events, BIT_CONNECTED | BIT_FAIL | BIT_GOT_IP | BIT_CANCEL);

    // esp_wifi_set_config returns ESP_ERR_WIFI_STATE while the STA is still
    // tearing down a prior association; poll briefly instead of failing the
    // connect (which would surface as a misleading wifi_failed).
    esp_err_t err = ESP_OK;
    for (int i = 0; i < 30; i++) {  // ~1.5s budget @ 50ms
        sta_cfg_lock();
        err = esp_wifi_set_config(WIFI_IF_STA, &wc);
        sta_cfg_unlock();
        if (err != ESP_ERR_WIFI_STATE) break;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi set_config failed: %s", esp_err_to_name(err));
        goto done;
    }
    atomic_store(&s_sta_idle, false);
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi connect start failed: %s", esp_err_to_name(err));
        goto done;
    }

    TickType_t elapsed = xTaskGetTickCount() - started;
    TickType_t remaining = elapsed < timeout_ticks
                           ? timeout_ticks - elapsed : 0;
    EventBits_t bits = xEventGroupWaitBits(
        s_events, BIT_GOT_IP | BIT_FAIL | BIT_CANCEL,
        pdFALSE, pdFALSE, remaining);
    connected = (bits & BIT_GOT_IP) != 0;
    waited_out = (bits & (BIT_GOT_IP | BIT_FAIL)) == 0;
    if (!connected && (bits & BIT_CANCEL)) {
        // Cancelled: stop the driver's attempt too, so its late disconnect
        // isn't counted against whatever joins next. Not a retry of this one.
        s_connecting = false;
        esp_wifi_disconnect();
        cancelled = true;
    }
    // A cancelled attempt says nothing about the cached BSSID: keep it.
    if (!connected && have_bssid && !cancelled) {
        // Cached BSSID didn't work — invalidate so next attempt does a full
        // scan (AP may have changed channel or gone away).
        portENTER_CRITICAL(&s_bssid_lock);
        s_bssid_cache_count = 0;
        portEXIT_CRITICAL(&s_bssid_lock);
    }

done:
    s_connecting = false;          // initial-attempt window is over
    s_last_join_failure = connected || cancelled ? "" : join_failure_name(waited_out);
    if (!connected && *s_last_join_failure) {
        ESP_LOGW(TAG, "join failed: %s", s_last_join_failure);
    }
    portENTER_CRITICAL(&s_join_lock);
    s_join_ssid[0] = '\0';
    portEXIT_CRITICAL(&s_join_lock);
    atomic_store_explicit(&s_connect_pending, false,
                          memory_order_release);
    ble_awake_release();
    xSemaphoreGive(s_scan_mutex);
    return connected;
}

bool wifi_mgr_seed_channel_hint(const char *ssid, uint8_t channel) {
    if (!ssid || !channel_hint_valid(channel)) return false;
    size_t ssid_len = strnlen(ssid, sizeof(s_channel_hint.ssid));
    if (ssid_len == 0 || ssid_len >= sizeof(s_channel_hint.ssid)) return false;

    memset(&s_channel_hint, 0, sizeof(s_channel_hint));
    memcpy(s_channel_hint.ssid, ssid, ssid_len);
    s_channel_hint.channel = channel;
    return true;
}

bool wifi_mgr_get_connected_channel(uint8_t *channel) {
    if (!s_inited || !channel || !wifi_mgr_is_connected()) return false;

    wifi_ap_record_t ap = {0};
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK || ap.primary == 0) {
        return false;
    }
    *channel = ap.primary;
    return true;
}

void wifi_mgr_cancel_join(void) {
    if (!s_inited) return;
    // Unconditionally: a connect clears the bit as it starts, so one set
    // early is only lost, and the caller asks again.
    xEventGroupSetBits(s_events, BIT_CANCEL);
    if (atomic_load(&s_scanning)) esp_wifi_scan_stop();
}

void wifi_mgr_disconnect(void) {
    if (!s_inited) return;
    new_link_gen();      // no reconnect: one the timer has yet to decide is stale, one it made ends below
    if (s_reconnect_timer) xTimerStop(s_reconnect_timer, 0);
    // The driver's disconnect also cancels a scan in progress: only when
    // there's an association or an attempt to end. With neither (a retry
    // only scheduled, now stopped), it would just cut a scan short, which
    // then heard nothing (join_saved_networks() stops the retries this way
    // while the boot scan runs).
    if (!atomic_load(&s_sta_idle)) esp_wifi_disconnect();
    xEventGroupClearBits(s_events, BIT_CONNECTED | BIT_GOT_IP);
}

const char *wifi_mgr_last_join_failure(void) {
    return s_last_join_failure;
}

bool wifi_mgr_joining(char *ssid, size_t cap) {
    portENTER_CRITICAL(&s_join_lock);
    bool joining = s_join_ssid[0] != '\0';
    if (joining && ssid && cap) strlcpy(ssid, s_join_ssid, cap);
    portEXIT_CRITICAL(&s_join_lock);
    return joining;
}

bool wifi_mgr_is_connected(void) {
    if (!s_inited) return false;
    return (xEventGroupGetBits(s_events) & BIT_GOT_IP) != 0;
}

bool wifi_mgr_connected_ssid(char *ssid, size_t cap) {
    wifi_ap_record_t ap;
    if (!ssid || !cap || !wifi_mgr_is_connected() || esp_wifi_sta_get_ap_info(&ap) != ESP_OK || !ap.ssid[0]) {
        return false;
    }
    size_t n = strnlen((const char *)ap.ssid, sizeof(ap.ssid));
    if (n >= cap) return false;
    memcpy(ssid, ap.ssid, n);
    ssid[n] = '\0';
    return true;
}

int64_t wifi_mgr_connected_at_us(void) {
    return wifi_mgr_is_connected() ? atomic_load(&s_got_ip_us) : 0;
}

bool wifi_mgr_link_stats(const char *ssid, uint32_t *links, int64_t *connected_us, uint32_t *epoch) {
    *links = 0;
    *connected_us = 0;
    *epoch = 0;
    if (!ssid || !*ssid) return false;
    bool counted = false;
    portENTER_CRITICAL(&s_link_lock);
    int64_t now = esp_timer_get_time();   // with the links (note_link_up())
    for (int i = 0; i < LINK_NETS && !counted; i++) {
        const link_net_t *net = &s_link_nets[i];
        if (!net->count || strcmp(ssid, net->ssid) != 0) continue;
        counted = true;
        *epoch = net->epoch;
        *links = net->count;
        *connected_us = net->closed_us + (net->up ? now - net->open_us : 0);
    }
    portEXIT_CRITICAL(&s_link_lock);
    return counted;
}

void wifi_mgr_note_answer(void) {
    portENTER_CRITICAL(&s_link_lock);
    int64_t now = esp_timer_get_time();
    if (s_link_cur >= 0 && s_link_nets[s_link_cur].up) s_link_nets[s_link_cur].answered_us = now;
    portEXIT_CRITICAL(&s_link_lock);
}

int64_t wifi_mgr_link_answered_us(const char *ssid) {
    int64_t at = 0;
    if (!ssid || !*ssid) return 0;
    portENTER_CRITICAL(&s_link_lock);
    for (int i = 0; i < LINK_NETS; i++) {
        const link_net_t *net = &s_link_nets[i];
        if (net->count && strcmp(ssid, net->ssid) == 0) at = net->answered_us;
    }
    portEXIT_CRITICAL(&s_link_lock);
    return at;
}

void wifi_mgr_on_link_up(void (*hook)(void)) {
    s_link_up_hook = hook;
}

bool wifi_mgr_connected_wpa3_only(void) {
    wifi_ap_record_t ap;
    return wifi_mgr_is_connected() && esp_wifi_sta_get_ap_info(&ap) == ESP_OK
           && ap.authmode == WIFI_AUTH_WPA3_PSK;
}

bool wifi_mgr_require_wpa3(void) {
    wifi_config_t wc;
    if (!s_inited) return false;
    sta_cfg_lock();
    bool held = esp_wifi_get_config(WIFI_IF_STA, &wc) == ESP_OK;
    if (held) {
        wc.sta.threshold.authmode = WIFI_AUTH_WPA3_PSK;
        wc.sta.pmf_cfg.capable = true;
        wc.sta.pmf_cfg.required = true;
        held = esp_wifi_set_config(WIFI_IF_STA, &wc) == ESP_OK;
    }
    sta_cfg_unlock();
    if (!held) ESP_LOGW(TAG, "couldn't hold the connection in use to WPA3");
    return held;
}

bool wifi_mgr_joined_ap_broadcasts(void) {
    wifi_ap_record_t ap;
    if (!wifi_mgr_is_connected() || esp_wifi_sta_get_ap_info(&ap) != ESP_OK || !ap.ssid[0]) return false;
    uint32_t name = name_hash((const char *)ap.ssid, SSID_MAX);
    bool named = false;
    portENTER_CRITICAL(&s_bssid_lock);
    for (int i = 0; i < s_named_count && !named; i++) {
        named = memcmp(s_named_aps[i].bssid, ap.bssid, sizeof(ap.bssid)) == 0 && s_named_aps[i].name == name;
    }
    portEXIT_CRITICAL(&s_bssid_lock);
    return named;
}

esp_netif_t *wifi_mgr_get_netif(void) {
    return s_sta_netif;
}

// What a scan heard of a network (HEARD_* kinds), into what scans have heard
// (s_heard).
static void note_heard(const char *ssid, uint8_t kinds) {
    portENTER_CRITICAL(&s_bssid_lock);
    int at = -1, oldest = 0;
    for (int i = 0; i < s_heard_count && at < 0; i++) {
        if (strcmp(s_heard[i].ssid, ssid) == 0) at = i;
        if (s_heard[i].heard < s_heard[oldest].heard) oldest = i;
    }
    if (at < 0) {
        at = s_heard_count < HEARD_MAX ? s_heard_count++ : oldest;
        strlcpy(s_heard[at].ssid, ssid, sizeof(s_heard[at].ssid));
        s_heard[at].kinds = 0;
    }
    s_heard[at].kinds |= kinds;
    s_heard[at].heard = ++s_heard_seq;
    portEXIT_CRITICAL(&s_bssid_lock);
}

// One access point a scan heard, the strongest of its kind for an SSID.
typedef struct {
    bool set;
    uint8_t bssid[6];
    int8_t rssi;
    uint8_t channel;
    uint8_t authmode;
} scan_ap_t;

// One network a scan heard: its summary, whether the caller keeps it whatever
// the cap, and its strongest access point of each kind (ap_kind()).
typedef struct {
    wifi_scan_entry_t e;
    bool keep;
    scan_ap_t ap[WIFI_KNOWN_AUTH_PSK + 1];
} scan_slot_t;

static int slot_by_strength(const void *a, const void *b) {
    return ((const scan_slot_t *)b)->e.rssi - ((const scan_slot_t *)a)->e.rssi;
}

// One access-point record a scan heard, as much as this needs of it.
typedef struct {
    char ssid[33];
    uint8_t bssid[6];
    int8_t rssi;
    uint8_t channel;
    uint8_t authmode;
    int8_t kept;   // which of the caller's kept networks it's of, or -1
} scan_rec_t;

static int rec_by_strength(const void *a, const void *b) {
    return ((const scan_rec_t *)b)->rssi - ((const scan_rec_t *)a)->rssi;
}

// What a scan heard of each network it read a record of, held or not, listed
// or past max_entries: every kind of access point (HEARD_*). One entry per
// network, as many as the scan has records.
typedef struct {
    char ssid[33];
    uint8_t kinds;
} scan_heard_t;

// The auth mode a listed network's entry takes from kinds heard (the
// strongest: secured over OWE over open), for heard_into_cache().
static uint8_t heard_authmode(uint8_t kinds) {
    return kinds & HEARD_WPA2 ? WIFI_AUTH_WPA2_PSK : kinds & HEARD_OTHER ? WIFI_AUTH_WEP
           : kinds & HEARD_WPA3 ? WIFI_AUTH_WPA3_PSK : kinds & HEARD_OWE ? WIFI_AUTH_OWE : WIFI_AUTH_OPEN;
}

// What a scan naming no network heard of the networks already in the cached
// scan list, the scan's own list's cap or not: into their entries as the scan
// completes, before what scans heard makes room for others (a refresh's merge
// sees only the networks the scan lists). Every kind heard; secured stays
// secured, and one heard asking for a password now does.
static void heard_into_cache(const scan_heard_t *heard, int n_heard) {
    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    for (int j = 0; j < s_cache_count; j++) {
        for (int i = 0; i < n_heard; i++) {
            if (strcmp(heard[i].ssid, s_cache[j].ssid) != 0) continue;
            s_cache[j].kinds |= heard[i].kinds;
            uint8_t mode = heard_authmode(heard[i].kinds);
            if (auth_rank(mode) > auth_rank(s_cache[j].auth_mode)) s_cache[j].auth_mode = mode;
        }
    }
    xSemaphoreGive(s_cache_mutex);
}

static void scan_heard_add(scan_heard_t *h, int *n, const char *ssid, uint8_t bit) {
    for (int i = 0; i < *n; i++) {
        if (strcmp(h[i].ssid, ssid) == 0) {
            h[i].kinds |= bit;
            return;
        }
    }
    strlcpy(h[*n].ssid, ssid, sizeof(h[*n].ssid));
    h[*n].kinds = bit;
    (*n)++;
}

static uint8_t scan_heard_kinds(const scan_heard_t *h, int n, const char *ssid) {
    for (int i = 0; i < n; i++) {
        if (strcmp(h[i].ssid, ssid) == 0) return h[i].kinds;
    }
    return 0;
}

// A network's auth mode summed up (auth_rank()) from every kind of access
// point the scan heard for it, its held records' sum (held) as far as it
// goes: a password over OWE over open, and WPA3 alone only where nothing else
// asking for one was heard.
static uint8_t summed_auth(uint8_t held, uint8_t kinds) {
    if (auth_rank(held) > 2) return held;
    if (kinds & (HEARD_WPA2 | HEARD_OTHER)) return (kinds & HEARD_WPA3) ? WIFI_AUTH_WPA2_WPA3_PSK : WIFI_AUTH_WPA2_PSK;
    if (kinds & HEARD_WPA3) return WIFI_AUTH_WPA3_PSK;
    return held == WIFI_AUTH_OPEN && (kinds & HEARD_OWE) ? WIFI_AUTH_OWE : held;
}

static int kept_index(const char *ssid, const char *const *keep, int n_keep) {
    for (int i = 0; i < n_keep && i < INT8_MAX; i++) {
        if (keep[i] && strcmp(keep[i], ssid) == 0) return i;
    }
    return -1;
}

int wifi_mgr_scan(wifi_scan_entry_t *out, int max_entries, uint8_t channel,
                  const char *target_ssid) {
    return wifi_mgr_scan_keeping(out, max_entries, channel, target_ssid, NULL, 0);
}

int wifi_mgr_scan_keeping(wifi_scan_entry_t *out, int max_entries, uint8_t channel,
                          const char *target_ssid, const char *const *keep, int n_keep) {
    if (!s_inited || !out || max_entries <= 0) return 0;
    // A name longer than 802.11 allows names no network, and goes to no driver.
    if (target_ssid && strnlen(target_ssid, SSID_MAX + 1) > SSID_MAX) return 0;

    // The driver refuses to scan while a join is winding down
    // (wifi_mgr_disconnect() during a reconnect attempt); give it a moment.
    for (int i = 0; i < 20 && !atomic_load(&s_sta_idle)
                    && !wifi_mgr_is_connected(); i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    if (xSemaphoreTake(s_scan_mutex, 0) != pdTRUE) {
        ESP_LOGI(TAG, "scan already in progress, skipping");
        return -1;
    }
    if (atomic_load_explicit(&s_connect_pending, memory_order_acquire)) {
        ESP_LOGI(TAG, "wifi connect pending, skipping scan");
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }

    // A probe that names the network is answered by one that hides it too.
    wifi_scan_config_t sc = {
        .ssid = (uint8_t *)target_ssid,
        .channel = channel,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active = { .min = 0, .max = 0 },
    };
    const char *which = target_ssid ? ", one network" : "";
    if (channel) {
        ESP_LOGI(TAG, "starting wifi scan (ch=%u%s)...", channel, which);
    } else {
        wifi_country_t cc;
        esp_wifi_get_country(&cc);
        ESP_LOGI(TAG, "starting wifi scan (country=%s ch=%d-%d%s)...",
                 cc.cc, cc.schan, cc.schan + cc.nchan - 1, which);
    }
    // The scan doesn't block: its end, and whether it ran to it, come with its
    // SCAN_DONE (scan_done_handler()). ESP-IDF's blocked scan returns ESP_OK
    // whether it ran to its end or was cancelled (by a stop, or a disconnect
    // or connect from any task), so it couldn't tell which.
    xEventGroupClearBits(s_events, BIT_SCAN_DONE);
    atomic_store(&s_scan_status, 0u);
    ble_awake_hold();
    int64_t started_us = esp_timer_get_time();
    atomic_store(&s_scanning, true);
    esp_err_t err = esp_wifi_scan_start(&sc, false);
    bool ended = false;
    if (err == ESP_OK) {
        ended = (xEventGroupWaitBits(s_events, BIT_SCAN_DONE, pdTRUE, pdFALSE,
                                     pdMS_TO_TICKS(SCAN_DONE_WAIT_MS)) & BIT_SCAN_DONE) != 0;
        if (!ended) {
            ESP_LOGW(TAG, "scan still running after %d s: stopping it", SCAN_DONE_WAIT_MS / 1000);
            esp_wifi_scan_stop();
            xEventGroupWaitBits(s_events, BIT_SCAN_DONE, pdTRUE, pdFALSE, pdMS_TO_TICKS(SCAN_STOP_WAIT_MS));
        }
    }
    atomic_store(&s_scanning, false);
    ble_awake_release();
    unsigned status = ended ? atomic_load(&s_scan_status) : 1u;
    int took_ms = (int)((esp_timer_get_time() - started_us) / 1000);
    if (atomic_load_explicit(&s_connect_pending, memory_order_acquire)) {
        ESP_LOGI(TAG, "scan cancelled for pending wifi connect");
        esp_wifi_clear_ap_list();
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan_start failed: %s", esp_err_to_name(err));
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }
    if (status != 0) {
        // Stopped (wifi_mgr_cancel_join(), or the wait above), or ended by a
        // disconnect or connect from elsewhere: the networks it didn't get to
        // aren't gone, so nothing from it is used, as with a read that fails.
        ESP_LOGW(TAG, "scan cut short after %d ms (status %u): no scan to go by", took_ms, status);
        esp_wifi_clear_ap_list();
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }

    uint16_t total = 0;
    if (esp_wifi_scan_get_ap_num(&total) != ESP_OK) {
        esp_wifi_clear_ap_list();
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }
    ESP_LOGI(TAG, "scan complete, %d APs found in %d ms", total, took_ms);
    if (total == 0) {
        // The access points broadcasting a name are this scan's alone, none
        // if it heard none: a scan naming no network is the only one that
        // tells.
        if (!target_ssid) {
            portENTER_CRITICAL(&s_bssid_lock);
            s_named_count = 0;
            portEXIT_CRITICAL(&s_bssid_lock);
        }
        xSemaphoreGive(s_scan_mutex);
        return 0;
    }
    // Every record, one at a time (esp_wifi_scan_get_ap_record(): no cap,
    // in no particular order). What each says of its network goes into heard,
    // whether the record is held or not. Records are held SCAN_READ_MAX in
    // all: each kept network's (the caller's saved ones) first, at least one
    // of each however weak (its strongest), then the strongest others; then
    // strongest first, as one sorted batch read would give them, so what
    // follows never depends on the order they came in. A read that fails
    // partway is no scan to go by: nothing from it is used.
    int want = total < SCAN_RECORDS_MAX ? total : SCAN_RECORDS_MAX;
    if (want < total) ESP_LOGW(TAG, "scan: %d records; reading the first %d", (int)total, want);
    int cap = want < SCAN_READ_MAX ? want : SCAN_READ_MAX;
    int slot_cap = max_entries < want ? max_entries : want;
    scan_rec_t *recs = calloc((size_t)cap, sizeof(*recs));
    scan_slot_t *slots = calloc((size_t)slot_cap, sizeof(*slots));
    scan_heard_t *heard = calloc((size_t)want, sizeof(*heard));
    int n_heard = 0;
    int *held_of = n_keep > 0 ? calloc((size_t)n_keep, sizeof(int)) : NULL;
    if (!recs || !slots || !heard || (n_keep > 0 && !held_of)) {
        free(recs);
        free(slots);
        free(heard);
        free(held_of);
        esp_wifi_clear_ap_list();
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }
    int held = 0, records = 0;
    wifi_ap_record_t rec;
    while (records < want && esp_wifi_scan_get_ap_record(&rec) == ESP_OK) {
        records++;
        rec.ssid[sizeof(rec.ssid) - 1] = '\0';
        const char *ssid = (const char *)rec.ssid;
        if (ssid[0] == '\0') continue;   // hidden: no name to go by
        int kept = kept_index(ssid, keep, n_keep);
        scan_heard_add(heard, &n_heard, ssid, heard_bit((uint8_t)rec.authmode));
        int at = held < cap ? held++ : -1;
        if (at < 0) {
            // Full: the weakest other goes, for a stronger or a kept one. With
            // none but kept ones, a kept one's record takes the place of the
            // weakest of its own network's or of one with more than one held:
            // a network's first whatever its strength, else a stronger one.
            int other = -1, mine = -1;
            for (int j = 0; j < cap; j++) {
                int k = recs[j].kept;
                if (k < 0) {
                    if (other < 0 || recs[j].rssi < recs[other].rssi) other = j;
                } else if ((k == kept || held_of[k] > 1) && (mine < 0 || recs[j].rssi < recs[mine].rssi)) {
                    mine = j;
                }
            }
            if (other >= 0 && (kept >= 0 || rec.rssi > recs[other].rssi)) {
                at = other;
            } else if (other < 0 && kept >= 0 && mine >= 0 && (held_of[kept] == 0 || rec.rssi > recs[mine].rssi)) {
                at = mine;
                held_of[recs[mine].kept]--;
            } else {
                continue;
            }
        }
        strlcpy(recs[at].ssid, ssid, sizeof(recs[at].ssid));
        memcpy(recs[at].bssid, rec.bssid, sizeof(recs[at].bssid));
        recs[at].rssi = rec.rssi;
        recs[at].channel = rec.primary;
        recs[at].authmode = (uint8_t)rec.authmode;
        recs[at].kept = (int8_t)kept;
        if (kept >= 0) held_of[kept]++;
    }
    free(held_of);
    esp_wifi_clear_ap_list();   // anything a failed read left behind
    if (records < want) {   // what scans heard before stands, the broadcasting list too
        ESP_LOGW(TAG, "scan: read %d of %d records; not used", records, want);
        free(recs);
        free(slots);
        free(heard);
        xSemaphoreGive(s_scan_mutex);
        return -1;
    }
    qsort(recs, (size_t)held, sizeof(*recs), rec_by_strength);

    // The access points broadcasting a name (a scan naming no network is the
    // only one that tells): the kept networks', then the strongest others,
    // SCAN_MAX_RECORDS in all.
    if (!target_ssid) {
        portENTER_CRITICAL(&s_bssid_lock);
        s_named_count = 0;
        for (int pass = 0; pass < 2; pass++) {
            for (int i = 0; i < held && s_named_count < SCAN_MAX_RECORDS; i++) {
                if ((recs[i].kept >= 0) != (pass == 0) || !recs[i].ssid[0]) continue;   // a hidden one broadcasts no name
                named_ap_t *ap = &s_named_aps[s_named_count++];
                memcpy(ap->bssid, recs[i].bssid, 6);
                ap->name = name_hash(recs[i].ssid, SSID_MAX);
            }
        }
        portEXIT_CRITICAL(&s_bssid_lock);
    }

    // One entry per SSID: a dual-band or mesh network shows up once per
    // radio. Strongest first, the first record of an SSID is its strongest,
    // and so is the first of each kind (for the BSSID cache). Past
    // max_entries a kept network takes the weakest other's place; the rest
    // go. Its auth mode sums up every record heard for it (summed_auth()).
    int n = 0;
    for (int i = 0; i < held; i++) {
        const scan_rec_t *r = &recs[i];
        int found = -1;
        for (int j = 0; j < n && found < 0; j++) {
            if (strcmp(slots[j].e.ssid, r->ssid) == 0) found = j;
        }
        if (found < 0) {
            if (n < slot_cap) {
                found = n++;
            } else if (r->kept >= 0) {
                for (int j = n - 1; j >= 0 && found < 0; j--) {
                    if (!slots[j].keep) found = j;
                }
                if (found < 0) continue;
            } else {
                continue;
            }
            memset(&slots[found], 0, sizeof(slots[found]));
            strlcpy(slots[found].e.ssid, r->ssid, sizeof(slots[found].e.ssid));
            slots[found].e.rssi = r->rssi;
            slots[found].e.auth_mode = r->authmode;
            slots[found].keep = r->kept >= 0;
        } else if (auth_rank(r->authmode) > auth_rank(slots[found].e.auth_mode)) {
            slots[found].e.auth_mode = r->authmode;
        }
        wifi_known_auth_t kind = ap_kind(r->authmode);
        if (kind == WIFI_KNOWN_AUTH_UNKNOWN || slots[found].ap[kind].set) continue;
        scan_ap_t *ap = &slots[found].ap[kind];
        ap->set = true;
        memcpy(ap->bssid, r->bssid, sizeof(ap->bssid));
        ap->rssi = r->rssi;
        ap->channel = r->channel;
        ap->authmode = r->authmode;
    }
    free(recs);
    for (int i = 0; i < n; i++) {
        slots[i].e.kinds = scan_heard_kinds(heard, n_heard, slots[i].e.ssid);
        slots[i].e.auth_mode = summed_auth(slots[i].e.auth_mode, slots[i].e.kinds);
    }

    // Strongest first, as the pickers show them; into the BSSID cache the
    // kept networks' access points go first (taking the weakest others'
    // places when it's full, never another kept one's), then the rest.
    // Entries missed by a BLE coexistence refresh are retained, so Connect
    // can still use the boot-scan target.
    qsort(slots, (size_t)n, sizeof(*slots), slot_by_strength);
    uint32_t kept_now = 0;   // cache entries a kept network took in this scan
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < n; i++) {
            if (slots[i].keep != (pass == 0)) continue;
            for (int k = 0; k <= WIFI_KNOWN_AUTH_PSK; k++) {
                const scan_ap_t *ap = &slots[i].ap[k];
                if (!ap->set) continue;
                portENTER_CRITICAL(&s_bssid_lock);
                cache_ap_locked(slots[i].e.ssid, ap->bssid, ap->rssi, ap->channel, ap->authmode,
                                slots[i].keep, &kept_now);
                portEXIT_CRITICAL(&s_bssid_lock);
            }
        }
    }
    for (int i = 0; i < n; i++) out[i] = slots[i].e;
    free(slots);

    // What it heard, into what scans have heard: every network, with what
    // was heard of it before (taken first, so no entry this scan makes room
    // for loses it), the listed ones and then the kept ones last, as what
    // scans heard keeps those most recently heard.
    for (int i = 0; i < n_heard; i++) {
        portENTER_CRITICAL(&s_bssid_lock);
        for (int j = 0; j < s_heard_count; j++) {
            if (strcmp(s_heard[j].ssid, heard[i].ssid) == 0) heard[i].kinds |= s_heard[j].kinds;
        }
        portEXIT_CRITICAL(&s_bssid_lock);
    }
    // The networks it lists carry what scans heard of them before too: a list
    // that takes one in for the first time (a refresh's merge) never has less
    // of it than what scans heard, which may make room for others later.
    for (int j = 0; j < n; j++) {
        for (int i = 0; i < n_heard; i++) {
            if (strcmp(out[j].ssid, heard[i].ssid) != 0) continue;
            out[j].kinds |= heard[i].kinds;
            uint8_t mode = heard_authmode(out[j].kinds);   // secured stays secured (heard_into_cache())
            if (auth_rank(mode) > auth_rank(out[j].auth_mode)) out[j].auth_mode = mode;
        }
    }
    if (!target_ssid) heard_into_cache(heard, n_heard);
    // And what the cached scan list holds of them (heard before, maybe long
    // since gone from what scans heard): a row never says less than the list.
    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    for (int j = 0; j < n; j++) {
        for (int c = 0; c < s_cache_count; c++) {
            if (strcmp(out[j].ssid, s_cache[c].ssid) != 0) continue;
            out[j].kinds |= s_cache[c].kinds;
            if (auth_rank(s_cache[c].auth_mode) > auth_rank(out[j].auth_mode)) out[j].auth_mode = s_cache[c].auth_mode;
        }
    }
    xSemaphoreGive(s_cache_mutex);
    for (int pass = 0; pass < 3; pass++) {
        for (int i = 0; i < n_heard; i++) {
            bool listed = false;
            for (int j = 0; j < n && !listed; j++) listed = strcmp(out[j].ssid, heard[i].ssid) == 0;
            int last = kept_index(heard[i].ssid, keep, n_keep) >= 0 ? 2 : listed ? 1 : 0;
            if (last == pass) note_heard(heard[i].ssid, heard[i].kinds);
        }
    }
    free(heard);
    xSemaphoreGive(s_scan_mutex);

    ESP_LOGI(TAG, "scan: %d records -> %d unique SSIDs", records, n);
    return n;
}

int wifi_mgr_scan_and_cache(void) {
    wifi_scan_entry_t fresh[MAX_CACHED_SCANS];
    int n = wifi_mgr_scan(fresh, MAX_CACHED_SCANS, 0, NULL);
    if (n <= 0) return 0;

    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    memcpy(s_cache, fresh, sizeof(*fresh) * n);
    s_cache_count = n;
    xSemaphoreGive(s_cache_mutex);
    ESP_LOGI(TAG, "cached %d networks", n);
    return n;
}

bool wifi_mgr_cached_scan_has(const char *ssid) {
    if (!ssid || !ssid[0] || !s_cache_mutex) return false;
    bool found = false;
    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    for (int i = 0; i < s_cache_count && !found; i++) {
        found = strcmp(s_cache[i].ssid, ssid) == 0;
    }
    xSemaphoreGive(s_cache_mutex);
    return found;
}

// The cached scan's auth mode for ssid (WIFI_AUTH_OPEN only if every access
// point heard with that name is open), or -1 if it isn't in the cache.
static int cached_scan_auth(const char *ssid) {
    int auth = -1;
    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    for (int i = 0; i < s_cache_count && auth < 0; i++) {
        if (strcmp(s_cache[i].ssid, ssid) == 0) auth = s_cache[i].auth_mode;
    }
    xSemaphoreGive(s_cache_mutex);
    return auth;
}

// Every kind of access point the cached scan list heard for ssid (HEARD_*),
// its sum's kind too; 0 if it isn't in the list.
static uint8_t cached_scan_kinds(const char *ssid) {
    uint8_t kinds = 0;
    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    for (int i = 0; i < s_cache_count; i++) {
        if (strcmp(s_cache[i].ssid, ssid) == 0) kinds |= s_cache[i].kinds | heard_bit(s_cache[i].auth_mode);
    }
    xSemaphoreGive(s_cache_mutex);
    return kinds;
}

// A scan for ssid alone (which a network hiding its name answers too): its
// auth mode as in cached_scan_auth, or -1 if none answered or no scan could
// run.
static int scan_auth(const char *ssid) {
    wifi_scan_entry_t seen[4];
    for (int tries = 0; tries < 8; tries++) {
        int n = wifi_mgr_scan(seen, sizeof(seen) / sizeof(seen[0]), 0, ssid);
        if (n < 0) {   // another scan or a connect has the radio
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }
        for (int i = 0; i < n; i++) {
            if (strcmp(seen[i].ssid, ssid) == 0) return seen[i].auth_mode;
        }
        return -1;
    }
    return -1;
}

// What two scans' auth modes for a network say together (-1: not heard): a
// password asked for in either wins, as a scan under BLE coexistence can miss
// the secured access points; then OWE over open.
// The kind a network summed up in this auth mode is saved as: WPA3 alone
// (SAE) where only WPA3 was heard, else the kind of join that takes it.
static wifi_known_auth_t heard_as(int authmode) {
    if (authmode == WIFI_AUTH_WPA3_PSK) return WIFI_KNOWN_AUTH_SAE;
    wifi_known_auth_t kind = ap_kind((uint8_t)authmode);
    return kind == WIFI_KNOWN_AUTH_UNKNOWN ? WIFI_KNOWN_AUTH_UNSUPPORTED : kind;
}

static wifi_known_auth_t heard_kind(int a, int b) {
    if (a < 0 && b < 0) return WIFI_KNOWN_AUTH_UNKNOWN;
    wifi_known_auth_t ka = a >= 0 ? heard_as(a) : WIFI_KNOWN_AUTH_OPEN;
    wifi_known_auth_t kb = b >= 0 ? heard_as(b) : WIFI_KNOWN_AUTH_OPEN;
    bool no_password_a = ka == WIFI_KNOWN_AUTH_OPEN || ka == WIFI_KNOWN_AUTH_OWE;
    bool no_password_b = kb == WIFI_KNOWN_AUTH_OPEN || kb == WIFI_KNOWN_AUTH_OWE;
    if (!no_password_a) return ka;
    if (!no_password_b) return kb;
    return ka == WIFI_KNOWN_AUTH_OWE || kb == WIFI_KNOWN_AUTH_OWE ? WIFI_KNOWN_AUTH_OWE : WIFI_KNOWN_AUTH_OPEN;
}

wifi_known_auth_t wifi_mgr_network_auth(const char *ssid) {
    if (!ssid || !*ssid || strnlen(ssid, SSID_MAX + 1) > SSID_MAX) return WIFI_KNOWN_AUTH_UNKNOWN;   // no such network
    if (!s_cache_mutex) return WIFI_KNOWN_AUTH_UNKNOWN;
    int cached = cached_scan_auth(ssid);
    // What the picker's scan showed asking for a password (or a kind no join
    // here takes) needs no scan to say so.
    wifi_known_auth_t picked = heard_kind(cached, -1);
    if (cached >= 0 && picked != WIFI_KNOWN_AUTH_OPEN && picked != WIFI_KNOWN_AUTH_OWE) return picked;
    return heard_kind(scan_auth(ssid), cached);
}

wifi_known_auth_t wifi_mgr_heard_network_auth(const char *ssid, bool with_password) {
    if (!ssid || !*ssid) return WIFI_KNOWN_AUTH_UNKNOWN;
    uint8_t kinds = 0;
    portENTER_CRITICAL(&s_bssid_lock);
    for (int i = 0; i < s_heard_count; i++) {
        if (strcmp(s_heard[i].ssid, ssid) == 0) kinds = s_heard[i].kinds;
    }
    portEXIT_CRITICAL(&s_bssid_lock);
    // With the cached scan list's word for it, every kind it heard: a hearing
    // after it went from here (more networks heard since), of only some of
    // its access points, never takes from what the list says.
    kinds |= cached_scan_kinds(ssid);
    if (!kinds) return WIFI_KNOWN_AUTH_UNKNOWN;
    uint8_t password = kinds & (HEARD_WPA3 | HEARD_WPA2 | HEARD_OTHER);
    if (with_password ? !password : (kinds & (HEARD_OPEN | HEARD_OWE)) != 0) {
        return kinds & HEARD_OWE ? WIFI_KNOWN_AUTH_OWE : WIFI_KNOWN_AUTH_OPEN;
    }
    if (kinds & HEARD_WPA2) return WIFI_KNOWN_AUTH_PSK;
    if (kinds & HEARD_OTHER) return WIFI_KNOWN_AUTH_UNSUPPORTED;
    return WIFI_KNOWN_AUTH_SAE;
}

int wifi_mgr_get_cached_scan(wifi_scan_entry_t *out, int max_entries) {
    if (!out || max_entries <= 0) return 0;
    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    int n = s_cache_count > max_entries ? max_entries : s_cache_count;
    memcpy(out, s_cache, sizeof(*out) * n);
    xSemaphoreGive(s_cache_mutex);
    return n;
}

// Scan and merge into the cache. Existing entries with the same SSID are
// updated to the better RSSI (less negative); new SSIDs are appended.
// We don't drop cached entries that aren't in the fresh scan — under BLE
// coexistence the receiver can miss APs that were detected during the
// clean boot scan, and we don't want to forget them.
// Returns the new total cache count, or 0 when no fresh scan completed.
int wifi_mgr_scan_and_merge_cache(void) {
    wifi_scan_entry_t fresh[MAX_CACHED_SCANS];
    int n = wifi_mgr_scan(fresh, MAX_CACHED_SCANS, 0, NULL);
    if (n <= 0) return 0;

    xSemaphoreTake(s_cache_mutex, portMAX_DELAY);
    for (int i = 0; i < n; i++) {
        bool merged = false;
        for (int j = 0; j < s_cache_count; j++) {
            if (strcmp(fresh[i].ssid, s_cache[j].ssid) == 0) {
                if (fresh[i].rssi > s_cache[j].rssi) s_cache[j].rssi = fresh[i].rssi;
                // Secured stays secured: a scan that missed the network's
                // secured access points (BLE coexistence) and heard only an
                // open or OWE one under its name doesn't make it look open
                // (wifi_mgr_network_auth); one that hears them now does.
                if (auth_rank(fresh[i].auth_mode) > auth_rank(s_cache[j].auth_mode)) {
                    s_cache[j].auth_mode = fresh[i].auth_mode;
                }
                s_cache[j].kinds |= fresh[i].kinds;   // and every kind either heard
                merged = true;
                break;
            }
        }
        if (!merged && s_cache_count < MAX_CACHED_SCANS) {
            s_cache[s_cache_count++] = fresh[i];
        }
    }
    int total = s_cache_count;
    xSemaphoreGive(s_cache_mutex);
    ESP_LOGI(TAG, "merged scan: %d fresh, %d cached total", n, total);
    return total;
}
