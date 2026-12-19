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

#include "cJSON.h"

// sdk_token may be NULL; when set it rides on the encrypted pairing_confirmed
// status so the app can present it at device-token mint.
void link_pairing_init(const char *node_id, const char *device_id,
                       const char *mac, const char *firmware_version,
                       const char *sdk_token);
void link_pairing_reset(void);
void link_pairing_add_device_info(cJSON *root);

// What provision_v2 needs of Wi-Fi, as device_info's "wifi" reports it
// (protocols/README.md, Gadget setup over Muse Link). Required is every
// non-gadget build's behaviour, and device_info then omits the field.
typedef enum {
    LINK_WIFI_REQUIRED = 0,
    LINK_WIFI_OPTIONAL,   // no ssid: token-only provisioning
    LINK_WIFI_NONE,       // a BLE-only gadget: ssid must be absent
} link_wifi_mode_t;

// Gadget builds call this before BLE starts: the Wi-Fi mode, and whether the
// device also serves the musegadgets service (device_info "mgcommands": 1).
void link_pairing_set_gadget(link_wifi_mode_t wifi, bool mgcommands);
link_wifi_mode_t link_pairing_wifi_mode(void);
bool link_pairing_mgcommands(void);

bool link_pairing_plaintext_setup_blocked(void);

// *response_json is cJSON's printed text: the caller frees it with cJSON_free.
const char *link_pairing_handle_client_hello(cJSON *root, char **response_json);
const char *link_pairing_decrypt_command(cJSON *root, char **plaintext_json);
// Successful confirmation transitions return an opaque nonzero session token.
uint32_t link_pairing_handle_client_finished(void);
bool link_pairing_confirmation_required(void);
// Arm physical input only after the encrypted prompt has been emitted.
bool link_pairing_arm_confirmation(uint32_t generation);
// A dismissed prompt: no press confirms it any more (its session ends with the
// link).
void link_pairing_disarm_confirmation(uint32_t generation);
// The prompt is armed and waits for its press (not dismissed, not expired), for
// the displays: it never waits on the pairing lock. Every change of the armed
// state is stored under that lock, so while another task holds it this returns
// the current state.
bool link_pairing_confirmation_armed(void);
// The prompt's armings, counted: read it as a control is sampled up. Lock-free, any task.
uint32_t link_pairing_confirm_seq(void);
// The session that ran out with its link up (its deadline passed, or it was dismissed before its prompt armed: its
// token kept until a reset or the next hello), else 0. A prompt it held ended with it (app.c). Any task: it never waits
// on the pairing lock, as link_pairing_confirmation_armed().
uint32_t link_pairing_ran_out_session(void);
// Before BLE starts, from a status display whose refresh takes longer than a
// press (e-paper): each prompt it shows takes a press only once it reports
// the prompt on its panel (link_pairing_prompt_presented), which counts as a
// new arming, so a press seen up only while it was drawing confirms nothing.
void link_pairing_set_late_prompt(void);
void link_pairing_prompt_presented(void);
// The same, from a display whose prompt another task can hide (an image over
// it): epoch is link_pairing_prompt_epoch() read in the same step, under the
// display's own lock, that found the prompt on its panel; a report whose epoch
// a hiding has passed since is stale and arms nothing.
void link_pairing_prompt_presented_at(uint32_t epoch);
uint32_t link_pairing_prompt_epoch(void);   // lock-free, any task
// That display covered the prompt (an image over it): no press counts until it
// reports the prompt on its panel again. Call it in the same step (under the
// display's lock) that puts the cover on, before the cover shows.
void link_pairing_prompt_hidden(void);
// Run at each arming, before it takes a press (the button read now, on the
// arming's task: button_read_now): true if it read the button. False (a read
// under way, a failed read): the arming takes a press only once the button
// task's next read reports it (link_pairing_button_read). Set before BLE
// starts.
void link_pairing_set_arm_hook(bool (*hook)(void));
// The button read up or down under arming seq (link_pairing_confirm_seq() read
// before the read): an arming of seq waiting on its read takes presses now.
// Lock-free, any task.
void link_pairing_button_read(uint32_t seq);
// Only a press that began after the prompt was armed confirms it, on every
// build: up_seq is link_pairing_confirm_seq() read before the press's control
// was last seen up (its last up sample before the press), so one seen up only
// before the prompt now armed (a press already down or under way when it
// armed) confirms nothing. Home Link's prompt has its window; a Muse Gadget's
// (CONFIG_MUSE_GADGET_BLE_AUDIO) has no timer.
uint32_t link_pairing_confirm_active_session(uint32_t up_seq);
// The session a press that would end the prompt instead (a dismiss) ends, checked in one step: the armed prompt's if
// the press was seen up under its showing; with no showing armed (a takeover's hello still answered or its
// confirm_required still going out, or its session ran out with its link up, the prompt still up), the session as it
// is if the press was seen up since the last arming; else 0.
uint32_t link_pairing_dismiss_session(uint32_t up_seq);
// A dismiss of session generation while its confirm_required still goes out (nothing armed): the session runs out
// now, as at its deadline, its pairing_confirm_timeout sealed after that confirm_required, so the arm after the send
// finds nothing and the sender ends it (the sealed status, then the drop). False if it isn't in that step.
bool link_pairing_dismiss_unarmed(uint32_t generation);
bool link_pairing_session_confirmed(void);
uint32_t link_pairing_mark_provisioning_active(void);
// A nonzero token binds a worker to its originating provisioning session.
// Zero queries the current state for UI/timeout bookkeeping only.
bool link_pairing_provisioning_session_valid(uint32_t generation);
bool link_pairing_extend_provisioning_deadline(uint32_t generation);
// Validate and commit the final local NVS marker under the pairing lock.
// The callback must not perform network/BLE operations or re-enter pairing.
bool link_pairing_commit_provisioning(uint32_t generation, bool (*commit)(void));
// Whether generation's provisioning committed: a session a persistent Link keeps after auth_ok.
bool link_pairing_session_committed(uint32_t generation);

// Tokens bind deferred work to one handshake phase, including expiry cleanup.
// Finished, physical confirmation, and provisioning invalidate earlier work
// without changing encryption keys or record counters.
uint32_t link_pairing_session_generation(void);
bool link_pairing_session_is_current(uint32_t generation);
// Record tokens remain valid across phase changes, until encryption keys reset.
bool link_pairing_record_session_is_current(uint32_t generation);
bool link_pairing_reset_session(uint32_t generation);

const char *link_pairing_sign_factory_test(void);

// Returns NULL when no encrypted setup session is ready. The caller owns the
// result, cJSON's printed text: it frees it with cJSON_free.
// A nonzero generation rejects stale work atomically with encryption; zero
// retains the generic status API for the currently active session.
// reason, when not NULL or "", adds why: {"type":"status","status":…,"reason":…}.
char *link_pairing_encrypt_status(const char *status, const char *reason, uint32_t generation,
                                  uint32_t *record_generation);
char *link_pairing_encrypt_json(const char *plain_json, uint32_t generation,
                                uint32_t *record_generation);
