/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// A host test backend for machines without OpenSSL 3 (macOS): the same
// giga::test::OpenSslBackend interface, with SHA-256, HMAC, HKDF and
// AES-256-GCM from the SDK's portable mg_link_setup builtin crypto, and a
// stand-in for X25519 whose "public key" is the private key and whose DH is
// XOR (symmetric, so the client and the test responder agree). It is enough
// for the LinkCore session tests (test_link, test_ws); it is NOT X25519, so
// test_vectors.cpp (RFC 7748 / cacophony vectors) is not built with it. The
// OpenSSL build (CMakeLists.txt) remains the reference.
#include "openssl_backend.h"

#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" {
#include <mgls_crypto.h>
}

namespace giga::test {
namespace {
bool Valid(nc::ConstByteSpan s) { return s.data() != nullptr || s.empty(); }
bool Exact(nc::ConstByteSpan s, size_t n) { return s.data() != nullptr && s.size() == n; }
bool Exact(nc::ByteSpan s, size_t n) { return s.data() != nullptr && s.size() == n; }
bool Hmac(const uint8_t* key, size_t keyLen, const uint8_t* a, size_t aLen, const uint8_t* b, size_t bLen,
          uint8_t out[32]) {
  static const uint8_t kEmpty[1] = {0};
  const uint8_t* parts[2] = {aLen ? a : kEmpty, bLen ? b : kEmpty};
  const size_t lens[2] = {aLen, bLen};
  return mglsc_hmac_sha256(keyLen ? key : kEmpty, keyLen, parts, lens, 2, out) == 0;
}
}  // namespace

nc::Status OpenSslBackend::Random(nc::ByteSpan out) noexcept {
  ++randomCalls_;
  if (randomBudget_ == 0) return nc::Status::Unavailable();
  if (randomBudget_ > 0) --randomBudget_;
  if (out.data() == nullptr && !out.empty()) return nc::Status::InvalidArgument();
  if (!out.empty()) {
#if defined(__linux__)
    // glibc before 2.36 has no arc4random_buf. Keep the host-only backend
    // portable without weakening its entropy source or touching the device.
    FILE *rng = std::fopen("/dev/urandom", "rb");
    if (!rng) return nc::Status::Unavailable();
    const size_t got = std::fread(out.data(), 1, out.size(), rng);
    const int closed = std::fclose(rng);
    if (got != out.size() || closed != 0) {
      std::memset(out.data(), 0, out.size());
      return nc::Status::Unavailable();
    }
#else
    arc4random_buf(out.data(), out.size());
#endif
  }
  return nc::OkStatus();
}
nc::Status OpenSslBackend::X25519GenerateKeypair(nc::ByteSpan priv, nc::ByteSpan pub) noexcept {
  if (!Exact(priv, 32) || !Exact(pub, 32)) return nc::Status::InvalidArgument();
  nc::Status s = Random(priv);
  if (!s.ok()) return s;
  return X25519PublicFromPrivate(nc::ConstByteSpan(priv.data(), 32), pub);
}
nc::Status OpenSslBackend::X25519PublicFromPrivate(nc::ConstByteSpan priv, nc::ByteSpan pub) noexcept {
  if (!Exact(priv, 32) || !Exact(pub, 32)) return nc::Status::InvalidArgument();
  std::memcpy(pub.data(), priv.data(), 32);
  return nc::OkStatus();
}
nc::Status OpenSslBackend::X25519Dh(nc::ConstByteSpan priv, nc::ConstByteSpan peer, nc::ByteSpan shared) noexcept {
  if (!Exact(priv, 32) || !Exact(peer, 32) || !Exact(shared, 32)) return nc::Status::InvalidArgument();
  uint8_t any = 0;
  for (int i = 0; i < 32; ++i) any |= (shared[i] = priv[i] ^ peer[i]);
  return any ? nc::OkStatus() : nc::Status::InvalidArgument();
}
nc::Status OpenSslBackend::Sha256(nc::ConstByteSpan data, nc::ByteSpan digest) noexcept {
  return Sha256Concat(data, nc::ConstByteSpan(), digest);
}
nc::Status OpenSslBackend::Sha256Concat(nc::ConstByteSpan a, nc::ConstByteSpan b, nc::ByteSpan digest) noexcept {
  if (!Valid(a) || !Valid(b) || !Exact(digest, 32)) return nc::Status::InvalidArgument();
  mglsc_sha256_ctx_t ctx;
  bool ok = mglsc_sha256_init(&ctx) == 0 && (a.empty() || mglsc_sha256_update(&ctx, a.data(), a.size()) == 0) &&
            (b.empty() || mglsc_sha256_update(&ctx, b.data(), b.size()) == 0);
  ok = mglsc_sha256_final(&ctx, digest.data()) == 0 && ok;
  return ok ? nc::OkStatus() : nc::Status::Internal();
}
nc::Status OpenSslBackend::HkdfSha256(nc::ConstByteSpan salt, nc::ConstByteSpan ikm, nc::ConstByteSpan info,
                                      nc::Span<nc::ByteSpan> outputs) noexcept {
  if (!Valid(salt) || !Valid(ikm) || !Valid(info) || outputs.empty() || outputs.size() > kMaxHkdfSha256Outputs) {
    return nc::Status::InvalidArgument();
  }
  for (size_t i = 0; i < outputs.size(); ++i) if (!Exact(outputs[i], 32)) return nc::Status::InvalidArgument();
  uint8_t prk[32], t[32];
  if (!Hmac(salt.data(), salt.size(), ikm.data(), ikm.size(), nullptr, 0, prk)) return nc::Status::Internal();
  std::vector<uint8_t> in;
  for (size_t i = 0; i < outputs.size(); ++i) {
    in.clear();
    if (i) in.insert(in.end(), t, t + 32);
    in.insert(in.end(), info.data(), info.data() + info.size());
    in.push_back(static_cast<uint8_t>(i + 1));
    if (!Hmac(prk, 32, in.data(), in.size(), nullptr, 0, t)) return nc::Status::Internal();
    std::memcpy(outputs[i].data(), t, 32);
  }
  std::memset(prk, 0, sizeof prk);
  std::memset(t, 0, sizeof t);
  return nc::OkStatus();
}
nc::Status OpenSslBackend::Aes256GcmSeal(nc::ConstByteSpan key, nc::ConstByteSpan nonce, nc::ConstByteSpan aad,
                                         nc::ConstByteSpan pt, nc::ByteSpan out) noexcept {
  if (!Exact(key, 32) || !Exact(nonce, 12) || !Valid(aad) || !Valid(pt) || out.size() != pt.size() + 16 ||
      out.data() == nullptr) {
    return nc::Status::InvalidArgument();
  }
  if (!pt.empty()) std::memmove(out.data(), pt.data(), pt.size());
  return mglsc_gcm_seal(key.data(), nonce.data(), aad.data(), aad.size(), out.data(), pt.size()) == 0
             ? nc::OkStatus() : nc::Status::Internal();
}
nc::Status OpenSslBackend::Aes256GcmOpen(nc::ConstByteSpan key, nc::ConstByteSpan nonce, nc::ConstByteSpan aad,
                                         nc::ConstByteSpan ct, nc::ByteSpan out) noexcept {
  if (!Exact(key, 32) || !Exact(nonce, 12) || !Valid(aad) || ct.size() < 16 || ct.data() == nullptr ||
      out.size() != ct.size() - 16 || (out.data() == nullptr && !out.empty())) {
    return nc::Status::InvalidArgument();
  }
  std::vector<uint8_t> buf(ct.data(), ct.data() + ct.size());
  if (mglsc_gcm_open(key.data(), nonce.data(), aad.data(), aad.size(), buf.data(), out.size()) != 0) {
    std::memset(buf.data(), 0, buf.size());
    return nc::Status::Unauthenticated();
  }
  if (!out.empty()) std::memcpy(out.data(), buf.data(), out.size());
  std::memset(buf.data(), 0, buf.size());
  return nc::OkStatus();
}
}  // namespace giga::test
