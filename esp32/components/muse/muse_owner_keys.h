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
 * What an owner change keeps of the Muse's NVS (main/owner_data.c). It erases every other entry there, whichever image
 * or component wrote it: a setting added later goes too, with no list to update. An entry is kept for the unit, never
 * for its owner: the unit's calibration and firmware state, its maker's SDK token, and the wipe's own marks. Header
 * only, free of ESP-IDF.
 */

#pragma once

/* muse_settings.c's namespace (the Muse server, VM and device token set by hand, the owner's opt-ins and settings),
 * shared with the passcode lock (muse_passcode_esp.c). */
#define MUSE_SETTINGS_NS "muse"
#define MUSE_SETTINGS_KEY_HOST "host"
#define MUSE_SETTINGS_KEY_VM "vm"
#define MUSE_SETTINGS_KEY_TOKEN "token"
#define MUSE_SETTINGS_KEY_DEVELOPER "developer"
#define MUSE_SETTINGS_KEY_WAKEWORD "ww_on"
#define MUSE_SETTINGS_KEY_PHOTO_NOTES "photo_notes"
#define MUSE_SETTINGS_KEY_PASSCODE "passcode"
#define MUSE_SETTINGS_KEY_PASSCODE_SET "passcode_set"   /* 1 while the record has a passcode on */
/* muse_settings.c's own Wi-Fi network, kept only when Link's isn't there. */
#define MUSE_SETTINGS_KEY_SSID "ssid"
#define MUSE_SETTINGS_KEY_PASS "pass"

/* muse_clock.c: the owner's UTC offset and clock style, from their phone. */
#define MUSE_CLOCK_NS "muse_clock"
#define MUSE_CLOCK_KEY_OFFSET "off"

/* The WeatherXM WG1200's Muse-side records, in the Muse's own NVS partition (wxm_boot_mgr.c): the station's last GPS
 * fix (wg1200_station_gps.c), the day's rain (wg1200_weather.c) and the custom card prompt (wg1200_card_prompt.c).
 * WeatherXM's stock NVS is never written. */
#define WG1200_NS "wxm_weather"
#define WG1200_KEY_GPS "wx_gps"
#define WG1200_KEY_DAILY "wx_daily"
#define WG1200_KEY_CARD_PROMPT "card_prompt"

/* Link's own store (main/config_store.c). */
#define MUSE_LINK_NS "homehub"

/* {namespace, key} initializer lists; a NULL key is the whole namespace. */

/* Kept by every owner change. */
#define MUSE_KEEP_KEYS                                                                                          \
    {"phy", NULL},                     /* ESP-IDF's RF calibration for this unit */                              \
    {"muse_boot", NULL},               /* muse_bootguard.c: the image whose crashes turned Muse off */           \
    {"mg_smp", NULL},                  /* mg_smp_esp.c: the bootloader image's rollback verdict */               \
    {"link_time", NULL},               /* noise_device_key_time.c: the floor under the trusted clock */          \
    {"muse_spk", NULL},                /* muse_spk_dsp.c: this unit's speaker tuning */                          \
    {"epd154g", NULL},                 /* epd_154g.c: partial refreshes since the panel's last full one */       \
    {WG1200_NS, "region"},             /* wg1200_weather.c: the WG1200 station's radio band */                   \
    {"owner_data", NULL},              /* main/owner_data.c: this wipe's own marks */                            \
    {"muse_apps", "forget"},           /* muse_apps_store.c: its wipe's mark */                                  \
    {"mg", "q_wipe"},                  /* mg_ble.c: the offline clips' wipe mark */                              \
    {MUSE_LINK_NS, "sdk_token"},       /* identity.c: the gadget's SDK token, its maker's */                     \
    {MUSE_LINK_NS, "ota_verify"},      /* ota.c: an update waiting for its check */                              \
    {MUSE_LINK_NS, "owner_wipe"},      /* app.c: a re-setup's owner wipe mark */                                 \
    {MUSE_LINK_NS, "mg_q_forget"}      /* app.c: a setup's clip wipe mark */

/* Kept only by a setup's owner change (the network the setup brings) and a failed setup's clean-up; erased by every
 * unpair and reset (Link's own Wi-Fi is config_store.c's: it erases it in the same scopes). */
#define MUSE_KEEP_WIFI_KEYS                                                                                     \
    {"nvs.net80211", NULL},            /* ESP-IDF's Wi-Fi driver */                                              \
    {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_SSID}, {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASS}

/* Erased only once the pairing's erase is verified (or a setup has committed), so a reset that fails keeps them: the
 * passcode lock (its marker first) and the avatar's face, and Link's store, whose pairing config_store.c erases in its
 * own order and keeps out of this (config_store_owns()). Anything not listed goes before the pairing's erase. */
#define MUSE_LATE_KEYS                                                                                          \
    {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASSCODE_SET}, {MUSE_SETTINGS_NS, MUSE_SETTINGS_KEY_PASSCODE},          \
        {"mg_face", NULL}, {MUSE_LINK_NS, NULL}

/* Never swept: the phones bonded over BLE, which ble_server.c forgets at every owner change (keeping a new owner's). */
#define MUSE_OWN_KEYS {"nimble_bond", NULL}

/* Data partitions an owner change keeps by label, beside every app slot and the data partitions that hold firmware
 * state (otadata, PHY init data, NVS keys, eFuse emulation) or NVS (the Muse's own is wiped entry by entry; any other
 * is its vendor's): product parameters and vendors' own partitions. It erases every other data partition. */
#define MUSE_KEEP_PARTITIONS                                                                                    \
    "prod_data", "prod_bak",           /* partitions.csv, partitions_muse*.csv: product parameters */            \
    "spiffs",                          /* partitions_wg1200_dualboot.csv: WeatherXM's stock firmware */          \
    "lang_pack", "emote_gen",          /* partitions_opengnd_sku01.csv: OpenGND's assets */                      \
    "epd_home"                         /* the Olighker e-paper's table: its vendor's, kept in place */
