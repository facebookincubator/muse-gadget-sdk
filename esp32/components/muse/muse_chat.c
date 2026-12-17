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

#include "muse_chat_priv.h"

#include <string.h>

#include "freertos/FreeRTOS.h"

#include "muse_link.h"
#include "muse_settings.h"
#include "muse_wifi.h"

/* Connection state as last reported by the session task (muse_chat_session.cpp). */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static muse_chat_state_t s_result = MUSE_CHAT_UNTESTED;
static char s_detail[48];
static char s_vm_id[64];

void muse_chat_report(muse_chat_state_t state, const char *detail)
{
    portENTER_CRITICAL(&s_lock);
    s_result = state;
    strlcpy(s_detail, detail, sizeof(s_detail));
    portEXIT_CRITICAL(&s_lock);
}

void muse_chat_report_vm(const char *vm_id)
{
    portENTER_CRITICAL(&s_lock);
    strlcpy(s_vm_id, vm_id, sizeof(s_vm_id));
    portEXIT_CRITICAL(&s_lock);
}

bool muse_chat_configured(void)
{
    return muse_settings_device_token_len() > 0 || muse_link_vm_linked();
}

void muse_chat_test(void)
{
    if (!muse_chat_configured() || !muse_wifi_connected()) {
        return;
    }
    muse_chat_report(MUSE_CHAT_TESTING, "Connecting...");
    muse_chat_connect();
}

void muse_chat_config_changed(void)
{
    muse_chat_report(MUSE_CHAT_UNTESTED, "");
    muse_chat_report_vm("");
    muse_chat_forget();
}

void muse_chat_status(muse_chat_status_t *out)
{
    if (!muse_chat_configured()) {
        out->state = MUSE_CHAT_NOT_SET;
        strlcpy(out->detail, "Pair in the Muse app", sizeof(out->detail));
        out->vm_id[0] = '\0';
        return;
    }
    portENTER_CRITICAL(&s_lock);
    out->state = s_result;
    strlcpy(out->detail, s_detail, sizeof(out->detail));
    strlcpy(out->vm_id, s_vm_id, sizeof(out->vm_id));
    portEXIT_CRITICAL(&s_lock);
    if (!muse_wifi_connected() && out->state != MUSE_CHAT_TESTING) {
        out->state = MUSE_CHAT_OFFLINE;
        strlcpy(out->detail, "Waiting for Wi-Fi", sizeof(out->detail));
    } else if (out->state == MUSE_CHAT_UNTESTED && !out->detail[0]) {
        strlcpy(out->detail, "Connects when you talk", sizeof(out->detail));
    }
}

const char *muse_chat_state_name(muse_chat_state_t state)
{
    switch (state) {
    case MUSE_CHAT_NOT_SET: return "Not set up";
    case MUSE_CHAT_OFFLINE: return "Offline";
    case MUSE_CHAT_UNTESTED: return "Saved";
    case MUSE_CHAT_TESTING: return "Connecting";
    case MUSE_CHAT_REACHABLE: return "Connected";
    case MUSE_CHAT_UNREACHABLE: return "Can't connect";
    }
    return "";
}
