/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
namespace giga::clock {
constexpr uint64_t kNtpEpoch=2208988800ull;
constexpr uint64_t kEarliestUnix=1704067200ull; // 2024-01-01; no historical certificates accepted by a zero clock
constexpr uint64_t kLatestUnix=4102444800ull;   // 2100-01-01 (platform time_t may impose a narrower bound)
enum class Reply {Ok,Short,Unsynchronised,Mode,Stratum,Origin,Timestamp,Range};
inline uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3];
}
inline uint64_t ntp_unix(uint32_t seconds) {
    uint64_t full=seconds;
    if(full<kNtpEpoch)full+=1ull<<32; // era 1, beginning in 2036
    return full-kNtpEpoch;
}
inline void request(uint8_t packet[48],const uint8_t nonce[8]) {
    memset(packet,0,48);packet[0]=0x23; // LI=0, version=4, client mode=3
    memcpy(packet+40,nonce,8); // unpredictable transmit tag; server must echo it as originate
}
inline Reply parse(const uint8_t *packet,size_t bytes,const uint8_t nonce[8],uint64_t &unixSeconds) {
    unixSeconds=0;
    if(!packet || bytes<48)return Reply::Short;
    if((packet[0]>>6)==3)return Reply::Unsynchronised;
    unsigned version=(packet[0]>>3)&7u;
    if((packet[0]&7u)!=4u || (version!=3u && version!=4u))return Reply::Mode;
    if(packet[1]==0 || packet[1]>15)return Reply::Stratum;
    if(memcmp(packet+24,nonce,8))return Reply::Origin;
    uint32_t rx=be32(packet+32),tx=be32(packet+40);
    if(!rx || !tx)return Reply::Timestamp;
    uint64_t received=ntp_unix(rx),sent=ntp_unix(tx);
    if(sent<kEarliestUnix || sent>=kLatestUnix || received<kEarliestUnix || received>=kLatestUnix)return Reply::Range;
    if(sent<received || sent-received>10u)return Reply::Timestamp;
    unixSeconds=sent;return Reply::Ok;
}
}
