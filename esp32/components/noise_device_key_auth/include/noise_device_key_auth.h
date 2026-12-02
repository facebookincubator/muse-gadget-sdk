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
 * Outcomes of a device-key Noise session, shared by
 * the control session (noise_control.cpp) and Muse chat. Pure C, no ESP-IDF.
 *
 * Nothing here authenticates the server: close codes are plain WebSocket
 * frames, and msg2 is unauthenticated until its VM proof verifies. No result
 * may erase the device key or its VM binding; every one is
 * retried with backoff.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Close codes the server sends on a device-key connection. */
#define NOISE_DEVICE_KEY_WS_CLOSE_DEVICE_REJECTED     4403
#define NOISE_DEVICE_KEY_WS_CLOSE_DEVICE_KEY_UNKNOWN  4404
#define NOISE_DEVICE_KEY_WS_CLOSE_DEVICE_KEY_REVOKED  4410
#define NOISE_DEVICE_KEY_WS_CLOSE_DEVICE_STORE_LOCKED 4423
#define NOISE_DEVICE_KEY_WS_CLOSE_DEVICE_UNAVAILABLE  4503

/* Largest msg2 payload a device accepts (attestation bundle included). */
#define NOISE_DEVICE_KEY_MSG2_PAYLOAD_MAX (48 * 1024)

/* The server's Noise handshake timeout, which starts when msg1 arrives:
 * a msg3 sent later than this after msg1 finds the connection gone, so an
 * attestation check still running then is abandoned as a local error. */
#define NOISE_DEVICE_KEY_HANDSHAKE_TIMEOUT_MS 10000

/* Message-level WebSocket receive results, besides a payload length > 0. */
#define NOISE_DEVICE_KEY_WS_RECV_FAILED (-1)
#define NOISE_DEVICE_KEY_WS_RECV_CLOSED (-4)
/* The frame header announced more than the buffer holds; nothing past the
 * header was read. */
#define NOISE_DEVICE_KEY_WS_RECV_TOO_LARGE (-5)

typedef enum {
    NOISE_DEVICE_KEY_AUTH_OK = 0,
    /* TLS/WebSocket I/O failed or timed out. */
    NOISE_DEVICE_KEY_AUTH_IO_FAILED,
    /* The server closed without a device-auth close code. */
    NOISE_DEVICE_KEY_AUTH_CLOSED,
    /* 4404: the VM's device auth service does not know the key id. Relink needed. */
    NOISE_DEVICE_KEY_AUTH_KEY_UNKNOWN,
    /* 4410: the key was revoked during the session. Relink needed. */
    NOISE_DEVICE_KEY_AUTH_KEY_REVOKED,
    /* 4423: the VM's device store is locked until the owner unlocks it. */
    NOISE_DEVICE_KEY_AUTH_STORE_LOCKED,
    /* 4403: the device auth service refused the session (bearer, owner or client proof). */
    NOISE_DEVICE_KEY_AUTH_REJECTED,
    /* 4503: the device auth service is unreachable or failing. */
    NOISE_DEVICE_KEY_AUTH_UNAVAILABLE,
    /* msg2 is well formed but its VM proof does not verify under our key. */
    NOISE_DEVICE_KEY_AUTH_VM_PROOF_MISMATCH,
    /* msg2 does not decrypt, does not decode, lacks a field, is not
     * PROVISIONED, or is too large. */
    NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID,
    /* The VM's attestation did not verify (a verdict on the evidence). */
    NOISE_DEVICE_KEY_AUTH_ATTESTATION_FAILED,
    /* An attested handshake needs trusted wall-clock time, not yet set. */
    NOISE_DEVICE_KEY_AUTH_TIME_UNTRUSTED,
    /* The stored device key or binding is unusable; connect nowhere. */
    NOISE_DEVICE_KEY_AUTH_KEY_UNUSABLE,
    /* Out of memory (including during the attestation check), no worker
     * task, an attestation check that missed the handshake deadline, or
     * another failure on this device. */
    NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR,
} noise_device_key_auth_result_t;

/* Stable snake_case name for logs, link_events and device.health. */
const char *noise_device_key_auth_result_name(noise_device_key_auth_result_t result);

/* The control-session status string for a failure ("ws_" + name), or NULL for
 * OK and for plain network results (IO_FAILED, CLOSED). */
const char *noise_device_key_auth_ws_status(noise_device_key_auth_result_t result);

/* Inverse of noise_device_key_auth_ws_status(); NOISE_DEVICE_KEY_AUTH_OK when status is
 * not a device-auth status. */
noise_device_key_auth_result_t noise_device_key_auth_from_ws_status(const char *status);

/* Result for a close frame's code: one of the device-auth codes above, or
 * NOISE_DEVICE_KEY_AUTH_CLOSED for anything else (including no code). */
noise_device_key_auth_result_t noise_device_key_auth_result_for_close_code(uint16_t code);

/* Status code of a WebSocket close frame payload (RFC 6455 §5.5.1): the
 * big-endian first two bytes, or 0 when the payload carries none or the code
 * is outside 1000..4999. */
uint16_t noise_device_key_ws_close_code(const uint8_t *payload, size_t len);

/* True for 4404/4410/unusable: only a re-pair can help, though the device
 * keeps retrying (the signal is unauthenticated). */
bool noise_device_key_auth_needs_relink(noise_device_key_auth_result_t result);

/* Reconnect delay after `streak` consecutive sessions ending in `result`
 * (streak >= 1): a per-result base doubling to a per-result cap. Returns 0
 * for OK, IO_FAILED and CLOSED, which keep the caller's network backoff. */
uint32_t noise_device_key_auth_retry_delay_ms(noise_device_key_auth_result_t result,
                                         uint32_t streak);

#ifdef __cplusplus
}
#endif
