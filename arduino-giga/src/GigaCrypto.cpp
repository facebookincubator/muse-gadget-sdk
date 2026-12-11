/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaCrypto.h"
#include <mbed.h>
#include <mbedtls/entropy_poll.h>
#include <mbedtls/ecp.h>
#include <mbedtls/ecdh.h>
#include <mbedtls/sha256.h>
#include <mbedtls/md.h>
#include <mbedtls/hkdf.h>
#include <mbedtls/gcm.h>
#include <string.h>
#ifndef MBEDTLS_ECP_DP_CURVE25519_ENABLED
#error "The GIGA Noise backend requires the installed core's Curve25519 support"
#endif
#ifndef MBEDTLS_ENTROPY_HARDWARE_ALT
#error "The GIGA crypto backend requires the serialized Mbed hardware entropy source"
#endif
static void wipe(void *p,size_t n) {volatile uint8_t *b=static_cast<volatile uint8_t *>(p);while(n--)*b++=0;}
int giga_secure_random(void *,uint8_t *out,size_t bytes) {
    if(bytes && !out)return -1;
    // Mbed's hardware poll shares its own mutex with TLS, and opens/frees the
    // STM32 TRNG per call. Never hold a separate TRNG instance across TLS use.
    size_t done=0;int rc=0;
    while(done<bytes) {
        size_t n=0;
        rc=mbedtls_hardware_poll(nullptr,out+done,bytes-done,&n);
        if(rc || !n || n>bytes-done) {rc=-1;break;}
        done+=n;
    }
    if(rc && out)wipe(out,bytes);
    return rc;
}
namespace mg_giga {
static Status result(int rc) {return rc==0?OkStatus():Status::Internal();}
Status GigaCrypto::Random(ByteSpan out) noexcept {return result(giga_secure_random(nullptr,out.data(),out.size()));}
Status GigaCrypto::X25519GenerateKeypair(ByteSpan priv,ByteSpan pub) noexcept {
    if(priv.size()!=32 || pub.size()!=32)return Status::InvalidArgument();
    Status status=Random(priv);if(!status.ok())return status;
    priv[0]&=248;priv[31]=(priv[31]&127)|64;
    status=X25519PublicFromPrivate(priv,pub);if(!status.ok())wipe(priv.data(),priv.size());return status;
}
Status GigaCrypto::X25519PublicFromPrivate(ConstByteSpan priv,ByteSpan pub) noexcept {
    if(priv.size()!=32 || pub.size()!=32)return Status::InvalidArgument();
    uint8_t key[32];memcpy(key,priv.data(),32);key[0]&=248;key[31]=(key[31]&127)|64;
    mbedtls_ecp_group group;mbedtls_ecp_point point;mbedtls_mpi d;
    mbedtls_ecp_group_init(&group);mbedtls_ecp_point_init(&point);mbedtls_mpi_init(&d);
    int rc=mbedtls_ecp_group_load(&group,MBEDTLS_ECP_DP_CURVE25519);
    if(!rc)rc=mbedtls_mpi_read_binary_le(&d,key,32);
    if(!rc)rc=mbedtls_ecp_mul(&group,&point,&d,&group.G,giga_secure_random,nullptr);
    if(!rc)rc=mbedtls_mpi_write_binary_le(&point.X,pub.data(),32);
    mbedtls_mpi_free(&d);mbedtls_ecp_point_free(&point);mbedtls_ecp_group_free(&group);wipe(key,32);
    if(rc)wipe(pub.data(),32);
    return result(rc);
}
Status GigaCrypto::X25519Dh(ConstByteSpan priv,ConstByteSpan peer,ByteSpan shared) noexcept {
    if(priv.size()!=32 || peer.size()!=32 || shared.size()!=32)return Status::InvalidArgument();
    uint8_t key[32],publicKey[32];memcpy(key,priv.data(),32);memcpy(publicKey,peer.data(),32);
    key[0]&=248;key[31]=(key[31]&127)|64;publicKey[31]&=127;
    mbedtls_ecp_group group;mbedtls_ecp_point point;mbedtls_mpi d,z;
    mbedtls_ecp_group_init(&group);mbedtls_ecp_point_init(&point);mbedtls_mpi_init(&d);mbedtls_mpi_init(&z);
    int rc=mbedtls_ecp_group_load(&group,MBEDTLS_ECP_DP_CURVE25519);
    if(!rc)rc=mbedtls_mpi_read_binary_le(&d,key,32);
    if(!rc)rc=mbedtls_mpi_read_binary_le(&point.X,publicKey,32);
    if(!rc)rc=mbedtls_mpi_lset(&point.Z,1);
    if(!rc)rc=mbedtls_ecdh_compute_shared(&group,&z,&point,&d,giga_secure_random,nullptr);
    if(!rc)rc=mbedtls_mpi_write_binary_le(&z,shared.data(),32);
    mbedtls_mpi_free(&z);mbedtls_mpi_free(&d);mbedtls_ecp_point_free(&point);mbedtls_ecp_group_free(&group);
    wipe(key,32);wipe(publicKey,32);
    uint8_t any=0;for(size_t i=0;i<shared.size();i++)any|=shared[i];
    if(rc || !any) {wipe(shared.data(),32);return Status::Unauthenticated();}
    return OkStatus();
}
Status GigaCrypto::Sha256(ConstByteSpan input,ByteSpan digest) noexcept {
    if(digest.size()!=32)return Status::InvalidArgument();
    return result(mbedtls_sha256_ret(input.data(),input.size(),digest.data(),0));
}
Status GigaCrypto::Sha256Concat(ConstByteSpan a,ConstByteSpan b,ByteSpan digest) noexcept {
    if(digest.size()!=32)return Status::InvalidArgument();
    mbedtls_sha256_context ctx;mbedtls_sha256_init(&ctx);int rc=mbedtls_sha256_starts_ret(&ctx,0);
    if(!rc)rc=mbedtls_sha256_update_ret(&ctx,a.data(),a.size());
    if(!rc)rc=mbedtls_sha256_update_ret(&ctx,b.data(),b.size());
    if(!rc)rc=mbedtls_sha256_finish_ret(&ctx,digest.data());
    mbedtls_sha256_free(&ctx);
    return result(rc);
}
Status GigaCrypto::HkdfSha256(ConstByteSpan salt,ConstByteSpan ikm,ConstByteSpan info,Span<ByteSpan> outputs) noexcept {
    if(outputs.empty() || outputs.size()>3)return Status::InvalidArgument();
    for(size_t i=0;i<outputs.size();i++) {
        if(outputs[i].size()!=32)return Status::InvalidArgument();
    }
    uint8_t combined[96];int rc=mbedtls_hkdf(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),salt.data(),salt.size(),ikm.data(),ikm.size(),info.data(),info.size(),combined,outputs.size()*32);
    if(!rc) {
        for(size_t i=0;i<outputs.size();i++)memcpy(outputs[i].data(),combined+i*32,32);
    }
    wipe(combined,sizeof(combined));
    return result(rc);
}
Status GigaCrypto::Aes256GcmSeal(ConstByteSpan key,ConstByteSpan nonce,ConstByteSpan aad,ConstByteSpan plain,ByteSpan out) noexcept {
    if(key.size()!=32 || nonce.size()!=12 || plain.size()>SIZE_MAX-16 || out.size()!=plain.size()+16)return Status::InvalidArgument();
    mbedtls_gcm_context ctx;mbedtls_gcm_init(&ctx);int rc=mbedtls_gcm_setkey(&ctx,MBEDTLS_CIPHER_ID_AES,key.data(),256);
    if(!rc)rc=mbedtls_gcm_crypt_and_tag(&ctx,MBEDTLS_GCM_ENCRYPT,plain.size(),nonce.data(),nonce.size(),aad.data(),aad.size(),plain.data(),out.data(),16,out.data()+plain.size());
    mbedtls_gcm_free(&ctx);if(rc)wipe(out.data(),out.size());return result(rc);
}
Status GigaCrypto::Aes256GcmOpen(ConstByteSpan key,ConstByteSpan nonce,ConstByteSpan aad,ConstByteSpan cipher,ByteSpan out) noexcept {
    if(key.size()!=32 || nonce.size()!=12 || cipher.size()<16 || out.size()!=cipher.size()-16)return Status::InvalidArgument();
    mbedtls_gcm_context ctx;mbedtls_gcm_init(&ctx);int rc=mbedtls_gcm_setkey(&ctx,MBEDTLS_CIPHER_ID_AES,key.data(),256);
    if(!rc)rc=mbedtls_gcm_auth_decrypt(&ctx,out.size(),nonce.data(),nonce.size(),aad.data(),aad.size(),cipher.data()+out.size(),16,cipher.data(),out.data());
    mbedtls_gcm_free(&ctx);if(rc) {wipe(out.data(),out.size());return Status::Unauthenticated();}return OkStatus();
}
}
