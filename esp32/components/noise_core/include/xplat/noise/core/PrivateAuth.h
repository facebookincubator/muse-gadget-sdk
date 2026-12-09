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

#include <cstddef>
#include <cstdint>

#include <xplat/noise/core/CryptoBackend.h>
#include <xplat/noise/core/Span.h>
#include <xplat/noise/core/Status.h>
#include <xplat/noise/core/StringView.h>

namespace musegadgets::noise::core {

inline constexpr size_t kPrivateAuthUnlockKeySize = 32;
inline constexpr size_t kPrivateAuthNonceSize = 32;
inline constexpr size_t kPrivateAuthTranscriptHashSize = 32;
inline constexpr size_t kPrivateAuthProofSize = 32;

// Device-key handshake: the device names a key with a
// 16-byte id in msg1 and both sides prove possession of the 32-byte key the
// way the unlock handshake proves its unlock key, under disjoint labels.
inline constexpr size_t kDeviceKeySize = 32;
inline constexpr size_t kDeviceKeyIdSize = 16;
// `0a 20 <client_nonce> 1a 10 <key_id>`.
inline constexpr size_t kDeviceAuthMessage1PayloadSize =
    2 + kPrivateAuthNonceSize + 2 + kDeviceKeyIdSize;
// `1a 20 <device_client_proof>`.
inline constexpr size_t kDeviceAuthMessage3PayloadSize =
    2 + kPrivateAuthProofSize;

enum class PrivateAuthState : uint8_t {
  Unknown = 0,
  Unprovisioned = 1,
  Provisioned = 2,
};

enum class PrivateAuthKeyKind : uint8_t {
  Fresh,
  Proof,
};

struct DecodedPrivateAuthMessage2 {
  ConstByteSpan attestation;
  PrivateAuthState state{PrivateAuthState::Unknown};
  ConstByteSpan vm_nonce;
  ConstByteSpan vm_proof;
  ConstByteSpan hardware_binding_id;
  ConstByteSpan hardware_binding_nonce;
  bool has_attestation{false};
  bool has_state{false};
  bool has_vm_nonce{false};
  bool has_vm_proof{false};
  bool has_hardware_binding{false};
  bool has_recognized_v2_field{false};
};

struct PrivateAuthProofContext {
  ConstByteSpan transcript_hash;
  ConstByteSpan client_nonce;
  ConstByteSpan vm_nonce;
};

// Unlike `PrivateAuthProofContext`, every field is mandatory and fixed-size.
// `transcript_hash` is the handshake hash after msg1 for the VM proof and
// after msg2 for the client proof.
struct DeviceAuthProofContext {
  ConstByteSpan key_id;
  ConstByteSpan transcript_hash;
  ConstByteSpan client_nonce;
  ConstByteSpan vm_nonce;
};

[[nodiscard]] size_t EncodedPrivateAuthMessage1Size(
    size_t clientNonceSize) noexcept;

[[nodiscard]] StatusWithSize EncodePrivateAuthMessage1(
    ConstByteSpan clientNonce,
    ByteSpan out) noexcept;

[[nodiscard]] Status DecodePrivateAuthMessage2(
    ConstByteSpan payload,
    DecodedPrivateAuthMessage2& out) noexcept;

[[nodiscard]] size_t EncodedPrivateAuthMessage3Size(
    StringView unlockToken,
    PrivateAuthKeyKind keyKind,
    size_t keyMaterialSize) noexcept;

[[nodiscard]] StatusWithSize EncodePrivateAuthMessage3(
    StringView unlockToken,
    PrivateAuthKeyKind keyKind,
    ConstByteSpan keyMaterial,
    ByteSpan out) noexcept;

[[nodiscard]] Status ComputePrivateAuthVmProof(
    CryptoBackend& backend,
    ConstByteSpan unlockKey,
    PrivateAuthProofContext context,
    ByteSpan proofOut) noexcept;

[[nodiscard]] Status ComputePrivateAuthClientProof(
    CryptoBackend& backend,
    ConstByteSpan unlockKey,
    PrivateAuthProofContext context,
    ByteSpan proofOut) noexcept;

[[nodiscard]] Status VerifyPrivateAuthVmProof(
    CryptoBackend& backend,
    ConstByteSpan unlockKey,
    PrivateAuthProofContext context,
    ConstByteSpan proof) noexcept;

[[nodiscard]] Status VerifyPrivateAuthClientProof(
    CryptoBackend& backend,
    ConstByteSpan unlockKey,
    PrivateAuthProofContext context,
    ConstByteSpan proof) noexcept;

// Returns 0 unless both sizes are exact.
[[nodiscard]] size_t EncodedDeviceAuthMessage1Size(
    size_t clientNonceSize,
    size_t keyIdSize) noexcept;

[[nodiscard]] StatusWithSize EncodeDeviceAuthMessage1(
    ConstByteSpan clientNonce,
    ConstByteSpan keyId,
    ByteSpan out) noexcept;

// Returns 0 unless `proofSize` is exact.
[[nodiscard]] size_t EncodedDeviceAuthMessage3Size(size_t proofSize) noexcept;

[[nodiscard]] StatusWithSize EncodeDeviceAuthMessage3(
    ConstByteSpan clientProof,
    ByteSpan out) noexcept;

[[nodiscard]] Status ComputeDeviceVmProof(
    CryptoBackend& backend,
    ConstByteSpan deviceKey,
    DeviceAuthProofContext context,
    ByteSpan proofOut) noexcept;

[[nodiscard]] Status ComputeDeviceClientProof(
    CryptoBackend& backend,
    ConstByteSpan deviceKey,
    DeviceAuthProofContext context,
    ByteSpan proofOut) noexcept;

[[nodiscard]] Status VerifyDeviceVmProof(
    CryptoBackend& backend,
    ConstByteSpan deviceKey,
    DeviceAuthProofContext context,
    ConstByteSpan proof) noexcept;

[[nodiscard]] Status VerifyDeviceClientProof(
    CryptoBackend& backend,
    ConstByteSpan deviceKey,
    DeviceAuthProofContext context,
    ConstByteSpan proof) noexcept;

} // namespace musegadgets::noise::core
