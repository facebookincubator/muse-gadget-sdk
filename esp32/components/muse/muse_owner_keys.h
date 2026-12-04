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
 * The NVS records Muse keeps for its owner beside Link's pairing. Every image
 * erases them when the gadget changes hands (main/owner_data.c), with or
 * without the Muse UI or the board they belong to: the next image may read
 * what this one never writes. Header only, free of ESP-IDF.
 */

#pragma once

/* muse_settings.c: the Muse server, VM and device token set by hand. A token
 * set by hand wins over the pairing's account. */
#define MUSE_SETTINGS_NS "muse"
#define MUSE_SETTINGS_KEY_HOST "host"
#define MUSE_SETTINGS_KEY_VM "vm"
#define MUSE_SETTINGS_KEY_TOKEN "token"

/* The WeatherXM WG1200's Muse-side records, in the Muse's own NVS partition
 * (wxm_boot_mgr.c): the station's last GPS fix (wg1200_station_gps.c), the
 * day's rain (wg1200_weather.c) and the custom card prompt
 * (wg1200_card_prompt.c). WeatherXM's stock NVS is never written. */
#define WG1200_NS "wxm_weather"
#define WG1200_KEY_GPS "wx_gps"
#define WG1200_KEY_DAILY "wx_daily"
#define WG1200_KEY_CARD_PROMPT "card_prompt"

/* {namespace, key} for each, as an initializer list. */
#define MUSE_OWNER_KEYS                                                                     \
    {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_HOST}, {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_VM},     \
        {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_TOKEN}, {WG1200_NS, WG1200_KEY_GPS},             \
        {WG1200_NS, WG1200_KEY_DAILY}, {WG1200_NS, WG1200_KEY_CARD_PROMPT}
