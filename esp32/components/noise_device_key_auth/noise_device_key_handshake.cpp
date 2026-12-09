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

#include "noise_device_key_handshake.h"

#include <cstring>

#include <xplat/noise/core/DeviceAuthInitiator.h>
#include <xplat/noise/core/InitiatorHandshake.h>
#include <xplat/noise/core/PrivateAuth.h>

#include "esp_log.h"

using namespace musegadgets::noise::core;

[[maybe_unused]] static const char *TAG = "device_key.auth";

namespace {

noise_device_key_auth_result_t result_for_failure(DeviceAuthFailureReason reason) {
    switch (reason) {
        case DeviceAuthFailureReason::VmProofMismatch:
            return NOISE_DEVICE_KEY_AUTH_VM_PROOF_MISMATCH;
        case DeviceAuthFailureReason::NoiseDecrypt:
        case DeviceAuthFailureReason::Malformed:
        case DeviceAuthFailureReason::NotProvisioned:
            return NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID;
        case DeviceAuthFailureReason::None:
        case DeviceAuthFailureReason::InvalidCredentials:
        case DeviceAuthFailureReason::Internal:
            break;
    }
    return NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR;
}

// Frees and wipes the msg2 payload scratch on every path.
class PayloadScratch {
 public:
    PayloadScratch(const noise_device_key_handshake_params_t &params, size_t size)
        : params_(params), size_(size) {
        data_ = static_cast<uint8_t *>(params.alloc(size ? size : 1));
    }
    ~PayloadScratch() {
        if (data_) {
            memset(data_, 0, size_);
            params_.free(data_);
        }
    }
    PayloadScratch(const PayloadScratch &) = delete;
    PayloadScratch &operator=(const PayloadScratch &) = delete;

    uint8_t *data() const { return data_; }
    size_t size() const { return size_; }

 private:
    const noise_device_key_handshake_params_t &params_;
    size_t size_;
    uint8_t *data_;
};

}  // namespace

noise_device_key_auth_result_t noise_device_key_handshake(CryptoBackend &backend,
                                                ClientSession &session,
                                                const noise_device_key_io_t &io,
                                                const noise_device_key_handshake_params_t &params,
                                                noise_device_key_handshake_outcome_t *outcome) {
    noise_device_key_handshake_outcome_t local = {};
    noise_device_key_handshake_outcome_t &out = outcome ? *outcome : local;
    out = {};
    auto finish = [&](noise_device_key_auth_result_t result, const char *detail) {
        out.result = result;
        out.detail = detail;
        return result;
    };

    if (!params.device_key || !params.key_id || !params.msg_buf || !params.alloc
        || !params.free || !io.send || !io.recv) {
        return finish(NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR, "invalid_parameters");
    }

    DeviceAuthInitiator initiator(backend, session,
                                  ConstByteSpan(params.device_key, kDeviceKeySize),
                                  ConstByteSpan(params.key_id, kDeviceKeyIdSize));
    if (!initiator.status().ok()) {
        return finish(NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR,
                      DeviceAuthFailureReasonToString(initiator.failureReason()));
    }

    // msg1: client nonce and key id.
    auto msg1 = initiator.WriteMessage1(ByteSpan(params.msg_buf, params.msg_buf_cap));
    if (!msg1.ok()) {
        return finish(NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR, msg1.status().str());
    }
    // The server's handshake timeout starts once msg1 arrives, so an
    // attestation verdict reached later than this is of no use.
    const int64_t deadline_us = params.monotonic_us
        ? params.monotonic_us() + static_cast<int64_t>(NOISE_DEVICE_KEY_HANDSHAKE_TIMEOUT_MS) * 1000
        : 0;
    if (!io.send(io.ctx, params.msg_buf, msg1.size())) {
        return finish(NOISE_DEVICE_KEY_AUTH_IO_FAILED, "msg1_send_failed");
    }

    // msg2. The server closes with a device-auth code instead when its device
    // auth service cannot vouch for the key.
    uint16_t close_code = 0;
    int received = io.recv(io.ctx, params.msg_buf, params.msg_buf_cap, &close_code);
    if (received == NOISE_DEVICE_KEY_WS_RECV_CLOSED) {
        out.close_code = close_code;
        noise_device_key_auth_result_t result = noise_device_key_auth_result_for_close_code(close_code);
        ESP_LOGW(TAG, "server closed before msg2: code %u (%s)", (unsigned)close_code,
                 noise_device_key_auth_result_name(result));
        return finish(result, "closed_before_msg2");
    }
    if (received == NOISE_DEVICE_KEY_WS_RECV_TOO_LARGE) {
        // The server sent it whole, so retrying soon would only repeat it
        // (and, for a VM that attests, make it produce new evidence).
        ESP_LOGW(TAG, "msg2 does not fit the %u-byte buffer", (unsigned)params.msg_buf_cap);
        return finish(NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID, "msg2_too_large");
    }
    if (received <= 0) {
        return finish(NOISE_DEVICE_KEY_AUTH_IO_FAILED, "msg2_receive_failed");
    }
    const size_t msg2_len = static_cast<size_t>(received);
    if (msg2_len < InitiatorHandshake::kMinMessage2Size) {
        return finish(NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID, "msg2_too_short");
    }
    const size_t payload_len = msg2_len - InitiatorHandshake::kMinMessage2Size;
    size_t max_payload = params.max_msg2_payload;
    if (max_payload == 0 || max_payload > NOISE_DEVICE_KEY_MSG2_PAYLOAD_MAX) {
        max_payload = NOISE_DEVICE_KEY_MSG2_PAYLOAD_MAX;
    }
    if (payload_len > max_payload) {
        ESP_LOGW(TAG, "msg2 payload too large: %u bytes", (unsigned)payload_len);
        return finish(NOISE_DEVICE_KEY_AUTH_HANDSHAKE_INVALID, "msg2_too_large");
    }

    // Separate scratch: ESP-IDF's PSA does not promise overlapping AES-GCM
    // buffers, and an overlapping payload would also corrupt the handshake hash.
    PayloadScratch scratch(params, payload_len);
    if (!scratch.data()) {
        return finish(NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR, "out_of_memory");
    }
    Status status = initiator.ReadMessage2(ConstByteSpan(params.msg_buf, msg2_len),
                                           ByteSpan(scratch.data(), scratch.size()));
    if (!status.ok()) {
        const char *reason = DeviceAuthFailureReasonToString(initiator.failureReason());
        ESP_LOGW(TAG, "msg2 rejected: %s (%s)", reason, status.str());
        return finish(result_for_failure(initiator.failureReason()), reason);
    }

    if (params.require_attestation) {
        uint64_t now = 0;
        if (!params.trusted_now || !params.trusted_now(params.time_ctx, &now)) {
            ESP_LOGW(TAG, "no trusted time for the attestation check");
            return finish(NOISE_DEVICE_KEY_AUTH_TIME_UNTRUSTED, "time_untrusted");
        }
        if (!params.verify_attestation) {
            return finish(NOISE_DEVICE_KEY_AUTH_ATTESTATION_FAILED, "no_verifier");
        }
        ConstByteSpan bundle = initiator.attestation();
        ConstByteSpan responder = initiator.responderStaticPublicKey();
        ConstByteSpan nonce = initiator.clientNonce();
        if (responder.size() != 32 || nonce.size() != kPrivateAuthNonceSize) {
            return finish(NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR, "missing_binding_inputs");
        }
        if (deadline_us && params.monotonic_us() >= deadline_us) {
            ESP_LOGW(TAG, "msg2 came too late to check the attestation in time");
            return finish(NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR, "deadline_exceeded");
        }
        noise_device_key_attestation_request_t request = {bundle.data(), bundle.size(), responder.data(),
                                              nonce.data(), now, deadline_us};
        noise_device_key_attestation_result_t verdict = {false, "not_run", 0, false};
        params.verify_attestation(params.attestation_ctx, &request, &verdict);
        if (!verdict.ok && verdict.local) {
            // Not a verdict on the VM: retry soon, without the attestation alarm.
            ESP_LOGW(TAG, "attestation check could not run: %s",
                     verdict.error ? verdict.error : "?");
            return finish(NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR,
                          verdict.error ? verdict.error : "attestation_not_run");
        }
        if (!verdict.ok) {
            ESP_LOGW(TAG, "attestation rejected: %s", verdict.error ? verdict.error : "?");
            return finish(NOISE_DEVICE_KEY_AUTH_ATTESTATION_FAILED,
                          verdict.error ? verdict.error : "attestation_failed");
        }
        out.attested = true;
        // The signed timestamp may be up to the verifier's skew ahead of our
        // clock; a floor above our own clock would distrust it until it caught up.
        out.authenticated_unix_s = verdict.authenticated_unix_s < now ? verdict.authenticated_unix_s : now;
    }

    // msg3: the client proof over h2.
    auto msg3 = initiator.WriteMessage3(ByteSpan(params.msg_buf, params.msg_buf_cap));
    if (!msg3.ok()) {
        return finish(NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR, msg3.status().str());
    }
    if (!io.send(io.ctx, params.msg_buf, msg3.size())) {
        return finish(NOISE_DEVICE_KEY_AUTH_IO_FAILED, "msg3_send_failed");
    }
    if (!session.isEstablished()) {
        return finish(NOISE_DEVICE_KEY_AUTH_LOCAL_ERROR, "session_not_established");
    }
    return finish(NOISE_DEVICE_KEY_AUTH_OK, out.attested ? "attested" : "vm_proof_verified");
}
