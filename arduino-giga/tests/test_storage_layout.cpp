/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaStorageLayout.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static void put(uint8_t *p,uint32_t n) {for(int i=0;i<4;i++)p[i]=(n>>(8*i))&255;}
static void entry(uint8_t *m,unsigned i,uint8_t type,uint32_t start,uint32_t sectors) {
    uint8_t *e=m+446+i*16;e[4]=type;put(e+8,start);put(e+12,sectors);
}
int main() {
    uint8_t m[512]={},good[512];m[510]=0x55;m[511]=0xaa;
    entry(m,0,0x0b,8,2048);entry(m,1,0x0b,2056,27000);entry(m,2,0x0b,29056,256);
    memcpy(good,m,sizeof(m));mg_giga::UserRegion r;
    assert(mg_giga::user_region(m,512,16u*1024*1024,4096,r) && r.size==131072);
    m[510]=0;assert(!mg_giga::user_region(m,512,16u*1024*1024,4096,r));memcpy(m,good,512);
    entry(m,2,0x05,29056,256);assert(!mg_giga::user_region(m,512,16u*1024*1024,4096,r));memcpy(m,good,512);
    entry(m,2,0x0b,29057,256);assert(!mg_giga::user_region(m,512,16u*1024*1024,4096,r));memcpy(m,good,512);
    entry(m,2,0x0b,29056,255);assert(!mg_giga::user_region(m,512,16u*1024*1024,4096,r));memcpy(m,good,512);
    entry(m,2,0x0b,2048,256);assert(!mg_giga::user_region(m,512,16u*1024*1024,4096,r));memcpy(m,good,512);
    entry(m,3,0x83,29056,8);assert(!mg_giga::user_region(m,512,16u*1024*1024,4096,r));memcpy(m,good,512);
    entry(m,2,0x0b,0xfffffff8,256);assert(!mg_giga::user_region(m,512,16u*1024*1024,4096,r));
    assert(!mg_giga::user_region(nullptr,512,16u*1024*1024,4096,r));
    assert(!mg_giga::user_region(good,511,16u*1024*1024,4096,r));
    assert(!mg_giga::user_region(good,512,16u*1024*1024,0,r));
    puts("PASS: safe user layout, signatures, type, alignment, Wi-Fi/OTA/partition4 overlap and overflow guards");
}
