/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Public known-answer tests only. Never loads credentials or contacts a server.
#include <Arduino.h>
#include <GigaCrypto.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>
#include <array>
#include <string.h>
namespace nc = musegadgets::noise::core;
static mg_giga::GigaCrypto crypto;
static unsigned checks=0,failures=0;
static void check(bool ok) {++checks;if(!ok)++failures;}
static void hex(const char *s,uint8_t *out,size_t n) {
  for(size_t i=0;i<n;i++) {
    unsigned a=s[2*i]<='9'?s[2*i]-'0':s[2*i]-'a'+10;
    unsigned b=s[2*i+1]<='9'?s[2*i+1]-'0':s[2*i+1]-'a'+10;
    out[i]=(a<<4)|b;
  }
}
static bool equals(const uint8_t *out,const char *s,size_t n) {
  uint8_t expected[96];if(n>sizeof(expected))return false;hex(s,expected,n);return !memcmp(out,expected,n);
}
static void run() {
  checks=failures=0;
  std::array<uint8_t,32> a,b,ap,bp,z,z2,zero{};
  hex("77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a",a.data(),32);
  hex("5dab087e624a8a4b79e17f8b83800ee66f3bb1292618b6fd1c2f8b27ff88e0eb",b.data(),32);
  check(crypto.X25519PublicFromPrivate(nc::ConstByteSpan(a),nc::ByteSpan(ap)).ok());
  check(equals(ap.data(),"8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a",32));
  check(crypto.X25519PublicFromPrivate(nc::ConstByteSpan(b),nc::ByteSpan(bp)).ok());
  check(equals(bp.data(),"de9edb7d7b7dc1b4d35b61c2ece435373f8343c85b78674dadfc7e146f882b4f",32));
  check(crypto.X25519Dh(nc::ConstByteSpan(a),nc::ConstByteSpan(bp),nc::ByteSpan(z)).ok());
  check(crypto.X25519Dh(nc::ConstByteSpan(b),nc::ConstByteSpan(ap),nc::ByteSpan(z2)).ok());
  check(z==z2 && equals(z.data(),"4a5d9d5ba4ce2de1728e3bf480350f25e07e21c947d19e3376f09b3c1e161742",32));
  check(!crypto.X25519Dh(nc::ConstByteSpan(a),nc::ConstByteSpan(zero),nc::ByteSpan(z)).ok() && z==zero);
  std::array<uint8_t,22> ikm;ikm.fill(0x0b);
  std::array<uint8_t,13> salt;for(size_t i=0;i<salt.size();i++)salt[i]=i;
  std::array<uint8_t,10> info;for(size_t i=0;i<info.size();i++)info[i]=0xf0+i;
  std::array<nc::ByteSpan,2> outs{{nc::ByteSpan(z),nc::ByteSpan(z2)}};
  check(crypto.HkdfSha256(nc::ConstByteSpan(salt),nc::ConstByteSpan(ikm),nc::ConstByteSpan(info),nc::Span<nc::ByteSpan>(outs)).ok());
  check(equals(z.data(),"3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf",32));
  check(equals(z2.data(),"34007208d5b887185865",10));
  std::array<uint8_t,12> nonce{};std::array<uint8_t,16> plain{},decoded{};
  std::array<uint8_t,32> cipher{};
  check(crypto.Aes256GcmSeal(nc::ConstByteSpan(zero),nc::ConstByteSpan(nonce),nc::ConstByteSpan(),nc::ConstByteSpan(plain),nc::ByteSpan(cipher)).ok());
  check(equals(cipher.data(),"cea7403d4d606b6e074ec5d3baf39d18d0d1c8a799996bf0265b98b5d48ab919",32));
  check(crypto.Aes256GcmOpen(nc::ConstByteSpan(zero),nc::ConstByteSpan(nonce),nc::ConstByteSpan(),nc::ConstByteSpan(cipher),nc::ByteSpan(decoded)).ok() && decoded==plain);
  cipher[31]^=1;decoded.fill(0xa5);
  check(!crypto.Aes256GcmOpen(nc::ConstByteSpan(zero),nc::ConstByteSpan(nonce),nc::ConstByteSpan(),nc::ConstByteSpan(cipher),nc::ByteSpan(decoded)).ok() && decoded==plain);
  // The entropy + CTR-DRBG path TLSSocket uses must coexist with SDK randomness,
  // including repeated opens/reconnects after pairing/Noise key generation.
  for(unsigned round=0;round<16;round++) {
    check(crypto.Random(nc::ByteSpan(z)).ok());
    mbedtls_entropy_context entropy;mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_init(&entropy);mbedtls_ctr_drbg_init(&drbg);
    const uint8_t personal[]={ 'G','I','G','A','-','t','e','s','t' };
    int rc=mbedtls_ctr_drbg_seed(&drbg,mbedtls_entropy_func,&entropy,personal,sizeof(personal));
    check(rc==0);
    if(!rc)check(mbedtls_ctr_drbg_random(&drbg,z2.data(),z2.size())==0 && z!=z2);
    mbedtls_ctr_drbg_free(&drbg);mbedtls_entropy_free(&entropy);
  }
  Serial.print("MG_GIGA CRYPTO checks=");Serial.print(checks);
  Serial.print(" failures=");Serial.print(failures);
  Serial.print(" rfc7748=1 rfc5869=1 gcm_vector=1 tls_entropy_reopens=16 passed=");Serial.println(failures?0:1);
}
void setup() {Serial.begin(115200);}
void loop() {if(Serial.available()) {while(Serial.available())Serial.read();run();}delay(1);}
