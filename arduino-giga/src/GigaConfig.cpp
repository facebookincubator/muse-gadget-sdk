/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaConfig.h"
#include "GigaStorage.h"
#include "GigaMemory.h"
#include "SDKHeaders.h"
#include "network/giga_wifi_settings.h"
#include <mbed.h>
#include <atomic>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
// Mbed exports sleep(void); including newlib unistd.h in C++ conflicts with
// its POSIX sleep(unsigned) declaration. Only the exact fsync ABI is needed.
extern "C" int fsync(int fd);
#include <errno.h>
static rtos::Mutex configGuard;
static GigaConfig saved={};
static GigaConfig *scratchValue=nullptr,*scratchA=nullptr,*scratchB=nullptr;
static int activeSlot=-1;
static bool unknown=false,filesystem=false;
static uint32_t generation=1;
// Publish only after a transaction completes. Audio/IRQ-adjacent callers
// must not wait on a mutex held across LittleFS flush/fsync/readback.
static std::atomic<uint32_t> readGeneration{1};
static std::atomic<bool> readProvisioned{false},readUnknown{false};
static void publishReads() {
    readGeneration.store(generation,std::memory_order_release);
    readProvisioned.store(unknown || (saved.setupFlags&1),std::memory_order_release);
    readUnknown.store(unknown,std::memory_order_release);
}
#ifndef GIGA_CONFIG_DIRECTORY
#define GIGA_CONFIG_DIRECTORY "/giga/.muse-sdk-v1"
#endif
static const char *slots[]={GIGA_CONFIG_DIRECTORY "/config-a.bin",GIGA_CONFIG_DIRECTORY "/config-b.bin"};
static const char *temps[]={GIGA_CONFIG_DIRECTORY "/config-a.tmp",GIGA_CONFIG_DIRECTORY "/config-b.tmp"};
static constexpr uint8_t magic[]={ 'M','G','G','C','F','G','1',0 };
static uint32_t crc(const GigaConfig &c) {return avatar_cache_crc(&c,offsetof(GigaConfig,crc));}
static bool printable(const char *text,size_t n,size_t max) {
    if(!text || !n || n>max)return false;
    for(size_t i=0;i<n;i++)if((uint8_t)text[i]<32 || (uint8_t)text[i]>126 || text[i]=='"' || text[i]=='\\')return false;
    return true;
}
static bool valid(const GigaConfig &c) {
    if(memcmp(c.magic,magic,8) || c.version!=1 || c.crc!=crc(c) || c.security>2)return false;
    if(!memchr(c.ssid,0,sizeof(c.ssid)) || !memchr(c.password,0,sizeof(c.password)) ||
       !memchr(c.sdkToken,0,sizeof(c.sdkToken)) || !memchr(c.accessToken,0,sizeof(c.accessToken)) ||
       !memchr(c.refreshToken,0,sizeof(c.refreshToken)))return false;
    if(c.setupFlags && (!(c.setupFlags&1) || !c.accessToken[0] || !c.refreshToken[0]))return false;
    return true;
}
static int readSlot(const char *path,GigaConfig &c) {
    FILE *f=fopen(path,"rb");if(!f)return errno==ENOENT?0:-1;
    bool ok=fread(&c,1,sizeof(c),f)==sizeof(c) && fgetc(f)==EOF;fclose(f);
    return ok && valid(c)?1:-1;
}
static bool commit(GigaConfig &candidate) {
    if(!filesystem || unknown || !scratchA)return false;
    memcpy(candidate.magic,magic,8);candidate.version=1;candidate.sequence=saved.sequence+1;
    candidate.crc=crc(candidate);
    int slot=activeSlot==0?1:0;
    FILE *f=fopen(temps[slot],"wb");if(!f)return false;
    bool ok=fwrite(&candidate,1,sizeof(candidate),f)==sizeof(candidate);
    if(ok)ok=fflush(f)==0;
    if(ok)ok=fsync(fileno(f))==0;
    if(fclose(f)!=0)ok=false;
    GigaConfig &check=*scratchA;
    memset(&check,0,sizeof(check));
    if(ok)ok=readSlot(temps[slot],check)==1 && memcmp(&candidate,&check,sizeof(candidate))==0;
    if(ok) {
        // Only the inactive SDK-owned slot is replaced. The previous active
        // set stays valid through a torn write/rename or any storage failure.
        if(remove(slots[slot])!=0 && errno!=ENOENT)ok=false;
        if(ok)ok=rename(temps[slot],slots[slot])==0;
    }
    if(ok)ok=readSlot(slots[slot],check)==1 && memcmp(&candidate,&check,sizeof(candidate))==0;
    if(!ok) {remove(temps[slot]);return false;}
    saved=candidate;activeSlot=slot;return true;
}
bool giga_config_begin() {
    configGuard.lock();filesystem=giga_storage_mount();
    if(!scratchValue) {
        auto *p=static_cast<GigaConfig *>(giga_alloc(3u*sizeof(GigaConfig)));
        if(p) {scratchValue=p;scratchA=p+1;scratchB=p+2;}
    }
    if(!scratchValue) {unknown=true;publishReads();configGuard.unlock();return false;}
    GigaConfig &a=*scratchA,&b=*scratchB;
    memset(&a,0,sizeof(a));memset(&b,0,sizeof(b));
    int ar=filesystem?readSlot(slots[0],a):-1,br=filesystem?readSlot(slots[1],b):-1;
    bool ok=ar==1 || br==1;
    if(ok) {activeSlot=ar==1 && (br!=1 || (int32_t)(a.sequence-b.sequence)>0)?0:1;saved=activeSlot==0?a:b;}
    else {memset(&saved,0,sizeof(saved));memcpy(saved.magic,magic,8);saved.version=1;saved.security=2;saved.crc=crc(saved);}
    unknown=!filesystem || (ar<0 && br!=1) || (br<0 && ar!=1);
    publishReads();configGuard.unlock();return filesystem && !unknown;
}
void giga_config_copy(GigaConfig &out) {configGuard.lock();out=saved;configGuard.unlock();}
bool giga_config_provisioned() {return readProvisioned.load(std::memory_order_acquire);}
bool giga_config_unknown() {return readUnknown.load(std::memory_order_acquire);}
uint32_t giga_config_generation() {return readGeneration.load(std::memory_order_acquire);}
bool giga_config_connectivity(const char *ssid,const char *password,const char *sdk,uint8_t security) {
    if(!ssid || !password || !sdk || !*ssid || strlen(ssid)>32 || strlen(password)>63 || strlen(sdk)>63 ||
       (security!=0 && security!=2) || (security==2 && strlen(password)<8) ||
       (security==0 && *password) || (*sdk && strncmp(sdk,"mgst_",5)))return false;
    configGuard.lock();if(!scratchValue) {configGuard.unlock();return false;}
    GigaConfig &next=*scratchValue;next=saved;
    memset(next.ssid,0,sizeof(next.ssid));memset(next.password,0,sizeof(next.password));memset(next.sdkToken,0,sizeof(next.sdkToken));
    memcpy(next.ssid,ssid,strlen(ssid));memcpy(next.password,password,strlen(password));memcpy(next.sdkToken,sdk,strlen(sdk));next.security=security;
    bool durable=commit(next);if(!durable && !next.setupFlags) {saved=next;saved.crc=crc(saved);}
    publishReads();configGuard.unlock();return durable;
}
bool giga_config_address(const uint8_t address[6]) {
    if(!address)return false;
    configGuard.lock();bool set=false;for(uint8_t n:saved.bdAddress)set=set||n;
    if(set && memcmp(saved.bdAddress,address,6)) {configGuard.unlock();return false;}
    if(set) {configGuard.unlock();return true;}
    if(!scratchValue) {configGuard.unlock();return false;}
    GigaConfig &next=*scratchValue;next=saved;memcpy(next.bdAddress,address,6);bool ok=commit(next);
    publishReads();configGuard.unlock();return ok;
}
bool giga_config_pair(const char *access,size_t an,const char *refresh,size_t rn,const uint8_t *key,uint8_t flags) {
    return giga_config_pair_wifi(access,an,refresh,rn,key,flags,nullptr,0,nullptr,0);
}
bool giga_config_pair_wifi(const char *access,size_t an,const char *refresh,size_t rn,const uint8_t *key,uint8_t flags,
                           const char *ssid,size_t ssidBytes,const char *password,size_t passwordBytes) {
    if(!printable(access,an,1024) || !printable(refresh,rn,2047) || !key || !(flags&1))return false;
    if(ssid && !giga::wifi::valid(ssid,ssidBytes,password,passwordBytes))return false;
    if(!ssid && (ssidBytes || passwordBytes))return false;
    configGuard.lock();if(!scratchValue) {configGuard.unlock();return false;}
    GigaConfig &next=*scratchValue;next=saved;memset(next.accessToken,0,sizeof(next.accessToken));memset(next.refreshToken,0,sizeof(next.refreshToken));
    memcpy(next.accessToken,access,an);memcpy(next.refreshToken,refresh,rn);memcpy(next.proofKey,key,32);next.setupFlags=flags;next.accessExpiresAt=0;
    if(ssid) {
        memset(next.ssid,0,sizeof(next.ssid));memset(next.password,0,sizeof(next.password));
        memcpy(next.ssid,ssid,ssidBytes);if(passwordBytes)memcpy(next.password,password,passwordBytes);
        next.security=passwordBytes?2:0;
    }
    bool ok=commit(next);if(ok)++generation;publishReads();configGuard.unlock();return ok;
}
bool giga_config_tokens(const char *access,size_t an,const char *refresh,size_t rn,uint64_t expires,uint32_t expected,const char *expectedRefresh) {
    if(!printable(access,an,1024) || !printable(refresh,rn,2047))return false;
    configGuard.lock();if(expected!=generation || !saved.setupFlags || (expectedRefresh && strcmp(saved.refreshToken,expectedRefresh))) {configGuard.unlock();return false;}
    if(!scratchValue) {configGuard.unlock();return false;}
    GigaConfig &next=*scratchValue;next=saved;memset(next.accessToken,0,sizeof(next.accessToken));memset(next.refreshToken,0,sizeof(next.refreshToken));
    memcpy(next.accessToken,access,an);memcpy(next.refreshToken,refresh,rn);next.accessExpiresAt=expires;
    bool ok=commit(next);publishReads();configGuard.unlock();return ok;
}
bool giga_config_unpair(const char *expectedRefresh) {
    configGuard.lock();if(expectedRefresh && strcmp(saved.refreshToken,expectedRefresh)) {configGuard.unlock();return false;}
    if(!scratchValue) {configGuard.unlock();return false;}
    GigaConfig &next=*scratchValue;next=saved;memset(next.accessToken,0,sizeof(next.accessToken));memset(next.refreshToken,0,sizeof(next.refreshToken));
    memset(next.proofKey,0,sizeof(next.proofKey));next.setupFlags=0;next.accessExpiresAt=0;
    bool ok=commit(next);if(ok)++generation;publishReads();configGuard.unlock();return ok;
}
