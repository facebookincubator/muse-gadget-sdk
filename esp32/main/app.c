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

#include "muse_restart.h"
#include "muse_bootguard.h"
#include "app.h"
#include "stack_monitor.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdatomic.h>
#include <sys/time.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "cJSON.h"

#include "esp_heap_caps.h"
#if CONFIG_MUSE_WATCHER_CAMERA || CONFIG_MUSE_P4_CSI_CAMERA || CONFIG_MUSE_MOSAICO_CAMERA
#include "freertos/idf_additions.h"
#endif
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_efuse.h"

#include "lwip/ip4_addr.h"

#include "identity.h"
#if CONFIG_GADGET_SDK_TOKEN_CONSOLE
#include "sdk_token_console.h"
#endif
#if CONFIG_MUSE_WASM_APPS
#include "muse_apps.h"
#endif
#include "token_fp.h"
#include "config_store.h"
#include "wifi_mgr.h"
#include "wifi_known.h"
#include "network_proxy_tls.h"
#include "customer_product_info.h"
#include "ble_coex.h"
#if CONFIG_HOMEHUB_BLE_COMMANDS
#include "ble_commands.h"
#endif
#include "ble_server.h"
#include "resetup_gap.h"
#include "helper_task.h"
#include "factory_test.h"
#include "vm_api.h"
#include "vm_connect.h"
#include "noise_control.h"
#include "muse_server_hosts.h"
#include "image_fetch.h"
#if CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C
#include "boards/olighker-esp32-aio-01-epd420-4c-muse/tf_card.h"
#endif
#include "noise_tunnel.h"
#include "led_status.h"
#include "session_image.h"
#include "mg_face.h"
#include "button.h"
#include "tunnel_netif.h"
#include "tunnel_relay.h"
#include "net_discovery.h"
#include "ota.h"
#include "link_pairing.h"
#include "bug_report.h"
#include "diagnostic_log.h"
#include "error_report.h"
#if CONFIG_HOMEHUB_VOICE
#include "voice.h"
#endif
#if CONFIG_HOMEHUB_SENSECAP_SENSORS
#include "sensecap_sensors.h"
#endif
#if CONFIG_HOMEHUB_RETERMINAL_SHT4X
#include "reterminal_sht4x.h"
#endif
#if CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_UC8179 || \
    CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_SPECTRA6 || \
    CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_IT8951
#include "reterminal_battery.h"
#endif
#if CONFIG_HOMEHUB_WAVESHARE_154G_SHTC3
#include "waveshare_154g_shtc3.h"
#endif
#if CONFIG_MUSE_WATCHER_CAMERA
#include "boards/watcher_camera.h"
#define camera_capture_base64 watcher_camera_capture
#elif CONFIG_MUSE_P4_CSI_CAMERA
#include "boards/p4_csi_camera.h"
#define camera_capture_base64 p4_csi_camera_capture
#elif CONFIG_MUSE_MOSAICO_CAMERA
#include "boards/mosaico_camera.h"
#define camera_capture_base64 mosaico_camera_capture
#endif
#if CONFIG_MUSE_ENABLED
#include "muse_glue.h"
#include "muse_input.h"
#include "muse_wakeword_glue.h"
#include "muse_settings.h"
#include "muse_passcode.h"
// Muse joins Wi-Fi from its own settings, before or without pairing.
#define WIFI_WITHOUT_PAIRING 1
#else
#define WIFI_WITHOUT_PAIRING 0
#endif
#if CONFIG_MUSE_GADGET_BLE_AUDIO
#include "mg_glue.h"
#include "mg_token_proof.h"
#endif
#if CONFIG_MUSE_GADGET_BLE_STANDALONE || CONFIG_MUSE_GADGET_BLE_AUDIO
#include "mg_ble.h"   // mg_ble_proof_clear_done in every BLE audio build, with or without the boot guard
#endif

#if CONFIG_HOMEHUB_BLE_PERSISTENT
#include "ble_basic.h"
#endif

// A Muse Gadgets build: Link setup's commit stores the token proof's key with the setup marker (commit_setup).
#if CONFIG_MUSE_GADGET_BLE_AUDIO
#define GADGET_PROOF 1
#else
#define GADGET_PROOF 0
#endif

static const char *TAG = "link.app";
static const char *HEARTBEAT_TAG = "link.heartbeat";

#define WIFI_CONNECT_TIMEOUT_MS 60000
#define WIFI_CHANNEL_KEY        "wifi_channel"
#define WIFI_CHANNEL_VALUE_BYTES 4
#define WIFI_JOIN_TRIES         3       // saved networks tried per join
#define WIFI_JOIN_TRY_MIN_MS    8000    // each one's share of the timeout, at least
#define WIFI_JOIN_SCAN_MAX      40      // as many networks as a scan reports
#define WIFI_QUICK_MIN_RSSI     (-75)   // near enough to join without a full scan
#define WIFI_REJOIN_MS          12000   // straight to the cached access point, then the probe
#define MAX_SCAN_RESULTS        25
#define TOKEN_BUF_BYTES         2048
#define VM_AUTH_REFRESH_RETRY_INTERVAL_US (60LL * 1000000LL)
#define VM_AUTH_REFRESH_MAX_INTERVAL_US   (30LL * 60LL * 1000000LL)

// Slow proactive refresh, on top of the reactive one. Guards against the
// access token's real lifetime being shorter than the stated 365 days.
// Uptime-based (see the Kconfig help): the device has no wall clock, so a
// device rebooting more often than this never trips it — those boots
// re-validate via fetch_vms instead. 0 disables.
#define TOKEN_PERIODIC_REFRESH_INTERVAL_US \
    ((int64_t)CONFIG_HOMEHUB_TOKEN_REFRESH_INTERVAL_DAYS \
     * 24LL * 60LL * 60LL * 1000000LL)
#define PAIRING_CONFIRM_WINDOW_MS   (60 * 1000)
#define PAIRING_CONFIRMED_IDLE_TIMEOUT_MS (120 * 1000)

// OTA rollback: how long a freshly-installed (PENDING_VERIFY) image has to
// reach the authenticated control WebSocket before the bootloader reverts it
// (on every board; on the ESP-Mosaico, not for a Vibe Mode install).
// An image that can't reach the control WS can't reach Muse at all, so
// rolling back is correct.
#define OTA_VERIFY_TIMEOUT_US (300LL * 1000000LL)

// Static IPs for the raw L3 tunnel. ESP side hosts .1; VM side .2.
#define TUNNEL_IP_ESP   "10.42.0.1"
#define TUNNEL_NETMASK  "255.255.255.0"
#define TUNNEL_GATEWAY  "10.42.0.2"

// Ownership-neutral gate for operations that can replace or erase setup state.
// Remote control reserves it in the command task and releases it from a worker,
// so this must be a binary semaphore rather than a task-owned FreeRTOS mutex.
static SemaphoreHandle_t s_operation_gate = NULL;
static SemaphoreHandle_t s_auth_lock = NULL;
static SemaphoreHandle_t s_setup_window_lock = NULL;
static int64_t s_last_vm_auth_refresh_attempt_us = 0;
// When device credentials were last refused. The refusal backoff runs from
// this, not from s_last_vm_auth_refresh_attempt_us: schedule_vm_auth_refresh()
// stamps that just before its worker refreshes, so a shared stamp would make
// every scheduled refresh find the backoff active and skip itself.
static int64_t s_last_vm_auth_refusal_us = 0;
#if !CONFIG_MUSE_ENABLED
// When a Link heartbeat last retried a paired device's missing VM session
// (Muse keeps its own session: muse_keep_vm_session()).
static int64_t s_last_link_session_retry_us = 0;
#endif
// Uptime of the last proactive-refresh attempt. 0 = none this boot, so the
// first one falls due once uptime alone exceeds the interval.
static int64_t s_last_periodic_token_refresh_us = 0;
static int64_t s_vm_auth_refresh_interval_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
static uint8_t s_vm_auth_refusals = 0;
static bool s_vm_auth_refresh_pending = false;
// Deferred to the app task: a factory reset forgets Wi-Fi, an unpair keeps it.
static atomic_bool s_setup_reset_pending = ATOMIC_VAR_INIT(false);
static atomic_bool s_unpair_pending = ATOMIC_VAR_INIT(false);
// Bumped whenever the pairing changes hands (passcode_forget): a Forget
// asked for under an older setup never erases a newer one.
static atomic_uint s_setup_gen = ATOMIC_VAR_INIT(0);
#if CONFIG_MUSE_GADGET_BLE_AUDIO
// A token proof clear whose task couldn't start, deferred to the app task,
// with the setup it was asked for under.
static atomic_bool s_gadget_clear_pending = ATOMIC_VAR_INIT(false);
static atomic_uint s_gadget_clear_gen = ATOMIC_VAR_INIT(0);
#endif
static bool s_ble_started = false;
static bool s_ota_pending_verify = false;
static uint32_t s_confirm_generation = 0;
static uint32_t s_confirm_session_generation = 0;
// The setup confirmation's two timeouts (the press window, then the confirmed
// session's idle limit) are one-shot esp_timers, not tasks that sleep them out:
// that kept a 4 KB stack parked through every setup.
typedef enum { CONFIRM_TO_NONE, CONFIRM_TO_PRESS, CONFIRM_TO_IDLE } confirm_to_t;
static esp_timer_handle_t s_confirm_timer;
static confirm_to_t s_confirm_to = CONFIRM_TO_NONE;   // under the setup window lock
static uint32_t s_confirm_to_generation;
#if CONFIG_MUSE_ENABLED
static volatile bool s_muse_napping = false;   // app_wifi_nap(), or no network nearby, until the next join
static volatile bool s_muse_resume_vm = false;  // napped with a VM session: resume it
static SemaphoreHandle_t s_muse_joined = NULL;
#endif

enum scan_refresh_flag {
    SCAN_REFRESH_RUNNING = 1u << 0,
    SCAN_REFRESH_REPLY_PENDING = 1u << 1,
};
static atomic_uint s_scan_refresh_flags = ATOMIC_VAR_INIT(0);

// Pairing progress (idle->wifi->auth->vm->done, or failed); logged + heartbeat.
static const char *s_setup_stage = "idle";

// ---- UI state (logged in heartbeat, LED driven by state enum) -------------
static char s_ui_ble[40]    = "idle";
static char s_ui_wifi[48]   = "down";
static char s_ui_vm[48]     = "--";
static char s_ui_ws[16]     = "down";
static char s_ui_raw[16]    = "down";
static char s_ui_status[48] = "boot";

static void ui_set_status(const char *s) {
    strncpy(s_ui_status, s, sizeof(s_ui_status) - 1);
    s_ui_status[sizeof(s_ui_status) - 1] = '\0';
}

static void ui_set_wifi(const char *ssid) {
    if (ssid && *ssid) {
        snprintf(s_ui_wifi, sizeof(s_ui_wifi), "%s", ssid);
    } else {
        strcpy(s_ui_wifi, "down");
    }
}

static void ui_set_vm(const char *name) {
    char prev[sizeof(s_ui_vm)];
    strcpy(prev, s_ui_vm);
    if (name && *name) {
        snprintf(s_ui_vm, sizeof(s_ui_vm), "%s", name);
    } else {
        strcpy(s_ui_vm, "--");
    }
    // A different VM means a different agent; drop its name until the new
    // session reports one.
    if (strcmp(prev, s_ui_vm) != 0) led_status_set_title(NULL);
}

static void ui_set_ble(const char *s) {
    strncpy(s_ui_ble, s, sizeof(s_ui_ble) - 1);
    s_ui_ble[sizeof(s_ui_ble) - 1] = '\0';
}

static void setup_stage_set(const char *stage) {
    if (s_setup_stage != stage) {
        ESP_LOGI(TAG, "setup stage: %s -> %s", s_setup_stage, stage);
    }
    s_setup_stage = stage;
}

static void setup_window_lock_take(void) {
    if (s_setup_window_lock) xSemaphoreTake(s_setup_window_lock, portMAX_DELAY);
}

static void setup_window_lock_give(void) {
    if (s_setup_window_lock) xSemaphoreGive(s_setup_window_lock);
}

static uint32_t advance_confirm_generation_locked(void) {
    if (s_confirm_to != CONFIRM_TO_NONE) {
        esp_timer_stop(s_confirm_timer);   // the generation check guards a callback already running
        s_confirm_to = CONFIRM_TO_NONE;
    }
    return ++s_confirm_generation;
}

static void confirm_timer_fire(void *arg);

static BaseType_t start_confirm_timeout(confirm_to_t kind, uint32_t generation, uint32_t session_generation) {
    setup_window_lock_take();
    BaseType_t rc = pdPASS;
    if (s_confirm_generation == generation
        && link_pairing_session_is_current(session_generation)) {
        s_confirm_session_generation = session_generation;
        if (!s_confirm_timer) {
            const esp_timer_create_args_t t = { .callback = confirm_timer_fire, .name = "pair_to" };
            if (esp_timer_create(&t, &s_confirm_timer) != ESP_OK) rc = pdFAIL;
        }
        if (rc == pdPASS) {
            uint32_t ms = kind == CONFIRM_TO_PRESS ? PAIRING_CONFIRM_WINDOW_MS : PAIRING_CONFIRMED_IDLE_TIMEOUT_MS;
            esp_timer_stop(s_confirm_timer);
            s_confirm_to = kind;
            s_confirm_to_generation = generation;
            if (esp_timer_start_once(s_confirm_timer, (uint64_t)ms * 1000) != ESP_OK) {
                s_confirm_to = CONFIRM_TO_NONE;
                rc = pdFAIL;
            }
        }
    }
    setup_window_lock_give();
    return rc;
}

static void open_setup_window(const char *reason);
static void heap_snapshot(const char *label);

// ---- Helpers ---------------------------------------------------------------

// Lazy-creates the tunnel netif on first raw tunnel connect. Idempotent.
static void tunnel_ensure_started(void) {
#if CONFIG_HOMEHUB_TUNNEL
    static bool s_tunnel_started = false;
    if (s_tunnel_started) return;
    ip4_addr_t ip, mask, gw;
    ip4addr_aton(TUNNEL_IP_ESP, &ip);
    ip4addr_aton(TUNNEL_NETMASK, &mask);
    ip4addr_aton(TUNNEL_GATEWAY, &gw);
    if (tunnel_netif_start(&ip, &mask, &gw)) {
        s_tunnel_started = true;
    } else {
        ESP_LOGE(TAG, "tunnel netif failed to start");
    }
#endif
}

// Deliberately does NOT touch s_vm_auth_refusals. This runs whenever a pair is
// stored, including the 200-with-a-dead-token case, so resetting the refusal
// count here would cancel the backoff on every cycle of exactly the loop it
// exists to brake. Only note_vm_credentials_accepted() — a fetch that actually
// succeeded — clears it.
static void note_access_token_fresh(void) {
    s_last_vm_auth_refresh_attempt_us = 0;
    // A newly stored pair restarts the proactive clock whatever put it there
    // (pairing, reactive refresh, or a proactive one), so we don't refresh
    // again straight after having just replaced the credential.
    s_last_periodic_token_refresh_us = esp_timer_get_time();
}

static void auth_lock_take(void) {
    if (s_auth_lock) xSemaphoreTake(s_auth_lock, portMAX_DELAY);
}

static void auth_lock_give(void) {
    if (s_auth_lock) xSemaphoreGive(s_auth_lock);
}

// Count one refusal of freshly-obtained VM credentials and widen the floor
// between refresh attempts accordingly: 1m/2m/4m/8m/16m/30m.
// note_vm_credentials_accepted() drops it back to 1m.
//
// A separate counter is needed because note_access_token_fresh() zeroes
// s_last_vm_auth_refresh_attempt_us whenever a token pair is stored — right
// when the new pair works, wrong when it does not. The API can return 200
// from a refresh and hand back an access token that every endpoint then
// rejects, so the pair IS stored, the floor IS cleared, and the only thing
// left pacing us is noise_ctrl's reconnect backoff: three short sessions at a
// 15 s cap, i.e. a refresh roughly every 45 s, indefinitely.
//
// A 401 from fetch_vms no longer unpairs the device, so nothing else
// terminates that loop. This is what bounds it. A refresh or mint refused
// with a 403 counts here too (note_device_token_refused_unlocked()).
static void count_vm_auth_refusal_unlocked(void) {
    if (s_vm_auth_refusals < UINT8_MAX) s_vm_auth_refusals++;
    unsigned doublings = s_vm_auth_refusals - 1u;
    if (doublings > 5u) doublings = 5u;
    int64_t interval = VM_AUTH_REFRESH_RETRY_INTERVAL_US << doublings;
    if (interval > VM_AUTH_REFRESH_MAX_INTERVAL_US) {
        interval = VM_AUTH_REFRESH_MAX_INTERVAL_US;
    }
    s_vm_auth_refresh_interval_us = interval;
    s_last_vm_auth_refresh_attempt_us = esp_timer_get_time();
    s_last_vm_auth_refusal_us = s_last_vm_auth_refresh_attempt_us;
    ESP_LOGW(TAG,
             "VM credentials refused %u time(s) in a row; next refresh no "
             "sooner than %llds",
             (unsigned)s_vm_auth_refusals, (long long)(interval / 1000000));
}

static void note_vm_credentials_refused(void) {
    auth_lock_take();
    count_vm_auth_refusal_unlocked();
    auth_lock_give();
}

static bool vm_auth_backoff_active_unlocked(void) {
    return s_vm_auth_refusals > 0 && s_last_vm_auth_refusal_us
           && (esp_timer_get_time() - s_last_vm_auth_refusal_us)
              < s_vm_auth_refresh_interval_us;
}

static void note_vm_credentials_accepted(void) {
    auth_lock_take();
    bool was_backing_off = s_vm_auth_refusals > 0;
    s_vm_auth_refusals = 0;
    s_vm_auth_refresh_interval_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    s_last_vm_auth_refresh_attempt_us = 0;
    s_last_vm_auth_refusal_us = 0;
    auth_lock_give();
    if (was_backing_off) {
        ESP_LOGI(TAG, "VM credentials accepted; refresh backoff reset");
    }
}

static bool operation_gate_take(TickType_t wait_ticks, const char *operation) {
    if (s_operation_gate
        && xSemaphoreTake(s_operation_gate, wait_ticks) == pdTRUE) {
        return true;
    }
    ESP_LOGW(TAG, "%s blocked; another setup operation is active", operation);
    return false;
}

static void operation_gate_give(void) {
    if (s_operation_gate) xSemaphoreGive(s_operation_gate);
}

static bool restore_wifi_channel_hint(const char *ssid) {
    char value[WIFI_CHANNEL_VALUE_BYTES] = {0};
    if (!ssid || !ssid[0]
        || !config_get_str(WIFI_CHANNEL_KEY, value, sizeof(value))) {
        return false;
    }

    char *end = NULL;
    unsigned long parsed = strtoul(value, &end, 10);
    if (end == value || *end != '\0' || parsed == 0 || parsed > UINT8_MAX) {
        ESP_LOGW(TAG, "invalid saved wifi channel; ignoring");
        config_erase_key(WIFI_CHANNEL_KEY);
        return false;
    }
    if (!wifi_mgr_seed_channel_hint(ssid, (uint8_t)parsed)) {
        ESP_LOGW(TAG, "unsupported saved wifi channel; ignoring");
        config_erase_key(WIFI_CHANNEL_KEY);
        return false;
    }
    return true;
}

static void persist_connected_wifi_channel(void) {
    uint8_t channel = 0;
    if (!wifi_mgr_get_connected_channel(&channel)) return;

    char value[WIFI_CHANNEL_VALUE_BYTES] = {0};
    snprintf(value, sizeof(value), "%u", (unsigned)channel);

    char current[WIFI_CHANNEL_VALUE_BYTES] = {0};
    if (config_get_str(WIFI_CHANNEL_KEY, current, sizeof(current))
        && strcmp(current, value) == 0) {
        return;
    }
    if (!config_set_str(WIFI_CHANNEL_KEY, value)) {
        ESP_LOGW(TAG, "failed to save wifi channel");
    }
}

// The saved channel of the first network, seeded for wifi_mgr_connect(); 0
// if there's none.
static uint8_t saved_wifi_channel(const char *ssid) {
    char value[WIFI_CHANNEL_VALUE_BYTES] = {0};
    if (!restore_wifi_channel_hint(ssid)
        || !config_get_str(WIFI_CHANNEL_KEY, value, sizeof(value))) {
        return 0;
    }
    return (uint8_t)strtoul(value, NULL, 10);
}

// app_wifi_none_nearby_at(). Written by the join at boot, then only by Muse's
// keeper task, which reads it, so it needs no lock.
static int64_t s_none_nearby_us;

typedef enum {
    JOIN_ANY,           // scan, then join a saved network that showed up
    JOIN_ANY_CACHED,    // the same, starting from the boot scan
    JOIN_FIRST,         // just the first saved network, which was just chosen
} join_mode_t;

static int join_ms_left(int64_t deadline_us) {
    int64_t left = (deadline_us - esp_timer_get_time()) / 1000;
    return left > 0 ? (int)left : 0;
}

// Scans, waiting out another scan or a connect. Returns -1 if none ran before
// the deadline.
static int join_scan(int64_t deadline_us, wifi_scan_entry_t *seen,
                     uint8_t channel, const char *ssid) {
    for (;;) {
        int n = wifi_mgr_scan(seen, WIFI_JOIN_SCAN_MAX, channel, ssid);
        if (n >= 0 || join_ms_left(deadline_us) < 1000) return n;
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

static int find_saved_network(const wifi_known_list_t *list, const char *ssid) {
    for (int i = 0; i < list->count; i++) {
        if (strcmp(list->nets[i].ssid, ssid) == 0) return i;
    }
    return -1;
}

// Joins saved network k. The one joined goes first in the list, so it's tried
// first next time and its channel is the one saved. hidden: whether the scan
// showed it doesn't broadcast its name (-1: it couldn't tell).
static bool join_saved_network(const wifi_known_list_t *list, int k,
                               int timeout_ms, bool led, int hidden,
                               char *joined) {
    const wifi_known_net_t *net = &list->nets[k];
    ESP_LOGI(TAG, "joining saved network %s", net->ssid);
    ui_set_status("wifi_connecting");
    if (led) led_status_set_state(LED_STATE_WIFI_CONNECTING);
    if (!wifi_mgr_connect(net->ssid, net->password, timeout_ms)) {
        ESP_LOGW(TAG, "couldn't join %s", net->ssid);
        return false;
    }
    bool now_hidden = hidden < 0 ? net->hidden : hidden != 0;
    if ((k > 0 || now_hidden != net->hidden)
        && !wifi_known_remember(net->ssid, net->password, now_hidden)) {
        ESP_LOGW(TAG, "failed to move %s first among the saved networks",
                 net->ssid);
    }
    snprintf(joined, WIFI_KNOWN_SSID_MAX + 1, "%s", net->ssid);
    return true;
}

// Joins whichever saved network is in range: the first on its saved channel
// if it's there, else the ones a scan shows, strongest first, then any hidden
// ones, which only answer a probe that names them. Tries at most
// WIFI_JOIN_TRIES within timeout_ms. led: show joining on the LED. joined gets
// the network's name (WIFI_KNOWN_SSID_MAX + 1 bytes). Needs an internal-RAM
// stack (NVS).
static app_wifi_join_t join_saved_networks(int timeout_ms, join_mode_t mode,
                                           bool led, char *joined) {
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    wifi_known_list_t *list = malloc(sizeof(*list));
    wifi_scan_entry_t *seen = malloc(WIFI_JOIN_SCAN_MAX * sizeof(*seen));
    bool tried[WIFI_KNOWN_MAX] = {0};
    int tries = 0;
    bool scanned = false;
    bool ok = false;
    int n = -1;
    uint8_t channel = 0;
    joined[0] = '\0';
    if (!list || !seen) {
        ESP_LOGW(TAG, "no memory to join wifi");
        goto done;
    }
    if (wifi_known_load(list) == 0) {
        tries = 1;   // nothing to join: a failure, not a network out of range
        goto done;
    }
    // Stops wifi_mgr's own reconnect attempts, which would take the radio
    // from the scans below and churn while no network is in range.
    if (!wifi_mgr_is_connected()) wifi_mgr_disconnect();

    if (mode == JOIN_FIRST) {
        restore_wifi_channel_hint(list->nets[0].ssid);
        tries = 1;
        ok = join_saved_network(list, 0, join_ms_left(deadline), led, -1, joined);
        goto done;
    }

    // Rejoining the network it was on (after a drop): straight to the
    // access point cached at that join (wifi_mgr_has_cached_ap), without
    // probing its channel first, if it was last heard (at the join, or as the
    // link dropped) at the probe's floor or better: on a mesh, a weak one
    // probes for a nearer node. A miss drops the cache
    // (wifi_mgr_connect), and the probe and the scan below follow. The cap
    // leaves time for a slow DHCP: a shorter one re-triggered the connect
    // while DHCP was still running.
    if (mode == JOIN_ANY && wifi_mgr_has_cached_ap(list->nets[0].ssid, WIFI_QUICK_MIN_RSSI)) {
        restore_wifi_channel_hint(list->nets[0].ssid);
        // Neither tries nor tried[]: the probe and the scan below count what
        // they find, so a miss away from home is still "not nearby", and the
        // scan may still find this network through another access point.
        int ms = join_ms_left(deadline) / 2;
        ok = join_saved_network(list, 0, ms < WIFI_REJOIN_MS ? ms : WIFI_REJOIN_MS, led, -1, joined);
        if (ok) goto done;
    }

    channel = saved_wifi_channel(list->nets[0].ssid);
    if (channel && mode == JOIN_ANY) {
        // A probe on one channel takes a moment; a full scan takes seconds.
        n = join_scan(deadline, seen, channel, list->nets[0].ssid);
        scanned = n >= 0;
        if (n > 0 && seen[0].rssi >= WIFI_QUICK_MIN_RSSI) {
            tried[0] = true;
            tries++;
            ok = join_saved_network(list, 0, join_ms_left(deadline) / 2, led,
                                    -1, joined);
            if (ok) goto done;
        }
    }

    n = mode == JOIN_ANY_CACHED ? wifi_mgr_get_cached_scan(seen, WIFI_JOIN_SCAN_MAX) : 0;
    if (n <= 0) n = join_scan(deadline, seen, 0, NULL);
    scanned = scanned || n >= 0;
    while (tries < WIFI_JOIN_TRIES) {
        // The strongest saved network in the scan not yet tried.
        int best = -1;
        int left = 0;
        for (int i = 0; i < n; i++) {
            int k = find_saved_network(list, seen[i].ssid);
            if (k < 0 || tried[k]) continue;
            left++;
            if (best < 0 || seen[i].rssi > seen[best].rssi) best = i;
        }
        int ms = join_ms_left(deadline);
        if (best < 0 || ms < 2000) break;
        if (left > WIFI_JOIN_TRIES - tries) left = WIFI_JOIN_TRIES - tries;
        int share = ms / left < WIFI_JOIN_TRY_MIN_MS ? WIFI_JOIN_TRY_MIN_MS : ms / left;
        int k = find_saved_network(list, seen[best].ssid);
        tried[k] = true;
        tries++;
        ok = join_saved_network(list, k, share < ms ? share : ms, led, 0, joined);
        if (ok) goto done;
    }

    for (int k = 0; k < list->count && tries < WIFI_JOIN_TRIES; k++) {
        if (!list->nets[k].hidden || tried[k]) continue;
        if (join_ms_left(deadline) < WIFI_JOIN_TRY_MIN_MS) break;
        n = join_scan(deadline, seen, 0, list->nets[k].ssid);
        scanned = scanned || n >= 0;
        if (n <= 0) continue;
        tried[k] = true;
        tries++;
        ok = join_saved_network(list, k, join_ms_left(deadline), led, 1, joined);
        if (ok) goto done;
    }

done:
    if (list) wifi_known_wipe(list);
    free(list);
    free(seen);
    if (!ok && tries == 0 && !scanned) return APP_WIFI_BUSY;
    s_none_nearby_us = ok || tries > 0 ? 0 : esp_timer_get_time();
    if (ok) return APP_WIFI_JOINED;
    if (tries > 0) return APP_WIFI_FAILED;
    ESP_LOGI(TAG, "no saved wifi network nearby");
    return APP_WIFI_NOT_NEARBY;
}


// A network the phone set up, just joined: first among the saved networks,
// alongside the others rather than in place of them. One the phone's scan
// didn't show must hide its name.
static void remember_joined_wifi(const char *ssid, const char *password) {
    if (!wifi_known_remember(ssid, password, !wifi_mgr_cached_scan_has(ssid))) {
        ESP_LOGW(TAG, "failed to save wifi network");
    }
}

static void disconnect_vm_transports(void) {
    // The tunnel is multiplexed on the control session; disconnecting the
    // control channel tears down both.
    noise_ctrl_disconnect();
    tunnel_netif_set_link(false);
    strcpy(s_ui_ws, "down");
    strcpy(s_ui_raw, "down");
}

#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
// The server addresses in RAM, from the store (the default where none is
// saved, or where muse_server_hosts.h doesn't allow the stored one).
static void endpoints_from_store(void) {
    char url[256] = {0};
    bool have = config_get_str("api_url_v2", url, sizeof(url)) && muse_server_api_allowed(url);
    vm_api_set_base_url(have ? url : NULL);
    url[0] = '\0';
    have = config_get_str("noise_host", url, sizeof(url)) && muse_server_noise_allowed(url);
    noise_ctrl_set_host(have ? url : NULL);
}
#endif

// What a reset erases. Saved Wi-Fi is not pairing state: an unpair keeps it,
// so the device can be paired again from the app alone. Only a factory reset
// the user asks for on the device (the 5 s hold, or Reset pairing in the Muse
// menu or Settings) forgets it, e.g. before giving the device away.
typedef enum {
    SETUP_RESET_KEEP_WIFI,
    SETUP_RESET_FORGET_WIFI,
} setup_reset_scope_t;

#if CONFIG_MUSE_GADGET_BLE_AUDIO
// The device session's token pair lock and its re-setup hold (below).
static bool s_session_tokens_held;
static void session_tokens_lock_take(void);
static void session_tokens_lock_give(void);
#endif

// Unpairs and resets also clear the phones bonded over BLE and the Muse
// server, VM and device token set by hand, once the pairing's erase is
// verified (reset_setup_with_gate_held, the server's device.unpair). A failed
// setup's own clean-up leaves them.
/* False: the hand-set Muse server/token wasn't erased. */
static bool forget_owner_links(void) {
    ble_server_forget_bonds();
#if CONFIG_MUSE_ENABLED
    return muse_settings_forget_server();
#else
    return true;
#endif
}

static bool clear_setup_credentials(setup_reset_scope_t scope) {
    auth_lock_take();
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // The device session's token refresh writes under this lock: none lands
    // between the erase and its read-back, and once erased none is stored
    // until the restart (or the next setup's commit).
    session_tokens_lock_take();
#endif
    s_last_vm_auth_refresh_attempt_us = 0;
    s_last_vm_auth_refusal_us = 0;
    s_vm_auth_refresh_interval_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    s_vm_auth_refusals = 0;
    bool cleared = scope == SETUP_RESET_FORGET_WIFI ? config_clear_setup()
                                                    : config_unpair();
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    if (cleared) s_session_tokens_held = true;
    session_tokens_lock_give();
#endif
    auth_lock_give();
#if CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C
    if (!epd420_dashboard_forget()) cleared = false;
#endif
    if (!cleared) {
        ESP_LOGE(TAG, "setup data deletion could not be verified");
    }
    return cleared;
}

// Reset to a clean, unpaired state: drop transports, disconnect Wi-Fi, and
// clear the pairing (and saved Wi-Fi too on a factory reset). Every
// pairing-recovery path funnels through here; BLE is left as-is for the caller
// to keep advertising or reboot. Success means NVS committed every erase and
// readback verified each credential absent.
static void setup_disconnect_to_clean(void) {
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
    // A BLE-only gadget never starts Wi-Fi, the VM session or the tunnel.
    disconnect_vm_transports();
    vm_api_set_base_url(NULL);
    noise_ctrl_set_host(NULL);
#if CONFIG_MUSE_ENABLED
    s_muse_resume_vm = false;
#endif
    wifi_mgr_disconnect();
#endif
    ui_set_vm(NULL);
    ui_set_wifi(NULL);
#if CONFIG_HOMEHUB_SUPPORT_BUG_REPORT
    diagnostic_log_clear();
#endif
}

static bool setup_wipe_to_clean(setup_reset_scope_t scope) {
    setup_disconnect_to_clean();
    return clear_setup_credentials(scope);
}

#if CONFIG_MUSE_GADGET_BLE_AUDIO
// A re-setup's owner cleanup (the passcode, the face, the clips: passcode_forget()) runs right after its commit;
// a power cut between the two kept the last owner's passcode and face. So the commit marks it first
// (owner_wipe, inside the journal: a setup rolled back at boot never wipes), and the next boot finishes it.
#define OWNER_WIPE_KEY "owner_wipe"
static bool s_owner_wipe_due;
#endif

// The passcode lock lives and dies with the pairing: Reset pairing, the app's
// Forget (the token proof's clear), a setup reset and a completed Link setup erase it with the
// device token. Only once the pairing's own erase or commit succeeded, so a
// reset that failed leaves the lock in place. false: the face record's erase
// failed (the passcode's is checked by muse_passcode_store_clean).
static bool passcode_forget(const char *why) {
#if CONFIG_MUSE_ENABLED
    muse_passcode_forget(why);
#else
    (void)why;
#endif
    // The avatar face's picture and the Muse's name are the user's too
    // (mg_face.h): the same moments erase them.
    bool face = mg_face_forget(why);
    // A token proof clear asked for before this never erases what comes
    // after (reset_setup_checked).
    atomic_fetch_add_explicit(&s_setup_gen, 1, memory_order_acq_rel);
#if CONFIG_MUSE_GADGET_BLE_SESSION
    // As are the device session's requests and results still in flight.
    noise_ctrl_ble_pairing_changed();
#endif
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // So are the offline clips: the next owner never reads the last one's.
    // "mg_q_forget" is set by a setup's commit before its commit point and
    // erased once they're gone: a power cut between the two leaves it, and
    // boot erases them (app_main). A rollback, at once or at boot, erases it
    // with the old setup back.
    if (mg_glue_queue_forget(why)) (void)config_erase_key("mg_q_forget");
#endif
    return face;
}

#if CONFIG_MUSE_GADGET_BLE_AUDIO
// The mark retires only once the cleanup is verified: the face record erased and the passcode store clean (its
// save worked). Until then it stays, and the next boot does the cleanup again.
static bool s_owner_wipe_retire;

static void owner_wipe_retire(void) {
    if (!s_owner_wipe_retire) return;
#if CONFIG_MUSE_ENABLED
    if (!muse_passcode_store_clean()) return;
#endif
    s_owner_wipe_retire = false;
    (void)config_erase_key(OWNER_WIPE_KEY);
}

// A committed owner change also forgets what the last owner kept beside the pairing, as an unpair or a reset does:
// their apps, the phones bonded over BLE and the hand-set Muse server, VM and token. Never on a rollback.
// keep_phone (the commit): the phone that just set the gadget up keeps its bond, the earlier phones' bonds go;
// if it can't be told apart, every bond goes. False: the hand-set Muse server/token wasn't erased, so the owner
// change isn't clean and its mark stays (the next boot retries).
static bool owner_change_forget(const char *why, bool keep_phone) {
#if CONFIG_MUSE_WASM_APPS
    muse_apps_forget_all();
#endif
    if (!keep_phone || !ble_server_forget_bonds_but_connected()) ble_server_forget_bonds();
#if CONFIG_MUSE_ENABLED
    bool ok = muse_settings_forget_server();
#else
    bool ok = true;
#endif
    if (!ok) ESP_LOGE(TAG, "owner change not clean (%s): the hand-set Muse token wasn't erased", why);
    return ok;
}

static void owner_wipe_replay(void) {
    if (!s_owner_wipe_due) return;
    s_owner_wipe_due = false;
    bool forgot = passcode_forget("an owner change cut short");
    bool links = owner_change_forget("an owner change cut short", false);   // no phone to keep at boot
    s_owner_wipe_retire = forgot && links;
    owner_wipe_retire();
}
#endif

#if CONFIG_MUSE_GADGET_BLE_AUDIO
// The device session's token updates and a re-setup share the
// re-provisioning journal (config_store.h). From a
// re-setup's begin until its commit has ended the old setup's device session
// (mg_glue_setup_changed()), or a rollback has put the old setup back, that
// session's updates are refused (credentials_saved 0, so the client sends
// the pair again on its next connection): its refreshed pair is the old
// setup's, and stored meanwhile it could land next to the new K, or be
// undone by the rollback after the phone was told it was saved. The lock
// makes a re-setup's begin and an update's check and journalled write
// exclusive (without a device key contract).
static SemaphoreHandle_t s_session_tokens_lock;
static bool s_session_tokens_held;

static void session_tokens_lock_take(void) {
    if (s_session_tokens_lock) xSemaphoreTake(s_session_tokens_lock, portMAX_DELAY);
}

static void session_tokens_lock_give(void) {
    if (s_session_tokens_lock) xSemaphoreGive(s_session_tokens_lock);
}

static bool reprovision_begin_holding_session_tokens(void) {
    session_tokens_lock_take();
    bool ok = config_reprovision_begin();
    s_session_tokens_held = ok;
    session_tokens_lock_give();
    return ok;
}

static void session_tokens_release(void) {
    session_tokens_lock_take();
    s_session_tokens_held = false;
    session_tokens_lock_give();
}

bool app_gadget_session_busy(void) {
    session_tokens_lock_take();
    bool held = s_session_tokens_held;
    session_tokens_lock_give();
    // Held after an erase too (until the next setup), so no update lands;
    // a gadget no longer set up answers not_found, not busy.
    return held && config_setup_complete();
}

bool app_gadget_store_session_tokens(const char *access_token, const char *refresh_token,
                                     uint64_t access_expires_at) {
    session_tokens_lock_take();
    bool held = s_session_tokens_held;
    bool ok = !held && config_set_token_pair(access_token, refresh_token, access_expires_at);
    session_tokens_lock_give();
    if (held) ESP_LOGW(TAG, "device session's token update refused: the gadget is being set up again");
    return ok;
}

// Every read and write of the token pair on a gadget takes the same lock:
// the device session's update and credentials, a Wi-Fi gadget's
// own refresh and its token reads, and setup's pair writes, so none sees or
// leaves half of two pairs.
bool app_gadget_read_token_pair(char *access_token, size_t access_size, char *refresh_token,
                                size_t refresh_size, uint64_t *access_expires_at) {
    session_tokens_lock_take();
    bool ok = config_get_token_pair(access_token, access_size, refresh_token, refresh_size);
    if (access_expires_at) *access_expires_at = ok ? config_get_token_expires() : 0;
    session_tokens_lock_give();
    return ok;
}

bool app_gadget_read_session_setup(char *node_id, size_t node_size, char *access_token,
                                   size_t access_size, char *refresh_token, size_t refresh_size,
                                   uint64_t *access_expires_at, char *proof_k_hex,
                                   size_t proof_k_size) {
    session_tokens_lock_take();
    // A re-setup's begin takes this lock and its commit runs before the
    // hold ends: none is part-way through what is read here.
    bool ok = !s_session_tokens_held
              && config_get_token_pair(access_token, access_size, refresh_token, refresh_size);
    *access_expires_at = ok ? config_get_token_expires() : 0;
    if (!ok || !config_get_node_id(node_id, node_size)) node_id[0] = '\0';
    if (!ok || !config_get_proof_key_hex(proof_k_hex, proof_k_size)) proof_k_hex[0] = '\0';
    session_tokens_lock_give();
    return ok;
}

static void pair_lock_take(void) { session_tokens_lock_take(); }
static void pair_lock_give(void) { session_tokens_lock_give(); }
#else
static void pair_lock_take(void) {}
static void pair_lock_give(void) {}
#endif

static void setup_fail_for_session(const char *stage, const char *status,
                                   uint32_t session_generation) {
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // Setting a set-up gadget up again (its re-provisioning journal is open):
    // the old setup comes back, and the device stays set up and connected as
    // it was (protocols/README.md, Gadget setup v2). If the old values can't
    // be put back, it ends up clean, never with parts of two setups.
    bool restored = config_reprovision_open() && config_reprovision_rollback();
    // An owner change marked before a commit that then failed (commit_setup): the owner who keeps the gadget is
    // never wiped by it at the next boot. Not journaled, so the rollback doesn't take it.
    (void)config_erase_key(OWNER_WIPE_KEY);
    if (restored) {
        ESP_LOGW(TAG, "setting up again failed at stage '%s' (%s); the old setup stays",
                 stage, status);
        (void)config_erase_key("mg_q_forget");   // and so do its clips
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
        // The old setup's servers come back with it, in RAM too, before its
        // tokens are used again: a session on the new setup's servers ends,
        // and it reconnects as it was.
        disconnect_vm_transports();
        endpoints_from_store();
#endif
        // Its device session may store tokens again. (Not restored, the
        // gadget is wiped below; the next setup's commit releases them.)
        session_tokens_release();
    }
#else
    bool restored = false;
#endif
    if (!restored) {
        ESP_LOGW(TAG, "pairing failed at stage '%s' (%s); wiping partial state for clean re-pair",
                 stage, status);
    }
    // The operation gate still belongs to this worker, so a replacement
    // request cannot have stored credentials. Roll back this worker's partial
    // state even when its BLE session has already gone away.
    bool cleared = restored || setup_wipe_to_clean(SETUP_RESET_KEEP_WIFI);
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
    // Any failure: the servers in RAM are the stored ones again (the old
    // setup's, or the defaults after the wipe).
    endpoints_from_store();
#endif
    const char *reported_status = cleared ? status : "error_storage";
    setup_window_lock_take();
    if (session_generation != 0
        && !link_pairing_session_is_current(session_generation)) {
        setup_window_lock_give();
        return;
    }
    setup_stage_set("failed");
    ui_set_status(reported_status);
    led_status_set_state(LED_STATE_ERROR);
    setup_window_lock_give();
    if (session_generation != 0) {
        ble_server_send_pairing_status(reported_status, session_generation);
    } else {
        ble_server_send_status(reported_status);
    }
    bool wifi_only = strcmp(stage, "wifi") == 0;
    if (wifi_only) {
        setup_window_lock_take();
        if (!link_pairing_extend_provisioning_deadline(session_generation)) {
            setup_window_lock_give();
            return;
        }
        uint32_t generation = advance_confirm_generation_locked();
        setup_window_lock_give();
        start_confirm_timeout(CONFIRM_TO_IDLE, generation,
                              session_generation != 0 ? session_generation
                                  : link_pairing_session_generation());
    } else if (session_generation != 0) {
        ble_server_disconnect_pairing_session(session_generation);
    } else {
        link_pairing_reset();
        ble_server_delayed_disconnect(500);
    }
}

static bool require_provisioning_pairing_session(uint32_t session_generation) {
    if (link_pairing_provisioning_session_valid(session_generation)) return true;
    setup_fail_for_session("pairing", "auth_failed", session_generation);
    return false;
}

static void shutdown_ble_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1000));
    ui_set_ble("off");
#if CONFIG_MUSE_ENABLED || CONFIG_HOMEHUB_BLE_PERSISTENT || CONFIG_MUSE_GADGET_BLE_AUDIO
    // A companion service shares the server (Muse's phone setup, musegadgets
    // BLE audio, or the basic service that keeps BLE up beside Wi-Fi): stop
    // setup advertising only, and let the companion advertise slowly.
    ble_server_stop_advertising(false);
#if CONFIG_HOMEHUB_BLE_PERSISTENT
    ble_server_set_companion_advertising(true);
    ble_coex_set_active(true);
    ui_set_ble("companion");
#endif
#else
    ble_server_full_shutdown();
#endif
    stack_monitor_record(NULL);
    vTaskDelete(NULL);
}

#if CONFIG_MUSE_GADGET_BLE_AUDIO
// The gadget's part of a provisioning commit (protocols/README.md, Gadget
// setup over Muse Link), filled by the operation gate's holder.
static struct {
    bool attempted;         // the commit callback ran (the session was still current)
    bool token_only;        // store the pair and the Wi-Fi-skipped marker too
    const char *access_token;
    const char *refresh_token;
    bool have_key;
    uint8_t key[MG_TOKEN_PROOF_KEY_LEN];
} s_gadget_commit;

// The pairing session whose provision_v2 committed (auth_ok went out), or 0.
// It is used up: a further provision_v2 on it is refused, so each setup,
// first or again, takes a new handshake and a new press (protocols/README.md,
// Gadget setup v2; as on the Zephyr gadget). Only the operation gate's holder
// touches it.
static uint32_t s_consumed_session;

static void gadget_commit_clear(void) {
    mg_token_proof_wipe(&s_gadget_commit, sizeof(s_gadget_commit));
}

// K from the access token as provisioned and the node id device_info
// reports (the one a new setup offers, identity.h). Kept until reset: a later
// token refresh doesn't change it.
static bool gadget_commit_prepare(bool token_only, const char *access_token,
                                  const char *refresh_token) {
    gadget_commit_clear();
    s_gadget_commit.token_only = token_only;
    s_gadget_commit.access_token = access_token;
    s_gadget_commit.refresh_token = refresh_token;
    s_gadget_commit.have_key = link_pairing_mgcommands()
        && mg_token_proof_key(access_token, identity_setup_node_id(), s_gadget_commit.key);
    return !link_pairing_mgcommands() || s_gadget_commit.have_key;
}
#endif

// Runs under the pairing lock (link_pairing_commit_provisioning). The setup
// marker goes last, so a power cut midway leaves a partial setup that boot
// recovery erases; token-only setup writes its Wi-Fi-skipped marker first so
// that partial state is never mistaken for a Wi-Fi pair.
static bool commit_setup(void) {
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    s_gadget_commit.attempted = true;
    if (!config_set_str("mg_q_forget", "1")) return false;   // the last owner's clips go with this commit
    // A device session's token update still journalled would otherwise be
    // finished over this pair (config_set_token_pair()).
    if (s_gadget_commit.token_only
        && (!config_mark_wifi_skipped()
            || !config_erase_key("tok_update")
            || !config_erase_key("tok_exp")   // the old pair's access_expires_at
            || !config_set_str("refresh_token", s_gadget_commit.refresh_token)
            || !config_set_str("access_token", s_gadget_commit.access_token)
            || !config_erase_key("auth_token"))) {
        return false;
    }
    // Which SDK token this setup handed the app (the Wi-Fi flow notes it with
    // the tokens); best effort, as there.
    if (s_gadget_commit.token_only) identity_note_paired_sdk_token();
    if (s_gadget_commit.have_key) {
        static const char digits[] = "0123456789abcdef";
        char hex[2 * MG_TOKEN_PROOF_KEY_LEN + 1];
        for (int i = 0; i < MG_TOKEN_PROOF_KEY_LEN; i++) {
            hex[2 * i] = digits[s_gadget_commit.key[i] >> 4];
            hex[2 * i + 1] = digits[s_gadget_commit.key[i] & 0x0f];
        }
        hex[sizeof(hex) - 1] = '\0';
        bool stored = config_set_str("mg_proof_k", hex);
        mg_token_proof_wipe(hex, sizeof(hex));
        if (!stored) return false;
    }
    // The node id device_info offered, which K was derived with and the
    // tokens were issued for, in the same commit: what the device session's
    // credentials and seal use, and the id in use from now on
    // (gadget-XXXXXX for a new setup; an earlier setup's
    // homelink- id stays until this commit replaces it).
    if (!config_set_str("node_id", identity_setup_node_id())) return false;
    if (!config_mark_setup_complete()) return false;
    // Setting a set-up gadget up again: closing its journal is the commit
    // point; from here the old tokens and proof key are gone.
    bool resetup = config_reprovision_open();
    if (resetup && !config_set_str(OWNER_WIPE_KEY, "1")) return false;   // before the commit (owner_wipe_replay)
    if (resetup && !config_reprovision_commit()) return false;
    bool forgot = passcode_forget("Link setup");
    if (resetup) {
        bool links = owner_change_forget("Link setup", true);   // the new owner's phone keeps its bond
        s_owner_wipe_retire = forgot && links;   // the mark goes once the cleanup is verified (owner_wipe_retire)
        owner_wipe_retire();
    }
    // A gadget set up with a homelink- id takes its new one now.
    if (identity_refresh_node_id()) {
        ESP_LOGI(TAG, "node id is now %s", identity_node_id());
        noise_ctrl_set_node_id(identity_node_id());
    }
    return true;
#else
    if (!config_mark_setup_complete()) return false;
    passcode_forget("Link setup");
    return true;
#endif
}

static void stop_setup_ble(const char *reason) {
    setup_window_lock_take();
    advance_confirm_generation_locked();
    setup_window_lock_give();
    if (!s_ble_started) return;
    ESP_LOGI(TAG, "setup complete via %s; stopping BLE", reason);
    if (xTaskCreate(shutdown_ble_task, "ble_stop", 4096, NULL, 4, NULL) != pdPASS) {
        ESP_LOGW(TAG, "failed to start BLE stop task");
        vTaskDelay(pdMS_TO_TICKS(1000));
        ui_set_ble("off");
#if CONFIG_MUSE_ENABLED || CONFIG_HOMEHUB_BLE_PERSISTENT || CONFIG_MUSE_GADGET_BLE_AUDIO
        ble_server_stop_advertising(false);
#if CONFIG_HOMEHUB_BLE_PERSISTENT
        ble_server_set_companion_advertising(true);
        ble_coex_set_active(true);
#endif
#else
        ble_server_full_shutdown();
#endif
    }
}

static bool complete_setup_and_stop_ble(const char *reason, uint32_t session_generation) {
    if (session_generation != 0) {
        if (!link_pairing_commit_provisioning(session_generation, commit_setup)) {
            return false;
        }
    } else if (!config_mark_setup_complete()) {
        ESP_LOGW(TAG, "failed to mark setup complete");
    }
    stop_setup_ble(reason);
    return true;
}

static void restart_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(500));
    stack_monitor_record(NULL);
    muse_restart(MUSE_RESTART_SETUP);
}

// On boards with the full UI, display and audio leave too little internal RAM
// to hold BLE, Wi-Fi and a TLS handshake at once (the S3's esp-aes DMA buffers fail even
// with PSRAM). Pairing ends once the credentials are saved, and the device
// restarts to reach its VM with the BLE stack never started.
#define PAIR_THEN_RESTART CONFIG_MUSE_ENABLED

static char *load_token_unlocked(const char *key) {
    char *buf = calloc(1, TOKEN_BUF_BYTES);
    if (!buf) return NULL;
    pair_lock_take();   // never in the middle of a pair being replaced
    bool ok = config_get_str(key, buf, TOKEN_BUF_BYTES);
    pair_lock_give();
    if (!ok) {
        free(buf);
        return NULL;
    }
    return buf;
}

static char *load_token(const char *key) {
    auth_lock_take();
    char *token = load_token_unlocked(key);
    auth_lock_give();
    return token;
}

static bool store_token_pair_unlocked(const char *access_token,
                                      const char *refresh_token) {
    if (!access_token || !*access_token || !refresh_token || !*refresh_token) {
        return false;
    }
    pair_lock_take();   // one writer of the pair at a time
    config_erase_key("tok_update");  // a journalled pair would be finished over this one
    config_erase_key("tok_exp");     // the old pair's access_expires_at
    bool ok = config_set_str("refresh_token", refresh_token);
    ok = config_set_str("access_token", access_token) && ok;
    config_erase_key("auth_token");  // legacy key from early Link firmware
    if (!ok) {
        config_erase_key("access_token");
        config_erase_key("refresh_token");
    }
    pair_lock_give();
    if (ok) note_access_token_fresh();
    return ok;
}

// When a refreshed access token runs out, unix seconds (access_expires_at,
// mgcommands.h), from the response's expires_in (the access token's
// lifetime): now + expires_in while the wall clock is set, else the
// response's Date + expires_in (the server's clock, used for nothing else),
// else 0, none (and none without expires_in). Nothing on the gadget runs
// SNTP: the clock is set only by a phone's set_unix_time (components/muse,
// muse_clock).
#define WALL_CLOCK_SET_AFTER 1704067200LL  // 2024-01-01: anything earlier was never set
static uint64_t access_expires_from(int64_t expires_in_s, int64_t server_date_s) {
    if (expires_in_s <= 0) return 0;
    struct timeval tv;
    if (gettimeofday(&tv, NULL) == 0 && (int64_t)tv.tv_sec >= WALL_CLOCK_SET_AFTER) {
        return (uint64_t)tv.tv_sec + (uint64_t)expires_in_s;
    }
    if (server_date_s >= WALL_CLOCK_SET_AFTER) return (uint64_t)server_date_s + (uint64_t)expires_in_s;
    return 0;
}

// A refreshed pair the gadget got itself (Wi-Fi) and its access_expires_at
// (0: none): on a gadget, through the same journalled one-commit replace and
// lock as the device session's updates, and refused while the gadget is
// being set up again (the old setup's pair). Elsewhere as setup
// stores one.
#if CONFIG_MUSE_GADGET_BLE_AUDIO
// The pair on flash still has `used` as its refresh token: the device
// session can commit a newer pair from the phone while a Wi-Fi refresh of
// the older one is on the network (it takes only the session tokens lock,
// which the caller holds here, not the auth lock). A refresh's answer, a new
// pair or a revocation, belongs only to the pair it was asked for.
static bool refresh_token_unchanged_locked(const char *used) {
    char *access = calloc(1, TOKEN_BUF_BYTES), *now = calloc(1, TOKEN_BUF_BYTES);
    bool same = access && now && config_get_token_pair(access, TOKEN_BUF_BYTES, now, TOKEN_BUF_BYTES)
                && used && !strcmp(now, used);
    for (volatile char *c = access; c && c < access + TOKEN_BUF_BYTES; c++) *c = 0;
    for (volatile char *c = now; c && c < now + TOKEN_BUF_BYTES; c++) *c = 0;
    free(access);
    free(now);
    return same;
}
#endif

static bool store_refreshed_pair_unlocked(const char *access_token, const char *refresh_token,
                                          uint64_t access_expires_at, const char *used_refresh) {
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    if (!access_token || !*access_token || !refresh_token || !*refresh_token) return false;
    session_tokens_lock_take();
    bool held = s_session_tokens_held;
    bool superseded = !held && !refresh_token_unchanged_locked(used_refresh);
    if (superseded) {
        session_tokens_lock_give();
        // A newer pair is on flash: keep it, drop this one (the caller reloads and uses the newer pair).
        ESP_LOGW(TAG, "refreshed token pair not stored: a newer pair was saved meanwhile");
        return true;
    }
    // The pair and its expiry in one commit: the old pair's expiry never
    // stays with the new one.
    bool ok = !held && config_set_token_pair(access_token, refresh_token, access_expires_at);
    if (ok) config_erase_key("auth_token");  // legacy key from early Link firmware
    session_tokens_lock_give();
    if (held) ESP_LOGW(TAG, "refreshed token pair not stored: the gadget is being set up again");
    if (ok) note_access_token_fresh();
    return ok;
#else
    (void)access_expires_at;
    (void)used_refresh;
    return store_token_pair_unlocked(access_token, refresh_token);
#endif
}

static void store_pairing_username_unlocked(const char *username) {
    if (username && *username) {
        config_set_str("username", username);
    } else {
        config_erase_key("username");
    }
}

// The token service refused a refresh or mint with a 401: the credential was
// revoked, replaced by a newer pairing or already used, and will never work
// again, so retrying it would only loop. Erase it, keeping saved Wi-Fi, so the
// device can be paired again from the app alone. The caller hands the rest of
// the unpair to the app task (defer_unpair_after_revocation()).
static void handle_device_token_revoked_unlocked(const char *context) {
    ESP_LOGW(TAG, "%s: device credentials revoked; unpairing (Wi-Fi kept)", context);
    s_last_vm_auth_refresh_attempt_us = 0;
    s_last_vm_auth_refusal_us = 0;
    s_vm_auth_refresh_interval_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    s_vm_auth_refusals = 0;
    if (!config_unpair()) {
        ESP_LOGE(TAG, "%s: pairing credential deletion could not be verified",
                 context);
    }
}

// A 403 does not prove the credential is dead, and erasing it would turn a
// refusal that passes into a lost pairing. Keep it and back off.
static void note_device_token_refused_unlocked(const char *context) {
    ESP_LOGW(TAG, "%s: device credentials refused; keeping them", context);
    count_vm_auth_refusal_unlocked();
}

static void defer_unpair_after_revocation(void) {
    ui_set_status("auth_failed");
    led_status_set_state(LED_STATE_ERROR);
    if (strcmp(s_setup_stage, "done") != 0) {
        ESP_LOGW(TAG, "token revoked during setup; setup failure will clean state");
        return;
    }
    ESP_LOGW(TAG, "token revoked - deferring unpair to app task");
    atomic_store_explicit(&s_unpair_pending, true, memory_order_release);
}

// node_id: the id the tokens are for, identity_node_id() except in setup,
// which mints for the id it offered (identity_setup_node_id()).
static bool mint_and_store_device_tokens_unlocked(const char *source_token,
                                                  const char *username,
                                                  const char *node_id,
                                                  bool *revoked) {
    vm_device_tokens_t tokens = {0};
    int rc = vm_api_mint_device_token(source_token, node_id, &tokens);
    if (rc == 0) {
        bool ok = store_token_pair_unlocked(tokens.access_token, tokens.refresh_token);
        if (ok) identity_note_paired_sdk_token();
        if (ok && username) store_pairing_username_unlocked(username);
        vm_device_tokens_free(&tokens);
        return ok;
    }
    vm_device_tokens_free(&tokens);
    if (rc == VM_API_ERR_REVOKED) {
        handle_device_token_revoked_unlocked("device token mint");
        if (revoked) *revoked = true;
    } else if (rc == VM_API_ERR_AUTH) {
        note_device_token_refused_unlocked("device token mint");
    } else {
        ESP_LOGW(TAG, "device token mint failed");
    }
    return false;
}

static bool accept_pairing_credentials(const char *access_token,
                                       const char *refresh_token,
                                       const char *username) {
    if (!access_token || !*access_token) return false;
    auth_lock_take();
    bool ok = false;
    // The node id device_info offered, which the app's tokens are for, goes
    // with them: stored first, so no tokens from this setup are ever kept
    // without it (a failed setup clears both).
    if (!config_set_str("node_id", identity_setup_node_id())) {
        ESP_LOGW(TAG, "could not store the node id");
    } else if (refresh_token && *refresh_token) {
        ok = store_token_pair_unlocked(access_token, refresh_token);
        if (ok) {
            identity_note_paired_sdk_token();
            store_pairing_username_unlocked(username);
        }
    } else if (!wifi_mgr_is_connected()) {
        ESP_LOGW(TAG, "cannot mint device token before WiFi is connected");
        ok = false;
    } else {
        ESP_LOGI(TAG, "no refresh_token supplied; minting device token pair");
        ok = mint_and_store_device_tokens_unlocked(access_token, username,
                                                   identity_setup_node_id(), NULL);
    }
    auth_lock_give();
    // From here the device goes by the new setup's id (a device set up by
    // earlier firmware leaves its homelink- id behind with its old tokens).
    if (ok && identity_refresh_node_id()) {
        ESP_LOGI(TAG, "node id is now %s", identity_node_id());
        noise_ctrl_set_node_id(identity_node_id());
    }
    return ok;
}

static bool migrate_legacy_auth_token_locked(bool *revoked) {
    char *access = load_token_unlocked("access_token");
    if (access) {
        free(access);
        return true;
    }
    char *legacy = load_token_unlocked("auth_token");
    if (!legacy) {
        return false;
    }
    if (!wifi_mgr_is_connected()) {
        ESP_LOGW(TAG, "legacy auth_token present but WiFi is down; cannot mint");
        free(legacy);
        return false;
    }
    ESP_LOGI(TAG, "migrating legacy auth_token to device token pair");
    bool ok = mint_and_store_device_tokens_unlocked(legacy, NULL, identity_node_id(), revoked);
    free(legacy);
    return ok;
}

// Leave a usable access token in NVS, refreshing or minting one if needed.
// Caller must hold the operation gate. Returns false when it could not: no
// token to migrate, a failed mint, or a refresh that failed with
// allow_stale_on_refresh_failure = false.
//
// In order: migrate a legacy auth token if that is all we have; mint a pair if
// there is an access token but no refresh token; otherwise keep the stored
// token unless it has been rejected or the proactive interval has elapsed, in
// which case refresh it on the refresh-token leg.
//
// access_token_rejected           the caller just had the stored token refused.
//                                 The primary refresh trigger.
// allow_stale_on_refresh_failure  when a refresh is itself refused, keep the
//                                 existing token (true) instead of failing
//                                 (false). On false, a 401 unpairs the device
//                                 (Wi-Fi kept) and a 403 backs off.
//
// Refreshing is otherwise avoided. The refresh response's expires_in (14400 s)
// is the access token's lifetime (365 days is the
// refresh token's): it is kept as the pair's access_expires_at for the device
// session's clients (access_expires_from()), not used as a timer. The
// 45-minute timer this replaced refreshed ahead of it, through the one
// endpoint that mints unusable tokens after an idle period, so refreshes now
// come when the token is refused (access_token_rejected), plus
// CONFIG_HOMEHUB_TOKEN_REFRESH_INTERVAL_DAYS (default 30, uptime-based) as a
// safety net. It cannot unpair: every caller reaching it passes
// allow_stale_on_refresh_failure = true.
static bool ensure_access_token_ready_with_gate_held(
    bool access_token_rejected, bool allow_stale_on_refresh_failure) {
    auth_lock_take();

    bool ok = false;
    bool revoked = false;
    char *access = NULL;
    char *refresh = NULL;

    // A mint refused with a 403 keeps its source token, and the heartbeat calls
    // here every few seconds: wait out the refusal backoff before minting again.
    access = load_token_unlocked("access_token");
    if (!access) {
        ok = !vm_auth_backoff_active_unlocked()
             && migrate_legacy_auth_token_locked(&revoked);
        goto done;
    }

    refresh = load_token_unlocked("refresh_token");
    if (!refresh) {
        if (vm_auth_backoff_active_unlocked()) goto done;
        ESP_LOGI(TAG, "access_token has no refresh_token; minting device pair");
        ok = mint_and_store_device_tokens_unlocked(access, NULL, identity_node_id(), &revoked);
        goto done;
    }

    bool periodic_due = false;
#if CONFIG_HOMEHUB_TOKEN_REFRESH_INTERVAL_DAYS > 0
    periodic_due = (esp_timer_get_time() - s_last_periodic_token_refresh_us)
                   >= TOKEN_PERIODIC_REFRESH_INTERVAL_US;
#endif

    if (!access_token_rejected && !periodic_due) {
        // Nothing has complained about this token, so keep using it.
        ok = true;
        goto done;
    }

    if (access_token_rejected && vm_auth_backoff_active_unlocked()) {
        // Credentials were refused moments ago. Asking again on every
        // reconnect (Muse retries each minute) only hammers the refresh
        // endpoint; wait out the refusal backoff.
        goto done;
    }

    if (periodic_due && !access_token_rejected) {
        // Stamp the attempt, not the success. A failure here is not urgent —
        // the token still works, nothing has rejected it — and retrying on
        // every fetch_vms would hammer the endpoint we are trying to avoid.
        s_last_periodic_token_refresh_us = esp_timer_get_time();
        ESP_LOGI(TAG, "proactive device token refresh (every %d days of uptime)",
                 CONFIG_HOMEHUB_TOKEN_REFRESH_INTERVAL_DAYS);
    }

    vm_device_tokens_t tokens = {0};
    vm_token_refresh_method_t method = VM_TOKEN_REFRESH_NONE;
    // NULL access token: we only get here because the stored one was refused,
    // so re-presenting it is pointless. It is also actively harmful — on the
    // first call after an idle period the server accepts the access token,
    // returns 200, and mints a replacement that every endpoint then rejects.
    // That would consume our single retry and make the caller conclude the
    // device has been revoked. (The accepted token is not expired; it has a
    // 365-day life. The defect is in what the call mints, not what it takes.)
    int rc = vm_api_refresh_device_token(NULL, refresh, identity_node_id(),
                                         &tokens, &method);
    if (rc == 0) {
        ok = store_refreshed_pair_unlocked(tokens.access_token, tokens.refresh_token,
                                           access_expires_from(tokens.expires_in_s, tokens.server_date_s), refresh);
        vm_device_tokens_free(&tokens);
        ESP_LOGI(TAG, "device token refresh %s (method=%d)", ok ? "stored" : "not stored", (int)method);
        goto done;
    }
    vm_device_tokens_free(&tokens);
    if (rc == VM_API_ERR_AUTH || rc == VM_API_ERR_REVOKED) {
        if (allow_stale_on_refresh_failure) {
            ESP_LOGW(TAG, "device token refresh rejected; keeping stale token");
            ok = true;
            goto done;
        }
        if (rc == VM_API_ERR_REVOKED) {
#if CONFIG_MUSE_GADGET_BLE_AUDIO
            // Only the pair the revocation was for unpairs: a newer one the device session saved meanwhile
            // stays, and the caller retries with it. Compared and cleared under the lock that pair's writer takes.
            session_tokens_lock_take();
            bool same = refresh_token_unchanged_locked(refresh);
            if (same) handle_device_token_revoked_unlocked("device token refresh");
            session_tokens_lock_give();
            if (!same) {
                ESP_LOGW(TAG, "device token refresh revoked a pair since replaced; keeping the new pair");
                ok = true;
                goto done;
            }
#else
            handle_device_token_revoked_unlocked("device token refresh");
#endif
            revoked = true;
        } else {
            note_device_token_refused_unlocked("device token refresh");
        }
        ok = false;
        goto done;
    }
    ESP_LOGW(TAG, "device token refresh failed");
    ok = allow_stale_on_refresh_failure;

done:
    free(access);
    free(refresh);
    auth_lock_give();
    if (revoked) {
        defer_unpair_after_revocation();
    }
    return ok;
}

static int fetch_vms_with_refresh_with_gate_held(vm_info_t *vms, int max) {
    if (!ensure_access_token_ready_with_gate_held(false, true)) {
        return VM_API_ERR_FAILED;
    }

    char *access = load_token("access_token");
    if (!access) {
        return VM_API_ERR_FAILED;
    }

    int count = vm_api_fetch_vms(access, vms, max);
    free(access);
    if (count >= 0) note_vm_credentials_accepted();
    if (count != VM_API_ERR_AUTH) return count;

    ESP_LOGW(TAG, "VM fetch rejected token; forcing refresh");
    if (!ensure_access_token_ready_with_gate_held(true, false)) {
        return VM_API_ERR_AUTH;
    }

    access = load_token("access_token");
    if (!access) {
        return VM_API_ERR_FAILED;
    }
    count = vm_api_fetch_vms(access, vms, max);
    free(access);
    if (count == VM_API_ERR_AUTH) {
        // Deliberately NOT a revocation. A 401 from USING a token means "get a
        // new one", and we already did — so this says the credential we were
        // just handed does not work, not that this device has lost its
        // pairing. Only the refresh being refused with a 401 proves that, and
        // ensure_access_token_ready_with_gate_held() already unpairs on it
        // (allow_stale_on_refresh_failure is false on the call above).
        //
        // The distinction is not academic: the API can return 200 from a
        // refresh and hand back an access token that every endpoint then
        // rejects, so treating this 401 as revocation wipes a working pairing
        // over a server-side fault. Report the failure and let the caller
        // retry.
        ESP_LOGW(TAG,
                 "VM fetch still rejected after refresh — the new credential "
                 "was refused; leaving pairing intact and retrying later");
        // Re-arm the refresh floor that storing the (dead) pair just cleared,
        // and widen it. Without this the retry cadence is set by noise_ctrl's
        // 15 s reconnect cap, not by us.
        note_vm_credentials_refused();
    } else if (count >= 0) {
        note_vm_credentials_accepted();
    }
    return count;
}

static bool connect_vm_target(const vm_info_t *target) {
    // vm_connect_params() owns the whole admission decision: it refuses an
    // entry that cannot supply both an id and its own token, and there is no
    // other credential to fall back to. See vm_connect.h.
    char vm_id[128];
    const char *auth_token = NULL;
    if (!vm_connect_params(target, vm_id, sizeof(vm_id), &auth_token)) {
        ESP_LOGE(TAG, "no usable vm_id/token for VM entry");
        return false;
    }

    const char *network_ssid = strcmp(s_ui_wifi, "down") == 0 ? NULL : s_ui_wifi;
    bool ctrl_started = noise_ctrl_connect(vm_id, auth_token, network_ssid);
    if (!ctrl_started) {
        ESP_LOGE(TAG, "noise control start failed for %s", target->vm_url);
        return false;
    }
    ESP_LOGI(TAG, "connecting to VM %s", vm_id);
    // The data-plane tunnel is multiplexed on the control session (stream 2);
    // no separate connection to start here.
    return true;
}

static bool connect_preferred_vm_with_gate_held(uint32_t session_generation) {
    vm_info_t vms[VM_API_MAX_VMS];
    int count = fetch_vms_with_refresh_with_gate_held(vms, VM_API_MAX_VMS);
    if (count <= 0) return false;
    if (session_generation != 0
        && !link_pairing_provisioning_session_valid(session_generation)) {
        vm_list_free(vms, count);
        return false;
    }

    char preferred[256] = {0};
    config_get_str("vm_url", preferred, sizeof(preferred));

    const vm_info_t *target = NULL;
    if (preferred[0]) {
        target = vm_find_by_url(vms, count, preferred);
    }
    if (!target) target = vm_find_default(vms, count);
    if (!target) {
        vm_list_free(vms, count);
        return false;
    }
    const char *name = (target->vm_name && *target->vm_name)
                       ? target->vm_name : target->vm_url;
    ESP_LOGI(TAG, "connecting to VM %s", name);
    ui_set_vm(name);
    bool ok = connect_vm_target(target);
    vm_list_free(vms, count);
    return ok;
}

static void finish_vm_auth_refresh_task(void) {
    auth_lock_take();
    s_vm_auth_refresh_pending = false;
    auth_lock_give();
}

static void vm_auth_refresh_task(void *arg) {
    (void)arg;

    bool have_operation_gate = false;
    if (s_operation_gate) {
        have_operation_gate = operation_gate_take(0, "VM credential refresh");
        if (!have_operation_gate) {
            ESP_LOGI(TAG, "skipping VM credential refresh; another operation is active");
            finish_vm_auth_refresh_task();
            stack_monitor_record(NULL);
            vTaskDelete(NULL);
            return;
        }
    }

    ESP_LOGI(TAG, "refreshing VM credentials and reconnecting");
    if (wifi_mgr_is_connected() && config_is_provisioned()) {
        if (!connect_preferred_vm_with_gate_held(0)) {
            ESP_LOGW(TAG, "VM credential refresh or reconnect failed");
        }
    } else {
        ESP_LOGW(TAG, "cannot refresh VM credentials without WiFi and pairing");
    }

    if (have_operation_gate) {
        operation_gate_give();
    }
    finish_vm_auth_refresh_task();
    stack_monitor_record(NULL);
    vTaskDelete(NULL);
}

static void schedule_vm_auth_refresh(void) {
    int64_t now = esp_timer_get_time();
    auth_lock_take();
    if (s_vm_auth_refresh_pending) {
        auth_lock_give();
        return;
    }
    if (s_last_vm_auth_refresh_attempt_us
        && (now - s_last_vm_auth_refresh_attempt_us) < s_vm_auth_refresh_interval_us) {
        auth_lock_give();
        return;
    }

    s_vm_auth_refresh_pending = true;
    s_last_vm_auth_refresh_attempt_us = now;
    auth_lock_give();

    if (xTaskCreate(vm_auth_refresh_task, "vm_auth_rfsh", 8192, NULL, 4, NULL) != pdPASS) {
        auth_lock_take();
        s_vm_auth_refresh_pending = false;
        auth_lock_give();
        ESP_LOGE(TAG, "failed to start VM credential refresh task");
    }
}

// ---- BLE callbacks ---------------------------------------------------------

static void ble_ota_status(const ota_event_t *ev, void *user);

static bool start_wifi_join_ota_if_requested(const char *url, bool force,
                                             uint32_t session_generation) {
    // A client-supplied update must not interrupt setup when OTA is disabled,
    // nor on a Muse Gadget, which updates over Bluetooth (ota.h).
    if (!url || !*url) return false;
    if (ota_wifi_refused()) {
        ota_log_refusal("Link setup's ota_url", url, NULL);
        return false;
    }
    if (!ota_is_enabled()) return false;
    if (!wifi_mgr_is_connected()) {
        if (session_generation != 0) {
            ble_server_send_pairing_status("ota_wifi_required", session_generation);
        } else {
            ble_server_send_status("ota_wifi_required");
        }
        return true;
    }

    ESP_LOGI(TAG, "BLE WiFi-join OTA requested (force=%d)", force);
    if (session_generation != 0) {
        ble_server_send_pairing_status("ota_starting", session_generation);
        if (!require_provisioning_pairing_session(session_generation)) return true;
    } else {
        ble_server_send_status("ota_starting");
    }
    ui_set_status("ota_starting");
    ota_start(url, force, ble_ota_status, (void *)(uintptr_t)session_generation);
    return true;
}

// Save and apply the endpoints setup sent. on_provision calls this only once
// that setup's credentials are stored, so hosts are saved only with stored
// credentials and refused ones never bring in new hosts. A failure here wipes
// the credentials and any hosts saved (setup_fail_for_session).
static bool save_setup_endpoints(const char *api_url, const char *api_url_v2,
                                 const char *noise_host) {
    // Only older firmware reads api_url. Keep it current so a device flashed
    // back to that firmware still reaches the API it was paired with.
    bool api_saved = api_url && *api_url
        ? config_set_str("api_url", api_url) : config_erase_key("api_url");
    bool api_v2_saved = api_url_v2 && *api_url_v2
        ? config_set_str("api_url_v2", api_url_v2) : config_erase_key("api_url_v2");
    bool noise_saved = noise_host && *noise_host
        ? config_set_str("noise_host", noise_host) : config_erase_key("noise_host");
    if (!api_saved || !api_v2_saved || !noise_saved) return false;
    vm_api_set_base_url(api_url_v2);
    noise_ctrl_set_host(noise_host);
    return true;
}
#if CONFIG_MUSE_GADGET_BLE_AUDIO
// Token-only provisioning on a gadget (no ssid): the token pair, the proof
// key and both setup markers in one commit under this provisioning session,
// auth_ok only once that commit holds, and no Wi-Fi, VM or wifi_* status.
static void provision_token_only_with_gate_held(const char *access_token,
                                                const char *refresh_token,
                                                const char *username,
                                                const char *api_url,
                                                const char *api_url_v2,
                                                const char *noise_host,
                                                uint32_t session_generation) {
    setup_stage_set("auth");
    if (link_pairing_wifi_mode() != LINK_WIFI_NONE) {
        // Kept for a device that joins Wi-Fi later, as the Wi-Fi path does.
        if (!save_setup_endpoints(api_url, api_url_v2, noise_host)) {
            setup_fail_for_session("storage", "error_storage", session_generation);
            return;
        }
        auth_lock_take();
        store_pairing_username_unlocked(username);
        auth_lock_give();
    }
    if (!require_provisioning_pairing_session(session_generation)) return;
    bool again = config_reprovision_open();
    bool ok = gadget_commit_prepare(true, access_token, refresh_token)
              && link_pairing_commit_provisioning(session_generation, commit_setup);
    bool attempted = s_gadget_commit.attempted || !s_gadget_commit.have_key;
    gadget_commit_clear();
    if (!ok) {
        // A commit that ran (or a key that couldn't be derived) is a storage
        // failure; a session that went away first is a pairing one.
        setup_fail_for_session(attempted ? "storage" : "pairing",
                               attempted ? "error_storage" : "auth_failed",
                               session_generation);
        return;
    }
    s_consumed_session = session_generation;
    auth_lock_take();
    note_access_token_fresh();
    auth_lock_give();
    ESP_LOGI(TAG, "token-only setup %s (access %u B, refresh %u B); Wi-Fi skipped",
             again ? "replaced the old one" : "stored",
             (unsigned)strlen(access_token), (unsigned)strlen(refresh_token));
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE && CONFIG_MUSE_ENABLED
    if (again) {
        // A VM session still runs on the old access token: Muse's session
        // keeper reconnects with the new pair.
        disconnect_vm_transports();
    }
#endif
    setup_stage_set("done");
    ui_set_status("auth_ok");
    led_status_set_state(LED_STATE_AUTH_OK);
    mg_glue_setup_changed();   // also drops a token proof made with the old key
    session_tokens_release();  // the old setup's device session has ended
    ble_server_send_pairing_status("auth_ok", session_generation);
    // Link setup advertising stops; musegadgets advertising goes on.
    stop_setup_ble("token-only provision");
}
#endif

static void on_provision(const char *ssid, const char *password,
                         const char *access_token,
                         const char *refresh_token,
                         const char *username,
                         const char *ota_url,
                         bool ota_force,
                         const char *api_url,
                         const char *api_url_v2,
                         const char *noise_host,
                         const network_proxy_config_t *proxy,
                         uint32_t session_generation) {
    if (session_generation == 0) return;
    if (!operation_gate_take(0, "BLE provision")) {
        ble_server_send_pairing_status("error_operation_in_progress", session_generation);
        return;
    }
    // A queued callback may be stale before it ever owned the operation gate.
    // It has no partial state to roll back and must not erase a later setup.
    if (!link_pairing_provisioning_session_valid(session_generation)) goto done;

#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // A set-up gadget being set up again (protocols/README.md, Gadget setup
    // v2) needs a session of its own: one whose provisioning already
    // committed is refused, as on the Zephyr gadget, and the app starts over
    // with a new hello and press. A failed attempt committed nothing, so its
    // session may try again (after wifi_failed, say).
    if (session_generation == s_consumed_session) {
        ESP_LOGW(TAG, "provision_v2 on a session that already set the gadget up: refused");
        ble_server_send_pairing_status("error_pairing_confirm_required", session_generation);
        goto done;
    }
    // The old setup is kept aside until the commit, so a failure, an
    // abandoned session or a power loss before it leaves the device set up
    // as it was (config_store.h, re-provisioning journal).
    bool reprovisioning = config_setup_complete();
    if (reprovisioning && !reprovision_begin_holding_session_tokens()) {
        ble_server_send_pairing_status("error_storage", session_generation);
        ble_server_disconnect_pairing_session(session_generation);
        goto done;
    }
    if (reprovisioning) {
        ESP_LOGI(TAG, "setting a set-up gadget up again; the old setup stays until the commit");
    }
#endif

#if CONFIG_MUSE_GADGET_BLE_STANDALONE
    // wifi "none": ble_server.c refuses any request with an ssid, and the
    // Wi-Fi path below stays out of this build.
    (void)ssid;
    (void)password;
    (void)ota_url;
    (void)ota_force;
    provision_token_only_with_gate_held(access_token, refresh_token, username,
                                        api_url, api_url_v2, noise_host,
                                        session_generation);
#else
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // ble_server.c passes no ssid only for a gadget's token-only request.
    if (!*ssid && link_pairing_wifi_mode() != LINK_WIFI_REQUIRED) {
        provision_token_only_with_gate_held(access_token, refresh_token, username,
                                            api_url, api_url_v2, noise_host,
                                            session_generation);
        goto done;
    }
#endif

    setup_stage_set("wifi");
    ble_server_send_pairing_status("wifi_connecting", session_generation);
    if (!require_provisioning_pairing_session(session_generation)) goto done;
    ui_set_status("wifi_connecting");
    led_status_set_state(LED_STATE_WIFI_CONNECTING);
    if (!wifi_mgr_connect(ssid, password, WIFI_CONNECT_TIMEOUT_MS)) {
        setup_fail_for_session("wifi", "wifi_failed", session_generation);
        goto done;
    }
    if (!require_provisioning_pairing_session(session_generation)) goto done;

    ble_server_send_pairing_status("wifi_connected", session_generation);
    if (!require_provisioning_pairing_session(session_generation)) goto done;
    ui_set_wifi(ssid);
    ui_set_status("wifi_connected");
    led_status_set_state(LED_STATE_WIFI_CONNECTED);
    remember_joined_wifi(ssid, password);
    if (proxy) {
        if (!wifi_known_set_proxy(ssid, proxy)) {
            setup_fail_for_session("storage", "error_storage", session_generation);
            goto done;
        }
        network_proxy_set_active(proxy);
    }
    persist_connected_wifi_channel();
    config_erase_key("vm_url");

    if (!require_provisioning_pairing_session(session_generation)) goto done;
    setup_stage_set("auth");
    if (!accept_pairing_credentials(access_token, refresh_token, username)) {
        setup_fail_for_session("auth", "auth_failed", session_generation);
        goto done;
    }
    if (!save_setup_endpoints(api_url, api_url_v2, noise_host)) {
        setup_fail_for_session("storage", "error_storage", session_generation);
        goto done;
    }

    if (!require_provisioning_pairing_session(session_generation)) goto done;
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // An update would restart the device with its journal open, undoing the
    // new setup: setting a set-up gadget up again ignores ota_url.
    if (!reprovisioning && start_wifi_join_ota_if_requested(ota_url, ota_force, session_generation)) {
        goto done;
    }
#else
    if (start_wifi_join_ota_if_requested(ota_url, ota_force, session_generation)) {
        goto done;
    }
#endif

    if (!require_provisioning_pairing_session(session_generation)) goto done;
#if !PAIR_THEN_RESTART
    setup_stage_set("vm");
    // The new tokens are for the id this setup offered: register with it.
    // Until the commit it isn't the id in use; done: puts that back if the
    // setup fails.
    noise_ctrl_set_node_id(identity_setup_node_id());
    if (!connect_preferred_vm_with_gate_held(session_generation)) {
        setup_fail_for_session("vm", "auth_failed", session_generation);
        goto done;
    }
#endif

    if (!require_provisioning_pairing_session(session_generation)) goto done;
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // A gadget commits before auth_ok, as token-only provisioning does: the
    // proof key (from the token as provisioned) with the setup marker, and
    // the end of a re-provisioning journal. auth_ok only once that holds.
    bool prepared = gadget_commit_prepare(false, access_token, refresh_token);
    bool completed = prepared && link_pairing_commit_provisioning(session_generation, commit_setup);
    bool attempted = s_gadget_commit.attempted || !s_gadget_commit.have_key;
    gadget_commit_clear();
    if (!completed) {
        setup_fail_for_session(attempted ? "storage" : "pairing",
                               attempted ? "error_storage" : "auth_failed",
                               session_generation);
        goto done;
    }
    s_consumed_session = session_generation;
    setup_stage_set("done");
    ui_set_status("auth_ok");
    led_status_set_state(LED_STATE_AUTH_OK);
    mg_glue_setup_changed();
    session_tokens_release();  // the old setup's device session has ended
    ble_server_send_pairing_status("auth_ok", session_generation);
    stop_setup_ble("provision");
    (void)complete_setup_and_stop_ble;   // the flow without gadget support
#else
    setup_stage_set("done");
    ble_server_send_pairing_status("auth_ok", session_generation);
    if (!require_provisioning_pairing_session(session_generation)) goto done;
    ui_set_status("auth_ok");
    led_status_set_state(LED_STATE_AUTH_OK);
    bool completed = complete_setup_and_stop_ble("provision", session_generation);
    if (!completed) {
        setup_fail_for_session("storage", "error_storage", session_generation);
        goto done;
    }
#endif
#if PAIR_THEN_RESTART
    ESP_LOGI(TAG, "paired; restarting to connect without BLE");
    vTaskDelay(pdMS_TO_TICKS(2000));  // let auth_ok reach the phone
    if (xTaskCreate(restart_task, "restart", 2048, NULL, 3, NULL) != pdPASS) {
        muse_restart(MUSE_RESTART_SETUP);
    }
#endif
#endif  // !CONFIG_MUSE_GADGET_BLE_STANDALONE

done:
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE && !PAIR_THEN_RESTART
    noise_ctrl_set_node_id(identity_node_id());   // the id in use, set up or not
#endif
    operation_gate_give();
}

static bool send_cached_scan_to_client(void) {
    uint32_t session_generation = link_pairing_session_generation();
    if (!link_pairing_session_confirmed()) return false;

    wifi_scan_entry_t scan[MAX_SCAN_RESULTS];
    int n = wifi_mgr_get_cached_scan(scan, MAX_SCAN_RESULTS);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "wifi_scan_result");
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "ssid", scan[i].ssid);
        cJSON_AddNumberToObject(e, "rssi", scan[i].rssi);
        cJSON_AddBoolToObject(e, "secure", scan[i].auth_mode != 0);
        cJSON_AddItemToArray(arr, e);
    }
    cJSON_AddItemToObject(root, "networks", arr);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return false;

    bool sent = ble_server_send_encrypted_json(json, session_generation);
    free(json);
    return sent;
}

static bool send_cached_scan_or_error(void) {
    if (!send_cached_scan_to_client()) {
        ble_server_send_status("error_encryption_required");
        return false;
    }
    return true;
}

static void scan_refresh_task(void *arg) {
    int total = wifi_mgr_scan_and_merge_cache();
    unsigned completed_flags = atomic_exchange_explicit(
        &s_scan_refresh_flags, 0, memory_order_acq_rel);
    if (total > 0) {
        ESP_LOGI(TAG, "scan refresh complete: %d cached", total);
        if (completed_flags & SCAN_REFRESH_REPLY_PENDING) {
            (void)send_cached_scan_to_client();
        }
    } else {
        ESP_LOGI(TAG, "scan refresh cancelled or unavailable");
    }
    heap_snapshot("after wifi_scan");
    stack_monitor_record(NULL);
    helper_task_delete(NULL);
}

static bool schedule_scan_refresh(bool reply_requested, bool *joined) {
    unsigned requested_flags = SCAN_REFRESH_RUNNING;
    if (reply_requested) requested_flags |= SCAN_REFRESH_REPLY_PENDING;

    unsigned previous_flags = atomic_fetch_or_explicit(
        &s_scan_refresh_flags, requested_flags, memory_order_acq_rel);
    bool already_running = (previous_flags & SCAN_REFRESH_RUNNING) != 0;
    if (joined) *joined = already_running;
    if (already_running) {
        if (reply_requested) {
            ESP_LOGI(TAG, "scan command joined active scan");
        }
        return true;
    }

    if (helper_task_create(scan_refresh_task, "scan_rfsh", 4096, NULL, 4, NULL)
        != pdPASS) {
        atomic_store_explicit(&s_scan_refresh_flags, 0, memory_order_release);
        ESP_LOGE(TAG, "failed to start wifi scan task");
        return false;
    }
    return true;
}

static void on_wifi_scan(void) {
    if (!link_pairing_session_confirmed()) {
        (void)send_cached_scan_or_error();
        return;
    }

    // Join an active boot scan; otherwise return the current cache and start a
    // refresh. A joined request receives the completed scan instead of an empty list.
    ESP_LOGI(TAG, "scan command received");
    bool joined = false;
    bool scheduled = schedule_scan_refresh(true, &joined);
    if (!joined) {
        (void)send_cached_scan_or_error();
    }
    if (!scheduled) {
        ESP_LOGW(TAG, "wifi scan refresh unavailable");
    }
}

static void set_vm_with_gate_held(const char *url) {
#if CONFIG_MUSE_WASM_APPS
    muse_apps_vm_changed();  // an app the last VM ran doesn't act on the next one
#endif
    ble_server_send_status("vm_switching");
    ui_set_status("vm_switching");
    led_status_set_state(LED_STATE_VM_SWITCHING);
    vm_info_t vms[VM_API_MAX_VMS];
    int count = fetch_vms_with_refresh_with_gate_held(vms, VM_API_MAX_VMS);
    if (count <= 0) {
        ble_server_send_status("vm_failed");
        ui_set_status("vm_failed");
        led_status_set_state(LED_STATE_ERROR);
        goto done;
    }
    const vm_info_t *target = vm_find_by_url(vms, count, url);
    if (!target) {
        ESP_LOGE(TAG, "VM not found: %s", url);
        vm_list_free(vms, count);
        ble_server_send_status("vm_failed");
        ui_set_status("vm_failed");
        led_status_set_state(LED_STATE_ERROR);
        goto done;
    }
    config_set_str("vm_url", url);
    const char *name = (target->vm_name && *target->vm_name) ? target->vm_name : target->vm_url;
    ui_set_vm(name);
    if (!connect_vm_target(target)) {
        vm_list_free(vms, count);
        ble_server_send_status("vm_failed");
        ui_set_status("vm_failed");
        led_status_set_state(LED_STATE_ERROR);
        goto done;
    }
    vm_list_free(vms, count);
    ble_server_send_status("vm_ok");
    ui_set_status("vm_ok");
    led_status_set_state(LED_STATE_VM_OK);

done:
    return;
}

static void finish_setup_reset_with_gate_held(void) {
    setup_window_lock_take();
    advance_confirm_generation_locked();
    setup_window_lock_give();
    ui_set_status("unpaired");
    led_status_set_state(LED_STATE_UNPAIRED);
    ble_server_send_status("unpaired");
    link_pairing_reset();
#if CONFIG_MUSE_WASM_APPS
    muse_apps_forget_all();  // the next owner doesn't get the last one's apps
#endif
}

static bool reset_setup_with_gate_held(const char *source,
                                       setup_reset_scope_t scope) {
    ESP_LOGI(TAG, "%s - reset setup", source);
    setup_stage_set("reset");
    if (!setup_wipe_to_clean(scope)) {
        ESP_LOGE(TAG, "%s - setup deletion failed; reset aborted", source);
        ui_set_status("error_storage");
        led_status_set_state(LED_STATE_ERROR);
        ble_server_send_status("error_storage");
        return false;
    }
    passcode_forget("setup reset");
    if (!forget_owner_links()) {
        ESP_LOGE(TAG, "%s - the hand-set Muse token wasn't erased; reset not complete", source);
        ui_set_status("error_storage");
        led_status_set_state(LED_STATE_ERROR);
        ble_server_send_status("error_storage");
        return false;
    }
#if CONFIG_HOMEHUB_ERROR_REPORT
    // A factory reset forgets everything, and the device may change hands.
    // The wipe has stopped the control task, so nothing is sending it.
    if (scope == SETUP_RESET_FORGET_WIFI) error_report_discard();
#endif
    finish_setup_reset_with_gate_held();
    return true;
}

static void on_unpair(void) {
    if (!operation_gate_take(0, "BLE unpair")) {
        ble_server_send_status("error_operation_in_progress");
        return;
    }
    if (!reset_setup_with_gate_held("BLE unpair", SETUP_RESET_KEEP_WIFI)) {
        operation_gate_give();
        return;
    }

    // The encrypted session was erased by the reset, so do not leave mobile on
    // a connected-but-unusable GATT link. Disconnect cleanup resumes advertising.
    if (ble_server_has_connection()) {
        ble_server_disconnect_client();
    } else {
        open_setup_window("BLE unpair");
    }
    operation_gate_give();
}

static void on_get_device_info(void) {
    const esp_app_desc_t *desc = esp_app_get_description();
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "device_info");
    // The id a setup on this connection would take.
    cJSON_AddStringToObject(root, "node_id", identity_setup_node_id());
    cJSON_AddStringToObject(root, "version", desc ? desc->version : "unknown");
    link_pairing_add_device_info(root);
    char build_sha[17] = {0};
    if (desc) {
        for (int i = 0; i < 8; i++) {
            snprintf(build_sha + i * 2, 3, "%02x", desc->app_elf_sha256[i]);
        }
    }
    cJSON_AddStringToObject(root, "build_sha", build_sha);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json) {
        ble_server_send_chunked(json);
        free(json);
    }
}

static void ble_ota_status(const ota_event_t *ev, void *user) {
    uint32_t session_generation = (uint32_t)(uintptr_t)user;
    const char *status;
    switch (ev->result) {
        case OTA_RESULT_APPLIED:
            status = "ota_applied";
            break;
        case OTA_RESULT_SKIPPED:
        case OTA_RESULT_UNSUPPORTED:
            status = "ota_skipped";
            break;
        case OTA_RESULT_REFUSED:
        case OTA_RESULT_FAILED:
        default:
            status = "ota_failed";
            break;
    }
    if (session_generation != 0) {
        ble_server_send_pairing_status(status, session_generation);
    } else {
        ble_server_send_status(status);
    }
    setup_window_lock_take();
    if (session_generation == 0 || link_pairing_session_is_current(session_generation)) {
        ui_set_status(status);
        if (ev->result != OTA_RESULT_APPLIED && ev->result != OTA_RESULT_SKIPPED
            && ev->result != OTA_RESULT_UNSUPPORTED) {
            led_status_set_state(LED_STATE_ERROR);
        }
    }
    setup_window_lock_give();
}

static void on_ble_ota(const char *url, bool force) {
    if (ota_wifi_refused()) {   // a Muse Gadget updates over Bluetooth (ota.h)
        ota_log_refusal("Link's device.ota", url, NULL);
        ble_server_send_status("ota_skipped");
        ui_set_status("ota_skipped");
        return;
    }
    if (!ota_is_enabled()) {
        ble_server_send_status("ota_skipped");
        ui_set_status("ota_skipped");
        return;
    }
    if (!url || !*url) {
        ble_server_send_status("error_missing_url");
        return;
    }
    if (!wifi_mgr_is_connected()) {
        ble_server_send_status("ota_wifi_required");
        return;
    }
    ESP_LOGI(TAG, "BLE OTA requested (force=%d)", force);
    ble_server_send_status("ota_starting");
    ui_set_status("ota_starting");
    ota_start(url, force, ble_ota_status, NULL);
}

#if CONFIG_HOMEHUB_TUNNEL
// ---- Network discovery task ------------------------------------------------

typedef struct {
    noise_ctrl_session_generation_t session_generation;
    char request_id[64];
    cJSON *params;
} discover_task_args_t;

// One scan at a time: a second scan's mDNS socket on 5353 would take the
// replies meant for the first.
static atomic_bool s_discover_running = ATOMIC_VAR_INIT(false);

static bool discover_try_begin(void) {
    return !atomic_exchange_explicit(&s_discover_running, true, memory_order_acq_rel);
}

static void discover_end(void) {
    atomic_store_explicit(&s_discover_running, false, memory_order_release);
}

static void discover_task(void *arg) {
    discover_task_args_t *args = (discover_task_args_t *)arg;
    ESP_LOGI(TAG, "starting network discovery scan");
    cJSON *result = net_discovery_run(args->params);
    // The scan's sockets are closed: a scan sent once this result arrives can run.
    discover_end();
    cJSON *wrapper = result ? cJSON_CreateObject() : NULL;
    if (!wrapper || !cJSON_AddBoolToObject(wrapper, "ok", true)
        || !cJSON_AddItemToObject(wrapper, "payload", result)) {
        // Out of memory. Answer anyway, so the Muse isn't left waiting out
        // the command's timeout.
        ESP_LOGW(TAG, "network discovery ran out of memory");
        cJSON_Delete(wrapper);
        cJSON_Delete(result);
        wrapper = cJSON_CreateObject();
        cJSON *failure = cJSON_AddObjectToObject(wrapper, "error");
        if (!cJSON_AddBoolToObject(wrapper, "ok", false)
            || !cJSON_AddStringToObject(failure, "code", "out_of_memory")
            || !cJSON_AddStringToObject(failure, "message",
                                        "not enough memory for the discovery results")) {
            cJSON_Delete(wrapper);
            wrapper = NULL;
        }
    }
    noise_ctrl_send_command_result(
        args->session_generation, args->request_id, wrapper);
    if (args->params) cJSON_Delete(args->params);
    free(args);
    stack_monitor_record(NULL);
    vTaskDeleteWithCaps(NULL);
}

// The scan's 8 KB stack in PSRAM where there is any: in internal RAM it was the
// largest part of the scan's peak. The task writes no flash.
static bool start_discover_task(discover_task_args_t *args) {
    return xTaskCreateWithCaps(discover_task, "discover", 8192, args, 4, NULL,
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS
        || xTaskCreateWithCaps(discover_task, "discover", 8192, args, 4, NULL,
                               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) == pdPASS;
}
#endif

#if CONFIG_HOMEHUB_DISPLAY_COMMANDS
// ---- Image download ----------------------------------------------------------

typedef struct {
    noise_ctrl_session_generation_t session_generation;
    char request_id[64];
} draw_url_ctx_t;

static void draw_url_done(const image_fetch_result_t *r, void *user) {
    draw_url_ctx_t *ctx = user;
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", r->ok);
    if (r->ok) {
        cJSON *payload = cJSON_AddObjectToObject(result, "payload");
        cJSON_AddStringToObject(payload, "format", r->format);
        cJSON_AddNumberToObject(payload, "width", r->width);
        cJSON_AddNumberToObject(payload, "height", r->height);
        cJSON_AddNumberToObject(payload, "scale", r->scale);
        cJSON_AddNumberToObject(payload, "bytes", (double)r->bytes);
        cJSON_AddNumberToObject(payload, "ms", r->ms);
#if CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C
        if (r->format && !strcmp(r->format, "dashboard")) {
            cJSON_AddBoolToObject(payload, "cached", r->dashboard_cached);
            cJSON_AddBoolToObject(payload, "unchanged", r->dashboard_unchanged);
        }
        if (r->has_item_count) cJSON_AddNumberToObject(payload, "item_count", r->item_count);
        if (r->text_page) {
            cJSON_AddNumberToObject(payload, "page", r->text_page);
            cJSON_AddNumberToObject(payload, "pages", r->text_pages);
        }
        if (r->tf_page) {
            cJSON_AddNumberToObject(payload, "page", r->tf_page);
            cJSON_AddBoolToObject(payload, "more", r->tf_more);
        }
#endif
    } else {
        cJSON *error = cJSON_AddObjectToObject(result, "error");
        cJSON_AddStringToObject(error, "code", r->code);
        cJSON_AddStringToObject(error, "message", r->message);
    }
    noise_ctrl_send_command_result(ctx->session_generation, ctx->request_id, result);
    free(ctx);
}
#endif

#if CONFIG_MUSE_WATCHER_CAMERA || CONFIG_MUSE_P4_CSI_CAMERA || CONFIG_MUSE_MOSAICO_CAMERA
typedef struct {
    noise_ctrl_session_generation_t session_generation;
    char request_id[64];
} watcher_camera_task_args_t;

// Camera output goes only to a central that
// passed this connection's token proof. Over the BLE device session (its
// hello already needs a matching proof) the frame goes only while the proof
// still holds: a failed re-proof on a plain session keeps the session but not
// the camera. Wi-Fi builds send it on the gadget's own Noise session to its
// VM, through no central.
static bool camera_output_ok(void) {
#if CONFIG_MUSE_GADGET_BLE_SESSION
    return mg_ble_output_ok();
#else
    return true;
#endif
}

static void watcher_camera_capture_task(void *arg) {
    watcher_camera_task_args_t *args = arg;
    char *image = NULL;
    const char *error = NULL;
    cJSON *result = cJSON_CreateObject();
    bool ok = camera_capture_base64(&image, &error);
    if (ok && !camera_output_ok()) {
        // The proof went while the camera ran: the frame is discarded unsent.
        ok = false;
        free(image);
        image = NULL;
        error = "camera output needs this connection's token proof";
    }
    cJSON_AddBoolToObject(result, "ok", ok);
    if (ok) {
        cJSON *payload = cJSON_AddObjectToObject(result, "payload");
        cJSON_AddStringToObject(payload, "format", "jpeg-base64");
        cJSON_AddStringToObject(payload, "data_base64", image);
    } else {
        cJSON *failure = cJSON_AddObjectToObject(result, "error");
        cJSON_AddStringToObject(failure, "code", "camera_capture_failed");
        cJSON_AddStringToObject(failure, "message", error ? error : "camera capture failed");
    }
    free(image);
    noise_ctrl_send_command_result(args->session_generation, args->request_id, result);
    free(args);
    stack_monitor_record(NULL);
    vTaskDeleteWithCaps(NULL);
}
#endif

// ---- WebSocket command callbacks -------------------------------------------

typedef enum {
    WS_CONTROL_SET_VM,
    WS_CONTROL_RESET_VM,
    WS_CONTROL_UNPAIR,
} ws_control_action_t;

typedef struct {
    ws_control_action_t action;
    char *url;
    bool setup_credentials_cleared;
} ws_control_args_t;

static const char *ws_control_action_name(ws_control_action_t action) {
    switch (action) {
        case WS_CONTROL_SET_VM: return "device.set_vm";
        case WS_CONTROL_RESET_VM: return "device.reset_vm";
        case WS_CONTROL_UNPAIR: return "device.unpair";
        default: return "unknown";
    }
}

static cJSON *command_ok_accepted(void) {
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddBoolToObject(result, "accepted", true);
    return result;
}

static cJSON *command_error(const char *code, const char *message) {
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", false);
    cJSON *error = cJSON_CreateObject();
    cJSON_AddStringToObject(error, "code", code);
    cJSON_AddStringToObject(error, "message", message);
    cJSON_AddItemToObject(result, "error", error);
    return result;
}

static char *json_strdup_string(cJSON *params, const char *key) {
    cJSON *item = params ? cJSON_GetObjectItem(params, key) : NULL;
    if (!cJSON_IsString(item) || !item->valuestring || !*item->valuestring) {
        return NULL;
    }
    return strdup(item->valuestring);
}

static void free_ws_control_args(ws_control_args_t *args) {
    if (!args) return;
    free(args->url);
    free(args);
}

static void finish_precleared_setup_reset_with_gate_held(const char *source) {
    ESP_LOGI(TAG, "%s - finish verified setup reset", source);
    setup_stage_set("reset");
    setup_disconnect_to_clean();
    passcode_forget(source);   // the pairing's erase was verified before this ran
    finish_setup_reset_with_gate_held();
}

static void restart_after_setup_reset(void) {
    if (xTaskCreate(restart_task, "restart", 2048, NULL, 3, NULL) != pdPASS) {
        stack_monitor_record(NULL);
        muse_restart(MUSE_RESTART_SETUP);
    }
}

// setup_gen (optional): reset only if no setup committed since it was read.
// answer (optional) hears the result before any restart. restart false: a
// success leaves the restart to the caller, the operation gate still held for it.
static bool reset_setup_checked(const char *source, setup_reset_scope_t scope,
                                const unsigned *setup_gen,
                                void (*answer)(bool erased), bool restart) {
    if (!operation_gate_take(portMAX_DELAY, source)) {
        ESP_LOGE(TAG, "%s could not acquire the setup operation gate", source);
        if (answer) answer(false);
        return false;
    }
    if (setup_gen
        && *setup_gen != atomic_load_explicit(&s_setup_gen, memory_order_acquire)) {
        ESP_LOGW(TAG, "%s dropped: the gadget was set up again since", source);
        operation_gate_give();
        if (answer) answer(false);
        return false;
    }
    bool reset = reset_setup_with_gate_held(source, scope);
    if (!reset) {
        operation_gate_give();
        if (answer) answer(false);
        return false;
    }
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // A factory reset also puts the remembered audio settings (7, 13, 14)
    // back to SBC / 16000 / 32 (mgcommands.h).
    mg_glue_settings_reset();
#endif
#if CONFIG_MUSE_ENABLED
    // ...and turns Developer mode off.
    muse_settings_factory_reset();
#endif
    if (answer) answer(true);
    // Keep the gate reserved until reboot so no setup writer can recreate
    // credentials after the verified erase.
    if (restart) restart_after_setup_reset();
    return true;
}

static bool reset_setup_from_control(const char *source,
                                     setup_reset_scope_t scope) {
    return reset_setup_checked(source, scope, NULL, NULL, true);
}

static void reset_default_vm_with_gate_held(void) {
#if CONFIG_MUSE_WASM_APPS
    muse_apps_vm_changed();
#endif
    config_erase_key("vm_url");
    ble_server_send_status("vm_switching");
    ui_set_status("vm_switching");
    led_status_set_state(LED_STATE_VM_SWITCHING);
    if (connect_preferred_vm_with_gate_held(0)) {
        ble_server_send_status("vm_ok");
        ui_set_status("vm_ok");
        led_status_set_state(LED_STATE_VM_OK);
    } else {
        ble_server_send_status("vm_failed");
        ui_set_status("vm_failed");
        led_status_set_state(LED_STATE_ERROR);
    }
}

static void ws_control_task(void *arg) {
    ws_control_args_t *args = (ws_control_args_t *)arg;
    bool release_operation_gate = true;
    vTaskDelay(pdMS_TO_TICKS(300));
    ESP_LOGI(TAG, "running server command: %s",
             ws_control_action_name(args->action));

    switch (args->action) {
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
        case WS_CONTROL_SET_VM:
            set_vm_with_gate_held(args->url);
            break;
        case WS_CONTROL_RESET_VM:
            reset_default_vm_with_gate_held();
            break;
#else
        case WS_CONTROL_SET_VM:
        case WS_CONTROL_RESET_VM:
            break;   // never queued on a BLE-only gadget (on_ws_command)
#endif
        case WS_CONTROL_UNPAIR:
            if (args->setup_credentials_cleared) {
                finish_precleared_setup_reset_with_gate_held("server unpair");
                restart_after_setup_reset();
                release_operation_gate = false;
            } else {
                ESP_LOGE(TAG, "server unpair worker missing verified deletion state");
            }
            break;
    }

    if (release_operation_gate) operation_gate_give();
    free_ws_control_args(args);
    stack_monitor_record(NULL);
    vTaskDelete(NULL);
}

static cJSON *queue_ws_control(ws_control_action_t action, char *url) {
    if (!operation_gate_take(0, ws_control_action_name(action))) {
        free(url);
        return command_error("busy", "another operation is active");
    }

    ws_control_args_t *args = calloc(1, sizeof(*args));
    if (!args) {
        operation_gate_give();
        free(url);
        return command_error("out_of_memory", "failed to allocate command");
    }
    args->action = action;
    args->url = url;

    // The control result is the caller-visible success boundary. Delete and
    // read back setup credentials before returning ok/accepted. The operation
    // gate stays reserved across the worker handoff, so no setup writer can
    // recreate credentials before the delayed disconnect and reboot.
    if (action == WS_CONTROL_UNPAIR) {
        if (!clear_setup_credentials(SETUP_RESET_KEEP_WIFI)) {
            operation_gate_give();
            free_ws_control_args(args);
            return command_error("storage_error",
                                 "failed to clear setup credentials");
        }
        args->setup_credentials_cleared = true;
        if (!forget_owner_links()) {
            operation_gate_give();
            free_ws_control_args(args);
            return command_error("storage_error", "failed to clear the Muse server token");
        }
#if CONFIG_MUSE_WASM_APPS
        // Now, not after the worker's disconnect: a failed start below reboots first.
        muse_apps_forget_all();
#endif
    }

    if (xTaskCreate(ws_control_task, "ws_control", 8192, args, 4, NULL)
        != pdPASS) {
        if (args->setup_credentials_cleared) {
            // Keep the gate reserved until reboot after verified deletion.
            restart_after_setup_reset();
        } else {
            operation_gate_give();
        }
        free_ws_control_args(args);
        return command_error("out_of_memory", "failed to start command task");
    }

    ESP_LOGI(TAG, "accepted server command: %s",
             ws_control_action_name(action));
    return command_ok_accepted();
}

static cJSON *list_vms_command(void) {
    bool locked = false;
    if (s_operation_gate) {
        if (!operation_gate_take(0, "device.list_vms")) {
            return command_error("busy", "another operation is active");
        }
        locked = true;
    }

    vm_info_t vms[VM_API_MAX_VMS];
    int count = fetch_vms_with_refresh_with_gate_held(vms, VM_API_MAX_VMS);
    if (count <= 0) {
        if (locked) operation_gate_give();
        return command_error("fetch_failed", "failed to fetch VMs");
    }

    char current_url[256] = {0};
    config_get_str("vm_url", current_url, sizeof(current_url));

    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < count; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "vm_url", vms[i].vm_url ? vms[i].vm_url : "");
        cJSON_AddStringToObject(item, "vm_name", vms[i].vm_name ? vms[i].vm_name : "");
        cJSON_AddBoolToObject(item, "is_default", vms[i].is_default);
        bool is_current = current_url[0]
                          ? (vms[i].vm_url
                             && strcmp(current_url, vms[i].vm_url) == 0)
                          : vms[i].is_default;
        cJSON_AddBoolToObject(item, "is_current", is_current);
        cJSON_AddItemToArray(arr, item);
    }
    cJSON_AddItemToObject(result, "vms", arr);
    vm_list_free(vms, count);
    if (locked) operation_gate_give();
    return result;
}

#if CONFIG_HOMEHUB_SUPPORT_BUG_REPORT
static cJSON *bug_report_command(
    const char *request_id,
    noise_ctrl_session_generation_t session_generation) {
    cJSON *async = cJSON_CreateObject();
    if (!async || !cJSON_AddBoolToObject(async, "_async", true)) {
        cJSON_Delete(async);
        return command_error("out_of_memory", "failed to start bug report");
    }

    bug_report_start_status_t status = bug_report_start(
        request_id, session_generation);
    if (status == BUG_REPORT_START_ACCEPTED) return async;
    cJSON_Delete(async);

    switch (status) {
        case BUG_REPORT_START_INVALID_REQUEST_ID:
            return command_error("invalid_params", "request_id is invalid");
        case BUG_REPORT_START_INVALID_SESSION:
            return command_error("unavailable", "control session is unavailable");
        case BUG_REPORT_START_BUSY:
            return command_error("busy", "another bug report is active");
        case BUG_REPORT_START_TASK_UNAVAILABLE:
            return command_error(
                "unavailable", "bug report worker is unavailable");
        case BUG_REPORT_START_OUT_OF_MEMORY:
            return command_error("out_of_memory", "failed to start bug report");
        case BUG_REPORT_START_ACCEPTED:
        default:
            return command_error("internal", "failed to start bug report");
    }
}
#endif

#if CONFIG_HOMEHUB_NET_FORWARD
// An integer parameter from lo to hi.
static bool int_param(cJSON *params, const char *key, int lo, int hi, int *out) {
    cJSON *item = params ? cJSON_GetObjectItem(params, key) : NULL;
    if (!cJSON_IsNumber(item) || !(item->valuedouble >= lo && item->valuedouble <= hi)
        || item->valuedouble != (double)(int)item->valuedouble) {
        return false;
    }
    *out = (int)item->valuedouble;
    return true;
}

// net.forward (docs/home-link-network.md): a LAN port of this device to a VM
// port, for ttl_s seconds.
static cJSON *net_forward_command(cJSON *params) {
    cJSON *proto = params ? cJSON_GetObjectItem(params, "proto") : NULL;
    const char *name = cJSON_IsString(proto) ? proto->valuestring : NULL;
    if (!name || (strcmp(name, "udp") != 0 && strcmp(name, "tcp") != 0)) {
        return command_error("invalid_params", "proto must be \"udp\" or \"tcp\"");
    }
    int port, to_port, ttl_s;
    if (!int_param(params, "port", 1, 49151, &port)) {
        return command_error("invalid_params", "port must be an integer from 1 to 49151");
    }
    to_port = port;
    if (cJSON_GetObjectItem(params, "to_port")
        && !int_param(params, "to_port", 1, 65535, &to_port)) {
        return command_error("invalid_params", "to_port must be an integer from 1 to 65535");
    }
    if (!int_param(params, "ttl_s", 0, 3600, &ttl_s)) {
        return command_error("invalid_params", "ttl_s must be an integer from 0 to 3600");
    }
    // The whole result first: a forward is never left open behind a failure.
    cJSON *result = cJSON_CreateObject();
    cJSON *payload = cJSON_AddObjectToObject(result, "payload");
    cJSON *left = payload ? cJSON_AddNumberToObject(payload, "expires_in_s", 0) : NULL;
    if (!cJSON_AddBoolToObject(result, "ok", true) || !left
        || !cJSON_AddStringToObject(payload, "proto", name)
        || !cJSON_AddNumberToObject(payload, "port", port)
        || !cJSON_AddNumberToObject(payload, "to_port", to_port)) {
        cJSON_Delete(result);
        return command_error("out_of_memory", "failed to build the result");
    }
    const char *error = "failed";
    int seconds = tunnel_relay_forward(name[0] == 't', (uint16_t)port, (uint16_t)to_port,
                                       (uint32_t)ttl_s, &error);
    if (seconds < 0) {
        cJSON_Delete(result);
        return command_error("forward_failed", error);
    }
    cJSON_SetNumberValue(left, seconds);
    return result;
}
#endif

#if CONFIG_HOMEHUB_BLE_COMMANDS
// ---- BLE commands' hooks (main/ble_commands.c) ----

#endif  // CONFIG_HOMEHUB_BLE_COMMANDS

#if CONFIG_MUSE_WAKEWORD_ENABLE
/* Muse may only turn listening off. Turning it on is the device's own
 * choice (Settings, the quick menu, serial), so no remote command can make
 * the gadget start sending audio. */
static cJSON *wakeword_disable_command(void) {
    muse_wakeword_set_enabled(false);
    muse_wakeword_status_t st;
    muse_wakeword_status(&st);
    cJSON *result = cJSON_CreateObject();
    cJSON *payload = cJSON_CreateObject();
    if (!result || !payload) {
        cJSON_Delete(result);
        cJSON_Delete(payload);
        return command_error("out_of_memory", "failed to allocate wake word result");
    }
    cJSON_AddBoolToObject(payload, "enabled", st.enabled);
    cJSON_AddBoolToObject(payload, "listening", st.listening);
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddItemToObject(result, "payload", payload);
    return result;
}
#endif

// Runs on the session task (Wi-Fi's Noise session, or a BLE-only gadget's
// device session, mg_vm), whose stack is in PSRAM with
// CONFIG_MUSE_STACKS_IN_PSRAM: never map flash here (esp_ota_get_*_partition,
// esp_partition_mmap and the rest, muse_stack.h); hand that to a task with an
// internal stack, as bug.report does.
#if CONFIG_MUSE_BOOTGUARD_SAFE_LINK_QUIET
// SAFE mode on a build without musegadgets:
// the Link's commands are off (several reach Muse, which SAFE never starts);
// the VM management ones stay (they can take it back to setup), and
// device.health answers in noise_control.cpp.
static bool safe_mode_refuses(const char *command) {
    static const char *const kept[] = { "device.list_vms", "device.set_vm", "device.reset_vm", "device.unpair" };
    if (muse_bootguard_mode() != MUSE_BOOT_SAFE) return false;
    for (size_t i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
        if (strcmp(command, kept[i]) == 0) return false;
    }
    return true;
}
#endif

#if CONFIG_HOMEHUB_DISPLAY_COMMANDS && CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C
typedef struct {
    draw_url_ctx_t reply;
    bool dashboard;
    bool merge_weather;
    bool weather_preview;
    bool weather_summary_only;
    bool mail_preview;
    bool items_update;
    unsigned section;
    char items_updated[EPD420_DESK_UPDATED];
    epd420_mailbox_t *mailbox;
    union {
        epd420_card_t card;
        epd420_dashboard_t desk;
    };
} epd420_list_job_t;

static void epd420_list_task(void *arg) {
    epd420_list_job_t *job = arg;
    int64_t started = esp_timer_get_time();
    image_fetch_result_t result = {
        .code = "busy",
        .message = "the paper is refreshing",
        .format = job->items_update && job->section == EPD420_DESK_CONTENT ? "reader" :
                  (job->dashboard || job->merge_weather || job->items_update) ? "dashboard" :
                  job->card.weather ? (job->card.count ? "weather-card" : "clock-card") :
                  job->card.page ? "text-body" :
                  job->card.table ? "text-table" : "text-list",
        .width = 400,
        .height = 300,
        .scale = 1,
    };
    if (job->dashboard || job->merge_weather || job->items_update) {
        if (job->mailbox) {
            result.has_item_count = true;
            result.item_count = job->mailbox->count;
        }
        if (job->items_update) {
            result.ok = epd420_update_items(job->section, &job->mailbox, job->items_updated,
                                            &result.dashboard_cached, &result.dashboard_unchanged);
        } else if (job->merge_weather) {
            result.ok = epd420_dashboard_weather(&job->card, job->weather_preview,
                                                  &result.dashboard_cached, &result.dashboard_unchanged);
        } else {
            result.ok = epd420_dashboard_update(&job->desk, &job->mailbox, job->weather_summary_only,
                                                &result.dashboard_cached, &result.dashboard_unchanged);
        }
        if (result.ok) {
            ESP_LOGI(TAG, "native display: dashboard (cached=%d unchanged=%d)",
                     result.dashboard_cached, result.dashboard_unchanged);
        } else {
            result.code = "display_failed";
            result.message = "could not render the dashboard";
        }
    } else {
        unsigned requested = job->card.page ? job->card.page : 1;
        result.ok = epd420_present_card(&job->card, requested, &result.text_pages);
        result.text_page = (job->card.page || result.text_pages > 1) ? requested : 0;
        if (result.ok) {
            if (job->mail_preview && job->card.page == 1) {
                epd420_mailbox_cache_preview(job->card.title, job->card.body);
            }
            ESP_LOGI(TAG, "native display: %s", result.format);
        } else if (result.text_pages && requested > result.text_pages) {
            result.code = "invalid_page";
            result.message = "requested page is outside the email or document";
        } else {
            result.code = "display_failed";
            result.message = "could not refresh the text page";
        }
    }
    result.ms = (int)((esp_timer_get_time() - started) / 1000);
    free(job->mailbox);
    // The reply is the first member, so draw_url_done also frees the job.
    draw_url_done(&result, &job->reply);
    image_fetch_release();
    vTaskDelete(NULL);
}

static bool epd420_text_fits(const cJSON *value, size_t capacity, bool required) {
    return (!value && !required) ||
           (cJSON_IsString(value) && value->valuestring &&
            (!required || value->valuestring[0]) &&
            strnlen(value->valuestring, capacity) < capacity);
}

static cJSON *epd420_start_card(epd420_list_job_t *job, const char *request_id,
                              noise_ctrl_session_generation_t session_generation) {
    cJSON *reply = cJSON_CreateObject();
    if (!reply || !cJSON_AddBoolToObject(reply, "_async", true)) {
        free(job->mailbox);
        free(job);
        cJSON_Delete(reply);
        image_fetch_release();
        return command_error("out_of_memory", "could not prepare the display reply");
    }
    job->reply.session_generation = session_generation;
    strlcpy(job->reply.request_id, request_id, sizeof(job->reply.request_id));
    if (xTaskCreate(epd420_list_task, "epd_card", 4096, job, 4, NULL) != pdPASS) {
        free(job->mailbox);
        free(job);
        cJSON_Delete(reply);
        image_fetch_release();
        return command_error("out_of_memory", "could not start the display task");
    }
    return reply;
}

static bool epd420_parse_items(const cJSON *items, epd420_mailbox_t *mailbox, bool mail) {
    char *body_storage = (char *)(mailbox->items + cJSON_GetArraySize(items));
    const cJSON *row;
    cJSON_ArrayForEach(row, items) {
        const cJSON *subject = cJSON_GetObjectItemCaseSensitive(row, "subject");
        const cJSON *sender = cJSON_GetObjectItemCaseSensitive(row, "sender");
        const cJSON *date = cJSON_GetObjectItemCaseSensitive(row, "date");
        const cJSON *body = cJSON_GetObjectItemCaseSensitive(row, "body");
        const cJSON *truncated = cJSON_GetObjectItemCaseSensitive(row, "truncated");
        epd420_mail_item_t *item = &mailbox->items[mailbox->count];
        if (!cJSON_IsObject(row) ||
            !epd420_text_fits(subject, sizeof(item->subject), true) ||
            !epd420_text_fits(sender, sizeof(item->sender), mail) ||
            !epd420_text_fits(date, sizeof(item->date), false) ||
            !epd420_text_fits(body, EPD420_ITEM_BODY, true) ||
            (truncated && !cJSON_IsBool(truncated)) ||
            strpbrk(subject->valuestring, "\r\n") || (sender && strpbrk(sender->valuestring, "\r\n")) ||
            (date && strpbrk(date->valuestring, "\r\n")) ||
            !body->valuestring[strspn(body->valuestring, " \t\r\n")]) return false;
        strlcpy(item->subject, subject->valuestring, sizeof(item->subject));
        if (sender) strlcpy(item->sender, sender->valuestring, sizeof(item->sender));
        if (date) strlcpy(item->date, date->valuestring, sizeof(item->date));
        size_t bytes = strlen(body->valuestring) + 1;
        item->body = body_storage;
        memcpy(body_storage, body->valuestring, bytes);
        body_storage += bytes;
        item->truncated = cJSON_IsTrue(truncated);
        ++mailbox->count;
    }
    return true;
}

static const char *epd420_list_body(const cJSON *row) {
    const cJSON *detail = cJSON_GetObjectItemCaseSensitive(row, "detail");
    const cJSON *heading = cJSON_GetObjectItemCaseSensitive(row, "heading");
    if (cJSON_IsString(detail) && detail->valuestring[0]) return detail->valuestring;
    return cJSON_IsString(heading) ? heading->valuestring : "";
}

static epd420_mailbox_t *epd420_alloc_items(const cJSON *items, bool legacy) {
    size_t bodies = 0;
    const cJSON *row;
    cJSON_ArrayForEach(row, items) {
        const cJSON *body = cJSON_GetObjectItemCaseSensitive(row, "body");
        const char *text = legacy ? epd420_list_body(row) : cJSON_IsString(body) ? body->valuestring : "";
        bodies += strnlen(text, EPD420_ITEM_BODY) + 1;
    }
    return calloc(1, sizeof(epd420_mailbox_t) +
                     cJSON_GetArraySize(items) * sizeof(epd420_mail_item_t) + bodies);
}

static unsigned epd420_item_section(const cJSON *value) {
    if (!cJSON_IsString(value)) return EPD420_DESK_CONTENT;
    const char *name = value->valuestring;
    if (!strcmp(name, "mail")) return EPD420_DESK_MAIL;
    if (!strcmp(name, "agenda")) return EPD420_DESK_AGENDA;
    if (!strcmp(name, "tasks")) return EPD420_DESK_TASKS;
    if (!strcmp(name, "general")) return EPD420_DESK_CONTENT;
    return EPD420_DESK_CONTENT + 1;
}

static cJSON *epd420_show_items(cJSON *params, bool mailbox_only, const char *request_id,
                               noise_ctrl_session_generation_t session_generation) {
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(params, "items");
    const cJSON *section_value = cJSON_GetObjectItemCaseSensitive(params, "section");
    const cJSON *title = cJSON_GetObjectItemCaseSensitive(params, "title");
    const cJSON *updated = cJSON_GetObjectItemCaseSensitive(params, "updated");
    unsigned section = mailbox_only ? EPD420_DESK_MAIL : epd420_item_section(section_value);
    bool mail = section == EPD420_DESK_MAIL;
    if ((!mailbox_only && !cJSON_IsString(section_value)) || section > EPD420_DESK_CONTENT ||
        !cJSON_IsArray(items) || cJSON_GetArraySize(items) > (mail ? EPD420_MAIL_ITEMS : EPD420_READER_ITEMS) ||
        !epd420_text_fits(title, EPD420_CARD_TITLE, section == EPD420_DESK_CONTENT) ||
        !epd420_text_fits(updated, EPD420_DESK_UPDATED, false) ||
        (updated && strpbrk(updated->valuestring, "\r\n"))) {
        return command_error("invalid_params", "provide a valid section and up to 10 entries");
    }
    if (!image_fetch_claim()) return command_error("busy", "another display request is in progress");
    epd420_list_job_t *job = calloc(1, sizeof(*job));
    epd420_mailbox_t *data = job ? epd420_alloc_items(items, false) : NULL;
    if (!data || !epd420_parse_items(items, data, mail)) {
        const char *error = data ? "invalid_params" : "out_of_memory";
        free(data);
        free(job);
        image_fetch_release();
        return command_error(error, "provide readable plain-text bodies and subjects within the field limits");
    }
    if (title) strlcpy(data->title, title->valuestring, sizeof(data->title));
    if (updated) strlcpy(job->items_updated, updated->valuestring, sizeof(job->items_updated));
    job->items_update = true;
    job->section = section;
    job->mailbox = data;
    return epd420_start_card(job, request_id, session_generation);
}

static cJSON *epd420_show_dashboard(cJSON *params, const char *request_id,
                                   noise_ctrl_session_generation_t session_generation) {
    static const char *const keys[EPD420_DESK_SECTIONS] = {"weather", "agenda", "tasks", "mail"};
    cJSON *sections = cJSON_GetObjectItemCaseSensitive(params, "sections");
    cJSON *updated = cJSON_GetObjectItemCaseSensitive(params, "updated");
    const cJSON *city = cJSON_GetObjectItemCaseSensitive(params, "weather_city");
    if (!cJSON_IsObject(sections) || !epd420_text_fits(updated, EPD420_DESK_UPDATED, true) ||
        strpbrk(updated->valuestring, "\r\n")) {
        return command_error("invalid_params", "provide the local update time and dashboard sections");
    }
    if (!epd420_text_fits(city, EPD420_CARD_TITLE, false) ||
        (city && strpbrk(city->valuestring, "\r\n"))) {
        return command_error("invalid_params", "weather_city must be a short city name");
    }
    unsigned populated = 0;
    unsigned section = EPD420_DESK_CONTENT;
    for (unsigned i = 0; i < EPD420_DESK_SECTIONS; ++i) {
        cJSON *value = cJSON_GetObjectItemCaseSensitive(sections, keys[i]);
        if (!epd420_text_fits(value, EPD420_DESK_TEXT, false)) {
            return command_error("invalid_params", "dashboard summaries must be under 240 UTF-8 bytes each");
        }
        if (value && value->valuestring[strspn(value->valuestring, " \t\r\n")]) {
            section = i;
            ++populated;
        }
    }
    const cJSON *mail = cJSON_GetObjectItemCaseSensitive(params, "mail_items");
    if (!populated) return command_error("invalid_params", "provide at least one dashboard summary");
    bool weather_only = populated == 1 && !mail && section == EPD420_DESK_WEATHER;
    if (populated == 1 && !mail && !weather_only) {
        if (section == EPD420_DESK_MAIL) {
            return command_error("use_mailbox", "Use display.show_items with section mail to update the tile, list and bodies together.");
        }
        return command_error("use_items", "Use display.show_items for a single agenda or tasks update.");
    }
    if (mail && (!cJSON_IsArray(mail) || cJSON_GetArraySize(mail) > EPD420_MAIL_ITEMS)) {
        return command_error("invalid_params", "mail_items must be an array of up to 10 messages");
    }
    if (!image_fetch_claim()) return command_error("busy", "another display request is in progress");
    epd420_list_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        image_fetch_release();
        return command_error("out_of_memory", "could not allocate the dashboard");
    }
    if (mail) {
        job->mailbox = epd420_alloc_items(mail, false);
        if (!job->mailbox || !epd420_parse_items(mail, job->mailbox, true)) {
            const char *error = job->mailbox ? "invalid_params" : "out_of_memory";
            free(job->mailbox);
            free(job);
            image_fetch_release();
            return command_error(error, "mail_items needs subject, sender and plain-text body within the documented limits");
        }
    }
    job->dashboard = true;
    job->weather_summary_only = weather_only;
    strlcpy(job->desk.updated, updated->valuestring, sizeof(job->desk.updated));
    for (unsigned i = 0; i < EPD420_DESK_SECTIONS; ++i) {
        cJSON *value = cJSON_GetObjectItemCaseSensitive(sections, keys[i]);
        if (value) strlcpy(job->desk.sections[i], value->valuestring, sizeof(job->desk.sections[i]));
    }
    if (city && job->desk.sections[EPD420_DESK_WEATHER][0]) {
        strlcpy(job->desk.weather_city, city->valuestring, sizeof(job->desk.weather_city));
    }
    return epd420_start_card(job, request_id, session_generation);
}

static bool epd420_number_fits(cJSON *value, int low, int high) {
    return cJSON_IsNumber(value) && value->valueint >= low && value->valueint <= high &&
           value->valuedouble == value->valueint;
}

static bool epd420_clock_valid(const char *s) {
    return strlen(s) == 5 && s[0] >= '0' && s[0] <= '2' && s[1] >= '0' && s[1] <= '9' &&
           (s[0] != '2' || s[1] <= '3') && s[2] == ':' && s[3] >= '0' && s[3] <= '5' &&
           s[4] >= '0' && s[4] <= '9';
}

static bool epd420_weather_clock(const cJSON *time) {
    return !time || (epd420_text_fits(time, 6, true) && epd420_clock_valid(time->valuestring));
}

static bool epd420_clock_card(const char *text, epd420_card_t *card) {
    if (strcspn(text, "\r\n") != 5) return false;
    char time[6] = {0};
    memcpy(time, text, 5);
    if (!epd420_clock_valid(time)) return false;
    const char *date = text + 5;
    date += strspn(date, "\r\n");
    if (strnlen(date, sizeof(card->forecast.date)) >= sizeof(card->forecast.date) ||
        strpbrk(date, "\r\n")) return false;
    card->weather = true;
    strlcpy(card->forecast.clock, time, sizeof(card->forecast.clock));
    strlcpy(card->forecast.date, date, sizeof(card->forecast.date));
    return true;
}

static bool epd420_parse_forecast(cJSON *days, epd420_weather_t *forecast) {
    static const char *const icons[] = {"other", "sun", "cloud", "fog", "rain", "snow"};
    cJSON *row;
    unsigned i = 0;
    cJSON_ArrayForEach(row, days) {
        cJSON *date = cJSON_GetObjectItemCaseSensitive(row, "date");
        cJSON *condition = cJSON_GetObjectItemCaseSensitive(row, "condition");
        cJSON *icon = cJSON_GetObjectItemCaseSensitive(row, "icon");
        cJSON *low = cJSON_GetObjectItemCaseSensitive(row, "low");
        cJSON *high = cJSON_GetObjectItemCaseSensitive(row, "high");
        cJSON *rain = cJSON_GetObjectItemCaseSensitive(row, "rain");
        epd420_weather_day_t *day = &forecast->days[i++];
        if (!cJSON_IsObject(row) || !epd420_text_fits(date, sizeof(day->date), true) ||
            !epd420_text_fits(condition, sizeof(day->condition), true) ||
            !epd420_text_fits(icon, 8, true) || !epd420_number_fits(low, -150, 150) ||
            !epd420_number_fits(high, low->valueint, 150) || (rain && !epd420_number_fits(rain, 0, 100))) {
            return false;
        }
        unsigned n = 0;
        while (n < sizeof(icons) / sizeof(icons[0]) && strcmp(icon->valuestring, icons[n])) ++n;
        if (n == sizeof(icons) / sizeof(icons[0])) return false;
        day->icon = (epd420_weather_icon_t)n;
        strlcpy(day->date, date->valuestring, sizeof(day->date));
        strlcpy(day->condition, condition->valuestring, sizeof(day->condition));
        day->low = low->valueint;
        day->high = high->valueint;
        day->rain = rain ? rain->valueint : -1;
    }
    return true;
}

static cJSON *epd420_show_weather(cJSON *params, bool preview, const char *request_id,
                                 noise_ctrl_session_generation_t session_generation) {
    cJSON *city = cJSON_GetObjectItemCaseSensitive(params, "city");
    cJSON *days = cJSON_GetObjectItemCaseSensitive(params, "days");
    cJSON *time = cJSON_GetObjectItemCaseSensitive(params, "time");
    cJSON *date = cJSON_GetObjectItemCaseSensitive(params, "date");
    cJSON *unit = cJSON_GetObjectItemCaseSensitive(params, "unit");
    epd420_weather_t forecast = {.unit = 'C'};
    int count = cJSON_IsArray(days) ? cJSON_GetArraySize(days) : 0;
    if (count < 1 || count > EPD420_WEATHER_DAYS ||
        !epd420_text_fits(city, EPD420_CARD_TITLE, true) ||
        !epd420_weather_clock(time) || !epd420_text_fits(date, sizeof(forecast.date), false) ||
        (unit && (!epd420_text_fits(unit, 2, true) ||
                  (unit->valuestring[0] != 'C' && unit->valuestring[0] != 'F'))) ||
        !epd420_parse_forecast(days, &forecast)) {
        return command_error("invalid_params", "provide city and 1 to 7 valid forecast days");
    }
    if (unit) forecast.unit = unit->valuestring[0];
    if (time) strlcpy(forecast.clock, time->valuestring, sizeof(forecast.clock));
    if (date) strlcpy(forecast.date, date->valuestring, sizeof(forecast.date));
    if (!image_fetch_claim()) return command_error("busy", "another display request is in progress");
    epd420_list_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        image_fetch_release();
        return command_error("out_of_memory", "could not allocate the weather card");
    }
    job->merge_weather = count > 0;
    job->weather_preview = preview;
    job->card.weather = true;
    job->card.count = (unsigned)count;
    job->card.forecast = forecast;
    strlcpy(job->card.title, city->valuestring, sizeof(job->card.title));
    return epd420_start_card(job, request_id, session_generation);
}

static unsigned epd420_legacy_list_section(const char *title) {
    if (strcasestr(title, "mail") || strstr(title, "邮件") || strstr(title, "郵件")) return EPD420_DESK_MAIL;
    if (strcasestr(title, "agenda") || strcasestr(title, "calendar") ||
        strcasestr(title, "schedule") || strstr(title, "日程")) return EPD420_DESK_AGENDA;
    if (strcasestr(title, "tasks") || strcasestr(title, "to-do") ||
        strstr(title, "待办") || strstr(title, "待辦") || strstr(title, "任务")) return EPD420_DESK_TASKS;
    return EPD420_DESK_CONTENT;
}

static bool epd420_bulk_mail_title(const char *title) {
    if (epd420_legacy_list_section(title) != EPD420_DESK_MAIL) return false;
    return strstr(title, "邮件列表") || strstr(title, "郵件列表") ||
           strstr(title, "最近") || strcasestr(title, "recent") || strpbrk(title, "0123456789");
}

typedef struct {
    const char *start;
    const char *end;
} epd420_mail_span_t;

static unsigned epd420_split_mail(const char *body, epd420_mail_span_t *spans) {
    unsigned count = 0;
    const char *line = body;
    while (*line) {
        const char *start = line + strspn(line, " \t");
        char *after;
        unsigned long number = strtoul(start, &after, 10);
        size_t delimiter = (*after == '.' || *after == ')') ? 1 :
                           !strncmp(after, "、", sizeof("、") - 1) ? sizeof("、") - 1 : 0;
        if (*start >= '0' && *start <= '9' && number == count + 1 && delimiter) {
            if (count == EPD420_MAIL_ITEMS) return 0;
            if (count) spans[count - 1].end = line;
            const char *entry = after + delimiter;
            entry += strspn(entry, " \t");
            spans[count++].start = entry;
        }
        line += strcspn(line, "\r\n");
        line += strspn(line, "\r\n");
    }
    if (count) spans[count - 1].end = line;
    for (unsigned i = 0; i < count; ++i) {
        epd420_mail_span_t *span = &spans[i];
        while (span->end > span->start && strchr(" \t\r\n", span->end[-1])) --span->end;
        if (span->start >= span->end) return 0;
    }
    return count;
}

static size_t epd420_mail_span_size(const char *start, const char *end, size_t capacity) {
    size_t length = (size_t)(end - start);
    if (length >= capacity) {
        length = capacity - 1;
        while (length && ((unsigned char)start[length] & 0xc0) == 0x80) --length;
    }
    return length;
}

// A legacy numbered text card only carries the text that Muse already sent.
// Import each entry as an excerpt, never as a complete message.
static cJSON *epd420_show_mail_excerpts(const char *body, const char *request_id,
                                        noise_ctrl_session_generation_t session_generation) {
    epd420_mail_span_t spans[EPD420_MAIL_ITEMS];
    unsigned count = epd420_split_mail(body, spans);
    if (count < 2) {
        return command_error("use_mailbox", "Send separate email subjects and bodies with display.show_items section mail.");
    }
    if (!image_fetch_claim()) return command_error("busy", "another display request is in progress");
    size_t bytes = 0;
    for (unsigned i = 0; i < count; ++i) {
        bytes += epd420_mail_span_size(spans[i].start, spans[i].end, EPD420_ITEM_BODY) + 1;
    }
    epd420_list_job_t *job = calloc(1, sizeof(*job));
    epd420_mailbox_t *mail = job ? calloc(1, sizeof(*mail) + count * sizeof(mail->items[0]) + bytes) : NULL;
    if (!mail) {
        free(job);
        image_fetch_release();
        return command_error("out_of_memory", "could not allocate mail excerpts");
    }
    mail->count = count;
    strlcpy(mail->title, "Mail", sizeof(mail->title));
    char *text = (char *)(mail->items + count);
    for (unsigned i = 0; i < count; ++i) {
        const epd420_mail_span_t *span = &spans[i];
        epd420_mail_item_t *item = &mail->items[i];
        size_t length = epd420_mail_span_size(span->start, span->end, EPD420_ITEM_BODY);
        memcpy(text, span->start, length);
        text[length] = '\0';
        item->body = text;
        text += length + 1;
        const char *subject = item->body;
        size_t line = strcspn(subject, "\r\n");
        if (line && line == strspn(subject, "0123456789/.- ") && subject[line]) {
            subject += line;
            subject += strspn(subject, " \t\r\n");
        }
        length = epd420_mail_span_size(subject, subject + strcspn(subject, "\r\n"), sizeof(item->subject));
        if (length) memcpy(item->subject, subject, length);
        else snprintf(item->subject, sizeof(item->subject), "Mail %u", i + 1);
        item->truncated = true;
    }
    job->items_update = true;
    job->section = EPD420_DESK_MAIL;
    job->mailbox = mail;
    return epd420_start_card(job, request_id, session_generation);
}

static cJSON *epd420_show_card(cJSON *params, bool text_only, const char *request_id,
                              noise_ctrl_session_generation_t session_generation) {
    cJSON *title = cJSON_GetObjectItemCaseSensitive(params, "title");
    cJSON *items = cJSON_GetObjectItemCaseSensitive(params, "items");
    cJSON *body = cJSON_GetObjectItemCaseSensitive(params, text_only ? "text" : "body");
    cJSON *page = cJSON_GetObjectItemCaseSensitive(params, "page");
    cJSON *table = cJSON_GetObjectItemCaseSensitive(params, "table");
    if (table && (!cJSON_IsBool(table) || body)) {
        return command_error("invalid_params", "table is a boolean for list items");
    }
    int count = cJSON_IsArray(items) ? cJSON_GetArraySize(items) : 0;
    if (!epd420_text_fits(title, EPD420_CARD_TITLE, true)) {
        return command_error("invalid_params", "provide a short title");
    }
    if (text_only && !body) {
        return command_error("invalid_params", "text is required");
    }
    if (body) {
        if (items || !epd420_text_fits(body, EPD420_CARD_BODY, true)) {
            return command_error("invalid_params", "provide body text under 1200 bytes without items");
        }
        if (page && (!cJSON_IsNumber(page) || page->valueint < 1 || page->valueint > 110 ||
                     page->valuedouble != page->valueint)) {
            return command_error("invalid_params", "page must be a positive integer up to 110");
        }
    } else if (page || count < 1 || count > EPD420_CARD_ROWS) {
        return command_error("invalid_params", "provide 1 to 8 list items or body text");
    }
    cJSON *row;
    cJSON_ArrayForEach(row, items) {
        if (!cJSON_IsObject(row) ||
            !epd420_text_fits(cJSON_GetObjectItemCaseSensitive(row, "heading"), EPD420_CARD_HEADING, true) ||
            !epd420_text_fits(cJSON_GetObjectItemCaseSensitive(row, "detail"), EPD420_CARD_DETAIL, false)) {
            return command_error("invalid_params", "each item needs a short heading and optional detail");
        }
    }
    unsigned section = epd420_legacy_list_section(title->valuestring);
    if (body && epd420_bulk_mail_title(title->valuestring)) {
        return epd420_show_mail_excerpts(body->valuestring, request_id, session_generation);
    }
    if (!body && section == EPD420_DESK_MAIL) {
        return command_error("use_mailbox", "Use display.show_items with section mail and up to 10 email bodies.");
    }
    if (body && (!strcasecmp(title->valuestring, "news") || strcasestr(title->valuestring, " headlines") ||
        strcasestr(title->valuestring, " news") ||
        strstr(title->valuestring, "新闻") || strstr(title->valuestring, "新聞")) &&
        strpbrk(body->valuestring, "\r\n")) {
        return command_error("use_item_reader", "Use display.show_items section general with a subject and body for each news story.");
    }
    if (!image_fetch_claim()) return command_error("busy", "another display request is in progress");
    epd420_list_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        image_fetch_release();
        return command_error("out_of_memory", "could not prepare the text list");
    }
    if (!body && !cJSON_IsTrue(table)) {
        job->mailbox = epd420_alloc_items(items, true);
        if (!job->mailbox) {
            free(job);
            image_fetch_release();
            return command_error("out_of_memory", "could not allocate the list");
        }
        strlcpy(job->mailbox->title, title->valuestring, sizeof(job->mailbox->title));
        char *body_storage = (char *)(job->mailbox->items + count);
        cJSON_ArrayForEach(row, items) {
            const cJSON *heading = cJSON_GetObjectItemCaseSensitive(row, "heading");
            epd420_mail_item_t *item = &job->mailbox->items[job->mailbox->count++];
            size_t length = strlcpy(item->subject, heading->valuestring, sizeof(item->subject));
            if (length >= sizeof(item->subject)) {
                size_t n = sizeof(item->subject) - 1;
                while (n > 0 && ((unsigned char)heading->valuestring[n] & 0xc0) == 0x80) --n;
                item->subject[n] = '\0';
            }
            const char *body_text = epd420_list_body(row);
            size_t bytes = strlen(body_text) + 1;
            item->body = body_storage;
            memcpy(body_storage, body_text, bytes);
            body_storage += bytes;
        }
        job->items_update = true;
        job->section = section;
        return epd420_start_card(job, request_id, session_generation);
    }
    job->mail_preview = body != NULL;
    job->card.table = cJSON_IsTrue(table);
    strlcpy(job->card.title, title->valuestring, sizeof(job->card.title));
    if (body && (!text_only || page || !epd420_clock_card(body->valuestring, &job->card))) {
        job->card.page = page ? (unsigned)page->valueint : 1;
        strlcpy(job->card.body, body->valuestring, sizeof(job->card.body));
    }
    cJSON_ArrayForEach(row, items) {
        epd420_card_row_t *item = &job->card.rows[job->card.count++];
        cJSON *heading = cJSON_GetObjectItemCaseSensitive(row, "heading");
        cJSON *detail = cJSON_GetObjectItemCaseSensitive(row, "detail");
        strlcpy(item->heading, heading->valuestring, sizeof(item->heading));
        if (detail) strlcpy(item->detail, detail->valuestring, sizeof(item->detail));
    }
    return epd420_start_card(job, request_id, session_generation);
}

static cJSON *epd420_led_command(const char *command, cJSON *params) {
    bool on;
    if (!strcmp(command, "led.set")) {
        cJSON *value = cJSON_GetObjectItemCaseSensitive(params, "on");
        if (!cJSON_IsBool(value)) return command_error("invalid_params", "on must be true or false");
        on = cJSON_IsTrue(value);
        if (!epd420_user_led_set(on)) return command_error("led_failed", "LED output unavailable");
    } else if (!epd420_user_led_get(&on)) {
        return command_error("led_failed", "LED output unavailable");
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON *payload = cJSON_AddObjectToObject(result, "payload");
    cJSON_AddStringToObject(payload, "name", "LED");
    cJSON_AddBoolToObject(payload, "on", on);
    return result;
}
#endif

static cJSON *on_ws_command(
    const char *command, cJSON *params, const char *request_id,
    noise_ctrl_session_generation_t session_generation) {
#if CONFIG_MUSE_BOOTGUARD_SAFE_LINK_QUIET
    if (safe_mode_refuses(command)) {
        return command_error("safe_mode", "SAFE mode: the Link's commands are off until it restarts normally");
    }
#endif
#if CONFIG_HOMEHUB_BLE_COMMANDS
    if (ble_commands_handles(command)) {
        return ble_commands_handle(command, params, request_id, session_generation);
    }
#endif
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
    // A BLE-only gadget's VM is the phone's choice (the device session):
    // these go to the account API and the gadget's own TLS session, which
    // stay out of its image (AGENTS.md, BLE only), so they're unsupported.
    if (strcmp(command, "device.list_vms") == 0) {
        return list_vms_command();
    }
    if (strcmp(command, "device.set_vm") == 0) {
        char *url = json_strdup_string(params, "url");
        if (!url) return command_error("missing_param", "url is required");
        return queue_ws_control(WS_CONTROL_SET_VM, url);
    }
#endif
#if CONFIG_MUSE_WASM_APPS
    if (muse_apps_handles(command)) {
        return muse_apps_command(command, params, request_id, session_generation);
    }
#endif
#if CONFIG_HOMEHUB_DISPLAY_COMMANDS
#if CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C
    const bool draw_file = strcmp(command, "display.show_photo") == 0;
    const bool draw_url = false;
    const bool show_weather = strcmp(command, "display.show_weather") == 0;
    const bool show_text = strcmp(command, "display.show_text") == 0;
    const bool show_list = strcmp(command, "display.show_list") == 0;
    cJSON *preview = cJSON_GetObjectItemCaseSensitive(params, "preview");
    if (draw_file || show_weather || show_text || show_list) {
        if (preview && !cJSON_IsBool(preview)) {
            return command_error("invalid_params", "preview must be a boolean");
        }
        bool native_items = show_list && !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(params, "table")) &&
                            cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(params, "items"));
        const cJSON *title = cJSON_GetObjectItemCaseSensitive(params, "title");
        bool mail_excerpts = (show_text || show_list) && cJSON_IsString(title) &&
                             epd420_bulk_mail_title(title->valuestring);
        if (!show_weather && !native_items && !mail_excerpts &&
            epd420_dashboard_visible() && !cJSON_IsTrue(preview)) {
            return command_error("dashboard_visible",
                                 "Today was not updated. For Today send weather, agenda, tasks and mail via display.show_dashboard. "
                                 "Use preview=true only for an explicit request to open a different screen.");
        }
    }
    if (strcmp(command, "display.update_mailbox") == 0) {
        return epd420_show_items(params, true, request_id, session_generation);
    }
    if (!strcmp(command, "display.show_items")) {
        return epd420_show_items(params, false, request_id, session_generation);
    }
    if (strcmp(command, "display.show_dashboard") == 0) {
        return epd420_show_dashboard(params, request_id, session_generation);
    }
    if (show_weather) {
        return epd420_show_weather(params, cJSON_IsTrue(preview), request_id, session_generation);
    }
    if (show_text || show_list) {
        return epd420_show_card(params, show_text, request_id, session_generation);
    }
    if (strcmp(command, "display.draw_file") == 0 || strcmp(command, "display.draw_url") == 0) {
        return command_error("display_route_changed",
                             "Use display.show_weather, display.show_list or display.show_text for content. "
                             "For pictures use display.show_photo with a private workspace path.");
    }
    if (strcmp(command, "led.set") == 0 || strcmp(command, "led.get") == 0) {
        return epd420_led_command(command, params);
    }
    const bool draw_tf = strcmp(command, "display.draw_tf") == 0;
    const bool list_tf = strcmp(command, "display.list_tf") == 0;
    const bool gallery_tf = strcmp(command, "display.tf_gallery") == 0;
    unsigned tf_interval = 0;
    int tf_direction = 1;
    if (gallery_tf) {
        cJSON *action = cJSON_GetObjectItem(params, "action");
        if (!cJSON_IsString(action) || !action->valuestring) {
            return command_error("invalid_params", "gallery action is required");
        }
        const char *name = action->valuestring;
        if (!epd420_gallery_available()) {
            return command_error("tf_unavailable", "insert a FAT32 card before powering on");
        }
        if (!strcmp(name, "exit") || !strcmp(name, "stop")) {
            if (!strcmp(name, "exit")) epd420_gallery_exit();
            else epd420_gallery_stop();
            cJSON *result = cJSON_CreateObject();
            cJSON_AddBoolToObject(result, "ok", true);
            return result;
        }
        if (!strcmp(name, "previous")) {
            tf_direction = -1;
        } else if (!strcmp(name, "start")) {
            cJSON *interval = cJSON_GetObjectItem(params, "seconds");
            if (interval && (!cJSON_IsNumber(interval) || interval->valuedouble != interval->valueint ||
                             interval->valueint < 5 || interval->valueint > 3600)) {
                return command_error("invalid_params", "seconds must be an integer from 5 to 3600");
            }
            tf_interval = interval ? (unsigned)interval->valueint : 30;
        } else if (strcmp(name, "next")) {
            return command_error("invalid_params", "unknown TF gallery action");
        }
    }
#else
    const bool draw_file = strcmp(command, "display.draw_file") == 0;
    const bool draw_url = strcmp(command, "display.draw_url") == 0;
    const bool draw_tf = false, list_tf = false, gallery_tf = false;
#endif
    int gray_levels = 0;
#if CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_UC8179
    if (strcmp(command, "display.draw_gray4_url") == 0) gray_levels = 4;
#elif CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_IT8951
    if (strcmp(command, "display.draw_gray16_url") == 0) gray_levels = 16;
#endif
    if (draw_file || draw_tf || list_tf || gallery_tf || gray_levels || draw_url) {
        // draw_file takes a path on the VM, fetched over this session.
        cJSON *target = cJSON_GetObjectItem(params, draw_file || draw_tf ? "path" : "url");
        cJSON *row = cJSON_GetObjectItem(params, "row");
        if (draw_tf && target && !cJSON_IsString(target)) {
            return command_error("invalid_params", "path must be a string");
        }
        if (!draw_tf && !list_tf && !gallery_tf && (!cJSON_IsString(target) || !target->valuestring || !target->valuestring[0])) {
            return command_error("missing_param",
                                 draw_file ? "path is required" : "url is required");
        }
        if ((gray_levels || draw_tf) && row && (!cJSON_IsNumber(row) ||
                                  row->valuedouble != row->valueint)) {
            return command_error("invalid_params", "row must be an integer");
        }
#if CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C
        cJSON *page = list_tf ? cJSON_GetObjectItem(params, "page") : NULL;
        if (page && (!cJSON_IsNumber(page) || page->valuedouble != page->valueint || page->valueint < 1)) {
            return command_error("invalid_params", "page must be a positive integer");
        }
#endif
        draw_url_ctx_t *ctx = calloc(1, sizeof(*ctx));
        if (!ctx) return command_error("out_of_memory", "failed to allocate");
        ctx->session_generation = session_generation;
        strncpy(ctx->request_id, request_id, sizeof(ctx->request_id) - 1);
        const char *code, *message;
        int top = cJSON_IsNumber(row) ? row->valueint : IMAGE_FETCH_DEFAULT_ROW;
        bool started;
#if CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C
        if (gallery_tf) {
            started = image_fetch_start_tf_step(tf_direction, draw_url_done, ctx, &code, &message);
            if (started && tf_interval) epd420_gallery_start_timer(tf_interval);
        } else if (list_tf) {
            started = image_fetch_start_tf_list(page ? (unsigned)page->valueint : 1,
                                                draw_url_done, ctx, &code, &message);
        } else if (draw_tf) {
            started = image_fetch_start_tf(target ? target->valuestring : "", top,
                                           draw_url_done, ctx, &code, &message);
        } else
#endif
#if CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_UC8179 || CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_IT8951
        if (gray_levels) {
            started = image_fetch_start_gray(target->valuestring, top, gray_levels,
                                             draw_url_done, ctx, &code, &message);
        } else
#endif
        {
#if CONFIG_HOMEHUB_LED_BACKEND_OLIGHKER_AIO_01_EPD420_4C
            started = image_fetch_start_vm(target->valuestring, top, draw_url_done, ctx, &code, &message);
#else
            started = draw_file
                ? image_fetch_start_vm(target->valuestring, top, draw_url_done, ctx, &code, &message)
                : image_fetch_start(target->valuestring, top, draw_url_done, ctx, &code, &message);
#endif
        }
        if (!started) {
            free(ctx);
            return command_error(code, message);
        }
        cJSON *async = cJSON_CreateObject();
        cJSON_AddBoolToObject(async, "_async", true);
        return async;
    }
    if (strcmp(command, "display.show_animation") == 0) {
        led_status_show_animation();
        cJSON *result = cJSON_CreateObject();
        cJSON_AddBoolToObject(result, "ok", true);
        return result;
    }
#endif
#if CONFIG_MUSE_SESSION_IMAGE
    if (strcmp(command, "display.show_image") == 0) {
        return session_image_command(params, request_id, session_generation);
    }
#endif
#if CONFIG_MUSE_AVATAR_FACE
    if (strcmp(command, "face.set") == 0) {
        return mg_face_command(params, request_id, session_generation);
    }
#endif
#if CONFIG_MUSE_WATCHER_CAMERA || CONFIG_MUSE_P4_CSI_CAMERA || CONFIG_MUSE_MOSAICO_CAMERA
    if (strcmp(command, "camera.capture") == 0) {
        if (!camera_output_ok()) {
            return command_error("proof_required", "camera output needs this connection's token proof");
        }
        watcher_camera_task_args_t *args = calloc(1, sizeof(*args));
        if (!args) return command_error("out_of_memory", "failed to allocate camera request");
        args->session_generation = session_generation;
        strncpy(args->request_id, request_id, sizeof(args->request_id) - 1);
        if (xTaskCreateWithCaps(watcher_camera_capture_task, "camera_capture", 8192,
                                args, 4, NULL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            free(args);
            return command_error("out_of_memory", "failed to start camera capture");
        }
        cJSON *async = cJSON_CreateObject();
        cJSON_AddBoolToObject(async, "_async", true);
        return async;
    }
#endif
#if CONFIG_HOMEHUB_VOICE
    if (strcmp(command, "voice.configure") == 0) {
        return voice_configure_command(params);
    }
#endif
#if CONFIG_HOMEHUB_SENSECAP_SENSORS
    if (strcmp(command, "sensors.read") == 0) {
        return sensecap_sensors_command();
    }
#endif
#if CONFIG_HOMEHUB_RETERMINAL_SHT4X
    if (strcmp(command, "sensors.read") == 0) {
        return reterminal_sht4x_command();
    }
#endif
#if CONFIG_HOMEHUB_WAVESHARE_154G_SHTC3
    if (strcmp(command, "sensors.read") == 0) {
        return waveshare_154g_shtc3_command();
    }
#endif
#if CONFIG_MUSE_WAKEWORD_ENABLE
    if (strcmp(command, "wakeword.disable") == 0) {
        return wakeword_disable_command();
    }
#endif
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
    if (strcmp(command, "device.reset_vm") == 0) {
        return queue_ws_control(WS_CONTROL_RESET_VM, NULL);
    }
#endif
    if (strcmp(command, "device.unpair") == 0) {
        return queue_ws_control(WS_CONTROL_UNPAIR, NULL);
    }
#if CONFIG_HOMEHUB_SUPPORT_BUG_REPORT
    if (strcmp(command, "bug.report") == 0) {
        return bug_report_command(request_id, session_generation);
    }
#endif
#if CONFIG_HOMEHUB_NET_FORWARD
    if (strcmp(command, "net.forward") == 0) {
        return net_forward_command(params);
    }
#endif
#if CONFIG_HOMEHUB_TUNNEL && !CONFIG_MUSE_GADGET_BLE_STANDALONE
    if (strcmp(command, "device.discover") == 0) {
        if (!discover_try_begin())
            return command_error("busy", "a network scan is already running");
        discover_task_args_t *args = calloc(1, sizeof(*args));
        if (!args) {
            discover_end();
            return command_error("out_of_memory", "failed to allocate");
        }
        args->session_generation = session_generation;
        strncpy(args->request_id, request_id, sizeof(args->request_id) - 1);
        args->params = params ? cJSON_Duplicate(params, 1) : NULL;
        if (!start_discover_task(args)) {
            if (args->params) cJSON_Delete(args->params);
            free(args);
            discover_end();
            return command_error("out_of_memory", "failed to start task");
        }
        cJSON *async = cJSON_CreateObject();
        cJSON_AddBoolToObject(async, "_async", true);
        return async;
    }
#endif

    char msg[128];
    snprintf(msg, sizeof(msg), "unsupported command: %s", command);
    return command_error("unsupported", msg);
}

// Re-enter the always-on advertising state used while the device is unpaired.
// Devices remain discoverable during setup; a session-bound button press
// confirms pairing before provisioning commands are accepted.
static void enter_advertising_state(const char *reason) {
    if (config_setup_complete()) return;
    ESP_LOGI(TAG, "%s - advertising (always on while unpaired)", reason);
    setup_stage_set("advertising");
    ui_set_ble("advertising");
    ui_set_status("pairing_advertising");
    led_status_set_state(LED_STATE_BLE_ADVERTISING);
    ble_coex_set_active(false);  // setup keeps ESP-IDF's balanced sharing
    ble_server_begin_advertising();
}

// The press window ran out (on a task of its own: confirm_timer_fire).
static void confirm_timeout_task(void *arg) {
    uint32_t generation = (uint32_t)(uintptr_t)arg;
    setup_window_lock_take();
    bool current = s_confirm_generation == generation;
    uint32_t session_generation = current ? s_confirm_session_generation : 0;
    current = current && link_pairing_session_is_current(session_generation);
    if (current) ui_set_status("pairing_confirm_timeout");
    setup_window_lock_give();

    if (current) {
        ESP_LOGW(TAG, "pairing confirmation timed out");
        ble_server_send_pairing_status("pairing_confirm_timeout", session_generation);
        vTaskDelay(pdMS_TO_TICKS(100));
        ble_server_disconnect_pairing_session(session_generation);
    }
    stack_monitor_record(NULL);
    helper_task_delete(NULL);
}

// The confirmed session's idle limit: no provisioning in time (on a task of
// its own: confirm_timer_fire).
static void confirmed_idle_timeout_task(void *arg) {
    uint32_t generation = (uint32_t)(uintptr_t)arg;
    setup_window_lock_take();
    bool current = s_confirm_generation == generation;
    uint32_t session_generation = current ? s_confirm_session_generation : 0;
    current = current && link_pairing_session_is_current(session_generation)
              && !link_pairing_provisioning_session_valid(0);
    if (current) ui_set_status("pairing_confirm_timeout");
    setup_window_lock_give();

    if (current) {
        ESP_LOGW(TAG, "confirmed pairing session timed out before provisioning");
        ble_server_send_pairing_status("pairing_confirm_timeout", session_generation);
        vTaskDelay(pdMS_TO_TICKS(100));
        ble_server_disconnect_pairing_session(session_generation);
    }
    stack_monitor_record(NULL);
    helper_task_delete(NULL);
}

// On the esp_timer task, which mustn't be held up: the timeout's status send
// waits for the BLE TX lock and paces its chunks, so it runs on a short-lived
// task.
static void confirm_timer_fire(void *arg) {
    (void)arg;
    setup_window_lock_take();
    // A one-shot isn't active in its own callback unless it was re-armed while
    // this one waited for the lock: that timeout isn't due yet.
    confirm_to_t kind = esp_timer_is_active(s_confirm_timer) ? CONFIRM_TO_NONE : s_confirm_to;
    uint32_t generation = s_confirm_to_generation;
    if (kind != CONFIRM_TO_NONE) s_confirm_to = CONFIRM_TO_NONE;
    setup_window_lock_give();
    void *g = (void *)(uintptr_t)generation;
    BaseType_t rc = pdPASS;
    if (kind == CONFIRM_TO_PRESS) {
        rc = helper_task_create(confirm_timeout_task, "pair_confirm_to", 4096, g, 4, NULL);
    } else if (kind == CONFIRM_TO_IDLE) {
        rc = helper_task_create(confirmed_idle_timeout_task, "pair_idle_to", 4096, g, 4, NULL);
    }
    if (rc != pdPASS) {
        // No memory for the task: still end the session, without its status
        // (the disconnect only queues work for NimBLE, and resets the
        // session's keys even when it can't).
        setup_window_lock_take();
        bool current = s_confirm_generation == generation;
        uint32_t session_generation = current ? s_confirm_session_generation : 0;
        current = current && link_pairing_session_is_current(session_generation)
                  && (kind == CONFIRM_TO_PRESS || !link_pairing_provisioning_session_valid(0));
        if (current) ui_set_status("pairing_confirm_timeout");
        setup_window_lock_give();
        ESP_LOGE(TAG, "no memory for the pairing timeout's task");
        if (current) ble_server_disconnect_pairing_session(session_generation);
    }
}

static volatile bool s_setup_mode_ended;   /* setup mode ended at a confirmed re-setup */
static void notify_pairing_confirmed(uint32_t session_generation) {
    if (config_setup_complete()) {
        s_setup_mode_ended = true;   // setup mode ends with its confirmed re-setup
    }
    ble_server_resetup_prompt_ended(false);
    // Serialize the short UI update with disconnect cleanup, but release this
    // lock before notifications: sending their BLE chunks can take seconds.
    setup_window_lock_take();
    if (!link_pairing_session_is_current(session_generation)
        || !ble_server_has_connection() || !link_pairing_session_confirmed()
        || link_pairing_provisioning_session_valid(0)) {
        setup_window_lock_give();
        return;
    }
    uint32_t generation = advance_confirm_generation_locked();
    setup_stage_set("confirmed");
    ui_set_status("pairing_confirmed");
    led_status_set_state(LED_STATE_WIFI_CONNECTING);
    setup_window_lock_give();
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    if (!identity_sdk_token()) {
        // pairing_confirmed goes without sdk_token, and the app can't mint
        // the device token pair without it.
        ESP_LOGW(TAG, "no SDK token: the Muse app can't finish setup (set CONFIG_GADGET_SDK_TOKEN, "
                      "or send >sdk_token=mgst_... on the console)");
    }
#endif
    if (start_confirm_timeout(CONFIRM_TO_IDLE, generation,
                              session_generation) != pdPASS) {
        ESP_LOGE(TAG, "failed to start confirmed-session idle timer");
        ble_server_send_pairing_status("error_pairing_unavailable", session_generation);
        ble_server_disconnect_pairing_session(session_generation);
        return;
    }
    if (!ble_server_send_pairing_status("pairing_confirmed", session_generation)) {
        ble_server_disconnect_pairing_session(session_generation);
    }
}

#if CONFIG_MUSE_GADGET_TEST_BUILD || CONFIG_MUSE_GADGET_AUTOMATION
#define SETUP_MODE_EXEMPT true   /* test and bench builds: always in setup mode */
#else
#define SETUP_MODE_EXEMPT false
#endif

// The board's only key is its talk key: no touch screen, no menu keys, no second key (muse_glue.c); a Muse
// Gadget without the Muse UI has its one button.
static bool talk_key_only(void) {
#if CONFIG_MUSE_ENABLED
    return muse_glue_talk_key_only();
#else
    return true;
#endif
}

bool app_setup_mode(void) {
    return setup_mode_now(SETUP_MODE_EXEMPT, muse_bootguard_mode() == MUSE_BOOT_SAFE,
                          talk_key_only() && muse_bootguard_setup_press(), s_setup_mode_ended,
                          esp_timer_get_time());
}

bool app_resetup_open(void) {
    if (SETUP_MODE_EXEMPT) return true;
    if (muse_bootguard_mode() == MUSE_BOOT_SAFE) return false;   // SAFE never completes a re-setup
    return !talk_key_only() || app_setup_mode();
}

// A talk-key press on a set-up gadget's pairing prompt outside setup mode: the talk key never confirms a re-setup,
// so it only dismisses the prompt (no confirm, no talk turn).
#if CONFIG_MUSE_ENABLED || CONFIG_MUSE_GADGET_BLE_AUDIO   /* its callers' builds */
static bool talk_press_dismisses(bool talk_key) {
    return talk_key && config_setup_complete() && !app_setup_mode();
}
#endif

// The pairing prompt is on show: from on_pairing_client_finished() (after it's armed) until it's confirmed or its
// link ends, through a takeover's hello too. Only a press once it shows confirms it.
static bool prompt_shown(void) {
    setup_window_lock_take();
    bool shown = strcmp(s_setup_stage, "confirm") == 0;
    setup_window_lock_give();
    return shown;
}

void app_dismiss_pairing_prompt(void) {
    bool waiting = link_pairing_confirmation_required();
    if (!waiting && !prompt_shown()) return;
    ble_server_resetup_prompt_ended(true);   // a hello on this link within 10 s shows nothing (release builds)
    setup_window_lock_take();
    uint32_t generation = advance_confirm_generation_locked();   // any timer stops; an earlier dismiss's task skips
    uint32_t session_generation = link_pairing_session_generation();   // the prompt's session, as it is now
    s_confirm_session_generation = session_generation;
    setup_window_lock_give();
    ESP_LOGI(TAG, "pairing prompt dismissed (Not now); the phone can start it again");
    if (!waiting) {
        // A takeover's hello is still being answered (or nothing is left behind the prompt): that session ends
        // here, so it never finishes into a new prompt, and the prompt with the link.
        if (session_generation) (void)link_pairing_reset_session(session_generation);
        ble_server_delayed_disconnect(100);
        return;
    }
    link_pairing_disarm_confirmation(session_generation);   // no press confirms it from now on
    // The timeout's own end (status, then the session's disconnect), now.
    if (helper_task_create(confirm_timeout_task, "pair_dismiss", 4096, (void *)(uintptr_t)generation, 4, NULL)
        != pdPASS) {
        ble_server_disconnect_pairing_session(session_generation);
    }
}

static void on_pairing_client_finished(uint32_t session_generation) {
    if (!link_pairing_session_is_current(session_generation)) return;
    if (!ble_server_has_connection() || !link_pairing_confirmation_required()) return;

    // Emit the required prompt before arming the button. An early press must
    // not make pairing_confirmed overtake the record mobile expects first.
    if (!ble_server_send_pairing_status("confirm_required", session_generation)) {
        ble_server_disconnect_pairing_session(session_generation);
        return;
    }
    setup_window_lock_take();
    if (!link_pairing_arm_confirmation(session_generation)) {
        setup_window_lock_give();
        return;
    }
    uint32_t generation = advance_confirm_generation_locked();
    setup_stage_set("confirm");
    ui_set_status("confirm_required");
    led_status_set_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
    setup_window_lock_give();
    if (config_setup_complete()) {
        ble_server_resetup_prompt_shown();   // the next hello on this link waits 10 s for another
    }

#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // A Muse Gadget's prompt has no timer: one press or tap, a dismiss, or the
    // phone giving up ends it (protocols/README.md, The press).
    (void)generation;
#else
    if (start_confirm_timeout(CONFIRM_TO_PRESS, generation,
                              session_generation) != pdPASS) {
        ESP_LOGE(TAG, "failed to start pairing confirmation timer");
        ble_server_send_pairing_status("error_pairing_unavailable", session_generation);
        ble_server_disconnect_pairing_session(session_generation);
    }
#endif
}

static void on_client_connected(void) {
    ui_set_ble("connected");
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // A phone reading a set-up gadget's device_info isn't setting it up: its
    // status stays until a setup asks for the press (confirm_required).
    if (config_setup_complete()) return;
#endif
    led_status_set_state(LED_STATE_BLE_CONNECTED);
}

#if CONFIG_MUSE_GADGET_BLE_AUDIO
// A set-up gadget's status once a setup on it ends without a commit (an
// abandoned or failed re-provisioning): what its connection shows, as before
// the setup asked for the press. Call with the setup window lock held.
static void show_set_up_status_locked(void) {
    setup_stage_set("done");
    ui_set_status("auth_ok");
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
    if (noise_ctrl_is_connected()) {
        led_status_set_state(noise_tunnel_is_connected() ? LED_STATE_WS_CONNECTED : LED_STATE_VM_OK);
        return;
    }
    if (wifi_mgr_is_connected()) {
        led_status_set_state(LED_STATE_WIFI_CONNECTED);
        return;
    }
#endif
    led_status_set_state(LED_STATE_AUTH_OK);
}

// Setting a set-up gadget up again ended without a commit: it stays set up,
// and its screen or light leaves the setup prompt.
static void leave_abandoned_setup(void) {
    setup_window_lock_take();
    if (strcmp(s_setup_stage, "done") != 0) {
        advance_confirm_generation_locked();
        show_set_up_status_locked();
    }
    setup_window_lock_give();
}
#endif

static void on_client_disconnected(void) {
    atomic_fetch_and_explicit(
        &s_scan_refresh_flags,
        (unsigned)~SCAN_REFRESH_REPLY_PENDING,
        memory_order_acq_rel);
    if (config_setup_complete()) {
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        leave_abandoned_setup();
#endif
        return;
    }

    setup_window_lock_take();
    advance_confirm_generation_locked();
    // Always fall back to advertising while unpaired. Keep this UI update
    // serialized with confirmation workers; advertising itself runs unlocked.
    setup_stage_set("advertising");
    ui_set_ble("advertising");
    ui_set_status("pairing_advertising");
    led_status_set_state(LED_STATE_BLE_ADVERTISING);
    setup_window_lock_give();
    ble_coex_set_active(false);
    ble_server_begin_advertising();
}

#if CONFIG_MUSE_GADGET_BLE_STANDALONE || (CONFIG_MUSE_BOOTGUARD && CONFIG_MUSE_GADGET_BLE_AUDIO)
// A BLE-only gadget, or a Wi-Fi gadget in SAFE mode, has no Wi-Fi to scan
// (device_info says wifi: "none").
static void on_wifi_scan_unsupported(void) {
    uint32_t session_generation = link_pairing_session_generation();
    if (!link_pairing_session_confirmed()
        || !ble_server_send_pairing_status("error_wifi_unsupported", session_generation)) {
        ble_server_send_status("error_encryption_required");
    }
}
#endif

static void start_ble_setup_server_if_needed(void) {
    if (s_ble_started) return;

    ble_callbacks_t cb = {
        .on_provision = on_provision,
#if CONFIG_MUSE_GADGET_BLE_STANDALONE
        .on_wifi_scan = on_wifi_scan_unsupported,
        .on_ota = NULL,   // nothing updates a BLE-only gadget over the air
#else
        .on_wifi_scan = on_wifi_scan,
        .on_ota = on_ble_ota,
#endif
        .on_unpair = on_unpair,
        .on_get_device_info = on_get_device_info,
        .on_client_connected = on_client_connected,
        .on_client_disconnected = on_client_disconnected,
        .on_pairing_client_finished = on_pairing_client_finished,
    };
#if CONFIG_MUSE_BOOTGUARD && CONFIG_MUSE_GADGET_BLE_AUDIO && !CONFIG_MUSE_GADGET_BLE_STANDALONE
    if (muse_bootguard_mode() == MUSE_BOOT_SAFE) {
        // SAFE on a Wi-Fi gadget is Bluetooth only: no Wi-Fi scan, no Wi-Fi OTA.
        cb.on_wifi_scan = on_wifi_scan_unsupported;
        cb.on_ota = NULL;
    }
#endif
    muse_boot_mark("ble_start");
    // SAFE can't serve Muse: another identity, so no phone reconnects into it.
    // Only where musegadgets is: elsewhere BLE is Link setup, which SAFE keeps
    // as it is (the identity hides its service).
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    bool safe_identity = muse_bootguard_mode() == MUSE_BOOT_SAFE;
#else
    bool safe_identity = false;
#endif
    ble_server_set_safe_identity(safe_identity || ble_server_bench_safe_identity_take());
    ble_server_start(identity_ble_name(), &cb);
    muse_boot_mark("ble_started");
    s_ble_started = true;
    heap_snapshot("after ble_start");
}


#if CONFIG_HOMEHUB_BLE_COMMANDS
// Muse drives the Link's BLE through ble.* commands (main/ble_commands.c).
static bool ble_cmd_power(bool on) {
    if (!on) {
        if (!s_ble_started) return true;
        if (!ble_server_power_off()) return false;
        s_ble_started = false;
        ui_set_ble("off");
        return true;
    }
    if (!s_ble_started) start_ble_setup_server_if_needed();
    if (!ble_server_is_started()) return false;
    if (config_setup_complete()) {
        ble_server_set_companion_advertising(true);
        ui_set_ble("companion");
    }
    for (int i = 0; i < 30 && !ble_server_is_synced(); i++) vTaskDelay(pdMS_TO_TICKS(100));
    return ble_server_is_synced();
}

static bool ble_cmd_is_on(void) {
    return s_ble_started && ble_server_is_started();
}

static void ble_cmd_advertise(bool on, int interval_ms) {
    if (interval_ms) ble_server_set_companion_interval_ms(interval_ms);
    ble_server_set_companion_advertising(on);
    if (config_setup_complete()) ui_set_ble(on ? "companion" : "on");
}

static void ble_cmd_set_wifi_first(bool on) {
    ble_coex_set_withheld(on ? (BLE_COEX_ADV | BLE_COEX_CONN) : 0);
}

static bool ble_cmd_wifi_first(void) {
    return ble_coex_active() && ble_coex_withheld() != 0;
}

static const ble_commands_ops_t s_ble_cmd_ops = {
    .power = ble_cmd_power,
    .is_on = ble_cmd_is_on,
    .advertise = ble_cmd_advertise,
    .is_advertising = ble_server_is_advertising,
    .adv_interval_ms = ble_server_companion_interval_ms,
    .own_address = ble_server_own_address,
    .name = identity_ble_name,
    .peripheral_connected = ble_server_has_connection,
    .set_wifi_first = ble_cmd_set_wifi_first,
    .wifi_first = ble_cmd_wifi_first,
};
#endif

static void open_setup_window(const char *reason) {
    if (config_setup_complete()) {
        ESP_LOGI(TAG, "%s ignored; setup already complete", reason);
        return;
    }

    start_ble_setup_server_if_needed();
    enter_advertising_state(reason);
}

static void on_button_short_press(void) {
    factory_test_on_button_press();

    if (link_pairing_confirmation_required()) {
        if (!ble_server_has_connection()) {
            ESP_LOGI(TAG, "button short-press ignored; no active BLE session");
            return;
        }
        uint32_t session_generation =
            link_pairing_confirm_active_session(button_pressed_after_us());
        if (session_generation) {
            notify_pairing_confirmed(session_generation);
            ESP_LOGI(TAG, "button short-press confirmed active pairing session");
        } else {
            ESP_LOGI(TAG, "button short-press didn't confirm (prompt not armed or expired, or the press began before it)");
        }
        return;
    }

    if (!config_setup_complete()) {
        open_setup_window("button short-press");
        return;
    }

    ESP_LOGI(TAG, "button short-press ignored; setup already complete");
}

#if !CONFIG_MUSE_ENABLED && CONFIG_MUSE_GADGET_BLE_AUDIO
// A Muse Gadget's setup prompt takes the button's press at its down edge
// (button_set_confirm): one press confirms a first setup or a re-setup,
// however long it's held; it's then no tap, double tap or setup reset.
static bool on_button_confirm(void) {
    bool shown = prompt_shown();
    bool waiting = link_pairing_confirmation_required();
    if ((!shown && !waiting) || !ble_server_has_connection()) return false;
    factory_test_on_button_press();
    if (talk_press_dismisses(true)) {
        ESP_LOGI(TAG, "button press on the re-setup prompt outside setup mode: dismissed");
        app_dismiss_pairing_prompt();
        return true;
    }
    if (!shown || !waiting) return true;   // not on show yet, or its new hello is being answered: nothing confirmed
    uint32_t session_generation = link_pairing_confirm_active_session(0);
    if (session_generation) {
        notify_pairing_confirmed(session_generation);
        ESP_LOGI(TAG, "button press confirmed the pairing");
    }
    return true;
}
#endif

static void on_button_double_press(void) {
    ESP_LOGI(TAG, "button double-press ignored");
}

static void on_button_long_press(void) {
    // In SAFE mode the 5 s hold restarts normally (the user's way out
    // without USB); otherwise it resets setup.
    if (muse_bootguard_leave_safe("button held")) return;
    reset_setup_from_control("button long-press", SETUP_RESET_FORGET_WIFI);
}

#if !CONFIG_MUSE_ENABLED
#define LINK_WIFI_RETRY_MIN_US (30LL * 1000 * 1000)
#define LINK_WIFI_RETRY_MAX_US (5LL * 60 * 1000 * 1000)
#define LINK_WIFI_JOIN_TIMEOUT_MS 20000

// A paired Link whose boot join found no saved network (the router still
// starting after a power cut, say) has nothing else to rejoin it: wifi_mgr only
// reconnects after a first association. The heartbeat looks again, backing
// off, until one works; from then on wifi_mgr keeps it. (Muse's keeper does
// this on boards with the full UI.)
static void link_keep_wifi(void) {
    static bool joined_once;
    static int64_t next_try;
    static int64_t backoff = LINK_WIFI_RETRY_MIN_US;
    if (wifi_mgr_is_connected()) {
        joined_once = true;
        backoff = LINK_WIFI_RETRY_MIN_US;
        return;
    }
    if (joined_once || CONFIG_HOMEHUB_WIFI_SSID[0] || !config_setup_complete()) return;
    int64_t now = esp_timer_get_time();
    if (now < next_try || !operation_gate_take(0, "Wi-Fi rejoin")) return;
    char joined[WIFI_KNOWN_SSID_MAX + 1];
    app_wifi_join_t result = join_saved_networks(LINK_WIFI_JOIN_TIMEOUT_MS, JOIN_ANY,
                                                 true, joined);
    operation_gate_give();
    if (result == APP_WIFI_JOINED) {
        joined_once = true;
        ui_set_wifi(joined);
        ui_set_status("wifi_connected");
        led_status_set_state(LED_STATE_WIFI_CONNECTED);
        persist_connected_wifi_channel();
        return;
    }
    if (result != APP_WIFI_BUSY) {
        ui_set_status("wifi_failed");
        led_status_set_state(LED_STATE_ERROR);
    }
    next_try = now + backoff;
    backoff = backoff * 2 > LINK_WIFI_RETRY_MAX_US ? LINK_WIFI_RETRY_MAX_US : backoff * 2;
}
#endif


#if CONFIG_MUSE_ENABLED
// ---- Muse hooks (app.h) -----------------------------------------------------

void app_wifi_set_credentials(const char *ssid, const char *password, bool hidden) {
    if (!ssid || !ssid[0]) {
        wifi_known_forget_all();
        ui_set_wifi(NULL);
        return;
    }
    if (!wifi_known_remember(ssid, password ? password : "", hidden ? 1 : 0)) {
        ESP_LOGW(TAG, "failed to save wifi network");
    }
}

bool app_wifi_forget(const char *ssid) {
    return wifi_known_forget(ssid);
}

#define MUSE_VM_RETRY_MIN_US (5LL * 1000 * 1000)
#define MUSE_VM_RETRY_MAX_US (60LL * 1000 * 1000)

// Muse's keeper joins Wi-Fi but can't reach the VM: that fetches the VM list
// over HTTPS, which needs more stack than the keeper has, and by then there's
// seldom the internal RAM for a task of its own. So the heartbeat does it (as
// at boot), retrying until the session runs; from then on the session
// reconnects by itself.
static void muse_keep_vm_session(void) {
    static int64_t next_try;
    static int64_t backoff = MUSE_VM_RETRY_MIN_US;
    if (!wifi_mgr_is_connected() || !config_is_provisioned() || noise_ctrl_is_running()) {
        next_try = 0;
        backoff = MUSE_VM_RETRY_MIN_US;
        return;
    }
    int64_t now = esp_timer_get_time();
    if (now < next_try || !operation_gate_take(0, "Muse VM connect")) return;
    led_status_set_state(LED_STATE_WIFI_CONNECTED);
    // Back from a nap: the same VM with the same token, without fetching the
    // VM list again, which took most of the 15 s to reconnect. A refused
    // token is refreshed as usual (ws_auth_failed).
    bool connected = false;
    if (s_muse_resume_vm) {
        s_muse_resume_vm = false;
        connected = noise_ctrl_reconnect(strcmp(s_ui_wifi, "down") == 0 ? NULL : s_ui_wifi);
        if (connected) ESP_LOGI(TAG, "resuming the VM session from before the nap");
    }
    connected = connected
                || (ensure_access_token_ready_with_gate_held(false, true)
                    && connect_preferred_vm_with_gate_held(0));
    ui_set_status(connected ? "auth_ok" : "auth_failed");
    led_status_set_state(connected ? LED_STATE_AUTH_OK : LED_STATE_ERROR);
    operation_gate_give();
    if (!connected) {
        ESP_LOGW(TAG, "no VM session; retrying in %llds", (long long)(backoff / 1000000));
        next_try = now + backoff;
        backoff = backoff * 2 > MUSE_VM_RETRY_MAX_US ? MUSE_VM_RETRY_MAX_US : backoff * 2;
    }
}

// The heartbeat's pause, cut short once Muse joins Wi-Fi so the VM session
// starts at once. Napping off Wi-Fi, there's nothing for the heartbeat to do,
// and each tick wakes the CPU.
static void muse_heartbeat_pause(void) {
    xSemaphoreTake(s_muse_joined, pdMS_TO_TICKS(s_muse_napping ? 60000 : 5000));
}

app_wifi_join_t app_wifi_join_saved(int timeout_ms, bool first_only) {
    if (!operation_gate_take(0, "Muse Wi-Fi connect")) return APP_WIFI_BUSY;
    s_muse_napping = false;

    // Unpaired, the LED keeps showing the pairing state; Wi-Fi is Muse's alone.
    // With no network in range the LED and status stay as they were.
    bool paired = config_is_provisioned();
    char joined[WIFI_KNOWN_SSID_MAX + 1];
    app_wifi_join_t result = join_saved_networks(
        timeout_ms, first_only ? JOIN_FIRST : JOIN_ANY, paired, joined);
    if (result == APP_WIFI_JOINED) {
        ui_set_wifi(joined);
        ui_set_status("wifi_connected");
        persist_connected_wifi_channel();
        if (paired) xSemaphoreGive(s_muse_joined);   // muse_keep_vm_session()
    } else if (result == APP_WIFI_FAILED) {
        ui_set_status("wifi_failed");
        if (paired) led_status_set_state(LED_STATE_WS_DISCONNECTED);
    } else if (result == APP_WIFI_NOT_NEARBY) {
        s_muse_napping = true;   // off Wi-Fi until the next look
    }
    operation_gate_give();
    return result;
}

int64_t app_wifi_none_nearby_at(void) {
    return s_none_nearby_us;
}

bool app_wifi_nap(void) {
    if (!operation_gate_take(0, "Muse Wi-Fi nap")) return false;
    s_muse_resume_vm = s_muse_resume_vm || noise_ctrl_is_running();
    disconnect_vm_transports();
    wifi_mgr_disconnect();
    s_muse_napping = true;
    operation_gate_give();
    return true;
}
#endif  // CONFIG_MUSE_ENABLED

#if CONFIG_MUSE_ENABLED || CONFIG_HOMEHUB_VOICE
// Muse's and the voice board's own voice sessions reach the VM with these.
typedef struct {
    const char *want_vm;
    char *vm_id;
    size_t id_cap;
    char *vm_name;
    size_t name_cap;
    char *vm_token;
    bool ok;
    TaskHandle_t waiter;
} hatch_vm_request_t;

static const vm_info_t *find_vm_by_id(const vm_info_t *vms, int count, const char *want) {
    for (int i = 0; i < count; i++) {
        char id[128];
        if (vms[i].vm_id && strcmp(vms[i].vm_id, want) == 0) return &vms[i];
        if (vm_derive_id(vms[i].vm_url, id, sizeof(id)) && strcmp(id, want) == 0) {
            return &vms[i];
        }
    }
    return NULL;
}

// Reads and (on token refresh) writes NVS, so its stack is in internal RAM
// (the caller's may be in PSRAM) unless code and rodata run from PSRAM and the
// board puts setup task stacks there (helper_task.h): with live calls on, the
// StopWatch has no 8 KB internal block left once Wi-Fi and Link are up.
static void hatch_vm_task(void *arg) {
    hatch_vm_request_t *req = arg;
    if (config_is_provisioned() && operation_gate_take(pdMS_TO_TICKS(15000), "Muse VM lookup")) {
        vm_info_t vms[VM_API_MAX_VMS];
        int count = fetch_vms_with_refresh_with_gate_held(vms, VM_API_MAX_VMS);
        if (count > 0) {
            const vm_info_t *target = NULL;
            if (req->want_vm && req->want_vm[0]) {
                target = find_vm_by_id(vms, count, req->want_vm);
            }
            char preferred[256] = {0};
            if (!target && config_get_str("vm_url", preferred, sizeof(preferred))
                && preferred[0]) {
                target = vm_find_by_url(vms, count, preferred);
            }
            if (!target) target = vm_find_default(vms, count);
            const char *token = NULL;
            if (target && vm_connect_params(target, req->vm_id, req->id_cap, &token)) {
                req->vm_token = strdup(token);
                strlcpy(req->vm_name, target->vm_name ? target->vm_name : "", req->name_cap);
                req->ok = req->vm_token != NULL;
            }
            vm_list_free(vms, count);
        }
        operation_gate_give();
    }
    xTaskNotifyGive(req->waiter);
    stack_monitor_record(NULL);
    helper_task_delete(NULL);
}

bool app_hatch_vm_credentials(const char *want_vm, char *vm_id, size_t id_cap,
                              char *vm_name, size_t name_cap, char **vm_token) {
    hatch_vm_request_t req = {
        .want_vm = want_vm, .vm_id = vm_id, .id_cap = id_cap,
        .vm_name = vm_name, .name_cap = name_cap,
        .waiter = xTaskGetCurrentTaskHandle(),
    };
    if (helper_task_create(hatch_vm_task, "muse_vm", 8192, &req, 4, NULL) != pdPASS) {
        ESP_LOGW(TAG, "Muse VM lookup: no memory for its task");
        return false;
    }
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    *vm_token = req.vm_token;
    return req.ok;
}
#endif  // CONFIG_MUSE_ENABLED || CONFIG_HOMEHUB_VOICE

#if CONFIG_MUSE_ENABLED
void app_ble_companion_set(bool advertise) {
    if (advertise) start_ble_setup_server_if_needed();
    ble_server_set_companion_advertising(advertise);
    if (config_setup_complete()) ui_set_ble(advertise ? "companion" : "off");
}

bool app_confirm_pairing_press(int64_t pressed_after_us, bool talk_key) {
    factory_test_on_button_press();
    bool shown = prompt_shown();
    bool waiting = link_pairing_confirmation_required();
    if ((!shown && !waiting) || !ble_server_has_connection()) {
        return false;
    }
    if (talk_press_dismisses(talk_key)) {
        ESP_LOGI(TAG, "talk press on the re-setup prompt: dismissed (the talk key never confirms a re-setup)");
        app_dismiss_pairing_prompt();
        return true;
    }
    if (!shown || !waiting) {
        // The prompt isn't on show yet, or a takeover's hello is still being answered: the press is the prompt's,
        // and it confirms nothing.
        ESP_LOGI(TAG, "talk press didn't confirm (the prompt isn't on show, or its new hello is being answered)");
        return true;
    }
    uint32_t session_generation = link_pairing_confirm_active_session(pressed_after_us);
    if (session_generation) {
        notify_pairing_confirmed(session_generation);
        ESP_LOGI(TAG, "talk button confirmed active pairing session");
    } else {
        ESP_LOGI(TAG, "talk press didn't confirm (prompt not armed or expired, or the press began before it)");
    }
    return true;
}

static void reset_setup_task(void *arg) {
    (void)arg;
    reset_setup_from_control("Muse menu reset", SETUP_RESET_FORGET_WIFI);
    stack_monitor_record(NULL);
    vTaskDelete(NULL);
}

void app_reset_setup_async(void) {
    if (xTaskCreate(reset_setup_task, "muse_reset", 4096, NULL, 4, NULL) != pdPASS) {
        atomic_store_explicit(&s_setup_reset_pending, true, memory_order_release);
    }
}
#endif  // CONFIG_MUSE_ENABLED

#if CONFIG_MUSE_GADGET_BLE_AUDIO
#define CLEAR_ANSWER_WAIT_MS 5000   // the restart's bound on the sealed clear's answer

// The whole setup, Wi-Fi too, as before, unless the gadget was set up again
// since the clear was asked for. The sealed clear's answer is its result and
// goes out first: a success restarts once it's out, or the link has gone, or
// CLEAR_ANSWER_WAIT_MS passed (a 500 ms restart armed at once could beat an
// answer waiting for credit).
static void gadget_clear_run(unsigned setup_gen) {
    bool erased = reset_setup_checked("token proof clear", SETUP_RESET_FORGET_WIFI, &setup_gen,
                                      mg_ble_proof_clear_done, false);
    if (erased) {
        int64_t until = esp_timer_get_time() + (int64_t)CLEAR_ANSWER_WAIT_MS * 1000;
        while (mg_ble_proof_clear_owed() && esp_timer_get_time() < until) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (mg_ble_proof_clear_owed()) {
            ESP_LOGW(TAG, "setup cleared; its answer didn't go out within %d ms: restarting", CLEAR_ANSWER_WAIT_MS);
        }
        restart_after_setup_reset();
    }
}

static void gadget_clear_task(void *arg) {
    gadget_clear_run((unsigned)(uintptr_t)arg);
    stack_monitor_record(NULL);
    vTaskDelete(NULL);
}

void app_gadget_clear_setup(void) {
    unsigned gen = atomic_load_explicit(&s_setup_gen, memory_order_acquire);
    // Off the BLE worker: the reset waits for the operation gate.
    if (xTaskCreate(gadget_clear_task, "mg_clear", 4096, (void *)(uintptr_t)gen, 4, NULL) != pdPASS) {
        atomic_store_explicit(&s_gadget_clear_gen, gen, memory_order_relaxed);
        atomic_store_explicit(&s_gadget_clear_pending, true, memory_order_release);
    }
}

// A token proof clear deferred to the app task (every main loop, SAFE's too).
static void gadget_clear_poll(void) {
    if (atomic_exchange_explicit(&s_gadget_clear_pending, false, memory_order_acq_rel)) {
        gadget_clear_run(atomic_load_explicit(&s_gadget_clear_gen, memory_order_relaxed));
    }
}
#endif

// ---- VM transport status forwarding ----------------------------------------

static void ws_unpaired_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(300));
    reset_setup_from_control("server unpair (node.unpaired)", SETUP_RESET_KEEP_WIFI);
    stack_monitor_record(NULL);
    vTaskDelete(NULL);
}

#if CONFIG_MUSE_GADGET_BLE_SESSION
// The device session's status on a BLE-only gadget (noise_ctrl_ble_start):
// the session is the phone's relay, so only a server unpair acts here, as on
// Wi-Fi (it was dropped, and the local setup outlived the unpair).
static void on_ble_session_status(const char *status) {
    if (strcmp(status, "ws_unpaired") != 0) return;
    ESP_LOGW(TAG, "server sent node.unpaired over the relay — clearing credentials and restarting");
    if (xTaskCreate(ws_unpaired_task, "ws_unpair", 4096, NULL, 4, NULL) != pdPASS) {
        // On the session's task: a reset inline would wait for that task.
        ESP_LOGE(TAG, "server unpair worker unavailable; deferring reset");
        atomic_store_explicit(&s_unpair_pending, true, memory_order_release);   // an unpair keeps Wi-Fi
    }
}
#endif

static void on_ws_control_status(const char *status) {
    ble_server_send_status(status);
    ui_set_status(status);
    if (strcmp(status, "ws_connected") == 0) {
        strcpy(s_ui_ws, "up");
        ESP_LOGI(TAG, "control WebSocket connected");
#if CONFIG_HOMEHUB_TUNNEL
        // Control is up, but the data-plane tunnel (multiplexed stream 2) opens
        // separately and can be reset/rejected independently — so DON'T claim
        // it's up here. Show "tunnel connecting" (yellow); the heartbeat drives
        // the LED green only once noise_tunnel_is_connected() is actually true.
        led_status_set_state(LED_STATE_VM_OK);
#else
        // No tunnel on this build: the control session is the whole connection.
        led_status_set_state(LED_STATE_WS_CONNECTED);
#endif
        // Bring up the L3 netif (idempotent; enables NAPT). Link state is
        // reconciled with the real tunnel status in the heartbeat.
        tunnel_ensure_started();
    } else if (strcmp(status, "ws_disconnected") == 0) {
        strcpy(s_ui_ws, "down");
        strcpy(s_ui_raw, "down");
        ESP_LOGI(TAG, "control WebSocket disconnected");
        led_status_set_state(LED_STATE_WS_DISCONNECTED);
        tunnel_netif_set_link(false);
#if CONFIG_HOMEHUB_BLE_COMMANDS
        ble_commands_session_ended();   // close what Muse's BLE commands opened
#endif
    } else if (strcmp(status, "ws_unpaired") == 0) {
        strcpy(s_ui_ws, "down");
        ESP_LOGW(TAG, "server sent node.unpaired — clearing credentials and restarting");
        if (xTaskCreate(ws_unpaired_task, "ws_unpair", 4096, NULL, 4, NULL)
            != pdPASS) {
            // This callback runs on the Noise control task. Resetting inline
            // would make noise_ctrl_disconnect() wait for its own task to exit.
            ESP_LOGE(TAG, "server unpair worker unavailable; deferring reset");
            atomic_store_explicit(&s_unpair_pending, true, memory_order_release);
        }
    } else if (strcmp(status, "ws_auth_failed") == 0
               || strcmp(status, "ws_refresh_needed") == 0) {
        strcpy(s_ui_ws, "down");
        strcpy(s_ui_raw, "down");
        led_status_set_state(LED_STATE_WS_DISCONNECTED);
        tunnel_netif_set_link(false);
        ESP_LOGW(TAG, "control WebSocket needs fresh VM credentials: %s", status);
        schedule_vm_auth_refresh();
    }
}

// Validates a freshly-installed OTA image, or rolls it back. Spawned once at
// startup. Marking the running image valid (a) commits a PENDING_VERIFY image
// so the bootloader stops trying to revert it, and (b) blesses a normal boot
// so the running slot becomes a valid rollback target for the *next* OTA.
// We gate validation on the control WS coming up: an image that can't reach
// it can't reach Muse at all, so reverting is the way to keep the device
// working.
static void ota_verify_task(void *arg) {
    (void)arg;
    int64_t deadline = esp_timer_get_time() + OTA_VERIFY_TIMEOUT_US;
    while (esp_timer_get_time() < deadline) {
        if (noise_ctrl_is_connected()) {
            if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
                ESP_LOGI(TAG, "OTA image validated (control WS up)");
                ota_verify_forget();
            } else {
                ESP_LOGE(TAG, "esp_ota_mark_app_valid_cancel_rollback failed");
            }
            stack_monitor_record(NULL);
            vTaskDelete(NULL);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (s_ota_pending_verify) {
        ESP_LOGE(TAG, "OTA verify timed out; rolling back to previous firmware");
        ota_verify_forget();
        stack_monitor_record(NULL);
        esp_ota_mark_app_invalid_rollback_and_reboot();
        // Only returns when there is no valid partition to revert to.
        ESP_LOGE(TAG, "rollback failed: no valid partition to revert to");
    } else {
        ESP_LOGW(TAG, "running image not validated (control WS never came up)");
    }
    stack_monitor_record(NULL);
    vTaskDelete(NULL);
}

// ---- Heap snapshot helper ---------------------------------------------------

static void heap_snapshot(const char *label) {
    size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t largest_int = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t free_dma = heap_caps_get_free_size(MALLOC_CAP_DMA);
    size_t largest_dma = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
    size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "HEAP %-20s  int=%5uK/%5uK  dma=%5uK/%5uK  psram=%5uK",
             label,
             (unsigned)(free_int / 1024), (unsigned)(largest_int / 1024),
             (unsigned)(free_dma / 1024), (unsigned)(largest_dma / 1024),
             (unsigned)(free_psram / 1024));
}

// ---- Entry point -----------------------------------------------------------

static void *psram_malloc(size_t sz) {
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM);
    if (!p) p = malloc(sz);
    return p;
}

#if CONFIG_MUSE_GADGET_BLE_STANDALONE
// A BLE-only musegadgets gadget (CONFIG_MUSE_GADGET_BLE_STANDALONE). Wi-Fi,
// the Muse session, the tunnel and OTA never start, so their RAM stays free.
// Link's BLE setup still runs, without Wi-Fi: until the Muse app has set the
// gadget up (token-only provision_v2, confirmed with the button) it
// advertises setup, taking turns with the musegadgets UUID from the same
// address; afterwards only the musegadgets UUID advertises.
static void log_banner(const esp_app_desc_t *app_desc);

static void __attribute__((noreturn)) run_ble_standalone(void) {
    ESP_LOGI(TAG, "BLE-only musegadgets gadget: Wi-Fi and the Muse session stay off");
#if CONFIG_MUSE_GADGET_BLE_SMP
    // An image a BLE update installed boots once, pending: it's kept at the
    // boot's healthy mark (the boot guard's: reachable and 30 s up), by itself
    // or for the client's confirm (mg_ble.c, smp/mg_smp.h), and a reset
    // before that boots the old image again. Never marked valid here.
#else
    // Nothing here can confirm an OTA image the way the control session does;
    // an image that got this far is good.
    esp_ota_mark_app_valid_cancel_rollback();
#endif

    // Set up means the setup marker and the proof key, both committed by
    // token-only provisioning. Anything less (a power cut midway, or a setup
    // from Wi-Fi firmware, which left no key) can't pass the token proof and
    // would refuse setup again, so start over.
    bool setup_complete = config_setup_complete();
    bool have_key = config_key_lookup("mg_proof_k") == CONFIG_KEY_FOUND;
    bool partial = setup_complete
        ? !have_key
        : have_key || config_is_provisioned() || config_wifi_skipped();
    if (partial) {
        ESP_LOGW(TAG, "partial gadget setup at boot (setup=%d key=%d); clearing for a fresh setup",
                 setup_complete, have_key);
        if (!config_clear_setup()) {
            ESP_LOGE(TAG, "partial setup deletion could not be verified");
        }
        setup_complete = false;
        mg_glue_setup_changed();
    }
    s_setup_stage = setup_complete ? "done" : "idle";
    ui_set_ble("musegadgets");
    // Link's Wi-Fi setup paths stay out of this build (on_provision is token-only).
    (void)on_wifi_scan;
    (void)on_ble_ota;
    (void)accept_pairing_credentials;
    (void)complete_setup_and_stop_ble;
    (void)remember_joined_wifi;
    // Nor its VM commands (on_ws_command): the phone picks the VM.
    (void)list_vms_command;
    (void)json_strdup_string;
    (void)set_vm_with_gate_held;
    (void)reset_default_vm_with_gate_held;
#if CONFIG_HOMEHUB_TUNNEL
    (void)discover_task;
    (void)discover_try_begin;
    (void)start_discover_task;
#endif
    (void)start_wifi_join_ota_if_requested;
    start_ble_setup_server_if_needed();
    // The recovery tier (BLE) is up: 30 s from now this boot counts as healthy
    // for the boot guard (muse_bootguard.h), if BLE advertised or
    // connected by then; a boot that never did counts as failed.
    muse_bootguard_set_reachable(ble_server_ever_reachable);
    muse_bootguard_set_still_reachable(ble_server_reachable_now);
    muse_bootguard_arm();
    log_banner(esp_app_get_description());   // after BLE is up (see log_banner)
#if !CONFIG_MUSE_ENABLED
    // Muse boards read their own buttons (the talk button confirms pairing).
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    button_set_confirm(on_button_confirm);
#endif
    if (!button_init(on_button_short_press, on_button_double_press, on_button_long_press)) {
        ESP_LOGW(TAG, "button init failed");
    }
#endif
    if (!setup_complete) {
        open_setup_window("boot: not set up");
        ESP_LOGI(TAG, "BLE setup advertising; press the button to confirm pairing");
    } else {
        ESP_LOGI(TAG, "set up; long-press reset (or the token proof's clear) to set up again");
    }
#if CONFIG_HOMEHUB_VOICE
    voice_init();
#endif
#if CONFIG_MUSE_GADGET_BLE_SESSION
    // The gadget's own VM session, carried by the phone over BLE
    // (mg_command_session): the device commands, results and requests a
    // Wi-Fi gadget has on its session, from the same code (noise_control.cpp).
    noise_ctrl_set_command_cb(on_ws_command);
    noise_ctrl_set_status_cb(on_ble_session_status);   // a server unpair over the relay too
    if (!noise_ctrl_ble_start(identity_node_id(), identity_ble_name())) {
        ESP_LOGW(TAG, "device session unavailable");
    }
    mg_face_start();   // the avatar face: reads its picture over this session
#endif
    heap_snapshot("ble-only ready");

    stack_monitor_t stack = STACK_MONITOR_INIT;
    for (unsigned tick = 0;; tick++) {
        // A factory reset covers an unpair queued alongside it.
        bool factory_reset = atomic_exchange_explicit(&s_setup_reset_pending, false, memory_order_acq_rel);
        bool unpair = atomic_exchange_explicit(&s_unpair_pending, false, memory_order_acq_rel);
        if (factory_reset) {
            reset_setup_from_control("deferred setup reset", SETUP_RESET_FORGET_WIFI);
        } else if (unpair) {
            reset_setup_from_control("deferred unpair", SETUP_RESET_KEEP_WIFI);
        }
        gadget_clear_poll();
        vTaskDelay(pdMS_TO_TICKS(1000));
        muse_bootguard_tick_reachable();   // stays reachable, not only becomes reachable
        mg_face_tick();   // the avatar face's worker, only while it has work (mg_face.h)
        if (tick == 5) muse_boot_marks_log("link.main");   /* after slow log captures attach */
        if (tick == 5) owner_wipe_replay();   /* Muse is up by now */
        owner_wipe_retire();   /* a cleanup whose passcode save was still pending */
        if (tick % 30) continue;
        ESP_LOGI(HEARTBEAT_TAG, "hb t=%llds ble-only setup=%s client=%s vm=%s int=%uK/%uK min=%uK",
                 esp_timer_get_time() / 1000000, s_setup_stage,
                 mg_ble_connected() ? "connected" : "none",
                 noise_ctrl_is_connected() ? "up" : "down",   // the device session over BLE
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024));
        stack_monitor_record(&stack);
    }
}
#endif

// The startup banner. A BLE-only gadget prints it once BLE advertises
// (run_ble_standalone): its lines are clocked out at the console's baud rate,
// and before BLE they held the first advertisement back (~200 ms on the
// ESP-Mosaico's 115200 UART, from boot marks).
static void log_banner(const esp_app_desc_t *app_desc) {
    char sn[CUSTOMER_PRODUCT_INFO_SN_LEN + 1] = {0};
    char colour[CUSTOMER_PRODUCT_INFO_TEXT_LEN + 1] = {0};
    char region[CUSTOMER_PRODUCT_INFO_TEXT_LEN + 1] = {0};
    bool have_sn = customer_product_info_get_sn(sn, sizeof(sn)) == ESP_OK;
    bool have_colour = customer_product_info_get_colour_text(colour, sizeof(colour)) == ESP_OK;
    bool have_region = customer_product_info_get_region_text(region, sizeof(region)) == ESP_OK;
    ESP_LOGI(TAG, "====== " CONFIG_GADGET_PRODUCT_NAME " ======");
    ESP_LOGI(TAG, "  Node:     %s", identity_node_id());
    ESP_LOGI(TAG, "  Version:  %s", app_desc ? app_desc->version : "?");
    ESP_LOGI(TAG, "  Serial:   %s", have_sn ? sn : "(none)");
    ESP_LOGI(TAG, "  Colour:   %s", have_colour ? colour : "(none)");
    ESP_LOGI(TAG, "  Region:   %s", have_region ? region : "(none)");
    ESP_LOGI(TAG, "  Verify:   %s", link_pairing_sign_factory_test());
    // Whether there is one, its length and a SHA-256 prefix: never any of its
    // characters (token_fp.h).
    char sdk_fp[TOKEN_FP_TEXT_LEN];
    ESP_LOGI(TAG, "  SDK token:  %s", token_fp_text(identity_sdk_token(), sdk_fp));
    if (identity_sdk_token_changed_since_pairing(NULL, 0)) {
        ESP_LOGW(TAG, "  Paired with another SDK token, not this one. Pair again in the "
                      "Muse app to use it.");
    }
    ESP_LOGI(TAG, "========================");
}

#if CONFIG_MUSE_BOOTGUARD && CONFIG_MUSE_BOOTGUARD_BLE_REACHABLE && !CONFIG_MUSE_GADGET_BLE_STANDALONE
static void guard_tick(void *arg) {
    (void)arg;
    muse_bootguard_tick_reachable();
}
#endif

#if CONFIG_MUSE_BOOTGUARD && CONFIG_MUSE_GADGET_BLE_AUDIO && !CONFIG_MUSE_GADGET_BLE_STANDALONE
// SAFE mode on a Wi-Fi + BLE gadget (muse_bootguard.h): Bluetooth only.
// Link setup (token-only: device_info says wifi "none"), musegadgets and the
// BLE update (SMP) come up as on a BLE-only gadget; Wi-Fi, the Muse session,
// the tunnel and Wi-Fi OTA stay off this boot, so none of their code runs
// while the boot guard is escaping a crash loop (AGENTS.md, Recovery). The
// tiers are up before anything else: the boot guard counts this boot healthy
// once BLE advertised or connected and 30 s passed.
static void __attribute__((noreturn)) run_safe_bluetooth_only(void) {
    ESP_LOGW(TAG, "SAFE mode: Bluetooth only (Link setup, musegadgets, the BLE update); "
                  "Wi-Fi, the Muse session and Wi-Fi OTA stay off this boot");
    bool setup_complete = config_setup_complete();
    s_setup_stage = setup_complete ? "done" : "idle";
    start_ble_setup_server_if_needed();
    muse_bootguard_set_reachable(ble_server_ever_reachable);
    muse_bootguard_set_still_reachable(ble_server_reachable_now);
    muse_bootguard_arm();
    log_banner(esp_app_get_description());
    if (!setup_complete) {
        open_setup_window("SAFE mode: not set up");
    }
    stack_monitor_t stack = STACK_MONITOR_INIT;
    for (unsigned tick = 0;; tick++) {
        gadget_clear_poll();
        vTaskDelay(pdMS_TO_TICKS(1000));
        muse_bootguard_tick_reachable();   // stays reachable
        if (tick % 30) continue;
        ESP_LOGI(HEARTBEAT_TAG, "hb t=%llds SAFE ble-only setup=%s client=%s int=%uK/%uK min=%uK",
                 esp_timer_get_time() / 1000000, s_setup_stage,
                 mg_ble_connected() ? "connected" : "none",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                 (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024));
        stack_monitor_record(&stack);
    }
}
#endif

void app_run(void) {
    cJSON_Hooks hooks = { .malloc_fn = psram_malloc, .free_fn = free };
    cJSON_InitHooks(&hooks);

    s_operation_gate = xSemaphoreCreateBinary();
#if CONFIG_MUSE_ENABLED
    s_muse_joined = xSemaphoreCreateBinary();
#endif
    // Static, so they can't fail to allocate: a NULL lock made every take and
    // give a no-op, silently ending the pair's locking.
    static StaticSemaphore_t auth_lock_buf, setup_window_lock_buf;
    s_auth_lock = xSemaphoreCreateMutexStatic(&auth_lock_buf);
    s_setup_window_lock = xSemaphoreCreateMutexStatic(&setup_window_lock_buf);
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    static StaticSemaphore_t session_tokens_lock_buf;
    s_session_tokens_lock = xSemaphoreCreateMutexStatic(&session_tokens_lock_buf);
#endif
    if (!s_operation_gate || xSemaphoreGive(s_operation_gate) != pdTRUE) {
        ESP_LOGE(TAG, "failed to initialize setup operation gate");
        abort();
    }

    config_store_init();
    muse_boot_mark("nvs");
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // A re-provisioning cut short by a power loss left the old setup aside:
    // put it back before anything reads the setup (with its clips).
    // A failed restore leaves the marker, so boot erases the clips.
    // An owner change whose cleanup a power cut stopped (OWNER_WIPE_KEY): due if its setup committed (no journal
    // left open); a setup rolled back here never changed hands.
    bool owner_wipe = config_key_lookup(OWNER_WIPE_KEY) == CONFIG_KEY_FOUND;
    bool rolled_back = config_reprovision_open();
    if (config_reprovision_recover() == CONFIG_RECOVER_RESTORED) (void)config_erase_key("mg_q_forget");
    if (owner_wipe && !rolled_back) {
        s_owner_wipe_due = true;   // run once Muse is up (owner_wipe_replay)
    } else if (owner_wipe) {
        (void)config_erase_key(OWNER_WIPE_KEY);
    }
    muse_boot_mark("reprovision");   /* flash work before BLE: its own mark in the boot's marks line */
#endif
    wifi_known_init();

#if CONFIG_ESP_HOSTED_ENABLED
    wifi_mgr_init();   /* identity_init() reads the STA MAC from the coprocessor */
#endif
    identity_init();
    muse_boot_mark("identity");
#if CONFIG_MUSE_ENABLED
    muse_glue_storage_ready();
#endif
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    mg_glue_start();
    // A setup committed but cut short before the last owner's clips went:
    // they go now, before Bluetooth starts.
    if (config_key_lookup("mg_q_forget") == CONFIG_KEY_FOUND && mg_glue_queue_forget("setup commit cut short")) {
        (void)config_erase_key("mg_q_forget");
    }
#endif

    muse_boot_mark("mg_glue");
    const esp_app_desc_t *app_desc = esp_app_get_description();
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
    log_banner(app_desc);
#endif

    muse_boot_mark("banner");
    // Setup offers and commits the new-setup id (identity.h).
    link_pairing_init(identity_setup_node_id(), identity_device_id(), identity_mac(),
                      app_desc ? app_desc->version : "unknown", identity_sdk_token());
#if CONFIG_MUSE_GADGET_BLE_STANDALONE
    link_pairing_set_gadget(LINK_WIFI_NONE, true);
#elif CONFIG_MUSE_GADGET_BLE_AUDIO
    // SAFE mode is Bluetooth only (run_safe_bluetooth_only): wifi "none", so
    // ble_server.c refuses a setup with an ssid and the app sets up token-only.
    link_pairing_set_gadget(muse_bootguard_mode() == MUSE_BOOT_SAFE ? LINK_WIFI_NONE : LINK_WIFI_OPTIONAL, true);
#endif
    vm_api_set_sdk_token(identity_sdk_token());
#if CONFIG_GADGET_SDK_TOKEN_CONSOLE && !CONFIG_MUSE_ENABLED
    // Muse boards' own console takes the command (muse_glue_start).
    sdk_token_console_start();
#endif

    if (!led_status_init()) {
        ESP_LOGW(TAG, "LED init failed — continuing without status LED");
    }
    led_status_set_state(LED_STATE_BOOT);
    muse_boot_mark("led");

    heap_snapshot("after config+id");
#if CONFIG_MUSE_GADGET_BLE_STANDALONE
    run_ble_standalone();
#endif
#if CONFIG_MUSE_BOOTGUARD && CONFIG_MUSE_GADGET_BLE_AUDIO && !CONFIG_MUSE_GADGET_BLE_STANDALONE
    if (muse_bootguard_mode() == MUSE_BOOT_SAFE) {
        run_safe_bluetooth_only();   // before Wi-Fi: SAFE is Bluetooth only
    }
#endif

    wifi_mgr_init();
    heap_snapshot("after wifi_mgr_init");

    noise_ctrl_init(identity_node_id(), identity_ble_name(), on_ws_control_status);
    noise_ctrl_set_command_cb(on_ws_command);
    noise_ctrl_set_agent_name_cb(led_status_set_title);
    mg_face_start();   // the avatar face: reads its picture over this session
    heap_snapshot("after noise_ctrl_init");
#if CONFIG_HOMEHUB_BLE_COMMANDS
    ble_commands_init(&s_ble_cmd_ops);
#endif
#if CONFIG_HOMEHUB_BLE_PERSISTENT
    ble_basic_register();
#endif

    // Arm OTA rollback verification. If the running image was just installed
    // by an OTA update it boots as PENDING_VERIFY and must reach the control WS
    // within OTA_VERIFY_TIMEOUT_US, else the bootloader reverts it on reboot.
    // The one exception is the ESP-Mosaico in Vibe Mode: its Vibe Mode
    // firmware installs apps itself and leaves them PENDING_VERIFY, and that
    // is nothing to roll back (ota_installed_by_vibe_mode checks the board,
    // the build and the flash layout). Every other PENDING_VERIFY image
    // a Wi-Fi OTA installed is checked; a Bluetooth update's (MCUmgr SMP) is
    // kept at SMP's own mark and never rolled back here.
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    if (running && esp_ota_get_state_partition(running, &ota_state) == ESP_OK
        && ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
        if (!ota_installed_by_vibe_mode()) {
#if CONFIG_MUSE_GADGET_BLE_SMP
            // An image a Wi-Fi OTA didn't record came from a Bluetooth update
            // (MCUmgr SMP): SMP keeps it at its own mark (the control
            // session below, or BLE reachable without Wi-Fi: mg_glue.c), and
            // nothing here rolls it back; a boot that never gets there goes
            // back to the old image at its next reset, as any test boot does.
            s_ota_pending_verify = ota_verify_recorded_for_running();
#else
            s_ota_pending_verify = true;
#endif
            ESP_LOGW(TAG, "running a PENDING_VERIFY OTA image (%s); awaiting health check",
                     s_ota_pending_verify ? "a Wi-Fi OTA" : "a Bluetooth update, kept at its own mark");
        } else if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
            ESP_LOGI(TAG, "PENDING_VERIFY image installed by Vibe Mode; marked valid");
        }
    }
    if (!s_ota_pending_verify) {
        ota_verify_forget();   // an update that never booted
    }
    xTaskCreate(ota_verify_task, "ota_verify", 4096, NULL, 4, NULL);

    bool setup_complete = config_setup_complete();
    bool provisioned = config_is_provisioned();

    if (CONFIG_HOMEHUB_WIFI_SSID[0]) {
        // Dev override supplies Wi-Fi from menuconfig and may run token-only in
        // NVS, so don't treat that as a partial pair to wipe.
        if (!setup_complete && provisioned) {
            setup_complete = config_mark_setup_complete();
        }
    } else {
        char probe_ssid[33] = {0};
        bool have_wifi = config_get_str("ssid", probe_ssid, sizeof(probe_ssid))
                         && probe_ssid[0];
        // A gadget's token-only setup skipped Wi-Fi on purpose (written
        // before its tokens, so a partial one never looks like a Wi-Fi pair).
        bool wifi_skipped = config_wifi_skipped();
        if (!setup_complete && provisioned && have_wifi && !wifi_skipped && !GADGET_PROOF) {
            // Legacy pair from firmware predating the setup_complete marker. Not on a gadget: there the
            // marker goes last, with the proof key (commit_setup), so a pair without it is a setup cut short
            // (the tokens saved, the key not), cleared below as any partial one.
            setup_complete = config_mark_setup_complete();
        } else if (!setup_complete && (provisioned || wifi_skipped)) {
            // Tokens without the marker (or a gadget's token-only setup that
            // skipped Wi-Fi without it): a half-written pair. Clear it so we
            // boot clean instead of auto-reconnecting half-paired. Saved Wi-Fi
            // alone is an unpaired device (an unpair keeps it), not a partial
            // pair: keep it. A token-only setup goes whole, its Wi-Fi skip
            // included, as before.
            ESP_LOGW(TAG, "partial setup at boot (wifi=%d token=%d skipped=%d); clearing for clean pair",
                     have_wifi, provisioned, wifi_skipped);
            if (!(wifi_skipped ? config_clear_setup() : config_clear_pairing())) {
                ESP_LOGE(TAG, "partial setup deletion could not be verified");
            }
            provisioned = false;
        } else if (setup_complete && !provisioned
                   && config_key_lookup("access_token") == CONFIG_KEY_NOT_FOUND
                   && config_key_lookup("auth_token") == CONFIG_KEY_NOT_FOUND) {
            // The marker with no device credentials: an unpair cut short after
            // erasing them (config_unpair() erases the marker last). Finish it
            // so the device can pair again; Wi-Fi stays.
            ESP_LOGW(TAG, "setup done but no device credentials; finishing the unpair");
            if (!config_unpair()) {
                ESP_LOGE(TAG, "setup deletion could not be verified");
            }
            setup_complete = false;
        } else if (setup_complete && !have_wifi && WIFI_WITHOUT_PAIRING && !wifi_skipped) {
            // Muse can forget the network after pairing. With no Wi-Fi and
            // pairing refused once setup is done, the device would be stuck,
            // so start over and let the app pair it again.
            ESP_LOGW(TAG, "setup done but no saved wifi; clearing for a fresh pair");
            if (!config_unpair()) {
                ESP_LOGE(TAG, "setup deletion could not be verified");
            }
            setup_complete = false;
            provisioned = false;
        }
    }

    // A gadget set up with no proof key has no owner the token proof can match (a pair kept from firmware
    // before the key, or one cut short): start over rather than run set up with nobody able to prove it (as
    // run_ble_standalone() does for the BLE-only gadget).
    if (GADGET_PROOF && setup_complete && config_key_lookup("mg_proof_k") == CONFIG_KEY_NOT_FOUND) {   /* a read error never clears */
        ESP_LOGW(TAG, "set up with no proof key at boot; clearing for a fresh setup");
        if (!config_clear_setup()) {
            ESP_LOGE(TAG, "setup deletion could not be verified");
        }
        setup_complete = false;
        provisioned = config_is_provisioned();
    }

    // Restore endpoints only after saved setup has been validated or repaired.
    if (setup_complete && provisioned) {
        char url_buf[256] = {0};
        if (config_get_str("api_url_v2", url_buf, sizeof(url_buf)) && url_buf[0]) {
            vm_api_set_base_url(url_buf);
        }
        if (config_get_str("noise_host", url_buf, sizeof(url_buf)) && url_buf[0]) {
            noise_ctrl_set_host(url_buf);
        }
    } else {
        config_erase_key("api_url");
        config_erase_key("api_url_v2");
        config_erase_key("noise_host");
    }

    bool skip_boot_scan = false;
    if (setup_complete && !CONFIG_HOMEHUB_WIFI_SSID[0]) {
        char hint_ssid[33] = {0};
        if (config_get_str("ssid", hint_ssid, sizeof(hint_ssid))
            && config_key_lookup("password") == CONFIG_KEY_FOUND
            && restore_wifi_channel_hint(hint_ssid)) {
            skip_boot_scan = true;
            ESP_LOGI(TAG, "saved wifi channel available; skipping boot scan");
        }
    }

    if (setup_complete) {
        if (!skip_boot_scan) {
            vTaskDelay(pdMS_TO_TICKS(500));
            int n = wifi_mgr_scan_and_cache();
            ESP_LOGI(TAG, "boot scan cached %d APs", n);
            heap_snapshot("after wifi_scan");
        } else {
            heap_snapshot("boot scan skipped");
        }
    }

    s_setup_stage = setup_complete ? "done" : "idle";
#if CONFIG_MUSE_ENABLED
    // Muse's talk button confirms pairing and its menu resets setup; the Link
    // button GPIO may be a display or codec pin on these boards.
    (void)on_button_short_press;
    (void)on_button_double_press;
    (void)on_button_long_press;
#else
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    button_set_confirm(on_button_confirm);
#endif
    if (!button_init(on_button_short_press, on_button_double_press,
                     on_button_long_press)) {
        ESP_LOGW(TAG, "button init failed — physical setup reset unavailable");
    }
#endif
#if CONFIG_HOMEHUB_WAVESHARE_154G_SHTC3
    // Before voice_init(): the voice task may use the same I2C bus.
    waveshare_154g_shtc3_init();
#endif
#if CONFIG_HOMEHUB_VOICE
    voice_init();
#endif
#if CONFIG_HOMEHUB_SENSECAP_SENSORS
    sensecap_sensors_init();
#endif
#if CONFIG_HOMEHUB_RETERMINAL_SHT4X
    reterminal_sht4x_init();
#endif
#if CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_UC8179 || \
    CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_SPECTRA6 || \
    CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_IT8951
    reterminal_battery_init();
#endif

    if (!setup_complete) {
        // Unpaired devices advertise automatically — no button press is needed
        // to become discoverable. Pairing enforces the configured confirmation policy.
        open_setup_window("boot: unpaired");
        ESP_LOGI(TAG, "BLE advertising; press the button to confirm pairing");
        vTaskDelay(pdMS_TO_TICKS(500));
        if (!schedule_scan_refresh(false, NULL)) {
            ESP_LOGW(TAG, "background boot scan unavailable");
        }
    } else {
        ui_set_ble("off");
        ESP_LOGI(TAG, "BLE setup disabled; long-press reset to pair again");
#if CONFIG_HOMEHUB_BLE_PERSISTENT
        // BLE stays up beside Wi-Fi: bring the stack up before the VM session
        // fragments internal RAM, and advertise the basic service slowly.
        start_ble_setup_server_if_needed();
        ble_server_set_companion_advertising(true);
        ble_coex_set_active(true);
        ui_set_ble("companion");
#endif
#if CONFIG_MUSE_ENABLED && CONFIG_SPIRAM && !CONFIG_MUSE_BOARD_CROWPANEL_ADVANCE_43 && \
    !CONFIG_MUSE_BOARD_WAVESHARE_S3_175 && !CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
        // Muse may turn on its BLE companion later. The controller needs a
        // 30 KB internal block that TLS and the VM session leave fragmented,
        // so bring the stack up now; it stays silent until advertising is on.
        // The CrowPanel starts it lazily instead, after muse_app_run() has
        // reserved its internal I2S DMA buffers. So do the 1.75 and 1.75C:
        // the idle stack leaves no 8 KB block for the muse_vm task and chat
        // never connects (#351).
        start_ble_setup_server_if_needed();
#elif CONFIG_MUSE_GADGET_BLE_AUDIO && !CONFIG_MUSE_BOARD_CROWPANEL_ADVANCE_43
        // musegadgets BLE audio advertises from here on.
        start_ble_setup_server_if_needed();
#endif
    }
#if CONFIG_MUSE_BOOTGUARD && !CONFIG_MUSE_BOOTGUARD_BLE_REACHABLE
    // No musegadgets BLE (Wi-Fi Muse, Link only): healthy after 30 s of uptime,
    // with no reachable requirement and never a reset for being out of reach:
    // BLE is off or silent once set up here, and a
    // Wi-Fi or VM outage isn't a crash. The crash count works as everywhere.
    muse_bootguard_arm();
#elif CONFIG_MUSE_BOOTGUARD && !CONFIG_MUSE_GADGET_BLE_STANDALONE
    // The recovery tier (BLE) is up: 30 s from now this boot counts as healthy
    // for the boot guard (muse_bootguard.h) if BLE advertised or
    // connected by then; Wi-Fi isn't part of it. The stay-reachable check
    // ticks every second on a timer: the heartbeat loop below sleeps
    // up to a minute.
    muse_bootguard_set_reachable(ble_server_ever_reachable);
    muse_bootguard_set_still_reachable(ble_server_reachable_now);
    muse_bootguard_arm();
    {
        const esp_timer_create_args_t t = { .callback = guard_tick, .name = "guard_tick" };
        esp_timer_handle_t h;
        if (esp_timer_create(&t, &h) != ESP_OK || esp_timer_start_periodic(h, 1000 * 1000) != ESP_OK) {
            ESP_LOGE(TAG, "boot guard: no stay-reachable timer");
        }
    }
#endif

    // Dev override: CONFIG_HOMEHUB_WIFI_SSID lets us skip BLE provisioning
    // entirely so we can iterate on tunnel throughput without re-pairing
    // each flash. When set, we connect to the override SSID and try to
    // bring up the tunnel using whatever device token pair is in NVS. If no
    // override is set, check NVS for previously-provisioned creds (the
    // provision action stores ssid/password/access_token there). If those
    // are present, reconnect automatically — the user shouldn't have to
    // re-pair via BLE after every flash.
    const char *ovr_ssid = CONFIG_HOMEHUB_WIFI_SSID;
    const char *ovr_pwd  = CONFIG_HOMEHUB_WIFI_PASSWORD;

    char nvs_ssid[33] = {0};
    char nvs_pwd[65] = {0};

    const char *wifi_ssid = NULL;
    const char *wifi_pwd = NULL;

    if (ovr_ssid[0]) {
        // Menuconfig override takes priority.
        wifi_ssid = ovr_ssid;
        wifi_pwd = ovr_pwd;
        ESP_LOGI(TAG, "wifi override active, connecting to %s", wifi_ssid);
    } else if ((setup_complete || provisioned || WIFI_WITHOUT_PAIRING)
               && config_get_str("ssid", nvs_ssid, sizeof(nvs_ssid))
               && config_get_str("password", nvs_pwd, sizeof(nvs_pwd))) {
        // Previously provisioned via BLE — auto-reconnect, to whichever saved
        // network is in range. An unpaired Link keeps its saved networks but
        // joins only while pairing provisions one.
        memset(nvs_pwd, 0, sizeof(nvs_pwd));
        wifi_ssid = nvs_ssid;
        ESP_LOGI(TAG, "found provisioned creds in NVS, reconnecting (first: %s)", wifi_ssid);
    }

    if (wifi_ssid) {
        ui_set_status("wifi_connecting");
        led_status_set_state(LED_STATE_WIFI_CONNECTING);
        char joined[WIFI_KNOWN_SSID_MAX + 1] = {0};
        bool wifi_joined;
        if (ovr_ssid[0]) {
            wifi_joined = wifi_mgr_connect(wifi_ssid, wifi_pwd, WIFI_CONNECT_TIMEOUT_MS);
            snprintf(joined, sizeof(joined), "%s", wifi_ssid);
        } else {
            // The boot scan, when it ran, already shows which are in range.
            join_mode_t mode = setup_complete && !skip_boot_scan ? JOIN_ANY_CACHED : JOIN_ANY;
            wifi_joined = join_saved_networks(WIFI_CONNECT_TIMEOUT_MS, mode, false,
                                              joined) == APP_WIFI_JOINED;
        }
        if (wifi_joined) {
            ui_set_wifi(joined);
            ui_set_status("wifi_connected");
            led_status_set_state(LED_STATE_WIFI_CONNECTED);
            if (!ovr_ssid[0]) {
                persist_connected_wifi_channel();
            }
            if (config_is_provisioned()) {
                ESP_LOGI(TAG, "found device credentials in NVS, fetching leased VM");
                bool connected = false;
                if (operation_gate_take(portMAX_DELAY, "boot VM connect")) {
                    // Was `true` (force a refresh on every boot). Now lazy: use
                    // the stored token and let the 401 path below refresh it if
                    // the server disagrees.
                    if (ensure_access_token_ready_with_gate_held(false, true)) {
                        connected = connect_preferred_vm_with_gate_held(0);
                    }
                    operation_gate_give();
                }
                if (connected) {
                    ui_set_status("auth_ok");
                    led_status_set_state(LED_STATE_AUTH_OK);
                } else {
                    ui_set_status("auth_failed");
                    led_status_set_state(LED_STATE_ERROR);
                }
            } else {
                if (s_ble_started) {
                    ESP_LOGI(TAG, "no device credentials in NVS, waiting for BLE provision");
                } else {
                    ESP_LOGI(TAG, "no device credentials in NVS; long-press reset to pair again");
                }
            }
        } else {
            ui_set_status("wifi_failed");
            led_status_set_state(LED_STATE_ERROR);
        }
    } else if (setup_complete && config_wifi_skipped()) {
        ESP_LOGI(TAG, "set up without Wi-Fi (gadget token-only setup)");
    } else {
        ESP_LOGI(TAG, "no wifi creds, waiting for BLE provision");
    }

#if CONFIG_MUSE_ENABLED
    muse_glue_link_ready();
#endif
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    owner_wipe_replay();   // an owner change's cleanup a power cut stopped
#endif

    // Heartbeat: log full state every 5 s so we can tell where we're stuck.
    stack_monitor_t stack = STACK_MONITOR_INIT;
    tunnel_stats_t prev_tun = {0};
    while (1) {
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        owner_wipe_retire();   // a cleanup whose passcode save was still pending
#endif
        // A factory reset covers an unpair queued alongside it.
        bool factory_reset = atomic_exchange_explicit(&s_setup_reset_pending, false,
                                                      memory_order_acq_rel);
        bool unpair = atomic_exchange_explicit(&s_unpair_pending, false,
                                               memory_order_acq_rel);
        if (factory_reset) {
            reset_setup_from_control("deferred setup reset", SETUP_RESET_FORGET_WIFI);
        } else if (unpair) {
            reset_setup_from_control("deferred unpair", SETUP_RESET_KEEP_WIFI);
        }
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        gadget_clear_poll();
#endif

#if CONFIG_MUSE_ENABLED
        muse_keep_vm_session();
#else
        link_keep_wifi();
        // Paired, but with no VM session: the boot attempt failed (a refusal
        // that keeps the credentials, or the network). Nothing else retries
        // it. It keeps its own floor: a fetch that succeeds without starting a
        // session (an empty VM list) clears the scheduler's. The refusal
        // backoff still paces the refreshes.
        int64_t now_us = esp_timer_get_time();
        if (!noise_ctrl_is_running() && wifi_mgr_is_connected()
            && config_is_provisioned() && config_setup_complete()
            && now_us - s_last_link_session_retry_us
                   >= VM_AUTH_REFRESH_RETRY_INTERVAL_US) {
            s_last_link_session_retry_us = now_us;
            schedule_vm_auth_refresh();
        }
#endif

        // Runs on every heartbeat tick, and does two things.
        //
        // Retries the setup paths that need WiFi and may have been skipped at
        // boot with the radio down: legacy auth_token migration, and minting a
        // pair for an access token stored without a refresh token. Both are
        // one-shot; once a complete pair is in NVS they are no-ops.
        //
        // And it is what drives the proactive refresh. Passing false says
        // nothing has rejected the token, so the refresh endpoint is contacted
        // only once CONFIG_HOMEHUB_TOKEN_REFRESH_INTERVAL_DAYS of uptime have
        // elapsed — but this poll is what makes that interval fire at all.
        if (wifi_mgr_is_connected() && config_is_provisioned()
            && operation_gate_take(0, "device token maintenance")) {
            ensure_access_token_ready_with_gate_held(false, true);
            operation_gate_give();
        }

        // Reconcile the data-plane view with the tunnel's real state. The tunnel
        // stream opens/resets independently of the control session, so the LED
        // and s_ui_raw must track noise_tunnel_is_connected() rather than the
        // ws_connected event. Only touch the LED while control is up, so we
        // don't stomp WiFi/BLE/error states during setup or reconnect.
        if (noise_ctrl_is_connected()) {
            bool tun_up = noise_tunnel_is_connected();
            bool was_up = strcmp(s_ui_raw, "up") == 0;
            if (tun_up != was_up) {
                strcpy(s_ui_raw, tun_up ? "up" : "down");
                tunnel_netif_set_link(tun_up);
                // Green when the tunnel is truly live; yellow (VM_OK =
                // "tunnel connecting") while control is up but tunnel is down.
                led_status_set_state(tun_up ? LED_STATE_WS_CONNECTED
                                            : LED_STATE_VM_OK);
            }
        }

        size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        size_t largest_int = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        size_t min_int = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
        // What's left of the RAM light sleep's CPU retention memory comes
        // from (not the reserved DMA pool), after muse_input_power_init()
        // took it at boot for good, and whether it got it (cpu_pd).
        char retention[48] = "";
#if CONFIG_MUSE_ENABLED && CONFIG_PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP
        snprintf(retention, sizeof(retention), " ret=%uK/%uK cpu_pd=%s",
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_RETENTION) / 1024),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_RETENTION) / 1024),
                 muse_input_cpu_pd() ? "on" : "off");
#endif
        size_t free_dma = heap_caps_get_free_size(MALLOC_CAP_DMA);
        size_t largest_dma = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
        size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        tunnel_stats_t tun;
        tunnel_netif_get_stats(&tun);
        ESP_LOGI(HEARTBEAT_TAG, "hb t=%llds setup=%s wifi=%s ws=%s raw=%s ble=%s "
                       "int=%uK/%uK min=%uK%s dma=%uK/%uK psram=%uK "
                       "tun rx+%lu/%luB tx+%lu/%luB drop+%lu",
                 esp_timer_get_time() / 1000000,
                 s_setup_stage,
                 wifi_mgr_is_connected() ? "up" : "down",
                 noise_ctrl_is_connected() ? "up" : "down",
                 noise_tunnel_is_connected() ? "up" : "down",
                 s_ui_ble,
                 (unsigned)(free_int / 1024),
                 (unsigned)(largest_int / 1024),
                 (unsigned)(min_int / 1024),
                 retention,
                 (unsigned)(free_dma / 1024),
                 (unsigned)(largest_dma / 1024),
                 (unsigned)(free_psram / 1024),
                 (unsigned long)(tun.rx_pkts - prev_tun.rx_pkts),
                 (unsigned long)(tun.rx_bytes - prev_tun.rx_bytes),
                 (unsigned long)(tun.tx_pkts - prev_tun.tx_pkts),
                 (unsigned long)(tun.tx_bytes - prev_tun.tx_bytes),
                 (unsigned long)(tun.tx_dropped - prev_tun.tx_dropped));
        prev_tun = tun;
#if CONFIG_HOMEHUB_BLE_PERSISTENT
        ble_basic_notify_status();
#endif
        stack_monitor_record(&stack);
#if CONFIG_MUSE_ENABLED
        muse_heartbeat_pause();
#else
        vTaskDelay(pdMS_TO_TICKS(5000));
#endif
        mg_face_tick();   // the avatar face's worker, only while it has work (mg_face.h)
    }
}
