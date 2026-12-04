/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <xplat/noise/core/CryptoBackend.h>
namespace mg_giga {
using namespace musegadgets::noise::core;
class GigaCrypto final : public CryptoBackend {
public:
    Status Random(ByteSpan) noexcept override;
    Status X25519GenerateKeypair(ByteSpan,ByteSpan) noexcept override;
    Status X25519PublicFromPrivate(ConstByteSpan,ByteSpan) noexcept override;
    Status X25519Dh(ConstByteSpan,ConstByteSpan,ByteSpan) noexcept override;
    Status Sha256(ConstByteSpan,ByteSpan) noexcept override;
    Status Sha256Concat(ConstByteSpan,ConstByteSpan,ByteSpan) noexcept override;
    Status HkdfSha256(ConstByteSpan,ConstByteSpan,ConstByteSpan,Span<ByteSpan>) noexcept override;
    Status Aes256GcmSeal(ConstByteSpan,ConstByteSpan,ConstByteSpan,ConstByteSpan,ByteSpan) noexcept override;
    Status Aes256GcmOpen(ConstByteSpan,ConstByteSpan,ConstByteSpan,ConstByteSpan,ByteSpan) noexcept override;
};
}
int giga_secure_random(void *,uint8_t *,size_t);
