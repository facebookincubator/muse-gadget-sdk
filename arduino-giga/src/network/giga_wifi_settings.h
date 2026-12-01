/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
#include <stddef.h>
#include <stdint.h>
namespace giga::wifi {
inline bool printable_utf8(const char *text,size_t bytes) {
    if(!text)return false;
    for(size_t i=0;i<bytes;) {
        uint8_t c=static_cast<uint8_t>(text[i++]);
        if(c<128) {if(c<32 || c==127)return false;continue;}
        uint32_t cp=0,minimum=0;unsigned tails=0;
        if((c&0xe0)==0xc0) {cp=c&0x1f;minimum=0x80;tails=1;}
        else if((c&0xf0)==0xe0) {cp=c&0x0f;minimum=0x800;tails=2;}
        else if((c&0xf8)==0xf0) {cp=c&7;minimum=0x10000;tails=3;}else return false;
        if(bytes-i<tails)return false;
        for(unsigned n=0;n<tails;++n) {uint8_t t=static_cast<uint8_t>(text[i++]);if((t&0xc0)!=0x80)return false;cp=(cp<<6)|(t&0x3f);}
        if(cp<minimum || cp>0x10ffff || (cp>=0xd800 && cp<=0xdfff))return false;
    }
    return true;
}
inline bool valid(const char *ssid,size_t ssidBytes,const char *password,size_t passwordBytes) {
    if(!ssid || !ssidBytes || ssidBytes>32 || passwordBytes>63 || (passwordBytes && !password))return false;
    if(!printable_utf8(ssid,ssidBytes))return false;
    if(passwordBytes && passwordBytes<8)return false;
    for(size_t i=0;i<passwordBytes;++i) {
        unsigned char c=static_cast<unsigned char>(password[i]);
        if(c<32 || c>126)return false;
    }
    return true;
}
}
