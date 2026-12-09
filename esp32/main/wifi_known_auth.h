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
#include <string.h>

// What a network asks of a join, saved with it. A record saved before the
// kind was kept takes it from its password: one says secured, an empty one
// open, and none (erased, or never saved) says nothing. A network whose kind
// isn't known, or whose password doesn't fit its kind (a password that
// couldn't be read), is never joined: a missing password never makes a
// network open.
typedef enum {
    WIFI_KNOWN_AUTH_UNKNOWN = 0,
    WIFI_KNOWN_AUTH_OPEN,         // no password, no encryption
    WIFI_KNOWN_AUTH_OWE,          // no password, encrypted (Wi-Fi Enhanced Open)
    WIFI_KNOWN_AUTH_PSK,          // a password: WPA2-Personal or better
    WIFI_KNOWN_AUTH_SAE,          // a password: WPA3-Personal
    WIFI_KNOWN_AUTH_UNSUPPORTED,  // a kind the phone named that this firmware can't join; never saved
} wifi_known_auth_t;

// (Inline, so the setup parser and the radio use them without the store.)
// "open", "owe", "psk", "sae", as provision_v2's "auth" names them; NULL for
// UNKNOWN and UNSUPPORTED.
static inline const char *wifi_known_auth_name(wifi_known_auth_t auth) {
    switch (auth) {
        case WIFI_KNOWN_AUTH_OPEN: return "open";
        case WIFI_KNOWN_AUTH_OWE: return "owe";
        case WIFI_KNOWN_AUTH_PSK: return "psk";
        case WIFI_KNOWN_AUTH_SAE: return "sae";
        default: return NULL;
    }
}

// The reverse: NULL is UNKNOWN, a name it doesn't know UNSUPPORTED.
static inline wifi_known_auth_t wifi_known_auth_from_name(const char *name) {
    if (!name) return WIFI_KNOWN_AUTH_UNKNOWN;
    for (int a = WIFI_KNOWN_AUTH_OPEN; a < WIFI_KNOWN_AUTH_UNSUPPORTED; a++) {
        if (strcmp(name, wifi_known_auth_name((wifi_known_auth_t)a)) == 0) return (wifi_known_auth_t)a;
    }
    return WIFI_KNOWN_AUTH_UNSUPPORTED;
}

// Whether a join of this kind can use this password: none for an open or OWE
// network, one for a secured network, and nothing for an unknown kind.
static inline bool wifi_known_auth_fits(wifi_known_auth_t auth, const char *password) {
    bool have = password && password[0];
    if (auth == WIFI_KNOWN_AUTH_OPEN || auth == WIFI_KNOWN_AUTH_OWE) return !have;
    return (auth == WIFI_KNOWN_AUTH_PSK || auth == WIFI_KNOWN_AUTH_SAE) && have;
}
