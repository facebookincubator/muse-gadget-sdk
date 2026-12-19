// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "sdkconfig.h"

#if CONFIG_MUSE_WIFI_PORTAL
typedef enum {
    PORTAL_IDLE, PORTAL_REQUEST, PORTAL_SCAN, PORTAL_READY, PORTAL_CONFIRM, PORTAL_JOIN,
    PORTAL_SAVED, PORTAL_FAILED, PORTAL_CANCELLED, PORTAL_EXPIRED, PORTAL_BUSY,
    PORTAL_UNAVAILABLE, PORTAL_STORAGE
} muse_portal_state_t;
typedef struct {
    muse_portal_state_t state;
    unsigned remaining;
    char ssid[33], key[17];
    bool has_password;
} muse_portal_view_t;

// Display only. The temporary AP key must not enter logs or the console.
void muse_portal_view(muse_portal_view_t *view);
bool muse_portal_start(void);
void muse_portal_confirm(void);
void muse_portal_cancel(void);
bool muse_portal_active(void);
bool muse_portal_pending(void);
bool muse_portal_cancelled(void);
// Run synchronously on the Wi-Fi keeper, never the LVGL or Bluetooth task. Returns the result it publishes:
// PORTAL_SAVED once joined (association and DHCP) and saved.
muse_portal_state_t muse_portal_run(bool busy, int timeout_ms);
#endif
