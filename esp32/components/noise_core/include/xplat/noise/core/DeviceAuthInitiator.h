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

#include <array>
#include <cstddef>
#include <cstdint>

#include <xplat/noise/core/ClientSession.h>
#include <xplat/noise/core/CryptoBackend.h>
#include <xplat/noise/core/InitiatorHandshake.h>
#include <xplat/noise/core/PrivateAuth.h>
#include <xplat/noise/core/Secret.h>
#include <xplat/noise/core/Span.h>
#include <xplat/noise/core/Status.h>

namespace musegadgets::noise::core {

// Why a `DeviceAuthInitiator` failed, so firmware can show distinct results
// without parsing `Status` codes. It refines `status()` and never changes it.
// No reason authenticates the server (see `DeviceAuthInitiator`).
enum class DeviceAuthFailureReason : uint8_t {
  // No sticky failure (including after a retryable error).
  None,
  // The device key or key id passed to the constructor has the wrong size.
  InvalidCredentials,
  // msg2 is not a valid Noise XX message 2 for this handshake: wrong size, a
  // bad responder key, or a payload that fails AES-GCM authentication.
  NoiseDecrypt,
  // The decrypted msg2 payload does not decode, a required field is missing,
  // empty or the wrong size, or it carries a hardware binding.
  Malformed,
  // The msg2 state is absent or not PROVISIONED.
  NotProvisioned,
  // msg2 is well formed but its VM proof does not verify under this device
  // key and key id.
  VmProofMismatch,
  // A local failure: RNG, crypto backend, or writing msg1 or msg3.
  Internal,
};

[[nodiscard]] const char* DeviceAuthFailureReasonToString(
    DeviceAuthFailureReason reason) noexcept;

// Exception-free, heap-free initiator for the device-key handshake.
// Drives a fresh `ClientSession` with these payloads:
//
//   msg1: `0a 20 <client_nonce> 1a 10 <key_id>`
//   msg2: NoiseHandshakeMessage2{attestation, state = PROVISIONED, vm_nonce,
//         vm_proof = device VM proof}
//   msg3: `1a 20 <device client proof>`
//
// `ReadMessage2` verifies the VM's proof of the device key before exposing
// anything. A caller bound to a VM that must attest then verifies
// `attestation()` against `responderStaticPublicKey()` and `clientNonce()`
// before calling `WriteMessage3`. Once `WriteMessage3` succeeds the session is
// established and this helper is spent.
//
// Callers serialize access. `backend` and `session` must outlive this object,
// and `session` must not be driven directly until the handshake completes.
// Any failure other than `ResourceExhausted` is sticky: `status()` and every
// later call return it, and the caller should drop the connection.
//
// No failure here authenticates the server: until the VM proof verifies, msg2
// may come from any responder. A failure (including `FailedPrecondition` for a
// non-PROVISIONED state) must never make the caller erase its stored device
// key or VM binding; retry with backoff instead.
class DeviceAuthInitiator {
 public:
  static constexpr size_t kMessage1Size =
      InitiatorHandshake::kMinMessage1Size + kDeviceAuthMessage1PayloadSize;
  static constexpr size_t kMessage3Size =
      InitiatorHandshake::kMinMessage3Size + kDeviceAuthMessage3PayloadSize;

  // Copies `deviceKey` (`kDeviceKeySize` bytes) and `keyId`
  // (`kDeviceKeyIdSize` bytes); `status()` is `InvalidArgument` otherwise.
  DeviceAuthInitiator(
      CryptoBackend& backend,
      ClientSession& session,
      ConstByteSpan deviceKey,
      ConstByteSpan keyId) noexcept;
  ~DeviceAuthInitiator() noexcept;

  DeviceAuthInitiator(const DeviceAuthInitiator&) = delete;
  DeviceAuthInitiator& operator=(const DeviceAuthInitiator&) = delete;
  DeviceAuthInitiator(DeviceAuthInitiator&&) = delete;
  DeviceAuthInitiator& operator=(DeviceAuthInitiator&&) = delete;

  [[nodiscard]] Status status() const noexcept {
    return status_;
  }

  // `None` while `status()` is OK; otherwise why the helper failed.
  [[nodiscard]] DeviceAuthFailureReason failureReason() const noexcept {
    return failureReason_;
  }

  // Draws the client nonce from the backend RNG and writes msg1. Returns
  // `ResourceExhausted` with `kMessage1Size` if the output is too small.
  [[nodiscard]] StatusWithSize WriteMessage1(
      ByteSpan websocketPayloadOut) noexcept;

  // Decrypts msg2 into `payloadScratch`, which needs at least
  // `websocketPayload.size() - InitiatorHandshake::kMinMessage2Size` bytes and
  // must stay live and unchanged while `attestation()` is in use. The scratch
  // may be separate, or reuse the msg2 buffer in place or from its start (see
  // `InitiatorHandshake::ReadMessage2`); a scratch starting inside the payload
  // ciphertext returns `InvalidArgument` (not sticky). Reuse needs a backend
  // that supports overlapping AES-GCM buffers; PSA built with
  // MBEDTLS_PSA_ASSUME_EXCLUSIVE_BUFFERS (ESP-IDF) does not promise that (see
  // `CryptoBackend::Aes256GcmOpen`), so keep the scratch separate there.
  // Returns `Unauthenticated` if the VM proof does not verify,
  // `FailedPrecondition` if the state is not PROVISIONED, and `DataLoss` for a
  // malformed payload or a missing, empty, or wrong-sized field. Noise failures
  // pass through from `ClientSession` (e.g. `Unauthenticated` for a msg2 that
  // does not decrypt); `failureReason()` tells these apart.
  [[nodiscard]] Status ReadMessage2(
      ConstByteSpan websocketPayload,
      ByteSpan payloadScratch) noexcept;

  // Writes msg3 and establishes the session. Returns `ResourceExhausted` with
  // `kMessage3Size` if the output is too small.
  [[nodiscard]] StatusWithSize WriteMessage3(
      ByteSpan websocketPayloadOut) noexcept;

  // The attestation bundle from msg2, a view into `payloadScratch`. Empty
  // until `ReadMessage2` succeeds and after a failure.
  [[nodiscard]] ConstByteSpan attestation() const noexcept;

  // The responder's static X25519 public key. Empty until `ReadMessage2`
  // succeeds and after a failure.
  [[nodiscard]] ConstByteSpan responderStaticPublicKey() const noexcept;

  // The client nonce sent in msg1. Empty until `WriteMessage1` succeeds and
  // after a failure.
  [[nodiscard]] ConstByteSpan clientNonce() const noexcept;

 private:
  enum class Stage : uint8_t {
    Init,
    WroteMessage1,
    VerifiedMessage2,
    Established,
    Failed,
  };

  [[nodiscard]] bool HasVerifiedMessage2() const noexcept {
    return stage_ == Stage::VerifiedMessage2 || stage_ == Stage::Established;
  }

  Status Fail(Status status, DeviceAuthFailureReason reason) noexcept;

  CryptoBackend& backend_;
  ClientSession& session_;
  SecretArray<kDeviceKeySize> deviceKey_;
  std::array<uint8_t, kDeviceKeyIdSize> keyId_{};
  std::array<uint8_t, kPrivateAuthNonceSize> clientNonce_{};
  std::array<uint8_t, kPrivateAuthNonceSize> vmNonce_{};
  std::array<uint8_t, kPrivateAuthTranscriptHashSize> message1Hash_{};
  ConstByteSpan attestation_;
  Stage stage_{Stage::Init};
  Status status_{OkStatus()};
  DeviceAuthFailureReason failureReason_{DeviceAuthFailureReason::None};
};

} // namespace musegadgets::noise::core
