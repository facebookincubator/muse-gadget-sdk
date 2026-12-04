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

// TEST-ONLY CryptoBackend on the host's OpenSSL (libcrypto 3.x). It exists so
// the Link core's native tests run real X25519 / SHA-256 / HKDF / AES-256-GCM
// without the ESP-IDF PSA stack; it is checked against the cacophony
// Noise_XX_25519_AESGCM_SHA256 vector and RFC 7748 before any session test.
// It is not a device backend and makes no claim about the GIGA's crypto.

#pragma once

#include <cstddef>
#include <cstdint>

#include <xplat/noise/core/CryptoBackend.h>

namespace giga::test {

namespace nc = musegadgets::noise::core;

class OpenSslBackend final : public nc::CryptoBackend {
 public:
  OpenSslBackend() noexcept = default;
  ~OpenSslBackend() noexcept override = default;

  // Failure injection: the next `n` Random() calls succeed, then they fail
  // until reset with -1 (never fail).
  void FailRandomAfter(long n) noexcept { randomBudget_ = n; }
  uint64_t random_calls() const noexcept { return randomCalls_; }

  nc::Status Random(nc::ByteSpan out) noexcept override;
  nc::Status X25519GenerateKeypair(nc::ByteSpan privateKey32,
                                   nc::ByteSpan publicKey32) noexcept override;
  nc::Status X25519PublicFromPrivate(nc::ConstByteSpan privateKey32,
                                     nc::ByteSpan publicKey32) noexcept override;
  nc::Status X25519Dh(nc::ConstByteSpan privateKey32,
                      nc::ConstByteSpan peerPublic32,
                      nc::ByteSpan sharedSecret32) noexcept override;
  nc::Status Sha256(nc::ConstByteSpan data, nc::ByteSpan digest32) noexcept override;
  nc::Status Sha256Concat(nc::ConstByteSpan prefix, nc::ConstByteSpan suffix,
                          nc::ByteSpan digest32) noexcept override;
  nc::Status HkdfSha256(nc::ConstByteSpan salt, nc::ConstByteSpan ikm,
                        nc::ConstByteSpan info,
                        nc::Span<nc::ByteSpan> outputs) noexcept override;
  nc::Status Aes256GcmSeal(nc::ConstByteSpan key32, nc::ConstByteSpan nonce12,
                           nc::ConstByteSpan aad, nc::ConstByteSpan plaintext,
                           nc::ByteSpan ciphertextAndTagOut) noexcept override;
  nc::Status Aes256GcmOpen(nc::ConstByteSpan key32, nc::ConstByteSpan nonce12,
                           nc::ConstByteSpan aad,
                           nc::ConstByteSpan ciphertextAndTag,
                           nc::ByteSpan plaintextOut) noexcept override;

 private:
  long randomBudget_{-1};
  uint64_t randomCalls_{0};
};

}  // namespace giga::test
