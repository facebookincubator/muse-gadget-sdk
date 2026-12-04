/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#ifdef fsync
#undef fsync
#endif
#include "../../src/GigaConfig.h"
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <unistd.h>
#include <atomic>
#include <chrono>
#include <thread>
static bool syncFails=false;
static std::atomic<bool> blockingSync{false},enteredSync{false},allowSync{false};
extern "C" int giga_test_fsync(int fd) {
    if(blockingSync) {enteredSync=true;while(!allowSync)std::this_thread::yield();}
    if(syncFails)return -1;return fsync(fd);
}
void *giga_alloc(size_t n) {return calloc(1,n);}
void giga_free(void *p) {free(p);}
bool giga_storage_mount() {return true;}
int main() {
    assert(giga_config_begin());assert(!giga_config_unknown());assert(!giga_config_provisioned());
    assert(giga_config_connectivity("synthetic-ap","synthetic-pass","mgst_dummy",2));
    const uint8_t address[6]={1,2,3,4,5,6},wrongAddress[6]={1,2,3,4,5,7};
    assert(giga_config_address(address));assert(!giga_config_address(wrongAddress));
    uint8_t key[32];memset(key,0x35,sizeof(key));
    char tooLongSdk[65];memset(tooLongSdk,'s',64);memcpy(tooLongSdk,"mgst_",5);tooLongSdk[64]=0;
    assert(!giga_config_connectivity("synthetic-ap","synthetic-pass",tooLongSdk,2));
    char boundaryRefresh[2049];memset(boundaryRefresh,'r',2048);boundaryRefresh[2048]=0;
    assert(!giga_config_pair("access_one",10,boundaryRefresh,2048,key,3));
    boundaryRefresh[2047]=0;
    assert(giga_config_pair("access_one",10,boundaryRefresh,2047,key,3));
    assert(giga_config_unpair(boundaryRefresh));
    assert(giga_config_pair("access_one",10,"refresh_one",11,key,3));
    uint32_t gen=giga_config_generation();
    auto *view=static_cast<GigaConfig *>(calloc(1,sizeof(GigaConfig)));assert(view);giga_config_copy(*view);
    assert(!strcmp(view->accessToken,"access_one") && !memcmp(view->proofKey,key,32));
    assert(!giga_config_tokens("bad",3,"bad",3,0,gen,"wrong_refresh"));
    giga_config_copy(*view);assert(!strcmp(view->refreshToken,"refresh_one"));
    assert(giga_config_tokens("access_two",10,"refresh_two",11,2000000000,gen,"refresh_one"));
    // Slow flash I/O must not stall the capture's flags/generation reads.
    blockingSync=true;enteredSync=false;allowSync=false;
    bool committed=false;
    std::thread writer([&](){committed=giga_config_tokens("access_two",10,"refresh_two",11,2000000000,gen,"refresh_two");});
    while(!enteredSync)std::this_thread::yield();
    std::thread unblock([](){std::this_thread::sleep_for(std::chrono::milliseconds(500));allowSync=true;});
    auto began=std::chrono::steady_clock::now();
    for(unsigned i=0;i<10000;++i) {assert(giga_config_provisioned());assert(!giga_config_unknown());assert(giga_config_generation()==gen);}
    auto readMs=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-began).count();
    assert(readMs<250);
    unblock.join();writer.join();assert(committed);blockingSync=false;
    syncFails=true;
    assert(!giga_config_pair("bad",3,"bad",3,key,3));assert(giga_config_generation()==gen);
    giga_config_copy(*view);assert(!strcmp(view->accessToken,"access_two") && !strcmp(view->refreshToken,"refresh_two") && !memcmp(view->proofKey,key,32));
    assert(!giga_config_tokens("bad",3,"bad",3,0,gen,"refresh_two"));
    assert(!giga_config_unpair("refresh_two"));giga_config_copy(*view);assert(view->setupFlags==3);
    syncFails=false;
    assert(!giga_config_unpair("wrong_refresh"));assert(giga_config_unpair("refresh_two"));
    giga_config_copy(*view);assert(!view->setupFlags && !view->accessToken[0] && !view->refreshToken[0]);
    assert(!strcmp(view->ssid,"synthetic-ap") && !strcmp(view->password,"synthetic-pass") && !strcmp(view->sdkToken,"mgst_dummy"));
    assert(giga_config_begin());giga_config_copy(*view);assert(!view->setupFlags && !strcmp(view->ssid,"synthetic-ap"));
    free(view);puts("PASS: durable slots, identity stability, generation/refresh guards, fsync failure preserves pair+K, unpair retains Wi-Fi, reload");
}
