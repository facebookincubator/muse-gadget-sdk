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

// Daily wake (CONFIG_HOMEHUB_DAILY_WAKE): an e-paper board that Muse updates
// once a morning deep-sleeps the rest of the day. It wakes for the morning
// window (CONFIG_HOMEHUB_DAILY_WAKE_START_MIN to _END_MIN, local time in
// CONFIG_HOMEHUB_DAILY_WAKE_TZ), stays connected until Muse's image is drawn
// or the window ends, then sleeps until the next morning. The panel keeps its
// picture without power, and once set up no boot (a wake or a restart)
// redraws the status screen over it.
//
// Buttons: every button wakes it, and keeps it awake, for
// CONFIG_HOMEHUB_DAILY_WAKE_BUTTON_AWAKE_S. The setup button's double tap and
// 5 s setup reset are unchanged. On the E1002 the setup button is the green
// one, and the two white buttons only wake it.
//
// It never sleeps while setup is incomplete, in SAFE mode, during an update,
// a device-token refresh, a download or a panel refresh, or with a button
// held. The clock comes from
// SNTP on each wake; the sleep timer runs a few percent fast or slow, so the
// board aims early and goes back to sleep if it woke well before the window.

#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#if CONFIG_HOMEHUB_DAILY_WAKE

// First thing in app_run: reads why the board woke, releases the pins held
// through the sleep and sets the time zone. Before led_status_init().
void daily_wake_boot(void);

// Set up: keep what the panel shows (no status screen at boot), after a
// wake or a restart. For led_status_init().
bool daily_wake_keep_panel(void);

// Once the Link is set up (after button_init()): starts the task that
// watches the buttons, the clock and the awake budget.
void daily_wake_start(void);

// Muse sent a command: it is using the board.
void daily_wake_command(void);

// An image is on the panel: the backend's refresh succeeded
// (epaper_status.c).
void daily_wake_drawn(void);

// From the e-paper status backend (epaper_status.c), just before a deep
// sleep: takes the panel's lock, so no refresh starts or is cut short, and
// keeps it into the sleep. False while the panel is being written or
// refreshed. led_status_release_panel() gives it back if the sleep is called
// off.
bool led_status_claim_panel(void);
void led_status_release_panel(void);

// The status screen replaced the image (epaper_status.c): a later wake in
// the same window waits for the image again.
void daily_wake_image_gone(void);

// From the e-paper status backend: what the last image refresh did since the
// last call (and clears it): 1 showed the image, -1 the refresh failed, 0
// none (nothing was refreshed, or the status screen took the panel while the
// image's rows or refresh were under way). With `counts` (the whole image
// arrived: a download that broke off still shows its rows, but isn't the
// image) a 1 calls daily_wake_drawn() under the panel's lock, so a status
// screen never lands between the two. image_fetch.c fails the command on -1,
// or 0 after rows were drawn (noise_control.cpp sends Muse the failure's
// message, "display refresh failed" or "image replaced before it showed", not
// its code).
int led_status_take_shown(bool counts);

// From app.c, just before a deep sleep: takes the lock every device-token
// refresh and mint holds, so none starts or is cut short, and keeps it into
// the sleep. False while one runs. app_auth_release() gives it back if the
// sleep is called off.
bool app_auth_claim(void);
void app_auth_release(void);

// From app.c, likewise: the device.discover scan slot (no scan without
// CONFIG_HOMEHUB_TUNNEL: always free).
bool app_discover_claim(void);
void app_discover_release(void);

// From app.c: whether the bootloader could still roll the running image
// back (a Wi-Fi or Bluetooth update awaiting its health check). An error
// means it can't be told, which the daily wake treats as "yes".
esp_err_t app_image_rollback_pending(bool *pending);

// From app.c: whether an unpair, a setup reset or a revoked token's reset is
// queued for the app loop (run_deferred_resets()) and hasn't run yet.
bool app_reset_pending(void);

#else

static inline void daily_wake_boot(void) {}
static inline bool daily_wake_keep_panel(void) { return false; }
static inline void daily_wake_start(void) {}
static inline void daily_wake_command(void) {}
static inline void daily_wake_drawn(void) {}
static inline void daily_wake_image_gone(void) {}

#endif

#ifdef __cplusplus
}
#endif
