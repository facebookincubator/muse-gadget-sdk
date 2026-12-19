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
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_attr.h"
#include "bootloader_common.h"   // bootloader_common_ota_select_valid()
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_efuse.h"

#include "lwip/ip4_addr.h"

#include "identity.h"
#if CONFIG_GADGET_SDK_TOKEN_CONSOLE
#include "sdk_token_console.h"
#endif
#if CONFIG_HOMEHUB_PAIR_CONFIRM_CONSOLE
#include "pair_confirm_console.h"
#endif
#if CONFIG_MUSE_WASM_APPS
#include "muse_apps.h"
#endif
#include "token_fp.h"
#include "config_store.h"
#include "owner_data.h"
#if CONFIG_MUSE_PIXEL_AVATAR
#include "muse_pixel_avatar.h"
#endif
#include "device_key.h"
#include "wifi_mgr.h"
#include "wifi_known.h"
#include "network_proxy_tls.h"
#include "customer_product_info.h"
#include "ble_coex.h"
#if CONFIG_HOMEHUB_BLE_COMMANDS
#include "ble_commands_task.h"
#endif
#include "ble_server.h"
#include "resetup_gap.h"
#include "helper_task.h"
#include "factory_test.h"
#include "vm_api.h"
#include "vm_connect.h"
#include "noise_control.h"
#include "muse_server_hosts.h"
#include "noise_device_key_attestation.h"
#include "noise_device_key_auth.h"
#include "noise_device_key_time.h"
#include "image_fetch.h"
#include "noise_tunnel.h"
#include "led_status.h"
#include "session_image.h"
#include "daily_wake.h"
#include "sound_play.h"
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
#include "link_events.h"
#if CONFIG_HOMEHUB_VOICE
#include "voice.h"
#include "voice_muse_chat.h"
#endif
#if CONFIG_HOMEHUB_VOICE && CONFIG_MUSE_WAKEWORD_ENABLE && !CONFIG_MUSE_ENABLED
#include "muse_wakeword_glue.h"   // the opt-in API (wakeword.disable), from wake_word.c on this path
#include "wake_word.h"            // wake_word_disable(): an off that couldn't be saved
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
#if CONFIG_MUSE_BOARD_WXM_WG1200
#include "boards/board_wxm_wg1200.h"
#include "muse_settings.h"
#include "muse_ui.h"
#include "wxm_boot_mgr.h"
#include "wg1200_weather.h"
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
#include "setup_boot.h"
#if CONFIG_MUSE_ENABLED
#include "muse_glue.h"
#include "muse_input.h"
#include "muse_wakeword_glue.h"
#include "muse_settings.h"
#include "muse_passcode.h"
#include "muse_voice.h"
#include "muse_clock.h"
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
// The network built in with CONFIG_HOMEHUB_WIFI_SSID: its password, set at
// build time, says its kind.
#define BUILT_IN_WIFI_AUTH (CONFIG_HOMEHUB_WIFI_PASSWORD[0] ? WIFI_KNOWN_AUTH_PSK : WIFI_KNOWN_AUTH_OPEN)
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
#define BOUND_VM_RETRY_MIN_INTERVAL_US    (30LL * 1000000LL)
#define BOUND_VM_RETRY_MAX_INTERVAL_US    (30LL * 60LL * 1000000LL)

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
static int64_t s_link_session_retry_wait_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
// Uptime, in seconds, when a VM credential refresh last ended: the heartbeat's
// retry waits from it too (finish_vm_auth_refresh_task()).
static atomic_uint s_link_refresh_ended_s = ATOMIC_VAR_INIT(0);
#endif
// Uptime of the last proactive-refresh attempt. 0 = none this boot, so the
// first one falls due once uptime alone exceeds the interval.
static int64_t s_last_periodic_token_refresh_us = 0;
static int64_t s_vm_auth_refresh_interval_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
static uint8_t s_vm_auth_refusals = 0;
static bool s_vm_auth_refresh_pending = false;
// A device token refresh under way, on the network or storing its pair (ensure_access_token_ready_with_gate_held()).
// The token service takes the refresh token as the request arrives and takes it once more, never twice, so a planned
// restart (muse_restart(): an update, a setup, the console) waits for it, at most TOKEN_ROTATION_RESTART_WAIT_MS
// (token_rotation_drain()).
#define TOKEN_ROTATION_RESTART_WAIT_MS 8000
static atomic_bool s_token_rotation_in_flight = ATOMIC_VAR_INIT(false);
// Deferred to the app task: a factory reset and an unpair forget Wi-Fi with the
// pairing, and a revoked device token unpairs but keeps the device key.
static atomic_bool s_setup_reset_pending = ATOMIC_VAR_INIT(false);
static atomic_bool s_unpair_pending = ATOMIC_VAR_INIT(false);
// Bumped whenever the pairing changes hands (an unpair or reset finishing, a
// setup committing): a Forget, or a revoked token's unpair, asked for under an
// older setup never erases a newer one.
static atomic_uint s_setup_gen = ATOMIC_VAR_INIT(0);
#if CONFIG_MUSE_GADGET_BLE_AUDIO
// A token proof clear whose task couldn't start, deferred to the app task,
// with the setup it was asked for under.
static atomic_bool s_gadget_clear_pending = ATOMIC_VAR_INIT(false);
static atomic_uint s_gadget_clear_gen = ATOMIC_VAR_INIT(0);
#endif
static atomic_bool s_token_revoked_reset_pending = ATOMIC_VAR_INIT(false);
static atomic_uint s_revoked_setup_gen;   // s_setup_gen when the token was refused: that setup's pair is the one to go
// The refused refresh token, as a digest (never the token): a pair stored since without a setup commit (the device
// session's, on a gadget) isn't the refused one, and a revoked token's deferred unpair leaves it.
static uint64_t s_refused_refresh_digest;
// A boot's unpair that couldn't finish: writes held, the app task tries its erase again (run_deferred_resets()).
static atomic_bool s_boot_unpair_pending = ATOMIC_VAR_INIT(false);
#if CONFIG_HOMEHUB_DAILY_WAKE
// Resets under way (a server unpair's worker, the app loop's deferred ones):
// with the queued ones above, what app_reset_pending() keeps the board up for.
static atomic_int s_resets_running = ATOMIC_VAR_INIT(0);
#endif
// A failed setup left the network it joined (on_provision): Link's heartbeat
// rejoins the saved networks (link_keep_wifi), as Muse's keeper does.
static __attribute__((unused)) atomic_bool s_link_wifi_left = ATOMIC_VAR_INIT(false);
// When a keyed device next retries its bound VM after fetch_vms left it out;
// 0 when no retry is pending. Both are touched only with the operation gate
// held.
static int64_t s_bound_vm_retry_at_us = 0;
static int64_t s_bound_vm_retry_interval_us = BOUND_VM_RETRY_MIN_INTERVAL_US;
static bool s_ble_started = false;
// The running image is a fresh OTA image the bootloader will revert unless it
// is marked valid (PENDING_VERIFY).
static atomic_bool s_ota_pending_verify = ATOMIC_VAR_INIT(false);
static uint32_t s_confirm_generation = 0;
static uint32_t s_confirm_session_generation = 0;
// The setup session a failed Wi-Fi join kept for a retry (setup_fail_for_session()), until a retry on it starts
// (on_provision()): only that retry renews its provisioning window. Under the setup window lock.
static uint32_t s_retry_session;
// The setup confirmation's two timeouts (the press window, then the confirmed
// session's idle limit) are one-shot esp_timers, not tasks that sleep them out:
// that kept a 4 KB stack parked through every setup.
// CONFIRM_TO_RETRY: the idle limit again after a failed Wi-Fi join (setup_fail_for_session()), as long.
typedef enum { CONFIRM_TO_NONE, CONFIRM_TO_PRESS, CONFIRM_TO_IDLE, CONFIRM_TO_RETRY } confirm_to_t;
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
// The stage is "confirm" (setup_stage_set): the pairing prompt's, read without the setup lock (pairing_prompt_up()).
static atomic_bool s_stage_confirm = ATOMIC_VAR_INIT(false);
// From a setup's credential check (its auth and VM steps) to its commit or failure: a token refused meanwhile is that
// setup's own, its failure's to clean up. Set by the setup itself, never read from the stage above (a phone that
// disconnects mid-check moves that).
static atomic_bool s_setup_credentials_on_trial = ATOMIC_VAR_INIT(false);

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
    atomic_store(&s_stage_confirm, strcmp(stage, "confirm") == 0);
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
static void confirmed_idle_end(uint32_t session_generation);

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

static bool open_setup_window(const char *reason);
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

// A wait of us plus a random part of its quarter, for the retries that reach
// Muse's servers. Devices that lose a server together (a deploy, an outage)
// start their backoffs in the same instant, and fixed steps would bring the
// whole fleet back together at each one. Never shorter than us.
static int64_t jittered_us(int64_t us) {
    uint32_t quarter_ms = (uint32_t)(us / 4000);
    return us + (int64_t)(esp_random() % (quarter_ms + 1)) * 1000;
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

#if CONFIG_HOMEHUB_DAILY_WAKE
// daily_wake.h: the daily wake holds this lock into its deep sleep, so a
// device-token refresh never loses its rotated refresh token to the sleep.
bool app_auth_claim(void) {
    return !s_auth_lock || xSemaphoreTake(s_auth_lock, 0) == pdTRUE;
}

void app_auth_release(void) {
    auth_lock_give();
}
#endif

// Count one refusal of freshly-obtained VM credentials and widen the floor
// between refresh attempts accordingly: 1m/2m/4m/8m/16m/30m, each up to a
// quarter longer (jittered_us()).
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
    interval = jittered_us(interval);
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

// The gate if it's free now, quietly: for work that just waits for its next
// turn (a heartbeat's).
static bool operation_gate_try(void) {
    return s_operation_gate && xSemaphoreTake(s_operation_gate, 0) == pdTRUE;
}

// Protected by the ownership-neutral operation gate for the whole attempt.
// A single admitted remote update needs no heap-allocated callback bridge.
static ota_status_cb s_remote_ota_cb;
static void *s_remote_ota_user;

static void remote_ota_status(const ota_event_t *ev, void *unused) {
    (void)unused;
    ota_status_cb cb = s_remote_ota_cb;
    void *user = s_remote_ota_user;
    // Installed, or restarting into the OTA boot (CONFIG_HOMEHUB_OTA_BOOT):
    // either way the device restarts holding the gate.
    bool rebooting = ev->result == OTA_RESULT_APPLIED || ev->result == OTA_RESULT_RESTARTING;
    s_remote_ota_cb = NULL;
    s_remote_ota_user = NULL;
    // Forward while still exclusive: a reentrant start/reset cannot acquire
    // the gate. The caller may free user here, including on inline failure.
    if (cb) cb(ev, user);
    if (!rebooting) operation_gate_give();
}

bool app_start_remote_ota(const char *url, bool force, ota_status_cb cb, void *user) {
    if (!operation_gate_take(0, "remote OTA")) return false;
    s_remote_ota_cb = cb;
    s_remote_ota_user = user;
    // With CONFIG_HOMEHUB_OTA_BOOT, restarts and runs it in a boot of its own.
    ota_start_or_restart(url, force, remote_ota_status, NULL);
    // The callback may already have run; do not access its context again.
    return true;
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

// A background join of the saved networks (the one at boot, Muse's keeper,
// Link's heartbeat) holds the operation gate for as long as it takes, up to
// its whole timeout, and one whose network is in range but won't take it (a
// changed password) starts again seconds later. Setup from the phone comes
// first: it cancels the join (provision_gate_take()), which stops before its
// next step.
static atomic_bool s_background_join;   // such a join holds the gate
static atomic_int s_join_cancels;       // setup requests waiting for it to let go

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
// With ssid, only that network's access points come back. by_name: the
// probe names it, all a hidden network answers, so the name goes out over
// the air wherever the device is: only for a network that needs it. The
// saved networks (list) are kept whatever the scan's cap: in a crowded place
// stronger networks push none of them out, and no probe names them.
static int join_scan(int64_t deadline_us, wifi_scan_entry_t *seen,
                     uint8_t channel, const char *ssid, bool by_name, const wifi_known_list_t *list) {
    const char *keep[WIFI_KNOWN_MAX];
    int n_keep = 0;
    for (int k = 0; list && k < list->count && k < WIFI_KNOWN_MAX; k++) keep[n_keep++] = list->nets[k].ssid;
    for (;;) {
        int n = wifi_mgr_scan_keeping(seen, WIFI_JOIN_SCAN_MAX, channel, by_name ? ssid : NULL, keep, n_keep);
        if (n > 0 && ssid && !by_name) {
            int kept = 0;
            for (int i = 0; i < n; i++) {
                if (strcmp(seen[i].ssid, ssid) == 0) seen[kept++] = seen[i];
            }
            n = kept;
        }
        if (n >= 0 || atomic_load(&s_join_cancels) > 0 || join_ms_left(deadline_us) < 1000) return n;
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

// Whether a join can use this saved network: one whose kind isn't known, or
// whose password doesn't fit it (one that couldn't be read), is never joined,
// least of all as an open network.
static bool saved_network_joinable(const wifi_known_net_t *net) {
    return wifi_known_auth_fits(net->auth, net->password);
}

// The saved network named ssid that a join can use, or -1.
static int find_saved_network(const wifi_known_list_t *list, const char *ssid) {
    for (int i = 0; i < list->count; i++) {
        if (strcmp(list->nets[i].ssid, ssid) == 0) return saved_network_joinable(&list->nets[i]) ? i : -1;
    }
    return -1;
}

// A network sent with no password and no kind is what the scan shows it as
// (one an access point by its name asks a password of, or none heard, is
// refused: protocols/README.md), but one saved as OWE stays OWE where the scan
// shows it open: never joined or saved as open.
static wifi_known_auth_t owe_kept(wifi_known_auth_t saved, wifi_known_auth_t heard) {
    return saved == WIFI_KNOWN_AUTH_OWE && heard == WIFI_KNOWN_AUTH_OPEN ? WIFI_KNOWN_AUTH_OWE : heard;
}

// The kind a network just joined is saved as, raising the connection in use
// with it: one joined with a password at an access point that speaks WPA3
// alone, which the scans (a picker's, the join's own) heard asking for a
// password only that way, is WPA3 (SAE) from then on, so no WPA2 lookalike
// gets its handshake. Saved so only once the connection in use is held to
// WPA3 for its reconnects too; heard any other way, or not at all (a network
// with both kinds, or no word of it), it stays as it was.
static wifi_known_auth_t joined_kind(const char *ssid, wifi_known_auth_t kind) {
    if (kind != WIFI_KNOWN_AUTH_PSK || !wifi_mgr_connected_wpa3_only()) return kind;
    if (wifi_mgr_heard_network_auth(ssid, true) != WIFI_KNOWN_AUTH_SAE) return kind;
    return wifi_mgr_require_wpa3() ? WIFI_KNOWN_AUTH_SAE : kind;
}

static void wifi_trial_count_join(void);

// Joins saved network k. The one joined goes first in the list, so it's tried
// first next time and its channel is the one saved. hidden: 1 or 0 when the
// join says whether it's hidden (0: a scan showed it, so if the access point
// joined broadcasts its name, it isn't), -1 when it doesn't (found by a probe
// naming it, or not looked for).
static bool join_saved_network(const wifi_known_list_t *list, int k,
                               int timeout_ms, bool led, int hidden,
                               char *joined) {
    const wifi_known_net_t *net = &list->nets[k];
    ESP_LOGI(TAG, "joining saved network %s", net->ssid);
    ui_set_status("wifi_connecting");
    if (led) led_status_set_state(LED_STATE_WIFI_CONNECTING);
    if (!wifi_mgr_connect(net->ssid, net->password, net->auth, timeout_ms)) {
        ESP_LOGW(TAG, "couldn't join %s", net->ssid);
        return false;
    }
    // A scan showing a network by its name says nothing of a hidden one
    // under the same name: only the access point joined broadcasting it does,
    // however the join found it (a network not known to be hidden or not is
    // known then).
    if (wifi_mgr_joined_ap_broadcasts()) {
        if (hidden < 0 && net->hidden_unknown) hidden = 0;
    } else if (hidden == 0) {
        hidden = -1;
    }
    bool now_hidden = hidden < 0 ? net->hidden : hidden != 0;
    bool learned = hidden >= 0 && net->hidden_unknown;   // whether it's hidden, known now
    wifi_known_auth_t now_auth = joined_kind(net->ssid, net->auth);
    if ((k > 0 || now_hidden != net->hidden || learned || now_auth != net->auth)
        && !wifi_known_remember(net->ssid, net->password, now_auth, hidden < 0 ? -1 : now_hidden)) {
        ESP_LOGW(TAG, "failed to move %s first among the saved networks",
                 net->ssid);
    }
    snprintf(joined, WIFI_KNOWN_SSID_MAX + 1, "%s", net->ssid);
    wifi_trial_count_join();   // the network on trial's: stored now, before a restart can lose it
    return true;
}

// Whether setup has cancelled this join (s_join_cancels). Once seen it stays
// seen, whatever setup does next.
static bool join_cancelled(bool *cancelled) {
    if (atomic_load(&s_join_cancels) > 0) *cancelled = true;
    return *cancelled;
}

// Joins whichever saved network is in range: the first on its saved channel
// if it's there, else the ones a scan shows, strongest first, then any hidden
// ones (or that may be: whether they are isn't known), which only answer a
// probe that names them. Only those are ever named on the air. Tries at most
// WIFI_JOIN_TRIES within timeout_ms. led: show joining on the LED. joined gets
// the network's name (WIFI_KNOWN_SSID_MAX + 1 bytes). Cancelled by setup, it
// stops before its next scan or attempt and is APP_WIFI_BUSY. Needs an
// internal-RAM stack (NVS).
static app_wifi_join_t join_saved_networks(int timeout_ms, join_mode_t mode,
                                           bool led, char *joined) {
    // A reset still to finish (queued, or a boot's unpair): the last owner's networks may still be saved, and none is
    // joined until it has.
    if (atomic_load_explicit(&s_boot_unpair_pending, memory_order_acquire)
        || atomic_load_explicit(&s_setup_reset_pending, memory_order_acquire)
        || atomic_load_explicit(&s_unpair_pending, memory_order_acquire)
        || atomic_load_explicit(&s_token_revoked_reset_pending, memory_order_acquire)) {
        joined[0] = '\0';
        return APP_WIFI_BUSY;
    }
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    wifi_known_list_t *list = malloc(sizeof(*list));
    wifi_scan_entry_t *seen = malloc(WIFI_JOIN_SCAN_MAX * sizeof(*seen));
    bool tried[WIFI_KNOWN_MAX] = {0};
    int tries = 0;
    bool scanned = false;
    bool ok = false;
    bool cancelled = false;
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
    if (join_cancelled(&cancelled)) goto done;
    // Stops wifi_mgr's own reconnect attempts, which would take the radio
    // from the scans below and churn while no network is in range.
    if (!wifi_mgr_is_connected()) wifi_mgr_disconnect();

    if (mode == JOIN_FIRST) {
        restore_wifi_channel_hint(list->nets[0].ssid);
        tries = 1;
        ok = saved_network_joinable(&list->nets[0])
             && join_saved_network(list, 0, join_ms_left(deadline), led, -1, joined);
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
    if (mode == JOIN_ANY && saved_network_joinable(&list->nets[0])
        && wifi_mgr_has_cached_ap(list->nets[0].ssid, list->nets[0].auth, WIFI_QUICK_MIN_RSSI)) {
        if (join_cancelled(&cancelled)) goto done;
        restore_wifi_channel_hint(list->nets[0].ssid);
        // Neither tries nor tried[]: the probe and the scan below count what
        // they find, so a miss away from home is still "not nearby", and the
        // scan may still find this network through another access point.
        int ms = join_ms_left(deadline) / 2;
        ok = join_saved_network(list, 0, ms < WIFI_REJOIN_MS ? ms : WIFI_REJOIN_MS, led, -1, joined);
        if (ok) goto done;
    }

    if (join_cancelled(&cancelled)) goto done;
    channel = saved_wifi_channel(list->nets[0].ssid);
    if (channel && mode == JOIN_ANY && saved_network_joinable(&list->nets[0])) {
        // A probe on one channel takes a moment; a full scan takes seconds.
        // It names the network only if it must; one that may be hidden is
        // looked for without first, and seen so, it isn't.
        const wifi_known_net_t *first = &list->nets[0];
        bool by_name = first->hidden;
        n = join_scan(deadline, seen, channel, first->ssid, by_name, list);
        if (n == 0 && first->hidden_unknown && !join_cancelled(&cancelled)) {
            by_name = true;
            n = join_scan(deadline, seen, channel, first->ssid, true, list);
        }
        scanned = n >= 0;
        if (join_cancelled(&cancelled)) goto done;
        if (n > 0 && seen[0].rssi >= WIFI_QUICK_MIN_RSSI) {
            tried[0] = true;
            tries++;
            ok = join_saved_network(list, 0, join_ms_left(deadline) / 2, led,
                                    by_name ? -1 : 0, joined);
            if (ok) goto done;
        }
    }

    if (join_cancelled(&cancelled)) goto done;
    n = mode == JOIN_ANY_CACHED ? wifi_mgr_get_cached_scan(seen, WIFI_JOIN_SCAN_MAX) : 0;
    // The boot scan can predate the network (a router that came up after
    // it): with none of the saved networks in it, a scan of its own follows.
    bool cached = n > 0;
    if (n <= 0) n = join_scan(deadline, seen, 0, NULL, false, list);
    scanned = scanned || n >= 0;
    for (;;) {
        while (tries < WIFI_JOIN_TRIES) {
            if (join_cancelled(&cancelled)) goto done;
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
        // The boot scan's cache can predate a network (a router that came up
        // after it): with a saved network it didn't show still to try, one
        // only a scan finds (known not hidden, so never asked for by name),
        // once more with a scan of its own.
        bool scan_finds_more = false;
        for (int k = 0; k < list->count; k++) {
            const wifi_known_net_t *net = &list->nets[k];
            scan_finds_more = scan_finds_more
                              || (!tried[k] && !net->hidden && !net->hidden_unknown && saved_network_joinable(net));
        }
        if (!cached || !scan_finds_more || tries >= WIFI_JOIN_TRIES || join_ms_left(deadline) < 2000) break;
        cached = false;
        if (join_cancelled(&cancelled)) goto done;
        n = join_scan(deadline, seen, 0, NULL, false, list);
        scanned = scanned || n >= 0;
    }

    // Networks no scan shows, asked for by name: the hidden ones, then those
    // that may be (one set up by firmware before the saved-network list,
    // which never stored it, or by a setup no scan showed it to). A probe
    // that names a network sends its name out wherever the device is, so no
    // other network is asked for so; and found that way, a network's
    // visibility stays as it was (a scan that shows it settles it).
    int by_name[WIFI_KNOWN_MAX];
    int names = 0;
    for (int k = 0; k < list->count; k++) {
        if (list->nets[k].hidden) by_name[names++] = k;
    }
    for (int k = 0; k < list->count; k++) {
        if (!list->nets[k].hidden && list->nets[k].hidden_unknown) by_name[names++] = k;
    }
    for (int i = 0; i < names && tries < WIFI_JOIN_TRIES; i++) {
        int k = by_name[i];
        if (tried[k] || !saved_network_joinable(&list->nets[k])) continue;
        if (join_ms_left(deadline) < WIFI_JOIN_TRY_MIN_MS) break;
        if (join_cancelled(&cancelled)) goto done;
        n = join_scan(deadline, seen, 0, list->nets[k].ssid, true, list);
        scanned = scanned || n >= 0;
        if (join_cancelled(&cancelled)) goto done;
        if (n <= 0) continue;
        tried[k] = true;
        tries++;
        ok = join_saved_network(list, k, join_ms_left(deadline), led, -1, joined);
        if (ok) goto done;
    }

done:
    if (list) wifi_known_wipe(list);
    free(list);
    free(seen);
    // Cancelled: it says nothing about the networks. A join that was made
    // just before stands.
    if (!ok && (cancelled || atomic_load(&s_join_cancels) > 0)) return APP_WIFI_BUSY;
    if (!ok && tries == 0 && !scanned) return APP_WIFI_BUSY;
    s_none_nearby_us = ok || tries > 0 ? 0 : esp_timer_get_time();
    if (ok) return APP_WIFI_JOINED;
    if (tries > 0) return APP_WIFI_FAILED;
    ESP_LOGI(TAG, "no saved wifi network nearby");
    return APP_WIFI_NOT_NEARBY;
}

// How long setup waits for a background join to let go of the gate. A cancel
// ends its attempt or scan at once (wifi_mgr_cancel_join()); what is left is
// the driver winding the attempt down, a second or two.
#define PROVISION_GATE_WAIT_MS 6000

// The operation gate for setup from the phone. Another setup operation (an
// update, an unpair) refuses it as before; a background rejoin of the saved
// networks is cancelled and waited out, since setup is about to join the
// network the person just chose.
static bool provision_gate_take(void) {
    if (!s_operation_gate) {
        ESP_LOGW(TAG, "BLE provision blocked; no operation gate");
        return false;
    }
    if (xSemaphoreTake(s_operation_gate, 0) == pdTRUE) return true;
    bool taken = false;
    if (atomic_load(&s_background_join)) {
        ESP_LOGI(TAG, "setup takes over from a background wifi join");
        atomic_fetch_add(&s_join_cancels, 1);
        for (int waited_ms = 0; !taken && waited_ms < PROVISION_GATE_WAIT_MS; waited_ms += 100) {
            // Each pass, since the join may only now be starting a scan or an
            // attempt; and only while it is the one holding the gate, since
            // a second request for this setup must not cancel the first
            // one's own join once that has the gate.
            if (atomic_load(&s_background_join)) wifi_mgr_cancel_join();
            taken = xSemaphoreTake(s_operation_gate, pdMS_TO_TICKS(100)) == pdTRUE;
        }
        atomic_fetch_sub(&s_join_cancels, 1);
    }
    if (!taken) ESP_LOGW(TAG, "BLE provision blocked; another setup operation is active");
    return taken;
}


// A network the phone set up, just joined: first among the saved networks,
// alongside the others rather than in place of them. Not hidden where the
// access point joined broadcasts its name; else whether
// it's hidden isn't known: asked for by name until a scan shows it
// (wifi_known.h), never saved hidden on one miss.
static bool remember_joined_wifi(const char *ssid, const char *password, wifi_known_auth_t auth) {
    if (!wifi_known_remember(ssid, password, auth,
                             wifi_mgr_joined_ap_broadcasts() ? 0 : WIFI_KNOWN_HIDDEN_UNKNOWN)) {
        ESP_LOGW(TAG, "failed to save wifi network");
        return false;
    }
    return true;
}

static void trial_clock_take(void);
static void trial_clock_give(void);
static void wifi_trial_clock_take_over(int prior_joins);
static void wifi_trial_clock_start(const char *ssid);
static void wifi_trial_clock_give_back(const char *prior);
// A cut-short re-setup's revert boot couldn't owe (put_back_cut_resetup_wifi()):
// done this boot as an owed one is, until it holds.
static bool s_trial_revert_due;
// A setup's network saved on trial and neither committed nor put back yet
// (save_setup_wifi() to on_provision()'s done:): a re-setup that fails owes
// its revert before its journal is rolled back (setup_fail_for_session()), so
// a power cut before the put-back still reverts it at boot; the put-back,
// once it holds, takes back only that one (one owed before the setup stays).
static bool s_setup_wifi_out, s_setup_wifi_owed_before, s_setup_wifi_owed_now;

// Saves the network a setup joined, with the proxy the setup sent (else the
// one it kept, wifi_known_remember()) and its channel. *before gets the saved
// networks as they were, for on_provision to put back (done:) if the setup
// doesn't commit: refused credentials or a VM that can't be reached (an open
// network behind a captive portal, say) leave the saved networks as they
// were, and a join that fails never gets here. (Saved before the tokens, as
// before: a power cut between the two must not leave the tokens beside
// another network for the boot to promote, setup_boot.h.) The network is on
// trial (wifi_known_trial_begin()) from before it's saved: kept once Muse
// answers over it, else the networks from before come back, even after a
// power cut mid-setup. *on_trial: the trial began.
static bool save_setup_wifi(const char *ssid, const char *password, wifi_known_auth_t auth,
                            const network_proxy_config_t *proxy, wifi_known_list_t **before,
                            bool *on_trial) {
    *before = wifi_known_snapshot();
    if (!*before) return false;
    // The heartbeat's count waits from here (the clock's lock), so it never
    // times the old trial under the new name, nor the new one from before
    // the setup.
    trial_clock_take();
    // A trial already running: what it used up, given back with it if this
    // setup fails (give_back_trial()). One that can't be read isn't taken
    // over (its count would come back as none): nothing changed yet.
    int prior_joins = wifi_known_trial_joins_read();
    if (prior_joins == WIFI_KNOWN_TRIAL_UNSTORED) {
        trial_clock_give();
        ESP_LOGW(TAG, "a Wi-Fi trial's joins can't be read: not taking it over");
        return false;
    }
    // From here the trial may have changed, even if beginning it stops
    // partway (a rename whose old count couldn't be erased): a setup that
    // fails gives it back all the same, with its clock.
    *on_trial = true;
    s_setup_wifi_out = true;
    s_setup_wifi_owed_before = wifi_known_trial_revert_owed();
    s_setup_wifi_owed_now = false;
    wifi_trial_clock_take_over(prior_joins);
    bool begun = wifi_known_trial_begin(*before, ssid);
    if (begun) wifi_trial_clock_start(ssid);   // this setup's network: timed from here, even under an old trial's name
    trial_clock_give();
    if (!begun) return false;
    if (!remember_joined_wifi(ssid, password, auth) || (proxy && !wifi_known_set_proxy(ssid, proxy))) return false;
    persist_connected_wifi_channel();
    return true;
}

// A setup that committed keeps its network (save_setup_wifi), and frees the
// copy. One that heard Muse over it (checked) ends the trial: the network
// works. Otherwise the trial runs on (wifi_trial_tick()).
static void commit_setup_wifi(wifi_known_list_t **before, bool checked) {
    wifi_known_drop(*before);
    *before = NULL;
    s_setup_wifi_out = false;
    if (checked && !wifi_known_trial_end()) ESP_LOGW(TAG, "couldn't end the Wi-Fi trial");
}

// A setup that didn't commit gives the trial back as it found it: the one
// running before (prior, its network's name), or none.
static void give_back_trial(const char *prior) {
    // The name and its clock together, under the clock's lock: the
    // heartbeat's count never sees the one without the other.
    trial_clock_take();
    if (!(prior[0] ? wifi_known_trial_rename(prior) : wifi_known_trial_end())) {
        ESP_LOGW(TAG, "couldn't give the Wi-Fi trial back");
    } else if (prior[0]) {
        wifi_trial_clock_give_back(prior);   // with what it had used up: no fresh budget
    }
    trial_clock_give();
}

// Puts the saved networks back as they were before a setup that didn't
// commit saved its own (save_setup_wifi), and frees the copy. False if they
// couldn't be.
static bool put_back_setup_wifi(wifi_known_list_t **before) {
    bool ok = !*before || wifi_known_put_back(*before);
    if (!ok) ESP_LOGW(TAG, "couldn't put the saved Wi-Fi networks back");
    *before = NULL;
    return ok;
}

// The tunnel is multiplexed on the control session; ending the control
// channel tears down both. forget: as forget_vm_session().
static void end_vm_transports(bool forget) {
    if (forget) {
        noise_ctrl_forget();
    } else {
        noise_ctrl_disconnect();
    }
    tunnel_netif_set_link(false);
    strcpy(s_ui_ws, "down");
    strcpy(s_ui_raw, "down");
}

static void disconnect_vm_transports(void) {
    end_vm_transports(false);
}

// Whenever a setup, unpair or reset changes whose VM and token the device
// uses: the session ends and nothing of it is kept to resume after a nap
// (noise_ctrl_reconnect()), so the next one starts from the stored setup.
static void forget_vm_session(void) {
    end_vm_transports(true);
#if CONFIG_MUSE_ENABLED
    s_muse_resume_vm = false;
#endif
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

// What a reset erases. Every unpair and reset forgets the saved Wi-Fi with the
// pairing (every network's name and password, a Wi-Fi trial's records): the
// owner's networks never stay for whoever has the device next, and a new setup
// brings its own. Only a setup's own clean-up keeps the network that setup
// saved (SETUP_RESET_FAILED_SETUP), as the setup and Wi-Fi trial rules have it.
//
// The device key and its VM binding go with resets the owner started in person
// (button, BLE unpair, a failed BLE setup) or over the device's own control
// session. A revoked refresh token is an unauthenticated server signal, and
// must leave them in place: SETUP_RESET_KEEP_DEVICE_KEY unpairs without
// touching them.
typedef enum {
    SETUP_RESET_UNPAIR,
    SETUP_RESET_KEEP_DEVICE_KEY,
    SETUP_RESET_FAILED_SETUP,
} setup_reset_scope_t;

// A reset that failed without its record stored: writes stay held and the whole of it is queued for the app task
// (run_deferred_resets(): its records first, then the erase), never a restart that would lose it. A revoked token's
// is already queued (s_token_revoked_reset_pending).
static void queue_failed_reset(setup_reset_scope_t scope) {
    config_hold_writes_until_restart();
    if (scope == SETUP_RESET_UNPAIR) atomic_store_explicit(&s_unpair_pending, true, memory_order_release);
}

#if CONFIG_MUSE_GADGET_BLE_AUDIO
// The device session's token pair lock and its re-setup hold (below).
static bool s_session_tokens_held;
static void session_tokens_lock_take(void);
static void session_tokens_lock_give(void);
#endif

// A setup change restarts this long after it's done: its answers and status go out first.
#define SETUP_RESTART_DELAY_MS 500

static void restart_after_setup_reset(void) {
    stack_monitor_record(NULL);
    owner_data_sweep_at_restart();   // after an owner change: what was written back meanwhile goes with the RAM
    muse_restart_soon_after(MUSE_RESTART_SETUP, SETUP_RESTART_DELAY_MS);   // the restart task
}

// Boot's first step on the store: an unpair a power cut stopped (its record still there) is finished, the Wi-Fi
// driver's and Muse's own copies of the networks first (one older firmware left kept them), so a cut meanwhile leaves
// the record for the next boot. False: storage unavailable; networking and setup wait.
static bool resume_owner_reset_at_boot(void) {
    return config_resume_owner_reset_forgetting(owner_data_forget_wifi_copies);
}

// What an owner change drops beside the records, in one place for every image and every path: a first or new
// owner's setup (owner_change_forget), an unpair or reset once the pairing's erase is verified
// (reset_setup_with_gate_held, the server's device.unpair, a boot finishing one: boot_forget_owner), a re-setup
// left with no owner (setup_fail_for_session). The records went before it (owner_data_forget()), and a restart
// follows an owner's change (owner_data_restart_owed()); this is what must go at once. The phones bonded over BLE
// (keep_phone: but the one that just set the gadget up; one that can't be told apart keeps none), and what lives
// in RAM: Muse's hand-set server, VM and token, its session with them, the voice notes saved to send later and the
// latest reply (muse_account_forget()), the clock's offset, and the BLE gadget's HID keymap and settings. The VM
// session and what's kept to resume it go with the setup they ran on (forget_vm_session()). A failed setup's own
// clean-up leaves all this. False: the bonded phones or the saved connectivity history weren't erased.
static bool forget_owner_live(bool keep_phone) {
    bool bonds = keep_phone && ble_server_forget_bonds_but_connected();
    if (!bonds) bonds = ble_server_forget_bonds();
#if CONFIG_HOMEHUB_ERROR_REPORT
    // A crash report waiting to be sent (retained RAM, kept by the restart that follows) is the last owner's: it
    // never reaches the next one's VM. The old owner's control session has ended or ends with this change.
    error_report_discard();
#endif
    // So is the connectivity history saved while offline (NVS, and what an earlier boot saved, in RAM): device.health
    // would show it to the next owner. Nothing this boot recorded so far is saved after this.
    bool history = link_events_forget_owner();
#if CONFIG_MUSE_ENABLED
    muse_settings_forget_owner();
    muse_account_forget();
    muse_clock_forget_owner();
#endif
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    mg_glue_owner_forget();
#endif
    return bonds && history;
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
    s_bound_vm_retry_at_us = 0;
    s_bound_vm_retry_interval_us = BOUND_VM_RETRY_MIN_INTERVAL_US;
    bool cleared;
    switch (scope) {
        case SETUP_RESET_KEEP_DEVICE_KEY:
            // Wi-Fi included, writes held until the restart; a write already under way: nothing yet (the caller
            // tries again once it's done, config_writers_active()).
            cleared = config_unpair_until_restart();
            break;
        case SETUP_RESET_FAILED_SETUP:
            cleared = config_clear_failed_setup();   // the device key included, the setup's network kept
            break;
        case SETUP_RESET_UNPAIR:
        default:
            cleared = config_clear_setup();   // the device key and Wi-Fi included
            break;
    }
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    if (cleared) s_session_tokens_held = true;
    session_tokens_lock_give();
#endif
    auth_lock_give();
    if (!cleared) {
        ESP_LOGE(TAG, "setup credential deletion could not be verified");
    }
    return cleared;
}

// Reset to a clean, unpaired state: drop transports, disconnect Wi-Fi (no
// reconnect until the restart), and clear the pairing with the saved Wi-Fi (a
// failed setup's clean-up keeps the network it saved). Every pairing-recovery
// path funnels through here; BLE is left as-is for the caller to keep
// advertising or reboot. Success means NVS committed every erase and readback
// verified each credential absent.
static void setup_disconnect_to_clean(void) {
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
    // A BLE-only gadget never starts Wi-Fi, the VM session or the tunnel.
    forget_vm_session();
    vm_api_set_base_url(NULL);
    noise_ctrl_set_host(NULL);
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


// The owner data wipe goes before the pairing's erase (owner_data.h), with the Wi-Fi driver's and Muse's own copies of
// the network on an unpair or reset (forget_wifi; a setup keeps the network it brings). An NVS too full to take its
// marks still takes
// erases: the last owner's entries a set-up gadget can do without make room (config_make_room_for_reset()), so a
// power cut meanwhile leaves the owner a gadget to reset again, never an unpaired one with their data. False: still
// no room, or another failure: the reset doesn't go ahead, and the gadget stays set up. locks_held: the caller holds
// the token locks (a revoked token's unpair), so none is taken here.
static bool owner_data_forget_making_room(const char *source, bool forget_wifi, bool locks_held) {
    if (config_setup_held()) return false;   // held: nobody's things go until it's decided (config_hold_setup())
    if (owner_data_forget(source, forget_wifi)) return true;
    if (!owner_data_short_of_room()) return false;   // any other failure keeps everything
    bool made;
    if (locks_held) {
        made = config_make_room_for_reset(forget_wifi);
    } else {
        auth_lock_take();
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        session_tokens_lock_take();   // no token refresh writes meanwhile
#endif
        made = config_make_room_for_reset(forget_wifi);
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        session_tokens_lock_give();
#endif
        auth_lock_give();
    }
    return made && owner_data_forget(source, forget_wifi);
}

#if !CONFIG_MUSE_GADGET_BLE_AUDIO
// A Wi-Fi setup's erase of the last owner's setup a boot left unpaired for later (on_provision(), their data's wipe
// recorded, once it has saved and joined its own network, ssid): config_unpair()'s, in its order, but the network this
// setup joined stays, and nothing waits for a restart (the setup goes on). Their pairing, then every other saved
// network (with the trial that would bring them back: there's nothing of theirs to go back to) and the other copies of
// their networks (the Wi-Fi driver's and Muse's own; the live connection is this setup's), and the setup marker last,
// so a cut anywhere leaves the marker for the next boot's unpair. False: a step not verified.
static bool setup_unpair_keeping_network(const char *ssid) {
    return config_clear_pairing() && wifi_known_keep_only(ssid) && owner_data_forget_wifi_copies()
           && config_clear_setup_complete();
}
#endif

#if CONFIG_MUSE_GADGET_BLE_AUDIO
// A re-setup's owner cleanup (the passcode, the face, the clips: passcode_forget()) runs right after its commit;
// a power cut between the two kept the last owner's passcode and face. So the commit marks it first
// (owner_wipe: a re-setup's rollback, at once or at boot, erases it before the journal closes, so a setup rolled
// back never wipes), and the next boot finishes it.
#define OWNER_WIPE_KEY "owner_wipe"
static bool s_owner_wipe_due;
// A setup committed whose cleanup didn't finish, its marks left (commit_setup()): it fails with no auth_ok, unpaired
// (setup_fail_for_session()).
static bool s_owner_change_unfinished;
#endif

// The passcode lock lives and dies with the pairing: Reset pairing, the app's
// Forget (the token proof's clear), a setup reset, a completed Link setup and a boot finishing an owner change erase
// it with the device token. Only once the pairing's own erase or commit succeeded, so a
// reset that failed leaves the lock in place. Its record goes on every image, UI or not: a later UI image would
// lock the next owner out with it. So does the rest of the owner wipe's late part: the avatar's face and what the
// owner left in Link's store beside the pairing (owner_data_forget_late()). false: one of them stayed (a pending save
// of the live lock is checked by muse_passcode_store_clean).
static bool passcode_forget(const char *why) {
#if CONFIG_MUSE_ENABLED
    muse_passcode_forget(why);   // the live lock first: a save of it under way ends before the record goes
#endif
    // Not set up (an unpair, a reset, a boot finishing one): no phone to keep, so the bonds go with it too.
    // A marker that can't be read counts as set up: the phone that just set it up keeps its bond.
    bool lock = owner_data_forget_late(!config_setup_complete_or_unreadable());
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
    return lock && face;
}

#if CONFIG_MUSE_GADGET_BLE_AUDIO
// The mark retires only once the cleanup is verified: the face and passcode records erased and the passcode store
// clean (its save worked). Until then it stays, and the next boot does the cleanup again. A boot's replay restarts
// once the mark is gone (owner_data_restart_owed()), so a cleanup that keeps failing never restarts in a loop; a
// setup's commit restarts after its auth_ok instead.
static bool s_owner_wipe_retire, s_owner_wipe_replayed;

static void owner_wipe_retire(void) {
    if (!s_owner_wipe_retire) return;
#if CONFIG_MUSE_ENABLED
    if (!muse_passcode_store_clean()) return;
#endif
    s_owner_wipe_retire = false;
    if (config_erase_key(OWNER_WIPE_KEY) && s_owner_wipe_replayed && owner_data_restart_owed()) {
        restart_after_setup_reset();
    }
}
#endif

// A setup's owner change, on every image: a committed re-setup forgets what the last owner kept beside the pairing,
// as an unpair or a reset does, and a first setup what was set by hand on the unset gadget (a hand-set Muse account
// included, by phone setup or the console): their records, apps, files and clips (owner_data_forget()), and what
// forget_owner_live() drops. Never on a rollback. A gadget does it at its commit (commit_setup), the Wi-Fi build just
// before it stores the setup's device key and tokens (on_provision). keep_phone: the phone that just set the gadget
// up keeps its bond, the earlier phones' go (false at boot, with no phone to keep). owned: a re-setup or its replay,
// whose last owner's RAM a restart clears (owner_data_restart_owed()); a first setup's hand-set account goes live.
// False: the earlier phones' bonds weren't erased, a record stayed or the wipe wasn't recorded, so the owner change
// isn't clean and its mark stays (the next boot retries) or the setup fails.
static bool owner_change_forget(const char *why, bool keep_phone, bool owned) {
    // false: its mark wasn't recorded, so this one stays. A first setup has no pairing to erase first: its late part
    // (a hand-set passcode, the face) goes at once, the setting-up phone's bond kept, so no cut leaves it owed.
    bool wiped = owned ? owner_data_forget(why, false)
                       : owner_data_forget_unowned(why) && owner_data_forget_late(false);
    bool bonds = forget_owner_live(keep_phone);
    if (!bonds) {
        ESP_LOGE(TAG, "owner change not clean (%s): the earlier phones' bonds or the saved connectivity history "
                      "weren't erased", why);
    }
    if (!wiped) ESP_LOGE(TAG, "owner change not clean (%s): the owner data wipe wasn't recorded", why);
    return bonds && wiped;
}

#if CONFIG_MUSE_GADGET_BLE_AUDIO
static void owner_wipe_replay(void) {
    if (!s_owner_wipe_due) return;
    s_owner_wipe_due = false;
    s_owner_wipe_replayed = true;
    bool links = owner_change_forget("an owner change cut short", false, true);   // no phone to keep at boot
    bool forgot = passcode_forget("an owner change cut short");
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
                                   size_t proof_k_size, app_session_binding_t *binding) {
    session_tokens_lock_take();
    // A re-setup's begin takes this lock and its commit runs before the
    // hold ends: none is part-way through what is read here.
    bool ok = !s_session_tokens_held
              && config_get_token_pair(access_token, access_size, refresh_token, refresh_size);
    // The device key and its binding with the pair they go with, as setup
    // stored them. A keyed setup whose binding can't be read whole gives no
    // credential at all, never a keyless one. A build without device-key
    // auth hands over no binding.
#if !CONFIG_HOMEHUB_DEVICE_KEY_AUTH
    mbedtls_platform_zeroize(binding, sizeof(*binding));
#else
    if (ok && config_get_device_key_text(binding->device_key, sizeof(binding->device_key),
                                         binding->key_id, sizeof(binding->key_id),
                                         binding->vm_id, sizeof(binding->vm_id),
                                         binding->vm_kind, sizeof(binding->vm_kind))
                  == CONFIG_DEVICE_KEY_UNUSABLE) {
        ESP_LOGE(TAG, "device session credentials: the device key can't be read whole; none handed over");
        mbedtls_platform_zeroize(access_token, access_size);
        mbedtls_platform_zeroize(refresh_token, refresh_size);
        ok = false;
    }
#endif
    // The id the pair is for (none stored: a setup from before ids, mg_glue.c decides); one there that can't be read
    // hands nothing over, never sealed under another id (the empty one included).
    if (ok && config_read_node_id(node_id, node_size) == CONFIG_KEY_LOOKUP_ERROR) {
        ESP_LOGE(TAG, "device session credentials: the node id can't be read; none handed over");
        mbedtls_platform_zeroize(access_token, access_size);
        mbedtls_platform_zeroize(refresh_token, refresh_size);
        ok = false;
    }
    if (!ok) mbedtls_platform_zeroize(binding, sizeof(*binding));
    *access_expires_at = ok ? config_get_token_expires() : 0;
    if (!ok) node_id[0] = '\0';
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

#if !CONFIG_MUSE_GADGET_BLE_AUDIO
// A boot that left the last owner's unpair for later (an update to verify it couldn't keep: unusable_setup_at_boot())
// keeps their setup whole in NVS, its tokens withheld, and runs unset. A setup on that boot finishes the unpair first,
// once it has committed the image (on_provision()); until then its failure leaves that setup for the next boot, and
// from then on the setup is an owner change: it ends with the unpair's late part and a restart
// (setup_fail_for_session(), or after auth_ok).
static bool s_owner_unpair_deferred, s_setup_unpaired_owner;
#endif

// reason: why, for the phone (protocols/README.md, wifi_failed), as this
// attempt found it, or "". Passed in, never read back from an earlier join: a
// setup refused before it joined anything has its own.
static void setup_fail_for_session(const char *stage, const char *status, const char *reason,
                                   uint32_t session_generation) {
    bool wifi_only = strcmp(stage, "wifi") == 0;
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // Setting a set-up gadget up again (its re-provisioning journal is open):
    // the old setup comes back, and the device stays set up and connected as
    // it was (protocols/README.md, Gadget setup v2). If the old values can't
    // be put back, it ends up clean, never with parts of two setups. Nor can
    // they once it committed: a commit whose cleanup didn't finish (a first
    // setup's ends unpaired the same way).
    bool committed = s_owner_change_unfinished;
    s_owner_change_unfinished = false;
    bool resetup = committed || config_reprovision_open();
    // A network this re-setup saved on trial is owed back first, before the
    // journal goes: a power cut before on_provision() puts it back (done:)
    // still reverts it at boot.
    if (resetup && s_setup_wifi_out) s_setup_wifi_owed_now = wifi_known_trial_owe_revert();
    // The rollback erases the marks its commit wrote (the owner change's, the clips') before it closes the journal,
    // so the owner who keeps the gadget is never wiped by them; one it can't erase leaves the journal open, not
    // restored (config_reprovision_rollback()).
    bool restored = resetup && !committed && config_reprovision_rollback();
    if (restored) {
        ESP_LOGW(TAG, "setting up again failed at stage '%s' (%s); the old setup stays",
                 stage, status);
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
    // A setup on a boot that left the last owner's unpair for later, before it finished that unpair (on_provision()):
    // their setup stays whole for the next boot, and this one stored nothing beside it but its network, which goes back
    // (done:). Once it has, its failure ends the unpair as a re-setup's that couldn't be put back does (below).
    bool restored = s_owner_unpair_deferred, resetup = s_setup_unpaired_owner, committed = false;
    if (restored) {
        ESP_LOGW(TAG, "setup failed at stage '%s' (%s); the last owner's setup stays for the next boot's unpair",
                 stage, status);
    }
#endif
    if (!restored) {
        ESP_LOGW(TAG, "pairing failed at stage '%s' (%s); wiping partial state for clean re-pair",
                 stage, status);
    }
    // The operation gate still belongs to this worker, so a replacement
    // request cannot have stored credentials. Roll back this worker's partial
    // state even when its BLE session has already gone away.
    // A re-setup whose old setup couldn't be put back leaves the gadget with no owner: the last one's things go as
    // at any unpair, the wipe recorded before the pairing's erase (reset_setup_with_gate_held()). A first setup's
    // failure had no owner to forget.
    // That's an unpair: their networks go too (the ones from before the setup aren't put back). Any other failure
    // keeps the networks the setup rules leave (SETUP_RESET_FAILED_SETUP).
    bool unowned = resetup && !restored;
    // No owner: nothing authorized by the last setup goes on, whatever the cleanup below manages (as a commit's own
    // forget_vm_session() and mg_glue_setup_changed()).
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
    if (unowned) forget_vm_session();
#endif
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    if (unowned) mg_glue_setup_changed();   // a token proof made with the old key too
#endif
    bool forgot = !unowned || owner_data_forget_making_room(stage, true, false);
    // Not recorded: the pairing stays, the journal still open for the next boot's recovery (a storage error; a held
    // setup's store refuses the wipe, config_hold_setup()). A committed setup's own marks carry its owner cleanup to
    // the next boot (owner_wipe_replay()), so its unpair goes on without that record.
    bool cleared = restored || ((forgot || committed)
                                && setup_wipe_to_clean(unowned ? SETUP_RESET_UNPAIR : SETUP_RESET_FAILED_SETUP));
    if (resetup && !restored && cleared) {
        forgot = passcode_forget(stage) && forgot;
        forgot = forget_owner_live(false) && forgot;
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        // The unpair did the owner change's whole cleanup: its mark goes (left, the next boot does it again).
        if (forgot) forgot = config_erase_key(OWNER_WIPE_KEY);
#endif
        // No owner now: a restart before a new one sets it up (its status goes out first).
        if (owner_data_restart_owed()) restart_after_setup_reset();
    } else if (unowned && !cleared) {
        // Its unpair failed: as at any unpair, a restart for a stored record (boot finishes it, its status going out
        // first), else writes stay held and the whole unpair is queued (the owner data's record, its own, the erase).
        // (A failed setup's own clean-up keeps its scope for the next try instead: config_clear_failed_setup().)
        if ((forgot || committed) && config_owner_reset_recorded()) {
            (void)link_events_forget_owner();   // nor the connectivity history saved again by the restart
            restart_after_setup_reset();
        } else {
            // A committed setup never stays set up meanwhile: its marker goes, so a restart before the queued unpair
            // finishes clears it as a setup cut short (setup_boot.h).
            if (committed && !config_clear_setup_complete()) ESP_LOGE(TAG, "the failed setup's marker stays");
            queue_failed_reset(SETUP_RESET_UNPAIR);
        }
    }
    cleared = cleared && forgot;   // not all forgotten: reported as a storage error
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
        ble_server_send_pairing_status_reason(reported_status, cleared ? reason : "",
                                              session_generation);
    } else {
        ble_server_send_status(reported_status);
    }
    if (wifi_only) {
        setup_window_lock_take();
        if (!link_pairing_extend_provisioning_deadline(session_generation)) {
            // The attempt outlasted its provisioning window, its idle limit long
            // passed: the session ends as that limit ends one (the sealed
            // pairing_confirm_timeout, then a disconnect), never left open with
            // no answer.
            bool ends = session_generation != 0 && link_pairing_session_is_current(session_generation);
            if (ends) ui_set_status("pairing_confirm_timeout");
            setup_window_lock_give();
            if (ends) {
                ESP_LOGW(TAG, "the setup attempt outlasted its provisioning window: the session ends");
                confirmed_idle_end(session_generation);
            }
            return;
        }
        // Kept for a retry, which renews its window as it starts
        // (on_provision()); not a session that already set the device up (a
        // persistent Link's), which keeps what's left of it.
        if (!link_pairing_session_committed(session_generation)) s_retry_session = session_generation;
        uint32_t generation = advance_confirm_generation_locked();
        setup_window_lock_give();
        start_confirm_timeout(CONFIRM_TO_RETRY, generation,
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
    setup_fail_for_session("pairing", "auth_failed", "", session_generation);
    return false;
}

// Setup stops BLE for good once it's done (the Wi-Fi Link setup): boards that keep BLE for a companion service, a
// BLE gadget's, or the Muse UI's own (which restarts instead, PAIR_THEN_RESTART) don't.
#define SETUP_STOPS_BLE (!CONFIG_MUSE_ENABLED && !CONFIG_HOMEHUB_BLE_PERSISTENT && !CONFIG_MUSE_GADGET_BLE_AUDIO)

static void shutdown_ble_task(void *arg) {
    (void)arg;
#if SETUP_STOPS_BLE
    // auth_ok is out: BLE goes once the phone has left, or after 1 s at most, and then the VM session may start
    // (noise_ctrl_hold_start()), so the two never hold internal RAM at once.
    for (int waited_ms = 0; waited_ms < 1000 && ble_server_has_connection(); waited_ms += 10) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
#else
    vTaskDelay(pdMS_TO_TICKS(1000));
#endif
    ui_set_ble("off");
#if !SETUP_STOPS_BLE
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
    noise_ctrl_release_start();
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

#if !CONFIG_MUSE_GADGET_BLE_AUDIO
// A Wi-Fi setup's commit from its staged mark's "commit" on (commit_setup(), or a boot that finds it cut short): what
// was set by hand goes, then the setup marker, then the staged mark. False: not all of it, and the mark stays for the
// next boot to finish.
static bool finish_staged_commit(const char *why) {
    if (!owner_change_forget(why, true, false)) return false;   // no phone connected at boot: all bonds go
    if (!config_mark_setup_complete()) return false;
    (void)config_erase_key(SETUP_STAGED_KEY);   // committed: the marker wins over it at boot
    passcode_forget(why);
    return true;
}
#endif

// A new pairing, committed. The voice path's view of it goes along now, not at
// the next press or restart, so "Hey Muse" listening (which waits for it)
// arms after a first setup without one. On this task: it reads NVS, which the
// voice task's PSRAM stack can't.
static void setup_committed(void) {
    atomic_fetch_add_explicit(&s_setup_gen, 1, memory_order_acq_rel);
#if CONFIG_HOMEHUB_VOICE
    voice_chat_refresh();
#endif
}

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
    // credentials and seal use, and the id in use from now on (an earlier
    // setup's id, homelink- included, stays until this commit replaces it).
    if (!config_set_str("node_id", identity_setup_node_id())) return false;
    // Setting a set-up gadget up again: its journal was opened before
    // anything was written.
    bool resetup = config_reprovision_open();
    // A first setup forgets what was set by hand before it, on every image, before the marker, so a cut never leaves
    // it beside the new setup; a failed erase fails the setup.
    if (!resetup && !owner_change_forget("Link setup", true, false)) return false;
    if (!config_mark_setup_complete()) return false;
    // Closing a re-setup's journal is the commit point; from here the old
    // tokens and proof key are gone.
    if (resetup && !config_set_str(OWNER_WIPE_KEY, "1")) return false;   // before the commit (owner_wipe_replay)
    if (resetup && !config_reprovision_commit()) return false;
    // An owner change's wipe first, then its late part with the passcode (owner_data.h).
    bool links = !resetup || owner_change_forget("Link setup", true, true);   // the new owner's phone keeps its bond
    bool forgot = passcode_forget("Link setup");
    // The owner change's mark goes here, once its cleanup is verified (owner_wipe_retire() is a boot replay's).
#if CONFIG_MUSE_ENABLED
    bool saved = muse_passcode_store_clean();
#else
    bool saved = true;
#endif
    if (resetup && links && forgot && saved) (void)config_erase_key(OWNER_WIPE_KEY);
    // A first setup's late part (a passcode set by hand, the face) has no mark to carry it to a boot: its records not
    // erased, or the passcode's save not done, fail it the same way.
    bool late_left = !resetup && !(forgot && saved);
    // A mark still there (an owner change's, a first setup's included when a boot couldn't finish it, or the clips'):
    // no auth_ok. A restart would finish the cleanup with no phone to keep, taking the new phone's bond and what it
    // saved, or forget the clips recorded since, so the setup fails, unpaired (setup_fail_for_session()).
    bool wipe_left = config_key_lookup(OWNER_WIPE_KEY) != CONFIG_KEY_NOT_FOUND;
    if (wipe_left || late_left || config_key_lookup("mg_q_forget") != CONFIG_KEY_NOT_FOUND) {
        ESP_LOGE(TAG, "set up, but the cleanup before it didn't finish (%s): unpairing",
                 late_left ? (!forgot ? "the passcode or face records" : "the passcode's save")
                 : !wipe_left ? "the clips or their mark" : !resetup ? "an earlier owner change's"
                 : !links ? "the bonds or owner data" : !forgot ? "the passcode or face records"
                 : !saved ? "the passcode's save" : "the owner change's mark");
        s_owner_change_unfinished = true;
        return false;
    }
    // A gadget set up with another id takes this setup's now.
    if (identity_refresh_node_id()) {
        ESP_LOGI(TAG, "node id is now %s", identity_node_id());
        noise_ctrl_set_node_id(identity_node_id());
    }
    setup_committed();
    return true;
#else
    // The setup's credentials are staged (on_provision) and its VM checked where the board checks one: what was set
    // by hand on the unset gadget goes now, on every image, then the marker. Its staged mark says the commit began
    // first: a cut before that, the boot drops the staged credentials (setup_boot.h); a cut after it, what was set by
    // hand is going and can't come back, so the boot finishes the setup (finish_staged_commit()). A failed erase
    // fails the setup.
    if (!config_mark_setup_committing()) return false;
    if (!finish_staged_commit("Link setup")) return false;
    setup_committed();
    return true;
#endif
}

static void stop_setup_ble(const char *reason) {
    setup_window_lock_take();
    advance_confirm_generation_locked();
    setup_window_lock_give();
    if (!s_ble_started) {
#if SETUP_STOPS_BLE
        noise_ctrl_release_start();   // nothing to wait for
#endif
        return;
    }
    ESP_LOGI(TAG, "setup complete via %s; stopping BLE", reason);
    if (xTaskCreate(shutdown_ble_task, "ble_stop", 4096, NULL, 4, NULL) != pdPASS) {
        ESP_LOGW(TAG, "failed to start BLE stop task");
        vTaskDelay(pdMS_TO_TICKS(1000));
        ui_set_ble("off");
#if !SETUP_STOPS_BLE
        ble_server_stop_advertising(false);
#if CONFIG_HOMEHUB_BLE_PERSISTENT
        ble_server_set_companion_advertising(true);
        ble_coex_set_active(true);
#endif
#else
        ble_server_full_shutdown();
        noise_ctrl_release_start();
#endif
    }
}

// Commits the setup; auth_ok goes out once that holds, before BLE stops.
static bool complete_setup_and_stop_ble(const char *reason, uint32_t session_generation) {
    if (session_generation != 0) {
        if (!link_pairing_commit_provisioning(session_generation, commit_setup)) {
            return false;
        }
        // An owner change restarts once auth_ok is out (owner_data_restart_owed()): what was written back since its
        // wipe goes before that answer, so what the new owner's phone writes meanwhile stays. Not all erased: no
        // auth_ok (the caller fails the setup).
        if (owner_data_restart_owed() && !owner_data_sweep_before_answer()) {
            ESP_LOGE(TAG, "set up, but what the last owner's settings wrote back wasn't all erased");
            return false;
        }
        ble_server_send_pairing_status("auth_ok", session_generation);
    } else if (!config_mark_setup_complete()) {
        ESP_LOGW(TAG, "failed to mark setup complete");
    } else {
        atomic_fetch_add_explicit(&s_setup_gen, 1, memory_order_acq_rel);   // a new pairing
    }
    stop_setup_ble(reason);
    return true;
}

// On boards with the full UI, display and audio leave too little internal RAM
// to hold BLE, Wi-Fi and a TLS handshake at once (the S3's esp-aes DMA buffers fail even
// with PSRAM). Pairing ends once the credentials are saved, and the device
// restarts to reach its VM with the BLE stack never started.
#define PAIR_THEN_RESTART CONFIG_MUSE_ENABLED

static char *load_token_unlocked(const char *key) {
    if (config_credentials_withheld()) return NULL;   // a pair boot left unused (config_store.h)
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
// else 0, none (and none without expires_in). The clock is set by a phone's
// set_unix_time (components/muse, muse_clock), by device-key auth's SNTP, and
// on the daily-wake profile by its own SNTP and the server's Date
// (daily_wake.c).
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
    // The token service has taken the refresh token this pair replaces (it takes it once more, never twice), so a
    // write that fails never erases what's stored, as a setup's does: the refresh token goes first, and a cut or a
    // refused write leaves the old pair, or the new refresh token beside the old access token, which the next
    // refresh replaces.
    (void)access_expires_at;
    (void)used_refresh;
    if (!access_token || !*access_token || !refresh_token || !*refresh_token) return false;
    config_erase_key("tok_update");  // a journalled pair would be finished over this one
    config_erase_key("tok_exp");     // the old pair's access_expires_at
    bool ok = config_set_str("refresh_token", refresh_token) && config_set_str("access_token", access_token);
    config_erase_key("auth_token");  // legacy key from early Link firmware
    if (ok) note_access_token_fresh();
    return ok;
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
// again, so retrying it would only loop. Unpair, the saved Wi-Fi with it as
// every unpair, keeping the device key (an unauthenticated signal), and no
// config write (a network saved meanwhile) until the restart the deferred
// unpair ends with. The caller hands the rest of the unpair to the app task
// (defer_unpair_after_revocation()). A setup's own credentials refused while it
// runs are its failure's to clean up: the networks follow the setup's rules
// (the ones from before it come back), so only the pairing goes here.
// A token's digest (FNV-1a, 64 bits): enough to tell one pair from the next, never kept as the token.
static uint64_t token_digest(const char *token) {
    uint64_t h = 1469598103934665603ULL;
    for (const unsigned char *c = (const unsigned char *)token; c && *c; c++) h = (h ^ *c) * 1099511628211ULL;
    return h;
}

// Whether the refresh token stored now is newer than the one the token service refused (s_refused_refresh_digest),
// under the lock its writer takes: the committed one alone (config_get_refresh_token()), its access token gone or not.
// *replaced false also when none is stored (erased already) or nothing was noted. False: it can't be read (an NVS
// error, no memory), never taken for either.
static bool refused_refresh_checked_locked(bool *replaced) {
    *replaced = false;
    if (!s_refused_refresh_digest) return true;
    char *now = calloc(1, TOKEN_BUF_BYTES);
    if (!now) return false;
    config_key_lookup_t found = config_get_refresh_token(now, TOKEN_BUF_BYTES);
    if (found == CONFIG_KEY_FOUND) *replaced = token_digest(now) != s_refused_refresh_digest;
    for (volatile char *c = now; c < now + TOKEN_BUF_BYTES; c++) *c = 0;
    free(now);
    return found != CONFIG_KEY_LOOKUP_ERROR;
}

// A setup's own credentials, stored and in use while it checks them (s_setup_credentials_on_trial): their refusal is
// that setup's failure to clean up, by the setup's rules. At any other time (a re-setup's prompt open, say) the
// refused token is the committed pairing's.
static bool setups_own_credentials(void) {
    return atomic_load(&s_setup_credentials_on_trial);
}

static void handle_device_token_revoked_unlocked(const char *context) {
    bool in_setup = setups_own_credentials();
    ESP_LOGW(TAG, "%s: device credentials revoked; unpairing", context);
    s_last_vm_auth_refresh_attempt_us = 0;
    s_last_vm_auth_refusal_us = 0;
    s_vm_auth_refresh_interval_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
    s_vm_auth_refusals = 0;
    // One reading decides (read once): a setup marker that can't be read is a staged setup's refusal or an owner's
    // revocation, there's no telling which, so nothing goes (an owner wipe could take what predates a staged setup).
    // Held: the tokens unused, the next boot decides (they're refused again then, under a marker that reads).
    config_setup_t setup = config_setup_state();
    if (setup == CONFIG_SETUP_UNKNOWN) {
        ESP_LOGW(TAG, "%s: the setup marker can't be read; held for the next boot", context);
        config_hold_setup();
        return;
    }
    // A Wi-Fi setup's staged credentials refused before its commit (its VM check): nobody was set up, so nothing set
    // by hand goes; only what it staged does (the setup's failure clears it too).
    if (setup == CONFIG_SETUP_UNSET && config_setup_staged_or_unreadable()) {
        if (!config_clear_pairing()) ESP_LOGE(TAG, "%s: the staged setup's deletion could not be verified", context);
        return;
    }
    // Before the pairing's erase: the deferred unpair may not come before a restart. Not recorded: the pairing stays
    // for the deferred unpair, which asks again.
    if (!owner_data_forget_making_room(context, !in_setup, true)) {
        ESP_LOGE(TAG, "%s: the owner data wipe wasn't recorded; the pairing stays for now", context);
    } else if (in_setup ? !(config_clear_pairing() && config_clear_setup_complete()) : !config_unpair_until_restart()) {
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

// A refresh with no answer kept (VM_API_ERR_UNANSWERED): the token service may have rotated the pair, so the stored
// refresh token may now be one behind, which it takes once more. Sent again at once, on the link that just lost an
// answer, a second lost answer would leave it two behind and unpair the device: the pair stays as it is, and its
// next refresh waits out the backoff a refusal starts, a rejected access token's included.
static void note_device_token_refresh_unanswered_unlocked(void) {
    ESP_LOGW(TAG, "device token refresh had no answer the device could keep; keeping the pair, refreshing later");
    count_vm_auth_refusal_unlocked();
}

// A planned restart's wait for a device token refresh under way (muse_restart_set_drain()): at most
// TOKEN_ROTATION_RESTART_WAIT_MS, then it restarts anyway; what's stored is whole either way (the journal on a gadget;
// elsewhere the old pair, or the new refresh token, never neither).
static void token_rotation_drain(void) {
    if (!atomic_load(&s_token_rotation_in_flight)) return;
    ESP_LOGI(TAG, "restart waits up to %d ms for the device token refresh under way", TOKEN_ROTATION_RESTART_WAIT_MS);
    int64_t until = esp_timer_get_time() + (int64_t)TOKEN_ROTATION_RESTART_WAIT_MS * 1000;
    while (atomic_load(&s_token_rotation_in_flight) && esp_timer_get_time() < until) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (atomic_load(&s_token_rotation_in_flight)) {
        ESP_LOGW(TAG, "restarting with the device token refresh still under way");
    }
}

static void defer_unpair_after_revocation(void) {
    ui_set_status("auth_failed");
    led_status_set_state(LED_STATE_ERROR);
    if (setups_own_credentials()) {
        ESP_LOGW(TAG, "token revoked during setup; setup failure will clean state");
        return;
    }
    ESP_LOGW(TAG, "token revoked - deferring unpair to app task");
    atomic_store_explicit(&s_revoked_setup_gen, atomic_load_explicit(&s_setup_gen, memory_order_acquire),
                          memory_order_release);
    atomic_store_explicit(&s_token_revoked_reset_pending, true,
                          memory_order_release);
}

// The id the stored tokens are for, read again when it couldn't be (identity_paired_node_id()), and the one
// link.register names (noise_ctrl_set_node_id()). "": none to use (one stored but unreadable, or credentials stored
// with none): nothing mints, refreshes or registers with them.
static const char *paired_node_id(void) {
    const char *node_id = identity_paired_node_id();
    noise_ctrl_set_node_id(node_id);
    return node_id;
}

// node_id: the id the tokens are for, identity_node_id() except in setup,
// which mints for the id it offered (identity_setup_node_id()).
static bool mint_and_store_device_tokens_unlocked(const char *source_token,
                                                  const char *username,
                                                  const char *node_id,
                                                  bool *revoked) {
    if (!node_id || !node_id[0]) {
        ESP_LOGE(TAG, "no node id for these credentials; nothing minted");
        return false;
    }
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
    // From here the device goes by the new setup's id (one set up with
    // another id leaves it behind with its old tokens).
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
    bool ok = mint_and_store_device_tokens_unlocked(legacy, NULL, paired_node_id(), revoked);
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
//                                 (its saved Wi-Fi with it) and a 403 backs off.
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
        ok = mint_and_store_device_tokens_unlocked(access, NULL, paired_node_id(), &revoked);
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
    const char *node_id = paired_node_id();
    if (!node_id[0]) {
        ESP_LOGE(TAG, "no node id for these credentials; no refresh");
        goto done;   // never under a guess: the next attempt reads the id again
    }
    atomic_store(&s_token_rotation_in_flight, true);   // a planned restart waits for it (token_rotation_drain())
    int rc = vm_api_refresh_device_token(NULL, refresh, node_id, &tokens, &method);
    if (rc == 0) {
        // Stored before anything else: the token service has already used the token it replaces.
        ok = store_refreshed_pair_unlocked(tokens.access_token, tokens.refresh_token,
                                           access_expires_from(tokens.expires_in_s, tokens.server_date_s), refresh);
        atomic_store(&s_token_rotation_in_flight, false);
        vm_device_tokens_free(&tokens);
        ESP_LOGI(TAG, "device token refresh %s (method=%d)", ok ? "stored" : "not stored", (int)method);
        goto done;
    }
    atomic_store(&s_token_rotation_in_flight, false);
    vm_device_tokens_free(&tokens);
    if (rc == VM_API_ERR_UNANSWERED) {
        note_device_token_refresh_unanswered_unlocked();
        ok = allow_stale_on_refresh_failure;
        goto done;
    }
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
            if (same) {
                s_refused_refresh_digest = token_digest(refresh);
                handle_device_token_revoked_unlocked("device token refresh");
            }
            session_tokens_lock_give();
            if (!same) {
                ESP_LOGW(TAG, "device token refresh revoked a pair since replaced; keeping the new pair");
                ok = true;
                goto done;
            }
#else
            s_refused_refresh_digest = token_digest(refresh);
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
    // No id the stored tokens are for (identity.h): the device's bearer goes nowhere, so no VM list (nor the
    // Muse VM's token for chat) under none.
    if (!paired_node_id()[0]) {
        ESP_LOGE(TAG, "no node id for these credentials; no VM list");
        return VM_API_ERR_FAILED;
    }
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

// The stored device key's state as this build uses it: a build without
// device-key auth (CONFIG_HOMEHUB_DEVICE_KEY_AUTH) never uses a key, even one
// an earlier build stored.
static config_device_key_state_t device_key_state(void) {
#if CONFIG_HOMEHUB_DEVICE_KEY_AUTH
    return config_device_key_state();
#else
    return CONFIG_DEVICE_KEY_ABSENT;
#endif
}

// The VM device.set_vm picked (by URL) and the one setup named
// (save_setup_vm()), for vm_select_unbound(); each "" when there is none.
static void load_unbound_vm_choice(char *picked_url, size_t url_cap,
                                   char *setup_vm_id, size_t id_cap) {
    if (!config_get_str("vm_url", picked_url, url_cap)) picked_url[0] = '\0';
    if (!config_get_str("setup_vm", setup_vm_id, id_cap)) setup_vm_id[0] = '\0';
}

// A keyed device connects only to the VM its key is bound to. PRESENT fills
// bound_vm_id. UNUSABLE means keyed without a usable binding: connect nowhere
// rather than fall back to the keyless path.
static config_device_key_state_t load_vm_binding(char *bound_vm_id, size_t cap) {
    config_device_key_state_t state = device_key_state();
    if (state == CONFIG_DEVICE_KEY_PRESENT
        && !config_get_bound_vm(bound_vm_id, cap, NULL, NULL)) {
        state = CONFIG_DEVICE_KEY_UNUSABLE;
    }
    if (state != CONFIG_DEVICE_KEY_PRESENT) bound_vm_id[0] = '\0';
    return state;
}

static void note_bound_vm_unavailable_with_gate_held(void) {
    int64_t interval = s_bound_vm_retry_interval_us;
    int64_t wait = jittered_us(interval);
    s_bound_vm_retry_at_us = esp_timer_get_time() + wait;
    s_bound_vm_retry_interval_us = interval * 2 > BOUND_VM_RETRY_MAX_INTERVAL_US
                                   ? BOUND_VM_RETRY_MAX_INTERVAL_US
                                   : interval * 2;
    ESP_LOGW(TAG, "bound VM unavailable; retrying in %llds",
             (long long)(wait / 1000000));
}

static void note_bound_vm_connected_with_gate_held(void) {
    s_bound_vm_retry_at_us = 0;
    s_bound_vm_retry_interval_us = BOUND_VM_RETRY_MIN_INTERVAL_US;
}

// A VM id as the VM wake keeps it: a hash (FNV-1a), never 0.
static unsigned vm_wake_hash(const char *vm_id) {
    unsigned h = 2166136261u;
    for (const unsigned char *c = (const unsigned char *)vm_id; *c; c++) h = (h ^ *c) * 16777619u;
    return h ? h : 1;
}

// The VM the session connects to (vm_wake_hash(); 0: none yet): a VM wake's limits and holds are that VM's
// (on_vm_unreachable()).
static atomic_uint s_vm_wake_vm = ATOMIC_VAR_INIT(0);
static void vm_wake_target(const char *vm_id) {
    atomic_store(&s_vm_wake_vm, vm_wake_hash(vm_id));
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

    // Whichever path chose the target, a keyed device never connects to a VM
    // other than the one its key is bound to.
    char bound_vm_id[DEVICE_KEY_VM_ID_MAX + 1];
    config_device_key_state_t binding =
        load_vm_binding(bound_vm_id, sizeof(bound_vm_id));
    if (binding == CONFIG_DEVICE_KEY_UNUSABLE
        || (binding == CONFIG_DEVICE_KEY_PRESENT
            && strcmp(vm_id, bound_vm_id) != 0)) {
        ESP_LOGE(TAG, "refusing VM %s: device key binds this device to %s",
                 vm_id, bound_vm_id[0] ? bound_vm_id : "no usable VM");
        return false;
    }

    if (!paired_node_id()[0]) {
        ESP_LOGE(TAG, "no node id for these credentials; not registering");
        return false;
    }
    const char *network_ssid = strcmp(s_ui_wifi, "down") == 0 ? NULL : s_ui_wifi;
    bool ctrl_started = noise_ctrl_connect(vm_id, auth_token, network_ssid);
    if (!ctrl_started) {
        ESP_LOGE(TAG, "noise control start failed for %s", target->vm_url);
        return false;
    }
    vm_wake_target(vm_id);
    ESP_LOGI(TAG, "connecting to VM %s", vm_id);
    // The data-plane tunnel is multiplexed on the control session (stream 2);
    // no separate connection to start here.
    return true;
}

static bool connect_preferred_vm_with_gate_held(uint32_t session_generation) {
    char bound_vm_id[DEVICE_KEY_VM_ID_MAX + 1];
    config_device_key_state_t binding =
        load_vm_binding(bound_vm_id, sizeof(bound_vm_id));
    if (binding == CONFIG_DEVICE_KEY_UNUSABLE) {
        ESP_LOGE(TAG, "stored device key is unusable; connecting to no VM");
        note_bound_vm_unavailable_with_gate_held();
        return false;
    }

    vm_info_t vms[VM_API_MAX_VMS];
    int count = fetch_vms_with_refresh_with_gate_held(vms, VM_API_MAX_VMS);
    if (count <= 0) return false;
    if (session_generation != 0
        && !link_pairing_provisioning_session_valid(session_generation)) {
        vm_list_free(vms, count);
        return false;
    }

    const vm_info_t *target = NULL;
    if (binding == CONFIG_DEVICE_KEY_PRESENT) {
        // The bound VM or nothing: a missing entry is retried with backoff,
        // never replaced by the preferred or default VM.
        target = vm_find_bound(vms, count, bound_vm_id);
        if (!target) {
            ESP_LOGW(TAG, "bound VM %s is not in fetch_vms", bound_vm_id);
            note_bound_vm_unavailable_with_gate_held();
        }
    } else {
        char picked_url[256], setup_vm_id[DEVICE_KEY_VM_ID_MAX + 1];
        load_unbound_vm_choice(picked_url, sizeof(picked_url), setup_vm_id, sizeof(setup_vm_id));
        target = vm_select_unbound(vms, count, picked_url, setup_vm_id);
    }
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
    if (ok && binding == CONFIG_DEVICE_KEY_PRESENT) {
        note_bound_vm_connected_with_gate_held();
    }
    return ok;
}

// Retries the bound VM once the backoff set by
// note_bound_vm_unavailable_with_gate_held() has elapsed.
static void retry_bound_vm_if_due_with_gate_held(void) {
    if (s_bound_vm_retry_at_us == 0
        || esp_timer_get_time() < s_bound_vm_retry_at_us
        || !config_setup_complete()) {
        return;
    }
    if (noise_ctrl_is_connected()) {
        note_bound_vm_connected_with_gate_held();
        return;
    }
    // Hold the next attempt off even if this one fails before it learns
    // whether the bound VM is listed (fetch_vms down, say), counted from the
    // attempt's end: a failing fetch can outlast the wait.
    int64_t wait = jittered_us(s_bound_vm_retry_interval_us);
    int64_t armed = esp_timer_get_time() + wait;
    s_bound_vm_retry_at_us = armed;
    ESP_LOGI(TAG, "retrying the bound VM");
    if (connect_preferred_vm_with_gate_held(0)) {
        ui_set_status("auth_ok");
        led_status_set_state(LED_STATE_AUTH_OK);
    } else if (s_bound_vm_retry_at_us == armed) {
        // It failed before learning (no note_bound_vm_unavailable_with_gate_held()).
        s_bound_vm_retry_at_us = esp_timer_get_time() + wait;
    }
}

static void finish_vm_auth_refresh_task(void) {
    auth_lock_take();
    s_vm_auth_refresh_pending = false;
    auth_lock_give();
#if !CONFIG_MUSE_ENABLED
    // Link's heartbeat retry waits from a refresh's end, not from asking for
    // it: a failing one (fetch timeouts) can outlast the wait.
    atomic_store(&s_link_refresh_ended_s, (unsigned)(esp_timer_get_time() / 1000000));
#endif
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

// ---- VM wake ---------------------------------------------------------------
//
// A suspended VM has no route at the edge, so every connect to it fails until
// something wakes it. The Muse app wakes it before connecting; a gadget that is
// the VM's only client has to ask itself (on a 502, 503 or 504 from the edge:
// noise_upgrade_status_is_vm_unreachable()). At most one wake per
// VM_WAKE_INTERVAL_US, since the reconnects while the VM resumes fail too, and
// per VM_WAKE_REFUSED_INTERVAL_US once the API has refused one or has no wake
// for it (404): asking every 30 s would change nothing. A wake the API limits
// (429, or 503 with a Retry-After) waits its Retry-After; a 429 without one
// twice the last such wait, from that floor up to VM_WAKE_LIMITED_MAX_US:
// wakes every 30 s while the edge can't route would use up the owner's whole
// wake budget. Every wait runs up to a quarter longer at random (jittered_us()).
#define VM_WAKE_INTERVAL_US         (30LL * 1000000LL)
#define VM_WAKE_REFUSED_INTERVAL_US (10LL * 60 * 1000000LL)
#define VM_WAKE_LIMITED_MAX_US      (60LL * 60 * 1000000LL)
// The vm_api budget a refused wake's fetch_vms, refresh and second wake run under, from its answer
// (vm_api_budget_begin()): none of them starts past it, so the gate's non-blocking takers (an unpair, an update, a
// rejoin) aren't held off by a chain of them. The first wake isn't under it: a slow refusal leaves the check its
// whole budget.
#define VM_WAKE_BUDGET_MS 10000

// One wake hold per VM a pairing can list (VM_API_MAX_VMS): a VM past those
// takes the place of one whose hold has ended, and waits while none has.
#define VM_WAKE_VMS VM_API_MAX_VMS

// One VM's wake hold.
typedef struct {
    bool used;
    unsigned vm;          // the VM (vm_wake_hash())
    int64_t due_us;       // no wake of this VM before
    int64_t backoff_us;   // its last limited wait without a Retry-After (0: none since an answer)
    bool refusal_logged, missing_logged;
} vm_wake_hold_t;

// Claimed by on_vm_unreachable() and released by its task; the statics below
// are touched only by whoever holds it. Not the auth lock: the session task must
// not wait out a token refresh. The floor and the holds are one pairing's
// (s_setup_gen): another's start afresh, and an answer that comes back after it
// changed holds nothing off. Each hold is one VM's, kept while the session
// moves to another and back.
static atomic_bool s_vm_wake_pending = ATOMIC_VAR_INIT(false);
static int64_t s_vm_wake_due_us;   // no wake of any VM before (the floor)
static vm_wake_hold_t s_vm_wake_holds[VM_WAKE_VMS];
static unsigned s_vm_wake_for_setup;   // the pairing the floor and the holds are for

// A refused wake may only mean the stored access token expired: it's refreshed
// when a request is refused, and the session reconnects without fetch_vms.
// fetch_vms judges it, refreshing it on a 401; with a new token the wake goes
// once more. VM_API_ERR_AUTH only for a token fetch_vms has just accepted.
static int vm_wake_refused_with_gate_held(char **access, const char *vm_id, long *retry_after_s) {
    vm_info_t vms[VM_API_MAX_VMS];
    int count = fetch_vms_with_refresh_with_gate_held(vms, VM_API_MAX_VMS);
    if (count < 0) return VM_API_ERR_FAILED;   // no answer, or the token's own trouble: not the wake's
    vm_list_free(vms, count);
    char *now = load_token("access_token");
    if (!now) return VM_API_ERR_FAILED;
    if (strcmp(now, *access) == 0) {   // the token works: the wake itself was refused
        free(now);
        return VM_API_ERR_AUTH;
    }
    free(*access);
    *access = now;
    return vm_api_wake_vm(*access, vm_id, retry_after_s);
}

// The VM's hold, from now on kept: its own, an unused one, else one whose hold has ended (one with no backoff
// running first). NULL while every one holds its VM off still: no wake until one ends.
static vm_wake_hold_t *vm_wake_hold(unsigned vm, int64_t now) {
    vm_wake_hold_t *slot = NULL;
    for (int i = 0; i < VM_WAKE_VMS; i++) {
        vm_wake_hold_t *hold = &s_vm_wake_holds[i];
        if (hold->used && hold->vm == vm) return hold;
        if (slot && !slot->used) continue;
        if (!hold->used || (hold->due_us <= now && (!slot || (slot->backoff_us && !hold->backoff_us)))) slot = hold;
    }
    if (slot) *slot = (vm_wake_hold_t){.used = true, .vm = vm};
    return slot;
}

// How long a limited wake (429, or 503 with a Retry-After) holds its VM's next off: its Retry-After, at least the
// floor and at most VM_WAKE_LIMITED_MAX_US; without one, twice the VM's last such wait (the first: twice the floor).
static int64_t vm_wake_limited_wait_us(vm_wake_hold_t *hold, long retry_after_s) {
    if (retry_after_s >= 0) {
        int64_t us = (int64_t)retry_after_s * 1000000LL;
        if (us < VM_WAKE_INTERVAL_US) return VM_WAKE_INTERVAL_US;
        return us > VM_WAKE_LIMITED_MAX_US ? VM_WAKE_LIMITED_MAX_US : us;
    }
    int64_t last = hold->backoff_us ? hold->backoff_us : VM_WAKE_INTERVAL_US;
    hold->backoff_us = last * 2 > VM_WAKE_LIMITED_MAX_US ? VM_WAKE_LIMITED_MAX_US : last * 2;
    return hold->backoff_us;
}

// Holds the operation gate for the whole wake, as the credential refresh does,
// and skips it when another operation has it: the token, the VM and the API
// base the wake goes to are then one setup's, never a setup's being replaced.
// The VM is the session's under the gate, its hold checked again there: the
// session may have moved since on_vm_unreachable() looked.
static void vm_wake_task(void *arg) {
    (void)arg;
    bool have_operation_gate = false;
    if (s_operation_gate) have_operation_gate = operation_gate_take(0, "VM wake");
    if (!s_operation_gate || have_operation_gate) {
        char vm_id[128];
        char *access = noise_ctrl_is_running() && noise_ctrl_copy_vm_id(vm_id, sizeof(vm_id))
                       ? load_token("access_token") : NULL;
        vm_wake_hold_t *hold = access && atomic_load(&s_setup_gen) == s_vm_wake_for_setup
                               ? vm_wake_hold(vm_wake_hash(vm_id), esp_timer_get_time()) : NULL;
        if (hold && esp_timer_get_time() < hold->due_us) hold = NULL;   // that VM is held off still
        if (hold) {
            ESP_LOGI(TAG, "VM %s unreachable; asking the API to wake it", vm_id);
            long retry_after_s = -1;
            int rc = vm_api_wake_vm(access, vm_id, &retry_after_s);
            if (rc == VM_API_ERR_AUTH && have_operation_gate) {
                vm_api_budget_begin(VM_WAKE_BUDGET_MS);
                rc = vm_wake_refused_with_gate_held(&access, vm_id, &retry_after_s);
                vm_api_budget_end();
            }
            // Another pairing's by now: its answer holds nothing off for it.
            if (atomic_load(&s_setup_gen) != s_vm_wake_for_setup) hold = NULL;
            if (hold) hold->due_us = 0;   // this answer decides the VM's next hold
            // None of these is a refused token (only fetch_vms says that): leave the pairing be.
            if (hold && rc == VM_API_ERR_LIMITED) {
                int64_t wait_us = vm_wake_limited_wait_us(hold, retry_after_s);
                hold->due_us = esp_timer_get_time() + jittered_us(wait_us);
                ESP_LOGW(TAG, "the API limited VM wakes; the next in %lld s or later", (long long)(wait_us / 1000000));
            } else if (hold && (rc == 0 || rc == VM_API_ERR_AUTH || rc == VM_API_ERR_NOT_FOUND)) {
                hold->backoff_us = 0;   // an answer that isn't a limit
            }
            if (hold && (rc == VM_API_ERR_AUTH || rc == VM_API_ERR_NOT_FOUND)) {
                hold->due_us = esp_timer_get_time() + jittered_us(VM_WAKE_REFUSED_INTERVAL_US);
                bool *logged = rc == VM_API_ERR_AUTH ? &hold->refusal_logged : &hold->missing_logged;
                if (!*logged) {
                    *logged = true;
                    ESP_LOGW(TAG, "the API %s; opening the Muse app wakes it",
                             rc == VM_API_ERR_AUTH ? "refused to wake the VM" : "has no wake for the VM (HTTP 404)");
                }
            }
        }
        free(access);
        if (have_operation_gate) operation_gate_give();
    }
    atomic_store(&s_vm_wake_pending, false);
    stack_monitor_record(NULL);
    helper_task_delete(NULL);
}

// On the session task (noise_ctrl_set_vm_unreachable_cb()): never blocks.
static void on_vm_unreachable(void) {
    bool idle = false;
    if (!atomic_compare_exchange_strong(&s_vm_wake_pending, &idle, true)) return;
    unsigned setup = atomic_load(&s_setup_gen);
    if (setup != s_vm_wake_for_setup) {   // another pairing: none of this was its
        s_vm_wake_for_setup = setup;
        s_vm_wake_due_us = 0;
        memset(s_vm_wake_holds, 0, sizeof(s_vm_wake_holds));
    }
    int64_t now = esp_timer_get_time();
    vm_wake_hold_t *hold = now < s_vm_wake_due_us ? NULL : vm_wake_hold(atomic_load(&s_vm_wake_vm), now);
    if (!hold || now < hold->due_us) {
        atomic_store(&s_vm_wake_pending, false);
        return;
    }
    s_vm_wake_due_us = now + jittered_us(VM_WAKE_INTERVAL_US);
    // Its stack in PSRAM on boards short of internal RAM, like the VM list's
    // (helper_task.h).
    if (helper_task_create(vm_wake_task, "vm_wake", 8192, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to start the VM wake task");
        atomic_store(&s_vm_wake_pending, false);
    }
}

// ---- BLE callbacks ---------------------------------------------------------

static void ble_ota_status(const ota_event_t *ev, void *user);

// A setup-time update's copy of the saved networks from before the setup
// saved its own: ble_ota_status() keeps that network if the update installs
// (the new image joins it) and puts the copy back otherwise. Owned with the
// operation gate.
static wifi_known_list_t *s_ota_wifi_before;

// Caller owns the operation gate. False leaves it with the caller; true
// consumes it, either releasing on refusal or transferring to ble_ota_status.
// The transfer happens BEFORE ota_start, whose terminal callback may be inline.
// wifi_before (NULL: none): the saved networks before a setup saved the one it
// joined, put back if no update starts, else handed to ble_ota_status with
// the gate (s_ota_wifi_before).
static bool start_wifi_join_ota_if_requested(const char *url, bool force,
                                             uint32_t session_generation,
                                             wifi_known_list_t **wifi_before) {
    // A client-supplied update must not interrupt setup when OTA is disabled,
    // nor on a Muse Gadget, which updates over Bluetooth (ota.h).
    if (!url || !*url) return false;
    if (ota_wifi_refused()) {
        ota_log_refusal("Link setup's ota_url", url, NULL);
        return false;
    }
    if (!ota_is_enabled()) return false;
    if (!session_generation
        || !link_pairing_provisioning_session_valid(session_generation)) {
        if (wifi_before) put_back_setup_wifi(wifi_before);
        operation_gate_give();
        return true;
    }
    if (!wifi_mgr_is_connected()) {
        ble_server_send_pairing_status("ota_wifi_required", session_generation);
        if (wifi_before) put_back_setup_wifi(wifi_before);
        operation_gate_give();
        return true;
    }

    ESP_LOGI(TAG, "BLE WiFi-join OTA requested (force=%d)", force);
    ble_server_send_pairing_status("ota_starting", session_generation);
    setup_window_lock_take();
    bool current = link_pairing_provisioning_session_valid(session_generation);
    if (current) ui_set_status("ota_starting");
    setup_window_lock_give();
    if (!current) {
        if (wifi_before) put_back_setup_wifi(wifi_before);
        operation_gate_give();
        return true;
    }
    if (wifi_before) {
        s_ota_wifi_before = *wifi_before;
        *wifi_before = NULL;
    }
    // Keep setup, unpair/reset and rollback out for the entire asynchronous
    // install. A disconnect may suppress replies, but cannot free this gate.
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

// The VM the phone was connected to during setup (provision_v2's
// preferred_vm_id; "" for none): an unbound device connects to it while
// fetch_vms lists it (vm_select_unbound()). Saved, or the last setup's
// erased, beside the endpoints and under the same rule.
static bool save_setup_vm(const char *preferred_vm_id) {
    return preferred_vm_id && *preferred_vm_id
        ? config_set_str("setup_vm", preferred_vm_id) : config_erase_key("setup_vm");
}
// Whether the bootloader could still roll the running image back: a Wi-Fi
// OTA's image awaiting its health check (s_ota_pending_verify), or one otadata
// still holds PENDING_VERIFY that flag leaves alone (a Bluetooth update SMP
// hasn't confirmed). Both otadata copies come from one plain read each, and
// any read that fails is an error: "can't tell" never passes for "no".
static esp_err_t running_image_rollback_pending(bool *pending) {
    *pending = atomic_load(&s_ota_pending_verify);
    if (*pending) return ESP_OK;
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) return ESP_ERR_NOT_FOUND;
    if (running->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MIN
        || running->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MAX) {
        return ESP_OK;   // a factory or test app: no OTA state, nothing to roll back to
    }
    const esp_partition_t *otadata =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL);
    uint8_t slots = esp_ota_get_app_partition_count();
    if (!otadata || slots == 0) return ESP_ERR_NOT_FOUND;
    esp_ota_select_entry_t entry[2];
    for (int i = 0; i < 2; i++) {
        esp_err_t err = esp_partition_read(otadata, (size_t)i * otadata->erase_size, &entry[i], sizeof(entry[i]));
        if (err != ESP_OK) return err;
    }
    int slot = running->subtype - ESP_PARTITION_SUBTYPE_APP_OTA_MIN;
    for (int i = 0; i < 2; i++) {
        // An entry for this slot (blank otadata, as flashing leaves it, has none).
        if (bootloader_common_ota_select_valid(&entry[i]) && (int)((entry[i].ota_seq - 1) % slots) == slot
            && entry[i].ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            *pending = true;
        }
    }
    return ESP_OK;
}

#if CONFIG_HOMEHUB_DAILY_WAKE
// daily_wake.h: the daily wake never deep-sleeps while the bootloader could
// still roll the running image back, nor when that can't be told.
esp_err_t app_image_rollback_pending(bool *pending) {
    return running_image_rollback_pending(pending);
}
#endif

// Commits the running image before a BLE setup stores credentials on it, if
// the bootloader could still roll it back, and refuses the setup when that
// can't be told or the commit doesn't hold. Booted and through a confirmed
// pairing session, it has shown the path an unpaired device recovers by.
// Rolling back after the credentials were written would hand them to the
// previous image, which may predate device keys and would promote them to a
// finished keyless setup.
static bool commit_pending_image_on_this_stack(const char *reason) {
    bool pending = false;
    esp_err_t err = running_image_rollback_pending(&pending);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "could not tell whether the running image can roll back (%s): %s",
                 reason, esp_err_to_name(err));
        return false;
    }
    if (!pending) return true;
    if (esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) {
        ESP_LOGE(TAG, "could not mark the OTA image valid (%s)", reason);
        return false;
    }
    atomic_store(&s_ota_pending_verify, false);
    // Read back: the running image itself, not only otadata's active entry.
    err = running_image_rollback_pending(&pending);
    if (err != ESP_OK || pending) {
        ESP_LOGE(TAG, "the OTA image still reads as able to roll back (%s)", reason);
        return false;
    }
    ESP_LOGI(TAG, "OTA image validated (%s)", reason);
    return true;
}

#if !HELPER_TASK_STACK_IN_PSRAM
static bool commit_pending_image(const char *reason) {
    return commit_pending_image_on_this_stack(reason);
}
#else
// provision_task runs on a PSRAM stack here (helper_task.h), and marking the
// image valid maps otadata, which freezes the cache: a PSRAM stack asserts
// (tests/test_muse_stack.py). So the commit runs on a short-lived task with an
// internal stack, and setup waits for it, still holding the operation gate.
typedef struct {
    const char *reason;
    bool ok;
    SemaphoreHandle_t done;
} commit_image_job_t;

static void commit_image_task(void *arg) {
    commit_image_job_t *job = arg;
    job->ok = commit_pending_image_on_this_stack(job->reason);
    xSemaphoreGive(job->done);   // job lives on the caller's stack: not touched after this
    vTaskDelete(NULL);
}

static bool commit_pending_image(const char *reason) {
    commit_image_job_t job = { .reason = reason, .ok = false, .done = xSemaphoreCreateBinary() };
    if (!job.done) return false;
    if (xTaskCreate(commit_image_task, "img_commit", 4096, &job, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "could not start the image commit (%s)", reason);
        vSemaphoreDelete(job.done);
        return false;
    }
    xSemaphoreTake(job.done, portMAX_DELAY);
    vSemaphoreDelete(job.done);
    return job.ok;
}
#endif

// provision_v2 always replaces the binding. A device key binds this device to
// one VM; setup without one leaves no binding behind from an earlier pairing.
static bool store_device_key_binding(const device_key_binding_t *device_key) {
    if (!device_key) {
        if (!config_clear_device_key()) {
            ESP_LOGE(TAG, "earlier device key could not be cleared");
            return false;
        }
        return true;
    }
    if (!config_set_device_key(device_key)) {
        ESP_LOGE(TAG, "device key could not be stored");
        return false;
    }
    char hint[DEVICE_KEY_ID_HINT_LEN + 1];
    device_key_id_hint(device_key->key_id, hint);
    ESP_LOGI(TAG, "device key stored (key_id_hint=%s), bound to %s VM %s", hint,
             device_key->vm_kind_name, device_key->vm_id);
    return true;
}

#if CONFIG_MUSE_GADGET_BLE_AUDIO
// A gadget setup's owner change, committed: what the last owner's settings wrote back since its wipe goes before
// auth_ok (owner_data_sweep_before_answer()). Not all erased: no auth_ok. The setup fails as a commit whose cleanup
// didn't finish does (commit_setup()), unpaired, since the restart would sweep again and take what the new owner's
// phone wrote after its answer. False: it failed (setup_fail_for_session() ran).
static bool sweep_before_answer(uint32_t session_generation) {
    if (!owner_data_restart_owed() || owner_data_sweep_before_answer()) return true;
    ESP_LOGE(TAG, "set up, but what the last owner's settings wrote back wasn't all erased: unpairing");
    s_owner_change_unfinished = true;
    setup_fail_for_session("storage", "error_storage", "", session_generation);
    return false;
}

// Token-only provisioning on a gadget (no ssid): the token pair, the proof
// key and both setup markers in one commit under this provisioning session,
// auth_ok only once that commit holds, and no Wi-Fi, VM or wifi_* status.
// True: it committed and owes a restart (owner_data_restart_owed()): the
// gadget restarts, the operation gate kept until then.
static bool provision_token_only_with_gate_held(const char *access_token,
                                                const char *refresh_token,
                                                const char *username,
                                                const char *api_url,
                                                const char *api_url_v2,
                                                const char *noise_host,
                                                const device_key_binding_t *device_key,
                                                const char *preferred_vm_id,
                                                uint32_t session_generation) {
    setup_stage_set("auth");
    if (link_pairing_wifi_mode() != LINK_WIFI_NONE) {
        // Kept for a device that joins Wi-Fi later, as the Wi-Fi path does,
        // which also drops the VM device.set_vm picked: this setup's VM wins.
        if (!save_setup_endpoints(api_url, api_url_v2, noise_host)
            || !config_erase_key("vm_url") || !save_setup_vm(preferred_vm_id)) {
            setup_fail_for_session("storage", "error_storage", "", session_generation);
            return false;
        }
        auth_lock_take();
        store_pairing_username_unlocked(username);
        auth_lock_give();
    }
    if (!require_provisioning_pairing_session(session_generation)) return false;
    // As on the Wi-Fi path: the image committed and the binding replaced
    // before this setup's tokens are stored. Setting a set-up gadget up again,
    // the binding is inside the journal, so a failure puts the old one back.
    if (!commit_pending_image("BLE setup") || !store_device_key_binding(device_key)) {
        setup_fail_for_session("auth", "error_storage", "", session_generation);
        return false;
    }
    bool again = config_reprovision_open();
    bool ok = gadget_commit_prepare(true, access_token, refresh_token)
              && link_pairing_commit_provisioning(session_generation, commit_setup);
    bool attempted = s_gadget_commit.attempted || !s_gadget_commit.have_key;
    gadget_commit_clear();
    if (!ok) {
        // A commit that ran (or a key that couldn't be derived) is a storage
        // failure; a session that went away first is a pairing one.
        setup_fail_for_session(attempted ? "storage" : "pairing",
                               attempted ? "error_storage" : "auth_failed", "",
                               session_generation);
        return false;
    }
    s_consumed_session = session_generation;
    auth_lock_take();
    note_access_token_fresh();
    auth_lock_give();
    ESP_LOGI(TAG, "token-only setup %s (access %u B, refresh %u B); Wi-Fi skipped",
             again ? "replaced the old one" : "stored",
             (unsigned)strlen(access_token), (unsigned)strlen(refresh_token));
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
    // A session on the old setup's VM and token ends, and nothing of it is
    // kept to resume: Muse's session keeper, or Link's heartbeat, connects
    // with the new pair.
    forget_vm_session();
#endif
    mg_glue_setup_changed();   // also drops a token proof made with the old key: none writes after the sweep
    // An owner change's sweep of what was written back goes now, not at the restart: what the new owner's phone
    // writes once it has auth_ok stays (owner_data_sweep_before_answer()). Before anything shows the setup done.
    if (!sweep_before_answer(session_generation)) return false;
    setup_stage_set("done");
    ui_set_status("auth_ok");
    led_status_set_state(LED_STATE_AUTH_OK);
    session_tokens_release();  // the old setup's device session has ended
    ble_server_send_pairing_status("auth_ok", session_generation);
    // Link setup advertising stops; musegadgets advertising goes on.
    stop_setup_ble("token-only provision");
    // An owner change (owner_data_restart_owed()) restarts once auth_ok is out, before the new owner uses the gadget:
    // nothing the last owner's settings left in RAM stays. The operation gate stays held until then.
    if (!owner_data_restart_owed()) return false;
    vTaskDelay(pdMS_TO_TICKS(2000));   // let auth_ok reach the phone, as a paired Muse board's restart does
    restart_after_setup_reset();
    return true;
}
#endif

static void on_provision(const char *ssid, const char *password,
                         wifi_known_auth_t auth,
                         const char *access_token,
                         const char *refresh_token,
                         const char *username,
                         const char *ota_url,
                         bool ota_force,
                         const char *api_url,
                         const char *api_url_v2,
                         const char *noise_host,
                         const network_proxy_config_t *proxy,
                         const device_key_binding_t *device_key,
                         const char *preferred_vm_id,
                         uint32_t session_generation) {
    if (session_generation == 0) return;
    // The saved networks before this setup saved its own, until it commits.
    wifi_known_list_t *wifi_before = NULL;
    // Left the network it was on to join one for this setup, which hasn't
    // committed (a join leaves it first, whether or not the join holds).
    bool joined = false;
    // Checked the VM over its network before the commit (below): its trial
    // ends there; else it runs on after the commit (wifi_trial_tick()).
    bool vm_checked = false;
#if SETUP_STOPS_BLE
    bool vm_held = false;   // this setup's VM session waits for BLE to stop (noise_ctrl_hold_start()) until handed on
#endif
    bool on_trial = false;
    // A trial running from an earlier setup, by its network's name: a setup
    // that fails gives it back.
    char prior_trial[WIFI_KNOWN_SSID_MAX + 1] = "";
    if (!provision_gate_take()) {
        ble_server_send_pairing_status("error_operation_in_progress", session_generation);
        return;
    }
    s_setup_wifi_out = s_setup_wifi_owed_now = false;   // none of this setup's yet
    // A queued callback may be stale before it ever owned the operation gate.
    // It has no partial state to roll back and must not erase a later setup.
    if (!link_pairing_provisioning_session_valid(session_generation)) goto done;

    // A setup marker that can't be read (config_setup_t): no setup, first or again, lands on what may be an owner's.
    config_setup_t setup = config_setup_state();
    if (setup == CONFIG_SETUP_UNKNOWN) {
        ESP_LOGW(TAG, "provision refused: the setup marker can't be read");
        ble_server_send_pairing_status("error_storage", session_generation);
        ble_server_disconnect_pairing_session(session_generation);
        goto done;
    }

    // Refused before anything is touched: this build cannot check a VM's
    // attestation (no verifier, or msg2 cannot fit), so the binding could
    // never connect.
    if (device_key && device_key->vm_kind == DEVICE_VM_KIND_ATTESTED
        && !noise_ctrl_attestation_supported()) {
        ESP_LOGW(TAG, "refusing a device key for a %s VM: this build cannot check its attestation",
                 device_key->vm_kind_name);
        ble_server_send_pairing_status("error_attestation_unsupported", session_generation);
        goto done;
    }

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
#endif
    // Past every refusal, before anything is written, a retry after a failed
    // Wi-Fi join starts with the whole provisioning window from now, not the
    // failure's, nearly spent (the idle limit armed then would end it
    // mid-join). Only that retry: a first request got its window as it was
    // queued, and another request on a session that already set up (a
    // persistent Link's) keeps what's left of it. A retry refused above renews
    // nothing, so that limit still ends the session; one whose session is
    // already gone leaves here, with nothing to put back.
    setup_window_lock_take();
    bool retry = session_generation == s_retry_session;
    if (retry) s_retry_session = 0;
    setup_window_lock_give();
    if (retry && !link_pairing_extend_provisioning_deadline(session_generation)) goto done;
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // The old setup is kept aside until the commit, so a failure, an
    // abandoned session or a power loss before it leaves the device set up
    // as it was (config_store.h, re-provisioning journal).
    bool reprovisioning = setup == CONFIG_SETUP_DONE;   // the reading above, under the gate: never read twice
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
    (void)auth;
    (void)ota_url;
    (void)ota_force;
    if (provision_token_only_with_gate_held(access_token, refresh_token, username,
                                            api_url, api_url_v2, noise_host, device_key,
                                            preferred_vm_id, session_generation)) {
        return;   // the gate stays held until the restart
    }
#else
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // ble_server.c passes no ssid only for a gadget's token-only request.
    if (!*ssid && link_pairing_wifi_mode() != LINK_WIFI_REQUIRED) {
        if (provision_token_only_with_gate_held(access_token, refresh_token, username,
                                                api_url, api_url_v2, noise_host, device_key,
                                                preferred_vm_id, session_generation)) {
            return;   // the gate stays held until the restart
        }
        goto done;
    }
#endif

    setup_stage_set("wifi");
    ble_server_send_pairing_status("wifi_connecting", session_generation);
    if (!require_provisioning_pairing_session(session_generation)) goto done;
    ui_set_status("wifi_connecting");
    led_status_set_state(LED_STATE_WIFI_CONNECTING);
    // A revert a cut-short re-setup owes comes first, before the saved
    // networks say anything of this one or of a trial: what it puts back is
    // what this setup starts from. One that can't be done is given up (its
    // trial ends), so it never fails every setup after it.
    if ((wifi_known_trial_revert_owed() || s_trial_revert_due) && !wifi_known_trial_revert()) {
        ESP_LOGW(TAG, "couldn't put back the Wi-Fi networks a cut-short re-setup owes: giving that up");
        (void)wifi_known_trial_end();
    }
    s_trial_revert_due = false;
    // The network's kind: the app's word for it when it sends one, else the
    // device's own scan with no password (the Muse apps send none for an open
    // network they listed), secured with one. A password that doesn't fit the
    // kind, a kind this firmware can't join, or no password for a network the
    // scan doesn't show open (a join without one takes an open access point
    // named like a secured network too): not joined, and the phone hears why.
    // A network saved as secured, or OWE, stays so: one sent with no password
    // and no kind is refused (OWE: joined as OWE, unless an access point by its
    // name asks for a password, as for any network), not joined as whatever
    // open access point has its name; with a password, one saved as WPA3, or whose
    // access points the scan list shows all speak WPA3 alone, is WPA3 (the app
    // names the kind to change it). Saved networks that can't be read can't
    // say: nothing is joined.
    bool saved_there = false;
    wifi_known_auth_t saved = WIFI_KNOWN_AUTH_UNKNOWN;
    if (!wifi_known_lookup(ssid, &saved_there, &saved)) {
        ESP_LOGW(TAG, "the saved Wi-Fi networks can't be read: not joining another");
        setup_fail_for_session("storage", "error_storage", "", session_generation);
        goto done;
    }
    wifi_known_auth_t kind = auth != WIFI_KNOWN_AUTH_UNKNOWN ? auth
                             : *password ? (saved == WIFI_KNOWN_AUTH_SAE || wifi_mgr_heard_network_auth(ssid, true) == WIFI_KNOWN_AUTH_SAE
                                                ? WIFI_KNOWN_AUTH_SAE : WIFI_KNOWN_AUTH_PSK)
                             : saved == WIFI_KNOWN_AUTH_PSK || saved == WIFI_KNOWN_AUTH_SAE ? saved
                             : owe_kept(saved, wifi_mgr_network_auth(ssid));
    if (!wifi_known_auth_fits(kind, password) || !wifi_mgr_joins(kind)) {
        ESP_LOGW(TAG, "%s: not joining it", kind == WIFI_KNOWN_AUTH_UNKNOWN ? "no network by that name heard"
                                            : !wifi_mgr_joins(kind) ? "this build can't join that kind of network"
                                            : "the network and its password don't go together");
        setup_fail_for_session("wifi", "wifi_failed",
                               kind == WIFI_KNOWN_AUTH_UNKNOWN ? "not_found" : "unsupported_security",
                               session_generation);
        goto done;
    }
    joined = true;
    if (!wifi_mgr_connect(ssid, password, kind, WIFI_CONNECT_TIMEOUT_MS)) {
        setup_fail_for_session("wifi", "wifi_failed", wifi_mgr_last_join_failure(), session_generation);
        goto done;
    }
    kind = joined_kind(ssid, kind);
    if (!require_provisioning_pairing_session(session_generation)) goto done;
    // The proxy this setup sent, in use from here (wifi_mgr_connect put the
    // saved network's in use). A network that doesn't reach Muse (a captive
    // portal's) fails the VM check below where the board has one, and isn't
    // kept (done:); where it has none, it goes on trial.
    if (proxy) network_proxy_set_active(proxy);

    ble_server_send_pairing_status("wifi_connected", session_generation);
    if (!require_provisioning_pairing_session(session_generation)) goto done;
    ui_set_wifi(ssid);
    ui_set_status("wifi_connected");
    led_status_set_state(LED_STATE_WIFI_CONNECTED);
    // The network joins the saved ones, first; a setup that doesn't commit
    // puts them back as they were (done:).
    if (!wifi_known_trial_ssid(prior_trial, sizeof(prior_trial))) prior_trial[0] = '\0';
    if (!save_setup_wifi(ssid, password, kind, proxy, &wifi_before, &on_trial)) {
        setup_fail_for_session("storage", "error_storage", "", session_generation);
        goto done;
    }

    // A setup-time OTA round stops here, with only Wi-Fi saved. The phone
    // pairs again on the new image, so nothing from this round (tokens, a
    // device key, a cleared binding) may outlive it: tokens left without the
    // setup_complete marker would be promoted to a finished keyless setup and
    // close BLE pairing before that keyed round could run.
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // An update would restart the device with its journal open, undoing the
    // new setup: setting a set-up gadget up again ignores ota_url.
    if (!reprovisioning && start_wifi_join_ota_if_requested(ota_url, ota_force, session_generation, &wifi_before)) {
        give_back_trial(prior_trial);   // the update's outcome keeps or puts back the network, as before
        return;  // the update consumed the operation gate; do not give it twice
    }
#else
    if (start_wifi_join_ota_if_requested(ota_url, ota_force, session_generation, &wifi_before)) {
        give_back_trial(prior_trial);   // the update's outcome keeps or puts back the network, as before
        return;  // the update consumed the operation gate; do not give it twice
    }
#endif

    config_erase_key("vm_url");

    if (!require_provisioning_pairing_session(session_generation)) goto done;
    setup_stage_set("auth");
    atomic_store(&s_setup_credentials_on_trial, true);   // until done: below, or the restart
    if (!commit_pending_image("BLE setup")) {
        setup_fail_for_session("auth", "error_storage", "", session_generation);
        goto done;
    }
#if !CONFIG_MUSE_GADGET_BLE_AUDIO
    // The last owner's unpair a boot left for later (it couldn't keep the update this commit just kept): it goes now,
    // as that boot would have done it, before this setup stores anything, so no cut, failed check or refused token from
    // here leaves this setup's pair beside the last owner's data. The setting-up phone keeps its bond; the late part
    // (the passcode, the face) and the restart come at the setup's end, its commit or its failure.
    if (s_owner_unpair_deferred) {
        // Their data's wipe recorded first, beside their pairing. Not recorded: nothing is erased, and their setup
        // stays whole for the next boot's unpair (setup_fail_for_session()), their networks put back (done:).
        if (!owner_data_forget_making_room("a setup after a deferred unpair", false, false)) {
            ESP_LOGE(TAG, "a setup after a deferred unpair: the owner data wipe wasn't recorded");
            setup_fail_for_session("storage", "error_storage", "", session_generation);
            goto done;
        }
        // Unpaired from here (the rest of a failed erase too): their networks are gone for good, so a failure puts
        // none of them back (done:) and ends as an unpair does (setup_fail_for_session()); this setup's stays until
        // then.
        s_owner_unpair_deferred = false;
        s_setup_unpaired_owner = true;
        s_setup_wifi_out = false;   // not on trial: the trial goes with their networks
        wifi_known_drop(wifi_before);
        wifi_before = NULL;
        if (!setup_unpair_keeping_network(ssid)) {
            ESP_LOGE(TAG, "a setup after a deferred unpair: the last owner's setup and networks weren't all erased");
            setup_fail_for_session("storage", "error_storage", "", session_generation);
            goto done;
        }
        if (!forget_owner_live(true)) {
            ESP_LOGE(TAG, "the last owner's bonded phones or saved connectivity history weren't erased");
        }
    }
    // What this setup stores from here is staged until its commit: boot drops it, never taking saved tokens and
    // Wi-Fi without the marker for a pair from older firmware (setup_boot.h). What was set by hand on the unset gadget
    // stays until the commit (commit_setup), so a setup that fails its VM check, or any step, keeps it.
    if (!config_mark_setup_staged()) {
        setup_fail_for_session("storage", "error_storage", "", session_generation);
        goto done;
    }
#endif
    // Before the token pair: once Wi-Fi and tokens are in NVS, a reboot
    // promotes them to a finished setup (the legacy-pair path in app_run), so
    // the binding must already be there. That also puts it ahead of the VM
    // step, which reconnects from NVS and selects the bound VM.
    if (!store_device_key_binding(device_key)) {
        setup_fail_for_session("auth", "error_storage", "", session_generation);
        goto done;
    }
    if (!accept_pairing_credentials(access_token, refresh_token, username)) {
        setup_fail_for_session("auth", "auth_failed", "", session_generation);
        goto done;
    }
    // Endpoints only with this setup's stored credentials (see
    // save_setup_endpoints); the binding and tokens are already in NVS.
    // The VM setup named goes with them, before the VM step uses it.
    if (!save_setup_endpoints(api_url, api_url_v2, noise_host)
        || !save_setup_vm(preferred_vm_id)) {
        setup_fail_for_session("storage", "error_storage", "", session_generation);
        goto done;
    }

    if (!require_provisioning_pairing_session(session_generation)) goto done;
#if !PAIR_THEN_RESTART
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // A gadget set up again (its journal open): until the commit every reader
    // takes the committed setup, its device key binding included
    // (config_store.h), so no session could try the new one here. It commits
    // unchecked, and its sessions start over on it once it has (below).
    bool check_vm = !reprovisioning;
#else
    bool check_vm = true;
#endif
    if (check_vm) {
        setup_stage_set("vm");
#if CONFIG_HOMEHUB_ERROR_REPORT
        // A crash report from before this setup is nobody's to send: the check opens the new owner's session, which
        // would send it once registered. Every build that checks (a re-setup never does: check_vm).
        error_report_discard();
#endif
        // The new tokens are for the id this setup offered: register with it.
        // Until the commit it isn't the id in use; done: puts that back if the
        // setup fails.
        noise_ctrl_set_node_id(identity_setup_node_id());
#if SETUP_STOPS_BLE
        // The session this check starts waits for BLE to stop (shutdown_ble_task): the two don't fit in internal RAM
        // at once. The check itself (the VM list) runs now, while the phone can still hear how it went.
        if (s_ble_started) {
            noise_ctrl_hold_start();
            vm_held = true;
        }
#endif
        int64_t asked_at = esp_timer_get_time();
        if (!connect_preferred_vm_with_gate_held(session_generation)) {
            // Muse asked over this network and not heard at all (a captive
            // portal's): the network's failure, which the phone can answer
            // with another network (wifi_failed keeps the session). One that
            // answered and refused, or a check that failed before asking (a
            // binding it couldn't use), is the setup's own.
            if (vm_api_last_request_us() >= asked_at && vm_api_last_answer_us() < asked_at) {
                setup_fail_for_session("wifi", "wifi_failed", "muse_unreachable", session_generation);
            } else {
                setup_fail_for_session("vm", "auth_failed", "", session_generation);
            }
            goto done;
        }
        vm_checked = true;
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
                               attempted ? "error_storage" : "auth_failed", "",
                               session_generation);
        goto done;
    }
    commit_setup_wifi(&wifi_before, vm_checked);
    joined = false;
    s_consumed_session = session_generation;
    // Sessions that ran on the old setup (its tokens, its device key binding)
    // end, and each starts again on the committed one; on a build that
    // restarts next too, so none runs for the old setup until then.
    if (reprovisioning) forget_vm_session();
    mg_glue_setup_changed();   // the old key's token proof goes before the sweep: none writes after it
    if (!sweep_before_answer(session_generation)) goto done;   // as token-only provisioning does, before "done"
    setup_stage_set("done");
    atomic_store(&s_setup_credentials_on_trial, false);   // committed: the pairing's now
    ui_set_status("auth_ok");
    led_status_set_state(LED_STATE_AUTH_OK);
    session_tokens_release();  // the old setup's device session has ended
    ble_server_send_pairing_status("auth_ok", session_generation);
    stop_setup_ble("provision");
    (void)complete_setup_and_stop_ble;   // the flow without gadget support
#if !PAIR_THEN_RESTART
    // An owner change restarts once auth_ok is out, as token-only provisioning does (owner_data_restart_owed()); the
    // operation gate stays held until then.
    if (owner_data_restart_owed()) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        restart_after_setup_reset();
        return;
    }
#endif
#else
    // auth_ok goes out only once the commit holds (complete_setup_and_stop_ble), as on a gadget: a commit that
    // fails reports the failure, never success first.
    bool completed = complete_setup_and_stop_ble("provision", session_generation);
    if (!completed) {
        setup_fail_for_session("storage", "error_storage", "", session_generation);
        goto done;
    }
#if SETUP_STOPS_BLE
    vm_held = false;   // stop_setup_ble() lets the session go once BLE is down
#endif
    commit_setup_wifi(&wifi_before, vm_checked);
    joined = false;
    setup_stage_set("done");
    atomic_store(&s_setup_credentials_on_trial, false);   // committed: the pairing's now
    ui_set_status("auth_ok");
    led_status_set_state(LED_STATE_AUTH_OK);
#if !PAIR_THEN_RESTART
    // An owner change (a setup that finished the last owner's unpair) restarts once auth_ok is out, before the new
    // owner uses the gadget, as a gadget's setup again does; the operation gate stays held until then.
    if (owner_data_restart_owed()) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        restart_after_setup_reset();
        return;
    }
#endif
#endif
#if PAIR_THEN_RESTART
    ESP_LOGI(TAG, "paired; restarting to connect without BLE");
    vTaskDelay(pdMS_TO_TICKS(2000));  // let auth_ok reach the phone
    restart_after_setup_reset();   // an owner change's too: its last sweep with it
    // The gate stays held until the restart, as after a setup reset: a reset
    // started in the restart's wait would be cut short by it.
    return;
#endif
#endif  // !CONFIG_MUSE_GADGET_BLE_STANDALONE

done:
#if SETUP_STOPS_BLE
    if (vm_held) noise_ctrl_release_start();   // a failed setup's session (if any) needn't wait
#endif
    atomic_store(&s_setup_credentials_on_trial, false);   // committed, or its failure cleaned up
    // A setup that saved its network and then didn't commit (a committed one
    // has no copy left): the saved networks go back to what they were, and so
    // does the trial: the one running before, or none.
    if (wifi_before && put_back_setup_wifi(&wifi_before) && on_trial) {
        give_back_trial(prior_trial);
        // Put back: the revert the failure owed is done (one owed before the
        // setup stays). Not put back, it stays owed.
        if (s_setup_wifi_owed_now && !s_setup_wifi_owed_before) (void)wifi_known_trial_owe_clear();
    }
    s_setup_wifi_out = s_setup_wifi_owed_now = false;
    // A set-up gadget whose setup again failed once it tried a network (its
    // old setup restored) leaves that one: Muse's keeper (Link's heartbeat
    // without the UI) joins the saved ones again, with their own proxies, as
    // wifi_mgr no longer reconnects. (A device not set up was disconnected by
    // the failure's wipe.)
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
    if (joined && config_setup_complete()) {
        wifi_mgr_disconnect();
        atomic_store(&s_link_wifi_left, true);
    }
#endif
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
        cJSON_AddBoolToObject(e, "secure", wifi_mgr_authmode_asks_password(scan[i].auth_mode));
        cJSON_AddItemToArray(arr, e);
    }
    cJSON_AddItemToObject(root, "networks", arr);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return false;

    bool sent = ble_server_send_encrypted_json(json, session_generation);
    cJSON_free(json);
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
    // A listed VM this device can't name or has no token for (vm_connect.h) is refused as one not listed, before
    // anything changes: the session on the VM in use stays, and no choice it could never connect to is kept.
    char target_id[128];
    const char *target_token = NULL;
    if (!target || !vm_connect_params(target, target_id, sizeof(target_id), &target_token)) {
        ESP_LOGE(TAG, "VM not found or not usable: %s", url);
        vm_list_free(vms, count);
        ble_server_send_status("vm_failed");
        ui_set_status("vm_failed");
        led_status_set_state(LED_STATE_ERROR);
        goto done;
    }
    config_set_str("vm_url", url);
    // The last VM's session goes with nothing kept to resume after a nap (noise_ctrl_reconnect()): the next
    // session is the one chosen here.
    forget_vm_session();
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
    // Again now the old session is gone: nothing it asked for after the first wipe stays for the next owner, Wi-Fi
    // included. The pairing's erase is verified, so the late part too, bonds and all (no phone to keep).
    owner_data_forget("unpaired", true);
    (void)owner_data_forget_late(true);
}

// erased (optional): the pairing's erase happened, also when a later step failed (false): the caller keeps the gate and
// restarts (writes are held until then), after its answer.
static bool reset_setup_with_gate_held(const char *source,
                                       setup_reset_scope_t scope, bool *erased) {
    if (erased) *erased = false;
    ESP_LOGI(TAG, "%s - reset setup", source);
    // The owner's own reset decides a held setup (config_hold_setup()); a revocation's (its scope) never does.
    if (scope != SETUP_RESET_KEEP_DEVICE_KEY) config_release_setup_hold();
    setup_stage_set("reset");
    // The owner's apps, files, clips, records and networks go on every build, recorded before the pairing's erase: a
    // power cut between the two still wipes them (owner_data.h). Not recorded: no reset.
    if (!owner_data_forget_making_room(source, true, false)) {
        ESP_LOGE(TAG, "%s - the owner data wipe wasn't recorded; reset aborted", source);
        ui_set_status("error_storage");
        led_status_set_state(LED_STATE_ERROR);
        ble_server_send_status("error_storage");
        queue_failed_reset(scope);
        return false;
    }
    if (!setup_wipe_to_clean(scope)) {
        ESP_LOGE(TAG, "%s - setup deletion failed; reset aborted", source);
        ui_set_status("error_storage");
        led_status_set_state(LED_STATE_ERROR);
        ble_server_send_status("error_storage");
        // Its record stored (config_owner_reset_recorded(): boot finishes it), then a later step failed: only a
        // restart reopens the writes it holds, so the caller restarts. A crash report goes now, as below. Anything
        // else: writes stay held and the whole reset is queued again, never a restart that would lose it.
        if (config_owner_reset_recorded()) {
            if (erased) *erased = true;
#if CONFIG_HOMEHUB_ERROR_REPORT
            if (scope != SETUP_RESET_KEEP_DEVICE_KEY) error_report_discard();
#endif
            (void)link_events_forget_owner();   // nor saved again by the restart (forget_owner_live() at boot)
        } else {
            queue_failed_reset(scope);
        }
        return false;
    }
    if (erased) *erased = true;
#if CONFIG_HOMEHUB_ERROR_REPORT
    // Every reset: the device may change hands (a refused token's reset forgets
    // its owner's data too), so a waiting crash report doesn't go to whoever
    // pairs it next, even if the cleanup below fails (forget_owner_live() drops
    // it as well). The wipe has stopped the control task, so nothing is
    // sending it.
    error_report_discard();
#endif
    bool forgot = passcode_forget("setup reset");
    bool links = forget_owner_live(false);
    if (!forgot || !links) {
        ESP_LOGE(TAG, "%s - the last owner's passcode, face or bonded phones weren't erased; reset not complete",
                 source);
        ui_set_status("error_storage");
        led_status_set_state(LED_STATE_ERROR);
        ble_server_send_status("error_storage");
        // The pairing and its networks are gone and writes are held until a restart: the caller restarts all the
        // same (*erased), once its answer is out, so the gadget comes back unpaired and ready to be set up, and the
        // next boot finishes the rest (the late part).
        return false;
    }
    finish_setup_reset_with_gate_held();
    return true;
}

// A boot's unpair, once: the last owner's data and networks recorded before the pairing's erase (config_unpair(): the
// saved Wi-Fi with it, the device key kept), writes held from there to the restart, then their passcode, face and
// bonded phones. False: not recorded, or not all erased (or a write already inside NVS: it's waited for).
static bool forget_owner_unpaired(const char *why) {
    if (!owner_data_forget_making_room(why, true, false)) {
        ESP_LOGE(TAG, "%s: the owner data wipe wasn't recorded", why);
        return false;
    }
    if (!config_unpair_until_restart()) {
        ESP_LOGE(TAG, "%s: setup deletion could not be verified", why);
        return false;
    }
    if (!passcode_forget(why)) ESP_LOGE(TAG, "%s: the last owner's passcode or face wasn't erased", why);
    if (!forget_owner_live(false)) {
        ESP_LOGE(TAG, "%s: the last owner's bonded phones or saved connectivity history weren't erased", why);
    }
    return true;
}

// A boot that finds an owner change a power cut stopped (an unpair cut short, a setup with no saved Wi-Fi or no
// proof key) finishes it as an unpair does (forget_owner_unpaired()), then restarts. Config writes are held from the
// start, as a revoked token's unpair holds them: nothing already running at boot (the SDK-token console's network
// save, say) puts a network back. One that doesn't finish never restarts (a boot whose erase keeps failing would
// loop): writes stay held, no saved network is joined, and the app task finishes it (s_boot_unpair_pending). False:
// not finished yet.
static bool boot_forget_owner(const char *why) {
    config_hold_writes_until_restart();
    bool done = forget_owner_unpaired(why);
    for (int i = 0; !done && config_writers_active() && i < 50; i++) {
        vTaskDelay(pdMS_TO_TICKS(100));
        done = forget_owner_unpaired(why);
    }
    if (!done) {
        atomic_store_explicit(&s_boot_unpair_pending, true, memory_order_release);
        return false;
    }
    restart_after_setup_reset();   // writes held until it, and nothing of the last owner's in RAM for the next
    return true;
}

// A setup boot unpairs (one it can't use as stored, no node id or no proof key: app_run(), run_ble_standalone(); no
// saved Wi-Fi, or an unpair cut short: app_run()), once: every boot unpair goes this way. An update still to be
// verified, a Wi-Fi OTA's or a Bluetooth one's, is kept first (unpaired, it has no session to prove
// itself with, and the unpair's restart would roll it back without its pairing), then the device is unpaired as an
// unpair does it (boot_forget_owner(): its saved Wi-Fi with it).
// UNUSABLE_SETUP_UNPAIRED: done. UNUSABLE_SETUP_DEFERRED: the update couldn't be kept, so the setup stays whole in
// NVS for the next boot and its tokens are withheld until then (config_withhold_credentials()): nothing connects,
// refreshes or registers with them, and the gadget runs unset; a Wi-Fi setup on this boot finishes the unpair first
// (on_provision()), and a gadget's sets the gadget up again over it (its journal). UNUSABLE_SETUP_KEPT: the unpair
// didn't go through (its wipe not recorded, its erase not verified): the setup stays for the next boot to try again
// (boot_forget_owner()).
typedef enum { UNUSABLE_SETUP_UNPAIRED, UNUSABLE_SETUP_DEFERRED, UNUSABLE_SETUP_KEPT } unusable_setup_t;
static unusable_setup_t unusable_setup_at_boot(const char *why) {
    ESP_LOGW(TAG, "%s at boot; unpairing for a fresh setup", why);
    if (!commit_pending_image_on_this_stack(why)) {
        ESP_LOGE(TAG, "%s: the update to verify couldn't be kept; the unpair waits for the next boot, unset until then",
                 why);
        config_withhold_credentials();
#if !CONFIG_MUSE_GADGET_BLE_AUDIO
        s_owner_unpair_deferred = true;
#endif
        return UNUSABLE_SETUP_DEFERRED;
    }
    return boot_forget_owner(why) ? UNUSABLE_SETUP_UNPAIRED : UNUSABLE_SETUP_KEPT;
}

// The setup marker as a boot reads it (config_setup_t). Unknown holds the setup until the restart (config_hold_setup()):
// everything kept, its tokens withheld, no setup and no setup window; the next boot decides.
static config_setup_t boot_setup_reading(void) {
    config_setup_t setup = config_setup_state();
    if (setup == CONFIG_SETUP_UNKNOWN) {
        ESP_LOGW(TAG, "the setup marker can't be read at boot; held for the next boot");
        config_hold_setup();
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        mg_glue_setup_changed();   // the musegadgets service read it before: held, it's set up there too
#endif
    }
    return setup;
}

// A key boot decides on, read once: there (its value in `value`), verifiably absent, or neither (CONFIG_KEY_LOOKUP_ERROR:
// its lookup failed, or it's there and its value doesn't read). Boot never clears a setup on "neither".
static config_key_lookup_t boot_key(const char *key, char *value, size_t cap) {
    value[0] = '\0';
    config_key_lookup_t entry = config_key_lookup(key);
    if (entry == CONFIG_KEY_FOUND && !config_get_str(key, value, cap)) {
        value[0] = '\0';
        return CONFIG_KEY_LOOKUP_ERROR;
    }
    return entry;
}

// An owner change's late part a power cut stopped once the pairing had gone (owner_data_late_owed()): a boot that
// finds the gadget no longer set up finishes it. One still set up (a reset that failed, a new owner's setup) leaves it.
static void boot_finish_late(bool setup_complete) {
    // A marker that can't be read counts as set up: a still-paired owner keeps their lock.
    if (setup_complete || config_setup_complete_or_unreadable() || !owner_data_late_owed()) return;
    ESP_LOGW(TAG, "an owner change's last part was cut short: finishing it");
    // The connectivity history this boot restored first, out of RAM as well as NVS, whatever the sweep below does.
    (void)link_events_forget_owner();
    // What a component wrote back between its forget and the cut goes too, as its restart would have taken it; not
    // all erased, the late part stays owed for the next boot to try both again.
    if (!owner_data_sweep_early()) {
        ESP_LOGE(TAG, "what was written back after the last owner's forget wasn't all erased: the next boot tries again");
        return;
    }
    if (!passcode_forget("an owner change cut short")) {
        ESP_LOGE(TAG, "the last owner's passcode, face or settings weren't all erased: the next boot tries again");
    }
}

static void on_unpair(void) {
    if (!operation_gate_take(0, "BLE unpair")) {
        ble_server_send_status("error_operation_in_progress");
        return;
    }
    bool erased = false;
    if (!reset_setup_with_gate_held("BLE unpair", SETUP_RESET_UNPAIR, &erased)) {
        if (erased) {
            restart_after_setup_reset();   // gone but not all of it: back unpaired; the gate stays held
            return;
        }
        operation_gate_give();
        return;
    }
    if (owner_data_restart_owed()) {
        // Nothing the last owner's settings left in RAM (and no avatar files they had mounted, erased at the next boot
        // before it mounts them) for a new owner: restart before one can set the gadget up (the gate stays held).
        restart_after_setup_reset();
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
#if CONFIG_HOMEHUB_DEVICE_KEY_AUTH
    // Device-key auth (Kconfig): the phone may bind a key at setup.
    cJSON_AddNumberToObject(root, "device_key_auth", DEVICE_KEY_AUTH_VERSION);
#if NOISE_DEVICE_KEY_ATTESTATION
    // The verifier names the capability that tells the phone this build can
    // bind to a VM that must attest.
    cJSON_AddBoolToObject(root, noise_device_key_attestation_capability(),
                          noise_ctrl_attestation_supported());
#endif
    cJSON_AddBoolToObject(root, "secure_storage", config_store_encrypted());
#endif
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
        cJSON_free(json);
    }
}

static void ble_ota_status(const ota_event_t *ev, void *user) {
    uint32_t session_generation = (uint32_t)(uintptr_t)user;
    // A setup's update: an image that installs joins the network the setup
    // saved, and one already current (skipped) goes on with it as before;
    // one that fails (a download or check, an OTA task that couldn't start)
    // leaves the saved networks as they were, before the phone hears of it.
    if (ev->result == OTA_RESULT_APPLIED || ev->result == OTA_RESULT_SKIPPED) {
        wifi_known_drop(s_ota_wifi_before);
        s_ota_wifi_before = NULL;
    } else {
        put_back_setup_wifi(&s_ota_wifi_before);
    }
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
    ble_server_send_pairing_status(status, session_generation);
    setup_window_lock_take();
    if (link_pairing_session_is_current(session_generation)) {
        ui_set_status(status);
        if (ev->result != OTA_RESULT_APPLIED && ev->result != OTA_RESULT_SKIPPED
            && ev->result != OTA_RESULT_UNSUPPORTED) {
            led_status_set_state(LED_STATE_ERROR);
        }
    }
    setup_window_lock_give();
    // A successful install owns the gate through reboot. Otherwise release it
    // even if the initiating BLE session has gone away. ota_start calls once.
    if (ev->result != OTA_RESULT_APPLIED) operation_gate_give();
}

static void on_ble_ota(const char *url, bool force, uint32_t session_generation) {
    if (!session_generation) return;
    if (!operation_gate_take(0, "BLE OTA")) {
        ble_server_send_pairing_status("error_operation_in_progress", session_generation);
        return;
    }
    // A queued update cannot act for a replacement pairing or a completed
    // reset. Unlike a partially written provision, stale direct OTA has no
    // credentials to roll back: never use require_provisioning_* here.
    if (!link_pairing_provisioning_session_valid(session_generation)) {
        operation_gate_give();
        return;
    }
    if (ota_wifi_refused()) {   // a Muse Gadget updates over Bluetooth (ota.h)
        ota_log_refusal("Link's device.ota", url, NULL);
    } else if (start_wifi_join_ota_if_requested(url, force, session_generation, NULL)) {
        return;
    }

    // Disabled, refused (a Muse Gadget updates over Bluetooth: ota.h) or a
    // missing URL: no asynchronous ownership transfer occurred.
    const char *status = ota_wifi_refused() || !ota_is_enabled() ? "ota_skipped" : "error_missing_url";
    ble_server_send_pairing_status(status, session_generation);
    setup_window_lock_take();
    if (link_pairing_session_is_current(session_generation)) ui_set_status(status);
    setup_window_lock_give();
    operation_gate_give();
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

#if CONFIG_HOMEHUB_DAILY_WAKE
// daily_wake.h: the daily wake takes the scan slot into its deep sleep, so a
// device.discover that outlasts its command minute isn't cut short.
bool app_discover_claim(void) {
    return discover_try_begin();
}

void app_discover_release(void) {
    discover_end();
}
#endif

static void discover_task(void *arg) {
    discover_task_args_t *args = (discover_task_args_t *)arg;
    ESP_LOGI(TAG, "starting network discovery scan");
    cJSON *result = net_discovery_run(args->params);
    // A scan can outlast its command's minute: restart the daily wake's
    // after-command minute here, before the slot opens to its sleep, so the
    // board stays up to send the reply.
    daily_wake_command();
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
#if CONFIG_HOMEHUB_DAILY_WAKE && !CONFIG_HOMEHUB_TUNNEL
bool app_discover_claim(void) {
    return true;
}

void app_discover_release(void) {}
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

// setup_gen (optional): reset only if no setup committed since it was read.
// answer (optional) hears the result before any restart. True: the pairing's
// erase happened (a later step that failed too, which the answer says); restart
// false leaves the restart to the caller, the operation gate still held for it.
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
    bool erased = false;
    bool reset = reset_setup_with_gate_held(source, scope, &erased);
    if (!erased) {
        operation_gate_give();
        if (answer) answer(false);
        return false;
    }
    // The pairing's erase happened (a later step's failure included, reset false, which the answer says): keep the
    // gate reserved until reboot so no setup writer can recreate credentials after the verified erase.
    if (answer) answer(reset);
    if (restart) restart_after_setup_reset();
    return true;
}

static bool reset_setup_from_control(const char *source,
                                     setup_reset_scope_t scope) {
    return reset_setup_checked(source, scope, NULL, NULL, true);
}

#if CONFIG_HOMEHUB_DAILY_WAKE
// daily_wake.h: a reset the app loop's next tick would run keeps the board up.
// Outside the tunnel's code: a daily build without the tunnel needs it too.
bool app_reset_pending(void) {
    return atomic_load_explicit(&s_setup_reset_pending, memory_order_acquire)
        || atomic_load_explicit(&s_unpair_pending, memory_order_acquire)
        || atomic_load_explicit(&s_token_revoked_reset_pending, memory_order_acquire)
        || atomic_load_explicit(&s_boot_unpair_pending, memory_order_acquire)
        || atomic_load_explicit(&s_resets_running, memory_order_acquire) > 0;
}
#endif

// A reset starts (+1) or has been tried (-1): see s_resets_running.
static void note_reset_running(int delta) {
#if CONFIG_HOMEHUB_DAILY_WAKE
    atomic_fetch_add_explicit(&s_resets_running, delta, memory_order_acq_rel);
#else
    (void)delta;
#endif
}

// The resets handed to the app task, on each tick of either loop (the BLE-only gadget's and app_run's): a factory
// reset first, which covers everything below; then a boot's unpair that couldn't finish (writes held until it, and no
// saved network joined); then an unpair, which covers a revoked token's. A revoked token's is for the pair it refused:
// a setup committed since (s_setup_gen), or a refresh token stored since without one (the device session's), stays;
// checked under the operation gate and the token locks, writes held from there so none replaces it before the erase.
// One that can't read the refresh token stored now never erases: it tries again, REFUSED_CHECK_TRIES times, then
// holds writes and stops (the next boot refuses the token again). Any other that didn't go through stays queued,
// with every request it covered, and is tried again with a growing wait (at most DEFERRED_RESET_MAX_WAIT heartbeat
// ticks): never given up, never a restart for a failure (only a finished reset, or a stored record, restarts).
static void run_deferred_resets(void) {
    enum { DEFERRED_RESET_MAX_WAIT = 64, REFUSED_CHECK_TRIES = 8 };
    static unsigned failures, wait, unreadable;
    if (wait) {
        wait--;   // backing off: the requests stay queued
        return;
    }
    bool factory_reset = atomic_exchange_explicit(&s_setup_reset_pending, false, memory_order_acq_rel);
    bool boot_unpair = !factory_reset && atomic_load_explicit(&s_boot_unpair_pending, memory_order_acquire);
    bool unpair = !boot_unpair && atomic_exchange_explicit(&s_unpair_pending, false, memory_order_acq_rel);
    bool revoked = !boot_unpair && atomic_exchange_explicit(&s_token_revoked_reset_pending, false,
                                                            memory_order_acq_rel);
    if (!factory_reset && !boot_unpair && !unpair && !revoked) return;
    note_reset_running(1);   // the flags taken above are off until it's done or queued again
    bool done;
    if (factory_reset) {
        done = reset_setup_from_control("deferred setup reset", SETUP_RESET_UNPAIR);
    } else if (boot_unpair) {
        done = operation_gate_take(portMAX_DELAY, "boot unpair") && forget_owner_unpaired("an unpair a boot couldn't finish");
        if (done) {
            atomic_store_explicit(&s_boot_unpair_pending, false, memory_order_release);
            restart_after_setup_reset();   // the gate stays held
        } else {
            operation_gate_give();
        }
    } else if (unpair) {
        done = reset_setup_from_control("deferred unpair", SETUP_RESET_UNPAIR);
    } else if (!operation_gate_take(portMAX_DELAY, "device token revoked")) {
        done = false;
    } else {
        // Under the operation gate (a setup commits holding it) and the token locks (the device session's pair
        // writer takes them): a newer pairing stays; otherwise writes are held from here, so none comes.
        bool newer = atomic_load_explicit(&s_revoked_setup_gen, memory_order_acquire)
                     != atomic_load_explicit(&s_setup_gen, memory_order_acquire);
        auth_lock_take();
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        session_tokens_lock_take();
#endif
        bool replaced = false;
        bool checked = newer || refused_refresh_checked_locked(&replaced);
        newer = newer || replaced;
        if (checked && !newer) config_hold_writes_until_restart();
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        session_tokens_lock_give();
#endif
        auth_lock_give();
        bool erased = false;
        if (newer) {
            ESP_LOGW(TAG, "a revoked token's unpair found a newer pair; keeping it");
            done = true;
        } else if (!checked && ++unreadable < REFUSED_CHECK_TRIES) {
            ESP_LOGW(TAG, "a revoked token's unpair couldn't read the refresh token stored now; trying again");
            done = false;   // never an erase it can't check
        } else if (!checked) {
            ESP_LOGE(TAG, "a revoked token's unpair never read the refresh token stored now; writes held, no erase");
            config_hold_writes_until_restart();
            done = true;   // stops here: the next boot refuses the token again
        } else {
            // Finished, or (with an unpair's record stored meanwhile) for boot to finish: the restart.
            done = reset_setup_with_gate_held("device token revoked", SETUP_RESET_KEEP_DEVICE_KEY, &erased) || erased;
        }
        if (checked) unreadable = 0;
        if (done && checked && !newer) {
            restart_after_setup_reset();   // finished: the gate stays held
        } else {
            operation_gate_give();
        }
    }
    if (done) {
        failures = 0;
        if (revoked) {
            s_refused_refresh_digest = 0;
            unreadable = 0;
        }
        note_reset_running(-1);
        return;
    }
    if (factory_reset) atomic_store_explicit(&s_setup_reset_pending, true, memory_order_release);
    if (unpair) atomic_store_explicit(&s_unpair_pending, true, memory_order_release);
    if (revoked) atomic_store_explicit(&s_token_revoked_reset_pending, true, memory_order_release);
    note_reset_running(-1);
    failures++;
    wait = failures < 7 ? (1u << (failures - 1)) - 1 : DEFERRED_RESET_MAX_WAIT;   // 0, 1, 3, ... 63, then 64
    ESP_LOGE(TAG, "a deferred reset didn't go through (%u); trying again in %u heartbeat ticks", failures, wait + 1);
}

static void reset_default_vm_with_gate_held(void) {
#if CONFIG_MUSE_WASM_APPS
    muse_apps_vm_changed();
#endif
    config_erase_key("vm_url");
    config_erase_key("setup_vm");   // back to the account's default VM
    forget_vm_session();            // and nothing of the last one's session resumed after a nap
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
        if (!owner_data_forget_making_room("server unpair", true, false)) {   // before the pairing's erase, as a reset does
            queue_failed_reset(SETUP_RESET_UNPAIR);
            operation_gate_give();
            free_ws_control_args(args);
            return command_error("storage_error", "failed to record the owner data wipe");
        }
        if (!clear_setup_credentials(SETUP_RESET_UNPAIR)) {
            free_ws_control_args(args);
            if (config_owner_reset_recorded()) {
                // As reset_setup_with_gate_held(): its record stored, so a restart (the gate kept), and boot finishes
                // it; a crash report goes first. Otherwise the whole reset is queued again.
#if CONFIG_HOMEHUB_ERROR_REPORT
                error_report_discard();
#endif
                (void)link_events_forget_owner();   // nor the connectivity history saved again by the restart
                restart_after_setup_reset();
            } else {
                queue_failed_reset(SETUP_RESET_UNPAIR);
                operation_gate_give();
            }
            return command_error("storage_error",
                                 "failed to clear setup credentials");
        }
        args->setup_credentials_cleared = true;
#if CONFIG_HOMEHUB_ERROR_REPORT
        // An unpair, as in reset_setup_with_gate_held(): a waiting crash
        // report doesn't go to whoever pairs the device next. Here, once the
        // pairing's erase is verified, so a failure below or a worker that
        // can't start (a restart) keeps nothing; this is the session task
        // that sends it, so nothing is sending it.
        error_report_discard();
#endif
        if (!forget_owner_live(false)) {
            // The pairing and its networks are gone, writes held until a restart: restart all the same (the gate
            // kept), so the device comes back unpaired and ready to be set up, and report the bonds.
            free_ws_control_args(args);
            restart_after_setup_reset();
            return command_error("storage_error", "failed to clear the bonded phones or connectivity history");
        }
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

// device.list_vms answers from a task of its own: commands arrive on the Link
// session's task, which the gadget watchdog panics after 15 s without a feed
// on the gadget profiles (muse_wdt.h), and a request's timeout bounds each of
// its reads, not the whole request. No request or retry wait of it starts
// past this budget, so the answer comes promptly.
// Without the memory for that task it says so, never answering in place.
#define LIST_VMS_BUDGET_MS 10000

typedef struct {
    noise_ctrl_session_generation_t session_generation;
    char request_id[];
} list_vms_request_t;

// Caller holds the operation gate.
static cJSON *list_vms_with_gate_held(void) {
    vm_info_t vms[VM_API_MAX_VMS];
    vm_api_budget_begin(LIST_VMS_BUDGET_MS);
    int count = fetch_vms_with_refresh_with_gate_held(vms, VM_API_MAX_VMS);
    vm_api_budget_end();
    if (count <= 0) {
        return command_error("fetch_failed", "failed to fetch VMs");
    }

    char picked_url[256], setup_vm_id[DEVICE_KEY_VM_ID_MAX + 1];
    load_unbound_vm_choice(picked_url, sizeof(picked_url), setup_vm_id, sizeof(setup_vm_id));
    const vm_info_t *unbound = vm_select_unbound(vms, count, picked_url, setup_vm_id);
    char bound_vm_id[DEVICE_KEY_VM_ID_MAX + 1];
    config_device_key_state_t binding =
        load_vm_binding(bound_vm_id, sizeof(bound_vm_id));

    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < count; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "vm_url", vms[i].vm_url ? vms[i].vm_url : "");
        cJSON_AddStringToObject(item, "vm_name", vms[i].vm_name ? vms[i].vm_name : "");
        cJSON_AddBoolToObject(item, "is_default", vms[i].is_default);
        bool is_current = &vms[i] == unbound;
        if (binding != CONFIG_DEVICE_KEY_ABSENT) {
            is_current = vm_entry_has_id(&vms[i], bound_vm_id);
        }
        cJSON_AddBoolToObject(item, "is_current", is_current);
        cJSON_AddItemToArray(arr, item);
    }
    vm_list_free(vms, count);

    // The list goes in the payload: link.result carries only ok, payload
    // and error (wrap_result_json()), so a list beside them never reached
    // the VM.
    cJSON *result = cJSON_CreateObject();
    cJSON *payload = cJSON_CreateObject();
    if (arr && payload && cJSON_AddItemToObject(payload, "vms", arr)) {
        arr = NULL;
        if (result && cJSON_AddItemToObject(result, "payload", payload)) {
            payload = NULL;
            if (cJSON_AddBoolToObject(result, "ok", true)) return result;
        }
    }
    cJSON_Delete(arr);
    cJSON_Delete(payload);
    cJSON_Delete(result);
    return command_error("out_of_memory", "failed to build the VM list");
}

// Holds the operation gate list_vms_command() took, and gives it back.
static void list_vms_task(void *arg) {
    list_vms_request_t *req = (list_vms_request_t *)arg;
    cJSON *result = list_vms_with_gate_held();
    operation_gate_give();
    noise_ctrl_send_command_result(req->session_generation, req->request_id, result);
    free(req);
    stack_monitor_record(NULL);
    helper_task_delete(NULL);
}

static cJSON *list_vms_command(const char *request_id,
                               noise_ctrl_session_generation_t session_generation) {
    if (s_operation_gate && !operation_gate_take(0, "device.list_vms")) {
        return command_error("busy", "another operation is active");
    }
    size_t id_len = request_id ? strlen(request_id) : 0;
    list_vms_request_t *req = malloc(sizeof(*req) + id_len + 1);
    cJSON *async = cJSON_CreateObject();
    if (req && async && cJSON_AddBoolToObject(async, "_async", true)) {
        req->session_generation = session_generation;
        memcpy(req->request_id, request_id ? request_id : "", id_len);
        req->request_id[id_len] = '\0';
        // Its stack in PSRAM on boards short of internal RAM, like the Muse VM
        // lookup's: it writes NVS when it refreshes the token (helper_task.h).
        if (helper_task_create(list_vms_task, "list_vms", 8192, req, 4, NULL) == pdPASS) {
            return async;
        }
    }
    free(req);
    cJSON_Delete(async);
    operation_gate_give();
    return command_error("out_of_memory", "failed to start the VM list");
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

// A keyed device stays on the VM its key is bound to; an unreadable key counts
// as bound.
static cJSON *refuse_vm_change_if_bound(void) {
    if (device_key_state() == CONFIG_DEVICE_KEY_ABSENT) return NULL;
    return command_error("vm_bound", "device is bound to its VM");
}

#if CONFIG_HOMEHUB_BLE_COMMANDS
// ---- BLE commands' hooks (xplat/ble_commands) ----

#endif  // CONFIG_HOMEHUB_BLE_COMMANDS

#if CONFIG_MUSE_BOARD_WXM_WG1200
static cJSON *wg1200_notify_command(cJSON *params) {
    cJSON *msg_item = params ? cJSON_GetObjectItem(params, "message") : NULL;
    if (!cJSON_IsString(msg_item) || !msg_item->valuestring || !msg_item->valuestring[0]) {
        return command_error("missing_param", "message is required");
    }

    const char *title_str = "Muse Alert";
    cJSON *title_item = params ? cJSON_GetObjectItem(params, "title") : NULL;
    if (title_item && !cJSON_IsNull(title_item)) {
        if (!cJSON_IsString(title_item) || !title_item->valuestring) {
            return command_error("invalid_params", "title must be a string");
        }
        if (title_item->valuestring[0]) {
            title_str = title_item->valuestring;
        }
    }

    int beep_ms = 120;
    cJSON *beep_item = params ? cJSON_GetObjectItem(params, "beep_ms") : NULL;
    if (beep_item && !cJSON_IsNull(beep_item)) {
        if (!cJSON_IsNumber(beep_item) || beep_item->valueint < 0 || beep_item->valueint > 1000) {
            return command_error("invalid_params", "beep_ms must be an integer between 0 and 1000");
        }
        beep_ms = beep_item->valueint;
    }

    int duration_s = 30;
    cJSON *dur_item = params ? cJSON_GetObjectItem(params, "duration_s") : NULL;
    if (dur_item && !cJSON_IsNull(dur_item)) {
        if (!cJSON_IsNumber(dur_item) || dur_item->valueint < 0 || dur_item->valueint > 3600) {
            return command_error("invalid_params", "duration_s must be an integer between 0 and 3600");
        }
        duration_s = dur_item->valueint;
    }

    if (!muse_ui_notify_show(title_str, msg_item->valuestring, duration_s)) {
        return command_error("unavailable", "display UI is not ready");
    }

    bool muted = !muse_settings_speaker_on();
    if (beep_ms > 0 && !muted) {
        wg1200_buzzer_beep_async((uint32_t)beep_ms);   /* this is the Link session's task */
    }

    cJSON *result = cJSON_CreateObject();
    cJSON *payload = cJSON_CreateObject();
    if (!result || !payload) {
        cJSON_Delete(result);
        cJSON_Delete(payload);
        return command_error("out_of_memory", "failed to allocate notify result");
    }
    cJSON_AddStringToObject(payload, "title", title_str);
    cJSON_AddNumberToObject(payload, "beep_ms", muted ? 0 : beep_ms);
    cJSON_AddNumberToObject(payload, "duration_s", duration_s);
    cJSON_AddBoolToObject(payload, "muted", muted);
    cJSON_AddBoolToObject(result, "ok", true);
    cJSON_AddItemToObject(result, "payload", payload);
    return result;
}
#endif

#if CONFIG_MUSE_WAKEWORD_ENABLE
/* Muse may only turn listening off. Turning it on is the device's own
 * choice (Settings, the quick menu, serial), so no remote command can make
 * the gadget start sending audio. */
static cJSON *wakeword_disable_command(void) {
#if CONFIG_HOMEHUB_VOICE && !CONFIG_MUSE_ENABLED
    // Off at once either way; one that wasn't saved comes back at the next
    // restart, so it isn't reported as done.
    if (!wake_word_disable()) {
        return command_error("not_saved", "listening is off now, but the setting couldn't be saved: it comes back "
                                          "on at the next restart");
    }
#else
    muse_wakeword_set_enabled(false);
#endif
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
        return list_vms_command(request_id, session_generation);
    }
    if (strcmp(command, "device.set_vm") == 0) {
        cJSON *refused = refuse_vm_change_if_bound();
        if (refused) return refused;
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
    bool draw_file = strcmp(command, "display.draw_file") == 0;
    int gray_levels = 0;
#if CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_UC8179
    if (strcmp(command, "display.draw_gray4_url") == 0) gray_levels = 4;
#elif CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_IT8951
    if (strcmp(command, "display.draw_gray16_url") == 0) gray_levels = 16;
#endif
    if (draw_file || gray_levels || strcmp(command, "display.draw_url") == 0) {
        // draw_file takes a path on the VM, fetched over this session.
        cJSON *target = cJSON_GetObjectItem(params, draw_file ? "path" : "url");
        cJSON *row = cJSON_GetObjectItem(params, "row");
        if (!cJSON_IsString(target) || !target->valuestring || !target->valuestring[0]) {
            return command_error("missing_param",
                                 draw_file ? "path is required" : "url is required");
        }
        if (gray_levels && row && (!cJSON_IsNumber(row) ||
                                  row->valuedouble != row->valueint)) {
            return command_error("invalid_params", "row must be an integer");
        }
        draw_url_ctx_t *ctx = calloc(1, sizeof(*ctx));
        if (!ctx) return command_error("out_of_memory", "failed to allocate");
        ctx->session_generation = session_generation;
        strncpy(ctx->request_id, request_id, sizeof(ctx->request_id) - 1);
        const char *code, *message;
        int top = cJSON_IsNumber(row) ? row->valueint : IMAGE_FETCH_DEFAULT_ROW;
        bool started;
#if CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_UC8179 || CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_IT8951
        if (gray_levels) {
            started = image_fetch_start_gray(target->valuestring, top, gray_levels,
                                             draw_url_done, ctx, &code, &message);
        } else
#endif
        {
            started = draw_file
                ? image_fetch_start_vm(target->valuestring, top, draw_url_done, ctx, &code, &message)
                : image_fetch_start(target->valuestring, top, draw_url_done, ctx, &code, &message);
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
#if CONFIG_MUSE_SOUND_PLAY
    if (strcmp(command, "sound.play") == 0) {
        return sound_play_command(params, request_id, session_generation);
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
#if CONFIG_MUSE_BOARD_WXM_WG1200
    if (strcmp(command, "sensors.read") == 0) {
        return wg1200_weather_sensors_command();
    }
    if (strcmp(command, "wg1200.notify") == 0) {
        return wg1200_notify_command(params);
    }
#endif
#if CONFIG_MUSE_WAKEWORD_ENABLE
    if (strcmp(command, "wakeword.disable") == 0) {
        return wakeword_disable_command();
    }
#endif
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
    if (strcmp(command, "device.reset_vm") == 0) {
        cJSON *refused = refuse_vm_change_if_bound();
        if (refused) return refused;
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

// The confirmed session's idle limit ran out (generation, its timer's): true, with the session to end, if that's the
// current timer and no provisioning request is in progress. An accepted provision_v2, a retry included, keeps the
// session valid for its own window (link_pairing_mark_provisioning_active(), and on_provision()'s renewal for a retry),
// so the limit never ends one.
static bool confirmed_idle_due(uint32_t generation, uint32_t *session_generation) {
    setup_window_lock_take();
    bool current = s_confirm_generation == generation;
    *session_generation = current ? s_confirm_session_generation : 0;
    current = current && link_pairing_session_is_current(*session_generation)
              && !link_pairing_provisioning_session_valid(0);
    if (current) ui_set_status("pairing_confirm_timeout");
    setup_window_lock_give();
    return current;
}

static void confirmed_idle_end(uint32_t session_generation) {
    ble_server_send_pairing_status("pairing_confirm_timeout", session_generation);
    vTaskDelay(pdMS_TO_TICKS(100));
    ble_server_disconnect_pairing_session(session_generation);
}

// No provisioning in time after the press (on a task of its own: confirm_timer_fire).
static void confirmed_idle_timeout_task(void *arg) {
    uint32_t session_generation;
    if (confirmed_idle_due((uint32_t)(uintptr_t)arg, &session_generation)) {
        ESP_LOGW(TAG, "confirmed pairing session timed out before provisioning");
        confirmed_idle_end(session_generation);
    }
    stack_monitor_record(NULL);
    helper_task_delete(NULL);
}

// No retry in time after a failed Wi-Fi join (on a task of its own: confirm_timer_fire).
static void setup_retry_timeout_task(void *arg) {
    uint32_t session_generation;
    if (confirmed_idle_due((uint32_t)(uintptr_t)arg, &session_generation)) {
        ESP_LOGW(TAG, "no setup retry within 2 minutes of the failed Wi-Fi join: the session ends");
        confirmed_idle_end(session_generation);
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
    } else if (kind == CONFIRM_TO_RETRY) {
        rc = helper_task_create(setup_retry_timeout_task, "pair_retry_to", 4096, g, 4, NULL);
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

// A press that only dismisses the pairing prompt (no confirm, no talk turn): a talk-key press on a set-up gadget's
// prompt outside setup mode (the talk key never confirms a re-setup), or any press while the setup marker can't be
// read (config_setup_t: no setup is confirmed over what may be an owner's, setup mode or not).
#if CONFIG_MUSE_ENABLED || CONFIG_MUSE_GADGET_BLE_AUDIO   /* its callers' builds */
static bool talk_press_dismisses(bool talk_key) {
    config_setup_t setup = config_setup_state();
    return setup == CONFIG_SETUP_UNKNOWN || (talk_key && setup == CONFIG_SETUP_DONE && !app_setup_mode());
}
#endif

#if CONFIG_MUSE_ENABLED || CONFIG_MUSE_GADGET_BLE_AUDIO   /* its callers' builds */
// The pairing prompt is up: from on_pairing_client_finished() (after it's armed) until it's confirmed or its link ends,
// through a takeover's hello too, but never past its session: one that ran out with its link up (a takeover's hello
// whose client_finished never came) took the prompt with it (*ran_out: that session, else 0). Any task, never waiting.
static bool pairing_prompt_up(uint32_t *ran_out) {
    bool stage = atomic_load(&s_stage_confirm);
    *ran_out = stage ? link_pairing_ran_out_session() : 0;
    return stage && !*ran_out;
}

// The pairing prompt is on show (pairing_prompt_up()): a press is its only then, and only one once it shows confirms
// it. A press that finds its session ran out ends what's left of it, its link, as that session's end does (the stage
// goes with the link), and isn't its.
static bool prompt_shown(void) {
    uint32_t ran_out;
    setup_window_lock_take();
    bool shown = pairing_prompt_up(&ran_out);
    setup_window_lock_give();
    if (ran_out) {
        ESP_LOGW(TAG, "the pairing prompt's session ran out with its link up: the prompt is gone, its link drops");
        (void)ble_server_drop_pairing_link(ran_out, 100);
    }
    return shown;
}
#endif

#if CONFIG_MUSE_ENABLED
bool app_pairing_prompt_up(void) {
    uint32_t ran_out;
    return pairing_prompt_up(&ran_out);
}
#endif

// press_session: the session a press or the back gesture was checked against (link_pairing_dismiss_session), which
// alone it dismisses: a takeover's session since then stands. Checked under the setup lock, the one a confirm's own
// step takes (notify_pairing_confirmed): a session confirmed by then isn't dismissed, and one confirmed after it keeps
// the idle timer that confirm starts. True if it dismissed it.
static bool dismiss_pairing_prompt(uint32_t press_session) {
    setup_window_lock_take();
    bool waiting = link_pairing_confirmation_armed();   // a showing armed (a takeover's confirm_required going out isn't)
    bool shown = strcmp(s_setup_stage, "confirm") == 0;
    if ((!waiting && !shown) || link_pairing_session_confirmed()
        || !link_pairing_session_is_current(press_session)) {
        setup_window_lock_give();
        ESP_LOGI(TAG, "no pairing prompt of the press's session to dismiss (confirmed or taken over since)");
        return false;
    }
    uint32_t generation = advance_confirm_generation_locked();   // any timer stops; an earlier dismiss's task skips
    uint32_t session_generation = press_session;
    s_confirm_session_generation = session_generation;
    ble_server_resetup_prompt_ended(true);   // a hello on this link within 10 s shows nothing (release builds)
    // A takeover's confirm_required still going out (its arm comes under this lock, after the send): its session runs
    // out now, so that arm finds nothing and its task ends it, the sealed pairing_confirm_timeout going out after the
    // confirm_required, then the drop (end_unarmed_session).
    bool sending = !waiting && link_pairing_dismiss_unarmed(session_generation);
    setup_window_lock_give();
    ESP_LOGI(TAG, "pairing prompt dismissed (Not now); the phone can start it again");
    if (sending) return true;
    if (!waiting) {
        // A takeover's hello is still being answered (or nothing is left behind the prompt): that session ends here,
        // so it never finishes into a new prompt, and the prompt with the link. A session that took over meanwhile
        // keeps its link.
        (void)ble_server_end_pairing_session(session_generation, 100);   // its link: one that connected since stays
        return true;
    }
    link_pairing_disarm_confirmation(session_generation);   // no press confirms it from now on
    // The timeout's own end (status, then the session's disconnect), now.
    if (helper_task_create(confirm_timeout_task, "pair_dismiss", 4096, (void *)(uintptr_t)generation, 4, NULL)
        != pdPASS) {
        ble_server_disconnect_pairing_session(session_generation);
    }
    return true;
}

bool app_dismiss_pairing_prompt(uint32_t confirm_seq) {
    uint32_t press_session = link_pairing_dismiss_session(confirm_seq);
    if (!press_session) {
        ESP_LOGI(TAG, "back on the pairing prompt began before it, or a takeover's prompt armed since: nothing dismissed");
        return false;
    }
    return dismiss_pairing_prompt(press_session);
}

// A session that ran out before its prompt was armed: its deadline (the hello's, a takeover's own) passed, or a dismiss
// came (link_pairing_dismiss_unarmed), before or while its confirm_required went out. It ends as a timed-out prompt
// does, its sealed status then the drop, so the phone never waits on it and a takeover's prompt never stays up
// without a session.
static void end_unarmed_session(uint32_t session_generation) {
    setup_window_lock_take();
    bool current = link_pairing_session_is_current(session_generation);   // not ended or replaced since
    if (current) ui_set_status("pairing_confirm_timeout");
    setup_window_lock_give();
    if (!current) return;
    ESP_LOGW(TAG, "pairing session ran out before its prompt was armed");
    ble_server_send_pairing_status("pairing_confirm_timeout", session_generation);
    vTaskDelay(pdMS_TO_TICKS(100));
    ble_server_disconnect_pairing_session(session_generation);
}

static void on_pairing_client_finished(uint32_t session_generation) {
    if (!link_pairing_session_is_current(session_generation) || !ble_server_has_connection()) return;
    if (!link_pairing_confirmation_required()) {
        end_unarmed_session(session_generation);
        return;
    }

    // Emit the required prompt before arming the button. An early press must
    // not make pairing_confirmed overtake the record mobile expects first.
    if (!ble_server_send_pairing_status("confirm_required", session_generation)) {
        ble_server_disconnect_pairing_session(session_generation);
        return;
    }
    setup_window_lock_take();
    if (!link_pairing_arm_confirmation(session_generation)) {
        setup_window_lock_give();
        end_unarmed_session(session_generation);
        return;
    }
    uint32_t generation = advance_confirm_generation_locked();
    setup_stage_set("confirm");
    ui_set_status("confirm_required");
    led_status_set_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
    setup_window_lock_give();
#if CONFIG_HOMEHUB_PAIR_CONFIRM_CONSOLE
    pair_confirm_console_pending();   // a test rig answers ">pair.confirm"
#endif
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
    // status stays until a setup asks for the press (confirm_required). Nor one whose marker can't be read.
    if (!config_setup_unset()) return;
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
    if (!config_setup_unset()) {   // set up, or unknown: no setup to fall back to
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
// Muse drives the Link's BLE through ble.* commands (xplat/ble_commands).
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

static void *ble_cmd_alloc(size_t n) {
    return heap_caps_calloc(1, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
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
    .alloc = ble_cmd_alloc,
};
#endif

// True: opened. False: not verifiably unset (config_setup_unset()): set up, a setup a boot left for the next one, or
// one it holds (its tokens withheld either way).
static bool open_setup_window(const char *reason) {
    if (!config_setup_unset()) {
        ESP_LOGI(TAG, "%s ignored; %s", reason,
                 config_credentials_withheld() ? "the setup waits for the next boot" : "setup already complete");
        return false;
    }

    start_ble_setup_server_if_needed();
    enter_advertising_state(reason);
    return true;
}

static void on_button_short_press(void) {
    factory_test_on_button_press();

    if (link_pairing_confirmation_required()) {
        if (!ble_server_has_connection()) {
            ESP_LOGI(TAG, "button short-press ignored; no active BLE session");
            return;
        }
        if (config_setup_state() == CONFIG_SETUP_UNKNOWN) {   // no setup confirmed over what may be an owner's
            ESP_LOGI(TAG, "button short-press didn't confirm: the setup marker can't be read");
            return;
        }
        uint32_t session_generation =
            link_pairing_confirm_active_session(button_press_up_seq());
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

#if CONFIG_HOMEHUB_PAIR_CONFIRM_CONSOLE
// The button's pairing branch above, for a test rig's console: the press is taken under the prompt's current showing,
// so it confirms only a prompt already armed and on show, as a press that began after it would.
const char *app_console_pair_confirm(void) {
    if (!link_pairing_confirmation_required()) return "not_waiting";
    if (!ble_server_has_connection()) return "no_session";
    if (config_setup_state() == CONFIG_SETUP_UNKNOWN) return "setup_unreadable";
    uint32_t session_generation = link_pairing_confirm_active_session(link_pairing_confirm_seq());
    if (!session_generation) return "not_confirmed";
    notify_pairing_confirmed(session_generation);
    ESP_LOGI(TAG, "console pair.confirm confirmed active pairing session");
    return "confirmed";
}
#endif

#if !CONFIG_MUSE_ENABLED && CONFIG_MUSE_GADGET_BLE_AUDIO
// A Muse Gadget's setup prompt takes the button's press at its down edge
// (button_set_confirm): one press confirms a first setup or a re-setup,
// however long it's held; it's then no tap, double tap or setup reset.
static bool on_button_confirm(uint32_t up_seq) {
    bool shown = prompt_shown();
    bool waiting = link_pairing_confirmation_required();
    if ((!shown && !waiting) || !ble_server_has_connection()) return false;
    factory_test_on_button_press();
    if (talk_press_dismisses(true)) {
        uint32_t press_session = link_pairing_dismiss_session(up_seq);   // only a press begun under the prompt, a
        if (!press_session) {                                             // takeover's hello still answered included
            ESP_LOGI(TAG, "button press on the re-setup prompt began before it: nothing dismissed, press again");
            return true;
        }
        ESP_LOGI(TAG, "button press on the re-setup prompt outside setup mode: dismissed");
        dismiss_pairing_prompt(press_session);
        return true;
    }
    if (!shown || !waiting) return true;   // not on show yet, or its new hello is being answered: nothing confirmed
    uint32_t session_generation = link_pairing_confirm_active_session(up_seq);
    if (session_generation) {
        notify_pairing_confirmed(session_generation);
        ESP_LOGI(TAG, "button press confirmed the pairing");
    } else {
        ESP_LOGI(TAG, "button press didn't confirm (it began before the prompt): press again");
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
    note_reset_running(1);   // under way while it waits for the operation gate, too
    reset_setup_from_control("button long-press", SETUP_RESET_UNPAIR);
    note_reset_running(-1);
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
    if (atomic_exchange(&s_link_wifi_left, false)) {
        joined_once = false;   // wifi_mgr won't reconnect after a disconnect
        next_try = 0;
        backoff = LINK_WIFI_RETRY_MIN_US;
    }
    if (wifi_mgr_is_connected()) {
        joined_once = true;
        backoff = LINK_WIFI_RETRY_MIN_US;
        return;
    }
    if (joined_once || CONFIG_HOMEHUB_WIFI_SSID[0] || !config_setup_complete()) return;
    int64_t now = esp_timer_get_time();
    if (now < next_try || !operation_gate_take(0, "Wi-Fi rejoin")) return;
    char joined[WIFI_KNOWN_SSID_MAX + 1];
    atomic_store(&s_background_join, true);   // setup may cancel it (provision_gate_take())
    app_wifi_join_t result = join_saved_networks(LINK_WIFI_JOIN_TIMEOUT_MS, JOIN_ANY,
                                                 true, joined);
    atomic_store(&s_background_join, false);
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


// How long a network on trial (wifi_known_trial_begin()) has, joined, for
// Muse to answer over it: several of the VM session's attempts
// (muse_keep_vm_session(), Link's retry), each within its request timeout.
#define WIFI_TRIAL_US (2LL * 60 * 1000 * 1000)
// Joins of the network on trial (reconnects and restarts included) after
// which it goes if Muse still hasn't answered over it: one that keeps
// dropping never adds up WIFI_TRIAL_US.
#define WIFI_TRIAL_JOINS 5

// The time connected to the network on trial this boot, summed over its
// connections (a reconnect doesn't start it over), for the trial named here;
// and what wifi_mgr_link_stats() said of it at the last tick, whose counts
// start over when another network is joined in between.
static char s_trial_for[WIFI_KNOWN_SSID_MAX + 1];
static int64_t s_trial_on_us;
static uint32_t s_trial_epoch;
static int64_t s_trial_link_on_us;
// The connections counted into the stored joins so far, of the count named
// by its epoch: moved only once they're stored, so a failed write is counted
// again the next time.
static uint32_t s_trial_links, s_trial_links_epoch;
// When this boot's clock of that trial started (its setup; 0: the boot): an
// answer over its network since keeps it.
static int64_t s_trial_since_us;
// A revert that didn't hold is tried again from here, not at every tick.
#define WIFI_TRIAL_RETRY_US (60LL * 1000 * 1000)
static int64_t s_trial_retry_us;
// A re-provisioning journal boot couldn't read: nothing of the trial is
// decided this boot (neither a revert it may owe, nor Muse keeping a network
// whose setup may not have committed); the next boot tells.
static bool s_trial_undecided;
// The clock moves on the heartbeat's count (wifi_trial_count(), outside the
// operation gate) and in a setup (under it): one at a time.
static SemaphoreHandle_t s_trial_clock_lock;

static void trial_clock_take(void) {
    if (s_trial_clock_lock) xSemaphoreTake(s_trial_clock_lock, portMAX_DELAY);
}

static void trial_clock_give(void) {
    if (s_trial_clock_lock) xSemaphoreGive(s_trial_clock_lock);
}

static void wifi_trial_clock_reset(void) {
    s_trial_for[0] = '\0';
    s_trial_on_us = s_trial_link_on_us = 0;
    s_trial_epoch = 0;
    s_trial_links = s_trial_links_epoch = 0;
    s_trial_since_us = 0;
    s_trial_retry_us = 0;
}

// The clock of a trial a setup took over (its joins, prior_joins, as stored
// before), given back if that setup fails (wifi_trial_clock_give_back()).
static struct {
    char trial_for[WIFI_KNOWN_SSID_MAX + 1];
    int64_t on_us, link_on_us, since_us, retry_us;
    uint32_t links, links_epoch, epoch;
    int joins;
} s_trial_taken;

// A setup takes the trial over (save_setup_wifi(), the clock's lock held):
// the clock as it stands is kept, for a setup that fails to give back. Then,
// once the trial is its network's, its connections and time are counted
// from now, not from before the setup.
static void wifi_trial_clock_take_over(int prior_joins) {
    memcpy(s_trial_taken.trial_for, s_trial_for, sizeof(s_trial_taken.trial_for));
    s_trial_taken.on_us = s_trial_on_us;
    s_trial_taken.link_on_us = s_trial_link_on_us;
    s_trial_taken.since_us = s_trial_since_us;
    s_trial_taken.retry_us = s_trial_retry_us;
    s_trial_taken.links = s_trial_links;
    s_trial_taken.links_epoch = s_trial_links_epoch;
    s_trial_taken.epoch = s_trial_epoch;
    s_trial_taken.joins = prior_joins;
}

static void wifi_trial_clock_start(const char *ssid) {
    wifi_trial_clock_reset();
    snprintf(s_trial_for, sizeof(s_trial_for), "%s", ssid);
    s_trial_since_us = esp_timer_get_time();
    (void)wifi_mgr_link_stats(ssid, &s_trial_links, &s_trial_link_on_us, &s_trial_epoch);
    s_trial_links_epoch = s_trial_epoch;
}

// A failed setup gave the trial it took over back (give_back_trial(), the
// clock's lock held): with the joins and time it had used up, so it doesn't
// start over.
static void wifi_trial_clock_give_back(const char *prior) {
    (void)wifi_known_trial_joins(s_trial_taken.joins);
    wifi_trial_clock_reset();
    if (strcmp(s_trial_taken.trial_for, prior) == 0) {   // else not timed yet this boot
        memcpy(s_trial_for, s_trial_taken.trial_for, sizeof(s_trial_for));
        s_trial_on_us = s_trial_taken.on_us;
        s_trial_link_on_us = s_trial_taken.link_on_us;
        s_trial_since_us = s_trial_taken.since_us;
        s_trial_retry_us = s_trial_taken.retry_us;
        s_trial_links = s_trial_taken.links;
        s_trial_links_epoch = s_trial_taken.links_epoch;
        s_trial_epoch = s_trial_taken.epoch;
    }
}

// The network on trial's connections and time since the last count, as
// wifi_mgr counts them (its own count, whichever networks were joined in
// between), its joins stored as they come: a join of a saved network counts
// before anything else goes over it (wifi_trial_count_join()), and the
// heartbeat runs as any connection gets its address (heartbeat_wake()), so a
// restart right after a join doesn't lose it, nor does a setup holding the
// operation gate. A trial this boot hasn't timed yet (a restart since it
// began, or another name) is counted from the boot, or from when its network
// last took over. A count that couldn't be stored is counted again next
// time; one for a trial renamed meanwhile goes to none. The trial's name is
// read under the clock's lock, which a setup holds while it takes the trial
// over and a failed one while it gives it back: the name and the clock are
// always one trial's. False (and nothing counted) with no trial; trial gets
// its network's name (cap WIFI_KNOWN_SSID_MAX + 1).
static bool wifi_trial_count(char *trial, size_t cap) {
    trial_clock_take();
    if (!wifi_known_trial_ssid(trial, cap)) {
        trial_clock_give();
        return false;
    }
    if (strcmp(s_trial_for, trial) != 0) {
        wifi_trial_clock_reset();
        snprintf(s_trial_for, sizeof(s_trial_for), "%s", trial);
    }
    uint32_t links, epoch;
    int64_t link_on_us;
    (void)wifi_mgr_link_stats(trial, &links, &link_on_us, &epoch);
    bool same = epoch == s_trial_epoch;
    s_trial_on_us += same && link_on_us >= s_trial_link_on_us ? link_on_us - s_trial_link_on_us : link_on_us;
    s_trial_link_on_us = link_on_us;
    s_trial_epoch = epoch;
    bool same_links = epoch == s_trial_links_epoch;
    uint32_t added = same_links && links >= s_trial_links ? links - s_trial_links : links;
    if (!added || wifi_known_trial_count_joins(trial, added > INT32_MAX ? INT32_MAX : (int)added)
                      != WIFI_KNOWN_TRIAL_UNSTORED) {
        s_trial_links = links;
        s_trial_links_epoch = epoch;
    }
    trial_clock_give();
    return true;
}

static void wifi_trial_count_join(void) {
    char trial[WIFI_KNOWN_SSID_MAX + 1];
    (void)wifi_trial_count(trial, sizeof(trial));
}

// A network a setup committed without hearing from Muse over it is kept once
// Muse answers over it: any HTTPS answer from its API since the device joined
// it (so a VM still waking doesn't count against it), or the VM session
// running. The networks saved before the setup come back once it has been
// connected WIFI_TRIAL_US in all without one (a captive portal's), or joined
// more than WIFI_TRIAL_JOINS times (each connection counted as wifi_mgr saw
// it, however short), or if the setup never finished or a revert is owed (a
// re-setup cut short); the device then leaves it, and rejoins those (Link's
// heartbeat, or Muse's keeper). Never tried (only other networks, or none),
// nothing is decided. Under the operation gate, so never in the middle of a
// setup, a join or an update. From the heartbeat.
static void wifi_trial_tick(void) {
    char trial[WIFI_KNOWN_SSID_MAX + 1];
    if (!wifi_trial_count(trial, sizeof(trial))) return;
    if (s_trial_undecided) return;
    if (!operation_gate_try()) return;   // busy: next tick
    // Again under the gate: a setup or an edit may have changed it.
    if (!wifi_known_trial_ssid(trial, sizeof(trial))) {
        operation_gate_give();
        return;
    }
    // A setup marker that can't be read (config_setup_t): neither finished nor not, so nothing about the trial is
    // decided, its backup included, until it reads (a held boot's restart).
    config_setup_t setup = config_setup_state();
    if (setup == CONFIG_SETUP_UNKNOWN) {
        operation_gate_give();
        return;
    }
    // Its network gone from the saved ones (forgotten by firmware that knows
    // nothing of trials, a factory reset there): so is the trial, and nothing
    // it kept comes back. Not while a revert is owed: one half done (a save
    // that stopped partway) can have taken its network out already.
    bool saved_there = false;
    wifi_known_auth_t kind;
    if (!wifi_known_trial_revert_owed() && !s_trial_revert_due && wifi_known_lookup(trial, &saved_there, &kind)
        && !saved_there) {
        if (wifi_known_trial_end()) ESP_LOGI(TAG, "Wi-Fi %s on trial is no longer saved: trial over", trial);
        operation_gate_give();
        return;
    }
    // Renamed meanwhile (a setup took it over between the count and the
    // gate): its own clock, the name read again with it.
    if (strcmp(s_trial_for, trial) != 0 && !wifi_trial_count(trial, sizeof(trial))) {
        operation_gate_give();
        return;
    }
    char on[WIFI_KNOWN_SSID_MAX + 1] = "";
    bool on_trial_network = wifi_mgr_connected_ssid(on, sizeof(on)) && strcmp(on, trial) == 0;
    // When it joined (0: the link dropped since): a connection's own answer.
    int64_t joined = on_trial_network ? wifi_mgr_connected_at_us() : 0;
    // Muse answered over it: an answer that came in over a connection to it
    // since its clock started (noted as it came, however the link fared
    // since: wifi_mgr_note_answer()), or one since the connection in use
    // joined, or the VM session running over it.
    bool answered = wifi_mgr_link_answered_us(trial) > s_trial_since_us
                    || (joined > 0 && (noise_ctrl_is_connected() || vm_api_last_answer_us() >= joined));
    const char *revert = NULL;   // why the networks from before come back
    if (wifi_known_trial_revert_owed() || s_trial_revert_due) {
        revert = "the re-setup that saved it was cut short";
    } else if (setup == CONFIG_SETUP_UNSET) {
        revert = "the setup that saved it never finished";
    } else if (answered) {
        if (wifi_known_trial_end()) ESP_LOGI(TAG, "Muse answered over Wi-Fi %s: keeping it", trial);
    } else if (wifi_known_trial_joins(0) > WIFI_TRIAL_JOINS) {
        revert = "it kept dropping before Muse answered";
    } else if (s_trial_on_us >= WIFI_TRIAL_US) {
        revert = "Muse didn't answer over it";
    }
    if (revert && esp_timer_get_time() < s_trial_retry_us) revert = NULL;   // one that didn't hold: later
    if (revert && wifi_known_trial_revert()) {
        ESP_LOGW(TAG, "Wi-Fi %s on trial: %s; back to the networks saved before", trial, revert);
        s_trial_retry_us = 0;
        s_trial_revert_due = false;
        // Wherever the device is now (the driver's own reconnect may have
        // taken the network on trial again while the networks were put
        // back), it leaves that network, or the attempt; only another network
        // stays.
        char now_on[WIFI_KNOWN_SSID_MAX + 1] = "";
        bool elsewhere = wifi_mgr_connected_ssid(now_on, sizeof(now_on)) && strcmp(now_on, trial) != 0;
        if (!elsewhere) {
            wifi_mgr_disconnect();
            atomic_store(&s_link_wifi_left, true);   // Link's heartbeat rejoins (Muse's keeper does by itself)
        }
    } else if (revert) {
        // Decided: owed from here, until it holds (nothing keeps the network,
        // and a half-done one is finished, not taken for a forget), this boot
        // whether or not the marker could be stored.
        s_trial_retry_us = esp_timer_get_time() + WIFI_TRIAL_RETRY_US;
        s_trial_revert_due = true;
        if (!wifi_known_trial_revert_owed()) (void)wifi_known_trial_owe_revert();
    }
    operation_gate_give();
}

#if CONFIG_MUSE_GADGET_BLE_AUDIO
// A gadget's re-provisioning a power cut stopped (cut_short: boot found its
// journal open, and puts its old setup back): its network goes too, as a
// setup that failed puts the networks back. The trial it began kept them, so
// they come back from there; a revert that doesn't hold stays owed, for the
// heartbeat (wifi_trial_tick()).
static bool put_back_cut_resetup_wifi(bool cut_short) {
    if (!cut_short) return true;
    // Owed first, before anything of the trial is read (one whose name can't
    // be read now is a trial all the same), and until it's done: Muse
    // answering over that network later doesn't keep it. No trial: nothing.
    bool owed = wifi_known_trial_owe_revert();
    if (wifi_known_trial_revert()) return true;   // put back, or no trial to
    if (owed) {
        ESP_LOGW(TAG, "re-setup cut short: couldn't put the Wi-Fi networks back yet (owed)");
        return true;
    }
    // Neither (a marker this boot couldn't write is no owed one, whatever a
    // read of it says): owed this boot all the same, and the journal stays
    // open (the caller leaves it), so the next boot does all this again.
    ESP_LOGE(TAG, "re-setup cut short: the Wi-Fi networks neither put back nor owed; the journal stays open");
    s_trial_revert_due = true;
    return false;
}

// A re-provisioning a power cut stopped: its Wi-Fi goes back first, owed from
// before the journal is closed, so a power cut in between never leaves the
// network kept; until its Wi-Fi is put back or owed, the journal stays open
// (readers take the setup kept aside, as after a rollback that failed) for
// the next boot to do it all again. A journal that can't be read is taken
// for an open one where that's safe: its trial's revert owed before the
// recovery (which reads it again) can close it, then the recovery every boot
// runs; one that finds it closed (the setup had committed) takes that revert
// back, and its trial runs on. A trial whose revert can't be owed then leaves
// the journal alone, deciding nothing of the Wi-Fi this boot. *rolled_back: a
// journal was (or may still be) open; true if the old setup is back.
static bool recover_cut_resetup(bool *rolled_back) {
    config_journal_t journal = config_reprovision_state();
    *rolled_back = journal != CONFIG_JOURNAL_CLOSED;
    if (journal == CONFIG_JOURNAL_UNKNOWN) {
        char trial[WIFI_KNOWN_SSID_MAX + 1];
        bool owed_before = wifi_known_trial_revert_owed();
        bool owed = wifi_known_trial_owe_revert();
        if (!owed && wifi_known_trial_ssid(trial, sizeof(trial))) {
            s_trial_undecided = true;
            return false;
        }
        config_recover_t recovered = config_reprovision_recover();
        if (recovered == CONFIG_RECOVER_RESTORED) {
            (void)put_back_cut_resetup_wifi(true);   // owed already: a revert that doesn't hold stays so
            return true;
        }
        if (recovered == CONFIG_RECOVER_NONE) {
            *rolled_back = false;
            if (owed && !owed_before) (void)wifi_known_trial_owe_clear();
        }   // else still open (the old setup kept aside): its revert stays owed
        return false;
    }
    if (!put_back_cut_resetup_wifi(journal == CONFIG_JOURNAL_OPEN)) return false;
    return config_reprovision_recover() == CONFIG_RECOVER_RESTORED;
}
#endif

// The heartbeat runs at once as a connection gets its address (wifi_mgr's
// event loop, so only a semaphore given): a join of the network on trial is
// counted then (wifi_trial_count()), not up to a pause later.
#if CONFIG_MUSE_ENABLED
static void heartbeat_wake(void) {
    if (s_muse_joined) xSemaphoreGive(s_muse_joined);
}
#else
static SemaphoreHandle_t s_heartbeat_wake;   // Link's pause

static void heartbeat_wake(void) {
    if (s_heartbeat_wake) xSemaphoreGive(s_heartbeat_wake);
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
    // Typed in by the person (Settings, the console): a password is a secured
    // network (WPA3 if it was saved so, or a scan heard it so); none an open
    // one, or OWE where it was saved so or a scan (the picker's) heard it so.
    const char *pass = password ? password : "";
    bool saved_there = false;
    wifi_known_auth_t saved = WIFI_KNOWN_AUTH_UNKNOWN;
    if (!wifi_known_lookup(ssid, &saved_there, &saved)) {
        ESP_LOGW(TAG, "the saved Wi-Fi networks can't be read: not saving another");
        return;
    }
    // None for a network saved as secured (WPA2, WPA3) keeps its saved password and kind: picked again from a scan
    // (where an open access point showing its name lists as saved too) or typed without one, it never becomes an open
    // network any access point with that name could answer as, and a password that can't be read saves nothing.
    // Saving it open takes forgetting it first. One saved with a kind this build can't name (never joined) is left as
    // it is: neither open nor a guessed kind with its password; a password given saves it anew.
    if (!pass[0] && saved_there && saved == WIFI_KNOWN_AUTH_UNKNOWN) {
        ESP_LOGW(TAG, "a saved network of a kind this build can't name: not changed without a password");
        return;
    }
    bool secured = saved == WIFI_KNOWN_AUTH_PSK || saved == WIFI_KNOWN_AUTH_SAE;
    char kept[WIFI_KNOWN_PASS_MAX + 1] = "";
    if (!pass[0] && saved_there && secured) {
        // The whole list, read whole (wifi_known_snapshot(): none when part of it can't be read), so an entry whose
        // password's read failed never passes for one saved without a password.
        wifi_known_list_t *list = wifi_known_snapshot();
        bool listed = false;   // the lookup found it: a list without it can't say its password
        for (int i = 0; list && i < list->count && !listed; i++) {
            listed = !strcmp(list->nets[i].ssid, ssid);
            if (listed) snprintf(kept, sizeof(kept), "%s", list->nets[i].password);
        }
        wifi_known_drop(list);
        if (!listed || !kept[0]) {
            ESP_LOGW(TAG, "a saved secured network's password can't be read: not saving it open");
            return;
        }
        pass = kept;
    }
    wifi_known_auth_t heard = wifi_mgr_heard_network_auth(ssid, pass[0] != '\0');
    wifi_known_auth_t kind = kept[0] ? saved   // its saved kind too: what a scan heard under its name never changes it
                             : pass[0] ? (saved == WIFI_KNOWN_AUTH_SAE || heard == WIFI_KNOWN_AUTH_SAE
                                            ? WIFI_KNOWN_AUTH_SAE : WIFI_KNOWN_AUTH_PSK)
                             : saved == WIFI_KNOWN_AUTH_OWE || heard == WIFI_KNOWN_AUTH_OWE ? WIFI_KNOWN_AUTH_OWE
                             : WIFI_KNOWN_AUTH_OPEN;
    // Hidden as the person says; else a saved network keeps what's known of
    // it (whether it's hidden may not be: a re-entry never makes a hidden one
    // visible), and a new one's isn't known until the access point its join
    // takes broadcasts the name (join_saved_network()): another one showing
    // the name in a scan says nothing of a hidden one under it.
    int visibility = hidden ? 1 : saved_there ? -1 : WIFI_KNOWN_HIDDEN_UNKNOWN;
    bool remembered = wifi_known_remember(ssid, pass, kind, visibility);
    mbedtls_platform_zeroize(kept, sizeof(kept));
    if (!remembered) {
        ESP_LOGW(TAG, "failed to save wifi network");
    } else {
        // The person's own change ends a trial: a revert never undoes it.
        (void)wifi_known_trial_end();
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
        // From the attempt's end: in an outage the attempt itself (fetch
        // timeouts) outlasts the wait, and the next heartbeat would retry at once.
        int64_t wait = jittered_us(backoff);
        ESP_LOGW(TAG, "no VM session; retrying in %llds", (long long)(wait / 1000000));
        next_try = esp_timer_get_time() + wait;
        backoff = backoff * 2 > MUSE_VM_RETRY_MAX_US ? MUSE_VM_RETRY_MAX_US : backoff * 2;
    }
}

// The heartbeat's pause, cut short once Muse joins Wi-Fi so the VM session
// starts at once (and as any connection gets its address: heartbeat_wake()).
// Napping off Wi-Fi, there's nothing for the heartbeat to do, and each tick
// wakes the CPU.
static void muse_heartbeat_pause(void) {
#if CONFIG_MUSE_PIXEL_AVATAR
    int remaining=s_muse_napping?60000:5000;
    while(remaining>0) {
        /* Seconds only until the pixel worker has started: then the whole pause. */
        int slice=muse_pixel_avatar_poll() && remaining>1000?1000:remaining;
        if(xSemaphoreTake(s_muse_joined,pdMS_TO_TICKS(slice))==pdTRUE)break;
        remaining-=slice;
    }
#else
    xSemaphoreTake(s_muse_joined, pdMS_TO_TICKS(s_muse_napping ? 60000 : 5000));
#endif
}

app_wifi_join_t app_wifi_join_saved(int timeout_ms, bool first_only) {
    // Not while setup waits for the gate: it would only be cancelled.
    if (atomic_load(&s_join_cancels) > 0) return APP_WIFI_BUSY;
    if (!operation_gate_take(0, "Muse Wi-Fi connect")) return APP_WIFI_BUSY;
    atomic_store(&s_background_join, true);   // setup may cancel it (provision_gate_take())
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
    atomic_store(&s_background_join, false);
    operation_gate_give();
    return result;
}

int64_t app_wifi_none_nearby_at(void) {
    return s_none_nearby_us;
}

bool app_setup_gate_take(int wait_ms) {
    return operation_gate_take(pdMS_TO_TICKS(wait_ms), "Muse phone setup write");
}

// The Wi-Fi keeper's take, without the blocked warning: it retries every second and logs the wait once itself.
bool app_setup_gate_try(void) {
    return operation_gate_try();
}

void app_setup_gate_give(void) {
    operation_gate_give();
}

unsigned app_setup_generation(void) {
    return atomic_load_explicit(&s_setup_gen, memory_order_acquire);
}

static void leave_wifi_locked(void) {
    s_muse_resume_vm = s_muse_resume_vm || noise_ctrl_is_running();
    disconnect_vm_transports();
    wifi_mgr_disconnect();
    s_muse_napping = true;
}

bool app_wifi_nap(void) {
    if (!operation_gate_take(0, "Muse Wi-Fi nap")) return false;
    leave_wifi_locked();
    operation_gate_give();
    return true;
}

#if CONFIG_MUSE_WIFI_PORTAL
void app_portal_leave_wifi(void) {
    leave_wifi_locked();
}

muse_portal_state_t app_portal_try_wifi(const char *ssid, const char *password, int timeout_ms) {
    bool known;
    wifi_known_auth_t saved;
    if (!wifi_known_lookup(ssid, &known, &saved)) return PORTAL_STORAGE;
    wifi_known_auth_t heard = wifi_mgr_heard_network_auth(ssid, *password != 0);
    // As the keyboard's entry (app_wifi_set_credentials): no password never
    // replaces a saved password-protected network, and leaves one saved with a
    // kind this build can't name (never joined) as it is, neither open nor a
    // guessed kind. A password given saves it anew.
    if (!*password && known &&
        (saved == WIFI_KNOWN_AUTH_PSK || saved == WIFI_KNOWN_AUTH_SAE || saved == WIFI_KNOWN_AUTH_UNKNOWN))
        return PORTAL_FAILED;
    wifi_known_auth_t auth = *password
        ? (saved == WIFI_KNOWN_AUTH_SAE || heard == WIFI_KNOWN_AUTH_SAE ? WIFI_KNOWN_AUTH_SAE : WIFI_KNOWN_AUTH_PSK)
        : (saved == WIFI_KNOWN_AUTH_OWE || heard == WIFI_KNOWN_AUTH_OWE ? WIFI_KNOWN_AUTH_OWE : WIFI_KNOWN_AUTH_OPEN);
    if (muse_portal_cancelled()) return PORTAL_CANCELLED;
    // Verify association and DHCP before changing NVS. The setup gate keeps
    // normal joins, reset and BLE provisioning out until the trial finishes.
    if (!wifi_mgr_connect(ssid, password, auth, timeout_ms)) {
        wifi_mgr_disconnect();
        return PORTAL_FAILED;
    }
    if (muse_portal_cancelled()) {
        wifi_mgr_disconnect();
        return PORTAL_CANCELLED;
    }
    if (!remember_joined_wifi(ssid, password, joined_kind(ssid, auth))) {
        wifi_mgr_disconnect();
        return PORTAL_STORAGE;
    }
    (void)wifi_known_trial_end();
    persist_connected_wifi_channel();
    s_muse_napping = false;
    ui_set_wifi(ssid);
    ui_set_status("wifi_connected");
    if (config_is_provisioned()) xSemaphoreGive(s_muse_joined);
    return PORTAL_SAVED;
}
#endif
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
    char *host;
    size_t host_cap;
    muse_device_auth_t *auth;
    bool ok;
    TaskHandle_t waiter;
} vm_credentials_request_t;

// Muse's sessions on the paired VM authenticate like the device's control session:
// a keyed device hands over its device key so Muse runs the device-key
// handshake, never the keyless one.
static void load_muse_device_auth(config_device_key_state_t binding,
                                  muse_device_auth_t *auth) {
    *auth = (muse_device_auth_t){ .mode = MUSE_DEVICE_AUTH_KEYLESS };
    if (binding == CONFIG_DEVICE_KEY_ABSENT) return;
    device_vm_kind_t kind = DEVICE_VM_KIND_NONE;
    char vm_id[DEVICE_KEY_VM_ID_MAX + 1];
    if (binding == CONFIG_DEVICE_KEY_PRESENT
        && config_get_device_key(auth->key)
        && config_get_device_key_id(auth->key_id)
        && config_get_bound_vm(vm_id, sizeof(vm_id), &kind, NULL)
        && (kind == DEVICE_VM_KIND_STANDARD
            || (kind == DEVICE_VM_KIND_ATTESTED && noise_ctrl_attestation_supported()))) {
        auth->mode = MUSE_DEVICE_AUTH_KEYED;
        auth->attested = kind == DEVICE_VM_KIND_ATTESTED;
        return;
    }
    device_key_wipe(auth, sizeof(*auth));
    auth->mode = MUSE_DEVICE_AUTH_UNUSABLE;
}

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
static void vm_credentials_task(void *arg) {
    vm_credentials_request_t *req = arg;
    if (config_is_provisioned() && operation_gate_take(pdMS_TO_TICKS(15000), "Muse VM lookup")) {
        vm_info_t vms[VM_API_MAX_VMS];
        char bound_vm_id[DEVICE_KEY_VM_ID_MAX + 1];
        config_device_key_state_t binding =
            load_vm_binding(bound_vm_id, sizeof(bound_vm_id));
        load_muse_device_auth(binding, req->auth);
        if (req->auth->mode == MUSE_DEVICE_AUTH_UNUSABLE) {
            binding = CONFIG_DEVICE_KEY_UNUSABLE;
        }
        int count = binding == CONFIG_DEVICE_KEY_UNUSABLE
                    ? 0 : fetch_vms_with_refresh_with_gate_held(vms, VM_API_MAX_VMS);
        if (count > 0) {
            const vm_info_t *target = NULL;
            if (binding == CONFIG_DEVICE_KEY_PRESENT) {
                // The bound VM only, and only when it is the one asked for.
                target = vm_find_bound(vms, count, bound_vm_id);
                if (target && req->want_vm && req->want_vm[0]
                    && !vm_entry_has_id(target, req->want_vm)) {
                    target = NULL;
                }
            } else {
                if (req->want_vm && req->want_vm[0]) {
                    target = find_vm_by_id(vms, count, req->want_vm);
                }
                if (!target) {
                    // The VM Link connects to (connect_preferred_vm_with_gate_held()).
                    char picked_url[256], setup_vm_id[DEVICE_KEY_VM_ID_MAX + 1];
                    load_unbound_vm_choice(picked_url, sizeof(picked_url),
                                           setup_vm_id, sizeof(setup_vm_id));
                    target = vm_select_unbound(vms, count, picked_url, setup_vm_id);
                }
            }
            const char *token = NULL;
            // The host with the token, under the gate that provisioning holds
            // while it changes the host.
            if (target && noise_ctrl_get_host(req->host, req->host_cap)
                && vm_connect_params(target, req->vm_id, req->id_cap, &token)) {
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

bool app_vm_credentials(const char *want_vm, char *vm_id, size_t id_cap,
                              char *vm_name, size_t name_cap, char **vm_token,
                              char *host, size_t host_cap, muse_device_auth_t *auth) {
    *auth = (muse_device_auth_t){ .mode = MUSE_DEVICE_AUTH_KEYLESS };
    // No NVS read here: the caller (Muse chat) may run on a PSRAM stack, and a
    // flash read there asserts on boards that disable the cache for it (Voice
    // PE). vm_credentials_task checks config_is_provisioned() on its own stack.
    vm_credentials_request_t req = {
        .want_vm = want_vm, .vm_id = vm_id, .id_cap = id_cap,
        .vm_name = vm_name, .name_cap = name_cap, .host = host, .host_cap = host_cap,
        .auth = auth, .waiter = xTaskGetCurrentTaskHandle(),
    };
    if (helper_task_create(vm_credentials_task, "muse_vm", 8192, &req, 4, NULL) != pdPASS) {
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

bool app_confirm_pairing_press(uint32_t up_seq, bool talk_key) {
    factory_test_on_button_press();
    bool shown = prompt_shown();
    bool waiting = link_pairing_confirmation_required();
    if ((!shown && !waiting) || !ble_server_has_connection()) {
        return false;
    }
    if (talk_press_dismisses(talk_key)) {
        uint32_t press_session = link_pairing_dismiss_session(up_seq);   // only a press begun under the prompt, a
        if (!press_session) {                                             // takeover's hello still answered included
            ESP_LOGI(TAG, "talk press on the re-setup prompt began before it: nothing dismissed, press again");
            return true;
        }
        ESP_LOGI(TAG, "talk press on the re-setup prompt: dismissed (the talk key never confirms a re-setup)");
        dismiss_pairing_prompt(press_session);
        return true;
    }
    if (!shown || !waiting) {
        // The prompt isn't on show yet, or a takeover's hello is still being answered: the press is the prompt's,
        // and it confirms nothing.
        ESP_LOGI(TAG, "talk press didn't confirm (the prompt isn't on show, or its new hello is being answered)");
        return true;
    }
    uint32_t session_generation = link_pairing_confirm_active_session(up_seq);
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
    reset_setup_from_control("Muse menu reset", SETUP_RESET_UNPAIR);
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
    bool erased = reset_setup_checked("token proof clear", SETUP_RESET_UNPAIR, &setup_gen,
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

static led_state_t led_state_for_device_auth(noise_device_key_auth_result_t result) {
    switch (result) {
        case NOISE_DEVICE_KEY_AUTH_KEY_UNKNOWN:
        case NOISE_DEVICE_KEY_AUTH_KEY_REVOKED:
        case NOISE_DEVICE_KEY_AUTH_KEY_UNUSABLE:
            return LED_STATE_DEVICE_RELINK_NEEDED;
        case NOISE_DEVICE_KEY_AUTH_STORE_LOCKED:
            return LED_STATE_DEVICE_WAITING_UNLOCK;
        case NOISE_DEVICE_KEY_AUTH_REJECTED:
            return LED_STATE_DEVICE_REJECTED;
        case NOISE_DEVICE_KEY_AUTH_UNAVAILABLE:
            return LED_STATE_DEVICE_AUTH_UNAVAILABLE;
        case NOISE_DEVICE_KEY_AUTH_VM_PROOF_MISMATCH:
        case NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID:
            return LED_STATE_VM_PROOF_MISMATCH;
        case NOISE_DEVICE_KEY_AUTH_ATTESTATION_FAILED:
            return LED_STATE_ATTESTATION_FAILED;
        case NOISE_DEVICE_KEY_AUTH_TIME_UNTRUSTED:
            // Waiting for SNTP: still coming up.
            return LED_STATE_AUTH_OK;
        default:
            return LED_STATE_ERROR;
    }
}

// When the next 4403-driven VM credential refresh may run, and the gap after
// it. A refresh restarts the session task at once, skipping its 4403 backoff,
// and a fetch_vms that succeeds clears schedule_vm_auth_refresh()'s floor, so
// without this pacing a VM that keeps refusing the device would be redialled
// (and, if it attests, made to produce evidence) every few seconds. Session-task
// status callbacks only.
static int64_t s_device_rejected_refresh_at_us = 0;
static int64_t s_device_rejected_refresh_gap_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;

static void reset_device_rejected_refresh(void) {
    s_device_rejected_refresh_at_us = 0;
    s_device_rejected_refresh_gap_us = VM_AUTH_REFRESH_RETRY_INTERVAL_US;
}

// 4403 also covers a stale bearer, which fresh VM credentials fix: refresh on
// the first refusal, then at most once per 1m/2m/4m/.../30m until a session
// comes up.
static void refresh_after_device_rejection(void) {
    int64_t now = esp_timer_get_time();
    if (s_device_rejected_refresh_at_us && now < s_device_rejected_refresh_at_us) {
        ESP_LOGI(TAG, "device rejected again; next VM credential refresh in %llds",
                 (long long)((s_device_rejected_refresh_at_us - now) / 1000000));
        return;
    }
    s_device_rejected_refresh_at_us = now + s_device_rejected_refresh_gap_us;
    s_device_rejected_refresh_gap_us =
        s_device_rejected_refresh_gap_us >= VM_AUTH_REFRESH_MAX_INTERVAL_US / 2
            ? VM_AUTH_REFRESH_MAX_INTERVAL_US
            : s_device_rejected_refresh_gap_us * 2;
    schedule_vm_auth_refresh();
}

// A device-key session failed. Close codes and msg2 are unauthenticated, so
// this never erases the device key or its VM binding: the
// session task retries with a per-result backoff and only the LED changes.
static void on_device_auth_failure(noise_device_key_auth_result_t result) {
    strcpy(s_ui_ws, "down");
    strcpy(s_ui_raw, "down");
    tunnel_netif_set_link(false);
    led_status_set_state(led_state_for_device_auth(result));
    ESP_LOGW(TAG, "device-key session failed: %s",
             noise_device_key_auth_result_name(result));
    if (result == NOISE_DEVICE_KEY_AUTH_REJECTED) refresh_after_device_rejection();
}

// Counted as running (note_reset_running) from before its start until it has tried.
static void ws_unpaired_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(300));
    if (!reset_setup_from_control("server unpair (node.unpaired)", SETUP_RESET_UNPAIR)) {
        atomic_store_explicit(&s_unpair_pending, true, memory_order_release);   // not erased: the app task tries again
    }
    note_reset_running(-1);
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
    note_reset_running(1);
    if (xTaskCreate(ws_unpaired_task, "ws_unpair", 4096, NULL, 4, NULL) != pdPASS) {
        // On the session's task: a reset inline would wait for that task.
        ESP_LOGE(TAG, "server unpair worker unavailable; deferring reset");
        atomic_store_explicit(&s_unpair_pending, true, memory_order_release);   // an unpair, its Wi-Fi with it
        note_reset_running(-1);
    }
}
#endif

static void on_ws_control_status(const char *status) {
    // A server unpair counts as running from here, before anything that can
    // wait (the BLE status below), until its worker has tried it.
    bool unpaired = strcmp(status, "ws_unpaired") == 0;
    if (unpaired) note_reset_running(1);
    ble_server_send_status(status);
    ui_set_status(status);
    if (strcmp(status, "ws_connected") == 0) {
        strcpy(s_ui_ws, "up");
        ESP_LOGI(TAG, "control WebSocket connected");
        reset_device_rejected_refresh();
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
            note_reset_running(-1);
        }
    } else if (strcmp(status, "ws_auth_failed") == 0
               || strcmp(status, "ws_refresh_needed") == 0) {
        strcpy(s_ui_ws, "down");
        strcpy(s_ui_raw, "down");
        led_status_set_state(LED_STATE_WS_DISCONNECTED);
        tunnel_netif_set_link(false);
        ESP_LOGW(TAG, "control WebSocket needs fresh VM credentials: %s", status);
        schedule_vm_auth_refresh();
    } else {
        noise_device_key_auth_result_t device = noise_device_key_auth_from_ws_status(status);
        if (device != NOISE_DEVICE_KEY_AUTH_OK) on_device_auth_failure(device);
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
                atomic_store(&s_ota_pending_verify, false);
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
    // BLE setup commits the image before it stores credentials, holding the
    // operation gate; wait out a setup in progress so the rollback cannot
    // land between the two.
    bool gate = atomic_load(&s_ota_pending_verify)
                && operation_gate_take(portMAX_DELAY, "OTA rollback");
    if (atomic_load(&s_ota_pending_verify)) {
        ESP_LOGE(TAG, "OTA verify timed out; rolling back to previous firmware");
        ota_verify_forget();
        stack_monitor_record(NULL);
        esp_ota_mark_app_invalid_rollback_and_reboot();
        // Only returns when there is no valid partition to revert to.
        ESP_LOGE(TAG, "rollback failed: no valid partition to revert to");
    } else {
        ESP_LOGW(TAG, "control WS did not come up within the OTA verify window");
    }
    if (gate) operation_gate_give();
    stack_monitor_record(NULL);
    vTaskDelete(NULL);
}

#if CONFIG_HOMEHUB_OTA_BOOT
// Joins Wi-Fi for the boot a remote update restarted into (ota.h), which runs
// the update with nothing else started.
static bool join_wifi_for_ota_boot(void) {
    ESP_LOGI(TAG, "OTA boot: joining wifi for the requested update");
    led_status_set_state(LED_STATE_WIFI_CONNECTING);
    bool joined;
    if (CONFIG_HOMEHUB_WIFI_SSID[0]) {
        restore_wifi_channel_hint(CONFIG_HOMEHUB_WIFI_SSID);
        joined = wifi_mgr_connect(CONFIG_HOMEHUB_WIFI_SSID, CONFIG_HOMEHUB_WIFI_PASSWORD,
                                  BUILT_IN_WIFI_AUTH, WIFI_CONNECT_TIMEOUT_MS);
    } else {
        char ssid[WIFI_KNOWN_SSID_MAX + 1] = {0};
        joined = join_saved_networks(WIFI_CONNECT_TIMEOUT_MS, JOIN_ANY, true, ssid)
                 == APP_WIFI_JOINED;
    }
    heap_snapshot("OTA boot");
    return joined;
}
#endif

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

    // Set up means the setup marker, the proof key and the node id, all
    // committed by token-only provisioning. Anything less (a power cut
    // midway, a setup from Wi-Fi firmware, which left no key, or one from
    // before ids were stored, whose tokens are another id's: identity.h)
    // can't pass the token proof or would go by the wrong id, so start over.
    // A marker that can't be read decides nothing: the setup is held (boot_setup_reading()).
    bool setup_complete = boot_setup_reading() == CONFIG_SETUP_DONE;
    config_key_lookup_t key = config_key_lookup("mg_proof_k");
    bool have_key = key == CONFIG_KEY_FOUND;
    bool no_id = !identity_unstored_id_usable() && config_key_lookup("node_id") == CONFIG_KEY_NOT_FOUND;
    bool partial = setup_complete
        ? key == CONFIG_KEY_NOT_FOUND || no_id   // a read error never clears an owner's setup
        : !config_setup_held() && (have_key || config_is_provisioned() || config_wifi_skipped());   // held: kept
    if (partial) {
        ESP_LOGW(TAG, "partial gadget setup at boot (setup=%d key=%d id=%d); clearing for a fresh setup",
                 setup_complete, have_key, !no_id);
        if (setup_complete) {   // it had an owner: app_run()'s decision, for either missing field
            // Unpaired, or unset for this boot only (NVS keeps the setup for the next).
            setup_complete = unusable_setup_at_boot(no_id ? "set up with no node id" : "set up with no proof key")
                                    == UNUSABLE_SETUP_KEPT;
        } else if (!config_unpair()) {
            ESP_LOGE(TAG, "partial setup deletion could not be verified");
        }
        mg_glue_setup_changed();
    }
    boot_finish_late(setup_complete);
    s_setup_stage = setup_complete ? "done" : "idle";
    ui_set_ble("musegadgets");
    // Link's Wi-Fi setup paths stay out of this build (on_provision is token-only).
    (void)on_wifi_scan;
    (void)on_ble_ota;
    (void)accept_pairing_credentials;
    (void)complete_setup_and_stop_ble;
    (void)remember_joined_wifi;
    (void)save_setup_wifi;
    (void)put_back_setup_wifi;
    // Nor its VM commands (on_ws_command): the phone picks the VM.
    (void)list_vms_command;
    (void)json_strdup_string;
    (void)set_vm_with_gate_held;
    (void)reset_default_vm_with_gate_held;
    (void)forget_vm_session;   // nor a Wi-Fi VM session to forget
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
        if (open_setup_window("boot: not set up")) {
            ESP_LOGI(TAG, "BLE setup advertising; press the button to confirm pairing");
        }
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
        run_deferred_resets();
        gadget_clear_poll();
        vTaskDelay(pdMS_TO_TICKS(1000));
        muse_bootguard_tick_reachable();   // stays reachable, not only becomes reachable
        mg_face_tick();   // the avatar face's worker, only while it has work (mg_face.h)
#if CONFIG_MUSE_PIXEL_AVATAR
        muse_pixel_avatar_poll();   // its worker's retry and an open upload's expiry (no LVGL timer runs during video)
#endif
        if (tick == 5) muse_boot_marks_log("link.main");   /* after slow log captures attach */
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
    bool setup_complete = boot_setup_reading() == CONFIG_SETUP_DONE;   // held if it can't be read, as at any boot
    boot_finish_late(setup_complete);   // before a setup here can take the gadget: no old bonds or lock for it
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
#if CONFIG_MUSE_BOARD_WXM_WG1200
    wxm_boot_guard_init();
#endif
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
    // Finish the owner's durable reset before anything can cache credentials or
    // start radios (and before a re-provisioning journal could restore what it
    // erases). Storage faults stay offline and retry without a reboot loop;
    // an empty namespace is a normal first boot, not a reset/read failure.
    while (!resume_owner_reset_at_boot()) {
        ESP_LOGE(TAG, "owner reset storage unavailable; keeping networking and setup stopped");
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    muse_boot_mark("nvs");
#if !CONFIG_MUSE_GADGET_BLE_STANDALONE
    // The connectivity history saved while offline. A BLE-only gadget's session runs over the phone and its loop
    // has no heartbeat to save it from: its history stays in RAM, an earlier image's saved copy unread.
    link_events_restore();
    config_store_set_make_room(link_events_make_room);   // the history gives a setting its room
#endif
    owner_data_resume();   // the last owner's partitions, if a restart or power cut stopped their wipe
    wifi_known_init();
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    // A re-provisioning cut short by a power loss left the old setup aside:
    // put it back before anything reads the setup (with its clips).
    // A failed restore leaves the marker, so boot erases the clips.
    bool rolled_back;
    (void)recover_cut_resetup(&rolled_back);
    // Then an owner change whose cleanup a power cut stopped (OWNER_WIPE_KEY), and its clips' mark (below): read once
    // the journal is put back, and owed when that recovery says they count (config_reprovision_marks_count()): it
    // found no journal open, or put back a token update's, which leaves an earlier owner change's marks. Not after it
    // put a re-setup back (its rollback erased the marks its commit wrote, verified, and none begins beside owed ones),
    // so a read of them that fails then never wipes the owner kept; nor while a journal is still open or unread: any
    // mark stays for a boot that can tell. Its own answer, never the journal read again.
    bool marks_count = config_reprovision_marks_count();
    config_key_lookup_t wipe_mark = marks_count ? config_key_lookup(OWNER_WIPE_KEY) : CONFIG_KEY_NOT_FOUND;
    if (wipe_mark == CONFIG_KEY_LOOKUP_ERROR) wipe_mark = config_key_lookup(OWNER_WIPE_KEY);   // a read that failed: again
    if (wipe_mark != CONFIG_KEY_NOT_FOUND) {   // a mark it still can't read is owed
        // Now, before Wi-Fi, BLE or SAFE mode let anyone use the gadget: the cleanup's mark retires once the passcode
        // store is clean too (owner_wipe_retire(), retried by the tick loops once Muse is up).
        s_owner_wipe_due = true;
        owner_wipe_replay();
    }
    muse_boot_mark("reprovision");   /* flash work before BLE: its own mark in the boot's marks line */
#endif

#if CONFIG_ESP_HOSTED_ENABLED
    wifi_mgr_init();   /* identity_init() reads the STA MAC from the coprocessor */
#endif
    identity_init();
    muse_boot_mark("identity");
    // Before any join: the trial's clock, and what counts its network's joins
    // and answers as they come (wifi_trial_tick()).
    s_trial_clock_lock = xSemaphoreCreateMutex();
#if !CONFIG_MUSE_ENABLED
    s_heartbeat_wake = xSemaphoreCreateBinary();
#endif
    vm_api_on_answer(wifi_mgr_note_answer);   // an answer over a network on trial keeps it (wifi_trial_tick())
    muse_restart_set_drain(token_rotation_drain);   // planned restarts wait for a token refresh under way
    wifi_mgr_on_link_up(heartbeat_wake);
#if CONFIG_MUSE_ENABLED
    muse_glue_storage_ready();
#endif
#if CONFIG_MUSE_GADGET_BLE_AUDIO
    mg_glue_start();
    // A setup committed but cut short before the last owner's clips went:
    // they go now, before Bluetooth starts. Only once it's known committed
    // (its recovery above says the marks count): with one open, or unread, the
    // mark may be a setup's that never committed, and the clips its owner's
    // still; after a re-setup put back, none is left to read.
    config_key_lookup_t clips_mark = marks_count ? config_key_lookup("mg_q_forget") : CONFIG_KEY_NOT_FOUND;
    if (clips_mark == CONFIG_KEY_LOOKUP_ERROR) clips_mark = config_key_lookup("mg_q_forget");   // failed: again
    if (clips_mark != CONFIG_KEY_NOT_FOUND   // a mark it still can't read is owed, as the wipe's above
        && mg_glue_queue_forget("setup commit cut short")) {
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
    daily_wake_boot();   // why it woke, before the panel decides whether to redraw
    vm_api_set_sdk_token(identity_sdk_token());
#if CONFIG_GADGET_SDK_TOKEN_CONSOLE && !CONFIG_MUSE_ENABLED
    // Muse boards' own console takes the command (muse_glue_start).
    sdk_token_console_start();
#endif
#if CONFIG_HOMEHUB_PAIR_CONFIRM_CONSOLE
    pair_confirm_console_start();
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
#if CONFIG_HOMEHUB_DEVICE_KEY_AUTH
    // SNTP plus the NVS time floor, for attestation checks.
    noise_device_key_time_init();
#endif

#if CONFIG_HOMEHUB_OTA_BOOT
    // A remote update restarted the device to run here, before the control
    // session, BLE or the tunnel take any memory. Does not return.
    if (ota_boot_requested()) ota_boot_run(join_wifi_for_ota_boot);
#endif

    noise_ctrl_init(identity_node_id(), identity_ble_name(), on_ws_control_status);
    noise_ctrl_set_command_cb(on_ws_command);
    noise_ctrl_set_agent_name_cb(led_status_set_title);
    noise_ctrl_set_vm_unreachable_cb(on_vm_unreachable);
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
            atomic_store(&s_ota_pending_verify, ota_verify_recorded_for_running());
#else
            atomic_store(&s_ota_pending_verify, true);
#endif
            ESP_LOGW(TAG, "running a PENDING_VERIFY OTA image (%s); awaiting health check",
                     atomic_load(&s_ota_pending_verify) ? "a Wi-Fi OTA"
                                                        : "a Bluetooth update, kept at its own mark");
        } else if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
            ESP_LOGI(TAG, "PENDING_VERIFY image installed by Vibe Mode; marked valid");
        }
    }
    if (!atomic_load(&s_ota_pending_verify)) {
        ota_verify_forget();   // an update that never booted
    }
    xTaskCreate(ota_verify_task, "ota_verify", 4096, NULL, 4, NULL);

    // A setup marker that can't be read is neither set up nor unset: the boot holds the setup (boot_setup_reading()).
    bool setup_complete = boot_setup_reading() == CONFIG_SETUP_DONE;
    bool provisioned = config_is_provisioned();
    // A saved network that can't be read (boot_key()) is taken as there: no decision below clears a setup for it (nor
    // marks a pair from before the marker set up on it: below).
    char probe_ssid[33];
    config_key_lookup_t ssid_entry = boot_key("ssid", probe_ssid, sizeof(probe_ssid));
    bool have_wifi = (ssid_entry == CONFIG_KEY_FOUND && probe_ssid[0]) || ssid_entry == CONFIG_KEY_LOOKUP_ERROR;
    bool credentials_absent = setup_complete && !provisioned
        && config_key_lookup("access_token") == CONFIG_KEY_NOT_FOUND
        && config_key_lookup("auth_token") == CONFIG_KEY_NOT_FOUND;
    // None of the cleanups below is an owner reset, so the device key stays
    // until the next pairing replaces it. Saved Wi-Fi stays with a setup cut
    // short (the setup's network) and goes with an unpair finished here
    // (config_unpair(), as every unpair).
    // A gadget's token-only setup skipped Wi-Fi on purpose (written before its
    // tokens, so a partial one never looks like a Wi-Fi pair).
    // Read once as there, absent or neither (boot_key()): a mark that can't be read never unpairs a token-only setup
    // for having no network (SETUP_BOOT_CLEAR_NO_WIFI).
    char skip[8];
    config_key_lookup_t skip_entry = boot_key("setup_wifi", skip, sizeof(skip));
    bool wifi_skipped = skip_entry == CONFIG_KEY_FOUND && !strcmp(skip, "skipped");
    // A Wi-Fi setup's staged mark that can't be read: the pair is neither promoted (it may be staged) nor cleared (it
    // may be a pair from older firmware); the next boot reads the mark again.
    config_key_lookup_t staged = config_key_lookup(SETUP_STAGED_KEY);
    // A Wi-Fi setup cut short once its commit began (its mark says "commit": commit_setup()): what was set by hand
    // was going, so the setup is finished here, never dropped. Not finished (a failed erase), or a mark whose value
    // can't be read, it's neither finished nor dropped; the next boot tries again.
    bool commit_owed = false;
    // A staged mark beside the setup marker: a Wi-Fi setup staged over a last owner's setup it never unpaired, and
    // was cut before its commit (setup_boot.h). One whose commit began ("commit") is that commit cut between the
    // marker and the mark's erase: committed, the marker wins.
    bool staged_over_owner = false;
#if !CONFIG_MUSE_GADGET_BLE_AUDIO
    if (!config_setup_held() && staged == CONFIG_KEY_FOUND) {   // never on a held setup
        char mark[8] = {0};
        bool committing = !config_get_str(SETUP_STAGED_KEY, mark, sizeof(mark)) || !strcmp(mark, SETUP_STAGED_COMMITTING);
        commit_owed = !setup_complete && committing;
        staged_over_owner = setup_complete && !committing;
        if (commit_owed && !strcmp(mark, SETUP_STAGED_COMMITTING)) {
            ESP_LOGW(TAG, "a setup's commit was cut short; finishing it");
            if (finish_staged_commit("a setup's commit cut short")) {
                // Its wipe closed the avatar's files until a restart (owner_data_restart_owed()), as the setup's own
                // restart would have taken them: the restart now, before anyone uses the gadget (as
                // boot_forget_owner() does). It boots set up.
                if (owner_data_restart_owed()) restart_after_setup_reset();
                setup_complete = true;
                commit_owed = false;
                staged = config_key_lookup(SETUP_STAGED_KEY);
            }
        }
    }
#endif
    setup_boot_action_t boot_action = setup_boot_action(setup_complete, provisioned, have_wifi, credentials_absent,
                                                        CONFIG_HOMEHUB_WIFI_SSID[0] != '\0', WIFI_WITHOUT_PAIRING,
                                                        atomic_load(&s_ota_pending_verify), wifi_skipped, GADGET_PROOF,
                                                        setup_complete ? staged_over_owner
                                                                       : staged == CONFIG_KEY_FOUND && !commit_owed);
    if (staged == CONFIG_KEY_LOOKUP_ERROR && boot_action == SETUP_BOOT_MARK_COMPLETE) boot_action = SETUP_BOOT_KEEP;
    // A held setup (boot_setup_reading()) decides nothing: no clear runs on it (its store refuses one anyway).
    if (config_setup_held()) boot_action = SETUP_BOOT_KEEP;
    // Nor is a pair from before the marker taken as set up on a network that didn't read (the dev override's tokens
    // need none): no marker is written on a read that didn't happen (with tokens from before node ids, being set up
    // would unpair it whole below, its owner's data with it). Held instead, as an unreadable marker is (config_hold_setup():
    // its tokens withheld, no first setup over the pair it keeps); the next boot reads the network again.
    if (ssid_entry == CONFIG_KEY_LOOKUP_ERROR && CONFIG_HOMEHUB_WIFI_SSID[0] == '\0'
        && boot_action == SETUP_BOOT_MARK_COMPLETE) {
        ESP_LOGW(TAG, "a pair from before the setup marker, its saved network unreadable at boot; held for the next boot");
        config_hold_setup();
        provisioned = false;
        boot_action = SETUP_BOOT_KEEP;
    }
    if (commit_owed) boot_action = SETUP_BOOT_KEEP;   // its tokens stay unused until it's finished (below)
    // Read once for every decision below, so each decides the same scope (the whole setup when the proof key is gone);
    // a proof key that can't be read can't tell that scope, and nothing goes on it.
    config_key_lookup_t proof_entry = GADGET_PROOF ? config_key_lookup("mg_proof_k") : CONFIG_KEY_FOUND;
    bool proof_key_gone = proof_entry == CONFIG_KEY_NOT_FOUND;
    bool scope_unknown = skip_entry == CONFIG_KEY_LOOKUP_ERROR || proof_entry == CONFIG_KEY_LOOKUP_ERROR;
    switch (boot_action) {
        case SETUP_BOOT_MARK_COMPLETE:
            setup_complete = config_mark_setup_complete();
            break;
        case SETUP_BOOT_CLEAR_OTA_ROUND:
            ESP_LOGW(TAG, "new OTA image found a setup-time OTA round's tokens; "
                          "clearing them for the pairing round");
            if (!config_clear_pairing()) {   // a setup's: its network stays (no marker to erase)
                ESP_LOGE(TAG, "OTA round setup deletion could not be verified");
            }
            provisioned = false;
            break;
        case SETUP_BOOT_CLEAR_UNFINISHED:
            // A gadget's token-only setup (Wi-Fi skipped) cut short goes
            // whole, its Wi-Fi skip included; the device key stays (as above).
            ESP_LOGW(TAG, "partial token-only setup at boot (token=%d); clearing for a fresh setup",
                     provisioned);
            if (!config_unpair()) {
                ESP_LOGE(TAG, "partial setup deletion could not be verified");
            }
            provisioned = false;
            break;
        case SETUP_BOOT_CLEAR_PARTIAL:
            ESP_LOGW(TAG, "partial setup at boot (wifi=%d token=%d); clearing for clean pair",
                     have_wifi, provisioned);
            if (!config_clear_pairing()) {
                ESP_LOGE(TAG, "partial setup deletion could not be verified");
            }
            provisioned = false;
            break;
        case SETUP_BOOT_FINISH_UNPAIR:
            ESP_LOGW(TAG, "an unpair cut short (%s); finishing it",
                     staged_over_owner ? "a setup staged over it" : "setup done but no device credentials");
            // Unpaired, or unset for this boot only (an update to verify not kept: NVS keeps it for the next).
            setup_complete = unusable_setup_at_boot("an unpair cut short") == UNUSABLE_SETUP_KEPT;
            // Not unpaired this time (the next boot tries again): a pair staged beside the marker is still never used.
            if (setup_complete && staged_over_owner) config_withhold_credentials();
            provisioned = config_is_provisioned();   // withheld tokens don't count
            break;
        case SETUP_BOOT_CLEAR_NO_WIFI:
            // Only on a setup that verifiably didn't skip Wi-Fi, by a scope it can tell: one whose skip mark or proof
            // key can't be read keeps its setup.
            if (scope_unknown) {
                ESP_LOGW(TAG, "setup done but its Wi-Fi skip mark or proof key didn't read; keeping it");
                break;
            }
            ESP_LOGW(TAG, "setup done but no saved wifi; clearing for a fresh pair");
            if (unusable_setup_at_boot("no saved Wi-Fi") != UNUSABLE_SETUP_KEPT) {
                setup_complete = false;
                provisioned = config_is_provisioned();   // withheld tokens don't count
            }
            break;
        case SETUP_BOOT_KEEP:
            break;
    }

    // A setup this build can't use as stored, for either of two missing fields (a read error is neither: it never
    // clears an owner's setup):
    // - no node id: credentials from firmware before ids were stored, issued for homelink-XXXXXX (identity.h).
    //   Unless that's this build's id, they're never used under another;
    // - no proof key, on a Muse Gadgets build: no owner the token proof can match (a pair kept from firmware before
    //   the key, or one cut short; as run_ble_standalone() does for the BLE-only gadget). A setup from before ids
    //   were stored has neither.
    // One decision for both (unusable_setup_at_boot()): an update still to be verified is kept first, then the
    // device is unpaired as an unpair does it, its saved Wi-Fi with it. Not on this boot: the setup stays whole for
    // the next one and this boot runs unset, its tokens withheld.
    bool no_node_id = setup_complete && provisioned && !identity_unstored_id_usable()
        && config_key_lookup("node_id") == CONFIG_KEY_NOT_FOUND;
    bool no_proof_key = setup_complete && proof_key_gone;
    if (no_node_id && !no_proof_key && scope_unknown) {
        // Its scope turns on a skip mark or proof key that can't be read (no proof key, or a token-only setup: the
        // whole setup, Wi-Fi with it; else the tokens, Wi-Fi kept): nothing goes on a guess. Held for the next boot.
        ESP_LOGW(TAG, "set up with no node id, its Wi-Fi skip mark or proof key unreadable; held for the next boot");
        config_hold_setup();
        setup_complete = false;
        provisioned = false;
    } else if (no_node_id || no_proof_key) {
        unusable_setup_t done = unusable_setup_at_boot(no_node_id ? "set up with no node id"
                                                                  : "set up with no proof key");
        if (done != UNUSABLE_SETUP_KEPT) {
            setup_complete = false;   // unpaired, or unset for this boot only (NVS keeps the setup for the next)
            provisioned = config_is_provisioned();   // withheld tokens don't count
#if CONFIG_MUSE_GADGET_BLE_AUDIO
            mg_glue_setup_changed();
#endif
        }
    }
    // A gadget this boot leaves unset uses no token still in NVS: a Wi-Fi setup's staged pair whose mark can't be read
    // (it may be staged, or a pair from older firmware; the next boot reads the mark again) or that couldn't be
    // dropped, or a pair whose setup marker wouldn't write. Nothing connects with it until the restart, and its
    // endpoints stay for the next boot to decide; a setup on this boot stores its own pair (config_store.h).
    if (!setup_complete && config_is_provisioned()) {
        ESP_LOGW(TAG, "device tokens without a finished setup at boot; unused until the next boot");
        config_withhold_credentials();
        provisioned = false;
    }
    boot_finish_late(setup_complete);

    // Restore endpoints only after saved setup has been validated or repaired.
    if (setup_complete && provisioned) {
        char url_buf[256] = {0};
        if (config_get_str("api_url_v2", url_buf, sizeof(url_buf)) && url_buf[0]) {
            vm_api_set_base_url(url_buf);
        }
        if (config_get_str("noise_host", url_buf, sizeof(url_buf)) && url_buf[0]) {
            noise_ctrl_set_host(url_buf);
        }
    } else if (!config_credentials_withheld()) {   // withheld, they go or stay with the pair at the next boot
        config_erase_key("api_url");
        config_erase_key("api_url_v2");
        config_erase_key("noise_host");
    }

    bool skip_boot_scan = false;
#if CONFIG_MUSE_PIXEL_AVATAR && CONFIG_LV_USE_SNAPSHOT
    const bool pixel_boot_offline = muse_pixel_avatar_test_boot_offline();
    if (pixel_boot_offline) {
        skip_boot_scan = true;
        ESP_LOGI(TAG, "pixel bench: isolated boot; no Wi-Fi join or VM request");
    }
#else
    const bool pixel_boot_offline = false;
#endif
    if (setup_complete && !CONFIG_HOMEHUB_WIFI_SSID[0] && !pixel_boot_offline) {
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
    daily_wake_start();

    // A held setup (config_hold_setup()) goes the set-up way: no setup window, the recovery BLE up as when set up.
    if (!setup_complete && !config_setup_held()) {
        // Unpaired devices advertise automatically — no button press is needed
        // to become discoverable. Pairing enforces the configured confirmation policy.
        // Said only when it does: a setup left for the next boot opens no window.
        if (open_setup_window("boot: unpaired")) {
            ESP_LOGI(TAG, "BLE advertising; press the button to confirm pairing");
        }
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
        // never connects (#351). On WG1200, keep ~49 KB of internal DMA RAM
        // free unless Phone Setup is explicitly enabled.
#if CONFIG_MUSE_BOARD_WXM_WG1200
        if (muse_settings_ble_on()) {
            start_ble_setup_server_if_needed();
        }
#else
        start_ble_setup_server_if_needed();
#endif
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

    const char *wifi_ssid = NULL;
    const char *wifi_pwd = NULL;

    if (ovr_ssid[0]) {
        // Menuconfig override takes priority.
        wifi_ssid = ovr_ssid;
        wifi_pwd = ovr_pwd;
        ESP_LOGI(TAG, "wifi override active, connecting to %s", wifi_ssid);
    } else if ((setup_complete || provisioned || WIFI_WITHOUT_PAIRING)
               && config_get_str("ssid", nvs_ssid, sizeof(nvs_ssid)) && nvs_ssid[0]) {
        // Previously provisioned via BLE — auto-reconnect, to whichever saved
        // network is in range (the first's password gone, the others still:
        // join_saved_networks() takes only those it can join). An unpaired
        // Link keeps its saved networks but joins only while pairing
        // provisions one.
        wifi_ssid = nvs_ssid;
        ESP_LOGI(TAG, "found provisioned creds in NVS, reconnecting (first: %s)", wifi_ssid);
    }

    if (wifi_ssid && !pixel_boot_offline) {
        ui_set_status("wifi_connecting");
        led_status_set_state(LED_STATE_WIFI_CONNECTING);
        char joined[WIFI_KNOWN_SSID_MAX + 1] = {0};
        bool wifi_joined = false;
        // Under the operation gate, as the later rejoins are: setup from the
        // phone (its BLE server is already up) cancels this join and takes
        // over, where it used to join alongside it and lose to its retries.
        if (operation_gate_take(portMAX_DELAY, "boot Wi-Fi join")) {
            atomic_store(&s_background_join, true);
            if (ovr_ssid[0]) {
                wifi_joined = wifi_mgr_connect(wifi_ssid, wifi_pwd, BUILT_IN_WIFI_AUTH, WIFI_CONNECT_TIMEOUT_MS);
                snprintf(joined, sizeof(joined), "%s", wifi_ssid);
            } else {
                // The boot scan, when it ran, already shows which are in range.
                join_mode_t mode = setup_complete && !skip_boot_scan ? JOIN_ANY_CACHED : JOIN_ANY;
                wifi_joined = join_saved_networks(WIFI_CONNECT_TIMEOUT_MS, mode, false,
                                                  joined) == APP_WIFI_JOINED;
            }
            atomic_store(&s_background_join, false);
            operation_gate_give();
        }
        // The trial's decision before anything goes over the network: a
        // network on trial past its budget (joins across restarts that never
        // got an answer, a restart in the VM fetch below among them) goes
        // now, never kept by restarting before the heartbeat's first tick. A
        // revert leaves it: then as for no join (no VM fetch offline; the
        // keeper joins the saved ones again).
        if (wifi_joined) {
            wifi_trial_tick();
            wifi_joined = wifi_mgr_is_connected();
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

    // Heartbeat: log full state every 5 s so we can tell where we're stuck.
    stack_monitor_t stack = STACK_MONITOR_INIT;
    tunnel_stats_t prev_tun = {0};
    while (1) {
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        owner_wipe_retire();   // a cleanup whose passcode save was still pending
#endif
        run_deferred_resets();
#if CONFIG_MUSE_GADGET_BLE_AUDIO
        gadget_clear_poll();
#endif

        wifi_trial_tick();
        // A node id that couldn't be read (identity.h): read again here, where flash reads are safe, so what can't
        // read flash (chat) has one once it reads.
        if (!identity_node_id()[0]) (void)identity_paired_node_id();
#if CONFIG_MUSE_ENABLED
        muse_keep_vm_session();
#else
        link_keep_wifi();
        // Paired, but with no VM session: the boot attempt failed (a refusal
        // that keeps the credentials, or the network). Nothing else retries
        // it. It keeps its own floor: a fetch that succeeds without starting a
        // session (an empty VM list) clears the scheduler's. The refusal
        // backoff still paces the refreshes.
        // The wait runs from the later of its last ask and a refresh's end.
        int64_t now_us = esp_timer_get_time();
        unsigned since_refresh_s = (unsigned)(now_us / 1000000) - atomic_load(&s_link_refresh_ended_s);
        if (!noise_ctrl_is_running() && wifi_mgr_is_connected()
            && config_is_provisioned() && config_setup_complete()
            && now_us - s_last_link_session_retry_us >= s_link_session_retry_wait_us
            && since_refresh_s >= s_link_session_retry_wait_us / 1000000) {
            s_last_link_session_retry_us = now_us;
            s_link_session_retry_wait_us = jittered_us(VM_AUTH_REFRESH_RETRY_INTERVAL_US);
            schedule_vm_auth_refresh();
        }
#endif

        // Runs on every heartbeat tick, and does three things.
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
        //
        // It also retries a keyed device's bound VM once its backoff is due,
        // after fetch_vms left that VM out.
        if (wifi_mgr_is_connected() && config_is_provisioned()
            && operation_gate_take(0, "device token maintenance")) {
            ensure_access_token_ready_with_gate_held(false, true);
            retry_bound_vm_if_due_with_gate_held();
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
        link_events_persist_tick(noise_ctrl_is_connected());
        stack_monitor_record(&stack);
#if CONFIG_MUSE_ENABLED
        muse_heartbeat_pause();
#else
        // Cut short as a connection gets its address (heartbeat_wake()).
        if (s_heartbeat_wake) {
            (void)xSemaphoreTake(s_heartbeat_wake, pdMS_TO_TICKS(5000));
        } else {
            vTaskDelay(pdMS_TO_TICKS(5000));
        }
#endif
        mg_face_tick();   // the avatar face's worker, only while it has work (mg_face.h)
    }
}
