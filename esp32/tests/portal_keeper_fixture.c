// SPDX-License-Identifier: Apache-2.0
// Run the production Wi-Fi keeper (muse_glue.c) through a phone setup that follows a keyboard join that never
// joined, with NVS, the radio and the portal faked. argv[1]: the case.
#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "muse_wifi_portal.h"

#define CONFIG_HOMEHUB_WIFI_SSID ""
#define WIFI_OVERRIDE (CONFIG_HOMEHUB_WIFI_SSID[0] != '\0')
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
#define pdFALSE 0
#define pdTRUE 1
#define pdMS_TO_TICKS(x) (x)
#define portMAX_DELAY (-1)
#define BIT_LINK 1
#define BIT_MUSE 2
#define KEEP_BLE 1
#define KEEP_SAVE 2
#define KEEP_FORGET 4
#define KEEP_RELOAD 8
#define KEEP_WIFI 16
#define KEEP_PROXY 32
#define STACK_MONITOR_INIT 0
#define MUSE_SSID_MAX 32
#define MUSE_PASS_MAX 64
#define MUSE_WIFI_SAVED_MAX 4
#define ESP_OK 0
#undef strlcpy
#define strlcpy(d, s, n) ((size_t)snprintf((d), (n), "%s", (s)))
typedef int stack_monitor_t;
typedef struct { int type; } network_proxy_config_t;
typedef struct { unsigned char ssid[33]; } wifi_ap_record_t;
typedef struct { char ssid[33]; } muse_wifi_ap_t;
typedef struct { char ssid[MUSE_SSID_MAX + 1]; bool hidden, forgotten; network_proxy_config_t proxy; } saved_net_t;
typedef struct { struct { char ssid[33]; bool hidden; network_proxy_config_t proxy; } nets[1]; } wifi_known_list_t;
enum { APP_WIFI_JOINED, APP_WIFI_NOT_NEARBY, APP_WIFI_FAILED, APP_WIFI_BUSY };
typedef int app_wifi_join_t;

static int s_lock, s_ready;
static char s_ssid[MUSE_SSID_MAX + 1], s_pass[MUSE_PASS_MAX + 1], s_fail[40];
static uint32_t s_creds_gen;
static bool s_linked, s_joining, s_nap, s_editing, s_chosen, s_away, s_scanning;
static unsigned s_edit_setup_gen;
static saved_net_t s_saved[MUSE_WIFI_SAVED_MAX];
static int s_saved_count, s_ap_count;
static muse_wifi_ap_t s_aps[1];

// NVS's first saved network, the radio, and what the keeper did.
static char nvs_ssid[33] = "Home", nvs_pass[65] = "home-pass";
static bool connected = true, portal_asked;
static muse_portal_state_t portal_result;
static int disconnects, joins, portal_runs;
static int64_t now_us;
static jmp_buf done;

static void xEventGroupWaitBits(int a, int b, int c, int d, int e) { (void)a; (void)b; (void)c; (void)d; (void)e; }
static bool config_get_str(const char *key, char *out, size_t cap) {
    strlcpy(out, !strcmp(key, "ssid") ? nvs_ssid : nvs_pass, cap);
    return true;
}
static int wifi_known_load(wifi_known_list_t *list) { (void)list; return -1; }   // the list itself: not this test's
static void wifi_known_wipe(wifi_known_list_t *list) { memset(list, 0, sizeof(*list)); }
static void network_proxy_wipe(void *p, size_t n) { memset(p, 0, n); }
static bool config_is_provisioned(void) { return true; }
static bool config_setup_complete(void) { return true; }
static bool muse_settings_ble_on(void) { return false; }
static void muse_settings_set_ble_on(bool on) { (void)on; }
static bool muse_settings_wifi_on(void) { return true; }
static void app_ble_companion_set(bool on) { (void)on; }
static unsigned app_setup_generation(void) { return 1; }
static bool app_setup_gate_try(void) { return true; }
static void app_setup_gate_give(void) {}
static void app_wifi_set_credentials(const char *ssid, const char *pass, bool hidden) {
    (void)hidden;
    strlcpy(nvs_ssid, ssid, sizeof(nvs_ssid));
    strlcpy(nvs_pass, pass, sizeof(nvs_pass));
}
static bool app_wifi_forget(const char *ssid) { (void)ssid; return true; }
static bool wifi_mgr_cached_scan_has(const char *ssid) { (void)ssid; return false; }
static int esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap) {
    strlcpy((char *)ap->ssid, nvs_ssid, sizeof(ap->ssid));
    return ESP_OK;
}
static bool wifi_mgr_is_connected(void) { return connected; }
static void wifi_mgr_disconnect(void) { disconnects++; connected = false; }
static bool app_wifi_nap(void) { wifi_mgr_disconnect(); return true; }
static bool none_nearby_lately(void) { return false; }
static bool muse_state_asleep(void) { return false; }
static int64_t esp_timer_get_time(void) { return now_us; }
static void save_proxy(int64_t *next_try) { (void)next_try; }
static void stack_monitor_poll(stack_monitor_t *s) { (void)s; }
// The keyboard's network can't be joined (a wrong password); nothing else is in range either.
static app_wifi_join_t app_wifi_join_saved(int timeout_ms, bool first) {
    (void)timeout_ms; (void)first;
    joins++;
    return APP_WIFI_FAILED;
}
bool muse_portal_pending(void) { return portal_asked; }
// The phone's network joined (association and DHCP) and saved first, as app_portal_try_wifi() does; or not.
muse_portal_state_t muse_portal_run(bool busy, int timeout_ms) {
    assert(!busy && timeout_ms == 20000);
    portal_asked = false;
    portal_runs++;
    if (portal_result == PORTAL_SAVED) {
        strlcpy(nvs_ssid, "Phone", sizeof(nvs_ssid));
        strlcpy(nvs_pass, "phone-pass", sizeof(nvs_pass));
        connected = true;
    }
    return portal_result;
}

static void keeper_kick(uint32_t bits) { (void)bits; }
static void xTaskNotifyWait(int a, unsigned b, uint32_t *pending, int wait);
#include "keeper_under_test.c"

// The keeper's waits, one scripted step each.
static int step;
static void xTaskNotifyWait(int a, unsigned b, uint32_t *pending, int wait) {
    (void)a; (void)b; (void)wait;
    now_us += 100LL * 1000 * 1000;   // past any retry backoff
    *pending = 0;
    switch (step++) {
    case 0:   // connected to Home; the keyboard picks Cafe, whose password is wrong
        assert(connected && disconnects == 0);
        op_wifi_set("Cafe", "wrong-pass");
        *pending = KEEP_SAVE | KEEP_WIFI;
        break;
    case 1:   // saved and left Home to join it
        assert(!strcmp(nvs_ssid, "Cafe") && !connected && disconnects == 1);
        break;
    case 2:   // the join failed: no Wi-Fi now
        assert(joins == 1 && !connected && s_fail[0]);
        portal_asked = true;   // Settings > Wi-Fi > Set up with phone (muse_portal_start's muse_wifi_apply)
        *pending = KEEP_WIFI;
        break;
    case 3: case 4:   // two more passes: a network the keeper took for a change would be left in the first
        break;
    default:
        longjmp(done, 1);
    }
}

int main(int argc, char **argv) {
    assert(argc == 2);
    portal_result = atoi(argv[1]) ? PORTAL_FAILED : PORTAL_SAVED;
    if (!setjmp(done)) keeper_task(NULL);   // never returns: the script ends it
    assert(portal_runs == 1);
    if (portal_result == PORTAL_SAVED) {
        // The phone's network stays: no rejoin, no other saved network looked for, and the old failure cleared.
        if (!connected || disconnects != 1 || joins != 1 || s_fail[0]) {
            fprintf(stderr, "after the phone setup: connected=%d disconnects=%d joins=%d fail=\"%s\"\n",
                    connected, disconnects, joins, s_fail);
            return 1;
        }
        assert(!strcmp(s_ssid, "Phone"));
    } else {
        // A setup that didn't join changes nothing: the keeper goes on looking for a saved network.
        assert(!connected && disconnects == 1 && joins >= 2);
    }
    return 0;
}
