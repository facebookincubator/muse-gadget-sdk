/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stddef.h>
#include <stdint.h>
struct GigaConfig {
    uint8_t magic[8];
    uint32_t version,sequence;
    uint8_t setupFlags,security,bdAddress[6];
    char ssid[33],password[64],sdkToken[97];
    char accessToken[1025],refreshToken[2049];
    uint8_t proofKey[32];
    uint64_t accessExpiresAt;
    uint32_t crc;
};
bool giga_config_begin();
void giga_config_copy(GigaConfig &out);
// Lock-free published flags/generation; never wait for LittleFS transactions.
bool giga_config_provisioned();
bool giga_config_unknown();
uint32_t giga_config_generation();
bool giga_config_connectivity(const char *,const char *,const char *,uint8_t);
bool giga_config_address(const uint8_t address[6]);
bool giga_config_pair(const char *,size_t,const char *,size_t,const uint8_t *,uint8_t);
// One atomic pairing + optional Wi-Fi commit. Null SSID retains saved Wi-Fi.
bool giga_config_pair_wifi(const char *,size_t,const char *,size_t,const uint8_t *,uint8_t,
                           const char *ssid,size_t ssidBytes,const char *password,size_t passwordBytes);
bool giga_config_tokens(const char *,size_t,const char *,size_t,uint64_t,uint32_t expectedGeneration,const char *expectedRefresh=nullptr);
bool giga_config_unpair(const char *expectedRefresh=nullptr);
