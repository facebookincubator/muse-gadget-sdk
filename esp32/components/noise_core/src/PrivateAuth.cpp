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

#include <xplat/noise/core/PrivateAuth.h>

#include <array>
#include <limits>

#include <xplat/noise/core/BufferWriter.h>
#include <xplat/noise/core/Secret.h>

namespace musegadgets::noise::core {
namespace {

constexpr uint64_t kMaxFieldNumber = (1u << 29) - 1;
constexpr uint8_t kWireVarint = 0;
constexpr uint8_t kWireFixed64 = 1;
constexpr uint8_t kWireLengthDelimited = 2;
constexpr uint8_t kWireFixed32 = 5;

constexpr char kKeyDerivationLabel[] = "hatch.noise-auth.key.v1";
constexpr char kVmKeyLabel[] = "vm-proof-key";
constexpr char kClientKeyLabel[] = "client-proof-key";
constexpr char kVmProofLabel[] = "hatch.noise-auth.vm-proof.v1";
constexpr char kClientProofLabel[] = "hatch.noise-auth.client-proof.v1";

constexpr char kDeviceKeyDerivationLabel[] = "hatch.noise-auth.device-key.v1";
constexpr char kDeviceVmKeyLabel[] = "device-vm-proof-key";
constexpr char kDeviceClientKeyLabel[] = "device-client-proof-key";
constexpr char kDeviceVmProofLabel[] = "hatch.noise-auth.device-vm-proof.v1";
constexpr char kDeviceClientProofLabel[] =
    "hatch.noise-auth.device-client-proof.v1";
// The fixed device payload sizes assume one-byte field lengths.
static_assert(kPrivateAuthNonceSize < 0x80);
static_assert(kDeviceKeyIdSize < 0x80);
static_assert(kPrivateAuthProofSize < 0x80);

bool IsValidInput(ConstByteSpan bytes) noexcept {
  return bytes.data() != nullptr || bytes.empty();
}

bool IsValidOutput(ByteSpan bytes) noexcept {
  return bytes.data() != nullptr || bytes.empty();
}

bool IsValidString(StringView value) noexcept {
  return value.data() != nullptr || value.empty();
}

bool RangesOverlap(
    const uint8_t* lhs,
    size_t lhsSize,
    const uint8_t* rhs,
    size_t rhsSize) noexcept {
  if (lhsSize == 0 || rhsSize == 0 || lhs == nullptr || rhs == nullptr) {
    return false;
  }
  const uintptr_t lhsBegin = reinterpret_cast<uintptr_t>(lhs);
  const uintptr_t rhsBegin = reinterpret_cast<uintptr_t>(rhs);
  const uintptr_t lhsEnd = lhsBegin + lhsSize;
  const uintptr_t rhsEnd = rhsBegin + rhsSize;
  return lhsBegin < rhsEnd && rhsBegin < lhsEnd;
}

template <size_t kSize>
ConstByteSpan LiteralSpan(const char (&value)[kSize]) noexcept {
  return ConstByteSpan(
      reinterpret_cast<const uint8_t*>(value), kSize == 0 ? 0 : kSize - 1);
}

size_t VarintSize(uint64_t value) noexcept {
  size_t size = 1;
  while (value >= 0x80) {
    value >>= 7;
    ++size;
  }
  return size;
}

bool AddSize(size_t value, size_t& total) noexcept {
  if (value > std::numeric_limits<size_t>::max() - total) {
    return false;
  }
  total += value;
  return true;
}

bool AddLengthDelimitedSize(size_t payloadSize, size_t& total) noexcept {
  return AddSize(1, total) && AddSize(VarintSize(payloadSize), total) &&
      AddSize(payloadSize, total);
}

Status AppendVarint(BufferWriter& writer, uint64_t value) noexcept {
  while (value >= 0x80) {
    Status status =
        writer.AppendByte(static_cast<uint8_t>((value & 0x7f) | 0x80));
    if (!status.ok()) {
      return status;
    }
    value >>= 7;
  }
  return writer.AppendByte(static_cast<uint8_t>(value));
}

Status AppendLengthDelimited(
    BufferWriter& writer,
    uint8_t fieldKey,
    ConstByteSpan value) noexcept {
  Status status = writer.AppendByte(fieldKey);
  if (status.ok()) {
    status = AppendVarint(writer, value.size());
  }
  if (status.ok()) {
    status = writer.Append(value);
  }
  return status;
}

class ProtoReader {
 public:
  explicit ProtoReader(ConstByteSpan input) noexcept : input_(input) {}

  [[nodiscard]] bool empty() const noexcept {
    return offset_ == input_.size();
  }

  [[nodiscard]] bool ReadVarint(uint64_t& value) noexcept {
    value = 0;
    for (size_t i = 0; i < 10; ++i) {
      if (offset_ >= input_.size()) {
        return false;
      }
      const uint8_t byte = input_[offset_++];
      if (i == 9 && byte > 1) {
        return false;
      }
      value |= static_cast<uint64_t>(byte & 0x7f) << (i * 7);
      if ((byte & 0x80) == 0) {
        return true;
      }
    }
    return false;
  }

  [[nodiscard]] bool ReadLengthDelimited(ConstByteSpan& value) noexcept {
    uint64_t length = 0;
    if (!ReadVarint(length) || length > input_.size() - offset_) {
      return false;
    }
    value = input_.subspan(offset_, static_cast<size_t>(length));
    offset_ += static_cast<size_t>(length);
    return true;
  }

  [[nodiscard]] bool SkipField(uint8_t wireType) noexcept {
    switch (wireType) {
      case kWireVarint: {
        uint64_t ignored = 0;
        return ReadVarint(ignored);
      }
      case kWireFixed64:
        return SkipBytes(8);
      case kWireLengthDelimited: {
        ConstByteSpan ignored;
        return ReadLengthDelimited(ignored);
      }
      case kWireFixed32:
        return SkipBytes(4);
      default:
        return false;
    }
  }

 private:
  [[nodiscard]] bool SkipBytes(size_t size) noexcept {
    if (size > input_.size() - offset_) {
      return false;
    }
    offset_ += size;
    return true;
  }

  ConstByteSpan input_;
  size_t offset_{0};
};

bool IsValidProofContext(PrivateAuthProofContext context) noexcept {
  return IsValidInput(context.transcript_hash) &&
      context.transcript_hash.size() == kPrivateAuthTranscriptHashSize &&
      IsValidInput(context.client_nonce) &&
      (context.client_nonce.empty() ||
       context.client_nonce.size() == kPrivateAuthNonceSize) &&
      IsValidInput(context.vm_nonce) &&
      context.vm_nonce.size() == kPrivateAuthNonceSize;
}

bool HasExactInputSize(ConstByteSpan bytes, size_t expected) noexcept {
  return bytes.size() == expected && IsValidInput(bytes);
}

bool IsValidDeviceProofContext(DeviceAuthProofContext context) noexcept {
  return HasExactInputSize(context.key_id, kDeviceKeyIdSize) &&
      HasExactInputSize(
             context.transcript_hash, kPrivateAuthTranscriptHashSize) &&
      HasExactInputSize(context.client_nonce, kPrivateAuthNonceSize) &&
      HasExactInputSize(context.vm_nonce, kPrivateAuthNonceSize);
}

// HMAC(HMAC(key, keyDerivationLabel || proofKeyLabel), inputs...).
Status ComputeLabeledMac(
    CryptoBackend& backend,
    ConstByteSpan key,
    ConstByteSpan keyDerivationLabel,
    ConstByteSpan proofKeyLabel,
    Span<const ConstByteSpan> inputs,
    ByteSpan proofOut) noexcept {
  SecretArray<kPrivateAuthProofSize> proofKey;
  const std::array<ConstByteSpan, 2> keyInputs = {
      {keyDerivationLabel, proofKeyLabel}};
  Status status = backend.HmacSha256(
      key, Span<const ConstByteSpan>(keyInputs), proofKey.span());
  if (status.ok()) {
    status = backend.HmacSha256(proofKey.span(), inputs, proofOut);
  }
  if (!status.ok()) {
    Zeroize(proofOut);
  }
  return status;
}

Status CompareProofs(ConstByteSpan expected, ConstByteSpan proof) noexcept {
  uint8_t difference = 0;
  for (size_t i = 0; i < expected.size(); ++i) {
    difference |= static_cast<uint8_t>(expected[i] ^ proof[i]);
  }
  return difference == 0 ? OkStatus() : Status::Unauthenticated();
}

Status ComputeProof(
    CryptoBackend& backend,
    ConstByteSpan unlockKey,
    PrivateAuthProofContext context,
    ConstByteSpan proofKeyLabel,
    ConstByteSpan proofLabel,
    bool vmProof,
    ByteSpan proofOut) noexcept {
  if (!IsValidInput(unlockKey) || unlockKey.size() != kPrivateAuthUnlockKeySize ||
      !IsValidProofContext(context) || !IsValidOutput(proofOut) ||
      proofOut.size() != kPrivateAuthProofSize) {
    return Status::InvalidArgument();
  }

  const std::array<ConstByteSpan, 4> inputs = vmProof
      ? std::array<ConstByteSpan, 4>{{
            proofLabel,
            context.transcript_hash,
            context.client_nonce,
            context.vm_nonce,
        }}
      : std::array<ConstByteSpan, 4>{{
            proofLabel,
            context.transcript_hash,
            context.vm_nonce,
            context.client_nonce,
        }};
  return ComputeLabeledMac(
      backend,
      unlockKey,
      LiteralSpan(kKeyDerivationLabel),
      proofKeyLabel,
      Span<const ConstByteSpan>(inputs),
      proofOut);
}

Status VerifyProof(
    CryptoBackend& backend,
    ConstByteSpan unlockKey,
    PrivateAuthProofContext context,
    ConstByteSpan proofKeyLabel,
    ConstByteSpan proofLabel,
    bool vmProof,
    ConstByteSpan proof) noexcept {
  if (!IsValidInput(proof) || proof.size() != kPrivateAuthProofSize) {
    return Status::InvalidArgument();
  }

  SecretArray<kPrivateAuthProofSize> expected;
  Status status = ComputeProof(
      backend,
      unlockKey,
      context,
      proofKeyLabel,
      proofLabel,
      vmProof,
      expected.span());
  if (!status.ok()) {
    return status;
  }
  return CompareProofs(expected.span(), proof);
}

// The VM proof binds `client_nonce || vm_nonce`; the client proof binds them
// in the opposite order, like the unlock proofs.
Status ComputeDeviceProof(
    CryptoBackend& backend,
    ConstByteSpan deviceKey,
    DeviceAuthProofContext context,
    bool vmProof,
    ByteSpan proofOut) noexcept {
  if (!HasExactInputSize(deviceKey, kDeviceKeySize) ||
      !IsValidDeviceProofContext(context) || !IsValidOutput(proofOut) ||
      proofOut.size() != kPrivateAuthProofSize) {
    return Status::InvalidArgument();
  }

  const std::array<ConstByteSpan, 5> inputs = vmProof
      ? std::array<ConstByteSpan, 5>{{
            LiteralSpan(kDeviceVmProofLabel),
            context.key_id,
            context.transcript_hash,
            context.client_nonce,
            context.vm_nonce,
        }}
      : std::array<ConstByteSpan, 5>{{
            LiteralSpan(kDeviceClientProofLabel),
            context.key_id,
            context.transcript_hash,
            context.vm_nonce,
            context.client_nonce,
        }};
  return ComputeLabeledMac(
      backend,
      deviceKey,
      LiteralSpan(kDeviceKeyDerivationLabel),
      vmProof ? LiteralSpan(kDeviceVmKeyLabel)
              : LiteralSpan(kDeviceClientKeyLabel),
      Span<const ConstByteSpan>(inputs),
      proofOut);
}

Status VerifyDeviceProof(
    CryptoBackend& backend,
    ConstByteSpan deviceKey,
    DeviceAuthProofContext context,
    bool vmProof,
    ConstByteSpan proof) noexcept {
  if (!HasExactInputSize(proof, kPrivateAuthProofSize)) {
    return Status::InvalidArgument();
  }

  SecretArray<kPrivateAuthProofSize> expected;
  Status status =
      ComputeDeviceProof(backend, deviceKey, context, vmProof, expected.span());
  if (!status.ok()) {
    return status;
  }
  return CompareProofs(expected.span(), proof);
}

} // namespace

size_t EncodedPrivateAuthMessage1Size(size_t clientNonceSize) noexcept {
  if (clientNonceSize != kPrivateAuthNonceSize) {
    return 0;
  }
  size_t size = 0;
  return AddLengthDelimitedSize(clientNonceSize, size) ? size : 0;
}

StatusWithSize EncodePrivateAuthMessage1(
    ConstByteSpan clientNonce,
    ByteSpan out) noexcept {
  if (!IsValidInput(clientNonce) ||
      clientNonce.size() != kPrivateAuthNonceSize || !IsValidOutput(out)) {
    return StatusWithSize(Status::InvalidArgument(), 0);
  }
  const size_t required = EncodedPrivateAuthMessage1Size(clientNonce.size());
  if (out.size() < required) {
    return StatusWithSize(Status::ResourceExhausted(), required);
  }
  if (RangesOverlap(
          clientNonce.data(), clientNonce.size(), out.data(), required)) {
    return StatusWithSize(Status::InvalidArgument(), 0);
  }

  BufferWriter writer(out);
  const Status status = AppendLengthDelimited(writer, 0x0a, clientNonce);
  return StatusWithSize(status, status.ok() ? writer.written() : required);
}

Status DecodePrivateAuthMessage2(
    ConstByteSpan payload,
    DecodedPrivateAuthMessage2& out) noexcept {
  out = DecodedPrivateAuthMessage2{};
  if (!IsValidInput(payload)) {
    return Status::InvalidArgument();
  }

  ProtoReader reader(payload);
  DecodedPrivateAuthMessage2 decoded;
  const auto dataLoss = [&out, &decoded]() {
    out.has_recognized_v2_field = decoded.has_recognized_v2_field;
    return Status::DataLoss();
  };
  while (!reader.empty()) {
    uint64_t key = 0;
    if (!reader.ReadVarint(key)) {
      return dataLoss();
    }
    const uint64_t fieldNumber = key >> 3;
    const uint8_t wireType = static_cast<uint8_t>(key & 0x07);
    if (fieldNumber == 0 || fieldNumber > kMaxFieldNumber) {
      return dataLoss();
    }

    if (fieldNumber == 1 && wireType == kWireLengthDelimited) {
      decoded.has_recognized_v2_field = true;
      if (!reader.ReadLengthDelimited(decoded.attestation)) {
        return dataLoss();
      }
      decoded.has_attestation = true;
      continue;
    }
    if (fieldNumber == 2 && wireType == kWireVarint) {
      decoded.has_recognized_v2_field = true;
      uint64_t state = 0;
      if (!reader.ReadVarint(state) ||
          state > static_cast<uint8_t>(PrivateAuthState::Provisioned)) {
        return dataLoss();
      }
      decoded.state = static_cast<PrivateAuthState>(state);
      decoded.has_state = true;
      continue;
    }
    if (fieldNumber == 3 && wireType == kWireLengthDelimited) {
      decoded.has_recognized_v2_field = true;
      if (!reader.ReadLengthDelimited(decoded.vm_nonce)) {
        return dataLoss();
      }
      decoded.has_vm_nonce = true;
      continue;
    }
    if (fieldNumber == 4 && wireType == kWireLengthDelimited) {
      decoded.has_recognized_v2_field = true;
      if (!reader.ReadLengthDelimited(decoded.vm_proof)) {
        return dataLoss();
      }
      decoded.has_vm_proof = true;
      continue;
    }
    if (fieldNumber == 5) {
      // Preserve v2 recognition on parse failure so migration cannot treat a
      // malformed hardware binding as a legacy attestation payload.
      if (wireType == kWireLengthDelimited) {
        decoded.has_recognized_v2_field = true;
      }
      ConstByteSpan hardwareBinding;
      if (wireType != kWireLengthDelimited || decoded.has_hardware_binding ||
          !reader.ReadLengthDelimited(hardwareBinding)) {
        return dataLoss();
      }
      ProtoReader nested(hardwareBinding);
      bool hasBindingId = false;
      bool hasBindingNonce = false;
      while (!nested.empty()) {
        uint64_t nestedKey = 0;
        if (!nested.ReadVarint(nestedKey)) {
          return dataLoss();
        }
        const uint64_t nestedField = nestedKey >> 3;
        const uint8_t nestedWireType = static_cast<uint8_t>(nestedKey & 0x07);
        if (nestedField == 0 || nestedField > kMaxFieldNumber) {
          return dataLoss();
        }
        if (nestedField == 1) {
          if (nestedWireType != kWireLengthDelimited || hasBindingId ||
              !nested.ReadLengthDelimited(decoded.hardware_binding_id)) {
            return dataLoss();
          }
          hasBindingId = true;
        } else if (nestedField == 2) {
          if (nestedWireType != kWireLengthDelimited || hasBindingNonce ||
              !nested.ReadLengthDelimited(decoded.hardware_binding_nonce)) {
            return dataLoss();
          }
          hasBindingNonce = true;
        } else if (!nested.SkipField(nestedWireType)) {
          return dataLoss();
        }
      }
      if (!hasBindingId || decoded.hardware_binding_id.empty() ||
          !hasBindingNonce || decoded.hardware_binding_nonce.empty()) {
        return dataLoss();
      }
      decoded.has_hardware_binding = true;
      continue;
    }
    if (!reader.SkipField(wireType)) {
      return dataLoss();
    }
  }

  out = decoded;
  return OkStatus();
}

size_t EncodedPrivateAuthMessage3Size(
    StringView unlockToken,
    PrivateAuthKeyKind keyKind,
    size_t keyMaterialSize) noexcept {
  if (!IsValidString(unlockToken) || unlockToken.empty() ||
      keyMaterialSize != kPrivateAuthUnlockKeySize ||
      (keyKind != PrivateAuthKeyKind::Fresh &&
       keyKind != PrivateAuthKeyKind::Proof)) {
    return 0;
  }
  size_t size = 0;
  if (!AddLengthDelimitedSize(unlockToken.size(), size) ||
      !AddLengthDelimitedSize(keyMaterialSize, size)) {
    return 0;
  }
  return size;
}

StatusWithSize EncodePrivateAuthMessage3(
    StringView unlockToken,
    PrivateAuthKeyKind keyKind,
    ConstByteSpan keyMaterial,
    ByteSpan out) noexcept {
  const size_t required =
      EncodedPrivateAuthMessage3Size(unlockToken, keyKind, keyMaterial.size());
  if (required == 0 || !IsValidInput(keyMaterial) || !IsValidOutput(out)) {
    return StatusWithSize(Status::InvalidArgument(), 0);
  }
  if (out.size() < required) {
    return StatusWithSize(Status::ResourceExhausted(), required);
  }

  const ConstByteSpan tokenBytes(
      reinterpret_cast<const uint8_t*>(unlockToken.data()), unlockToken.size());
  if (RangesOverlap(
          tokenBytes.data(), tokenBytes.size(), out.data(), required) ||
      RangesOverlap(
          keyMaterial.data(), keyMaterial.size(), out.data(), required)) {
    return StatusWithSize(Status::InvalidArgument(), 0);
  }
  const uint8_t keyField = keyKind == PrivateAuthKeyKind::Fresh ? 0x12 : 0x1a;
  BufferWriter writer(out);
  Status status = AppendLengthDelimited(writer, 0x0a, tokenBytes);
  if (status.ok()) {
    status = AppendLengthDelimited(writer, keyField, keyMaterial);
  }
  return StatusWithSize(status, status.ok() ? writer.written() : required);
}

Status ComputePrivateAuthVmProof(
    CryptoBackend& backend,
    ConstByteSpan unlockKey,
    PrivateAuthProofContext context,
    ByteSpan proofOut) noexcept {
  return ComputeProof(
      backend,
      unlockKey,
      context,
      LiteralSpan(kVmKeyLabel),
      LiteralSpan(kVmProofLabel),
      true,
      proofOut);
}

Status ComputePrivateAuthClientProof(
    CryptoBackend& backend,
    ConstByteSpan unlockKey,
    PrivateAuthProofContext context,
    ByteSpan proofOut) noexcept {
  return ComputeProof(
      backend,
      unlockKey,
      context,
      LiteralSpan(kClientKeyLabel),
      LiteralSpan(kClientProofLabel),
      false,
      proofOut);
}

Status VerifyPrivateAuthVmProof(
    CryptoBackend& backend,
    ConstByteSpan unlockKey,
    PrivateAuthProofContext context,
    ConstByteSpan proof) noexcept {
  return VerifyProof(
      backend,
      unlockKey,
      context,
      LiteralSpan(kVmKeyLabel),
      LiteralSpan(kVmProofLabel),
      true,
      proof);
}

Status VerifyPrivateAuthClientProof(
    CryptoBackend& backend,
    ConstByteSpan unlockKey,
    PrivateAuthProofContext context,
    ConstByteSpan proof) noexcept {
  return VerifyProof(
      backend,
      unlockKey,
      context,
      LiteralSpan(kClientKeyLabel),
      LiteralSpan(kClientProofLabel),
      false,
      proof);
}

size_t EncodedDeviceAuthMessage1Size(
    size_t clientNonceSize,
    size_t keyIdSize) noexcept {
  if (clientNonceSize != kPrivateAuthNonceSize ||
      keyIdSize != kDeviceKeyIdSize) {
    return 0;
  }
  return kDeviceAuthMessage1PayloadSize;
}

StatusWithSize EncodeDeviceAuthMessage1(
    ConstByteSpan clientNonce,
    ConstByteSpan keyId,
    ByteSpan out) noexcept {
  if (!HasExactInputSize(clientNonce, kPrivateAuthNonceSize) ||
      !HasExactInputSize(keyId, kDeviceKeyIdSize) || !IsValidOutput(out)) {
    return StatusWithSize(Status::InvalidArgument(), 0);
  }
  const size_t required =
      EncodedDeviceAuthMessage1Size(clientNonce.size(), keyId.size());
  if (out.size() < required) {
    return StatusWithSize(Status::ResourceExhausted(), required);
  }
  if (RangesOverlap(
          clientNonce.data(), clientNonce.size(), out.data(), required) ||
      RangesOverlap(keyId.data(), keyId.size(), out.data(), required)) {
    return StatusWithSize(Status::InvalidArgument(), 0);
  }

  BufferWriter writer(out);
  Status status = AppendLengthDelimited(writer, 0x0a, clientNonce);
  if (status.ok()) {
    status = AppendLengthDelimited(writer, 0x1a, keyId);
  }
  return StatusWithSize(status, status.ok() ? writer.written() : required);
}

size_t EncodedDeviceAuthMessage3Size(size_t proofSize) noexcept {
  return proofSize == kPrivateAuthProofSize ? kDeviceAuthMessage3PayloadSize
                                            : 0;
}

StatusWithSize EncodeDeviceAuthMessage3(
    ConstByteSpan clientProof,
    ByteSpan out) noexcept {
  if (!HasExactInputSize(clientProof, kPrivateAuthProofSize) ||
      !IsValidOutput(out)) {
    return StatusWithSize(Status::InvalidArgument(), 0);
  }
  const size_t required = EncodedDeviceAuthMessage3Size(clientProof.size());
  if (out.size() < required) {
    return StatusWithSize(Status::ResourceExhausted(), required);
  }
  if (RangesOverlap(
          clientProof.data(), clientProof.size(), out.data(), required)) {
    return StatusWithSize(Status::InvalidArgument(), 0);
  }

  BufferWriter writer(out);
  const Status status = AppendLengthDelimited(writer, 0x1a, clientProof);
  return StatusWithSize(status, status.ok() ? writer.written() : required);
}

Status ComputeDeviceVmProof(
    CryptoBackend& backend,
    ConstByteSpan deviceKey,
    DeviceAuthProofContext context,
    ByteSpan proofOut) noexcept {
  return ComputeDeviceProof(backend, deviceKey, context, true, proofOut);
}

Status ComputeDeviceClientProof(
    CryptoBackend& backend,
    ConstByteSpan deviceKey,
    DeviceAuthProofContext context,
    ByteSpan proofOut) noexcept {
  return ComputeDeviceProof(backend, deviceKey, context, false, proofOut);
}

Status VerifyDeviceVmProof(
    CryptoBackend& backend,
    ConstByteSpan deviceKey,
    DeviceAuthProofContext context,
    ConstByteSpan proof) noexcept {
  return VerifyDeviceProof(backend, deviceKey, context, true, proof);
}

Status VerifyDeviceClientProof(
    CryptoBackend& backend,
    ConstByteSpan deviceKey,
    DeviceAuthProofContext context,
    ConstByteSpan proof) noexcept {
  return VerifyDeviceProof(backend, deviceKey, context, false, proof);
}

} // namespace musegadgets::noise::core
