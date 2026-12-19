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

#include "esp_netif.h"
#include "wifi_known_auth.h"

typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t auth_mode;
    uint8_t kinds;   // every kind of access point the scan heard for it (wifi_mgr's own)
} wifi_scan_entry_t;

void wifi_mgr_init(void);

// Returns the STA esp_netif handle (NULL before wifi_mgr_init()). The pointer
// is stable for the lifetime of the process.
esp_netif_t *wifi_mgr_get_netif(void);

// Blocking connect to a network of this kind (wifi_known.h): with password
// for a secured one, none for an open or OWE one. Returns true if associated
// + got IP within timeout_ms; false at once ("unsupported_security") for a
// password that doesn't fit the kind, an unknown kind, or OWE on a build
// that can't join it.
bool wifi_mgr_connect(const char *ssid, const char *password, wifi_known_auth_t auth, int timeout_ms);

// Whether this build joins networks of this kind (OWE needs ESP-IDF's OWE
// station support; an unknown kind none).
bool wifi_mgr_joins(wifi_known_auth_t auth);

// Whether an access point of this auth mode asks for a password, as a scan
// list shows it: not an open or OWE one.
bool wifi_mgr_authmode_asks_password(uint8_t authmode);

// Cuts a join short, from another task: a wifi_mgr_connect() waiting for its
// join returns false at once (the cached access point kept), and a
// wifi_mgr_scan() in progress ends at once, with no scan to go by (-1). One
// that has not started waiting yet may miss it, so a caller that needs the
// join gone calls this until it is. Does nothing when neither is running.
void wifi_mgr_cancel_join(void);

// Why the last wifi_mgr_connect() failed, as far as the driver said, for
// setup's wifi_failed status (protocols/README.md): "not_found",
// "wrong_password", "unsupported_security", "no_ip" (joined, but no address
// in time) or "timeout" (nothing heard back in time); "" after a join that
// worked, or when the driver's reason says none of these. A string literal.
const char *wifi_mgr_last_join_failure(void);

// Seed the last channel used by a provisioned SSID. Connect will scan this
// channel first without pinning a BSSID, so mesh/router changes still fall
// back through the driver's normal fast scan.
bool wifi_mgr_seed_channel_hint(const char *ssid, uint8_t channel);

// Read the channel of the currently associated AP.
bool wifi_mgr_get_connected_channel(uint8_t *channel);
// Whether a cached access point for ssid (the one last joined, or a scan's
// strongest) that a join of this kind can take, last heard at min_rssi
// dBm or stronger, is there for wifi_mgr_connect() to go straight to rather
// than search for the network.
bool wifi_mgr_has_cached_ap(const char *ssid, wifi_known_auth_t auth, int min_rssi);

void wifi_mgr_disconnect(void);

bool wifi_mgr_is_connected(void);

// The network the connection in use is on (cap: 33 for any name). False when
// not connected.
bool wifi_mgr_connected_ssid(char *ssid, size_t cap);
// When the connection in use got its address (esp_timer time); 0 when not
// connected. A reconnect, to the same network or another, moves it.
int64_t wifi_mgr_connected_at_us(void);
// The connections to ssid (each that got an address) and the time connected
// to it in all, counted whichever networks were joined in between, for the
// few networks joined last; *epoch tells one count of a name from an earlier
// one, started over once the network had made room for others. False (and
// 0s) for a network not among them.
bool wifi_mgr_link_stats(const char *ssid, uint32_t *links, int64_t *connected_us, uint32_t *epoch);
// An answer from Muse's API just came in (vm_api): noted against the
// connection in use, if one is. wifi_mgr_link_answered_us(): when one last
// came in over a connection to ssid (as wifi_mgr_link_stats() counts them),
// 0 for none.
void wifi_mgr_note_answer(void);
int64_t wifi_mgr_link_answered_us(const char *ssid);
// Called (from the event loop) each time a connection gets its address, once
// it's counted: a short call, no flash.
void wifi_mgr_on_link_up(void (*hook)(void));
// Whether the access point the connection in use joined speaks WPA3 alone.
bool wifi_mgr_connected_wpa3_only(void);
// Holds the connection in use to WPA3 with protected management frames, for
// its reconnects too (a network just learned to be WPA3: wifi_mgr_connect()
// sets it for joins of one saved so).
bool wifi_mgr_require_wpa3(void);
// Whether the access point the connection in use joined broadcasts its name:
// heard by the last scan that named no network.
bool wifi_mgr_joined_ap_broadcasts(void);

// While wifi_mgr_connect() is joining a network, copies its name out and
// returns true.
bool wifi_mgr_joining(char *ssid, size_t cap);

// Synchronous scan. Caller passes a buffer; returns the number of unique
// SSIDs written (≤ max_entries) — per-BSSID records are collapsed to one entry
// per SSID (best RSSI), hidden/blank SSIDs dropped, ordered by RSSI desc.
// channel 0 scans every channel. A target_ssid probes for that network alone,
// which also finds it if it hides its name. Returns -1 if there's no scan to
// go by: none ran (another scan or a connect had the radio, no memory), it
// was cut short (the driver's scan-done said so: stopped, or ended by a
// disconnect or connect), or reading its records failed partway (nothing from
// it is used). Nothing of wifi_mgr's own cuts a scan short but a connect,
// which takes the radio from it (wifi_mgr_connect()) and wifi_mgr_cancel_join().
int wifi_mgr_scan(wifi_scan_entry_t *out, int max_entries, uint8_t channel,
                  const char *target_ssid);
// wifi_mgr_scan(), keeping the networks named in keep (n_keep of them: the
// saved ones) whatever max_entries leaves out: a place with more, stronger
// networks pushes none of them out. Names none of them in a probe.
int wifi_mgr_scan_keeping(wifi_scan_entry_t *out, int max_entries, uint8_t channel,
                          const char *target_ssid, const char *const *keep, int n_keep);

// Run a scan and store the results in the internal cache. Returns count.
int wifi_mgr_scan_and_cache(void);

// Run a scan and merge into the existing cache. Existing entries with the
// same SSID get updated RSSI (best-of). New SSIDs are appended. Cached
// entries not seen in the fresh scan are kept (BLE coex causes false
// negatives on this antenna). Returns total cache count, or 0 when no fresh
// scan completed.
int wifi_mgr_scan_and_merge_cache(void);

// Copy cached scan results out. Returns count copied.
int wifi_mgr_get_cached_scan(wifi_scan_entry_t *out, int max_entries);

// Whether the cached scan has this network, broadcasting its name.
bool wifi_mgr_cached_scan_has(const char *ssid);

// What kind of network ssid is, as the device hears it: WIFI_KNOWN_AUTH_PSK
// if an access point with that name asks for a password, in a scan for it
// alone or in the cached scan the phone picked it from (SAE if every one that
// does speaks WPA3 alone; UNSUPPORTED if it asks in a way no join here takes:
// WEP, WPA alone, enterprise); else OWE or OPEN, as they show it; UNKNOWN if
// neither heard it. Scans: takes seconds.
wifi_known_auth_t wifi_mgr_network_auth(const char *ssid);

// The kind a join of ssid takes by what the device's scans since boot (the
// pickers' and joins' own) heard of it, every kind of access point any heard,
// with the cached scan list's word added; no scan of its own. With a
// password: WPA3 alone (SAE) only where every access point heard asking for
// one speaks WPA3 alone; else WPA2 or better. Without one: OWE where an OWE access point was heard, else
// open. Where nothing heard takes such a join, the other kind's answer;
// unknown if nothing was heard.
wifi_known_auth_t wifi_mgr_heard_network_auth(const char *ssid, bool with_password);
