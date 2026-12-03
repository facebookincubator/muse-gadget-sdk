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
 * The device-key Noise handshake over any
 * message-level WebSocket, shared by the device control session and Muse chat:
 *
 *   msg1  -> client_nonce + key_id
 *   msg2  <- attestation, PROVISIONED, vm_nonce, vm_proof: the VM proof must
 *            verify under the device key; when the VM must attest, its
 *            attestation must also verify, bound to the responder's static key
 *            and this handshake's client nonce, against trusted time
 *   msg3  -> client proof
 *
 * Every failure fails closed: no msg3 is sent unless msg2 passed every check,
 * and there is no fallback to the keyless handshake.
 */

#include <stddef.h>
#include <stdint.h>

#include <xplat/noise/core/ClientSession.h>
#include <xplat/noise/core/CryptoBackend.h>

#include "noise_device_key_attestation.h"
#include "noise_device_key_auth.h"

struct noise_device_key_io_t {
    void *ctx;
    // Sends one binary WebSocket message.
    bool (*send)(void *ctx, const uint8_t *data, size_t len);
    // Receives one binary WebSocket message into buf. Returns its length,
    // NOISE_DEVICE_KEY_WS_RECV_CLOSED with *close_code set (0 when the peer sent none or
    // just dropped the connection), NOISE_DEVICE_KEY_WS_RECV_TOO_LARGE when the message
    // does not fit `cap`, or NOISE_DEVICE_KEY_WS_RECV_FAILED.
    int (*recv)(void *ctx, uint8_t *buf, size_t cap, uint16_t *close_code);
};

struct noise_device_key_handshake_params_t {
    const uint8_t *device_key;  // 32 bytes
    const uint8_t *key_id;      // 16 bytes
    // Bound to a VM that must attest and attestation not skipped by the
    // dev-only Kconfig. When set, a missing clock or verifier fails the
    // handshake.
    bool require_attestation;
    // Trusted wall clock in Unix seconds; false when not trustworthy.
    bool (*trusted_now)(void *ctx, uint64_t *now_unix_s);
    void *time_ctx;
    noise_device_key_attestation_verify_fn verify_attestation;
    void *attestation_ctx;
    // Monotonic clock in microseconds (esp_timer_get_time in firmware). The
    // attestation check gets a deadline NOISE_DEVICE_KEY_HANDSHAKE_TIMEOUT_MS after
    // msg1 went out, and is not started once that has passed: both end the
    // handshake as NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR "deadline_exceeded". NULL
    // passes no deadline (the worker then applies its own).
    int64_t (*monotonic_us)(void);
    // Wire buffer for msg1, msg2 and msg3; msg2 must fit.
    uint8_t *msg_buf;
    size_t msg_buf_cap;
    // Upper bound on the msg2 payload (at most NOISE_DEVICE_KEY_MSG2_PAYLOAD_MAX).
    size_t max_msg2_payload;
    // The msg2 payload is decrypted into a separate buffer from these
    // (PSRAM-preferred in firmware); it holds the attestation bundle.
    void *(*alloc)(size_t size);
    void (*free)(void *ptr);
};

struct noise_device_key_handshake_outcome_t {
    noise_device_key_auth_result_t result;
    // The close frame's code when the server closed instead of sending msg2.
    uint16_t close_code;
    // Static detail for logs: the core failure reason or the verifier label.
    const char *detail;
    // From a verified attestation: an authenticated lower bound on the time.
    uint64_t authenticated_unix_s;
    // Whether attestation ran (and passed) for this handshake.
    bool attested;
};

// Runs the handshake on a fresh `session`. On NOISE_DEVICE_KEY_AUTH_OK the session
// is established; on anything else the caller drops the connection. The
// device key is copied and wiped inside; the caller wipes its own copy.
noise_device_key_auth_result_t noise_device_key_handshake(
    musegadgets::noise::core::CryptoBackend &backend,
    musegadgets::noise::core::ClientSession &session,
    const noise_device_key_io_t &io,
    const noise_device_key_handshake_params_t &params,
    noise_device_key_handshake_outcome_t *outcome);
