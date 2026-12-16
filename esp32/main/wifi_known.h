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
#include "network_proxy.h"
#include "wifi_known_auth.h"

// The Wi-Fi networks this device remembers, most recently joined first.
// The first is kept in the "ssid" and "password" keys, as before, so code
// that only knows one network still finds it; "wifi_hidden" says whether it
// broadcasts its name ("1" hidden, "0" not; absent for one set up by firmware
// before this list, which never stored it), and "wifi_auth" says what kind of
// network it is (wifi_known_auth_t). The rest are a JSON list in
// "wifi_others". "wifi_channel" belongs to the first network and is erased
// whenever a different network becomes first.
//
// Each record also carries its proxy; the first record uses "wifi_proxy",
// bound to its SSID so old firmware reordering cannot move the proxy.
// These read and write NVS: call them only from tasks with internal-RAM
// stacks.

#define WIFI_KNOWN_MAX 8
#define WIFI_KNOWN_SSID_MAX 32
#define WIFI_KNOWN_PASS_MAX 64

typedef struct {
    char ssid[WIFI_KNOWN_SSID_MAX + 1];
    char password[WIFI_KNOWN_PASS_MAX + 1];
    network_proxy_config_t proxy;
    wifi_known_auth_t auth;
    bool hidden;          // joined by name; doesn't show in scans
    // Whether it's hidden isn't known: set up by firmware before this list
    // (which never stored it), or by a setup no scan had shown it to. Asked
    // for by name until a scan shows it, not hidden then.
    bool hidden_unknown;
} wifi_known_net_t;

typedef struct {
    int count;
    wifi_known_net_t nets[WIFI_KNOWN_MAX];
} wifi_known_list_t;

// Creates the lock. Call once, after config_store_init().
void wifi_known_init(void);

// Reads the list. Returns the count (0 if nothing is saved).
int wifi_known_load(wifi_known_list_t *list);

#define WIFI_KNOWN_HIDDEN_UNKNOWN (-2)

// Puts a network first, adding it or moving it up, and drops the oldest
// beyond WIFI_KNOWN_MAX. hidden: 1 or 0 sets the flag (and so whether it's
// hidden is known), -1 keeps the saved one (0 for a new network),
// WIFI_KNOWN_HIDDEN_UNKNOWN says it isn't known. A saved network keeps its
// proxy, unless it
// changed between secured and not (an open network now, or the reverse).
// Refused when the password doesn't fit the kind. A trial
// (wifi_known_trial_begin()) stays: a person's edit ends it
// (app_wifi_set_credentials()), a setup's own save doesn't.
bool wifi_known_remember(const char *ssid, const char *password, wifi_known_auth_t auth, int hidden);

// Forgets one network. If it was first, the next one takes its place.
// Returns false only if saving failed. Ends a trial.
bool wifi_known_forget(const char *ssid);

// Forgets every network, and any trial.
bool wifi_known_forget_all(void);

// Forgets every network but ssid, which stays as saved (its password, kind,
// proxy, whether it's hidden), and any trial: what was saved before has
// nothing to go back to. False when ssid isn't saved, the list can't all be
// read, or a step isn't stored.
bool wifi_known_keep_only(const char *ssid);

// Clears the passwords from a list before it goes out of scope.
void wifi_known_wipe(wifi_known_list_t *list);

// A copy of the saved networks to put back later (NULL without memory, or
// when part of the list can't be read):
// wifi_known_put_back() saves the list as it was then (needing nothing read)
// and frees the copy, wifi_known_drop() only frees it.
wifi_known_list_t *wifi_known_snapshot(void);
bool wifi_known_put_back(wifi_known_list_t *snapshot);
void wifi_known_drop(wifi_known_list_t *snapshot);

// A setup's network is on trial from before the setup saves it until Muse
// answers over it (or the setup's own check did): wifi_known_trial_begin()
// keeps the networks saved before (before, a wifi_known_snapshot() taken
// ahead of the setup's save) in NVS, so a power cut at any point leaves them
// there to go back to. Nothing saved before: no trial, as there's nothing to
// go back to. A trial already running keeps its copy (the networks from
// before the first setup Muse hasn't answered since) and takes the new
// network's name; wifi_known_trial_rename() gives it back the old one (a setup
// that failed). wifi_known_trial_end() ends it, keeping the networks as they
// are; wifi_known_trial_revert() ends it by saving the networks from before
// again (false if it couldn't, the trial left for a later try). Forgetting a
// network ends it too, so a revert never brings a forgotten one back.
bool wifi_known_trial_begin(const wifi_known_list_t *before, const char *ssid);
bool wifi_known_trial_rename(const char *ssid);
// Whether a trial is running, and its network's name (cap: WIFI_KNOWN_SSID_MAX + 1).
bool wifi_known_trial_ssid(char *ssid, size_t cap);
bool wifi_known_trial_end(void);
bool wifi_known_trial_revert(void);
// A revert owed (a re-setup a power cut stopped, whose old setup boot put
// back): kept until the networks from before are back, so nothing, not even
// Muse answering over the network on trial, keeps that network. False if it
// couldn't be stored (or no trial runs).
bool wifi_known_trial_owe_revert(void);
// Takes an owed revert back (the failed setup that owed it put the networks
// back itself). False if it couldn't be erased.
bool wifi_known_trial_owe_clear(void);
bool wifi_known_trial_revert_owed(void);
// Counts joins of the network on trial (added: how many more); the total
// since the trial took that name.
int wifi_known_trial_joins(int added);
#define WIFI_KNOWN_TRIAL_UNSTORED (-2)
// The joins counted so far, read alone (0 with none counted);
// WIFI_KNOWN_TRIAL_UNSTORED if the count can't be read.
int wifi_known_trial_joins_read(void);
// The same for the trial of network ssid alone: -1 (nothing counted) if
// none of that name runs, WIFI_KNOWN_TRIAL_UNSTORED if its count couldn't be
// read or stored (nothing written over it).
int wifi_known_trial_count_joins(const char *ssid, int added);

// Whether a network named ssid is saved (*found) and its kind. False when
// the saved networks couldn't be read well enough to tell.
bool wifi_known_lookup(const char *ssid, bool *found, wifi_known_auth_t *auth);

// Existing remembered networks only. NULL is not an Off setting. A trial
// stays, as for wifi_known_remember().
bool wifi_known_set_proxy(const char *ssid, const network_proxy_config_t *proxy);
bool wifi_known_get_proxy(const char *ssid, network_proxy_config_t *out);

// The proxy a join of ssid as this kind of network uses: the saved network's,
// unless the saved one was secured and this join isn't, or the reverse
// (another network under the same name), which gets none. Saving the network
// with that change drops its proxy too (wifi_known_remember).
bool wifi_known_join_proxy(const char *ssid, wifi_known_auth_t auth, network_proxy_config_t *out);
