/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stddef.h>
#include <stdint.h>
namespace mg_giga {
struct UserRegion {uint64_t start=0,size=0;};
inline uint32_t mbr_le32(const uint8_t *p) {
    return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
}
inline bool user_region(const uint8_t *mbr,size_t bytes,uint64_t flash,uint64_t erase,UserRegion &out) {
    out=UserRegion{};
    if(!mbr || bytes<512 || mbr[510]!=0x55 || mbr[511]!=0xaa || !erase || erase<4096)return false;
    const uint8_t *u=mbr+446+2*16;
    // FAT filesystem partition IDs, Linux filesystem, or non-filesystem data
    // explicitly reserved as LittleFS. Never accept extended/provisioning IDs.
    if(u[4]!=0x01 && u[4]!=0x04 && u[4]!=0x06 && u[4]!=0x0b && u[4]!=0x0c &&
       u[4]!=0x0e && u[4]!=0x83 && u[4]!=0xda)return false;
    uint64_t start=(uint64_t)mbr_le32(u+8)*512,size=(uint64_t)mbr_le32(u+12)*512;
    if(!size || start<erase || start%erase || size%erase || start>flash || size>flash-start)return false;
    for(unsigned i=0;i<4;i++) {
        if(i==2)continue;
        const uint8_t *p=mbr+446+i*16;
        uint64_t s=(uint64_t)mbr_le32(p+8)*512,n=(uint64_t)mbr_le32(p+12)*512;
        if(n && (s>flash || n>flash-s || (s<start+size && start<s+n)))return false;
        if(i==0 && (!n || start<s+n))return false;
    }
    out.start=start;out.size=size;return true;
}
}
