// SPDX-License-Identifier: Apache-2.0
// Exercise the production join and save sequence with no radio or flash.
#include <assert.h>
#include "wifi_known_auth.h"
#include "muse_wifi_portal.h"

static bool available = true, joined, trial_ended, store_ok = true, cancel_after_join;
static unsigned attempts, writes, disconnects;
static bool s_muse_napping = true;
static wifi_known_auth_t previous, heard, attempted;

static bool wifi_known_lookup(const char *ssid, bool *known, wifi_known_auth_t *auth) {
    *known = previous != WIFI_KNOWN_AUTH_UNKNOWN;
    *auth = previous;
    return available;
}
static wifi_known_auth_t wifi_mgr_heard_network_auth(const char *ssid, bool password) { return heard; }
static bool wifi_mgr_connect(const char *ssid, const char *pw, wifi_known_auth_t auth, int timeout) {
    ++attempts;
    attempted = auth;
    return joined;
}
bool muse_portal_cancelled(void) { return cancel_after_join && attempts; }
static void wifi_mgr_disconnect(void) { ++disconnects; }
static bool remember_joined_wifi(const char *ssid, const char *pw, wifi_known_auth_t auth) {
    assert(joined && !cancel_after_join && auth == attempted);
    ++writes;
    return store_ok;
}
static wifi_known_auth_t joined_kind(const char *ssid, wifi_known_auth_t auth) { return auth; }
static void wifi_known_trial_end(void) { trial_ended = true; }
static void persist_connected_wifi_channel(void) { assert(trial_ended); }
static void ui_set_wifi(const char *name) {}
static void ui_set_status(const char *status) {}
static bool config_is_provisioned(void) { return true; }
#define xSemaphoreGive(sem) assert(!s_muse_napping && trial_ended)

#include "join_under_test.c"

int main(void) {
    available = false;
    assert(app_portal_try_wifi("Test", "fixture!") == PORTAL_STORAGE);
    available = true;
    previous = WIFI_KNOWN_AUTH_SAE;
    heard = WIFI_KNOWN_AUTH_OPEN;
    assert(app_portal_try_wifi("Test", "") == PORTAL_FAILED);
    assert(!attempts && !writes);
    assert(app_portal_try_wifi("Test", "fixture!") == PORTAL_FAILED);
    assert(attempted == WIFI_KNOWN_AUTH_SAE && disconnects == 1 && !writes);
    attempts = 0;
    joined = cancel_after_join = true;
    assert(app_portal_try_wifi("Test", "fixture!") == PORTAL_CANCELLED);
    assert(!writes && disconnects == 2);
    cancel_after_join = store_ok = false;
    assert(app_portal_try_wifi("Test", "fixture!") == PORTAL_STORAGE);
    assert(writes == 1 && disconnects == 3 && !trial_ended && s_muse_napping);
    store_ok = true;
    previous = WIFI_KNOWN_AUTH_UNKNOWN;
    heard = WIFI_KNOWN_AUTH_OWE;
    assert(app_portal_try_wifi("Test", "") == PORTAL_SAVED);
    assert(attempted == WIFI_KNOWN_AUTH_OWE && writes == 2 && !s_muse_napping && trial_ended);
}
