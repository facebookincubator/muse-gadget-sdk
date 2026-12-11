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

// The test backend and the test responder's symmetric state against public
// vectors, before any Link test relies on them:
//   - cacophony vectors/cacophony.txt, Noise_XX_25519_AESGCM_SHA256 (the same
//     vector esp32/tests/noise_xx_vector_harness.cpp runs on the PSA backend):
//     all three handshake messages both ways, the handshake hash, the split
//     and three transport messages;
//   - RFC 7748 6.1 (X25519 key pairs and shared secret);
//   - RFC 5869 A.1 (HKDF-SHA256, first 42 bytes).
// Then noise_core's own initiator (ClientSession) against the test responder.

#include <cstring>

#include "test_registry.h"
#include "test_support.h"

namespace giga::test {
namespace {

Key ToKey(const Bytes& b) {
  Key k{};
  std::memcpy(k.data(), b.data(), k.size());
  return k;
}

Bytes Cat(Bytes a, const Bytes& b) {
  a.insert(a.end(), b.begin(), b.end());
  return a;
}

}  // namespace

TEST(vector_cacophony_xx) {
  OpenSslBackend b;
  const Bytes prologue = Hex("4a6f686e2047616c74");
  const Key is = ToKey(Hex("e61ef9919cde45dd5f82166404bd08e38bceb5dfdfded0a34c8df7ed542214d1"));
  const Key ie = ToKey(Hex("893e28b9dc6ca8d611ab664754b8ceb7bac5117349a4439a6b0569da977c464a"));
  const Key rs = ToKey(Hex("4a3acbfdb163dec651dfa3194dece676d437029c62a408b4c5ea9114246e4893"));
  const Key re = ToKey(Hex("bbdb4cdbd309f1a1f2e1456967fe288cadd6f712d65dc7b7793d5e63da6b375b"));
  const Bytes hash = Hex("1b7aefb1125762aa21a252890d00af54519638b76437444538f9a52f21e2e0dc");
  const char* p0 = "4c756477696720766f6e204d69736573";
  const char* c0 = "ca35def5ae56cec33dc2036731ab14896bc4c75dbb07a61f879f8e3afa4c79444c756477696720766f6e204d69736573";
  const char* p1 = "4d757272617920526f746862617264";
  const char* c1 =
      "95ebc60d2b1fa672c1f46a8aa265ef51bfe38e7ccb39ec5be34069f144808843757117acceb05bd7a45733bc22015c97a9d0cbaf41b80"
      "446d5988ff5127235d76b79eade70f473d6a4ef521fdcbeda5340d01e028ba793fc059f2724a83af05f12dda0448a7621a926b379a92477fd";
  const char* p2 = "462e20412e20486179656b";
  const char* c2 =
      "c90f1cf77eba4e50edb038991565e36c9758943a989229b6051244dc4fbecb6946744b401af2ee1a5881b65fbb87fd07cb6a328ececc9ce6"
      "ce84c399dc332d4fd521fa4bb7f467ce909395";

  bool ok = true;
  const Key iePub = Pub(b, ie, ok), isPub = Pub(b, is, ok), rePub = Pub(b, re, ok), rsPub = Pub(b, rs, ok);
  Symmetric I(b), R(b);
  I.MixHash(prologue);
  R.MixHash(prologue);

  Bytes m0(iePub.begin(), iePub.end());
  I.MixHash(m0);
  m0 = Cat(m0, I.EncryptAndHash(Hex(p0)));
  CHECK(m0 == Hex(c0));
  R.MixHash(Bytes(m0.begin(), m0.begin() + 32));
  CHECK(R.DecryptAndHash(Bytes(m0.begin() + 32, m0.end())) == Hex(p0));

  Bytes m1(rePub.begin(), rePub.end());
  R.MixHash(m1);
  R.MixKey(Dh(b, re, iePub, ok));
  m1 = Cat(m1, R.EncryptAndHash(Bytes(rsPub.begin(), rsPub.end())));
  R.MixKey(Dh(b, rs, iePub, ok));
  m1 = Cat(m1, R.EncryptAndHash(Hex(p1)));
  CHECK(m1 == Hex(c1));
  const Key reSeen = ToKey(Bytes(m1.begin(), m1.begin() + 32));
  I.MixHash(Bytes(m1.begin(), m1.begin() + 32));
  I.MixKey(Dh(b, ie, reSeen, ok));
  const Key rsSeen = ToKey(I.DecryptAndHash(Bytes(m1.begin() + 32, m1.begin() + 80)));
  I.MixKey(Dh(b, ie, rsSeen, ok));
  CHECK(I.DecryptAndHash(Bytes(m1.begin() + 80, m1.end())) == Hex(p1));

  Bytes m2 = I.EncryptAndHash(Bytes(isPub.begin(), isPub.end()));
  I.MixKey(Dh(b, is, reSeen, ok));
  m2 = Cat(m2, I.EncryptAndHash(Hex(p2)));
  CHECK(m2 == Hex(c2));
  const Key isSeen = ToKey(R.DecryptAndHash(Bytes(m2.begin(), m2.begin() + 48)));
  R.MixKey(Dh(b, re, isSeen, ok));
  CHECK(R.DecryptAndHash(Bytes(m2.begin() + 48, m2.end())) == Hex(p2));

  CHECK(ok && I.ok && R.ok);
  CHECK(Bytes(I.h.begin(), I.h.end()) == hash);
  CHECK(R.h == I.h);

  Key k1{}, k2{}, d1{}, d2{};
  I.Split(k1, k2);
  R.Split(d1, d2);
  CHECK(k1 == d1 && k2 == d2);
  struct Msg {
    const char* pt;
    const char* ct;
  };
  static const Msg kTransport[] = {
      {"4361726c204d656e676572", "bc3fa77f6aca3e8466d7dc6bea10013e88a6a29add5132b461806c"},
      {"4a65616e2d426170746973746520536179", "250b01074cdfe0df2ecf8ccbf1737b15a2ddb5b52fd9a396604e9c793cee3b3bb9"},
      {"457567656e2042f6686d20766f6e2042617765726b",
       "449d4d433b3cdc3d02bf6fc881774b9df54366ebcffb9689bb13f14709822cd7ef42bcdb4d"},
  };
  uint64_t n1 = 0, n2 = 0;
  for (int i = 0; i < 3; i++) {
    const bool fromResponder = i % 2 == 0;
    const Bytes pt = Hex(kTransport[i].pt);
    Bytes ct(pt.size() + 16, 0);
    const Key& key = fromResponder ? k2 : k1;
    CHECK(b.Aes256GcmSeal(nc::ConstByteSpan(key), nc::ConstByteSpan(Symmetric::Nonce(fromResponder ? n2++ : n1++)),
                          nc::ConstByteSpan(), nc::ConstByteSpan(pt.data(), pt.size()),
                          nc::ByteSpan(ct.data(), ct.size())).ok());
    CHECK(ct == Hex(kTransport[i].ct));
  }
}

TEST(vector_rfc7748_x25519) {
  OpenSslBackend b;
  const Key a = ToKey(Hex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a"));
  const Key bb = ToKey(Hex("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb"));
  bool ok = true;
  const Key aPub = Pub(b, a, ok), bPub = Pub(b, bb, ok);
  CHECK(Bytes(aPub.begin(), aPub.end()) == Hex("8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a"));
  CHECK(Bytes(bPub.begin(), bPub.end()) == Hex("de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f"));
  const Key s1 = Dh(b, a, bPub, ok), s2 = Dh(b, bb, aPub, ok);
  CHECK(ok);
  CHECK(s1 == s2);
  CHECK(Bytes(s1.begin(), s1.end()) == Hex("4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742"));
  // A low-order (all-zero) peer key is refused, not turned into a zero secret.
  const Key zero{};
  bool zok = true;
  (void)Dh(b, a, zero, zok);
  CHECK(!zok);
}

TEST(vector_rfc5869_hkdf) {
  OpenSslBackend b;
  const Bytes ikm(22, 0x0b);
  const Bytes salt = Hex("000102030405060708090a0b0c");
  const Bytes info = Hex("f0f1f2f3f4f5f6f7f8f9");
  Key t1{}, t2{};
  std::array<nc::ByteSpan, 2> outs = {{nc::ByteSpan(t1), nc::ByteSpan(t2)}};
  CHECK(b.HkdfSha256(nc::ConstByteSpan(salt.data(), salt.size()), nc::ConstByteSpan(ikm.data(), ikm.size()),
                     nc::ConstByteSpan(info.data(), info.size()), nc::Span<nc::ByteSpan>(outs)).ok());
  const Bytes okm = Hex("3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865");
  CHECK(Bytes(t1.begin(), t1.end()) == Bytes(okm.begin(), okm.begin() + 32));
  CHECK(Bytes(t2.begin(), t2.begin() + 10) == Bytes(okm.begin() + 32, okm.end()));
}

// noise_core's own ClientSession (unmodified) against the test responder,
// with no Link core in between: proves the responder speaks the same XX.
TEST(vector_clientsession_vs_responder) {
  OpenSslBackend b;
  FakeStream io;
  TestServer server(io);
  nc::ClientSession session(b);
  uint8_t buf[512];
  nc::StatusWithSize m1 = session.WriteHandshakeMessage1(nc::ByteSpan(buf, sizeof(buf)));
  REQUIRE(m1.ok());
  // Wrap as a masked client frame for the server's parser.
  auto clientFrame = [&](const uint8_t* p, size_t n) {
    Bytes f = {0x82, static_cast<uint8_t>(0x80 | n), 9, 8, 7, 6};
    for (size_t i = 0; i < n; ++i) f.push_back(static_cast<uint8_t>(p[i] ^ f[2 + (i & 3)]));
    io.to_server.insert(io.to_server.end(), f.begin(), f.end());
  };
  clientFrame(buf, m1.size());
  server.Process();
  REQUIRE(io.to_client.size() > 2);
  const size_t len = io.to_client[1] & 0x7F;
  REQUIRE(len >= 96 && len <= 125);
  uint8_t extra[64];
  size_t extraLen = 0;
  CHECK(session.ReadHandshakeMessage2(nc::ConstByteSpan(io.to_client.data() + 2, len),
                                      nc::ByteSpan(extra, sizeof(extra)), extraLen).ok());
  nc::StatusWithSize m3 = session.WriteHandshakeMessage3(nc::ConstByteSpan(), nc::ByteSpan(buf, sizeof(buf)));
  REQUIRE(m3.ok());
  clientFrame(buf, m3.size());
  server.Process();
  CHECK(server.established());
  CHECK(server.msg3_payload_len == 0);
  CHECK(server.decode_failures == 0);
}

}  // namespace giga::test
