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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sdkconfig.h"
#include "ota.h"

// C linkage for a product control extension, which compiles as C++ inside
// noise_control.cpp (docs/product-integration.md).
#ifdef __cplusplus
extern "C" {
#endif

void app_run(void);

// For authenticated remote commands: reserve the same operation gate as BLE
// setup, reset and rollback before starting the shared updater. False means
// busy/unavailable: no callback and no ownership transfer. True means admitted;
// a non-NULL cb runs exactly once (possibly inline, before this function
// returns), so the caller must not touch its context afterward. The gate stays
// held while cb runs and until reboot on APPLIED and RESTARTING (the OTA boot,
// CONFIG_HOMEHUB_OTA_BOOT); the other results release it after cb returns.
// A reentrant start from cb is therefore busy. cb may be NULL; url is copied
// by ota_start before return. Authentication and stale replies are the caller's.
bool app_start_remote_ota(const char *url, bool force, ota_status_cb cb, void *user);

// How joining one of the saved Wi-Fi networks went.
typedef enum {
    APP_WIFI_JOINED,
    APP_WIFI_NOT_NEARBY,    // no saved network showed up in a scan
    APP_WIFI_FAILED,        // one did, but joining it failed
    APP_WIFI_BUSY,          // another setup operation had the radio
} app_wifi_join_t;

// Not now: a tap anywhere but the prompt's confirm, or the back gesture, ends
// the pairing prompt (first setup or re-setup) as a dismiss does; the phone can
// start it again. confirm_seq: Link's arming it was seen under
// (link_pairing_confirm_seq): it ends only that prompt, or a takeover of it not
// yet armed (link_pairing_dismiss_session). True if it ended it.
bool app_dismiss_pairing_prompt(uint32_t confirm_seq);
// Setup mode now (resetup_gap.h): a set-up gadget whose only key is its talk key takes a re-setup only in it.
bool app_setup_mode(void);
// A set-up gadget's pairing_client_hello may start a re-setup: not in SAFE, and on a board whose only key is its
// talk key only in setup mode (ble_server.c answers error_pairing_unavailable otherwise).
bool app_resetup_open(void);

#if CONFIG_MUSE_ENABLED
#include "muse_link.h"

// Muse (muse_glue.c) drives setup through these; all are safe from any task.

// Remembers a Wi-Fi network first among the saved ones (hidden: it doesn't
// broadcast its name), or with an empty ssid forgets them all. No password
// for one saved as secured keeps its saved password and kind: it's never
// saved open (forgetting it first does that); one saved with a kind this
// build can't name is left as it is.
void app_wifi_set_credentials(const char *ssid, const char *password, bool hidden);
// Forgets one saved network; the next takes its place if it was first.
bool app_wifi_forget(const char *ssid);

// Joins a saved network under the setup operation gate: scans, then tries the
// saved networks that showed up, strongest first, and probes for the hidden
// ones. first_only joins just the first saved network, without scanning (the
// one just chosen). If paired, the heartbeat then reaches the VM (retrying
// until the session runs). Nothing here wakes the screen.
app_wifi_join_t app_wifi_join_saved(int timeout_ms, bool first_only);
// When the last join that scanned, this one or the one at boot, found no saved
// network nearby (esp_timer_get_time()); 0 if it found one.
int64_t app_wifi_none_nearby_at(void);
// Drops the VM session and leaves Wi-Fi, so the radio can sleep;
// app_wifi_join_saved() brings both back. Returns false when busy.
bool app_wifi_nap(void);
#include "muse_wifi_portal.h"
#if CONFIG_MUSE_WIFI_PORTAL
// Called by the keeper with the setup gate held through radio restoration.
void app_portal_leave_wifi(void);
muse_portal_state_t app_portal_try_wifi(const char *ssid, const char *password, int timeout_ms);
#endif
// The setup operation gate, for Muse's phone setup writes (muse_ble.c): held
// while one runs, so none lands during or after Reset pairing's erase. Take
// waits up to wait_ms (never from the NimBLE host); true once held.
bool app_setup_gate_take(int wait_ms);
bool app_setup_gate_try(void);
void app_setup_gate_give(void);
// Changes whenever the pairing changes hands (a setup, a reset, an unpair), under that gate: work queued under an
// earlier setup can tell, and is dropped.
unsigned app_setup_generation(void);
// Starts the BLE server if needed and keeps it advertising (or not) for Muse's
// phone-setup service once setup is complete.
void app_ble_companion_set(bool advertise);
// A press of a control that can confirm pairing (the talk key, a second key, the prompt's on-screen Confirm).
// Returns true when a pairing waits for a press: the press is Link's then, and it confirms only if its control was
// seen up after the prompt was armed (up_seq: link_pairing_confirm_seq() as read then). talk_key: the talk key,
// which never confirms a re-setup outside setup mode: it only dismisses the prompt.
bool app_confirm_pairing_press(uint32_t up_seq, bool talk_key);
// The pairing prompt is up, so Muse shows it (muse_glue.c), whatever status comes meanwhile: from its arming until it's
// confirmed or its link ends, through a takeover's hello, never past its session's end. Any task, never waiting.
bool app_pairing_prompt_up(void);
// Full setup reset and reboot, from a worker task.
void app_reset_setup_async(void);
#endif

#if CONFIG_MUSE_GADGET_BLE_AUDIO
// The token proof's clear (mgcommands.h): erases the tokens, the proof key
// and the setup markers, then restarts into Link setup. From any task.
void app_gadget_clear_setup(void);
// The device session's credentials_update: config_set_token_pair() (one
// commit through the re-provisioning journal), refused (false) while the
// gadget is being set up again. From the mg worker.
bool app_gadget_store_session_tokens(const char *access_token, const char *refresh_token,
                                     uint64_t access_expires_at);
// The gadget is being set up again (a re-setup's journal begin until its
// commit has ended the old setup's sessions, or a rollback): the device
// session hands out no credentials meanwhile. From any task.
bool app_gadget_session_busy(void);
// The stored token pair, under the lock every pair read and write takes
// (config_get_token_pair()). From any task.
bool app_gadget_read_token_pair(char *access_token, size_t access_size, char *refresh_token,
                                size_t refresh_size, uint64_t *access_expires_at);
// The device key and its binding as setup stored them (mgcommands.h, Device
// session): standard base64 for the key and its id; all "" without a key.
typedef struct {
    char device_key[48];
    char key_id[28];
    char vm_id[65];
    char vm_kind[4];   // as setup stored it, at most 3 bytes on the wire; a longer kind can't be handed over
} app_session_binding_t;
// The device session's credential in one snapshot under that lock: the node
// id ("" if none stored), the pair with its expiry, the token proof key
// (hex, "" if none) and the device key binding, all one setup's. False with
// no pair, while a re-setup holds the pair (app_gadget_session_busy()), or
// with a device key that can't be read whole. From any task.
bool app_gadget_read_session_setup(char *node_id, size_t node_size, char *access_token,
                                   size_t access_size, char *refresh_token, size_t refresh_size,
                                   uint64_t *access_expires_at, char *proof_k_hex,
                                   size_t proof_k_size, app_session_binding_t *binding);
#endif

#if CONFIG_MUSE_ENABLED || CONFIG_HOMEHUB_VOICE
#include "muse_link.h"

// Looks up a VM credential from the paired account (want_vm: a VM id, or empty
// for the preferred VM). *vm_token is heap; free() it. host gets the server
// the device's control session dials (provisioned noise_host), the only one the
// credential may be sent to; false when it does not fit host_cap. *auth says
// how to authenticate: a keyed device returns its device key (the caller wipes
// it) and only its bound VM; an unusable stored key returns false with
// MUSE_DEVICE_AUTH_UNUSABLE.
bool app_vm_credentials(const char *want_vm, char *vm_id, size_t id_cap,
                              char *vm_name, size_t name_cap, char **vm_token,
                              char *host, size_t host_cap, muse_device_auth_t *auth);
#endif

#if CONFIG_HOMEHUB_PAIR_CONFIRM_CONSOLE
// Test rigs (pair_confirm_console.c): the setup button's short-press pairing confirm, pressed now. "confirmed", or
// why nothing was.
const char *app_console_pair_confirm(void);
#endif

#ifdef __cplusplus
}
#endif
