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

/*
 * Say why it can't: whether a press that needs Muse (a hold's turn or voice note) can go, and what the eyes say
 * when it can't. No RTOS, host-tested (test/host_test.c).
 * - No route at the press: no BLE link to a phone and the toy's own Wi-Fi VM session not open: "Phone not
 *   connected" for 3 s, nothing starts, the eyes stay where they were. The Wi-Fi session alone is a route.
 * - Through the phone (a BLE or held turn) while the phone's last device-session state on this link is
 *   no_network, received within AITOY_REACH_FRESH_MS: "Phone has no internet" for 3 s instead. Any other state
 *   clears it at once (the caller keeps none but no_network). A no_network that arrives while such an action is
 *   pending ends it with the same words.
 * - With the user's clip queue on, a press with no route is saved for the phone: success, never "Phone not
 *   connected" (that's for the queue off or full: mg_voice_route then gives no queue route).
 * - Not set up: nothing new (the not-set-up screen says it).
 */

#include <stdbool.h>
#include <stdint.h>

#include "aitoy_voice.h"

#define AITOY_REACH_FRESH_MS 20000u   /* one missed ~15 s resend */
#define AITOY_REACH_SHOW_MS 3000u
#define AITOY_REACH_SESSION_NO_NETWORK 3      /* mg_session_state_no_network */

typedef enum {
    AITOY_REACH_GO = 0,
    AITOY_REACH_NOT_SET_UP,   /* the not-set-up screen already says it: show nothing new */
    AITOY_REACH_NO_PHONE,     /* "Phone not connected" */
    AITOY_REACH_NO_INTERNET,  /* "Phone has no internet" */
} aitoy_reach_t;

typedef struct {
    bool set_up;
    bool phone_link;      /* a BLE link to a phone is up */
    bool wifi_session;    /* the toy's own VM session over Wi-Fi is open */
    bool have_state;      /* the phone reported a device-session state on this link */
    uint8_t state;        /* ...the last one (mg_session_state_t) */
    uint32_t state_age_ms;
} aitoy_reach_in_t;

static inline bool aitoy_reach_phone_offline(const aitoy_reach_in_t *in)
{
    return in->have_state && in->state == AITOY_REACH_SESSION_NO_NETWORK && in->state_age_ms <= AITOY_REACH_FRESH_MS;
}

/* At the press, with the route the press decided (aitoy_voice.h AITOY_ROUTE_*). */
static inline aitoy_reach_t aitoy_reach_press(const aitoy_reach_in_t *in, int route)
{
    if (!in->set_up) {
        return AITOY_REACH_NOT_SET_UP;
    }
    if (route == AITOY_ROUTE_QUEUE) {
        return AITOY_REACH_GO;   /* the user's clip queue keeps it for later: not a failure */
    }
    if (!in->phone_link && !in->wifi_session) {
        return AITOY_REACH_NO_PHONE;
    }
    if ((route == AITOY_ROUTE_BLE || route == AITOY_ROUTE_HELD) && aitoy_reach_phone_offline(in)) {
        return AITOY_REACH_NO_INTERNET;
    }
    return AITOY_REACH_GO;
}

/* A device-session state from the phone while an action through it is pending (mic open, or waiting): end it? */
static inline aitoy_reach_t aitoy_reach_state(uint8_t state, bool pending_via_phone)
{
    return pending_via_phone && state == AITOY_REACH_SESSION_NO_NETWORK ? AITOY_REACH_NO_INTERNET : AITOY_REACH_GO;
}

/* The words for the eyes, or NULL (nothing new to show). */
static inline const char *aitoy_reach_text(aitoy_reach_t r)
{
    switch (r) {
    case AITOY_REACH_NO_PHONE: return "Phone not connected";
    case AITOY_REACH_NO_INTERNET: return "Phone has no internet";
    default: return 0;
    }
}
