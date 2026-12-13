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

#include "noise_device_key_auth.h"
#include "noise_device_key_time.h"

#include <string.h>

typedef struct {
    noise_device_key_auth_result_t result;
    const char *name;
    const char *ws_status;
    uint32_t base_ms;
    uint32_t cap_ms;
} result_info_t;

#define SEC(s) ((uint32_t)(s) * 1000u)

/* Relink/rejection/trust failures retry slowly (the owner has to act, or the
 * VM is not the one we trust); a locked store polls for the owner's unlock;
 * time and transient device auth service failures retry quickly. */
static const result_info_t RESULTS[] = {
    {NOISE_DEVICE_KEY_AUTH_OK, "ok", NULL, 0, 0},
    {NOISE_DEVICE_KEY_AUTH_IO_FAILED, "io_failed", NULL, 0, 0},
    {NOISE_DEVICE_KEY_AUTH_CLOSED, "closed", NULL, 0, 0},
    {NOISE_DEVICE_KEY_AUTH_KEY_UNKNOWN, "device_key_unknown",
     "ws_device_key_unknown", SEC(60), SEC(30 * 60)},
    {NOISE_DEVICE_KEY_AUTH_KEY_REVOKED, "device_key_revoked",
     "ws_device_key_revoked", SEC(60), SEC(30 * 60)},
    {NOISE_DEVICE_KEY_AUTH_STORE_LOCKED, "device_store_locked",
     "ws_device_store_locked", SEC(15), SEC(5 * 60)},
    {NOISE_DEVICE_KEY_AUTH_REJECTED, "device_rejected",
     "ws_device_rejected", SEC(60), SEC(30 * 60)},
    {NOISE_DEVICE_KEY_AUTH_UNAVAILABLE, "device_auth_unavailable",
     "ws_device_auth_unavailable", SEC(5), SEC(2 * 60)},
    {NOISE_DEVICE_KEY_AUTH_VM_PROOF_MISMATCH, "vm_proof_mismatch",
     "ws_vm_proof_mismatch", SEC(60), SEC(30 * 60)},
    {NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID, "device_handshake_invalid",
     "ws_device_handshake_invalid", SEC(30), SEC(15 * 60)},
    {NOISE_DEVICE_KEY_AUTH_ATTESTATION_FAILED, "attestation_failed",
     "ws_attestation_failed", SEC(60), SEC(30 * 60)},
    {NOISE_DEVICE_KEY_AUTH_TIME_UNTRUSTED, "time_untrusted",
     "ws_time_untrusted", SEC(2), SEC(30)},
    {NOISE_DEVICE_KEY_AUTH_KEY_UNUSABLE, "device_key_unusable",
     "ws_device_key_unusable", SEC(5 * 60), SEC(30 * 60)},
    {NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR, "device_auth_local_error",
     "ws_device_auth_local_error", SEC(5), SEC(60)},
};

static const result_info_t *find(noise_device_key_auth_result_t result) {
    for (size_t i = 0; i < sizeof(RESULTS) / sizeof(RESULTS[0]); i++) {
        if (RESULTS[i].result == result) return &RESULTS[i];
    }
    return NULL;
}

const char *noise_device_key_auth_result_name(noise_device_key_auth_result_t result) {
    const result_info_t *info = find(result);
    return info ? info->name : "unknown";
}

const char *noise_device_key_auth_ws_status(noise_device_key_auth_result_t result) {
    const result_info_t *info = find(result);
    return info ? info->ws_status : NULL;
}

noise_device_key_auth_result_t noise_device_key_auth_from_ws_status(const char *status) {
    if (!status) return NOISE_DEVICE_KEY_AUTH_OK;
    for (size_t i = 0; i < sizeof(RESULTS) / sizeof(RESULTS[0]); i++) {
        if (RESULTS[i].ws_status && strcmp(RESULTS[i].ws_status, status) == 0) {
            return RESULTS[i].result;
        }
    }
    return NOISE_DEVICE_KEY_AUTH_OK;
}

noise_device_key_auth_result_t noise_device_key_auth_result_for_close_code(uint16_t code) {
    switch (code) {
        case NOISE_DEVICE_KEY_WS_CLOSE_DEVICE_REJECTED:
            return NOISE_DEVICE_KEY_AUTH_REJECTED;
        case NOISE_DEVICE_KEY_WS_CLOSE_DEVICE_KEY_UNKNOWN:
            return NOISE_DEVICE_KEY_AUTH_KEY_UNKNOWN;
        case NOISE_DEVICE_KEY_WS_CLOSE_DEVICE_KEY_REVOKED:
            return NOISE_DEVICE_KEY_AUTH_KEY_REVOKED;
        case NOISE_DEVICE_KEY_WS_CLOSE_DEVICE_STORE_LOCKED:
            return NOISE_DEVICE_KEY_AUTH_STORE_LOCKED;
        case NOISE_DEVICE_KEY_WS_CLOSE_DEVICE_UNAVAILABLE:
            return NOISE_DEVICE_KEY_AUTH_UNAVAILABLE;
        default:
            return NOISE_DEVICE_KEY_AUTH_CLOSED;
    }
}

uint16_t noise_device_key_ws_close_code(const uint8_t *payload, size_t len) {
    if (!payload || len < 2) return 0;
    uint16_t code = (uint16_t)(((uint16_t)payload[0] << 8) | payload[1]);
    return code >= 1000 && code <= 4999 ? code : 0;
}

bool noise_device_key_auth_needs_relink(noise_device_key_auth_result_t result) {
    return result == NOISE_DEVICE_KEY_AUTH_KEY_UNKNOWN
        || result == NOISE_DEVICE_KEY_AUTH_KEY_REVOKED
        || result == NOISE_DEVICE_KEY_AUTH_KEY_UNUSABLE;
}

uint32_t noise_device_key_auth_retry_delay_ms(noise_device_key_auth_result_t result,
                                         uint32_t streak) {
    const result_info_t *info = find(result);
    if (!info || info->base_ms == 0) return 0;
    uint32_t delay = info->base_ms;
    for (uint32_t i = 1; i < streak && delay < info->cap_ms; i++) {
        delay = delay > info->cap_ms / 2 ? info->cap_ms : delay * 2;
    }
    return delay > info->cap_ms ? info->cap_ms : delay;
}

const char *noise_device_key_time_status_name(noise_device_key_time_status_t status) {
    switch (status) {
        case NOISE_DEVICE_KEY_TIME_TRUSTED:
            return "trusted";
        case NOISE_DEVICE_KEY_TIME_NOT_SYNCED:
            return "not_synced";
        case NOISE_DEVICE_KEY_TIME_BELOW_FLOOR:
            return "below_floor";
    }
    return "unknown";
}
