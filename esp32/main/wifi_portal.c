// SPDX-License-Identifier: Apache-2.0
// Runs on the Wi-Fi keeper. Only the UI can request a provisioning session.
#include "app.h"
#include "muse_wifi_portal.h"
#include "muse_state.h"
#include "muse_voice.h"
#include "muse_wifi.h"
#include "portal_server.h"
#include "secure_random.h"
#include "wifi_mgr.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "muse_restart.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/platform_util.h"
#include <stdlib.h>
#include <string.h>

extern const char setup_page[] asm("_binary_wifi_portal_html_start");
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static muse_portal_view_t view;
static int64_t expires;
static bool cancelled;
static uint32_t proposals;   // the phone's proposals, counted: view.proposal is the one asking
static uint32_t shown_seq;   // the showing view.proposal came on show as of (muse_portal_shown); 0: not on show

typedef struct {
    portal_server_t server;
    wifi_scan_entry_t scan[16];
    wifi_config_t config;
    portal_join_t join;
    char ticket[25], networks[4096];
} session_t;

static bool active_locked(void) {
    return view.state >= PORTAL_REQUEST && view.state <= PORTAL_JOIN;
}

bool muse_portal_start(void) {
    portENTER_CRITICAL(&lock);
    bool ok = !active_locked();
    if (ok) {
        cancelled = false;
        view.state = PORTAL_REQUEST;
    }
    portEXIT_CRITICAL(&lock);
    if (ok) {
        muse_state_poke();
        muse_wifi_apply();
    }
    return ok;
}

void muse_portal_cancel(void) {
    portENTER_CRITICAL(&lock);
    if (active_locked()) cancelled = true;
    portEXIT_CRITICAL(&lock);
}

bool muse_portal_cancelled(void) {
    portENTER_CRITICAL(&lock);
    bool stop = cancelled;
    // A confirmed connection can outlast the shortest display timeout.
    bool joining = view.state == PORTAL_JOIN;
    portEXIT_CRITICAL(&lock);
    return stop || (!joining && muse_state_asleep()) || muse_voice_wifi_busy();
}

bool muse_portal_active(void) {
    portENTER_CRITICAL(&lock);
    bool active = active_locked();
    portEXIT_CRITICAL(&lock);
    return active;
}

bool muse_portal_pending(void) {
    portENTER_CRITICAL(&lock);
    bool pending = view.state == PORTAL_REQUEST;
    portEXIT_CRITICAL(&lock);
    return pending;
}

void muse_portal_view(muse_portal_view_t *out) {
    portENTER_CRITICAL(&lock);
    *out = view;
    int64_t left = expires - esp_timer_get_time();
    portEXIT_CRITICAL(&lock);
    bool timed = out->state == PORTAL_READY || out->state == PORTAL_CONFIRM;
    out->remaining = timed && left > 0 ? (left + 999999) / 1000000 : 0;
}

static void publish(muse_portal_state_t state) {
    portENTER_CRITICAL(&lock);
    memset(&view, 0, sizeof(view));
    view.state = state;
    shown_seq = 0;
    portEXIT_CRITICAL(&lock);
}

static bool prepare(session_t *s) {
    // Sample while the station radio is running. The name, WPA2 key and
    // browser token use disjoint bytes, with five random bits per character.
    static const char alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    char random[6 + 16 + 24];
    if (!secure_random(random, sizeof(random))) return false;
    for (size_t i = 0; i < sizeof(random); ++i) random[i] = alphabet[random[i] & 31];
    wifi_ap_config_t *ap = &s->config.ap;
    memcpy(ap->ssid, "Muse-", 5);
    memcpy(ap->ssid + 5, random, 6);
    ap->ssid_len = 11;
    memcpy(ap->password, random + 6, 16);
    memcpy(s->ticket, random + 22, 24);
    mbedtls_platform_zeroize(random, sizeof(random));
    ap->channel = 6;
    ap->max_connection = 1;
    ap->authmode = WIFI_AUTH_WPA2_PSK;
    ap->pairwise_cipher = WIFI_CIPHER_TYPE_CCMP;

    int count = wifi_mgr_scan(s->scan, 16, 0, NULL);
    cJSON *root = cJSON_CreateObject();
    if (!root) return false;
    cJSON *aps = cJSON_AddArrayToObject(root, "aps");
    bool ok = aps && cJSON_AddStringToObject(root, "ticket", s->ticket);
    for (int i = 0; ok && i < count; i++) {
        wifi_scan_entry_t *entry = &s->scan[i];
        if (!entry->ssid[0] || !portal_utf8((uint8_t *)entry->ssid, strlen(entry->ssid))) continue;
        cJSON *item = cJSON_CreateObject();
        if (!item || !cJSON_AddItemToArray(aps, item)) {
            cJSON_Delete(item);
            ok = false;
            break;
        }
        ok = cJSON_AddStringToObject(item, "ssid", entry->ssid) &&
             cJSON_AddBoolToObject(item, "lock", wifi_mgr_authmode_asks_password(entry->auth_mode));
    }
    ok = ok && cJSON_PrintPreallocated(root, s->networks, sizeof(s->networks), false);
    cJSON_Delete(root);
    return ok;
}

static bool ready(esp_netif_t *ap, session_t *s) {
    // Wait for the AP_START event and default DHCP server before showing a QR.
    for (int i = 0; i < 40; i++) {
        esp_netif_dhcp_status_t status;
        if (esp_netif_is_netif_up(ap) && esp_netif_dhcps_get_status(ap, &status) == ESP_OK &&
            status == ESP_NETIF_DHCP_STARTED) break;
        if (i == 39) return false;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    wifi_mode_t mode;
    wifi_config_t actual;
    bool ok = esp_wifi_get_mode(&mode) == ESP_OK && mode == WIFI_MODE_AP &&
              esp_wifi_get_config(WIFI_IF_AP, &actual) == ESP_OK &&
              actual.ap.authmode == WIFI_AUTH_WPA2_PSK && actual.ap.max_connection == 1 &&
              !memcmp(actual.ap.password, s->config.ap.password, 17);
    mbedtls_platform_zeroize(&actual, sizeof(actual));
    return ok && portal_listen(&s->server, PORTAL_IP, 80, 53);
}

// The phone may propose a network. Only a tap on the gadget can approve it: a finger on the panel that went down
// after this proposal's Join was on show (muse_portal_confirm).
static void request_confirmation(const portal_join_t *join) {
    portENTER_CRITICAL(&lock);
    memset(&view, 0, sizeof(view));
    memcpy(view.ssid, join->ssid, sizeof(view.ssid));
    view.has_password = join->password[0] != 0;
    expires = esp_timer_get_time() + 60 * 1000000LL;
    view.proposal = ++proposals ? proposals : ++proposals;
    shown_seq = 0;
    view.state = PORTAL_CONFIRM;
    portEXIT_CRITICAL(&lock);
}

void muse_portal_shown(uint32_t proposal, uint32_t seq) {
    portENTER_CRITICAL(&lock);
    if (view.state == PORTAL_CONFIRM && proposal == view.proposal) shown_seq = seq;
    portEXIT_CRITICAL(&lock);
}

bool muse_portal_confirm(uint32_t proposal, uint32_t up_seq) {
    portENTER_CRITICAL(&lock);
    // Showings count up (muse_link_prompt_seq): a touch last seen up at an earlier one went down before this was on
    // show, or while it was covered.
    bool approved = !cancelled && view.state == PORTAL_CONFIRM && esp_timer_get_time() < expires &&
                    proposal == view.proposal && shown_seq && (int32_t)(up_seq - shown_seq) >= 0;
    if (approved) view.state = PORTAL_JOIN;
    portEXIT_CRITICAL(&lock);
    return approved;
}

static muse_portal_state_t await_confirmation(void) {
    while (!muse_portal_cancelled()) {
        muse_portal_view_t current;
        muse_portal_view(&current);
        if (current.state == PORTAL_JOIN) return PORTAL_JOIN;
        if (!current.remaining) return PORTAL_EXPIRED;
        muse_state_poke();
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    return PORTAL_CANCELLED;
}

static muse_portal_state_t serve(session_t *s) {
    int64_t end = esp_timer_get_time() + 180 * 1000000LL;
    portENTER_CRITICAL(&lock);
    expires = end;
    memcpy(view.ssid, s->config.ap.ssid, 11);
    memcpy(view.key, s->config.ap.password, 16);
    view.state = PORTAL_READY;
    portEXIT_CRITICAL(&lock);
    int64_t next_poke = 0;
    while (!muse_portal_cancelled()) {
        int64_t now = esp_timer_get_time();
        if (now >= end) return PORTAL_EXPIRED;
        if (now >= next_poke) {
            muse_state_poke();
            next_poke = now + 1000000;
        }
        int rc = portal_poll(&s->server, setup_page, s->networks, s->ticket, &s->join);
        if (rc < 0) return PORTAL_UNAVAILABLE;
        if (rc > 0) {
            if (esp_timer_get_time() >= end) return PORTAL_EXPIRED;
            request_confirmation(&s->join);
            vTaskDelay(pdMS_TO_TICKS(600)); // let the response reach the phone
            return PORTAL_CONFIRM;
        }
    }
    return PORTAL_CANCELLED;
}

static muse_portal_state_t hotspot(session_t *s) {
    esp_netif_config_t cfg = ESP_NETIF_DEFAULT_WIFI_AP();
    esp_netif_t *ap = esp_netif_new(&cfg);
    if (!ap) return PORTAL_UNAVAILABLE;
    muse_portal_state_t result = PORTAL_UNAVAILABLE;
    if (esp_netif_attach_wifi_ap(ap) == ESP_OK && esp_wifi_set_default_wifi_ap_handlers() == ESP_OK &&
        esp_wifi_stop() == ESP_OK) {
        // Configure the protected network before enabling beacons. The SDK
        // selects WIFI_STORAGE_RAM, so no temporary credentials go to flash.
        if (esp_wifi_set_mode(WIFI_MODE_AP) == ESP_OK &&
            esp_wifi_set_config(WIFI_IF_AP, &s->config) == ESP_OK &&
            esp_wifi_start() == ESP_OK && ready(ap, s)) {
            result = serve(s);
            portal_shutdown(&s->server);
        }
        esp_wifi_stop();
        // Let the default AP_STOP handler take the interface down before
        // releasing it. Do not race a queued DHCP stop against netif teardown.
        for (int i = 0; i < 50 && esp_netif_is_netif_up(ap); ++i) vTaskDelay(pdMS_TO_TICKS(20));
        // Never leave a setup AP running on failure. A reboot also restores
        // the station from the existing configuration if the driver fails.
        if (esp_netif_is_netif_up(ap) || esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
            esp_wifi_start() != ESP_OK) {
            // The keeper can run on a PSRAM stack. Have the SDK handle
            // restart on its own stack and leave the failed netif alone.
            muse_restart_failure_soon();
            return PORTAL_UNAVAILABLE;
        }
    }
    esp_netif_destroy_default_wifi(ap);
    return result;
}

muse_portal_state_t muse_portal_run(bool busy, int timeout_ms) {
    if (busy || muse_voice_wifi_busy() || !app_setup_gate_try()) {
        publish(PORTAL_BUSY);
        return PORTAL_BUSY;
    }
    publish(PORTAL_SCAN);
    session_t *s = heap_caps_calloc(1, sizeof(*s), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    muse_portal_state_t result = PORTAL_UNAVAILABLE;
    if (s && !muse_portal_cancelled()) {
        app_portal_leave_wifi();
        if (prepare(s) && !muse_portal_cancelled()) {
            // Release after restarting STA to restore the current link power policy.
            muse_wifi_keep_awake(true);
            result = hotspot(s);
            muse_wifi_keep_awake(false);
        }
        if (result == PORTAL_CONFIRM) result = await_confirmation();
        if (muse_portal_cancelled()) result = PORTAL_CANCELLED;
        if (result == PORTAL_JOIN) result = app_portal_try_wifi(s->join.ssid, s->join.password, timeout_ms);
    } else if (s) {
        result = PORTAL_CANCELLED;
    }
    if (s) {
        mbedtls_platform_zeroize(s, sizeof(*s));
        free(s);
    }
    app_setup_gate_give();
    publish(result);
    return result;
}
