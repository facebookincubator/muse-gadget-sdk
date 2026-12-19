// SPDX-License-Identifier: Apache-2.0
// Exercise the production join and save sequence with no radio or flash.
#include <assert.h>
#include "wifi_known_auth.h"
#include "muse_wifi_portal.h"

static bool available = true, joined, trial_ended, store_ok = true, cancel_after_join;
static unsigned attempts, writes, disconnects, elapsed_ms;
static bool cancelled;
static muse_portal_view_t view = {.state = PORTAL_JOIN};
#define portENTER_CRITICAL(x) ((void)0)
#define portEXIT_CRITICAL(x) ((void)0)
static bool muse_state_asleep(void) { return elapsed_ms >= 10000; }
static bool muse_voice_wifi_busy(void) { return false; }
static bool s_muse_napping = true;
static wifi_known_auth_t previous, heard, attempted;
static bool saved_unnamed;   // saved with a kind this build can't name (never joined): known, kind UNKNOWN

static bool wifi_known_lookup(const char *ssid, bool *known, wifi_known_auth_t *auth) {
    *known = saved_unnamed || previous != WIFI_KNOWN_AUTH_UNKNOWN;
    *auth = previous;
    return available;
}
static wifi_known_auth_t wifi_mgr_heard_network_auth(const char *ssid, bool password) { return heard; }
static bool wifi_mgr_connect(const char *ssid, const char *pw, wifi_known_auth_t auth, int timeout) {
    assert(timeout == 20000);
    elapsed_ms += 12000;
    if (cancel_after_join) cancelled = true;
    ++attempts;
    attempted = auth;
    return joined;
}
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
    assert(app_portal_try_wifi("Test", "fixture!", 20000) == PORTAL_STORAGE);
    available = true;
    previous = WIFI_KNOWN_AUTH_SAE;
    heard = WIFI_KNOWN_AUTH_OPEN;
    assert(app_portal_try_wifi("Test", "", 20000) == PORTAL_FAILED);
    assert(!attempts && !writes);
    assert(app_portal_try_wifi("Test", "fixture!", 20000) == PORTAL_FAILED);
    assert(attempted == WIFI_KNOWN_AUTH_SAE && disconnects == 1 && !writes);
    attempts = 0;
    joined = cancel_after_join = true;
    assert(app_portal_try_wifi("Test", "fixture!", 20000) == PORTAL_CANCELLED);
    assert(!writes && disconnects == 2);
    cancelled = cancel_after_join = store_ok = false;
    assert(app_portal_try_wifi("Test", "fixture!", 20000) == PORTAL_STORAGE);
    assert(writes == 1 && disconnects == 3 && !trial_ended && s_muse_napping);
    elapsed_ms = 0;
    store_ok = true;
    previous = WIFI_KNOWN_AUTH_UNKNOWN;
    heard = WIFI_KNOWN_AUTH_OWE;
    assert(app_portal_try_wifi("Test", "", 20000) == PORTAL_SAVED);
    assert(elapsed_ms == 12000 && muse_state_asleep());
    view.state = PORTAL_CONFIRM;
    assert(muse_portal_cancelled());
    assert(attempted == WIFI_KNOWN_AUTH_OWE && writes == 2 && !s_muse_napping && trial_ended);

    // As the keyboard's entry (app_wifi_set_credentials, #809): a network saved with a kind this build can't name is
    // left as it is when no password comes, never joined or saved as open; a password given saves it anew.
    view.state = PORTAL_JOIN;
    elapsed_ms = attempts = writes = disconnects = 0;
    attempted = WIFI_KNOWN_AUTH_UNKNOWN;
    previous = WIFI_KNOWN_AUTH_UNKNOWN;
    saved_unnamed = true;
    heard = WIFI_KNOWN_AUTH_OPEN;
    assert(app_portal_try_wifi("Test", "", 20000) == PORTAL_FAILED);
    assert(!attempts && !writes);
    heard = WIFI_KNOWN_AUTH_PSK;
    assert(app_portal_try_wifi("Test", "fixture!", 20000) == PORTAL_SAVED);
    assert(attempted == WIFI_KNOWN_AUTH_PSK && writes == 1);
}
