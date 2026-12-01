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

#include "openssl_backend.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>

#include <cstring>

namespace giga::test {
namespace {

bool Valid(nc::ConstByteSpan s) { return s.data() != nullptr || s.empty(); }
bool Exact(nc::ConstByteSpan s, size_t n) { return s.data() != nullptr && s.size() == n; }
bool Exact(nc::ByteSpan s, size_t n) { return s.data() != nullptr && s.size() == n; }

bool HmacSha256(const uint8_t* key, size_t keyLen, const uint8_t* a, size_t aLen,
                const uint8_t* b, size_t bLen, uint8_t out[32]) {
  EVP_MAC* mac = EVP_MAC_fetch(nullptr, "HMAC", nullptr);
  if (mac == nullptr) {
    return false;
  }
  EVP_MAC_CTX* ctx = EVP_MAC_CTX_new(mac);
  char digest[] = "SHA256";
  OSSL_PARAM params[] = {
      OSSL_PARAM_construct_utf8_string("digest", digest, 0),
      OSSL_PARAM_construct_end()};
  static const uint8_t kEmpty[1] = {0};
  bool ok = ctx != nullptr &&
      EVP_MAC_init(ctx, keyLen ? key : kEmpty, keyLen, params) == 1 &&
      (aLen == 0 || EVP_MAC_update(ctx, a, aLen) == 1) &&
      (bLen == 0 || EVP_MAC_update(ctx, b, bLen) == 1);
  size_t n = 0;
  ok = ok && EVP_MAC_final(ctx, out, &n, 32) == 1 && n == 32;
  EVP_MAC_CTX_free(ctx);
  EVP_MAC_free(mac);
  return ok;
}

}  // namespace

nc::Status OpenSslBackend::Random(nc::ByteSpan out) noexcept {
  ++randomCalls_;
  if (randomBudget_ == 0) {
    return nc::Status::Unavailable();
  }
  if (randomBudget_ > 0) {
    --randomBudget_;
  }
  if (out.data() == nullptr && !out.empty()) {
    return nc::Status::InvalidArgument();
  }
  if (out.empty()) {
    return nc::OkStatus();
  }
  return RAND_bytes(out.data(), static_cast<int>(out.size())) == 1
      ? nc::OkStatus()
      : nc::Status::Unavailable();
}

nc::Status OpenSslBackend::X25519GenerateKeypair(nc::ByteSpan priv,
                                                 nc::ByteSpan pub) noexcept {
  if (!Exact(priv, 32) || !Exact(pub, 32)) {
    return nc::Status::InvalidArgument();
  }
  nc::Status s = Random(priv);
  if (!s.ok()) {
    return s;
  }
  return X25519PublicFromPrivate(nc::ConstByteSpan(priv.data(), 32), pub);
}

nc::Status OpenSslBackend::X25519PublicFromPrivate(nc::ConstByteSpan priv,
                                                   nc::ByteSpan pub) noexcept {
  if (!Exact(priv, 32) || !Exact(pub, 32)) {
    return nc::Status::InvalidArgument();
  }
  EVP_PKEY* k = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr,
                                            priv.data(), 32);
  size_t n = 32;
  const bool ok = k != nullptr &&
      EVP_PKEY_get_raw_public_key(k, pub.data(), &n) == 1 && n == 32;
  EVP_PKEY_free(k);
  return ok ? nc::OkStatus() : nc::Status::Internal();
}

nc::Status OpenSslBackend::X25519Dh(nc::ConstByteSpan priv,
                                    nc::ConstByteSpan peer,
                                    nc::ByteSpan shared) noexcept {
  if (!Exact(priv, 32) || !Exact(peer, 32) || !Exact(shared, 32)) {
    return nc::Status::InvalidArgument();
  }
  EVP_PKEY* k = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr,
                                            priv.data(), 32);
  EVP_PKEY* p = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr,
                                           peer.data(), 32);
  EVP_PKEY_CTX* ctx = k ? EVP_PKEY_CTX_new(k, nullptr) : nullptr;
  size_t n = 32;
  // OpenSSL refuses an all-zero result (a low-order peer key), as it should.
  const bool ok = ctx != nullptr && p != nullptr &&
      EVP_PKEY_derive_init(ctx) == 1 && EVP_PKEY_derive_set_peer(ctx, p) == 1 &&
      EVP_PKEY_derive(ctx, shared.data(), &n) == 1 && n == 32;
  EVP_PKEY_CTX_free(ctx);
  EVP_PKEY_free(p);
  EVP_PKEY_free(k);
  return ok ? nc::OkStatus() : nc::Status::InvalidArgument();
}

nc::Status OpenSslBackend::Sha256(nc::ConstByteSpan data,
                                  nc::ByteSpan digest) noexcept {
  return Sha256Concat(data, nc::ConstByteSpan(), digest);
}

nc::Status OpenSslBackend::Sha256Concat(nc::ConstByteSpan a,
                                        nc::ConstByteSpan b,
                                        nc::ByteSpan digest) noexcept {
  if (!Valid(a) || !Valid(b) || !Exact(digest, 32)) {
    return nc::Status::InvalidArgument();
  }
  EVP_MD_CTX* ctx = EVP_MD_CTX_new();
  unsigned n = 0;
  const bool ok = ctx != nullptr &&
      EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) == 1 &&
      (a.empty() || EVP_DigestUpdate(ctx, a.data(), a.size()) == 1) &&
      (b.empty() || EVP_DigestUpdate(ctx, b.data(), b.size()) == 1) &&
      EVP_DigestFinal_ex(ctx, digest.data(), &n) == 1 && n == 32;
  EVP_MD_CTX_free(ctx);
  return ok ? nc::OkStatus() : nc::Status::Internal();
}

// RFC 5869 extract-and-expand with 32-byte outputs, as the PSA backend does
// (an empty salt is HashLen zeros).
nc::Status OpenSslBackend::HkdfSha256(nc::ConstByteSpan salt,
                                      nc::ConstByteSpan ikm,
                                      nc::ConstByteSpan info,
                                      nc::Span<nc::ByteSpan> outputs) noexcept {
  if (!Valid(salt) || !Valid(ikm) || !Valid(info) || outputs.data() == nullptr ||
      outputs.empty() || outputs.size() > kMaxHkdfSha256Outputs) {
    return nc::Status::InvalidArgument();
  }
  for (size_t i = 0; i < outputs.size(); ++i) {
    if (!Exact(outputs[i], 32)) {
      return nc::Status::InvalidArgument();
    }
  }
  static const uint8_t kZero[32] = {};
  uint8_t prk[32];
  if (!HmacSha256(salt.empty() ? kZero : salt.data(), salt.empty() ? 32 : salt.size(),
                  ikm.data(), ikm.size(), nullptr, 0, prk)) {
    return nc::Status::Internal();
  }
  uint8_t t[32];
  size_t tLen = 0;
  bool ok = true;
  for (size_t i = 0; ok && i < outputs.size(); ++i) {
    uint8_t block[32 + 1024 + 1];
    if (info.size() > 1024) {
      ok = false;
      break;
    }
    size_t n = 0;
    std::memcpy(block, t, tLen);
    n += tLen;
    if (!info.empty()) {
      std::memcpy(block + n, info.data(), info.size());
      n += info.size();
    }
    block[n++] = static_cast<uint8_t>(i + 1);
    ok = HmacSha256(prk, 32, block, n, nullptr, 0, t);
    tLen = 32;
    if (ok) {
      std::memcpy(outputs[i].data(), t, 32);
    }
  }
  OPENSSL_cleanse(prk, sizeof(prk));
  OPENSSL_cleanse(t, sizeof(t));
  return ok ? nc::OkStatus() : nc::Status::Internal();
}

nc::Status OpenSslBackend::Aes256GcmSeal(nc::ConstByteSpan key,
                                         nc::ConstByteSpan nonce,
                                         nc::ConstByteSpan aad,
                                         nc::ConstByteSpan pt,
                                         nc::ByteSpan out) noexcept {
  if (!Exact(key, 32) || !Exact(nonce, 12) || !Valid(aad) || !Valid(pt) ||
      out.data() == nullptr || out.size() != pt.size() + 16) {
    return nc::Status::InvalidArgument();
  }
  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  int n = 0;
  int fin = 0;
  bool ok = ctx != nullptr &&
      EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, key.data(), nonce.data()) == 1 &&
      (aad.empty() || EVP_EncryptUpdate(ctx, nullptr, &n, aad.data(), static_cast<int>(aad.size())) == 1);
  n = 0;
  ok = ok &&
      (pt.empty() || EVP_EncryptUpdate(ctx, out.data(), &n, pt.data(), static_cast<int>(pt.size())) == 1) &&
      EVP_EncryptFinal_ex(ctx, out.data() + n, &fin) == 1 &&
      static_cast<size_t>(n + fin) == pt.size() &&
      EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, 16, out.data() + pt.size()) == 1;
  EVP_CIPHER_CTX_free(ctx);
  return ok ? nc::OkStatus() : nc::Status::Internal();
}

nc::Status OpenSslBackend::Aes256GcmOpen(nc::ConstByteSpan key,
                                         nc::ConstByteSpan nonce,
                                         nc::ConstByteSpan aad,
                                         nc::ConstByteSpan ct,
                                         nc::ByteSpan out) noexcept {
  if (!Exact(key, 32) || !Exact(nonce, 12) || !Valid(aad) || !Valid(ct) ||
      ct.size() < 16) {
    return nc::Status::InvalidArgument();
  }
  const size_t len = ct.size() - 16;
  if (out.size() < len || (out.data() == nullptr && len != 0)) {
    return nc::Status::ResourceExhausted();
  }
  uint8_t tag[16];
  std::memcpy(tag, ct.data() + len, 16);
  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  int n = 0;
  int fin = 0;
  bool ok = ctx != nullptr &&
      EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, key.data(), nonce.data()) == 1 &&
      (aad.empty() || EVP_DecryptUpdate(ctx, nullptr, &n, aad.data(), static_cast<int>(aad.size())) == 1);
  n = 0;
  ok = ok &&
      (len == 0 || EVP_DecryptUpdate(ctx, out.data(), &n, ct.data(), static_cast<int>(len)) == 1) &&
      EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, 16, tag) == 1;
  const bool authentic = ok && EVP_DecryptFinal_ex(ctx, out.data() + n, &fin) == 1;
  EVP_CIPHER_CTX_free(ctx);
  if (!ok) {
    return nc::Status::Internal();
  }
  if (!authentic) {
    if (out.data() != nullptr && len != 0) {
      OPENSSL_cleanse(out.data(), len);
    }
    return nc::Status::Unauthenticated();
  }
  return nc::OkStatus();
}

}  // namespace giga::test
