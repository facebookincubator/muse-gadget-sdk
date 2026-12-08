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

/*
 * The NVS records an owner leaves beside Link's pairing, by when they go. Every
 * image erases them when the gadget changes hands, with or without the Muse UI
 * or the board they belong to: the next image may read what this one never
 * writes. Header only, free of ESP-IDF.
 */

#pragma once

/* muse_settings.c's namespace: the Muse server, VM and device token set by
 * hand (a token set by hand wins over the pairing's account), and the owner's
 * opt-ins: Developer mode, the always-on wake word and photo notes. */
#define MUSE_SETTINGS_NS "muse"
#define MUSE_SETTINGS_KEY_HOST "host"
#define MUSE_SETTINGS_KEY_VM "vm"
#define MUSE_SETTINGS_KEY_TOKEN "token"
#define MUSE_SETTINGS_KEY_DEVELOPER "developer"
#define MUSE_SETTINGS_KEY_WAKEWORD "ww_on"
#define MUSE_SETTINGS_KEY_PHOTO_NOTES "photo_notes"
/* muse_passcode_esp.c: the passcode lock, in the same namespace, and its marker (set while the record has a
 * passcode on: a marker without its record boots locked). */
#define MUSE_SETTINGS_KEY_PASSCODE "passcode"
#define MUSE_SETTINGS_KEY_PASSCODE_SET "passcode_set"
/* muse_settings.c's own Wi-Fi network, kept only when Link's isn't there. */
#define MUSE_SETTINGS_KEY_SSID "ssid"
#define MUSE_SETTINGS_KEY_PASS "pass"

/* muse_clock.c: the owner's UTC offset, from their phone. */
#define MUSE_CLOCK_NS "muse_clock"
#define MUSE_CLOCK_KEY_OFFSET "off"

/* The WeatherXM WG1200's Muse-side records, in the Muse's own NVS partition
 * (wxm_boot_mgr.c): the station's last GPS fix (wg1200_station_gps.c), the
 * day's rain (wg1200_weather.c) and the custom card prompt
 * (wg1200_card_prompt.c). WeatherXM's stock NVS is never written. */
#define WG1200_NS "wxm_weather"
#define WG1200_KEY_GPS "wx_gps"
#define WG1200_KEY_DAILY "wx_daily"
#define WG1200_KEY_CARD_PROMPT "card_prompt"

/* {namespace, key} initializer lists. */

/* Before the pairing's erase (main/owner_data.c): these go even if the reset then fails. Also the HID keymap the
 * owner's phone set (mg_ble.c's NVS_NS and NVS_HID_MAP). */
#define MUSE_OWNER_KEYS                                                                     \
    {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_HOST}, {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_VM},     \
        {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_TOKEN},                                          \
        {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_DEVELOPER},                                      \
        {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_WAKEWORD},                                       \
        {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PHOTO_NOTES}, {MUSE_CLOCK_NS, MUSE_CLOCK_KEY_OFFSET}, \
        {"mg", "hid_map"}, {WG1200_NS, WG1200_KEY_GPS}, {WG1200_NS, WG1200_KEY_DAILY},        \
        {WG1200_NS, WG1200_KEY_CARD_PROMPT}

/* Only once the pairing's erase is verified (main/config_store.c): a reset that fails keeps the lock. The marker
 * before the record, as muse_passcode_esp.c erases them: a cut between leaves a record (read and marked again), never
 * a marker alone. */
#define MUSE_OWNER_LOCK_KEYS                                                                          \
    {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASSCODE_SET}, {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASSCODE}

/* With the pairing's Wi-Fi, on a reset that forgets it (main/config_store.c); an unpair keeps them. */
#define MUSE_OWNER_WIFI_KEYS {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_SSID}, {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASS}
