/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "GigaTime.h"
#include "GigaCrypto.h"
#include "network/giga_ntp.h"
#include <mbed.h>
#include <WiFi.h>
#include <UDPSocket.h>
#include <time.h>
#include <string.h>
namespace {
rtos::Mutex guard;
GigaClockStatus state;
bool acceptable(uint64_t seconds) {
    if(seconds<giga::clock::kEarliestUnix || seconds>=giga::clock::kLatestUnix)return false;
    time_t t=static_cast<time_t>(seconds);
    return t>0 && static_cast<uint64_t>(t)==seconds;
}
uint64_t millis64() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        rtos::Kernel::Clock::now().time_since_epoch()).count());
}
void clockError(const char *why) {mbed::ScopedLock<rtos::Mutex> lock(guard);state.error=why;}
bool set(uint64_t seconds,const char *source) {
    if(!acceptable(seconds)) {clockError("platform_range");return false;}
    set_time(static_cast<time_t>(seconds));
    mbed::ScopedLock<rtos::Mutex> lock(guard);
    state.valid=true;state.source=source;state.error="none";state.unix_seconds=seconds;return true;
}
bool query(NetworkInterface &network,const char *host,uint64_t &seconds) {
    SocketAddress server;
    if(network.gethostbyname(host,&server)!=NSAPI_ERROR_OK || !server.get_ip_address()) {clockError("dns");return false;}
    server.set_port(123);
    UDPSocket socket;
    if(socket.open(&network)!=NSAPI_ERROR_OK) {clockError("udp_open");return false;}
    socket.set_timeout(2500);
    uint8_t nonce[8],request[48];
    if(giga_secure_random(nullptr,nonce,sizeof(nonce))!=0) {socket.close();clockError("entropy");return false;}
    giga::clock::request(request,nonce);
    if(socket.sendto(server,request,sizeof(request))!=static_cast<nsapi_size_or_error_t>(sizeof(request))) {
        socket.close();clockError("udp_send");return false;
    }
    uint64_t end=millis64()+2500u;
    uint8_t reply[256];
    while(millis64()<end) {
        uint64_t now=millis64();if(now>=end)break;
        socket.set_timeout(static_cast<int>(end-now));
        SocketAddress peer;
        nsapi_size_or_error_t got=socket.recvfrom(&peer,reply,sizeof(reply));
        if(got<=0)break;
        if(peer.get_port()!=123 || !peer.get_ip_address() || strcmp(peer.get_ip_address(),server.get_ip_address()))continue;
        if(giga::clock::parse(reply,static_cast<size_t>(got),nonce,seconds)!=giga::clock::Reply::Ok)continue;
        socket.close();return true;
    }
    socket.close();clockError("ntp_timeout_or_invalid");return false;
}
}
bool giga_clock_ensure() {
    time_t existing=time(nullptr);
    if(existing>0 && acceptable(static_cast<uint64_t>(existing))) {
        mbed::ScopedLock<rtos::Mutex> lock(guard);
        state.valid=true;if(!strcmp(state.source,"unset"))state.source="rtc";
        state.error="none";state.unix_seconds=static_cast<uint64_t>(existing);return true;
    }
    {mbed::ScopedLock<rtos::Mutex> lock(guard);state.valid=false;state.source="unset";++state.attempts;}
    NetworkInterface *network=WiFi.getNetwork();
    if(!network || WiFi.status()!=WL_CONNECTED) {clockError("no_wifi");return false;}
    // SNTP is an unauthenticated clock bootstrap, not a TLS trust bypass.
    // The subsequent HTTPS/Noise connection still checks the full chain/name.
    const char *hosts[]={"time.cloudflare.com","time.google.com"};
    for(const char *host:hosts) {
        uint64_t seconds=0;
        if(query(*network,host,seconds) && set(seconds,"sntp"))return true;
    }
    {mbed::ScopedLock<rtos::Mutex> lock(guard);++state.failures;}
    return false;
}
bool giga_clock_seed(uint64_t seconds) {return set(seconds,"usb");}
void giga_clock_status(GigaClockStatus &out) {
    mbed::ScopedLock<rtos::Mutex> lock(guard);out=state;
    time_t now=time(nullptr);out.valid=now>0 && acceptable(static_cast<uint64_t>(now));
    out.unix_seconds=out.valid?static_cast<uint64_t>(now):0;
    if(out.valid && !strcmp(out.source,"unset"))out.source="rtc";
}
