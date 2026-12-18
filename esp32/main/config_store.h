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
#include <stdint.h>
#include <stddef.h>
#include <stdint.h>

#include "device_key.h"

// Persistent key/value config stored in NVS.
// Setup keys: ssid, password, wifi_auth, wifi_channel, wifi_others, wifi_hidden,
// wifi_proxy and a Wi-Fi trial's wifi_trial, wifi_trial_f, wifi_trial_o,
// wifi_trial_r, wifi_trial_n (see wifi_known.h), access_token, refresh_token,
// vm_url, username, api_url, api_url_v2, noise_host, setup_complete, and on
// gadgets setup_wifi ("skipped" after token-only setup) and mg_proof_k (the
// token proof key, hex). Device-level keys are preserved by
// config_clear_pairing(), config_unpair(), config_clear_setup() and
// config_clear_failed_setup().
// Device key: dev_key and dev_key_id (standard base64), bound_vm_id and
// bound_vm_kind (the kind name the app sent; device_key.h), always written
// and cleared as a set.
// auth_token is a legacy alias from early Link firmware and is only kept
// long enough to migrate by minting a device token pair.
// All getters return true on success and write a NUL-terminated string
// of up to (buf_size - 1) bytes into out. Missing keys return false.

// The avatar face's picture, the Muse's name, the face pick and its Size
// (mg_face.h) live in a namespace of their own and go with the pairing:
// config_clear_pairing() and config_clear_setup() erase it, and so does
// config_erase_face() (a completed Link setup, the console's face.erase).
#define CONFIG_STORE_FACE_NS "mg_face"
bool config_erase_face(void);

// True for a key this store keeps in its namespace: the pairing and its re-provisioning journal, the setup marker, the
// reset's intent, Wi-Fi and the device key. Each scope of an unpair or reset erases these in its own order; an owner
// change's sweep of the namespace (owner_data_forget_late()) leaves them, and erases every other key there.
bool config_store_owns(const char *key);

typedef enum {
    CONFIG_KEY_LOOKUP_ERROR = -1,
    CONFIG_KEY_NOT_FOUND = 0,
    CONFIG_KEY_FOUND = 1,
} config_key_lookup_t;

typedef enum {
    // No device key: the device is unkeyed and may use any VM.
    CONFIG_DEVICE_KEY_ABSENT = 0,
    // All four keys present and well formed.
    CONFIG_DEVICE_KEY_PRESENT,
    // Partly present, malformed, or unreadable. Callers treat the device as
    // keyed with no usable binding: connect nowhere, never fall back to the
    // keyless path.
    CONFIG_DEVICE_KEY_UNUSABLE,
} config_device_key_state_t;

void config_store_init(void);

// True when config_store_init() brought NVS up with encryption.
bool config_store_encrypted(void);

bool config_get_str(const char *key, char *out, size_t buf_size);
bool config_set_str(const char *key, const char *value);

// What frees NVS for a setting that doesn't fit (ESP_ERR_NVS_NOT_ENOUGH_SPACE): diagnostics, never a
// setting. True: it freed something, so the write goes again, once. NULL (the default): nothing does.
typedef bool (*config_make_room_t)(void);
void config_store_set_make_room(config_make_room_t make_room);
bool config_erase_key(const char *key);
config_key_lookup_t config_key_lookup(const char *key);

// Stores a refreshed token pair (access_token and refresh_token: the device
// session's credentials_update) and its access_expires_at (unix seconds; 0:
// none, and none is kept) in one commit through the re-provisioning journal
// below, K and node_id unchanged: a failed write or
// a power cut before the commit leaves the old pair and expiry. False if it
// wasn't stored (the old pair stays), and while a journal is open (a re-setup).
bool config_set_token_pair(const char *access_token, const char *refresh_token, uint64_t access_expires_at);
// The stored pair's access_expires_at (the committed one while a journal is
// open), 0 if none.
uint64_t config_get_token_expires(void);
// The stored token pair, never half of two: while the re-provisioning
// journal is open, the committed pair it keeps aside. (Builds of the device session
// before 3.1 journalled an update in "tok_update": config_store_init()
// finishes one such a build left, and this reads it while NVS refuses.)
// False if there's no pair (or it doesn't fit).
bool config_get_token_pair(char *access_token, size_t access_size, char *refresh_token, size_t refresh_size);
// The committed refresh token alone (the one kept aside while a journal is
// open), whether or not its access token is still there: FOUND (in out),
// NOT_FOUND, or LOOKUP_ERROR when it can't be read.
config_key_lookup_t config_get_refresh_token(char *out, size_t size);
// The node id stored with that pair (and K, on a gadget) by setup
// (identity.h), the same way: while the journal is open, the committed
// setup's, kept aside, never the one a setup in progress wrote (the
// credentials a gadget hands over name the id its
// current pair is for). False if none is stored (not set up, or set up by
// firmware that stored none).
bool config_get_node_id(char *out, size_t size);
// The same, telling none stored (NOT_FOUND) from one there but unreadable
// (LOOKUP_ERROR): out is filled only when FOUND.
config_key_lookup_t config_read_node_id(char *out, size_t size);
// The token proof key ("mg_proof_k", hex) the same way: while the journal is
// open, the committed setup's, kept aside, so a proof and the pair it unlocks
// are always one setup's. False if none is stored.
bool config_get_proof_key_hex(char *out, size_t size);

// Pairing convenience: removes tokens (and the token proof key), vm_url,
// username, account-specific endpoint overrides, and, on a set-up gadget,
// the avatar face (an unset one's was set by hand, and stays).
// WiFi credentials, the device key and its VM binding, and any device-level
// keys are preserved: a refused refresh token is an unauthenticated server
// signal and must not erase the device key. A Wi-Fi setup staged and never
// committed (SETUP_STAGED_KEY without the setup marker) is the exception: its
// binding goes. False, with nothing erased, when the setup marker (or, unset,
// the staged mark) can't be read.
bool config_clear_pairing(void);

/* NVS too full for an owner reset's records (its intent here, the owner data
 * wipe's marks): erases the last owner's entries a set-up gadget can do
 * without, so boot still sees it set up if power is cut meanwhile: the avatar
 * face (on a set-up gadget only: an unset one's was set by hand), the account
 * name, the SDK hint, avatar sync's VM, the refresh token and, for an unpair
 * or reset (forget_wifi), every Wi-Fi entry but the network's name. false:
 * one wouldn't erase, or a writer is mid-write. */
bool config_make_room_for_reset(bool forget_wifi);

// Unpair: config_clear_pairing(), the saved Wi-Fi (every network, a trial's
// records, a token-only setup's skip) and the setup-complete marker last, so
// the device can pair again and keeps none of its owner's networks. The device
// key is preserved: a revoked token's unpair (an unauthenticated rejection), a
// boot that finishes an unpair or a setup cut short, NOT an owner reset.
// Returns true only after every key is durably erased and a readback reports
// it absent.
bool config_unpair(void);

// A failed setup's clean-up: persist the reset intent, remove and verify ALL
// credentials, then the binding, then the intent, as config_clear_setup() does,
// but the network the setup saved stays (setup and Wi-Fi trial rules). A
// failed reset refuses config writes, binding replacement, and keyless
// fallback until resumed. Callers serialize resets/credential writes with
// their operation gate/auth lock.
bool config_clear_failed_setup(void);

// config_unpair() for an unpair that ends in a restart (a revoked token's):
// from here no config write until the restart, so a network saved meanwhile
// never comes back, as a reset that forgets Wi-Fi does; reads and erases go on.
// A writer already inside NVS could still land after the erase: then nothing
// is erased, false (config_writers_active() says so), and the caller tries
// again once it's done.
bool config_unpair_until_restart(void);
// A config write is under way (admitted before a hold, not yet done).
bool config_writers_active(void);
// Hold config writes until a restart, as config_unpair_until_restart() does,
// with nothing erased yet.
void config_hold_writes_until_restart(void);
// An owner reset's record is durably stored, so boot finishes it. The one
// rule every reset that fails part-way restarts by: a restart only for a
// stored record or a finished reset; anything else keeps writes held and
// queues the whole reset again (its record first, then the erase).
bool config_owner_reset_recorded(void);

// Resume an interrupted owner reset as an unpair (every record: Wi-Fi too). Call immediately
// after config_store_init(), before WiFi, identity or any credential consumer.
// Boot only: runtime callers must not reopen writes with this function.
// False means pending/unreadable reset state: do not start networking/provisioning;
// retry later. A fresh NVS namespace or absent marker succeeds without writes.
bool config_resume_owner_reset(void);
// The same, with forget_wifi_copies (the Wi-Fi driver's and Muse's own copies
// of the networks, outside this store) run first when there is a record to
// finish, so a power cut meanwhile leaves it for the next boot; its failure
// fails the resume.
bool config_resume_owner_reset_forgetting(bool (*forget_wifi_copies)(void));

// Every owner-started unpair and factory reset: removes WiFi, tokens, the token
// proof key, vm_url, username, endpoint overrides, the setup-complete and
// Wi-Fi-skipped markers, and the device key with its VM binding. Uses the same
// durable, resumable owner-reset protocol as config_clear_failed_setup(), with
// the forget-WiFi scope.
// Returns true only after every credential is durably erased and read back
// absent. Device-level keys (identity, time floor, settings) are preserved.
// Reboot after success: writes stay frozen until boot resumes, preventing
// queued WiFi saves from undoing it. An in-flight config writer makes reset
// return false with intent retained; retry once that writer finishes, or let
// the next boot finish the reset.
bool config_clear_setup(void);

// Device key. config_set_device_key() writes all four keys, or clears them
// all and returns false. The getters decode and validate what NVS holds and
// return false with the output zeroed on any failure; callers wipe the key
// after use. While a re-provisioning journal is open they read the committed
// setup's binding, the one kept aside (as config_get_token_pair() does).
bool config_set_device_key(const device_key_binding_t *binding);
config_device_key_state_t config_device_key_state(void);
bool config_get_device_key(uint8_t out[DEVICE_KEY_BYTES]);
bool config_get_device_key_id(uint8_t out[DEVICE_KEY_ID_BYTES]);
// vm_id_cap must be at least DEVICE_KEY_VM_ID_MAX + 1. kind may be NULL.
// kind and kind_name (DEVICE_VM_KIND_NAME_MAX + 1 bytes) may be NULL.
bool config_get_bound_vm(char *vm_id, size_t vm_id_cap, device_vm_kind_t *kind,
                         char *kind_name);
// Removes the device key and its binding, verified absent like the setup
// clears.
bool config_clear_device_key(void);
// The binding as setup stored it (standard base64 for the key and its id, the
// VM's id and kind as sent), for the gadget's device session to hand over:
// PRESENT with all four filled, ABSENT with all empty, or UNUSABLE (partly
// stored, malformed, unreadable, or a value that doesn't fit its buffer) with
// all wiped. Journal-aware like the getters above.
config_device_key_state_t config_get_device_key_text(char *key_b64, size_t key_cap,
                                                     char *key_id_b64, size_t key_id_cap,
                                                     char *vm_id, size_t vm_id_cap,
                                                     char *vm_kind, size_t vm_kind_cap);

bool config_is_provisioned(void);
/* Tokens in NVS a boot left the gadget unset with (a Wi-Fi setup's staged ones
 * it couldn't drop, or whose mark it couldn't read, a pair it couldn't mark set
 * up, or a setup it couldn't clear yet because an update still to be verified
 * couldn't be kept, app.c): until a setup stores its own pair,
 * config_is_provisioned() and config_get_token_pair() read none and
 * config_set_up_or_unreadable() reads set up. Until the restart; the next boot
 * decides again. */
void config_withhold_credentials(void);
bool config_credentials_withheld(void);
/* The setup marker, read as one of three: set up, verifiably unset, or unknown
 * (any NVS error but "not found", or a value that doesn't read). A boot that
 * reads it unknown holds the setup (config_hold_setup()): until the restart it
 * reads unknown everywhere, whatever a later read says, and its tokens are
 * withheld. Unknown is neither: nothing a set-up device does (its tokens, its
 * Wi-Fi trial's verdict) and nothing an unset one does (a setup window, setup
 * advertising, a first setup, an unfinished setup's clear) happens on it; an
 * owner's reset still does. */
typedef enum { CONFIG_SETUP_UNSET, CONFIG_SETUP_DONE, CONFIG_SETUP_UNKNOWN } config_setup_t;
config_setup_t config_setup_state(void);
/* While held, the store itself refuses what would decide the setup: no pairing erase (config_clear_pairing(), and
 * so every unpair and unfinished-setup clear), no owner reset record, no setup marker, no token pair. Only the
 * owner's own reset lifts the hold first (config_release_setup_hold()). */
void config_hold_setup(void);
bool config_setup_held(void);
void config_release_setup_hold(void);
/* config_setup_state() is CONFIG_SETUP_DONE. */
bool config_setup_complete(void);
/* config_setup_state() is CONFIG_SETUP_UNSET: what only an unset device does asks this. */
bool config_setup_unset(void);
/* Not verifiably unset (!config_setup_unset()): who fails closed asks this, so an unreadable marker never reads as
 * unset. */
bool config_setup_complete_or_unreadable(void);
/* Set up by Link setup, failing closed: its marker or a device token, or
 * either of them there but unreadable. A namespace never written reads unset. */
bool config_set_up_or_unreadable(void);
bool config_mark_setup_complete(void);
bool config_clear_setup_complete(void);
// Token-only gadget setup records that it skipped Wi-Fi, so boot recovery
// keeps a setup without Wi-Fi credentials.
bool config_wifi_skipped(void);
bool config_mark_wifi_skipped(void);
/* A Wi-Fi setup's credentials stored before its VM check and owner wipe (app.c on_provision): until the setup marker,
 * boot drops them (setup_boot.h), never taking them for a pair from older firmware. Goes with the pairing. */
#define SETUP_STAGED_KEY "setup_staged"
bool config_mark_setup_staged(void);
/* True when the mark is there or can't be read: a boot never promotes a pair it can't rule out as staged. */
bool config_setup_staged_or_unreadable(void);
/* The mark's value once the setup's commit has begun (app.c commit_setup()): what was set by hand goes from there, so
 * a boot that finds it finishes the setup rather than drop it. */
#define SETUP_STAGED_COMMITTING "commit"
bool config_mark_setup_committing(void);

// Re-provisioning a set-up gadget (protocols/README.md, Gadget setup v2): its
// provisioning overwrites Link's setup keys (the tokens, the proof key, the
// Wi-Fi-skipped marker, the username and endpoint overrides, vm_url and the
// SDK token hint, the node id) one at a time, while the device stays set
// up; the device session's token updates use it too (config_set_token_pair()). NVS writes
// one key atomically, not several, so begin copies the old values aside
// (rp_*) and then writes the journal marker rp_open; the provisioning
// commit's last step is commit, which erases the marker: the commit point.
// Until then rollback copies the old values back, and so does recover at
// boot after a power loss, so the device is never left with parts of two
// setups. Wi-Fi networks are not part of it. config_clear_pairing() and
// config_clear_setup() erase the journal first. begin refuses while an earlier
// owner change's marks (app.c's owner_wipe and mg_q_forget) are still there or
// can't be read: that cleanup is owed first (boot does it).
bool config_reprovision_begin(void);
bool config_reprovision_open(void);
// The journal as one read tells it (a read that fails is tried once more):
// open, closed, or unknown (it can't be read).
typedef enum {
    CONFIG_JOURNAL_CLOSED = 0,
    CONFIG_JOURNAL_OPEN = 1,
    CONFIG_JOURNAL_UNKNOWN = 2,
} config_journal_t;
config_journal_t config_reprovision_state(void);
bool config_reprovision_commit(void);
// true once no journal is open (the old values are back, or none was open). The marks a re-setup's commit wrote
// before the commit point (app.c's owner_wipe and mg_q_forget) are erased too, verified, before the journal goes;
// recover clears them the same way. A token update's journal leaves them, at once or at boot (config_set_token_pair()).
// A journal whose kind (rp_token) can't be read stays open: false, the marks left as they are.
bool config_reprovision_rollback(void);
typedef enum {
    CONFIG_RECOVER_NONE = 0,       // no journal was open
    CONFIG_RECOVER_RESTORED = 1,   // the old setup is back
    CONFIG_RECOVER_FAILED = 2,     // the journal stays open: the old setup is still the one kept aside
} config_recover_t;
// At boot, before anything reads the setup.
config_recover_t config_reprovision_recover(void);
// After boot's recovery: whether the owner change's marks beside the journal (app.c's owner_wipe and mg_q_forget)
// count now. True once it found no journal open, or put back a token update's (which leaves an earlier owner change's
// marks); false before it ran, while a journal is still open or unread, and once it put a re-setup back (its rollback
// erased that setup's marks, verified, and none begins beside owed ones).
bool config_reprovision_marks_count(void);
