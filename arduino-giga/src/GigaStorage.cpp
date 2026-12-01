/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaStorage.h"
#include "GigaMemory.h"
#include "GigaStorageLayout.h"
#include <mbed.h>
#include <BlockDevice.h>
#include <MBRBlockDevice.h>
#include <FATFileSystem.h>
#include <LittleFileSystem.h>
#include <sys/stat.h>
#include <errno.h>
#include "SDKHeaders.h"
static uint32_t bootCRC=0,wifiCRC=0,userBytes=0;
static uint32_t le32(const uint8_t *p) {return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static uint32_t update(uint32_t crc,const uint8_t *p,size_t n) {
    while(n--) {crc^=*p++;for(int bit=0;bit<8;bit++)crc=(crc>>1)^(0xedb88320u&-(crc&1u));}return crc;
}
bool giga_storage_probe() {
    // Read-only evidence: do not program, erase, partition or format anything.
    bootCRC=avatar_cache_crc(reinterpret_cast<const void *>(0x08000000u),0x40000u);
    mbed::BlockDevice *root=mbed::BlockDevice::get_default_instance();if(!root || root->init()!=0)return false;
    uint8_t mbr[512];if(root->read(mbr,0,sizeof(mbr))!=0 || mbr[510]!=0x55 || mbr[511]!=0xaa)return false;
    uint32_t wifiStart=le32(mbr+446+8),wifiSectors=le32(mbr+446+12);
    uint32_t userStart=le32(mbr+446+2*16+8);
    uint64_t offset=(uint64_t)wifiStart*512,length=(uint64_t)wifiSectors*512;
    if(!length || offset>root->size() || length>root->size()-offset)return false;
    mg_giga::UserRegion user;
    uint64_t userAddress=(uint64_t)userStart*512;
    if(mg_giga::user_region(mbr,sizeof(mbr),root->size(),root->get_erase_size(userAddress<root->size()?userAddress:0),user) && user.size<=UINT32_MAX)
        userBytes=static_cast<uint32_t>(user.size);
    else userBytes=0;
    auto *buffer=static_cast<uint8_t *>(giga_alloc(4096));if(!buffer)return false;
    uint32_t crc=0xffffffffu;bool ok=true;
    for(uint64_t done=0;done<length;) {
        size_t n=(length-done)>4096?4096:(size_t)(length-done);
        if(root->read(buffer,offset+done,n)!=0) {ok=false;break;}
        crc=update(crc,buffer,n);done+=n;
    }
    giga_free(buffer);if(ok)wifiCRC=crc^0xffffffffu;return ok;
}
uint32_t giga_bootloader_crc() {return bootCRC;}
uint32_t giga_wifi_partition_crc() {return wifiCRC;}
uint32_t giga_user_partition_bytes() {return userBytes;}
static rtos::Mutex mountGuard;
static bool mounted=false,mountTried=false;
static mbed::MBRBlockDevice *userPartition=nullptr;
static mbed::FileSystem *userFS=nullptr;
static const char *mountState="Not mounted";
bool giga_storage_mount() {
    mountGuard.lock();
    if(mountTried) {bool result=mounted;mountGuard.unlock();return result;}
    mountTried=true;
    mbed::BlockDevice *root=mbed::BlockDevice::get_default_instance();
    if(root && userBytes) {
        userPartition=new mbed::MBRBlockDevice(root,3);
        auto *little=new mbed::LittleFileSystem("giga");
        if(little->mount(userPartition)==0)userFS=little;
        else {
            delete little;
            auto *fat=new mbed::FATFileSystem("giga");
            if(fat->mount(userPartition)==0)userFS=fat;
            else delete fat;
        }
        if(userFS) {
            int rc=mkdir("/giga/.muse-sdk-v1",0700);
            mounted=rc==0 || errno==EEXIST;
        }
    }
    mountState=mounted?"User filesystem mounted":"User filesystem unavailable (never formatted)";
    bool result=mounted;mountGuard.unlock();return result;
}
const char *giga_storage_status() {return mountState;}
