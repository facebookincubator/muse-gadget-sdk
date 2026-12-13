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

#include <xplat/noise/core/DeviceAuthInitiator.h>

namespace musegadgets::noise::core {
namespace {

bool IsValidOutput(ByteSpan bytes) noexcept {
  return bytes.data() != nullptr || bytes.empty();
}

bool HasExactInputSize(ConstByteSpan bytes, size_t expected) noexcept {
  return bytes.size() == expected && (bytes.data() != nullptr || bytes.empty());
}

// Failures `ClientSession` returns for a msg2 that is not a valid Noise
// message 2 for this handshake; anything else is a local failure.
DeviceAuthFailureReason ReasonForMessage2NoiseFailure(Status status) noexcept {
  return status.IsUnauthenticated() || status.IsDataLoss() ||
          status.IsInvalidArgument()
      ? DeviceAuthFailureReason::NoiseDecrypt
      : DeviceAuthFailureReason::Internal;
}

static_assert(InitiatorHandshake::kKeySize == kPrivateAuthTranscriptHashSize);

// Callers guarantee `to` holds `from.size()` bytes.
void CopyBytes(ConstByteSpan from, ByteSpan to) noexcept {
  for (size_t i = 0; i < from.size(); ++i) {
    to[i] = from[i];
  }
}

} // namespace

const char* DeviceAuthFailureReasonToString(
    DeviceAuthFailureReason reason) noexcept {
  switch (reason) {
    case DeviceAuthFailureReason::None:
      return "NONE";
    case DeviceAuthFailureReason::InvalidCredentials:
      return "INVALID_CREDENTIALS";
    case DeviceAuthFailureReason::NoiseDecrypt:
      return "NOISE_DECRYPT";
    case DeviceAuthFailureReason::Malformed:
      return "MALFORMED";
    case DeviceAuthFailureReason::NotProvisioned:
      return "NOT_PROVISIONED";
    case DeviceAuthFailureReason::VmProofMismatch:
      return "VM_PROOF_MISMATCH";
    case DeviceAuthFailureReason::Internal:
      return "INTERNAL";
  }
  return "INVALID_REASON";
}

DeviceAuthInitiator::DeviceAuthInitiator(
    CryptoBackend& backend,
    ClientSession& session,
    ConstByteSpan deviceKey,
    ConstByteSpan keyId) noexcept
    : backend_(backend), session_(session) {
  if (!HasExactInputSize(deviceKey, kDeviceKeySize) ||
      !HasExactInputSize(keyId, kDeviceKeyIdSize)) {
    Fail(Status::InvalidArgument(), DeviceAuthFailureReason::InvalidCredentials)
        .IgnoreError();
    return;
  }
  CopyBytes(deviceKey, deviceKey_.span());
  CopyBytes(keyId, ByteSpan(keyId_));
}

DeviceAuthInitiator::~DeviceAuthInitiator() noexcept = default;

StatusWithSize DeviceAuthInitiator::WriteMessage1(
    ByteSpan websocketPayloadOut) noexcept {
  if (!status_.ok()) {
    return StatusWithSize(status_, 0);
  }
  if (stage_ != Stage::Init) {
    return StatusWithSize(Status::FailedPrecondition(), 0);
  }
  if (!IsValidOutput(websocketPayloadOut)) {
    return StatusWithSize(Status::InvalidArgument(), 0);
  }
  if (websocketPayloadOut.size() < kMessage1Size) {
    return StatusWithSize(Status::ResourceExhausted(), kMessage1Size);
  }

  Status status = backend_.Random(ByteSpan(clientNonce_));
  if (!status.ok()) {
    return StatusWithSize(Fail(status, DeviceAuthFailureReason::Internal), 0);
  }

  std::array<uint8_t, kDeviceAuthMessage1PayloadSize> payload{};
  const StatusWithSize encoded = EncodeDeviceAuthMessage1(
      ConstByteSpan(clientNonce_), ConstByteSpan(keyId_), ByteSpan(payload));
  if (!encoded.ok()) {
    return StatusWithSize(
        Fail(encoded.status(), DeviceAuthFailureReason::Internal), 0);
  }

  const StatusWithSize written = session_.WriteHandshakeMessage1(
      ConstByteSpan(payload.data(), encoded.size()), websocketPayloadOut);
  if (!written.ok()) {
    return StatusWithSize(
        Fail(written.status(), DeviceAuthFailureReason::Internal), 0);
  }
  CopyBytes(session_.handshakeHash(), ByteSpan(message1Hash_));

  stage_ = Stage::WroteMessage1;
  return written;
}

Status DeviceAuthInitiator::ReadMessage2(
    ConstByteSpan websocketPayload,
    ByteSpan payloadScratch) noexcept {
  if (!status_.ok()) {
    return status_;
  }
  if (stage_ != Stage::WroteMessage1) {
    return Status::FailedPrecondition();
  }
  // `ClientSession` rejects this too, but here it must not be sticky.
  if (!InitiatorHandshake::IsSupportedMessage2Output(
          websocketPayload, payloadScratch)) {
    return Status::InvalidArgument();
  }

  size_t payloadSize = 0;
  Status status = session_.ReadHandshakeMessage2(
      websocketPayload, payloadScratch, payloadSize);
  if (status.IsResourceExhausted()) {
    return status;
  }
  if (!status.ok()) {
    return Fail(status, ReasonForMessage2NoiseFailure(status));
  }

  DecodedPrivateAuthMessage2 decoded;
  if (!DecodePrivateAuthMessage2(
           payloadScratch.subspan(0, payloadSize), decoded)
           .ok()) {
    return Fail(Status::DataLoss(), DeviceAuthFailureReason::Malformed);
  }
  if (!decoded.has_state || decoded.state != PrivateAuthState::Provisioned) {
    return Fail(
        Status::FailedPrecondition(), DeviceAuthFailureReason::NotProvisioned);
  }
  // The server reserves the client-only hardware binding field; a device
  // handshake never carries one.
  if (!decoded.has_attestation || decoded.attestation.empty() ||
      !decoded.has_vm_nonce ||
      decoded.vm_nonce.size() != kPrivateAuthNonceSize ||
      !decoded.has_vm_proof ||
      decoded.vm_proof.size() != kPrivateAuthProofSize ||
      decoded.has_hardware_binding) {
    return Fail(Status::DataLoss(), DeviceAuthFailureReason::Malformed);
  }

  status = VerifyDeviceVmProof(
      backend_,
      deviceKey_.span(),
      DeviceAuthProofContext{
          ConstByteSpan(keyId_),
          ConstByteSpan(message1Hash_),
          ConstByteSpan(clientNonce_),
          decoded.vm_nonce,
      },
      decoded.vm_proof);
  if (!status.ok()) {
    return Fail(
        status,
        status.IsUnauthenticated() ? DeviceAuthFailureReason::VmProofMismatch
                                   : DeviceAuthFailureReason::Internal);
  }

  CopyBytes(decoded.vm_nonce, ByteSpan(vmNonce_));
  attestation_ = decoded.attestation;
  stage_ = Stage::VerifiedMessage2;
  return OkStatus();
}

StatusWithSize DeviceAuthInitiator::WriteMessage3(
    ByteSpan websocketPayloadOut) noexcept {
  if (!status_.ok()) {
    return StatusWithSize(status_, 0);
  }
  if (stage_ != Stage::VerifiedMessage2) {
    return StatusWithSize(Status::FailedPrecondition(), 0);
  }
  if (!IsValidOutput(websocketPayloadOut)) {
    return StatusWithSize(Status::InvalidArgument(), 0);
  }
  if (websocketPayloadOut.size() < kMessage3Size) {
    return StatusWithSize(Status::ResourceExhausted(), kMessage3Size);
  }

  // Before msg3 the session's handshake hash is the hash after msg2.
  SecretArray<kPrivateAuthProofSize> clientProof;
  Status status = ComputeDeviceClientProof(
      backend_,
      deviceKey_.span(),
      DeviceAuthProofContext{
          ConstByteSpan(keyId_),
          session_.handshakeHash(),
          ConstByteSpan(clientNonce_),
          ConstByteSpan(vmNonce_),
      },
      clientProof.span());
  if (!status.ok()) {
    return StatusWithSize(Fail(status, DeviceAuthFailureReason::Internal), 0);
  }

  SecretArray<kDeviceAuthMessage3PayloadSize> payload;
  const StatusWithSize encoded =
      EncodeDeviceAuthMessage3(clientProof.span(), payload.span());
  if (!encoded.ok()) {
    return StatusWithSize(
        Fail(encoded.status(), DeviceAuthFailureReason::Internal), 0);
  }

  const StatusWithSize written = session_.WriteHandshakeMessage3(
      ConstByteSpan(payload.data(), encoded.size()), websocketPayloadOut);
  if (!written.ok()) {
    return StatusWithSize(
        Fail(written.status(), DeviceAuthFailureReason::Internal), 0);
  }

  Zeroize(deviceKey_.span());
  stage_ = Stage::Established;
  return written;
}

ConstByteSpan DeviceAuthInitiator::attestation() const noexcept {
  return HasVerifiedMessage2() ? attestation_ : ConstByteSpan();
}

ConstByteSpan DeviceAuthInitiator::responderStaticPublicKey() const noexcept {
  return HasVerifiedMessage2() ? session_.peerStaticPublicKey()
                               : ConstByteSpan();
}

ConstByteSpan DeviceAuthInitiator::clientNonce() const noexcept {
  return stage_ == Stage::Init || stage_ == Stage::Failed
      ? ConstByteSpan()
      : ConstByteSpan(clientNonce_);
}

Status DeviceAuthInitiator::Fail(
    Status status,
    DeviceAuthFailureReason reason) noexcept {
  Zeroize(deviceKey_.span());
  attestation_ = ConstByteSpan();
  stage_ = Stage::Failed;
  status_ = status.ok() ? Status::Internal() : status;
  failureReason_ = status.ok() ? DeviceAuthFailureReason::Internal : reason;
  return status_;
}

} // namespace musegadgets::noise::core
