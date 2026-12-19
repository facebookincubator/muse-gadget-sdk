// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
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
    uint32_t proposal;   // PORTAL_CONFIRM: the phone's proposal asking now, counted (never 0)
} muse_portal_view_t;

// Display only. The temporary AP key must not enter logs or the console.
void muse_portal_view(muse_portal_view_t *view);
bool muse_portal_start(void);
// The gadget's approval, as for a pairing or an update confirm (muse_ui.c): the UI reports the proposal on show as of
// showing seq once a frame that shows its Join is on the panel (muse_link_showing_add), or seq 0 while something
// covers it. A tap on Join approves the proposal only if it's the one asking, within its minute, not cancelled, a
// finger on the panel (muse_ui_touch_confirms), and its touch was seen up at that showing or later (up_seq, the
// showing read before the touch's last read with no finger): a press from before it was on show, or made while it
// was covered, approves nothing. True if it approved.
void muse_portal_shown(uint32_t proposal, uint32_t seq);
bool muse_portal_confirm(uint32_t proposal, uint32_t up_seq);
void muse_portal_cancel(void);
bool muse_portal_active(void);
bool muse_portal_pending(void);
bool muse_portal_cancelled(void);
// Run synchronously on the Wi-Fi keeper, never the LVGL or Bluetooth task. Returns the result it publishes:
// PORTAL_SAVED once joined (association and DHCP) and saved.
muse_portal_state_t muse_portal_run(bool busy, int timeout_ms);
#endif
